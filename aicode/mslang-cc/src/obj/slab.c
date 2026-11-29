// slab 池实现（T022，22 §9 → T026 arena 化）：{type, size} → 池类静态注册表（尺寸编译期常量）
// 池对象居 64KB arena 定长 chunk（old 性质，永不复制）；回收洞经 free-list 同址复用，不经 bump；
// arena 整体由 gcHeapFree 释放；死 chunk 回收仅经 major 清扫的 msSlabSweepArena（minor 不置色）
#include "obj/slab.h"

#include <string.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/weakref.h"
#include "obj/obj_func.h"
#include "obj/obj_iter.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "vm/vm.h"

static const struct {
  MsObjType type;
  size_t size;
  MsSlabPool pool;
} kSlabRegistry[] = {
    {MS_OBJ_UPVALUE, sizeof(MsObjUpvalue), MS_SLAB_UPVALUE},
    {MS_OBJ_BOUND_METHOD, sizeof(MsObjBoundMethod), MS_SLAB_BOUND},
    {MS_OBJ_ITERATOR, sizeof(MsObjIter), MS_SLAB_ITER},
    {MS_OBJ_ITERATOR, sizeof(MsObjStrIter), MS_SLAB_STR_ITER},
    {MS_OBJ_ITERATOR, sizeof(MsObjListIter), MS_SLAB_LIST_ITER},
    {MS_OBJ_WEAKREF, sizeof(MsObjWeak), MS_SLAB_WEAKREF},
};
// x64 下 StrIter/ListIter 同尺寸（48B）合流至首匹配池：LIST_ITER 计数恒零属预期（按尺寸池化自适应）

static bool slabPoolOf(MsObjType type, size_t size, MsSlabPool* out) {
  for (size_t i = 0; i < sizeof(kSlabRegistry) / sizeof(kSlabRegistry[0]); i++) {
    if (kSlabRegistry[i].type == type && kSlabRegistry[i].size == size) {
      *out = kSlabRegistry[i].pool;
      return true;
    }
  }
  return false;  // 非池类/异尺寸（FAM 变长等）：通用路径
}

// ---- arena 基础设施（T026，23-gc §1）----

static ms_u8* arenaData(GcSlabArena* a) { return (ms_u8*)(a + 1); }

static void chunkInUseSet(GcSlabArena* a, int32_t idx, bool on) {
  if (on) {
    a->inUse[idx >> 3] |= (ms_u8)(1u << (idx & 7));
  } else {
    a->inUse[idx >> 3] &= (ms_u8)~(1u << (idx & 7));
  }
}

static bool chunkInUse(const GcSlabArena* a, int32_t idx) {
  return (a->inUse[idx >> 3] & (ms_u8)(1u << (idx & 7))) != 0;
}

// 新 arena 链尾：64KB 目标容量按定长 chunk 取整（超大池类单 chunk 独占）；整体 calloc 零基
static GcSlabArena* arenaNew(GcHeap* heap, MsSlabPool pool) {
  size_t chunkSize = heap->slabChunk[pool];
  MS_ASSERT(chunkSize >= sizeof(MsObj));
  int32_t chunkCount = (int32_t)(MS_SLAB_ARENA / chunkSize);
  if (chunkCount < 1) {
    chunkCount = 1;
  }
  GcSlabArena* a = calloc(1, sizeof(GcSlabArena) + chunkSize * (size_t)chunkCount);
  MS_ASSERT(a != NULL);
  a->inUse = calloc(1, (size_t)((chunkCount + 7) / 8));
  MS_ASSERT(a->inUse != NULL);
  a->chunkCount = chunkCount;
  a->seq = ++heap->slabSeq;  // T027：创建序号（清扫范围快照之后新建的 arena 不属本周期）
  if (heap->slabArenaTail[pool] == NULL) {
    heap->slabArena[pool] = a;
  } else {
    heap->slabArenaTail[pool]->next = a;
  }
  heap->slabArenaTail[pool] = a;
  gcRangeAdd(heap, arenaData(a), arenaData(a) + chunkSize * (size_t)chunkCount, NULL,
             a);  // T026：arena 数据区入区间注册表（gcCardMark 宿主反查）
  return a;
}

// 反查 chunk 所属 arena 与下标（free-list 弹出/回收置位用；池内 arena 少，线性足够）
static GcSlabArena* arenaOf(const GcHeap* heap, MsSlabPool pool, const MsObj* obj, int32_t* idx) {
  size_t chunkSize = heap->slabChunk[pool];
  for (GcSlabArena* a = heap->slabArena[pool]; a != NULL; a = a->next) {
    ms_u8* data = arenaData(a);
    if ((const ms_u8*)obj >= data && (const ms_u8*)obj < data + chunkSize * (size_t)a->chunkCount) {
      *idx = (int32_t)(((const ms_u8*)obj - data) / chunkSize);
      return a;
    }
  }
  return NULL;
}

bool msSlabChunkInUse(const GcHeap* heap, const MsObj* obj) {
  for (int p = 0; p < MS_SLAB_COUNT; p++) {  // 区间注册表项不带池下标：逐池试（未注册池类无 chunk 尺寸，跳过防除零）
    int32_t idx = 0;  // arenaOf 命中时必写（初始化仅为消 C4701：编译器跨函数不可见）
    GcSlabArena* a = heap->slabChunk[p] != 0 ? arenaOf(heap, (MsSlabPool)p, obj, &idx) : NULL;
    if (a != NULL) {
      return chunkInUse(a, idx);
    }
  }
  return false;
}

// 死 chunk 收口：清 in-use 位 + 对称记账递减；入池时首字复用作 free-list 链节点（调用方已判死）
static void chunkRetire(GcHeap* heap, MsSlabPool pool, GcSlabArena* a, int32_t idx, MsObj* obj) {
  chunkInUseSet(a, idx, false);
  a->usedCount--;
  size_t chunkSize = heap->slabChunk[pool];
  heap->slabBytes -= chunkSize;   // 四计数汇总口径（gcHeapBytes/guard；T026）
  heap->slabCount--;
  if (!heap->slabOff) {
    void* head = heap->slabFree[pool];
    memcpy(obj, &head, sizeof(head));  // 头部复用作链节点（对象已死，字段可覆写）
    heap->slabFree[pool] = obj;
    heap->slabRecycle[pool]++;
  }  // slabOff：不入池——chunk 滞留 arena 待 heapFree 整体释放（ASan 由 heapFree 兜底）
}

void gcSlabInit(GcHeap* heap) {
  for (size_t i = 0; i < sizeof(kSlabRegistry) / sizeof(kSlabRegistry[0]); i++) {
    heap->slabChunk[kSlabRegistry[i].pool] = kSlabRegistry[i].size;
  }
  for (int p = 0; p < MS_SLAB_COUNT; p++) {
    heap->slabArena[p] = NULL;
    heap->slabArenaTail[p] = NULL;
  }
}

// slab 诞生色（spec §5）：MARKING → 黑；SWEEPING 且所在 arena 属本周期清扫范围（seq ≤ 快照）且尚未清扫 → 黑
//（由该 arena 的清扫步清位）；其余（已清扫 / 快照后新建）→ 白——不被本周期扫到
static ms_u8 slabBornFlags(const GcHeap* heap, MsSlabPool pool, const GcSlabArena* a) {
  if (heap->conc == NULL) {
    return 0;
  }
  if (gcIsMarking(heap)) {
    return MS_OBJ_MARK;
  }
  bool inSweep = gcPhaseLoad(heap) == GC_PHASE_SWEEPING && a->sweptCycle != heap->cycleNo &&
                 a->seq <= heap->sweepArenaEnd[pool];
  return inSweep ? MS_OBJ_MARK : 0;
}

MsObj* msSlabAlloc(struct MsVM* vm, MsObjType type, size_t size) {
  MsSlabPool pool;
  if (!slabPoolOf(type, size, &pool)) {
    return msObjAlloc(vm, type, size);  // 非池类/异尺寸：通用路径
  }
  GcHeap* heap = vm->heap;
  if (msVmAllocGuard(vm)) {  // arena 满 → 新 arena（64KB malloc 非 GC 路径）前的总量/heapGoal 检查
    return NULL;  // 前瞻（里程碑 C 后 OOM 在安全点置槽；guard 恒 false——返回值保留给未来分配点即时失败）
  }
  size_t chunkSize = heap->slabChunk[pool];
  // T027：并发基础设施存在即持 GC 锁（可重入）——free-list 与清扫器回池互斥，诞生色与计数须在锁内判定/改动
  bool lk = gcLockIfActive(vm);
  MsObj* obj = heap->slabFree[pool];
  GcSlabArena* a;
  if (obj != NULL) {  // free-list 命中：同址复用（回收洞只经池，不回 bump）
    memcpy(&heap->slabFree[pool], obj, sizeof(heap->slabFree[pool]));  // 块首字 = next（memcpy 免别名 UB）
    int32_t idx;
    a = arenaOf(heap, pool, obj, &idx);
    MS_ASSERT(a != NULL);
    chunkInUseSet(a, idx, true);
    a->usedCount++;
    heap->slabHit[pool]++;
  } else {  // 池空：尾 arena bump 新 chunk（满 → 新 arena 链尾）
    a = heap->slabArenaTail[pool];
    if (a == NULL || a->bumpIdx >= a->chunkCount) {
      a = arenaNew(heap, pool);
    }
    int32_t idx = a->bumpIdx++;
    obj = (MsObj*)(arenaData(a) + (size_t)idx * chunkSize);
    chunkInUseSet(a, idx, true);
    a->usedCount++;
    heap->slabMalloc[pool]++;  // 新 chunk（沿用"池空新块"逐对象计数口径）
  }
  obj->type = (ms_u8)type;
  obj->flags = slabBornFlags(heap, pool, a);  // T027 分配色（spec §5）
  obj->size = chunkSize;  // 定长（枚举按 slabChunk 步进，size 仅供记账对称）
  // T026：arena 为 old 性质，永不复制；四计数汇总口径（slabBytes/slabCount 即总量组成）
  heap->slabBytes += chunkSize;
  heap->slabCount++;
  gcBornOldNote(vm, chunkSize);  // 锁内记账：assistDebt / markTotalEst 与 GC 线程的 assist 读互斥（同 gcOldAlloc）
  gcUnlockIfActive(vm, lk);
  return obj;
}

// T027 预埋：weakref 清理须在本函数覆写对象头之前完成（sweep 内顺序依赖）
// 契约（T026）：false ⇔ 对象非 arena 所有（异路径 malloc 池形对象）——仅此时调用方可真 free；
// arena chunk 恒回收（slabOff 仅跳过入池，见 chunkRetire），滞留 arena 待 heapFree 整体释放
bool msSlabRecycle(GcHeap* heap, MsObj* obj) {
  MsSlabPool pool;
  if (!slabPoolOf((MsObjType)obj->type, obj->size, &pool)) {
    return false;
  }
  int32_t idx;
  GcSlabArena* a = arenaOf(heap, pool, obj, &idx);
  if (a == NULL) {
    return false;  // 非 arena chunk（异路径 malloc 对象）：调用方真 free 兜底
  }
  MS_ASSERT(chunkInUse(a, idx));  // 在用 chunk 方可回收：重复/已回收洞属契约不可达（repo 惯例断言）
  chunkRetire(heap, pool, a, idx, obj);
  return true;
}

// major 清扫的 arena 面（gc/gc_sweep.c 每步一个 arena，调用方持 GC 锁）：在用未置色且非永久的 chunk 回收入池
// （幸存 chunk 的 MARK 位随清扫清除）；池类均无 freeFn。minor 不得调用（FORWARD 模式不置色，会误判活 chunk）
void msSlabSweepArena(GcHeap* heap, int pool, GcSlabArena* a) {
  size_t chunkSize = heap->slabChunk[pool];
  ms_u8* data = arenaData(a);
  for (int32_t i = 0; i < a->chunkCount; i++) {
    if (!chunkInUse(a, i)) {
      continue;  // free-list 回收洞 / 未发 chunk：无有效对象头可判
    }
    MsObj* obj = (MsObj*)(data + (size_t)i * chunkSize);
    if (obj->flags & (MS_OBJ_MARK | MS_OBJ_PERMANENT)) {
      obj->flags &= (ms_u8)~MS_OBJ_MARK;
    } else {
      chunkRetire(heap, (MsSlabPool)pool, a, i, obj);
    }
  }
  a->sweptCycle = heap->cycleNo;  // T027：本周期已清扫——其后出生于此 arena 的 chunk 为白（slabBornFlags）
}

void msSlabForEachInUse(GcHeap* heap, MsSlabPool pool, MsSlabChunkFn fn, void* ctx) {
  size_t chunkSize = heap->slabChunk[pool];
  for (GcSlabArena* a = heap->slabArena[pool]; a != NULL; a = a->next) {
    ms_u8* data = arenaData(a);
    for (int32_t idx = 0; idx < a->bumpIdx; idx++) {  // bumpIdx 以下为已发 chunk（含回收洞）
      if (chunkInUse(a, idx)) {
        fn((MsObj*)(data + (size_t)idx * chunkSize), ctx);
      }
    }
  }
}
