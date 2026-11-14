// slab 池实现（T022，22 §9）：{type, size} → 池类静态注册表（尺寸编译期常量）
#include "obj/slab.h"

#include <string.h>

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

MsObj* msSlabAlloc(struct MsVM* vm, MsObjType type, size_t size) {
  MsSlabPool pool;
  if (!slabPoolOf(type, size, &pool)) {
    return msObjAlloc(vm, type, size);
  }
  GcHeap* heap = vm->heap;
  msVmAllocGuard(vm);
  void* head = heap->slabFree[pool];
  if (head == NULL) {
    heap->slabMalloc[pool]++;
    return msObjAlloc(vm, type, size);  // 池空：新块（sweep 后入池复用）
  }
  void* next;
  memcpy(&next, head, sizeof(next));  // 块首字 = next（memcpy 免别名 UB）
  heap->slabFree[pool] = next;
  MsObj* obj = (MsObj*)head;
  obj->type = (ms_u8)type;
  obj->flags = 0;
  obj->size = size;
  obj->next = heap->objects;  // 重挂全堆链表（22 §9：GC 兼容）
  heap->objects = obj;
  heap->bytes += size;
  heap->count++;
  heap->slabHit[pool]++;
  return obj;
}

// T027 预埋：weakref 清理须在本函数覆写对象头之前完成（sweep 内顺序依赖）
bool msSlabRecycle(GcHeap* heap, MsObj* obj) {
  if (heap->slabOff) {
    return false;  // 调试开关：不入池，走真 free（ASan 可见）
  }
  MsSlabPool pool;
  if (!slabPoolOf((MsObjType)obj->type, obj->size, &pool)) {
    return false;
  }
  void* head = heap->slabFree[pool];
  memcpy(obj, &head, sizeof(head));  // 头部复用作链节点（对象已死，字段可覆写）
  heap->slabFree[pool] = obj;
  heap->slabRecycle[pool]++;
  return true;
}
