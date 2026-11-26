// T027 并发标记 major GC 单测：env/统计基座 → 屏障 → free-list → 同步 major → 并发周期
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_stats.h"
#include "gc/gc_young.h"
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

TEST(fullFloorEnv) {  // MS_GC_FULL_FLOOR：十进制字节覆盖首轮 pacer 下限；空/非法回落 16MB 缺省
  setEnv("MS_GC_FULL_FLOOR", "");
  MsVM vm;
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "65536");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 65536, (long long)vm.heap->fullFloor);
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "bogus");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);
  msVmFree(&vm);
  const char* rejected[] = {"-1", "64abc", "99999999999999999999"};  // 负数 / 尾随垃圾 / 溢出（ERANGE）
  for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
    setEnv("MS_GC_FULL_FLOOR", rejected[i]);
    msVmInit(&vm);
    EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);
    msVmFree(&vm);
  }
  setEnv("MS_GC_FULL_FLOOR", "");
}

TEST(forceGcEnv) {  // MS_FORCE_GC：非空置位（每安全点强制 full 的诊断开关）
  setEnv("MS_FORCE_GC", "1");
  MsVM vm;
  msVmInit(&vm);
  EXPECT(ctx, vm.heap->forceGc);
  msVmFree(&vm);
  setEnv("MS_FORCE_GC", "");
  msVmInit(&vm);
  EXPECT(ctx, !vm.heap->forceGc);
  msVmFree(&vm);
}

TEST(statRingPercentile) {  // 样本环分位：µs 换算、环覆盖（>64 样本仅保留最近 64）、端点与单调
  ms_u64 ring[64];
  int32_t count = 0;
  for (ms_u64 i = 1; i <= 100; i++) {
    gcStatSample(ring, &count, i * 1000u);
  }
  EXPECT_EQ(ctx, 64, (long long)count);
  EXPECT_EQ(ctx, 37, (long long)gcRingPercentile(ring, count, 0.0));   // 最旧保留样本
  EXPECT_EQ(ctx, 100, (long long)gcRingPercentile(ring, count, 1.0));  // 最新样本
  EXPECT(ctx, gcRingPercentile(ring, count, 0.5) <= gcRingPercentile(ring, count, 0.99));
}

TEST(idlePhaseBaseline) {  // 无 major 周期：阶段 OFF、诞生色白、无并发基础设施（屏障快路径零原子读）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, !gcIsMarking(h));
  EXPECT_EQ(ctx, 0, (int)gcBornFlags(h));
  EXPECT(ctx, h->conc == NULL);
  EXPECT_EQ(ctx, 0, (long long)gcStwPercentile(h, 1, 0.99));  // 无样本返回 0
  msVmFree(&vm);
}

TEST(minorRingKeepsRecent) {  // 回归：minor 采样环满后最新样本居尾（T026 缺陷：count 封顶后恒写 slot 0）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  for (int32_t i = 0; i < 64; i++) {  // 白盒预置：环满 + 哨兵（远大于一次空 minor 的耗时）
    h->minorNs[i] = (ms_u64)(100000 + i);
  }
  h->minorNsCount = 64;
  gcMinor(&vm);
  EXPECT_EQ(ctx, 64, (long long)h->minorNsCount);
  EXPECT_EQ(ctx, 100001, (long long)h->minorNs[0]);  // 最旧哨兵被淘汰，其余前移
  EXPECT_EQ(ctx, 100063, (long long)h->minorNs[62]);
  EXPECT(ctx, h->minorNs[63] < 100000);             // 最新样本居尾
  msVmFree(&vm);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      fullFloorEnv,
      forceGcEnv,
      statRingPercentile,
      idlePhaseBaseline,
      minorRingKeepsRecent,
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
