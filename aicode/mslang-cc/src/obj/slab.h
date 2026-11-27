// slab 对象池（T022 → T026 arena 化）：Upvalue/BoundMethod/Iterator 定长 chunk 居 64KB arena
// （old 性质，不复制）；free-list 同址复用 + 尾 arena bump；死 chunk 经 major 清扫入池（msSlabSweepArena）
#ifndef INCLUDE_MS_OBJ_SLAB_H_
#define INCLUDE_MS_OBJ_SLAB_H_

#include "gc/gc.h"
#include "obj/obj.h"

// 池化分配：free-list 命中同址复用（置 in-use 位），否则尾 arena bump（满 64KB 链新 arena）；
// 非池类/异尺寸回落通用 msObjAlloc。arena 为 old 性质：不挂 heap->objects，永不复制
MsObj* msSlabAlloc(struct MsVM* vm, MsObjType type, size_t size);
// 死对象入池：清 in-use 位 + 对称记账递减 + 压 free-list（slabOff 仅跳过入池，chunk 滞留 arena 待 heapFree）；
// 返回 false ⇔ 非 arena 所有（异路径 malloc 池形对象）——仅此时调用方可真 free（禁止 free arena 内块）
bool msSlabRecycle(GcHeap* heap, MsObj* obj);
// chunk 定长尺寸注册 + arena 链头清零（gcHeapInit 调用；尺寸取池类 sizeof 编译期来源）
void gcSlabInit(GcHeap* heap);
// major 清扫的 arena 面：在用未置色且非永久的 chunk 回收入池（gcSweepStep 每步一个 arena，调用方持 GC 锁）
void msSlabSweepArena(GcHeap* heap, int pool, GcSlabArena* a);

#endif  // INCLUDE_MS_OBJ_SLAB_H_
