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
#include "gc/handles.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/slab.h"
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
  EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->heapGoal);  // 初值 = 下限
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "65536");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 65536, (long long)vm.heap->fullFloor);
  EXPECT_EQ(ctx, 65536, (long long)vm.heap->heapGoal);  // 初值 = 下限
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
  EXPECT(ctx, h->minorNs[63] < 100000);  // 最新样本居尾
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
  EXPECT(ctx, msObjListPush(&vm, oldList, sv));       // push 经屏障写槽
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
  gcSetGcThreadHold(&vm, true);  // 按住钩子：conc == NULL 时同为 no-op（NDEBUG 下不得落入 gcLock 解引用）
  gcSetGcThreadHold(&vm, false);  // 放行亦然（无唤醒对象）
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

// 走查闭合断言：自块 base 按 size 步进须恰止于 bump（16B 孤儿残隙一类缺陷在此显形）
static void expectWalkCloses(TestCtx* ctx, const GcBlock* blk) {
  ms_u8* p = blk->base;
  while (p < blk->bump) {
    MsObj* obj = (MsObj*)p;
    if (obj->size < sizeof(MsObj) || (obj->size & 15) != 0) {
      EXPECT(ctx, false);  // 走查协议破坏：残隙 / 垃圾头
      return;
    }
    p += obj->size;
  }
  EXPECT(ctx, p == blk->bump);
}

static GcBlock* blockOf(const GcHeap* h, const MsObj* obj) {  // 对象所在 old 块
  for (GcBlock* b = h->oldBlocks; b != NULL; b = b->next) {
    if ((const ms_u8*)obj >= b->base && (const ms_u8*)obj < b->limit) {
      return b;
    }
  }
  return NULL;
}

static MsObj* fillBlock(MsVM* vm, GcBlock* blk) {  // 把尾块 blk 填满（bump == limit）：其后的小分配只能走 free-list
  MS_ASSERT((size_t)(blk->limit - blk->bump) >= MS_OLD_BLOCK / 2);  // 仅用于近乎空的块：请求须远大于对象头
  return gcOldAlloc(vm, MS_OLD_BLOCK - (size_t)(blk->bump - blk->base));
}

TEST(freeListReuseAfterSweep) {  // 清扫：白回收（freeFn 释放 items）、黑同址保留、空闲段入 free-list 且可同址复用
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObjList* dead = oldListRaw(&vm);
  MsObjList* live = oldListRaw(&vm);
  MsObjList* tail = oldListRaw(&vm);
  EXPECT(ctx, msObjListPush(&vm, dead, msValueInt(1)));  // 死者持外部数组：清扫须 freeFn 释放（ASan 门禁）
  live->head.flags = MS_OBJ_MARK;                        // 白盒置色：清扫只认 MARK 位
  tail->head.flags = MS_OBJ_MARK;
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  gcConcurrentEnsure(&vm);  // 清扫以 GC 锁为前提：先建并发基础设施（本任务无周期、无线程）
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 2, (long long)h->oldCount);                 // 白回收出账
  EXPECT(ctx, h->oldFree >= dead->head.size);                // 死者占位成为空闲段
  EXPECT_EQ(ctx, 0, (int)(live->head.flags & MS_OBJ_MARK));  // 黑者清位（下轮可重新置色）
  MsObjList* again = oldListRaw(&vm);  // 尾块有余量 → 仍走 bump（free-list 留待尾块满后复用）
  EXPECT(ctx, again != NULL);
  MsObj* taken = gcFreeListTake(h, dead->head.size);  // 直接取用：命中死者原址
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

TEST(slackGrantKeepsWalkProtocol) {  // 余量 < 32B 的段整段授予：对象 size = 段长，尾部不留残隙
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* keep = gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);  // 相邻死对象 ×2：清扫后合并为 96B 段（type 0 = string，无 freeFn）
  (void)gcOldAlloc(&vm, 48);
  GcBlock* b = blockOf(h, keep);
  MsObj* fill = fillBlock(&vm, b);
  EXPECT(ctx, blockOf(h, fill) == b && b->bump == b->limit);
  keep->flags = MS_OBJ_MARK;
  fill->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 96, (long long)h->oldFree);
  MsObj* p = gcOldAlloc(&vm, 80);  // 96 − 80 = 16 < 32：整段授予
  EXPECT_EQ(ctx, 96, (long long)p->size);
  EXPECT_EQ(ctx, 0, (long long)h->oldFree);  // 按授予尺寸出账
  expectWalkCloses(ctx, b);
  msVmFree(&vm);
}

TEST(tailSealedOnSupersede) {  // 尾块被超越前封口：余量成正常空闲节点且 bump = limit（节点恒在 [base, bump) 内）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* a = gcOldAlloc(&vm, 48);
  GcBlock* b = blockOf(h, a);
  size_t residual = (size_t)(b->limit - b->bump);
  (void)gcOldAlloc(&vm, MS_OLD_BLOCK);  // 整块容量请求放不下尾块：慢路径新块前封口（尚无 free-list → 入 partial 链）
  EXPECT(ctx, b->bump == b->limit);
  EXPECT_EQ(ctx, residual, (long long)b->freeBytes);
  EXPECT_EQ(ctx, residual, (long long)h->oldFree);
  EXPECT(ctx, h->partialBlocks == b && b->freeHead == (MsObj*)(b->limit - residual));
  MsObj* p = gcOldAlloc(&vm, 48);  // 新尾块已满：取封口节点（分裂）
  EXPECT(ctx, p == (MsObj*)(b->limit - residual) && p->size == 48);
  expectWalkCloses(ctx, b);
  msVmFree(&vm);

  msVmInit(&vm);  // 已清扫的尾块（已有 free-list）被 large 超越：余量接在地址有序链末尾
  h = vm.heap;
  MsObj* c0 = gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);  // 白：清扫后成 48B 空闲段
  GcBlock* c = blockOf(h, c0);
  c0->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT(ctx, h->oldTail == c && c->freeBytes == 48);
  (void)gcLargeAlloc(&vm, 40 * 1024);
  EXPECT(ctx, c->bump == c->limit);
  EXPECT(ctx, c->freeHead == (MsObj*)(c->base + 48) && c->freeHead->next == (MsObj*)(c->base + 96));
  EXPECT(ctx, c->freeHead->next->next == NULL);
  EXPECT_EQ(ctx, MS_OLD_BLOCK - 48, (long long)c->freeBytes);  // 48（原有）+ MS_OLD_BLOCK − 96（封口）
  EXPECT_EQ(ctx, MS_OLD_BLOCK - 48, (long long)h->oldFree);
  expectWalkCloses(ctx, c);
  msVmFree(&vm);
}

TEST(splitTakesFrontAndUnlinksFullBlock) {  // 分裂：前段分配、余量成新节点原址保序；连续死对象合并；块取满后摘出
                                            // partial 链
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* keep = gcOldAlloc(&vm, 48);
  MsObj* d0 = gcOldAlloc(&vm, 48);  // 相邻死对象 ×3：清扫后合并为 144B 段
  (void)gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);
  GcBlock* b = blockOf(h, keep);
  MsObj* fill = fillBlock(&vm, b);
  EXPECT(ctx, blockOf(h, fill) == b && b->bump == b->limit);
  keep->flags = MS_OBJ_MARK;
  fill->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT(ctx, h->partialBlocks == b && b->freeHead == d0 && d0->size == 144 && d0->next == NULL);
  MsObj* p = gcOldAlloc(&vm, 48);  // 144 − 48 ≥ 32：分裂，余量 96B 成新节点
  MsObj* rest = (MsObj*)((ms_u8*)d0 + 48);
  EXPECT(ctx, p == d0 && p->size == 48);
  EXPECT(ctx, b->freeHead == rest && rest->size == 96);
  EXPECT_EQ(ctx, 96, (long long)b->freeBytes);
  EXPECT(ctx, h->partialBlocks == b);
  MsObj* q = gcOldAlloc(&vm, 80);  // 96 − 80 < 32：整段授予，块取满 → 摘出 partial 链
  EXPECT(ctx, q == rest && q->size == 96);
  EXPECT(ctx, b->freeHead == NULL && b->freeBytes == 0 && h->partialBlocks != b);
  EXPECT_EQ(ctx, 0, (long long)h->oldFree);
  expectWalkCloses(ctx, b);
  msVmFree(&vm);
}

TEST(regularBlockReleasedAfterFinalize) {  // 整块空闲的常规块：清扫摘链入待释放表（区间仍在），finalize 才除名并释放
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  GcBlock* dead = blockOf(h, gcOldAlloc(&vm, 48));  // 块 1：唯一对象为白
  MsObj* tailObj = gcOldAlloc(&vm, MS_OLD_BLOCK);  // 整块容量请求：块 2 成为尾块（尾块不整块释放）
  size_t before = h->oldBytes;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->oldBlocks == h->oldTail && h->oldBlocks->base == (ms_u8*)tailObj);
  EXPECT_EQ(ctx, 1, (long long)h->releasedCount);
  EXPECT(ctx, h->releasedBlocks[0] == dead && gcRangeFind(h, dead->base) != NULL);
  ms_u8* deadBase = dead->base;  // finalize 即释放该块：地址须先取（释放后读 dead->base 为 use-after-free，ASan 必报）
  gcSweepFinalize(&vm);
  EXPECT(ctx, gcRangeFind(h, deadBase) == NULL);
  EXPECT_EQ(ctx, 0, (long long)h->releasedCount);
  EXPECT_EQ(ctx, before - MS_OLD_BLOCK, (long long)h->oldBytes);
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);
  msVmFree(&vm);
}

TEST(sealedResidualNeverUnderflows) {  // 回归：被超越尾块的余量先入 oldBytes 再入 oldFree（否则差值回绕成伪堆满）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* live[3];
  for (int i = 0; i < 3; i++) {
    live[i] = gcOldAlloc(&vm, 48);
    (void)gcOldAlloc(&vm, MS_OLD_BLOCK);  // 整块容量请求超越 live[i] 所在尾块：留下近 128KB 余量
  }
  for (int i = 0; i < 3; i++) {
    live[i]->flags = MS_OBJ_MARK;
  }
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  EXPECT_EQ(ctx, 144 + h->slabBytes, (long long)gcOldActive(h));
  EXPECT_EQ(ctx, 144 + h->slabBytes, (long long)h->majorLiveBytes);
  msVmFree(&vm);
}

TEST(sealOfPendingTailSkipsPartialLink) {  // 窗口内被超越的快照尾块：封口但暂不入 partial
                                           // 链——尚待清扫，届时自行入链恰一次
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  (void)gcOldAlloc(&vm, 48);  // 白：快照尾块 X 的唯一对象
  GcBlock* x = h->oldBlocks;
  size_t residual = (size_t)(x->limit - x->bump);
  gcSweepBegin(&vm);                   // 快照：X = sweepTail；游标尚在链首，未扫到 X
  (void)gcLargeAlloc(&vm, 40 * 1024);  // 交错：窗口内 mutator 超越 X
  EXPECT(ctx, x->bump == x->limit);
  EXPECT_EQ(ctx, residual, (long long)h->oldFree);  // 账照记
  EXPECT(ctx, h->partialBlocks == NULL);            // 待清扫的尾块不入链
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->partialBlocks == x && x->nextPartial == NULL);  // 清扫重建后恰入链一次
  EXPECT_EQ(ctx, 48, (long long)x->freeBytes);                   // 封口节点随重建丢弃（下一轮回收）
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 48, (long long)h->oldFree);
  EXPECT(ctx, blockOf(h, gcOldAlloc(&vm, 64)) != x);  // 无段可容的请求：链表有界，不活锁
  msVmFree(&vm);
}

TEST(sealOfPostSnapshotTailLinks) {  // 窗口内被超越的是快照之后的新尾块：不在本窗口清扫范围内，照常入 partial 链
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  (void)gcOldAlloc(&vm, 48);  // 快照尾块 X（白）
  GcBlock* x = h->oldBlocks;
  gcSweepBegin(&vm);
  (void)gcOldAlloc(&vm, MS_OLD_BLOCK);           // 满块 N 超越 X：X 待清扫 → 封口不入链
  GcBlock* c = blockOf(h, gcOldAlloc(&vm, 48));  // X 的封口余量暂不可用 → 另起新尾块 N2
  EXPECT(ctx, c != x && c != x->next && h->oldTail == c);
  (void)gcLargeAlloc(&vm, 40 * 1024);  // N2 被超越：非快照尾块 → 照常入链
  EXPECT(ctx, h->partialBlocks == c && c->freeBytes == MS_OLD_BLOCK - 48);
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->partialBlocks == x && x->nextPartial == c && c->nextPartial == NULL);
  EXPECT_EQ(ctx, MS_OLD_BLOCK, (long long)h->oldFree);  // X 的 48B 空闲段 + N2 的封口余量
  gcSweepFinalize(&vm);
  expectWalkCloses(ctx, x);
  expectWalkCloses(ctx, c);
  msVmFree(&vm);
}

TEST(sealAfterSweepLinksOnce) {  // old 链已扫完、尚未 finalize：封口照常入链恰一次（游标已空，不会再被重扫）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* keep = gcOldAlloc(&vm, 48);  // 尾块 X 的唯一对象：置色存活 → 扫后无空闲段、不在链上
  GcBlock* x = h->oldBlocks;
  keep->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->sweepCursor == NULL && h->partialBlocks == NULL);
  (void)gcLargeAlloc(&vm, 40 * 1024);  // 窗口已关：X 被超越 → 封口入链
  EXPECT(ctx, h->partialBlocks == x && x->nextPartial == NULL && x->freeBytes == MS_OLD_BLOCK - 48);
  gcSweepFinalize(&vm);
  EXPECT(ctx, blockOf(h, gcOldAlloc(&vm, MS_OLD_BLOCK - 64)) == x);  // 余量当周期即可用
  msVmFree(&vm);
}

// ---- 同步标记-清扫 major（Task 4）----

// 测试负载（test_gc_young TestNode 同构）：NULL 行为类型 + child + magic
typedef struct TestNode {
  MsObj head;
  MsValue child;
  ms_u64 magic;
} TestNode;

static size_t nodeSize(void) { return (sizeof(TestNode) + 15) & ~(size_t)15; }

static TestNode* youngNode(MsVM* vm, ms_u64 magic) {
  TestNode* n = (TestNode*)gcYoungAlloc(vm, MS_OBJ_ITERATOR, nodeSize());
  n->child = msValueNil();  // MsValue 字段先置 nil（markFn 纪律）
  n->magic = magic;
  return n;
}

static void testMarkNode(MsVM* vm, MsObj* obj) { gcMarkSlot(vm, &((TestNode*)obj)->child); }

// 两轮 minor 存活 → 晋升 old（T026 年龄 2）；期间以 VM 栈槽为 root，返回即 old 居留
static TestNode* oldNode(MsVM* vm, ms_u64 magic) {
  TestNode* n = youngNode(vm, magic);
  msVmPush(vm, msValueObj(&n->head));
  gcMinor(vm);
  gcMinor(vm);
  TestNode* promoted = (TestNode*)vm->stack[vm->stackTop - 1].as.obj;  // root 槽重取（移动式 minor）
  vm->stackTop--;
  return promoted;
}

TEST(tricolorInvariant) {  // 同步周期：标记后无白可达；清扫后经 root 可达者同址完好、垃圾出账
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);  // 确定性：mutator 自行标记
  TestNode* a = oldNode(&vm, 0xA);
  TestNode* b = oldNode(&vm, 0xB);
  a->child = msValueObj(&b->head);      // 直填：a、b 均为本测试构造中的未发布对象
  (void)oldNode(&vm, 0xD);              // 垃圾
  (void)oldNode(&vm, 0xE);              // 垃圾
  msVmPush(&vm, msValueObj(&a->head));  // 栈 root 仅持 a
  size_t activeBefore = gcOldActive(h);
  gcCollectAll(&vm);  // minor + 同步完整周期
  TestNode* aNow = (TestNode*)vm.stack[vm.stackTop - 1].as.obj;
  EXPECT(ctx, aNow == a);  // 非移动
  TestNode* bNow = (TestNode*)aNow->child.as.obj;
  EXPECT(ctx, bNow == b && bNow->magic == 0xB);  // 经 a 可达的 b 存活
  EXPECT_EQ(ctx, 0xA, (long long)aNow->magic);
  EXPECT(ctx, gcOldActive(h) < activeBefore);
  EXPECT_EQ(ctx, 2, (long long)h->oldCount);
  EXPECT_EQ(ctx, 1, (long long)h->majorCount);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  msVmFree(&vm);
}

TEST(validateMarksMidCycle) {  // 标记完成、清扫之前：自 roots 遍历无非白可达（三色不变式内部断言）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  TestNode* a = oldNode(&vm, 1);
  TestNode* b = oldNode(&vm, 2);
  TestNode* c = oldNode(&vm, 3);
  a->child = msValueObj(&b->head);
  b->child = msValueObj(&c->head);
  msVmPush(&vm, msValueObj(&a->head));
  gcMajorStart(&vm);
  EXPECT_EQ(ctx, GC_PHASE_MARKING, (int)gcPhaseLoad(h));
  gcMajorFinishMark(&vm);  // STW#2：排空 → SWEEPING（清扫游标已备，尚未清扫）
  EXPECT_EQ(ctx, GC_PHASE_SWEEPING, (int)gcPhaseLoad(h));
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);  // 同步清扫 + finalize
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  TestNode* aNow = (TestNode*)vm.stack[vm.stackTop - 1].as.obj;
  TestNode* cNow = (TestNode*)((TestNode*)aNow->child.as.obj)->child.as.obj;  // a → b → c 链完好
  EXPECT_EQ(ctx, 3, (long long)cNow->magic);
  msVmFree(&vm);
}

TEST(youngToOldEdgeCovered) {  // STW#1 young 走查：仅被 young list 引用的 old 对象存活（spec §5 基例）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  TestNode* target = oldNode(&vm, 0x77);  // 唯一引用将来自 young list
  MsObjList* holder = msObjListNew(&vm);  // young
  EXPECT(ctx, holder != NULL && gcIsYoung(h, &holder->head));
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&target->head)));
  msVmPush(&vm, msValueObj(&holder->head));  // 栈仅持 young list
  gcMajorStart(&vm);
  gcMajorFinishMark(&vm);
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);
  EXPECT_EQ(ctx, 0x77, (long long)target->magic);  // 未被误收（误收即 ASan UAF）
  EXPECT_EQ(ctx, 1, (long long)h->oldCount);
  msVmFree(&vm);
}

TEST(promotedCopyKeepsGrantedSize) {  // Task 3 返工遗留覆盖：晋升副本落入余量 < 32B 的空闲段——整段授予的 size 不被
                                      // gcCopyOf 的 memcpy 压回请求尺寸
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  (void)gcOldAlloc(&vm, 48);  // 相邻白对象 ×3：清扫后合并为 base 起 144B 段
  (void)gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);
  GcBlock* b = h->oldBlocks;
  MsObj* fill = fillBlock(&vm, b);
  fill->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  MsObj* rest = (MsObj*)(b->base + 48);  // 取走段首 48B 后余 96B 段
  EXPECT(ctx, gcOldAlloc(&vm, 48) == (MsObj*)b->base && b->freeHead == rest && rest->size == 96);
  TestNode* n = (TestNode*)gcYoungAlloc(&vm, MS_OBJ_ITERATOR, 80);  // 80B young 对象
  n->child = msValueNil();
  n->magic = 0x6;
  msVmPush(&vm, msValueObj(&n->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 两轮存活 → 晋升：96 − 80 = 16 < 32 → 整段授予
  MsObj* promoted = vm.stack[vm.stackTop - 1].as.obj;
  vm.stackTop--;
  EXPECT(ctx, promoted == rest && promoted->size == 96);
  EXPECT_EQ(ctx, 0x6, (long long)((TestNode*)promoted)->magic);
  expectWalkCloses(ctx, b);
  msVmFree(&vm);
}

TEST(bornDuringMarkNotSwept) {  // MARKING 期诞生于 old 的对象直接置黑：不被本周期清扫回收；清扫步清位
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  gcMajorStart(&vm);
  EXPECT_EQ(ctx, MS_OBJ_MARK, (int)gcBornFlags(h));
  MsObj* born = gcOldAlloc(&vm, 64);
  EXPECT(ctx, (born->flags & MS_OBJ_MARK) != 0);
  gcMajorFinishMark(&vm);
  gcMajorFinish(&vm);
  EXPECT(ctx, (born->flags & MS_OBJ_FREE) == 0);        // 黑：未并入空闲段
  EXPECT_EQ(ctx, 0, (int)(born->flags & MS_OBJ_MARK));  // 清扫步已清位（下轮可重新置色）
  EXPECT_EQ(ctx, 0, (int)gcBornFlags(h));               // 阶段回到 OFF：诞生色恢复为白
  msVmFree(&vm);
}

TEST(automaticMajorViaSafepoint) {  // pacer：oldActive ≥ heapGoal → 安全点启动周期；线程停用 → 同点完成；heapGoal 重算
  char saved[64];  // 先拷再改：受控非 stress（诊断门不消费 gcPendingFull）；跑后还原套件注入
  const char* stress = getenv("MS_GC_STRESS");
  snprintf(saved, sizeof(saved), "%s", stress != NULL ? stress : "");
  setEnv("MS_GC_STRESS", "");
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  gcCollectAll(&vm);  // 先行 full：清场，得到按存活重算的 heapGoal
  ms_u64 majors = h->majorCount;
  h->heapGoal = 1;  // 微阈：下一次经 guard 的分配即触发
  h->gcPendingFull = false;
  TestNode* kept = oldNode(&vm, 9);  // 有根 old 对象：STW#1 入灰，STW#2 排空方有扫描字节可计
  msVmPush(&vm, msValueObj(&kept->head));
  MsObjList* trig = msObjListNew(&vm);  // msObjAlloc 入口 guard 记账
  EXPECT(ctx, trig != NULL);
  EXPECT(ctx, h->gcPendingFull);  // 分配点只记账不回收
  EXPECT_EQ(ctx, (long long)majors, (long long)h->majorCount);
  gcSafepoint(&vm);  // STW#1 →（线程停用）STW#2 → 清扫 → finalize
  EXPECT_EQ(ctx, (long long)(majors + 1), (long long)h->majorCount);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, !h->gcPendingFull);
  EXPECT(ctx, h->heapGoal >= gcOldActive(h));
  EXPECT(ctx, h->stw1Count >= 1 && h->stw2Count >= 1);
  EXPECT(ctx, h->assistCount >= 1 && h->assistBytes > 0);  // 排空经 assist 计数
  EXPECT(ctx, !vm.hasError);
  msVmFree(&vm);
  setEnv("MS_GC_STRESS", saved);  // env 卫生：还原套件注入
}

TEST(barrierSlowPathsShadeDuringMarking) {  // MARKING
                                            // 窗口内的屏障慢路径：插入屏障立即置色新值、删除屏障置色被覆写/被删的旧值
                                            // （删任一 gcShade 即红——同步模式下其余用例的屏障写都发生在阶段
                                            // OFF、走快路径）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  gcSetGcThreadEnabled(vm.heap, false);
  MsObjList* holder = oldListRaw(&vm);  // old 宿主：其槽位不在 STW#1 的 young 走查内，子对象留到 STW#2 才被扫到
  msVmPush(&vm, msValueObj(&holder->head));
  TestNode* overwritten = oldNode(&vm, 0xF);  // 仅由 holder[0] 持有的 old 白对象
  TestNode* removed = oldNode(&vm, 0xE);      // 仅由 holder[1] 持有
  TestNode* inserted = oldNode(&vm, 0xD);     // 仅由 C 指针持有（非 root）
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&overwritten->head)));
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&removed->head)));
  gcMajorStart(&vm);  // STW#1：roots 置灰（holder）；三个 old 对象仍白
  EXPECT(ctx, !(overwritten->head.flags & MS_OBJ_MARK) && !(removed->head.flags & MS_OBJ_MARK) &&
                  !(inserted->head.flags & MS_OBJ_MARK));
  EXPECT(ctx, msObjListSet(&vm, holder, 0, msValueNil()));  // 覆写慢路径的 Yuasa：旧值置色
  EXPECT(ctx, overwritten->head.flags & MS_OBJ_MARK);
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&inserted->head)));  // 慢路径的 Dijkstra：新值立即置色
  EXPECT(ctx, inserted->head.flags & MS_OBJ_MARK);
  MsValue out = msValueNil();
  EXPECT(ctx, msObjListRemoveAt(&vm, holder, 1, &out));  // 删除屏障：被删旧值置色
  EXPECT(ctx, out.as.obj == &removed->head && (removed->head.flags & MS_OBJ_MARK));
  gcMajorFinishMark(&vm);
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);
  EXPECT(ctx, !(overwritten->head.flags & MS_OBJ_FREE));  // 已失根但本周期存活（下轮才回收）：误收即并入空闲段
  EXPECT(ctx, !(removed->head.flags & MS_OBJ_FREE));
  EXPECT_EQ(ctx, 0xF, (long long)overwritten->magic);
  EXPECT_EQ(ctx, 0xE, (long long)removed->magic);
  EXPECT_EQ(ctx, 0xD, (long long)((TestNode*)holder->items[1].as.obj)->magic);
  msVmFree(&vm);
}

TEST(largeOnlyGrowthTriggersPacer) {  // heapGoal 初值 = 下限：只分配大对象、从不 minor 的程序也能触发 pacer
  setEnv("MS_GC_FULL_FLOOR", "65536");
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);  // 排除"无并发基础设施"的特判：只验证阈值口径
  EXPECT_EQ(ctx, 65536, (long long)h->heapGoal);
  (void)gcLargeAlloc(&vm, 40 * 1024);
  (void)msVmAllocGuard(&vm);
  EXPECT(ctx, !h->gcPendingFull);  // 40K < 64K
  (void)gcLargeAlloc(&vm, 40 * 1024);
  (void)msVmAllocGuard(&vm);
  EXPECT(ctx, h->gcPendingFull);  // 80K ≥ 64K：无需任何 minor
  EXPECT_EQ(ctx, 0, (long long)h->minorCount);
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "");
}

TEST(oldAllocationFeedsAssistDebt) {  // spec §6：每次 old 侧分配（晋升/large/slab）都计入 assist 欠账；perm
                                      // 属本周期标记量
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  gcMajorStart(&vm);
  GcConcurrent* c = h->conc;
  EXPECT_EQ(ctx, (long long)(gcOldActive(h) + h->permBytes), (long long)c->markTotalEst);
  EXPECT_EQ(ctx, 0, (long long)c->assistDebt);  // STW#1 清零
  (void)gcOldAlloc(&vm, 48);
  (void)gcLargeAlloc(&vm, 40 * 1024);
  EXPECT_EQ(ctx, 48 + 40 * 1024, (long long)c->assistDebt);
  gcMajorFinishMark(&vm);
  gcMajorFinish(&vm);
  msVmFree(&vm);
}

TEST(forcedFullClearsMinorPending) {  // gcCollectAll 内含 minor：过期的 gcPending 不得让下一安全点多跑一次 minor
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcCollectAll(&vm);
  h->gcPending = true;  // 白盒：模拟 young 溢出遗留的待收标志
  gcCollectAll(&vm);
  EXPECT(ctx, !h->gcPending);
  msVmFree(&vm);
}

// ---- 屏障槽位绊线（Task 5 Step 5.0）----

TEST(slotRefValidity) {  // 屏障槽位契约的免解引校验：nil / 活 old / perm / young / 在用 slab chunk 有效；空闲节点 /
                         // 待释放块 / 已释放块 / 死 young / 回池 chunk 过期
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  MsValue nil = msValueNil();
  EXPECT(ctx, gcSlotRefValid(&vm, &nil));
  MsObjList* live = oldListRaw(&vm);
  live->head.flags = MS_OBJ_MARK;  // 置色的活 old 对象
  MsValue lv = msValueObj(&live->head);
  EXPECT(ctx, gcSlotRefValid(&vm, &lv));
  MsValue pv = msValueObj(gcPermAlloc(&vm, MS_OBJ_STRING, 48));  // perm 块对象（永不清扫）
  EXPECT(ctx, gcSlotRefValid(&vm, &pv));
  MsObjList* dead = oldListRaw(&vm);          // 白：清扫后成空闲节点
  MsObj* big = gcLargeAlloc(&vm, 40 * 1024);  // 白 large：清扫后摘链入待释放表
  big->type = MS_OBJ_STRING;
  MsValue dv = msValueObj(&dead->head);
  MsValue bv = msValueObj(big);
  gcSweepBegin(&vm);  // 清扫但未 finalize
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, !gcSlotRefValid(&vm, &dv));  // 空闲节点
  EXPECT(ctx, !gcSlotRefValid(&vm, &bv));  // 待释放的 large 块
  gcSweepFinalize(&vm);                    // 释放待释放块 + 区间除名
  EXPECT(ctx, !gcSlotRefValid(&vm, &bv));  // 区间已除名：免解引用即判过期（此刻解引用即 UAF）
  MsObjString* s = msObjStringNew(&vm, "y", 1);  // young 对象分配后
  EXPECT(ctx, s != NULL && gcIsYoung(h, &s->head));
  MsValue yv = msValueObj(&s->head);
  EXPECT(ctx, gcSlotRefValid(&vm, &yv));
  gcMinor(&vm);                            // 无根：死 young
  EXPECT(ctx, !gcSlotRefValid(&vm, &yv));  // 非活跃半空间 → 过期
  MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, chunk != NULL);
  MsValue cv = msValueObj(chunk);
  EXPECT(ctx, gcSlotRefValid(&vm, &cv));  // 在用的 slab chunk
  gcSweepBegin(&vm);                      // 白 chunk：arena 清扫步回池
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT(ctx, !gcSlotRefValid(&vm, &cv));  // 已回池：不再在用
  msVmFree(&vm);
}

// ---- GC 线程 / assist 配额 / 并发清扫（Task 5）----

TEST(deletionBarrierKeepsOldValue) {  // Yuasa 删除：灰宿主旧值被覆写后仍存活——即使仅被黑色诞生对象直填引用
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);  // 确定性：STW#1 后无人扫描，holder 保持灰、a 保持白
  TestNode* a = oldNode(&vm, 0xDE1);
  MsObjList* holder = oldListRaw(&vm);
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&a->head)));
  msVmPush(&vm, msValueObj(&holder->head));  // 栈 root 仅持 holder
  gcMajorStart(&vm);
  EXPECT(ctx, (holder->head.flags & MS_OBJ_MARK) != 0);   // 灰：置色未扫描
  EXPECT_EQ(ctx, 0, (int)(a->head.flags & MS_OBJ_MARK));  // a 仍白
  MsObjList* bornList = oldListRaw(&vm);                  // MARKING 期诞生：黑（本周期不扫描）
  EXPECT(ctx, (bornList->head.flags & MS_OBJ_MARK) != 0);
  bornList->items = malloc(sizeof(MsValue));  // 构造直填（不经屏障——模拟 BUILD_*/拷贝路径）
  bornList->items[0] = msValueObj(&a->head);
  bornList->count = 1;
  bornList->cap = 1;
  msVmPush(&vm, msValueObj(&bornList->head));               // 栈同时持黑色诞生对象
  EXPECT(ctx, msObjListSet(&vm, holder, 0, msValueNil()));  // 覆写灰宿主槽：删除屏障 shade(a)
  gcMajorFinishMark(&vm);
  EXPECT(ctx, (a->head.flags & MS_OBJ_MARK) != 0);  // 无删除屏障则仅黑色对象引用 → 白 → 误收
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);
  EXPECT_EQ(ctx, 0xDE1, (long long)a->magic);  // 存活且完好（误收即并入空闲段）
  EXPECT(ctx, (a->head.flags & MS_OBJ_FREE) == 0);
  msVmFree(&vm);
}

TEST(mutatorAssistQuota) {  // assist 配额：GC 线程被按住时，分配欠账驱动 mutator 在安全点有界分摊标记
  char saved[64];  // 先拷再改：受控非 stress（诊断门在安全点只做 minor，不走 assist）；跑后还原套件注入
  const char* stress = getenv("MS_GC_STRESS");
  snprintf(saved, sizeof(saved), "%s", stress != NULL ? stress : "");
  setEnv("MS_GC_STRESS", "");
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  GcConcurrent* c = h->conc;
  gcSetGcThreadHold(&vm, true);  // 测试手段：GC 线程创建后仅休眠（mutator 独自分摊）
  const int32_t kNodes = 600;    // > 单次 assist 上限 256：一次 assist 不可能排空
  MsObjList* graph = msObjListNew(&vm);
  EXPECT(ctx, graph != NULL);
  msVmPush(&vm, msValueObj(&graph->head));
  for (int32_t i = 0; i < kNodes; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;  // minor 可移动 young graph：经 root 槽重取
    EXPECT(ctx, msObjListPush(&vm, graph, msValueObj(&n->head)));
  }
  gcMajorStart(&vm);  // STW#1：graph 置灰入队；GC 线程被按住
  ms_u64 assists = h->assistCount;
  (void)oldNode(&vm, 0x5EED);  // 分配风暴（晋升产生 assist 欠账）
  gcSafepoint(&vm);            // 欠账 > 0 且线程未排空 → 配额 assist
  EXPECT_EQ(ctx, (long long)(assists + 1), (long long)h->assistCount);  // 恰一次 assist
  EXPECT(ctx, h->assistBytes > 0);                                      // mutator 分摊了标记
  EXPECT(ctx, c->grayCount > 0);                                        // 配额有界：未排空
  EXPECT_EQ(ctx, GC_PHASE_MARKING, (int)gcPhaseLoad(h));
  gcSetGcThreadHold(&vm, false);
  gcMajorFinish(&vm);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  msVmFree(&vm);
  setEnv("MS_GC_STRESS", saved);  // env 卫生：还原套件注入
}

TEST(concurrentCycleKeepsGraph) {  // 真线程：标记期间 mutator 经屏障改图（删旧插新）；周期后逐槽校验和正确
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  const int32_t kNodes = 400;
  MsObjList* graph = msObjListNew(&vm);
  EXPECT(ctx, graph != NULL);
  msVmPush(&vm, msValueObj(&graph->head));  // 栈 root 槽
  for (int32_t i = 0; i < kNodes; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);  // 槽 i 恒持 magic = i+1 的节点：校验和恒定
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
    EXPECT(ctx, msObjListPush(&vm, graph, msValueObj(&n->head)));
  }
  ms_u64 sum = ((ms_u64)kNodes * ((ms_u64)kNodes + 1)) / 2;
  for (int round = 0; round < 6; round++) {  // 多轮：交错覆盖"GC 线程先行 / mutator 先行"
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
    gcMajorStart(&vm);                                 // STW#1
    for (int32_t i = round % 2; i < kNodes; i += 2) {  // 标记期改图：原位换新节点（删旧 + 插新）
      TestNode* fresh = oldNode(&vm, (ms_u64)i + 1);
      graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
      EXPECT(ctx, msObjListSet(&vm, graph, i, msValueObj(&fresh->head)));
      gcSafepoint(&vm);  // 回边安全点：assist / 终止握手
    }
    gcMajorFinish(&vm);  // 同步收尾（GC 线程可能已自行完成）
    EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
    ms_u64 got = 0;
    for (int32_t i = 0; i < kNodes; i++) {  // 逐槽校验：误收即 ASan UAF 或魔数损坏
      got += ((TestNode*)graph->items[i].as.obj)->magic;
    }
    EXPECT_EQ(ctx, (long long)sum, (long long)got);
  }
  EXPECT(ctx, h->majorCount >= 6);
  msVmFree(&vm);
}

TEST(stwDurationsReported) {  // STW 两段时长统计：样本数 = 周期数；分位单调；P99 宽裕上限（防退化闸）并打印实测
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  // 有根存活集：STW#2 须排空之，时长可测（当初为绕开 majorNs 的每周期 µs 截断而加；截断已修为 ns 累加，保留作时序余量）
  MsObjList* live = msObjListNew(&vm);
  EXPECT(ctx, live != NULL);
  msVmPush(&vm, msValueObj(&live->head));
  for (int32_t i = 0; i < 600; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);
    live = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;  // minor 可移动 young list：经 root 槽重取
    EXPECT(ctx, msObjListPush(&vm, live, msValueObj(&n->head)));
  }
  for (int round = 0; round < 8; round++) {
    (void)oldNode(&vm, (ms_u64)round + 1);
    gcCollectAll(&vm);
  }
  EXPECT_EQ(ctx, 8, (long long)h->stw1Count);
  EXPECT_EQ(ctx, 8, (long long)h->stw2Count);
  EXPECT(ctx, gcStwPercentile(h, 1, 0.5) <= gcStwPercentile(h, 1, 0.99));
  EXPECT(ctx, gcStwPercentile(h, 2, 0.5) <= gcStwPercentile(h, 2, 0.99));
  unsigned long long p99a = gcStwPercentile(h, 1, 0.99);
  unsigned long long p99b = gcStwPercentile(h, 2, 0.99);
  fprintf(stderr, "gc: stw1 p50=%lluus p99=%lluus stw2 p50=%lluus p99=%lluus\n",
          (unsigned long long)gcStwPercentile(h, 1, 0.5), p99a, (unsigned long long)gcStwPercentile(h, 2, 0.5), p99b);
  // 目标口径 P99 < 500µs（29 §4，Release 基准）：Debug 断言取 100ms 宽裕上限防退化，实测值供佐证
  EXPECT(ctx, p99a < 100000 && p99b < 100000);
  EXPECT(ctx, h->majorNs > 0);  // major STW 总量累计（gc: major total）
  msVmFree(&vm);
}

TEST(bornDuringSweepNotSwept) {  // SWEEPING 期诞生：old 对象白（清扫上界快照之后）；slab chunk 所在 arena 未清扫则黑，
  MsVM vm;  // 二者均不被本周期回收；arena 清扫步为黑 chunk 清位
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  gcSetGcThreadHold(&vm, true);  // GC 线程仅休眠：清扫步由 gcMajorFinish 显式驱动
  MsObj* seedChunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));  // 预置 arena（属本周期清扫范围）
  EXPECT(ctx, seedChunk != NULL);
  gcMajorStart(&vm);
  gcMajorFinishMark(&vm);  // → SWEEPING
  MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, chunk != NULL && (chunk->flags & MS_OBJ_MARK) != 0);  // arena 尚未清扫 → 黑
  // 无 old 块 → 空闲不足 → 惰性 assist 清扫（含该 arena：黑 chunk 保活并清位；白 seedChunk 回池）
  MsObj* born = gcOldAlloc(&vm, 64);
  EXPECT_EQ(ctx, 0, (int)born->flags);  // 白：STW#2 快照之后分配，清扫不触及
  gcMajorFinish(&vm);
  EXPECT(ctx, (born->flags & MS_OBJ_FREE) == 0);         // 未并入空闲段
  EXPECT_EQ(ctx, 0, (int)(born->flags & MS_OBJ_MARK));   // 白诞生：清扫不改其色
  EXPECT_EQ(ctx, 0, (int)(chunk->flags & MS_OBJ_MARK));  // 黑 chunk：arena 清扫步清位（下轮可重新置色）
  EXPECT_EQ(ctx, 1, (long long)h->slabCount);            // 在用 chunk 未回池
  gcSetGcThreadHold(&vm, false);
  msVmFree(&vm);
}

// ---- 核心交错的确定性用例（Task 5 Step 5.9）----

// 堆结构审计（阶段 OFF、mutator 静止时）：块走查闭合、记账闭合、partialBlocks 有界无环无重复且节点升序不重叠、slab
// 记账对称
static void auditOldHeap(TestCtx* ctx, MsVM* vm) {
  GcHeap* h = vm->heap;
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, h->releasedCount == 0 && h->sweepCursor == NULL && h->sweepPermCursor == NULL);
  size_t objSum = 0;
  for (GcBlock* b = h->oldBlocks; b != NULL; b = b->next) {
    expectWalkCloses(ctx, b);
    objSum += (size_t)b->objCount;
  }
  EXPECT_EQ(ctx, (long long)h->oldCount, (long long)objSum);
  size_t partialSum = 0;
  int32_t nPartial = 0;
  GcBlock* seen[4096];
  for (GcBlock* b = h->partialBlocks; b != NULL; b = b->nextPartial) {
    if (nPartial >= 4096) {
      EXPECT(ctx, false);  // 链表有界：成环在此显形
      return;
    }
    for (int32_t i = 0; i < nPartial; i++) {
      if (seen[i] == b) {
        EXPECT(ctx, false);  // 重复入链 / 成环
        return;
      }
    }
    seen[nPartial++] = b;
    size_t sum = 0;
    const MsObj* prev = NULL;
    int32_t hops = 0;
    for (const MsObj* nd = b->freeHead; nd != NULL; nd = nd->next) {
      EXPECT(ctx, (nd->flags & MS_OBJ_FREE) != 0 && nd->size >= sizeof(MsObj) && (nd->size & 15) == 0);
      EXPECT(ctx, (const ms_u8*)nd >= b->base && (const ms_u8*)nd < b->bump);
      EXPECT(ctx, prev == NULL || (const ms_u8*)prev < (const ms_u8*)nd);  // 升序不重叠
      prev = nd;
      sum += nd->size;
      if (++hops > (int32_t)((b->limit - b->base) / 32)) {
        EXPECT(ctx, false);  // 空闲链有界
        break;
      }
    }
    EXPECT_EQ(ctx, (long long)b->freeBytes, (long long)sum);
    partialSum += b->freeBytes;
  }
  EXPECT_EQ(ctx, (long long)h->oldFree, (long long)partialSum);
  int32_t usedSum = 0;
  size_t bytesSum = 0;
  for (int p = 0; p < MS_SLAB_COUNT; p++) {
    if (h->slabChunk[p] == 0) {
      continue;
    }
    for (GcSlabArena* a = h->slabArena[p]; a != NULL; a = a->next) {
      int32_t inUse = 0;
      for (int32_t i = 0; i < a->chunkCount; i++) {
        if ((a->inUse[i >> 3] & (ms_u8)(1u << (i & 7))) != 0) {
          inUse++;
        }
      }
      EXPECT_EQ(ctx, (long long)a->usedCount, (long long)inUse);
      usedSum += inUse;
      bytesSum += (size_t)inUse * h->slabChunk[p];
    }
  }
  EXPECT_EQ(ctx, (long long)h->slabCount, (long long)usedSum);
  EXPECT_EQ(ctx, (long long)h->slabBytes, (long long)bytesSum);
}

TEST(lazySweepWithConcurrentAllocation) {  // 核心交错：STW#2 后 GC 线程并发清扫，mutator 同时经全部 old 侧路径分配
  char saved[64];  // （慢路径 assist / 封口 / 新块 / large / slab 新 arena / minor 晋升）
  const char* force = getenv("MS_FORCE_GC");  // 受控非 force：强制 full 会在安全点提前完成周期
  snprintf(saved, sizeof(saved), "%s", force != NULL ? force : "");
  setEnv("MS_FORCE_GC", "");
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  const int32_t kLive = 200;
  MsObjList* graph = oldListRaw(&vm);  // 有根存活图（old 不可移动：本地指针即栈槽 root 的稳定视图）
  MsObjList* slabLive = oldListRaw(&vm);  // 有根 slab chunk（跨周期存活）
  msVmPush(&vm, msValueObj(&graph->head));
  msVmPush(&vm, msValueObj(&slabLive->head));
  for (int32_t i = 0; i < kLive; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);
    EXPECT(ctx, msObjListPush(&vm, graph, msValueObj(&n->head)));
  }
  ms_u64 sum = (ms_u64)kLive * ((ms_u64)kLive + 1) / 2;
  for (int round = 0; round < 3; round++) {
    gcSetGcThreadHold(&vm, true);  // 每轮重新按住：STW#1/STW#2 与首个慢路径分配期间只有 mutator 推进
    for (int i = 0; i < 300; i++) {
      (void)oldNode(&vm, 0xAB00);
    }  // 小垃圾
    for (int i = 0; i < 400; i++) {
      (void)gcOldAlloc(&vm, 60000);
    }  // ~200 个纯垃圾块：并发清扫撑过整个风暴
    for (int i = 0; i < 4; i++) {
      (void)gcLargeAlloc(&vm, 40 * 1024);
    }
    for (int i = 0; i < 60; i++) {
      (void)msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
    }
    for (int i = 0; i < 20; i++) {  // 有根 UPVALUE chunk：出生相位各异
      MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
      EXPECT(ctx, chunk != NULL && msObjListPush(&vm, slabLive, msValueObj(chunk)));
    }
    for (int i = 0; i < 20; i++) {  // 稀释：链表有界，顺带覆盖 chunk 回池与同址复用
      MsValue out = msValueNil();
      EXPECT(ctx, msObjListRemoveAt(&vm, slabLive, 0, &out));
    }
    {  // 确定性尾块预备：当前尾块精确填满，再让 90KB 白垃圾落进新块。STW#2 时快照尾块 freeHead == NULL、余量
       // 131072 − 90000 − 4000（下方恰 50 个 80B 晋升）= 37072：放不下 70KB；块内有黑有白 → 清扫后必重建出空闲段
      GcBlock* t = h->oldTail;
      size_t resid = (size_t)(t->limit - t->bump) & ~(size_t)15;
      if (resid >= 16) {
        (void)gcOldAlloc(&vm, resid);
      }
      (void)gcOldAlloc(&vm, 90000);
    }
    gcMajorStart(&vm);
    for (int32_t i = round % 4; i < kLive; i += 4) {  // 标记期经屏障改图（慢路径）+ 安全点 assist
      TestNode* fresh = oldNode(&vm, (ms_u64)i + 1);
      EXPECT(ctx, msObjListSet(&vm, graph, i, msValueObj(&fresh->head)));
      gcSafepoint(&vm);
    }
    gcMajorFinishMark(&vm);  // 同步 STW#2 → SWEEPING：返回时 GC 线程（被按住）一步未扫
    EXPECT_EQ(ctx, GC_PHASE_SWEEPING, (int)gcPhaseLoad(h));
    for (int i = 0; i < 20; i++) {  // 快照后新建的 BOUND arena（本堆首次使用该池）：白诞生，本周期不得回收
      MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_BOUND_METHOD, sizeof(MsObjBoundMethod));
      EXPECT(ctx, chunk != NULL && msObjListPush(&vm, slabLive, msValueObj(chunk)));
    }
    (void)gcOldAlloc(&vm, MS_OLD_BLOCK);  // 慢路径：整块请求，free-list 永无可容段（整块空闲者已摘链释放）→ assist 8 块
                                          // → 封口尚未被扫的快照尾块（守卫拦下入链）
    EXPECT_EQ(ctx, (long long)(round + 1), (long long)h->guardedSeals);  // 每轮恰一次：线程被按住，交错完全确定
    gcSetGcThreadHold(&vm, false);  // 放行并唤醒：GC 线程开始并发清扫剩余的 ~190 块
    for (int i = 0; i < 29; i++) {
      (void)gcOldAlloc(&vm, 70000);
    }  // 慢路径风暴：未命中 → assist → 封口 → 新块
    for (int i = 0; i < 200; i++) {
      (void)gcOldAlloc(&vm, 80);
    }  // free-list 命中 / 尾块 bump
    for (int i = 0; i < 5; i++) {
      (void)gcLargeAlloc(&vm, 150000);
    }
    for (int i = 0; i < 600; i++) {
      (void)msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
    }
    for (int i = 0; i < 10; i++) {
      (void)oldNode(&vm, 0xCD00);
    }  // minor 与清扫步并发
    gcMajorFinish(&vm);
    auditOldHeap(ctx, &vm);
    ms_u64 got = 0;
    for (int32_t i = 0; i < kLive; i++) {  // 存活图：校验和、未被并入空闲段、槽位引用有效
      if (graph->items[i].kind != MS_VAL_OBJ) {
        EXPECT(ctx, false);
        break;
      }
      TestNode* n = (TestNode*)graph->items[i].as.obj;
      got += n->magic;
      EXPECT(ctx, (n->head.flags & MS_OBJ_FREE) == 0 && gcSlotRefValid(&vm, &graph->items[i]));
    }
    EXPECT_EQ(ctx, (long long)sum, (long long)got);
    for (int32_t i = 0; i < slabLive->count; i++) {  // 有根 slab chunk（含快照后新 arena 的 BOUND chunk）存活
      EXPECT(ctx, msSlabChunkInUse(h, slabLive->items[i].as.obj) && gcSlotRefValid(&vm, &slabLive->items[i]));
    }
  }
  msVmFree(&vm);
  setEnv("MS_FORCE_GC", saved);
}

TEST(handleRootSurvivesFull) {  // 仅 handle 引用的对象跨 full GC（含 minor 移动）可达；取值恒为现址
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  MsObjList* obj = msObjListNew(&vm);
  EXPECT(ctx, obj != NULL);
  MsObj* addr = &obj->head;
  MsGcHandle hd = gcHandleRoot(&vm, msValueObj(addr));
  EXPECT(ctx, hd >= 0);
  EXPECT_EQ(ctx, 1, (long long)gcHandleCount(h));
  gcCollectAll(&vm);  // 栈上无强引用：仅 handle 注册表为 root
  MsValue got = gcHandleValue(&vm, hd);
  EXPECT(ctx, gcSlotRefValid(&vm, &got));  // 现址有效：活跃半空间副本，非 from-space 残骸（免解引，先于下方解引用）
  EXPECT(ctx, got.kind == MS_VAL_OBJ && got.as.obj->type == MS_OBJ_LIST);  // minor 复制后槽已修正
  EXPECT(ctx, got.as.obj != addr);                                         // 取值恒为现址：minor 已移动对象
  EXPECT(ctx, ((MsObjList*)got.as.obj)->count == 0);
  msVmFree(&vm);
}

TEST(handleUnrootReleases) {  // 解除后无其他引用 → 回收；空位复用（索引稳定）；陈旧 handle 取值为 nil
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  MsValue neg = gcHandleValue(&vm, -1);  // 越界（负）：nil
  EXPECT(ctx, msIsNil(&neg));
  MsValue pos = gcHandleValue(&vm, 1 << 30);  // 越界（正向）：nil
  EXPECT(ctx, msIsNil(&pos));
  gcHandleUnroot(&vm, -1);  // 越界解除：no-op——计数不变；下方 spare/hd 仍取索引 0，亦证空位栈未被污染
  gcHandleUnroot(&vm, 1 << 30);
  EXPECT_EQ(ctx, 0, (long long)gcHandleCount(h));
  MsObjList* obj = msObjListNew(&vm);
  EXPECT(ctx, obj != NULL);
  msVmPush(&vm, msValueObj(&obj->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 晋升 old：回收须经 major
  MsGcHandle spare = gcHandleRoot(&vm, msValueNil());
  gcHandleUnroot(&vm, spare);  // 先占后放：空位栈复用
  MsGcHandle hd = gcHandleRoot(&vm, vm.stack[vm.stackTop - 1]);
  EXPECT_EQ(ctx, 0, (long long)hd);  // 复用空位 0（稳定槽索引）
  vm.stackTop = 0;                   // 弹强引用
  gcCollectAll(&vm);
  MsValue got = gcHandleValue(&vm, hd);
  EXPECT(ctx, gcSlotRefValid(&vm, &got));  // 仅 handle 为 root：存活（免解引——已清扫者即在此显形，而非读到残骸）
  EXPECT(ctx, got.kind == MS_VAL_OBJ && !gcIsYoung(h, got.as.obj));
  gcHandleUnroot(&vm, hd);
  EXPECT_EQ(ctx, 0, (long long)gcHandleCount(h));
  gcCollectAll(&vm);
  MsValue stale = gcHandleValue(&vm, hd);
  EXPECT(ctx, msIsNil(&stale));               // 陈旧 handle：槽已置 nil
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);  // 无 root → 回收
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
      slackGrantKeepsWalkProtocol,
      tailSealedOnSupersede,
      splitTakesFrontAndUnlinksFullBlock,
      regularBlockReleasedAfterFinalize,
      sealedResidualNeverUnderflows,
      sealOfPendingTailSkipsPartialLink,
      sealOfPostSnapshotTailLinks,
      sealAfterSweepLinksOnce,
      tricolorInvariant,
      validateMarksMidCycle,
      youngToOldEdgeCovered,
      promotedCopyKeepsGrantedSize,
      bornDuringMarkNotSwept,
      automaticMajorViaSafepoint,
      barrierSlowPathsShadeDuringMarking,
      largeOnlyGrowthTriggersPacer,
      oldAllocationFeedsAssistDebt,
      forcedFullClearsMinorPending,
      slotRefValidity,
      concurrentCycleKeepsGraph,
      deletionBarrierKeepsOldValue,
      mutatorAssistQuota,
      stwDurationsReported,
      bornDuringSweepNotSwept,
      lazySweepWithConcurrentAllocation,
      handleRootSurvivesFull,
      handleUnrootReleases,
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
