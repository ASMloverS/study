// Shape 转移链实现（T022，22 §6）：同构对象共享布局；溢出惰性生长
// GC 纪律（D6）：子 Shape/溢出 list 构造期经 VM 栈临时 root；inst 由调用方 root（API 契约）
#include "obj/shape.h"

#include "gc/gc.h"
#include "obj/obj_list.h"

static MsShape* shapeNew(MsVM* vm, MsShape* parent, const MsObjString* addName) {
  MsShape* s = (MsShape*)msObjAlloc(vm, MS_OBJ_SHAPE, sizeof(MsShape));
  if (s == NULL) {
    return NULL;
  }
  s->parent = parent;
  s->fields = NULL;  // 载荷先置 NULL：root 期间 GC 经 markFn 走到（D6）
  s->count = parent != NULL ? parent->count + 1 : 0;
  s->transitions = NULL;
  if (!msVmPush(vm, msValueObj(&s->head))) {  // 构造期临时 root
    return NULL;  // StackOverflow 槽已置；孤儿 s 交 GC 回收
  }
  s->fields = msObjMapNew(vm);
  s->transitions = msObjMapNew(vm);
  if (s->fields == NULL || s->transitions == NULL) {
    vm->stackTop--;
    return NULL;
  }
  if (parent != NULL) {  // 父字段表拷贝 + 新名（父 map 经 s->parent 可达：s 已 root）
    for (ms_i64 it = msObjMapFirst(parent->fields); it >= 0; it = msObjMapNext(parent->fields, it)) {
      const MsValue* k = msObjMapKeyAt(parent->fields, it);
      MsValue slotv = *msObjMapValueAt(parent->fields, it);
      if (msObjMapPut(vm, s->fields, k, &slotv) != MS_MAP_OK) {
        vm->stackTop--;
        return NULL;
      }
    }
    MsValue kv = msValueObj((MsObj*)addName);
    MsValue slotv = msValueInt(parent->count);
    if (msObjMapPut(vm, s->fields, &kv, &slotv) != MS_MAP_OK) {
      vm->stackTop--;
      return NULL;
    }
  }
  vm->stackTop--;  // 弹临时 root（s 由调用方持有/转存）
  return s;
}

MsShape* msShapeNewEmpty(MsVM* vm) { return shapeNew(vm, NULL, NULL); }

static bool shapeWriteSlot(MsVM* vm, MsObjInstance* inst, int32_t slot, const MsValue* v) {
  if (slot < MS_SHAPE_INLINE) {
    inst->inline_[slot] = *v;
    msWriteBarrier(vm, &inst->head, *v);  // T026 写屏障：old 实例存 young 值 → 标宿主卡
    return true;
  }
  int32_t oi = slot - MS_SHAPE_INLINE;
  if (inst->overflow == NULL) {
    inst->overflow = msObjListNew(vm);  // inst 由调用方 root
    if (inst->overflow == NULL) {
      return false;
    }
    // 裸指针挂接：old 实例持 young list（值写屏障不含裸存）→ 直标宿主卡
    if (!gcIsYoung(vm->heap, &inst->head)) {
      gcCardMark(vm->heap, &inst->head);
    }
  }
  while (inst->overflow->count <= oi) {  // nil 垫长至目标槽（末槽随后覆写）
    if (!msObjListPush(vm, inst->overflow, msValueNil())) {
      return false;
    }
  }
  inst->overflow->items[oi] = *v;
  // 槽物理居于 overflow list：宿主卡按 overflow 起址；inst 卡由上方挂接钩覆盖
  msWriteBarrier(vm, &inst->overflow->head, *v);
  return true;
}

bool msShapeFieldGet(const MsObjInstance* inst, const MsObjString* name, MsValue* out) {
  MsValue key = msValueObj((MsObj*)name);
  MsValue slotv;
  if (msObjMapGet(inst->shape->fields, &key, &slotv) != MS_MAP_OK) {
    return false;
  }
  *out = msShapeSlotRead(inst, (int32_t)slotv.as.i);
  return true;
}

bool msShapeFieldSet(MsVM* vm, MsObjInstance* inst, const MsObjString* name, const MsValue* v) {
  MsValue key = msValueObj((MsObj*)name);
  MsValue slotv;
  if (msObjMapGet(inst->shape->fields, &key, &slotv) == MS_MAP_OK) {  // 已有字段：原位写
    return shapeWriteSlot(vm, inst, (int32_t)slotv.as.i, v);
  }
  MsValue childv;  // 转移：迁移表命中即共享
  if (msObjMapGet(inst->shape->transitions, &key, &childv) == MS_MAP_OK) {
    // shape 全量 perm（Task 6 路由）：裸存仅指 perm 免卡——perm 林不变式（父 transitions 值屏障 + class seed root 保障可达）
    inst->shape = (MsShape*)childv.as.obj;
  } else {
    MsShape* child = shapeNew(vm, inst->shape, name);  // inst 由调用方 root：分配窗口安全
    if (child == NULL) {
      return false;
    }
    if (!msVmPush(vm, msValueObj(&child->head))) {  // 挂链前临时 root：put 再哈希路径不依赖 no-GC 契约
      return false;  // StackOverflow 槽已置；孤儿 child 交 GC 回收
    }
    MsValue cv = msValueObj(&child->head);
    bool ok = msObjMapPut(vm, inst->shape->transitions, &key, &cv) == MS_MAP_OK;
    vm->stackTop--;  // 弹临时 root（child 已挂入父 transitions 或随错误废弃）
    if (!ok) {
      return false;
    }
    inst->shape = child;
  }
  return shapeWriteSlot(vm, inst, inst->shape->count - 1, v);
}

bool msShapeSlotOf(const MsObjInstance* inst, const MsObjString* name, int32_t* slotOut) {
  MsValue key = msValueObj((MsObj*)name);
  MsValue slotv;
  if (msObjMapGet(inst->shape->fields, &key, &slotv) != MS_MAP_OK) {
    return false;
  }
  *slotOut = (int32_t)slotv.as.i;
  return true;
}

MsValue msShapeSlotRead(const MsObjInstance* inst, int32_t slot) {
  if (slot < MS_SHAPE_INLINE) {
    return inst->inline_[slot];
  }
  if (inst->overflow == NULL || slot - MS_SHAPE_INLINE >= inst->overflow->count) {
    return msValueNil();  // 防御：正常路径写入时已生长
  }
  return inst->overflow->items[slot - MS_SHAPE_INLINE];
}

void msShapeMarkChildren(MsVM* vm, MsObj* obj) {
  MsShape* s = (MsShape*)obj;
  // 构造窗口内各字段可为 NULL：逐指针判空（D6 纪律）——NULL 守卫内建于 gcMarkObjField
  gcMarkObjField(vm, &s->parent);
  gcMarkObjField(vm, &s->fields);
  gcMarkObjField(vm, &s->transitions);
}
