// T028 调度器骨架与可增长栈单测：G 生命周期/换入换出/env → 可增长栈 → runq/窃取 → 线程池 → GC roots/死锁
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_young.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/slab.h"
#include "plat/plat_time.h"
#include "sched/sched.h"
#include "sched/stack.h"
#include "test_harness.h"

static void setEnv(const char* k, const char* v) {
#ifdef _MSC_VER
  char buf[64];
  snprintf(buf, sizeof(buf), "%s=%s", k, v);
  _putenv(buf);
#else
  setenv(k, v, 1);
#endif
}

// 假 G 记录器：fn 对计数器原子 +1（线程池下并发）；另记执行序（g->id）：槽位号经原子取号，并发下各写各槽、互不重叠
typedef struct FakeLog {
  PlatAtomic ran, runningSeen;
  int32_t order[16];
  PlatAtomic orderCount;
} FakeLog;

static void fakeLogInit(FakeLog* log) {
  platAtomicInit(&log->ran, 0);
  platAtomicInit(&log->runningSeen, 0);
  platAtomicInit(&log->orderCount, 0);
}

static void fakeFn(MsG* g) {
  FakeLog* log = g->arg;
  if (g->state == MS_G_RUNNING) {
    platAtomicAdd(&log->runningSeen, 1, memory_order_relaxed);
  }
  platAtomicAdd(&log->ran, 1, memory_order_relaxed);
  const int32_t idx = (int32_t)platAtomicAdd(&log->orderCount, 1, memory_order_relaxed);  // 返回旧值 = 本次槽位
  if (idx < 16) {
    log->order[idx] = g->id;
  }
}

static MsG* newFake(MsVM* vm, FakeLog* log) { return msGNew(vm->sched, fakeFn, log); }

static int32_t ran(const FakeLog* log) { return (int32_t)platAtomicLoad(&log->ran, memory_order_relaxed); }

TEST(gLifecycle) {  // 创建 → RUNNABLE；合法迁移；同态幂等；msVmFree 统一回收
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  EXPECT(ctx, s != NULL);
  EXPECT(ctx, vm.g != NULL && vm.g == s->mainG);
  EXPECT_EQ(ctx, MS_G_RUNNING, s->mainG->state);
  EXPECT_EQ(ctx, 0, s->mainG->id);  // 主 G id 为 0
  FakeLog log;
  fakeLogInit(&log);
  MsG* g = newFake(&vm, &log);
  EXPECT(ctx, g != NULL && g->fn == fakeFn && g->arg == &log);
  EXPECT_EQ(ctx, MS_G_RUNNABLE, g->state);
  EXPECT_EQ(ctx, 1, g->id);  // 首个新建 G 紧随主 G 编号
  EXPECT(ctx, g->stackMaxBytes == s->stackMaxBytes);
  EXPECT_EQ(ctx, 1, msSchedCountState(s, MS_G_RUNNABLE));
  msGSetState(s, g, MS_G_RUNNING);
  msGSetState(s, g, MS_G_WAITING);
  msGSetState(s, g, MS_G_RUNNABLE);
  msGSetState(s, g, MS_G_RUNNING);
  msGSetState(s, g, MS_G_DEAD);
  msGSetState(s, g, MS_G_DEAD);
  EXPECT_EQ(ctx, MS_G_DEAD, g->state);
  EXPECT_EQ(ctx, 0, msSchedCountState(s, MS_G_RUNNABLE));
  EXPECT(ctx, !msSchedStopping(s));  // 未启动线程池：观测面全零
  EXPECT_EQ(ctx, 0, msSchedSleepingCount(s));
  EXPECT_EQ(ctx, 0, msSchedStealCount(s));
  msVmFree(&vm);
}

TEST(gEnterLeave) {  // 寄存器换入换出（spec §2 不变式：活寄存器 ↔ ctx）
  MsVM vm;
  msVmInit(&vm);
  MsG* main = vm.g;
  bool pushed = msVmPush(&vm, msValueInt(11));
  EXPECT(ctx, pushed);
  MsG* f = msGNew(vm.sched, NULL, NULL);
  f->ctx.safepointBudget = 42;
  msGEnter(&vm, f);  // 主 G 换出（活寄存器 → main->ctx），f 换入
  EXPECT(ctx, vm.g == f);
  EXPECT(ctx, vm.stack == NULL && vm.stackTop == 0);  // f 无缓冲
  EXPECT_EQ(ctx, 42, vm.safepointBudget);
  EXPECT_EQ(ctx, 1, main->ctx.stackTop);
  EXPECT_EQ(ctx, 11, main->ctx.stack[0].as.i);
  msGEnter(&vm, main);  // 换回：f 换出，主 G 活寄存器复原
  EXPECT(ctx, vm.g == main);
  EXPECT_EQ(ctx, 1, vm.stackTop);
  EXPECT_EQ(ctx, 11, vm.stack[0].as.i);
  EXPECT_EQ(ctx, 42, f->ctx.safepointBudget);
  EXPECT(ctx, f->ctx.stack == NULL);
  msGLeave(&vm);
  EXPECT(ctx, vm.g == NULL && vm.stack == NULL && vm.stackTop == 0 && vm.frames == NULL);
  EXPECT_EQ(ctx, 1, main->ctx.stackTop);
  EXPECT_EQ(ctx, 11, main->ctx.stack[0].as.i);
  msGEnter(&vm, main);  // worker 实路径：vm->g == NULL 时 enter 不经内层 leave 直接换入
  EXPECT(ctx, vm.g == main && vm.stackTop == 1);
  msGLeave(&vm);
  msVmFree(&vm);  // vm.g == NULL：msSchedFree 直接释放 main->ctx 缓冲
}

TEST(workerCountEnv) {  // MS_SCHED_WORKERS：缺省 min(cpu, 8)；十进制 ≥1；非法回落；上限 64
  const int32_t cpu = platCpuCount();
  const int32_t def = cpu < MS_SCHED_DEFAULT_MAX ? cpu : MS_SCHED_DEFAULT_MAX;
  const char* keys[] = {"", "2", "0", "abc", "2x", "-1", "999", " 2"};
  const int32_t want[] = {-1, 2, -1, -1, -1, -1, MS_SCHED_MAX_WORKERS, -1};  // -1 = 缺省
  for (int i = 0; i < 8; i++) {
    setEnv("MS_SCHED_WORKERS", keys[i]);
    MsVM vm;
    msVmInit(&vm);
    EXPECT_EQ(ctx, want[i] < 0 ? def : want[i], vm.sched->workerCount);
    msVmFree(&vm);
  }
  setEnv("MS_SCHED_WORKERS", "");
}

TEST(nurseryShared) {  // T028 per-worker nursery 槽位：全部 = heap->youngA（身份句柄；分区归 T029，spec §6）
  setEnv("MS_SCHED_WORKERS", "3");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  EXPECT_EQ(ctx, 3, vm.sched->workerCount);
  for (int i = 0; i < 3; i++) {
    EXPECT(ctx, vm.sched->workers[i].nursery == (void*)vm.heap->youngA);
  }
  msVmFree(&vm);
}

TEST(stackMaxEnv) {  // MS_STACK_MAX：十进制字节；< 16KB（两块初始缓冲之和）、超槽容量上限或非法回落 1GB
  // 槽上限 = INT32_MAX/4 槽（536870911）× sizeof(MsValue)：恰在上限接受，上限 +1 回落
  const char* keys[] = {
      "",           "65536", "16384", "16383", "abc", "-1", "12x", " 65536", "99999999999999999999999", "21474836440",
      "21474836441"};
  const size_t want[] = {MS_STACK_MAX_BYTES,
                         65536,
                         16384,
                         MS_STACK_MAX_BYTES,
                         MS_STACK_MAX_BYTES,
                         MS_STACK_MAX_BYTES,
                         MS_STACK_MAX_BYTES,
                         MS_STACK_MAX_BYTES,
                         MS_STACK_MAX_BYTES,
                         21474836440ULL,
                         MS_STACK_MAX_BYTES};
  for (int i = 0; i < 11; i++) {
    setEnv("MS_STACK_MAX", keys[i]);
    MsVM vm;
    msVmInit(&vm);
    EXPECT_EQ(ctx, (long long)want[i], (long long)vm.sched->stackMaxBytes);
    msVmFree(&vm);
  }
  setEnv("MS_STACK_MAX", "");
}

TEST(stackMigration) {  // 深递归 + 开放 upvalue 跨多次 ×2 迁移后仍有效；容量证明确已增长
  int32_t cap = 0;
  RunResult r = runSrcStackCap(
      "func deep(n) {\n"
      "    if n == 0 { return 0 }\n"
      "    return 1 + deep(n - 1)\n"
      "}\n"
      "func outer() {\n"
      "    var x = 7\n"
      "    var get = func() { return x }\n"  // x 开放捕获：location 指栈槽
      "    var d = deep(3000)\n"             // 多次扩容 → 重定基
      "    print(get() + d)\n"
      "}\n"
      "outer()\n",
      &cap);
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT(ctx, strstr(r.out, "3007") != NULL);
  EXPECT(ctx, (size_t)cap * sizeof(MsValue) > MS_STACK_START_BYTES);
  free(r.out);
}

TEST(stackLimitCatchable) {  // 注入 64KB 预算 → 深递归溢出 → 真实异常可 catch，之后续跑
  setEnv("MS_STACK_MAX", "65536");
  RunResult r = runSrc(
      "func deep(n) {\n"
      "    if n == 0 { return 0 }\n"
      "    return 1 + deep(n - 1)\n"
      "}\n"
      "try { deep(100000) } catch e { print(\"caught: \" + e.str()) }\n"
      "print(\"after\")\n");
  setEnv("MS_STACK_MAX", "");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT(ctx, strstr(r.out, "caught: StackOverflowError: goroutine stack exceeds 65536 bytes") != NULL);
  EXPECT(ctx, strstr(r.out, "after") != NULL);
  free(r.out);
}

TEST(stackReserveParked) {          // parked G 显式分配值栈：8KB 起步、按需倍增、预算外 0
  setEnv("MS_STACK_MAX", "16384");  // 两块初始缓冲恰为预算
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_STACK_MAX", "");
  MsG* g = msGNew(vm.sched, NULL, NULL);
  const int32_t start = (int32_t)(MS_STACK_START_BYTES / sizeof(MsValue));  // 首块槽数（x64 MsValue 40B：204）
  int32_t cap = msGStackReserve(g, 4);
  EXPECT(ctx, cap >= 4 && g->ctx.stack != NULL && g->ctx.stackCap == cap);
  int32_t cap2 = msGStackReserve(g, start + 1);  // 越过首块 → 倍增到 2 × start 槽（2 × 8KB 恰在预算内）
  EXPECT_EQ(ctx, start * 2, cap2);
  EXPECT(ctx, g->ctx.stackTop == 0);  // 仅分配，不改栈顶
  int32_t over = msGStackReserve(g, start * 2 + 1);
  EXPECT_EQ(ctx, 0, over);  // 4 × 8KB > 16KB 预算 → 0
  over = msGStackReserve(g, INT32_MAX);
  EXPECT_EQ(ctx, 0, over);  // 调用方可控 slots：倍增溢出守卫 → 0
  msVmFree(&vm);
}

// T028：stackOverflowInsideGenerator 的预算窗口按 x64 槽几何推算——布局漂移须编译期炸出而非空过
_Static_assert(sizeof(MsValue) == 40 && sizeof(MsFrame) == 40,
               "stackOverflowInsideGenerator budget window assumes x64 slot geometry");

TEST(stackOverflowInsideGenerator) {  // 帧预算恰在生成器恢复的帧压入处溢出（可 catch）→ 协程原样留 SUSPENDED，再恢复
                                      // upvalue 不失同步
  // 几何相关（无法去几何化）：溢出须恰好落在恢复期 msGFramePush。帧数组首块 = 8KB / sizeof(MsFrame)（x64：204 帧）；
  // dive(D) 共 D+1 帧，模块帧 + D+1 = 首块 恰满 → 生成器帧压入即首个需扩容者。预算 40960 须落在
  // [值栈 816 槽 + 帧 204, 值栈 816 槽 + 帧 408) = [40800, 48960)：递归峰值（2×203 + 模块局部）迫使值栈长到 816 槽，
  // 帧数组倍增到 408 却放不下。深度过大（如 100000）则在到达 next(g) 前即溢出、生成器未被恢复——测不到本缺陷
  const int32_t depth = (int32_t)(MS_STACK_START_BYTES / sizeof(MsFrame)) - 2;  // x64：202
  char src[512];
  snprintf(src, sizeof(src),
           "func gen() {\n"
           "    var x = 1\n"
           "    var inc = func() { x = x + 10 }\n"  // x：生成器帧局部，被闭包捕获（挂起闭合 / 恢复重联）
           "    yield inc\n"
           "    yield x\n"
           "}\n"
           "func dive(n) {\n"
           "    if n == 0 { return next(g) }\n"
           "    return dive(n - 1)\n"
           "}\n"
           "var g = gen()\n"
           "var inc = next(g)\n"
           "try {\n"
           "    var d = dive(%d)\n"
           "    print(d)\n"
           "} catch e {\n"
           "    print(\"caught\")\n"
           "}\n"
           "inc()\n"
           "print(next(g))\n",
           depth);
  setEnv("MS_STACK_MAX", "40960");
  RunResult r = runSrc(src);
  setEnv("MS_STACK_MAX", "");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "caught\n11\n", r.out);  // 重联后压帧失败（旧序）为 "caught\n1\n"：x 槽与闭包失同步
  free(r.out);
}

TEST(stackOverflowCaughtAtEveryBudget) {  // 溢出点落在哪类 push 均可
                                          // catch：忽略返回值（PRE_DISPATCH）与显式出口（dispatchExit）
  // 溢出恒落在每层首个被尝试的 push（栈容量 204·2^k 槽，对齐关系与预算无关）：普通 deep 落在忽略返回值的
  // LOAD_LOCAL/LOAD_CONST 上，测不到显式出口的缺口；体首为 CLOSURE 的变体（fn/cl 压栈失败即 goto dispatchExit）
  // 则各预算均落在显式出口上——两脚本 × 各预算共同覆盖。
  // 再验证义务：脚本 1 今日落在显式出口 push 上；编译器局部槽分配变更可把它挪到忽略返回值的 push 上而令该覆盖
  // 静默丢失（用例仍过）——编译器变更后须重跑红检（临时去掉 dispatchExit 块，脚本 1 应在各预算均未捕获）
  static const char* const kScripts[] = {
      "func deep(n) {\n"
      "    if n == 0 { return 0 }\n"
      "    return 1 + deep(n - 1)\n"
      "}\n",
      "func deep(n) {\n"
      "    var f = func() { return n }\n"  // 体首 CLOSURE：显式出口
      "    if n == 0 { return 0 }\n"
      "    return deep(n - 1) + 1\n"
      "}\n",
  };
  static const char* const kTail = "try { deep(100000) } catch e { print(\"caught: \" + e.str()) }\nprint(\"after\")\n";
  static const char* const kBudgets[] = {"16384", "24576", "32768", "49152", "65536", "98304", "131072"};
  char src[512];
  for (size_t s = 0; s < sizeof(kScripts) / sizeof(kScripts[0]); s++) {
    snprintf(src, sizeof(src), "%s%s", kScripts[s], kTail);
    for (size_t b = 0; b < sizeof(kBudgets) / sizeof(kBudgets[0]); b++) {
      setEnv("MS_STACK_MAX", kBudgets[b]);
      RunResult r = runSrc(src);
      setEnv("MS_STACK_MAX", "");
      if (r.hasError || strstr(r.out, "caught") == NULL) {  // 失败定位（EXPECT 仅报行号）
        fprintf(stderr, "  [script %u, MS_STACK_MAX=%s] hasError=%d out=[%s]\n", (unsigned)s, kBudgets[b],
                (int)r.hasError, r.out);
      }
      EXPECT(ctx, r.compileOk && !r.hasError);
      EXPECT(ctx, strstr(r.out, "caught: StackOverflowError") != NULL);
      EXPECT(ctx, strstr(r.out, "after") != NULL);
      free(r.out);
    }
  }
}

TEST(traceCappedOnDeepOverflow) {  // 远超上限的深溢出：trace 仅记最内 MS_EXC_TRACE_MAX_FRAMES 帧 + 1 条省略条目（caught
                                   // 异常同样封顶）
  setEnv("MS_STACK_MAX", "4194304");  // 4MB：数万帧（未封顶实测 52224 条）
  RunResult r = runSrc(
      "func f() { return f() }\n"
      "try { f() } catch e { print(len(e.trace)) }\n"
      "print(\"caught\")\n");
  setEnv("MS_STACK_MAX", "");
  char want[32];
  snprintf(want, sizeof(want), "%d\ncaught\n", MS_EXC_TRACE_MAX_FRAMES + 1);
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, want, r.out);
  free(r.out);
}

TEST(runqFifo) {  // 投 3 假 G → 执行序 = 入队序；执行后 DEAD、owner = 运行它的 worker
  MsVM vm;
  msVmInit(&vm);
  MsM* m0 = &vm.sched->workers[0];
  FakeLog log;
  fakeLogInit(&log);
  MsG* gs[3];
  for (int i = 0; i < 3; i++) {
    gs[i] = newFake(&vm, &log);
    msSchedRunqPush(m0, gs[i]);
  }
  EXPECT_EQ(ctx, 3, msSchedRunqLen(m0));
  for (int i = 0; i < 3; i++) {
    msWorkerRun(m0, msSchedRunqPop(m0));
  }
  EXPECT_EQ(ctx, 0, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 3, ran(&log));
  for (int i = 0; i < 3; i++) {
    EXPECT(ctx, log.order[i] == gs[i]->id);
    EXPECT_EQ(ctx, MS_G_DEAD, gs[i]->state);
    EXPECT(ctx, gs[i]->owner == m0);
  }
  msVmFree(&vm);
}

TEST(stealHalf) {  // 两 worker 不起线程：m0 投 4 → m1 偷得 2；余 2 再偷得 1；全空偷 0；len 1 / 3 各偷 1（≥1、向下取整）
  setEnv("MS_SCHED_WORKERS", "2");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  MsM* m0 = &s->workers[0];
  MsM* m1 = &s->workers[1];
  FakeLog log;
  fakeLogInit(&log);
  for (int i = 0; i < 4; i++) {
    msSchedRunqPush(m0, newFake(&vm, &log));
  }
  int32_t n = msSchedSteal(m1);
  EXPECT_EQ(ctx, 2, n);
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m1));
  n = msSchedSteal(m1);
  EXPECT_EQ(ctx, 1, n);  // len 2 → 偷 1（≥1）
  EXPECT_EQ(ctx, 1, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 2, msSchedStealCount(s));
  msSchedRunqPop(m0);
  n = msSchedSteal(m1);
  EXPECT_EQ(ctx, 0, n);  // 全空
  EXPECT_EQ(ctx, 2, msSchedStealCount(s));
  EXPECT_EQ(ctx, 3, msSchedRunqLen(m1));
  for (int i = 0; i < 3; i++) {
    msWorkerRun(m1, msSchedRunqPop(m1));
  }
  EXPECT_EQ(ctx, 3, ran(&log));
  msSchedRunqPush(m0, newFake(&vm, &log));
  n = msSchedSteal(m1);
  EXPECT_EQ(ctx, 1, n);  // len 1 → 偷 1（≥1）
  EXPECT_EQ(ctx, 0, msSchedRunqLen(m0));
  for (int i = 0; i < 3; i++) {
    msSchedRunqPush(m0, newFake(&vm, &log));
  }
  n = msSchedSteal(m1);
  EXPECT_EQ(ctx, 1, n);  // len 3 → 偷 1（向下取整）
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m1));
  EXPECT_EQ(ctx, 4, msSchedStealCount(s));
  msVmFree(&vm);
}

TEST(globalFifo) {  // 全局 runq FIFO；无线程时唤醒为空操作；首块满后压缩 / 倍增仍保序
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  FakeLog log;
  fakeLogInit(&log);
  MsG* gs[3];
  for (int i = 0; i < 3; i++) {
    gs[i] = newFake(&vm, &log);
    msSchedEnqueue(s, gs[i]);
  }
  EXPECT_EQ(ctx, 3, msSchedGlobalLen(s));
  for (int i = 0; i < 3; i++) {
    MsG* g = msSchedGlobalPop(s);
    EXPECT(ctx, g == gs[i]);
  }
  EXPECT_EQ(ctx, 0, msSchedGlobalLen(s));
  MsG* none = msSchedGlobalPop(s);
  EXPECT(ctx, none == NULL);
  MsG* fill[64];  // 首块容量 64（globalPushLocked 初值）
  for (int i = 0; i < 64; i++) {
    fill[i] = newFake(&vm, &log);
    msSchedEnqueue(s, fill[i]);
  }
  EXPECT_EQ(ctx, 64, msSchedGlobalLen(s));
  MsG* head = msSchedGlobalPop(s);
  EXPECT(ctx, head == fill[0]);
  MsG* more[2];
  for (int i = 0; i < 2; i++) {
    more[i] = newFake(&vm, &log);
    msSchedEnqueue(s, more[i]);  // 首投：tail == cap 且 head > 0 → memmove 压缩；次投：head == 0 → 倍增
  }
  EXPECT_EQ(ctx, 65, msSchedGlobalLen(s));
  for (int i = 1; i < 64; i++) {
    MsG* g = msSchedGlobalPop(s);
    EXPECT(ctx, g == fill[i]);
  }
  for (int i = 0; i < 2; i++) {
    MsG* g = msSchedGlobalPop(s);
    EXPECT(ctx, g == more[i]);
  }
  EXPECT_EQ(ctx, 0, msSchedGlobalLen(s));
  msVmFree(&vm);
}

TEST(runqSpill) {  // 本地 runq 满（256）再投 1 → 旧半队 128 溢入全局
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  MsM* m0 = &s->workers[0];
  FakeLog log;
  fakeLogInit(&log);
  MsG* first = newFake(&vm, &log);
  msSchedRunqPush(m0, first);
  for (int i = 1; i < MS_RUNQ_CAP + 1; i++) {
    msSchedRunqPush(m0, newFake(&vm, &log));
  }
  EXPECT_EQ(ctx, MS_RUNQ_CAP / 2 + 1, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, MS_RUNQ_CAP / 2, msSchedGlobalLen(s));
  MsG* g = msSchedGlobalPop(s);
  EXPECT(ctx, g == first);  // 旧半队按序溢入：队首 = 首个创建的 G
  msVmFree(&vm);
}

TEST(runqWrap) {  // 满 256 逐个弹出：第 256 次触发 head ≥ cap 同步回绕（head / tail 同减 cap）；回绕后再投 2 仍 FIFO
  MsVM vm;
  msVmInit(&vm);
  MsM* m0 = &vm.sched->workers[0];
  FakeLog log;
  fakeLogInit(&log);
  MsG* gs[MS_RUNQ_CAP];
  for (int i = 0; i < MS_RUNQ_CAP; i++) {
    gs[i] = newFake(&vm, &log);
    msSchedRunqPush(m0, gs[i]);
  }
  EXPECT_EQ(ctx, MS_RUNQ_CAP, msSchedRunqLen(m0));
  for (int i = 0; i < MS_RUNQ_CAP; i++) {
    MsG* g = msSchedRunqPop(m0);
    EXPECT(ctx, g == gs[i]);
  }
  EXPECT_EQ(ctx, 0, msSchedRunqLen(m0));
  MsG* tail[2];
  for (int i = 0; i < 2; i++) {
    tail[i] = newFake(&vm, &log);
    msSchedRunqPush(m0, tail[i]);
  }
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m0));
  for (int i = 0; i < 2; i++) {
    MsG* g = msSchedRunqPop(m0);
    EXPECT(ctx, g == tail[i]);
  }
  EXPECT_EQ(ctx, 0, msSchedRunqLen(m0));
  msVmFree(&vm);
}

enum { WAIT_SLEEPING = -1 };  // waitCount 的 st 实参：统计休眠 worker 数（非 G 状态计数）

// 等待调度器计数达标（墙钟上限 maxMs 毫秒；单测等线程就位。Sleep(1) 的真实粒度由平台决定，超时不可按迭代数折算）。
// st = G 状态 → 处于该状态的 G 数；WAIT_SLEEPING → 休眠 worker 数
static bool waitCount(MsSched* s, int32_t st, int32_t target, int32_t maxMs) {
  const ms_i64 deadline = platTimeMonotonicMs() + maxMs;
  for (;;) {
    const int32_t n = st < 0 ? msSchedSleepingCount(s) : msSchedCountState(s, (MsGState)st);
    if (n >= target) {
      return true;
    }
    if (platTimeMonotonicMs() >= deadline) {
      return false;
    }
    platThreadSleepMs(1);
  }
}

TEST(startStopIdle) {  // Start → N-1 个 worker 全部 park → Stop 干净 join；重复 3 轮
  setEnv("MS_SCHED_WORKERS", "4");
  for (int round = 0; round < 3; round++) {
    MsVM vm;
    msVmInit(&vm);
    MsSched* s = vm.sched;
    EXPECT_EQ(ctx, 4, s->workerCount);
    EXPECT_EQ(ctx, 0, s->started);
    msSchedStart(s);
    EXPECT_EQ(ctx, 4, s->started);
    EXPECT(ctx, waitCount(s, WAIT_SLEEPING, 3, 5000));  // 3 个线程 worker 全部 park
    EXPECT_EQ(ctx, 3, msSchedSleepingCount(s));
    msSchedStop(s);
    EXPECT(ctx, msSchedStopping(s));
    for (int i = 1; i < 4; i++) {
      EXPECT(ctx, s->workers[i].thread == NULL);
    }
    msVmFree(&vm);
  }
  setEnv("MS_SCHED_WORKERS", "");
}

TEST(poolRunsFakeGs) {  // 线程池真跑：4 worker（3 线程）从全局 runq 取 16 个假 G 执行至 DEAD
  setEnv("MS_SCHED_WORKERS", "4");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  FakeLog log;
  fakeLogInit(&log);
  msSchedStart(s);
  EXPECT(ctx, waitCount(s, WAIT_SLEEPING, 3,
                        5000));  // 先等 3 个线程 worker 全部 park：后续入队须经 signal 唤醒（丢唤醒可检出）
  for (int i = 0; i < 16; i++) {
    msSchedEnqueue(s, newFake(&vm, &log));
  }
  EXPECT(ctx, waitCount(s, MS_G_DEAD, 16, 10000));
  EXPECT_EQ(ctx, 16, msSchedCountState(s, MS_G_DEAD));  // 主 G 仍 RUNNING，不计入
  EXPECT_EQ(ctx, 16, ran(&log));
  EXPECT_EQ(ctx, 16, (int32_t)platAtomicLoad(&log.runningSeen, memory_order_relaxed));
  msSchedStop(s);
  msVmFree(&vm);
}

TEST(findWorkOrder) {  // 本地 → 全局 → 窃取；全空 → NULL
  setEnv("MS_SCHED_WORKERS", "2");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  MsM* m0 = &s->workers[0];
  MsM* m1 = &s->workers[1];
  FakeLog log;
  fakeLogInit(&log);
  MsG* local = newFake(&vm, &log);
  MsG* glob = newFake(&vm, &log);
  msSchedRunqPush(m0, local);
  msSchedEnqueue(s, glob);
  MsG* g = msSchedFindWork(m0);
  EXPECT(ctx, g == local);  // 本地优先
  g = msSchedFindWork(m0);
  EXPECT(ctx, g == glob);  // 其次全局
  g = msSchedFindWork(m0);
  EXPECT(ctx, g == NULL);  // 全空
  MsG* victim = newFake(&vm, &log);
  msSchedRunqPush(m0, victim);
  g = msSchedFindWork(m1);
  EXPECT(ctx, g == victim);  // m1 本地/全局皆空 → 窃取 m0
  g = msSchedFindWork(m1);
  EXPECT(ctx, g == NULL);
  msVmFree(&vm);
}

TEST(deadlockDetect) {  // spec §3：无 RUNNABLE/RUNNING ∧ 全员 WAITING/SLEEPING ∧ eventsPending == 0
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  MsG* g1 = msGNew(s, NULL, NULL);
  MsG* g2 = msGNew(s, NULL, NULL);
  EXPECT(ctx, !msSchedDeadlocked(s));  // 主 G RUNNING + 两 RUNNABLE
  msGSetState(s, g1, MS_G_RUNNING);
  msGSetState(s, g1, MS_G_WAITING);
  msGSetState(s, g2, MS_G_RUNNING);
  msGSetState(s, g2, MS_G_SLEEPING);
  EXPECT(ctx, !msSchedDeadlocked(s));  // 主 G 仍 RUNNING
  msGSetState(s, s->mainG, MS_G_WAITING);
  EXPECT(ctx, msSchedDeadlocked(s));  // 全员等待且无事件源
  s->eventsPending = 1;
  EXPECT(ctx, !msSchedDeadlocked(s));  // 有待办事件（定时器/IO）：非死锁
  s->eventsPending = 0;
  msGSetState(s, g2, MS_G_RUNNABLE);
  EXPECT(ctx, !msSchedDeadlocked(s));  // 有就绪 G
  msVmFree(&vm);
}

TEST(workersConsistent) {  // 同一脚本在 1/2/4/8 worker 下输出逐字一致（真线程启停，经 msVmRun → msSchedMain）
  static const char* kSrc =
      "func counter() {\n"
      "    var n = 0\n"
      "    return func() { n += 1; return n }\n"
      "}\n"
      "var c = counter()\n"
      "var total = 0\n"
      "for i in range(50) { total += c() }\n"
      "print(total, c())\n"
      "var xs = [3, 1, 2]\n"
      "xs.sort()\n"
      "print(xs)\n";
  const char* ks[] = {"1", "2", "4", "8"};
  char* outs[4] = {NULL, NULL, NULL, NULL};
  for (int i = 0; i < 4; i++) {
    setEnv("MS_SCHED_WORKERS", ks[i]);
    RunResult r = runSrc(kSrc);
    outs[i] = r.out;
    EXPECT(ctx, r.compileOk && !r.hasError);
  }
  setEnv("MS_SCHED_WORKERS", "");
  for (int i = 1; i < 4; i++) {
    EXPECT_STREQ(ctx, outs[0], outs[i]);
  }
  for (int i = 0; i < 4; i++) {
    free(outs[i]);
  }
}

// backgroundWaitPolicy 专用前端：scan → parse → bind → compile（同 run_src_drive.h 之序），VM 由调用方接管——
// 须在 run 前布置后台 G 与退出策略。false = 编译失败（arena 已清）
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

static void slowFn(MsG* g) {  // 后台 G 替身：先占住 worker 200ms 再按假 G 记账
  platThreadSleepMs(200);
  fakeFn(g);
}

TEST(backgroundWaitPolicy) {  // backgroundWaitMs > 0：主 G 结束后退出策略循环须跑完已入队的后台 G（≤ 0
                              // 则弃置），msVmRun 方返回
  setEnv("MS_SCHED_WORKERS", "4");
  AstArena arena;
  Chunk c;
  const bool ok = compileSrc("print(\"main\")\n", &c, &arena);
  EXPECT(ctx, ok);
  if (!ok) {
    setEnv("MS_SCHED_WORKERS", "");
    return;
  }
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  s->backgroundWaitMs = 1;
  FakeLog log;
  fakeLogInit(&log);
  msSchedEnqueue(s, msGNew(s, slowFn, &log));
  FILE* f = tmpfile();
  vm.out = f;
  msVmRun(&vm, &c);
  EXPECT(ctx, !vm.hasError);
  char* out = slurpTmp(f);
  EXPECT_STREQ(ctx, "main\n", out);
  free(out);
  EXPECT_EQ(ctx, 1, ran(&log));
  EXPECT_EQ(ctx, 2, msSchedCountState(s, MS_G_DEAD));  // 主 G + 慢 G（经 msSchedMain：主 G 终态 DEAD）
  msVmFree(&vm);
  chunkFree(&c);
  astArenaDestroy(&arena);
}

TEST(waitChangeWakesAmongParked) {  // 主循环在 msSchedWaitChange 等待、空闲 worker 先于它 park：G
                                    // 完成的唤醒必须到达主循环（被空闲 worker 吃掉即挂死）
  setEnv("MS_SCHED_WORKERS", "4");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  FakeLog log;
  fakeLogInit(&log);
  msSchedStart(s);
  msSchedEnqueue(s, msGNew(s, slowFn, &log));
  // 先等稳定事实再等 park：若 worker 在出队至置 RUNNING 之间被抢占，其余 worker 已入睡而 G 尚非 RUNNING——此时 sleeping
  // 可先达标
  EXPECT(ctx, waitCount(s, MS_G_RUNNING, 2, 5000));  // 慢 G 已在某 worker 上 RUNNING（约 200ms 不变）+ 未跑的主 G
  EXPECT(ctx, waitCount(s, WAIT_SLEEPING, 2, 5000));  // 其余 2 个 worker 先于本线程入睡
  MsM* m0 = &s->workers[0];
  const int32_t seen = msSchedWaitChange(m0, 0);  // 本线程扮演主循环：须睡到慢 G 完成；唤醒丢失则挂死（ctest TIMEOUT）
  EXPECT_EQ(ctx, 1, seen);
  EXPECT_EQ(ctx, 1, ran(&log));
  msSchedStop(s);
  msVmFree(&vm);
}

TEST(multiGRoots) {  // 两 parked G 各持 young 串 → minor（FORWARD 原地修正）+ full GC 后均保活；MS_GC_STRESS
                     // 投毒使漏扫必红
  setEnv("MS_GC_STRESS", "1");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_GC_STRESS", "");
  MsG* g1 = msGNew(vm.sched, NULL, NULL);
  MsG* g2 = msGNew(vm.sched, NULL, NULL);
  int32_t cap1 = msGStackReserve(g1, 4);
  EXPECT(ctx, cap1 >= 4);
  int32_t cap2 = msGStackReserve(g2, 4);
  EXPECT(ctx, cap2 >= 4);
  MsObjString* a = msObjStringNew(&vm, "alpha", 5);
  MsObjString* b = msObjStringNew(&vm, "beta", 4);
  EXPECT(ctx, a != NULL && b != NULL);
  g1->ctx.stack[0] = msValueObj(&a->head);
  g1->ctx.stackTop = 1;
  g2->ctx.stack[0] = msValueObj(&b->head);
  g2->ctx.stackTop = 1;
  gcMinor(&vm);
  EXPECT(ctx, msIsString(&g1->ctx.stack[0]) && memcmp(((MsObjString*)g1->ctx.stack[0].as.obj)->bytes, "alpha", 5) == 0);
  EXPECT(ctx, msIsString(&g2->ctx.stack[0]) && memcmp(((MsObjString*)g2->ctx.stack[0].as.obj)->bytes, "beta", 4) == 0);
  gcCollectAll(&vm);
  EXPECT(ctx, msIsString(&g1->ctx.stack[0]) && memcmp(((MsObjString*)g1->ctx.stack[0].as.obj)->bytes, "alpha", 5) == 0);
  EXPECT(ctx, msIsString(&g2->ctx.stack[0]) && memcmp(((MsObjString*)g2->ctx.stack[0].as.obj)->bytes, "beta", 4) == 0);
  msVmFree(&vm);
}

TEST(multiGRootsFrameAndUpvalues) {  // parked G 的帧字段（closure/defers）与开放 upvalue 链作 root：minor 原地修正 +
                                     // full GC 保活；
  // MS_GC_STRESS 投毒。断言只读对象自身字段且逐级短路守护——漏扫路径（红检）下指针为毒值时只报 FAIL、不解引用
  setEnv("MS_GC_STRESS", "1");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_GC_STRESS", "");
  MsG* g = msGNew(vm.sched, NULL, NULL);
  int32_t cap = msGStackReserve(g, 4);
  EXPECT(ctx, cap >= 4);
  MsObjString* ds = msObjStringNew(&vm, "deferred", 8);
  MsObjString* os = msObjStringNew(&vm, "opened", 6);
  MsObjList* defers = msObjListNew(&vm);
  bool defersPushed = ds != NULL && defers != NULL && msObjListPush(&vm, defers, msValueObj(&ds->head));
  EXPECT(ctx, ds != NULL && os != NULL && defersPushed);
  g->ctx.stack[0] = msValueObj(&os->head);  // 开放 upvalue 所指栈槽
  g->ctx.stackTop = 1;
  // slab upvalue：old 性质不复制——minor 不回收，仅 major 清扫回池（覆写首字 + 清 in-use 位）；分配器不初始化载荷
  MsObjUpvalue* openUpv = (MsObjUpvalue*)msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  openUpv->next = NULL;
  openUpv->location = &g->ctx.stack[0];
  openUpv->closed = msValueNil();
  g->ctx.openUpvalues = openUpv;  // 仅经链可达（闭包不得引用它——否则链漏扫被闭包路径掩盖）
  Chunk chunk;                    // 闭包构造与标记只读 nUpvalues（零态 chunk 余字段不参与）
  memset(&chunk, 0, sizeof(chunk));
  chunk.nUpvalues = 1;
  MsObjFunction* fn = msObjFunctionNew(&vm, &chunk, 0, NULL);
  bool fnRooted = fn != NULL && msVmPush(&vm, msValueObj(&fn->head));  // 比对基准：fn 另落主 G 栈 root
  EXPECT(ctx, fnRooted);
  const int32_t fnSlot = vm.stackTop - 1;
  MsObjClosure* clo = msObjClosureNew(&vm, fn);
  MsObjUpvalue* captured = (MsObjUpvalue*)msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, clo != NULL && captured != NULL);
  captured->next = NULL;
  captured->location = NULL;  // 无所指槽：标记不穿透（msObjUpvalueMarkChildren 自带 NULL 守卫）；仅经闭包可达
  captured->closed = msValueNil();
  clo->upvalues[0] = captured;
  const size_t cloSize = clo->head.size;  // 闭包无 upvalue 计数字段（长度 = fn->chunk->nUpvalues）：占位字节数随头保留
  MsFrame frame;
  memset(&frame, 0, sizeof(frame));
  frame.closure = clo;
  frame.defers = defers;
  g->ctx.frames = malloc(sizeof(MsFrame));  // msSchedFree 释放；堆对象随 gcHeapFree
  EXPECT(ctx, g->ctx.frames != NULL);
  g->ctx.frames[0] = frame;
  g->ctx.frameCount = g->ctx.frameCap = 1;
  for (int phase = 0; phase < 2; phase++) {  // 0：gcMinor（FORWARD 原地修正）；1：gcCollectAll（major 清扫后保活）
    if (phase == 0) {
      gcMinor(&vm);
    } else {
      gcCollectAll(&vm);
    }
    MsObjList* dl = (MsObjList*)g->ctx.frames[0].defers;
    MsObjClosure* cl = (MsObjClosure*)g->ctx.frames[0].closure;
    MsObjUpvalue* chain = (MsObjUpvalue*)g->ctx.openUpvalues;
    // 守护序：先验不穿透的字段（类型 / 计数 / 槽地址），成立才经其解引用
    bool deferOk = dl->head.type == MS_OBJ_LIST && dl->count == 1 &&
                   memcmp(((MsObjString*)dl->items[0].as.obj)->bytes, "deferred", 8) == 0;
    bool cloOk = cl->head.type == MS_OBJ_CLOSURE && cl->head.size == cloSize &&
                 cl->fn == (MsObjFunction*)vm.stack[fnSlot].as.obj && cl->upvalues[0] == captured &&
                 msSlabChunkInUse(vm.heap, &captured->head);
    bool headOk = chain->head.type == MS_OBJ_UPVALUE && chain->location == &g->ctx.stack[0];
    bool slotOk = headOk && msIsString(chain->location) &&
                  memcmp(((MsObjString*)chain->location->as.obj)->bytes, "opened", 6) == 0;
    bool inUseOk = msSlabChunkInUse(vm.heap, &chain->head);
    if (!(deferOk && cloOk && headOk && slotOk && inUseOk)) {  // EXPECT 仅报行号：补报阶段与各项
      fprintf(stderr, "  [phase %d: 0=minor 1=full] defer=%d closure=%d head=%d slot=%d inUse=%d\n", phase, deferOk,
              cloOk, headOk, slotOk, inUseOk);
    }
    EXPECT(ctx, deferOk);
    EXPECT(ctx, cloOk);
    EXPECT(ctx, headOk);
    EXPECT(ctx, slotOk);
    EXPECT(ctx, inUseOk);
  }
  msVmFree(&vm);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      gLifecycle,
      gEnterLeave,
      workerCountEnv,
      nurseryShared,
      stackMaxEnv,
      stackMigration,
      stackLimitCatchable,
      stackReserveParked,
      stackOverflowInsideGenerator,
      stackOverflowCaughtAtEveryBudget,
      traceCappedOnDeepOverflow,
      runqFifo,
      stealHalf,
      globalFifo,
      runqSpill,
      runqWrap,
      startStopIdle,
      poolRunsFakeGs,
      findWorkOrder,
      deadlockDetect,
      workersConsistent,
      backgroundWaitPolicy,
      waitChangeWakesAmongParked,
      multiGRoots,
      multiGRootsFrameAndUpvalues,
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
