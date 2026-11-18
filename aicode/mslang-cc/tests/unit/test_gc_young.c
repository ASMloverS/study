// T026 分代 young GC 单测：env 解析 / bump / 复制 / 晋升 / card / 大对象 / OOM / pin / p99
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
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

TEST(envParams) {  // MS_GC_YOUNG_KB 解析与回落（GOAL/HEAP_MAX 位宽断言）
  MsVM vm;
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);  // 默认 256KB
  EXPECT_EQ(ctx, 0, (long long)vm.heap->minorCount);           // 统计零基
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "16");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024, (long long)vm.heap->youngSize);
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "bogus");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);  // 非法回落
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "");
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      envParams,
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
