// T029 抢占与 go/Future 单测：让出 / per-G 错误槽 / 退出策略 → Future 与 SPAWN → await 与异常隔离 → cancel 与 runtime
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "plat/plat_time.h"
#include "sched/sched.h"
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

// go 用例运行面：stdout 捕获 + run 后的 VM 句柄（调用方观测调度器 / globals，再 goRunFree）
typedef struct GoRun {
  MsVM vm;
  Chunk c;
  AstArena arena;
  FILE* out;
  bool ok;
} GoRun;

static void goRunInit(GoRun* g, const char* src) {
  FILE* out = tmpfile();  // MSVC：声明即初始化形——赋值形触发 C4996（同 test_runner_selftest.c）
  g->out = out;
  g->ok = compileSrc(src, &g->c, &g->arena);
  if (g->ok) {
    msVmInit(&g->vm);
    g->vm.out = g->out;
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
}

// 取走 stdout 捕获（malloc，调用方 free；文件随之关闭——其后 g->out 不可再用）
static char* goOut(GoRun* g) {
  char* text = slurpTmp(g->out);
  g->out = NULL;
  return text;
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
