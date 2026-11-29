// slab 对象池（T022 → T026 arena 化）：Upvalue/BoundMethod/Iterator 定长 chunk 居 64KB arena
// （old 性质，不复制）；free-list 同址复用 + 尾 arena bump；死 chunk 经 major 清扫入池（msSlabSweepArena）
#ifndef INCLUDE_MS_OBJ_SLAB_H_
#define INCLUDE_MS_OBJ_SLAB_H_

#include "gc/gc.h"
#include "obj/obj.h"

// 池化分配：free-list 命中同址复用（置 in-use 位），否则尾 arena bump（满 64KB 链新 arena）；
// 非池类/异尺寸回落通用 msObjAlloc。arena 为 old 性质：不挂 heap->objects，永不复制。
// T027：并发基础设施存在即整体持 GC 锁（free-list 与清扫回池互斥；计数锁内改动）；
// 诞生色按 spec §5（MARKING 黑 / SWEEPING 期未清扫 arena 黑、其余白）
MsObj* msSlabAlloc(struct MsVM* vm, MsObjType type, size_t size);
// 死对象入池：清 in-use 位 + 对称记账递减 + 压 free-list（slabOff 仅跳过入池，chunk 滞留 arena 待 heapFree）；
// 返回 false ⇔ 非 arena 所有（异路径 malloc 池形对象）——仅此时调用方可真 free（禁止 free arena 内块）
bool msSlabRecycle(GcHeap* heap, MsObj* obj);
// chunk 定长尺寸注册 + arena 链头清零（gcHeapInit 调用；尺寸取池类 sizeof 编译期来源）
void gcSlabInit(GcHeap* heap);
// major 清扫的 arena 面：在用未置色且非永久的 chunk 回收入池（gcSweepStep 每步一个 arena，调用方持 GC 锁）
void msSlabSweepArena(GcHeap* heap, int pool, GcSlabArena* a);
// chunk 在用判定（屏障槽位绊线 gcSlotRefValid 用；只读诊断路径）：obj 居某池 arena 链内且 in-use 位置位；
// 不在任何 arena 链内 → false
bool msSlabChunkInUse(const GcHeap* heap, const MsObj* obj);
// 池内在用 chunk 的遍历回调（obj = chunk 首址；T027 弱表走查用）
typedef void (*MsSlabChunkFn)(MsObj* obj, void* ctx);
// 按 arena 链序遍历 pool 的全部在用 chunk 并逐个回调（T027：弱表 = WEAKREF 池在用 chunk 全集）。
// 与清扫互斥：调用方持 GC 锁（或无并发基础设施——无 GC 线程）；回调内不得分配/改动 arena 链
void msSlabForEachInUse(GcHeap* heap, MsSlabPool pool, MsSlabChunkFn fn, void* ctx);

#endif  // INCLUDE_MS_OBJ_SLAB_H_
