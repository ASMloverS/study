// T029 抢占与 go/Future 单测：让出 / per-G 错误槽 / 退出策略 → Future 与 SPAWN → await 与异常隔离 → cancel 与 runtime
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "obj/obj_class.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "plat/plat_time.h"
#include "sched/future.h"
#include "sched/sched.h"
#include "sched/stack.h"
#include "test_harness.h"
#include "vm/ic.h"

static void setEnv(const char* k, const char* v) {
#ifdef _MSC_VER
  char buf[64];
  snprintf(buf, sizeof(buf), "%s=%s", k, v);
  _putenv(buf);
#else
  setenv(k, v, 1);
#endif
}

// 假 G：向捕获的 stdout 写一行文本（让出用例的"后台工作"替身）
typedef struct Say {
  FILE* out;
  const char* text;
} Say;

static void sayFn(MsG* g) {
  Say* say = g->arg;
  fputs(say->text, say->out);
}

// 前端 + 编译（同 run_src_drive.h 之序）；VM 由调用方接管。false = 编译失败（arena 已清）
static bool compileSrc(const char* src, Chunk* c, AstArena* arena) {
  astArenaInit(arena);
  MsDiagSink diags = {0};
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "t.ms", arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod == NULL) {
    astArenaDestroy(arena);
    return false;
  }
  Binder b;
  binderInit(&b, arena, "t.ms", &diags);
  binderBind(&b, mod);
  binderDestroy(&b);
  if (!compilerCompile(mod, c, "t.ms", &diags)) {
    astArenaDestroy(arena);
    return false;
  }
  return true;
}

// go 用例运行面：stdout 捕获 + uncaught 打印捕获（钩子）+ run 后的 VM 句柄（调用方观测调度器 / globals，再 goRunFree）
typedef struct GoRun {
  MsVM vm;
  Chunk c;
  AstArena arena;
  FILE* out;
  FILE* trace;  // 后台 G uncaught 打印（VM 层缺省形态经钩子写入）
  bool ok;
} GoRun;

// 后台 G uncaught 钩子：VM 层缺省形态写入捕获文件
static void captureUncaught(MsVM* vm, void* ud) { msVmPrintUncaught(vm, (FILE*)ud); }

static void goRunInit(GoRun* g, const char* src) {
  FILE* out = tmpfile();  // MSVC：声明即初始化形——赋值形触发 C4996（同 test_runner_selftest.c）
  FILE* trace = tmpfile();
  g->out = out;
  g->trace = trace;
  g->ok = compileSrc(src, &g->c, &g->arena);
  if (g->ok) {
    msVmInit(&g->vm);
    g->vm.out = g->out;
    g->vm.onUncaught = captureUncaught;
    g->vm.hostUd = g->trace;
  }
}

static void goRunFree(GoRun* g) {
  if (g->ok) {
    msVmFree(&g->vm);
    chunkFree(&g->c);
    astArenaDestroy(&g->arena);
  }
  if (g->out != NULL) {
    fclose(g->out);
  }
  if (g->trace != NULL) {
    fclose(g->trace);
  }
}

// 取走 stdout 捕获（malloc，调用方 free；文件随之关闭——其后 g->out 不可再用）
static char* goOut(GoRun* g) {
  char* text = slurpTmp(g->out);
  g->out = NULL;
  return text;
}

// 取走 uncaught 打印捕获（malloc，调用方 free；语义同 goOut）
static char* goTrace(GoRun* g) {
  char* text = slurpTmp(g->trace);
  g->trace = NULL;
  return text;
}

// 经 globals 轮询脚本全局（run 后、msVmFree 前；键已 intern——零分配）
static bool globalOf(MsVM* vm, const char* name, MsValue* out) {
  MsObjString* key = msInternBytes(vm, name, (int32_t)strlen(name));
  if (key == NULL) {
    return false;
  }
  MsValue kv = msValueObj(&key->head);
  return msObjMapGet(vm->globals, &kv, out) == MS_MAP_OK;
}

TEST(perGErrorSlots) {  // 错误槽 / callDepth 随 G 换入换出（异常隔离的根 mechanism）
  MsVM vm;
  msVmInit(&vm);
  MsG* main = vm.g;
  MsG* f = msGNew(vm.sched, NULL, NULL);
  snprintf(vm.errMsg, sizeof(vm.errMsg), "outer");
  vm.hasError = true;
  vm.errLine = 7;
  vm.callDepth = 3;
  msGEnter(&vm, f);  // f 换入：错误槽是 f 自己的干净状态
  EXPECT(ctx, !vm.hasError && vm.errMsg[0] == '\0' && vm.errLine == -1 && msIsNil(&vm.curExc));
  EXPECT_EQ(ctx, 0, vm.callDepth);
  snprintf(vm.errMsg, sizeof(vm.errMsg), "inner");
  vm.hasError = true;
  msGLeave(&vm);
  EXPECT(ctx, f->ctx.hasError && strcmp(f->ctx.errMsg, "inner") == 0);
  EXPECT(ctx, !vm.hasError && vm.errMsg[0] == '\0');
  msGEnter(&vm, main);  // 主 G 换回：其错误槽原样
  EXPECT(ctx, vm.hasError && strcmp(vm.errMsg, "outer") == 0 && vm.errLine == 7 && vm.callDepth == 3);
  vm.hasError = false;
  msVmFree(&vm);
}

TEST(yieldLetsQueuedGRun) {  // 单 worker + 预入队假 G：主 G 热循环让出，假 G 先于 "main done"；run 后主 G 已换回
  setEnv("MS_SCHED_WORKERS", "1");
  GoRun g;
  goRunInit(&g, "var n = 0\nfor i in range(200000) { n += i }\nprint(\"main done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    Say say = {g.out, "fake\n"};
    msSchedEnqueue(g.vm.sched, msGNew(g.vm.sched, sayFn, &say));
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "fake\nmain done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.g == g.vm.sched->mainG);  // msSchedMain 返回前换回主 G：宿主观测面不变
    EXPECT(ctx, g.vm.sched->yieldCount >= 1);
  }
  setEnv("MS_SCHED_WORKERS", "");
  goRunFree(&g);
}

TEST(singleGNeverYields) {  // 单 G 长循环（跨多次预算耗尽）零让出：既有语义不变
  GoRun g;
  goRunInit(&g, "var n = 0\nfor i in range(20000) { n += i }\nprint(n)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "199990000\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 0, (int32_t)g.vm.sched->yieldCount);
  }
  goRunFree(&g);
}

TEST(deadlineForcesYield) {  // 收尾截止已过（bgDeadline 置于过去）：热循环 G 在检查点让出
  GoRun g;
  goRunInit(&g, "var n = 0\nfor i in range(20000) { n += i }\nprint(n)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    g.vm.sched->backgroundWaitMs = 1;
    platAtomicStore(&g.vm.sched->bgDeadline, platTimeMonotonicMs() - 1, memory_order_release);
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "199990000\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.sched->yieldCount >= 1);
  }
  goRunFree(&g);
}

TEST(bgWaitEnv) {  // MS_BG_WAIT_MS：十进制正整数生效；前导空白 / 尾随垃圾 / 非正 / 空 = 0；msSchedInit 读入
  setEnv("MS_BG_WAIT_MS", "500");
  EXPECT_EQ(ctx, 500, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", " 12");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "12x");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "-5");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "250");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_BG_WAIT_MS", "");
  EXPECT_EQ(ctx, 250, vm.sched->backgroundWaitMs);
  msVmFree(&vm);
}

TEST(statsLine) {  // goroutineStats 一行：各状态计数 / runq 深度 / 窃取 / spawn / 让出 / 时间片
  GoRun g;
  goRunInit(&g, "print(\"hi\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char line[256];
    const int32_t n = msSchedStatsLine(g.vm.sched, line, sizeof(line));
    EXPECT(ctx, n > 0 && n < (int32_t)sizeof(line));
    EXPECT(ctx, strstr(line, "sched: runnable=0 running=0 waiting=0 sleeping=0 dead=1 runq=0 steals=0 ") == line);
    EXPECT(ctx, strstr(line, " spawned=0 yields=0 slice_us=") != NULL);
  }
  goRunFree(&g);
}

TEST(yieldPreservesOuterCatch) {  // 函数深处让出后重入：异常 unwind 不被重入深度截断——外层帧的 catch 仍生效
  setEnv("MS_SCHED_WORKERS", "1");
  GoRun g;
  goRunInit(&g,
            "func inner() {\n"
            "    var n = 0\n"
            "    for i in range(200000) {\n"
            "        n += i\n"
            "    }\n"
            "    throw ValueError(\"deep\")\n"
            "}\n"
            "func outer() {\n"
            "    try {\n"
            "        inner()\n"
            "    } catch e {\n"
            "        print(\"outer caught: ${e}\")\n"
            "    }\n"
            "}\n"
            "outer()\n"
            "print(\"main done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    Say say = {g.out, ""};  // RUNNABLE 的假 G：令主 G 在 inner 的循环里（帧深 3）让出一次
    msSchedEnqueue(g.vm.sched, msGNew(g.vm.sched, sayFn, &say));
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "outer caught: ValueError: deep\nmain done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.sched->yieldCount >= 1);
  }
  setEnv("MS_SCHED_WORKERS", "");
  goRunFree(&g);
}

TEST(waitChangeTimesOut) {  // msSchedWaitChangeMs：无状态变化时于时限附近返回——收尾截止不依赖任何信号
  MsVM vm;
  msVmInit(&vm);
  const ms_i64 t0 = platTimeMonotonicMs();
  const int32_t seen = msSchedWaitChangeMs(&vm.sched->workers[0], 0, 60);
  const ms_i64 dt = platTimeMonotonicMs() - t0;
  EXPECT_EQ(ctx, 0, seen);
  EXPECT(ctx, dt >= 50 && dt < 5000);  // 宽松上界：只防"提前返回 / 永不返回"
  msVmFree(&vm);
}

// 等 RUNNABLE 归零（墙钟上限 maxMs）：先等 worker 取走 G 这一"稳定事实"，再等条件变量
static bool waitNoRunnable(MsSched* s, int32_t maxMs) {
  const ms_i64 deadline = platTimeMonotonicMs() + maxMs;
  while (msSchedHasRunnable(s)) {
    if (platTimeMonotonicMs() >= deadline) {
      return false;
    }
    platThreadSleepMs(1);
  }
  return true;
}

TEST(bytecodeGOnWorkerThread) {  // worker 线程持 vmLock 运行字节码 G：换入时换出活于 VM 的主 G → 运行 → 换出 → DEAD →
                                 // 完成 broadcast
  setEnv("MS_SCHED_WORKERS", "2");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  FILE* out = tmpfile();  // MSVC：声明即初始化形（同 goRunInit）
  vm.out = out;
  Chunk c;
  AstArena arena;
  const bool ok = compileSrc("var t = 0\nfor i in range(3000) {\n    t += i\n}\nprint(t)\n", &c, &arena);
  if (ok) {
    MsObjMap* ns = msObjMapNewPerm(&vm);  // bg 的全局表（vm.globals 尚未建；print 走内置回查）
    chunkBindNs(&c, ns);
    MsG* bg = msGNew(s, NULL, NULL);
    msGEnter(&vm, bg);  // 主 G 换出；bg 栈首次分配
    MsFrame frame = {&c, 0, 0, NULL, msIcBlockFor(&vm, &c), NULL};
    EXPECT(ctx, msGFramePush(&vm, frame));
    for (int32_t i = 0; i < c.localCount; i++) {
      EXPECT(ctx, msVmPush(&vm, msValueNil()));  // 帧局部区（同 msVmRun 的模块帧装配）
    }
    msGLeave(&vm);
    msGEnter(&vm, s->mainG);  // 主 G 重新活于 VM（T028 契约：run 前恒非空）
    msSchedStart(s);
    msSchedEnqueue(s, bg);  // 全局 runq + 唤醒 worker 1：只有它会取走 bg（本线程不参与 findWork）
    EXPECT(ctx, waitNoRunnable(s, 5000));  // 先等 worker 1 取走 bg，否则 waitChange 见 RUNNABLE 不睡直接返回
    const int32_t seen = msSchedWaitChange(&s->workers[0], 0);  // 本线程扮演主循环：睡到 bg 完成
    EXPECT_EQ(ctx, 1, seen);
    EXPECT(ctx, vm.g == NULL);  // worker 1 换出 bg 后 vm->g == NULL（换回主 G 是 msSchedMain 的事）
    msSchedStop(s);
  }
  char* text = slurpTmp(out);
  EXPECT_STREQ(ctx, "4498500\n", text);  // Σ 0..2999
  free(text);
  msVmFree(&vm);  // 先于 chunkFree：IC 注册表的标记面在 msVmFree 前仍引用 chunk（vm/ic.h 契约）
  if (ok) {
    chunkFree(&c);
    astArenaDestroy(&arena);
  }
}

TEST(spawnResult) {  // go 返回 Future：type / await 取回返回值 / 重复 await 同值
  GoRun g;
  goRunInit(&g,
            "var j = go func() { return 7 }()\n"
            "print(type(j))\n"
            "print(await j)\n"
            "print(await j)\n"
            "print(type(await j))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "future\n7\n7\nint\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 1, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}

TEST(spawnCalleeKinds) {  // thunk 复用 OP_CALL 全部分支：类实例化 / native / 生成器（体不执行，协程即结果）
  GoRun g;
  goRunInit(&g,
            "class Point {\n"
            "    var x, y\n"
            "\n"
            "    func __init__(x, y) {\n"
            "        this.x = x\n"
            "        this.y = y\n"
            "    }\n"
            "}\n"
            "var p = await go Point(2, 3)\n"
            "print(p.x + p.y)\n"
            "var q = go print(\"from goroutine\")\n"
            "await q\n"
            "func* nums() {\n"
            "    print(\"body ran\")\n"
            "    yield 1\n"
            "}\n"
            "var c = await go nums()\n"
            "print(next(c))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "5\nfrom goroutine\nbody ran\n1\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 3, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}

TEST(spawnStorm) {  // 100 × go：各自算各自的结果再 await 汇总（不依赖共享写）
  GoRun g;
  goRunInit(&g,
            "var jobs = []\n"
            "for i in range(100) {\n"
            "    jobs.append(go func() { return i * i }())\n"
            "}\n"
            "var total = 0\n"
            "for j in jobs {\n"
            "    total += await j\n"
            "}\n"
            "print(total)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "328350\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 100, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}

TEST(droppedFutureSurvivesGc) {  // 弃置的 Future 仍是其 G 的 root：MS_GC_STRESS 投毒 + 最小 young 下子 G 照常完成
  setEnv("MS_GC_STRESS", "1");
  setEnv("MS_GC_YOUNG_KB", "4");
  setEnv("MS_BG_WAIT_MS", "30000");
  GoRun g;
  goRunInit(&g,
            "func work(n) {\n"
            "    var s = \"\"\n"
            "    for i in range(n) {\n"
            "        s = \"${i}\"\n"
            "    }\n"
            "    return len(s)\n"
            "}\n"
            "for k in range(10) {\n"
            "    go work(1000)\n"
            "}\n"
            "print(\"spawned\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "spawned\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 11, msSchedCountState(g.vm.sched, MS_G_DEAD));  // 主 G + 10 子 G 全部跑完（收尾等待内）
  }
  setEnv("MS_GC_STRESS", "");
  setEnv("MS_GC_YOUNG_KB", "");
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
}

// 无限循环的后台 G（收尾截止用例脚本）
static const char* kSpinSrc =
    "go func() {\n"
    "    var n = 0\n"
    "    while true {\n"
    "        n += 1\n"
    "    }\n"
    "}()\n"
    "print(\"main done\")\n";

TEST(bgWaitDeadline) {  // MS_BG_WAIT_MS=200 + 无限循环子 G：msVmRun 于截止后返回；未设时主 G 结束即返回
  setEnv("MS_BG_WAIT_MS", "200");
  GoRun g;
  goRunInit(&g, kSpinSrc);
  EXPECT(ctx, g.ok);
  if (g.ok) {
    const ms_i64 t0 = platTimeMonotonicMs();
    msVmRun(&g.vm, &g.c);
    const ms_i64 dt = platTimeMonotonicMs() - t0;
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "main done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, dt >= 180);  // 宽松下界：截止前不返回（挂死由 ctest TIMEOUT 兜底）
  }
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
  GoRun g2;
  goRunInit(&g2, kSpinSrc);
  EXPECT(ctx, g2.ok);
  if (g2.ok) {
    msVmRun(&g2.vm, &g2.c);
    char* out = goOut(&g2);
    EXPECT_STREQ(ctx, "main done\n", out);
    free(out);
    EXPECT(ctx, !g2.vm.hasError);
    // 未设 MS_BG_WAIT_MS：主 G 结束即退出，子 G 未完成（仍 RUNNABLE——别的 worker
    // 可能已窃取并跑过一个时间片，故不断言让出计数）
    EXPECT_EQ(ctx, 1, msSchedCountState(g2.vm.sched, MS_G_RUNNABLE));
  }
  goRunFree(&g2);
}

TEST(bgWaitEarlyReturn) {  // MS_BG_WAIT_MS=5000 + 短命子 G：后台 G 全部结束后远早于截止返回
  setEnv("MS_BG_WAIT_MS", "5000");
  GoRun g;
  goRunInit(&g,
            "for k in range(5) {\n"
            "    go func() {\n"
            "        var s = 0\n"
            "        for i in range(100) {\n"
            "            s += i\n"
            "        }\n"
            "    }()\n"
            "}\n"
            "print(\"main done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    const ms_i64 t0 = platTimeMonotonicMs();
    msVmRun(&g.vm, &g.c);
    const ms_i64 dt = platTimeMonotonicMs() - t0;
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "main done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, dt < 4000);
    EXPECT_EQ(ctx, 6, msSchedCountState(g.vm.sched, MS_G_DEAD));
  }
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
}

TEST(awaitNonFuture) {  // await 非 Future 值直接返回该值（08 §4 容错）
  GoRun g;
  goRunInit(&g, "print(await 42)\nprint(await \"hi\")\nvar x = await nil\nprint(x is nil)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "42\nhi\ntrue\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(uncaughtIsolated) {  // G 内 uncaught：仅终止该 G——traceback 经钩子打印、Future FAILED、主 G 不受影响
  setEnv("MS_BG_WAIT_MS", "30000");
  GoRun g;
  goRunInit(&g, "var j = go func() { throw ValueError(\"boom\") }()\nprint(\"main continues\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "main continues\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);  // 主 G 无错：后台异常不传播
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "ValueError: boom") != NULL);
    EXPECT(ctx, strstr(trace, "Traceback (most recent call last):") != NULL);
    EXPECT(ctx, strstr(trace, "at go (t.ms:1)") != NULL);  // thunk 尾帧 = spawn 点
    free(trace);
    MsValue v;
    EXPECT(ctx, globalOf(&g.vm, "j", &v) && msIsFuture(&v));
    if (msIsFuture(&v)) {
      EXPECT_EQ(ctx, MS_FUT_FAILED, ((MsObjFuture*)v.as.obj)->state);  // C 层轮询 Future 终态
      EXPECT(ctx, msIsInstance(&((MsObjFuture*)v.as.obj)->err));
    }
  }
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
}

TEST(failedFutureReraise) {  // Future FAILED：await 时重抛同一异常，外层 catch 可捕获；主 G 存活
  GoRun g;
  goRunInit(&g,
            "var j = go func() { throw ValueError(\"boom\") }()\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught: ${e}\")\n"
            "}\n"
            "print(\"still alive\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught: ValueError: boom\nstill alive\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "ValueError: boom") != NULL);  // 子 G 死亡时已打印一次
    free(trace);
  }
  goRunFree(&g);
}

TEST(errorsIsolatedBetweenGs) {  // 两 G 各自 raise / 捕获互不串扰（错误槽按 G 换入换出）
  GoRun g;
  goRunInit(&g,
            "var j = go func() {\n"
            "    try {\n"
            "        throw ValueError(\"inner\")\n"
            "    } catch e {\n"
            "        return str(e)\n"
            "    }\n"
            "}()\n"
            "try {\n"
            "    throw TypeError(\"outer\")\n"
            "} catch e {\n"
            "    print(\"outer: ${e}\")\n"
            "}\n"
            "print(await j)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "outer: TypeError: outer\nValueError: inner\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(childArityErrorFails) {  // 实参错误在子 G 内以 ArgumentError 失败（thunk 走既有 OP_CALL 装配）
  GoRun g;
  goRunInit(&g,
            "func f(a, b) {\n"
            "    return a + b\n"
            "}\n"
            "var j = go f(1)\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught: ${e}\")\n"
            "}\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught: ArgumentError: f() expects at least 2 argument(s), got 1\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "ArgumentError: f() expects at least 2 argument(s), got 1") != NULL);
    free(trace);
  }
  goRunFree(&g);
}

TEST(preemptInterleave) {  // 两热循环 G（各自写己方计数、中点读对方）对方进度 > 0——让出生效（缺省 worker 数：含子 G
                           // 被窃走后"在途"的路径）
  GoRun g;
  goRunInit(&g,
            "var a = 0\n"
            "var b = 0\n"
            "var aSawB = -1\n"
            "var bSawA = -1\n"
            "var j = go func() {\n"
            "    for i in range(200000) {\n"
            "        b += 1\n"
            "        if b == 100000 {\n"
            "            bSawA = a\n"
            "        }\n"
            "    }\n"
            "}()\n"
            "for i in range(200000) {\n"
            "    a += 1\n"
            "    if a == 100000 {\n"
            "        aSawB = b\n"
            "    }\n"
            "}\n"
            "await j\n"
            "print(a, b, aSawB > 0, bSawA > 0)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "200000 200000 true true\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.sched->yieldCount >= 2);
  }
  goRunFree(&g);
}

TEST(goRequiresCall) {  // go 只作用于调用表达式（go x 编译错）；SPAWN 进入反汇编
  RunResult r = runSrc("var x = 1\ngo x\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
  RunResult r2 = runSrc("func f() {}\ngo f\n");
  EXPECT(ctx, !r2.compileOk);
  free(r2.out);
  AstArena arena;
  Chunk c;
  const bool okc = compileSrc("func f(a) {\n    return a\n}\nvar j = go f(1)\n", &c, &arena);
  EXPECT(ctx, okc);  // 正向分支不得静默跳过
  if (okc) {
    FILE* dis = tmpfile();
    compilerDisasm(&c, dis);
    char* text = slurpTmp(dis);
    EXPECT(ctx, strstr(text, "SPAWN") != NULL);
    free(text);
    chunkFree(&c);
  }
  astArenaDestroy(&arena);
}

TEST(deadGUpvaluesClosed) {  // 直写槽错误（MRO 冲突，不 unwind）留帧而死的后台 G：开放 upvalue
                             // 先闭合再回收栈——闭包仍读到 7
  GoRun g;
  goRunInit(&g,
            "var save = nil\n"
            "func work() {\n"
            "    var n = 7\n"
            "    save = func() { return n }\n"
            "    class X {\n"
            "    }\n"
            "    class Y {\n"
            "    }\n"
            "    class A : X, Y {\n"
            "    }\n"
            "    class B : Y, X {\n"
            "    }\n"
            "    class C : A, B {\n"
            "    }\n"
            "}\n"
            "var j = go work()\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught\")\n"
            "}\n"
            "print(save())\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught\n7\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "SyntaxError: cannot create a consistent MRO") != NULL);
    free(trace);
  }
  goRunFree(&g);
}

TEST(spawnSpread) {  // go f(*args)：末位 * 展开经 SPAWN 的 flags 位透传给 thunk 的 CALL
  GoRun g;
  goRunInit(&g,
            "func add(a, b) {\n"
            "    return a + b\n"
            "}\n"
            "var args = [3, 4]\n"
            "var j = go add(*args)\n"
            "print(await j)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "7\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(nestedSpawn) {  // 子 G 在自己的 dispatch 循环里再 spawn 孙 G（非主 G 中途切 G）；Future 经全局交回主 G
  GoRun g;
  goRunInit(&g,
            "var inner = nil\n"
            "var j = go func() {\n"
            "    inner = go func() { return 41 }()\n"
            "    return 1\n"
            "}()\n"
            "await j\n"
            "print(await inner)\n"
            "print(\"done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "41\ndone\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 2, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}

TEST(abandonedGeneratorSurvives) {  // 子 G 上创建的生成器在子 G 留帧而死后仍可在主 G 推进（协程挂起栈是独立副本）
  GoRun g;
  goRunInit(&g,
            "var co = nil\n"
            "func work() {\n"
            "    co = nums()\n"
            "    class X {\n"
            "    }\n"
            "    class Y {\n"
            "    }\n"
            "    class A : X, Y {\n"
            "    }\n"
            "    class B : Y, X {\n"
            "    }\n"
            "    class C : A, B {\n"
            "    }\n"
            "}\n"
            "func* nums() {\n"
            "    var n = 5\n"
            "    yield n\n"
            "    yield 6\n"
            "}\n"
            "var j = go work()\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught\")\n"
            "}\n"
            "print(next(co), next(co))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught\n5 6\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(cancelCaught) {  // runtime.cancel：目标 G 在 try 内的检查点收到 CancelledError（可捕获）；完成后 cancel 返回 false
  setEnv("MS_RUNTIME_DEBUG", "1");
  GoRun g;
  goRunInit(&g,
            "import \"runtime\"\n"
            "var j = go func() {\n"
            "    try {\n"
            "        var n = 0\n"
            "        while true {\n"
            "            n += 1\n"
            "        }\n"
            "        return \"not reached\"\n"
            "    } catch e {\n"
            "        return \"cancelled: ${e}\"\n"
            "    }\n"
            "}()\n"
            "print(runtime.cancel(j))\n"
            "await j\n"
            "print(await j)\n"
            "print(runtime.cancel(j))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "true\ncancelled: CancelledError: goroutine cancelled\nfalse\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  setEnv("MS_RUNTIME_DEBUG", "");
  goRunFree(&g);
}

TEST(cancelUncaught) {  // 未捕获的取消：Future FAILED(CancelledError)，主 G await 重抛可捕获
  setEnv("MS_RUNTIME_DEBUG", "1");
  GoRun g;
  goRunInit(&g,
            "import \"runtime\"\n"
            "var j = go func() {\n"
            "    var n = 0\n"
            "    while true {\n"
            "        n += 1\n"
            "    }\n"
            "}()\n"
            "print(runtime.cancel(j))\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"main caught: ${e}\")\n"
            "}\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "true\nmain caught: CancelledError: goroutine cancelled\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "CancelledError: goroutine cancelled") != NULL);
    free(trace);
  }
  setEnv("MS_RUNTIME_DEBUG", "");
  goRunFree(&g);
}

TEST(cancelAsyncFutureFalse) {  // cancel：async Future → false；已完成的 go-Future → false；非 Future → TypeError 槽
  MsVM vm;
  msVmInit(&vm);
  MsObjFuture* asyncFut = msFutureNew(&vm, MS_FUT_KIND_ASYNC);
  MsValue av = msValueObj(&asyncFut->head);
  EXPECT(ctx, msVmPush(&vm, av));  // GC root（分配 / 完成路径可触发回收）
  EXPECT(ctx, !msFutureCancel(&vm, &av));
  EXPECT(ctx, !vm.hasError);
  MsObjFuture* doneFut = msFutureNew(&vm, MS_FUT_KIND_GO);
  MsValue dv = msValueObj(&doneFut->head);
  EXPECT(ctx, msVmPush(&vm, dv));
  MsValue one = msValueInt(1);
  msFutureComplete(&vm, &vm.sched->workers[0], doneFut, &one);
  EXPECT(ctx, !msFutureCancel(&vm, &dv));
  MsValue notFut = msValueInt(3);
  EXPECT(ctx, !msFutureCancel(&vm, &notFut));
  EXPECT(ctx, vm.hasError && strncmp(vm.errMsg, "TypeError: cancel() expects a Future", 36) == 0);
  vm.hasError = false;
  msVmFree(&vm);
}

TEST(runtimeGate) {  // runtime 模块仅 MS_RUNTIME_DEBUG 非空时可导入（对外模块归 T036）
  setEnv("MS_RUNTIME_DEBUG", "");
  RunResult off = runSrc("print(\"before\")\nimport \"runtime\"\nprint(\"after\")\n");
  EXPECT(ctx, off.compileOk && off.hasError);
  EXPECT(ctx, strstr(off.err, "ImportError: module not found: runtime") != NULL);
  EXPECT_STREQ(ctx, "before\n", off.out);
  free(off.out);
  setEnv("MS_RUNTIME_DEBUG", "1");
  RunResult on = runSrc(
      "print(\"before\")\nimport \"runtime\"\nprint(type(runtime.goroutineStats))\n"
      "print(len(runtime.goroutineStats()) > 0)\nprint(\"after\")\n");
  EXPECT(ctx, on.compileOk && !on.hasError);
  EXPECT_STREQ(ctx, "before\nfunction\ntrue\nafter\n", on.out);
  free(on.out);
  setEnv("MS_RUNTIME_DEBUG", "");
}

TEST(cancelStraightLineCompletes) {  // 协作式取消：直线短代码的子 G 在投递前正常结束（入口检查点只递减预算、不判定）
  setEnv("MS_RUNTIME_DEBUG", "1");
  GoRun g;
  goRunInit(&g,
            "import \"runtime\"\n"
            "var j = go func() { return 42 }()\n"
            "print(runtime.cancel(j))\n"
            "print(await j)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "true\n42\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  setEnv("MS_RUNTIME_DEBUG", "");
  goRunFree(&g);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      perGErrorSlots,
      yieldLetsQueuedGRun,
      singleGNeverYields,
      deadlineForcesYield,
      bgWaitEnv,
      statsLine,
      yieldPreservesOuterCatch,
      waitChangeTimesOut,
      bytecodeGOnWorkerThread,
      spawnResult,
      spawnCalleeKinds,
      spawnStorm,
      droppedFutureSurvivesGc,
      bgWaitDeadline,
      bgWaitEarlyReturn,
      awaitNonFuture,
      uncaughtIsolated,
      failedFutureReraise,
      errorsIsolatedBetweenGs,
      childArityErrorFails,
      preemptInterleave,
      goRequiresCall,
      deadGUpvaluesClosed,
      spawnSpread,
      nestedSpawn,
      abandonedGeneratorSurvives,
      cancelCaught,
      cancelUncaught,
      cancelAsyncFutureFalse,
      runtimeGate,
      cancelStraightLineCompletes,
  };
  int total = (int)(sizeof(tests) / sizeof(tests[0]));
  for (int i = 0; i < total; i++) {
    if (only < 0 || only == i) {
      tests[i](&ctx);
    }
  }
  if (ctx.failures == 0) {
    printf("all tests passed\n");
  }
  return ctx.failures == 0 ? 0 : 1;
}
