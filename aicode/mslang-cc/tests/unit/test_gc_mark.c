// T027 并发标记 major GC 单测：env/统计基座 → 屏障 → free-list → 同步 major → 并发周期
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "gc/card_table.h"
#include "gc/gc.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"
#include "gc/gc_stats.h"
#include "gc/gc_sweep.h"
#include "gc/gc_young.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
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

TEST(barrierWritesSlotAndCards) {  // 新屏障：执行写入；非 young 宿主 + young 值标宿主卡；阶段 OFF 不置色
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsValue slot = msValueNil();
  msWriteBarrier(&vm, NULL, &slot, msValueInt(7));  // 无宿主：仅写入
  EXPECT(ctx, slot.kind == MS_VAL_I64 && slot.as.i == 7);
  MsObjString* s = msObjStringNew(&vm, "v", 1);  // young 串（值）
  EXPECT(ctx, s != NULL);
  size_t listSize16 = (sizeof(MsObjList) + 15) & ~(size_t)15;
  MsObjList* oldList = (MsObjList*)gcOldAlloc(&vm, listSize16);  // 白盒 old 宿主（test_gc_young 同款直构）
  oldList->head.type = MS_OBJ_LIST;
  oldList->items = NULL;
  oldList->count = 0;
  oldList->cap = 0;
  oldList->version = 0;
  vm.stack = malloc(sizeof(MsValue));
  MS_ASSERT(vm.stack != NULL);
  vm.stackTop = 1;
  vm.stack[0] = msValueObj(&oldList->head);
  MsValue sv = msValueObj(&s->head);
  EXPECT(ctx, msObjListPush(&vm, oldList, sv));  // push 经屏障写槽
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));  // T026 标卡规则保持
  EXPECT(ctx, oldList->items[0].as.obj == &s->head);
  MsValue removed = msValueNil();
  EXPECT(ctx, msObjListRemoveAt(&vm, oldList, 0, &removed));  // 移除路径经删除屏障（桩）
  EXPECT(ctx, removed.as.obj == &s->head && oldList->count == 0);
  EXPECT_EQ(ctx, 0, (int)(removed.as.obj->flags & MS_OBJ_MARK));  // 阶段 OFF：不置色
  msVmFree(&vm);
}

TEST(lockStubsIdle) {  // 结构性变更锁桩：无并发基础设施（conc == NULL）时为 no-op，成对调用安全
  MsVM vm;
  msVmInit(&vm);
  gcWriteBarrierLock(&vm);
  gcWriteBarrierUnlock(&vm);
  EXPECT(ctx, vm.heap->conc == NULL);
  msVmFree(&vm);
}

// old 块直构 list 载荷（白盒：绕过 young 路由，确定性落在 old 链）
static MsObjList* oldListRaw(MsVM* vm) {
  MsObjList* list = (MsObjList*)gcOldAlloc(vm, (sizeof(MsObjList) + 15) & ~(size_t)15);
  list->head.type = MS_OBJ_LIST;
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
  list->version = 0;
  return list;
}

TEST(freeListReuseAfterSweep) {  // 清扫：白回收（freeFn 释放 items）、黑同址保留、空闲段入 free-list 且可同址复用
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObjList* dead = oldListRaw(&vm);
  MsObjList* live = oldListRaw(&vm);
  MsObjList* tail = oldListRaw(&vm);
  EXPECT(ctx, msObjListPush(&vm, dead, msValueInt(1)));  // 死者持外部数组：清扫须 freeFn 释放（ASan 门禁）
  live->head.flags = MS_OBJ_MARK;  // 白盒置色：清扫只认 MARK 位
  tail->head.flags = MS_OBJ_MARK;
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  gcConcurrentEnsure(&vm);  // 清扫以 GC 锁为前提：先建并发基础设施（本任务无周期、无线程）
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 2, (long long)h->oldCount);            // 白回收出账
  EXPECT(ctx, h->oldFree >= dead->head.size);           // 死者占位成为空闲段
  EXPECT_EQ(ctx, 0, (int)(live->head.flags & MS_OBJ_MARK));  // 黑者清位（下轮可重新置色）
  MsObjList* again = oldListRaw(&vm);                   // 尾块有余量 → 仍走 bump（free-list 留待尾块满后复用）
  EXPECT(ctx, again != NULL);
  MsObj* taken = gcFreeListTake(h, dead->head.size);    // 直接取用：命中死者原址
  EXPECT(ctx, taken == &dead->head);
  msVmFree(&vm);  // gcHeapFree 内部 gcConcurrentFree
}

TEST(sweepReleasesDeadLarge) {  // 死 large 块：清扫摘链入待释放表；finalize 释放整块（oldBytes 回落、区间除名）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  MsObj* kept = gcLargeAlloc(&vm, 40 * 1024);  // 置色存活的 large 前驱：后继死块摘链不得殃及其链位
  kept->type = MS_OBJ_STRING;
  kept->flags = MS_OBJ_MARK;
  MsObj* big = gcLargeAlloc(&vm, 40 * 1024);
  big->type = MS_OBJ_STRING;  // 单块类型（无 freeFn）
  ms_u8* bigAddr = (ms_u8*)big;
  size_t before = h->oldBytes;
  gcSweepBegin(&vm);
  int32_t steps = 0;
  while (gcSweepStep(&vm)) {
    steps++;
  }
  EXPECT(ctx, steps >= 1);
  EXPECT_EQ(ctx, 1, (long long)h->releasedCount);  // 摘链但尚未释放（清扫器不改写区间注册表）
  EXPECT(ctx, gcRangeFind(h, bigAddr) != NULL);
  gcSweepFinalize(&vm);
  EXPECT(ctx, h->oldBytes < before);
  EXPECT_EQ(ctx, 1, (long long)h->oldCount);
  EXPECT(ctx, h->oldBlocks != NULL && h->oldBlocks == h->oldTail && h->oldBlocks->base == (ms_u8*)kept);
  EXPECT(ctx, gcRangeFind(h, bigAddr) == NULL);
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
      barrierWritesSlotAndCards,
      lockStubsIdle,
      freeListReuseAfterSweep,
      sweepReleasesDeadLarge,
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
