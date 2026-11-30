// sweep 实现（T027，23-gc §4 阶段 4；spec §7）
#include "gc/gc_sweep.h"

#include <stdlib.h>

#include "plat/plat_time.h"

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"
#include "obj/slab.h"

#define GC_FREE_MIN ((size_t)32)  // 空闲段可分裂余量下限（不足则整段授予）

size_t gcOldActive(const GcHeap* heap) { return heap->oldBytes - heap->oldFree + heap->slabBytes; }

void gcSweepBegin(MsVM* vm) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(heap->sweepCursor == NULL && heap->releasedCount == 0);  // 上一周期已 finalize（否则待释放块被丢弃）
  heap->cycleNo++;
  heap->sweepTail = heap->oldTail;  // 清扫范围：old 链头至 STW#2 时的尾块（之后新建的块不被扫到）
  heap->sweepEnd = heap->oldTail != NULL ? heap->oldTail->bump : NULL;  // 尾块上界：其后对象为白且不扫
  heap->sweepCursor = heap->oldBlocks;
  heap->sweepPrev = NULL;
  heap->sweepPermCursor = heap->permBlocks;  // old 链扫毕后依次：perm 清位 → slab arena 回池
  heap->sweepPool = 0;
  heap->sweepArena = heap->slabArena[0];
  for (int p = 0; p < MS_SLAB_COUNT; p++) {  // slab 清扫范围快照：之后新建的 arena 不属本周期（其 chunk 诞白）
    heap->sweepArenaEnd[p] = heap->slabArenaTail[p] != NULL ? heap->slabArenaTail[p]->seq : 0;
  }
  heap->partialBlocks = NULL;  // free-list 随逐块清扫重建
  heap->releasedCount = 0;
  heap->sweepStartNs = platTimeMonotonicNs();
}

// 死 large 块：记账后摘链入待释放表（真正 free 与区间除名推迟到 finalize——mutator 的 gcCardMark 无锁读区间注册表，
// 清扫器不得改写它）；返回 false = 已摘链
static bool sweepLarge(GcHeap* heap, GcBlock* blk) {
  MsObj* obj = (MsObj*)blk->base;
  if (obj->flags & MS_OBJ_MARK) {
    obj->flags &= (ms_u8)~MS_OBJ_MARK;
    return true;  // 幸存块仍在链上（调用方须据此推进 sweepPrev，否则其后继摘链会把它一并跳过）
  }
  gcFreeData(obj);
  heap->oldCount--;
  heap->oldBytes -= (size_t)(blk->bump - blk->base);
  if (heap->sweepPrev != NULL) {
    heap->sweepPrev->next = blk->next;
  } else {
    heap->oldBlocks = blk->next;
  }
  if (heap->oldTail == blk) {
    heap->oldTail = heap->sweepPrev;
  }
  blk->next = NULL;
  MS_ARRAY_PUSH(heap->releasedBlocks, heap->releasedCount, heap->releasedCap, blk);
  return false;
}

// 常规块清扫；返回 false = 整块空闲且非当前尾块（已摘链释放）。
// 已置色 → 清 MARK；未置色非空闲 → freeFn 后并入空闲段；相邻空闲段合并（段首 size 累加，中间节点头不再被步进）
static bool sweepRegular(GcHeap* heap, GcBlock* blk) {
  ms_u8* end = blk->bump;
  if (blk == heap->sweepTail && heap->sweepEnd < end) {
    end = heap->sweepEnd;
  }
  heap->oldFree -= blk->freeBytes;  // 上轮 free-list 随重建作废
  blk->freeHead = NULL;
  blk->freeBytes = 0;
  MsObj** link = &blk->freeHead;
  MsObj* run = NULL;
  bool hasLive = false;
  for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < end; obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    if ((obj->flags & MS_OBJ_FREE) == 0) {
      if (obj->flags & MS_OBJ_MARK) {
        obj->flags &= (ms_u8)~MS_OBJ_MARK;
        hasLive = true;
        run = NULL;
        continue;
      }
      gcFreeData(obj);  // 死对象：释放外部数组（list items / map slots / 协程栈）
      heap->oldCount--;
      blk->objCount--;
      obj->flags = MS_OBJ_FREE;
      obj->type = 0xFF;
    }
    if (run == NULL) {
      *link = obj;
      link = &obj->next;
      run = obj;
    } else {
      run->size += obj->size;
    }
  }
  // 仅 [base, end) 内的死对象成段。被超越的尾块余量不在此处理：尾块被追加超越时已"封口"
  // （gcSealTailResidual：余量成正常空闲节点且 bump = limit，节点恒在 [base, bump) 内——走查协议得以成立）
  *link = NULL;
  for (MsObj* node = blk->freeHead; node != NULL; node = node->next) {
    blk->freeBytes += node->size;
  }
  // 整块空闲且无 STW#2 后诞生对象：摘链入待释放表（尾块保留为 bump 区；内存与区间除名归 finalize）
  if (!hasLive && end == blk->bump && blk != heap->oldTail) {
    if (heap->sweepPrev != NULL) {
      heap->sweepPrev->next = blk->next;
    } else {
      heap->oldBlocks = blk->next;
    }
    heap->oldBytes -= (size_t)(blk->bump - blk->base);
    blk->next = NULL;
    MS_ARRAY_PUSH(heap->releasedBlocks, heap->releasedCount, heap->releasedCap, blk);
    return false;
  }
  if (blk->freeBytes > 0) {
    blk->nextPartial = heap->partialBlocks;
    heap->partialBlocks = blk;
    heap->oldFree += blk->freeBytes;
  }
  return true;
}

bool gcSweepStep(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->sweepCursor != NULL) {
    GcBlock* blk = heap->sweepCursor;
    bool last = blk == heap->sweepTail;
    heap->sweepCursor = last ? NULL : blk->next;
    // 仍在链上者推进 sweepPrev；已摘链入待释放表者（死 large / 整块空闲）sweepPrev 不变
    bool onChain = blk->large ? sweepLarge(heap, blk) : sweepRegular(heap, blk);
    if (onChain) {
      heap->sweepPrev = blk;
    }
    return true;
  }
  if (heap->sweepPermCursor != NULL) {  // perm 永不清扫：仅清标记位（下轮可重新置色）
    GcBlock* blk = heap->sweepPermCursor;
    heap->sweepPermCursor = blk->next;
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < blk->bump; obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      obj->flags &= (ms_u8)~MS_OBJ_MARK;
    }
    return true;
  }
  // 跳过无 chunk 尺寸/已走完的池；遇快照后新建的 arena（seq > sweepArenaEnd）即本池扫毕
  while (heap->sweepPool < MS_SLAB_COUNT && (heap->slabChunk[heap->sweepPool] == 0 || heap->sweepArena == NULL ||
                                             heap->sweepArena->seq > heap->sweepArenaEnd[heap->sweepPool])) {
    heap->sweepPool++;
    heap->sweepArena = heap->sweepPool < MS_SLAB_COUNT ? heap->slabArena[heap->sweepPool] : NULL;
  }
  if (heap->sweepPool >= MS_SLAB_COUNT) {
    return false;  // 本周期清扫完
  }
  GcSlabArena* arena = heap->sweepArena;
  heap->sweepArena = arena->next;
  msSlabSweepArena(heap, heap->sweepPool, arena);
  return true;
}

void gcSweepFinalize(MsVM* vm) {
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  for (int32_t i = 0; i < heap->releasedCount; i++) {  // 已摘链的块（死 large / 整块空闲）：此刻才除名区间并释放
    gcRangeRemove(heap, heap->releasedBlocks[i]->base);
    free(heap->releasedBlocks[i]);
  }
  heap->releasedCount = 0;
  if (heap->sweepStartNs != 0) {  // 重复 finalize 不重复累计（起点在此清零）
    heap->sweepNs += (ms_u64)(platTimeMonotonicNs() - heap->sweepStartNs);
    heap->sweepStartNs = 0;
  }
  heap->sweepCursor = heap->sweepPermCursor = NULL;
  heap->sweepTail = NULL;
  heap->sweepArena = NULL;
  // heapGoal = 存活 × MS_GC_GOAL（23-gc §9）；old 存活 = oldBytes − oldFree（空闲段不计）；溢出封顶 SIZE_MAX
  size_t live = heap->oldBytes - heap->oldFree + heap->permBytes + heap->slabBytes;
  double goal = (double)live * heap->goalRatio;
  heap->heapGoal = goal >= (double)SIZE_MAX ? SIZE_MAX : (size_t)goal;
  if (heap->heapGoal < heap->fullFloor) {
    heap->heapGoal = heap->fullFloor;  // 每轮下限：防"存活≈0 → 目标≈0 → 每安全点一周期"抖动
  }
  heap->majorLiveBytes = heap->oldBytes - heap->oldFree + heap->slabBytes;
  platAtomicStore(&heap->phase, GC_PHASE_OFF, memory_order_relaxed);
  gcUnlockIfActive(vm, lk);
}

MsObj* gcFreeListTake(GcHeap* heap, size_t size16) {
  GcBlock* prev = NULL;
  for (GcBlock* blk = heap->partialBlocks; blk != NULL; prev = blk, blk = blk->nextPartial) {
    MsObj* node = blk->freeHead;
    MsObj* prevNode = NULL;
    while (node != NULL && node->size < size16) {  // 地址有序单链上的首次适应
      prevNode = node;
      node = node->next;
    }
    if (node == NULL) {
      continue;
    }
    MsObj* next = node->next;
    size_t granted =
        node->size;  // 余量不足 GC_FREE_MIN 时整段授予：段长与请求皆 16 的倍数，余量恰 16B——放不下 24B 的
                     // 节点头；若只授予请求尺寸，尾部 16B 既非对象也非空闲节点，按 size 步进的走查在此读垃圾头
    if (node->size - size16 >= GC_FREE_MIN) {  // 分裂：前段分配，余量成新节点（原址保序）
      MsObj* rest = (MsObj*)((ms_u8*)node + size16);
      rest->type = 0xFF;
      rest->flags = MS_OBJ_FREE;
      rest->size = node->size - size16;
      rest->next = node->next;
      node->size = size16;
      next = rest;
      granted = size16;
    }
    if (prevNode != NULL) {
      prevNode->next = next;
    } else {
      blk->freeHead = next;
    }
    blk->freeBytes -= granted;
    heap->oldFree -= granted;
    if (blk->freeHead == NULL) {  // 块已满：摘出 partial 链
      if (prev != NULL) {
        prev->nextPartial = blk->nextPartial;
      } else {
        heap->partialBlocks = blk->nextPartial;
      }
    }
    blk->objCount++;  // 分配成功：在用对象数 +1（清扫对白者 −1，口径对称）
    return node;
  }
  return NULL;
}

// 尾块封口（调用方持锁；在尾块即将被追加的新块超越之前调用）：余量 [bump, limit) ≥ GC_FREE_MIN 时封成一个
// 正常空闲节点并把 bump 推到 limit。节点恒在 [base, bump) 内——按 size 步进的走查协议得以成立；oldBytes 与
// oldFree 同步加账，oldBytes − oldFree 口径不变。封口块随后可被 free-list 分配、被清扫合并，整块释放时按
// bump − base 出账。不封口的后果：余量若直接计入 oldFree 会令 oldBytes − oldFree 下溢；若回收成 bump 之外的
// 节点，从中分配的对象走查不到（freeFn 不执行、永不被清扫、下轮重建节点时覆写其对象头）
void gcSealTailResidual(GcHeap* heap) {
  GcBlock* tail = heap->oldTail;
  if (tail == NULL || tail->large || (size_t)(tail->limit - tail->bump) < GC_FREE_MIN) {
    return;
  }
  MsObj* node = (MsObj*)tail->bump;
  node->type = 0xFF;
  node->flags = MS_OBJ_FREE;
  node->size = (size_t)(tail->limit - tail->bump);
  node->next = NULL;
  if (tail->freeHead != NULL) {  // 已有 free-list：余量地址最高，接在地址有序单链末尾
    MsObj* last = tail->freeHead;
    while (last->next != NULL) {
      last = last->next;
    }
    last->next = node;
  } else {
    tail->freeHead = node;
    // 入 partial 链——除非它正是本清扫窗口尚未扫到的快照尾块：sweepRegular 重建后（若有空闲段）自行入链，
    // 此处先入链即双重入链（nextPartial 成环 → gcFreeListTake 活锁）；其封口节点随重建丢弃，下一轮清扫回收
    if (heap->sweepCursor == NULL || tail != heap->sweepTail) {
      tail->nextPartial = heap->partialBlocks;
      heap->partialBlocks = tail;
    } else {
      heap->guardedSeals++;  // 测试观测：守卫拦下入链（尚待清扫的快照尾块）
    }
  }
  tail->freeBytes += node->size;
  heap->oldBytes += node->size;
  heap->oldFree += node->size;
  tail->bump = tail->limit;
}
