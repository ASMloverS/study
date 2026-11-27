// sweep（T027，23-gc §4 阶段 4；spec §7）：old 块逐块清扫入 free-list、死 large 块摘链待释放、
// perm 清标记位、slab arena 回池；分配慢路径惰性 assist；finalize 释放并重算 heapGoal
#ifndef INCLUDE_MS_GC_GC_SWEEP_H_
#define INCLUDE_MS_GC_GC_SWEEP_H_

#include "gc/gc.h"

#define GC_SWEEP_ASSIST_MAX 8  // 分配慢路径单次至多 assist 的清扫步数（gc_old.c 消费）

void gcSweepBegin(MsVM* vm);     // STW#2 末尾（持锁）：清扫快照（尾块/bump 上界）与游标复位
bool gcSweepStep(MsVM* vm);      // 持锁调用：清扫一步（一个 old/perm 块或一个 slab arena）；false = 本周期清扫完
void gcSweepFinalize(MsVM* vm);  // mutator：释放待释放块 + 重算 heapGoal + 阶段 → OFF
MsObj* gcFreeListTake(GcHeap* heap, size_t size16);  // 持锁调用：partialBlocks 首次适应（可分裂）
size_t gcOldActive(const GcHeap* heap);              // oldBytes − oldFree + slabBytes

#endif  // INCLUDE_MS_GC_GC_SWEEP_H_
