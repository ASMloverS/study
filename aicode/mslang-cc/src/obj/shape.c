// Shape 转移链实现（T022，22 §6）：同构对象共享布局；溢出惰性生长
// GC 纪律（D6）：子 Shape/溢出 list 构造期经 VM 栈临时 root；inst 由调用方 root（API 契约）
#include "obj/shape.h"

#include "gc/gc.h"
#include "obj/obj_list.h"

static MsShape* shapeNew(MsVM* vm, MsShape* parent, const MsObjString* addName) {
  MsShape* s = (MsShape*)msObjAllocPerm(vm, MS_OBJ_SHAPE, sizeof(MsShape));  // T026 perm（IC 键稳定）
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
  s->fields = msObjMapNewPerm(vm);      // T026：perm 载荷（构造窗口裸挂接免屏障面）
  s->transitions = msObjMapNewPerm(vm);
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

// 槽写：inst/value 经 root 组取用（stack[base]=inst、stack[base+1]=value）——overflow list 分配为 GC 窗口，
// 窗口后 inst 经槽重取（C 指针旧址悬垂：挂接写落旧址即实例永久失联 overflow）
static bool shapeWriteSlot(MsVM* vm, int32_t base, int32_t slot) {
  MsObjInstance* inst = (MsObjInstance*)vm->stack[base].as.obj;
  if (slot < MS_SHAPE_INLINE) {
    inst->inline_[slot] = vm->stack[base + 1];
    msWriteBarrier(vm, &inst->head, vm->stack[base + 1]);  // T026 写屏障：old 实例存 young 值 → 标宿主卡
    return true;
  }
  int32_t oi = slot - MS_SHAPE_INLINE;
  if (inst->overflow == NULL) {
    MsObjList* overflow = msObjListNew(vm);  // GC 窗口（inst/value 已 root）
    if (overflow == NULL) {
      return false;
    }
    inst = (MsObjInstance*)vm->stack[base].as.obj;
    inst->overflow = overflow;
    // 裸指针挂接：old 实例持 young list（值写屏障不含裸存）→ 直标宿主卡
    if (!gcIsYoung(vm->heap, &inst->head)) {
      gcCardMark(vm->heap, &inst->head);
    }
  }
  while (inst->overflow->count <= oi) {  // nil 垫长至目标槽（末槽随后覆写）
    if (!msObjListPush(vm, inst->overflow, msValueNil())) {  // 非 GC 点（obj_list.c 头注）
      return false;
    }
  }
  inst->overflow->items[oi] = vm->stack[base + 1];
  // 槽物理居于 overflow list：宿主卡按 overflow 起址；inst 卡由上方挂接钩覆盖
  msWriteBarrier(vm, &inst->overflow->head, vm->stack[base + 1]);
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

// 首赋转移本体：root 组 [inst, value] 居 stack[base]；name 为 intern 串（perm）跨窗口稳定
static bool shapeFieldSetRooted(MsVM* vm, int32_t base, const MsObjString* name) {
  MsValue key = msValueObj((MsObj*)name);
  MsValue slotv;
  MsObjInstance* inst = (MsObjInstance*)vm->stack[base].as.obj;
  if (msObjMapGet(inst->shape->fields, &key, &slotv) == MS_MAP_OK) {  // 已有字段：原位写
    return shapeWriteSlot(vm, base, (int32_t)slotv.as.i);
  }
  MsValue childv;  // 转移：迁移表命中即共享
  if (msObjMapGet(inst->shape->transitions, &key, &childv) == MS_MAP_OK) {
    // shape 全量 perm（Task 6 路由）：裸存仅指 perm 免卡——perm 林不变式（父 transitions 值屏障 + class seed root 保障可达）
    inst->shape = (MsShape*)childv.as.obj;
  } else {
    MsShape* child = shapeNew(vm, inst->shape, name);  // GC 窗口（perm guard）：inst/value 已 root
    if (child == NULL) {
      return false;
    }
    inst = (MsObjInstance*)vm->stack[base].as.obj;  // 窗口后重取（inst 可已移动）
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
  return shapeWriteSlot(vm, base, inst->shape->count - 1);
}

bool msShapeFieldSet(MsVM* vm, MsObjInstance* inst, const MsObjString* name, const MsValue* v) {
  // T026 移动修正：形状迁移（shapeNew 经 perm guard 可触发收集）与 overflow list 分配皆 GC 窗口——
  // inst（可 young）与 *v 落 root 组 [inst, value] 后经槽下标取用（C 形参/局部跨窗即旧址）。
  // v 可指向 vm->stack：先取值再压栈（msVmPush 可扩容搬迁，压栈后 *v 即悬垂）
  MsValue val = *v;
  if (!msVmPush(vm, msValueObj(&inst->head))) {
    return false;  // StackOverflow 槽已置
  }
  if (!msVmPush(vm, val)) {
    vm->stackTop--;
    return false;
  }
  const int32_t base = vm->stackTop - 2;
  bool ok = shapeFieldSetRooted(vm, base, name);
  vm->stackTop -= 2;  // 弹 root 组
  return ok;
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
