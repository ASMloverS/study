// sweep（T027，23-gc §4 阶段 4；spec §7）：old 块逐块清扫入 free-list、死 large 块摘链待释放、
// perm 清标记位、slab arena 回池；分配慢路径惰性 assist；finalize 释放并重算 heapGoal
#ifndef INCLUDE_MS_GC_GC_SWEEP_H_
#define INCLUDE_MS_GC_GC_SWEEP_H_

#include "gc/gc.h"

#define GC_SWEEP_ASSIST_MAX 8  // 分配慢路径单次至多 assist 的清扫步数（gc_old.c 消费）

void gcSweepBegin(MsVM* vm);     // 持锁调用：清扫快照（尾块/bump 上界）与游标复位；上一周期须已 finalize（断言）
bool gcSweepStep(MsVM* vm);      // 持锁调用：清扫一步（一个 old/perm 块或一个 slab arena）；false = 本周期清扫完
void gcSweepFinalize(MsVM* vm);  // mutator：释放待释放块 + 重算 heapGoal + 阶段 → OFF。内部自取 GC 锁——
                                 // 本任务阶段调用方不得持锁（互斥量不可重入；Task 4 起锁可重入）
MsObj* gcFreeListTake(GcHeap* heap, size_t size16);  // 持锁调用：partialBlocks 首次适应；余量 < 32B 则整段授予
                                                     //（返回对象的 size 可大于请求——调用方须以 obj->size 为准）
void gcSealTailResidual(GcHeap* heap);               // 持锁调用：尾块即将被追加的新块超越之前封口（余量成空闲节点）
size_t gcOldActive(const GcHeap* heap);              // oldBytes − oldFree + slabBytes

#endif  // INCLUDE_MS_GC_GC_SWEEP_H_
