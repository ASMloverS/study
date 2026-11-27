// sweep 实现（T027，23-gc §4 阶段 4；spec §7）
#include "gc/gc_sweep.h"

#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"
#include "plat/plat_time.h"

#define GC_FREE_MIN ((size_t)32)  // 空闲段可分裂余量下限（不足则整段分配）

size_t gcOldActive(const GcHeap* heap) {
  return heap->oldBytes - heap->oldFree + heap->slabBytes;
}

void gcSweepBegin(MsVM* vm) {
  GcHeap* heap = vm->heap;
  heap->cycleNo++;
  heap->sweepTail = heap->oldTail;  // 清扫范围：old 链头至 STW#2 时的尾块（之后新建的块不被扫到）
  heap->sweepEnd = heap->oldTail != NULL ? heap->oldTail->bump : NULL;  // 尾块上界：其后对象为白且不扫
  heap->sweepCursor = heap->oldBlocks;
  heap->sweepPrev = NULL;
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
  // 非当前尾块的尾部欠额 [bump, limit)（大请求致尾块提前让位的历史余量）并入 free-list
  if (blk != heap->oldTail && (size_t)(blk->limit - blk->bump) >= GC_FREE_MIN) {
    MsObj* tailNode = (MsObj*)blk->bump;
    tailNode->type = 0xFF;
    tailNode->flags = MS_OBJ_FREE;
    tailNode->size = (size_t)(blk->limit - blk->bump);
    *link = tailNode;
    link = &tailNode->next;
  }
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
  return false;  // （Task 4：perm 清位与 slab arena 清理接入于此）
}

void gcSweepFinalize(MsVM* vm) {
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  for (int32_t i = 0; i < heap->releasedCount; i++) {  // 已摘链的块（死 large / 整块空闲）：此刻才除名区间并释放
    gcRangeRemove(heap, heap->releasedBlocks[i]->base);
    free(heap->releasedBlocks[i]);
  }
  heap->releasedCount = 0;
  heap->sweepCursor = heap->sweepPermCursor = NULL;
  heap->sweepTail = NULL;
  heap->sweepArena = NULL;
  heap->sweepNs += (ms_u64)(platTimeMonotonicNs() - heap->sweepStartNs);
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
    if (node->size - size16 >= GC_FREE_MIN) {  // 分裂：前段分配，余量成新节点（原址保序）
      MsObj* rest = (MsObj*)((ms_u8*)node + size16);
      rest->type = 0xFF;
      rest->flags = MS_OBJ_FREE;
      rest->size = node->size - size16;
      rest->next = node->next;
      node->size = size16;
      next = rest;
    }
    if (prevNode != NULL) {
      prevNode->next = next;
    } else {
      blk->freeHead = next;
    }
    blk->freeBytes -= size16;
    heap->oldFree -= size16;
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
