// slab 对象池（T022，22 §9）：Upvalue/BoundMethod/Iterator 高频短命对象 per-VM free-list
// 池对象经 msSlabAlloc 挂全堆链表（GC 兼容）；sweep 白对象入池代替 free（msSlabRecycle）
#ifndef INCLUDE_MS_OBJ_SLAB_H_
#define INCLUDE_MS_OBJ_SLAB_H_

#include "gc/gc.h"
#include "obj/obj.h"

// 池化分配：池类命中弹出复用（重挂堆链 + 记账），否则通用 msObjAlloc（回收后入池）
MsObj* msSlabAlloc(struct MsVM* vm, MsObjType type, size_t size);
// sweep 白对象入池：池类返回 true（调用方免 free），其余 false
bool msSlabRecycle(GcHeap* heap, MsObj* obj);

#endif  // INCLUDE_MS_OBJ_SLAB_H_
