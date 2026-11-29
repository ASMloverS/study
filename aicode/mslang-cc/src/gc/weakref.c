// WeakRef 实现（T027）
#include "gc/weakref.h"

#include "obj/slab.h"

static void weakFixup(MsObj* obj, void* ctx) {  // msSlabForEachInUse 回调
  MsObjWeak* w = (MsObjWeak*)obj;
  MsObj* t = w->target;
  if (t != NULL && gcIsYoung(((MsVM*)ctx)->heap, t)) {
    w->target = (t->flags & MS_OBJ_FORWARDED) != 0 ? t->next : NULL;  // 转发址 / 已死亡
  }
}

static void weakClear(MsObj* obj, void* ctx) {
  MsObjWeak* w = (MsObjWeak*)obj;
  MsObj* t = w->target;
  // 存活节点（已置色；MARKING 期诞生者即黑）的 target 为非 young 且未置色 → 已死，置空
  if ((w->head.flags & MS_OBJ_MARK) != 0 && t != NULL && !gcIsYoung(((MsVM*)ctx)->heap, t) &&
      (t->flags & MS_OBJ_MARK) == 0) {
    w->target = NULL;
  }
}

MsObjWeak* msObjWeakNew(MsVM* vm, MsObj* target) {
  MsObjWeak* w = (MsObjWeak*)msSlabAlloc(vm, MS_OBJ_WEAKREF, sizeof(MsObjWeak));
  if (w == NULL) {
    return NULL;
  }
  w->target = target;
  return w;
}

MsValue msObjWeakGet(const MsObjWeak* w) {
  return w->target != NULL ? msValueObj(w->target) : msValueNil();
}

void gcWeakFixupMinor(MsVM* vm) {
  msSlabForEachInUse(vm->heap, MS_SLAB_WEAKREF, weakFixup, vm);
}

void gcWeakClearDead(MsVM* vm) {
  msSlabForEachInUse(vm->heap, MS_SLAB_WEAKREF, weakClear, vm);
}
