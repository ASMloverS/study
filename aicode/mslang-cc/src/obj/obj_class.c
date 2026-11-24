// 类对象族实现（T020）：构造 + GC 标记 + MRO 包含判定
// GC 纪律（D6）：构造器多次分配（类 + 5 子表/Shape 种子 / 实例 + Shape）间借 VM 栈临时 root；
// 载荷先全置 NULL——root 期间 GC 经 markFn 走到，children 标记逐指针判空容忍构造窗口
// T026 perm 路由：类与其载荷子表直入永久块（IC Class* 键/fn->owner 稳定 + 构造窗口裸挂接
// 未经值屏障——"perm 裸字段只指 perm"使卡记忆集面免挂钩即正确）
#include "obj/obj_class.h"

#include "gc/gc.h"
#include "obj/shape.h"

MsObjClass* msObjClassNew(MsVM* vm, MsObjString* name) {
  MsObjClass* c = (MsObjClass*)msObjAllocPerm(vm, MS_OBJ_CLASS, sizeof(MsObjClass));
  if (c == NULL) {
    return NULL;
  }
  c->name = name;
  c->bases = NULL;  // 载荷先全置 NULL：root 期间 GC 会经 markFn 走到（D6，同 msObjSetNew）
  c->mro = NULL;
  c->methods = NULL;
  c->statics = NULL;
  c->fieldNames = NULL;
  c->fieldDefaults = NULL;
  c->seed = NULL;
  if (!msVmPush(vm, msValueObj(&c->head))) {  // 构造期临时 root
    return NULL;  // StackOverflow 槽已置；孤儿 c 交 GC 回收
  }
  c->bases = msObjListNewPerm(vm);  // 后续分配可触发 GC：c 已在栈 root，子表逐个挂入即受护
  c->methods = msObjMapNewPerm(vm);
  c->statics = msObjMapNewPerm(vm);
  c->fieldNames = msObjListNewPerm(vm);
  c->fieldDefaults = msObjMapNewPerm(vm);
  c->seed = msShapeNewEmpty(vm);  // T022：空根 Shape（c 已 root，D6 窗口安全；shape 同 perm 路由）
  vm->stackTop--;  // 弹临时 root（c 由调用方持有/转存）
  if (c->bases == NULL || c->methods == NULL || c->statics == NULL || c->fieldNames == NULL ||
      c->fieldDefaults == NULL || c->seed == NULL) {
    return NULL;  // 失败子对象由 GC 回收（c 已居永久块，heapFree 兜底）
  }
  return c;
}

MsObjInstance* msObjInstanceNew(MsVM* vm, MsObjClass* klass) {
  MsObjInstance* i = (MsObjInstance*)msObjAlloc(vm, MS_OBJ_INSTANCE, sizeof(MsObjInstance));
  if (i == NULL) {
    return NULL;
  }
  i->klass = klass;
  i->shape = NULL;  // 载荷先置空：root 期间 GC 会经 markFn 走到（D6）
  i->overflow = NULL;
  for (int32_t s = 0; s < MS_SHAPE_INLINE; s++) {
    i->inline_[s] = msValueNil();
  }
  if (!msVmPush(vm, msValueObj(&i->head))) {  // 构造期临时 root
    return NULL;
  }
  // T022：类实例挂类种子（同类共享转移链）；klass==NULL（C 直构）/防御窗口 → 私有种子
  MsShape* seed = klass != NULL && klass->seed != NULL ? klass->seed : msShapeNewEmpty(vm);
  // T026：msShapeNewEmpty 经 perm guard 可触发收集——i 已栈 root，经槽重取后再挂接（写落旧址即实例永失 shape）
  i = (MsObjInstance*)vm->stack[vm->stackTop - 1].as.obj;
  i->shape = seed;
  vm->stackTop--;
  if (i->shape == NULL) {
    return NULL;  // 孤儿 i 交 GC 回收
  }
  return i;
}

void msObjClassMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjClass* c = (MsObjClass*)obj;
  // 构造窗口内各字段可为 NULL：逐指针判空（D6 纪律）——NULL 守卫内建于 gcMarkObjField
  gcMarkObjField(vm, &c->name);
  gcMarkObjField(vm, &c->bases);
  gcMarkObjField(vm, &c->mro);
  gcMarkObjField(vm, &c->methods);
  gcMarkObjField(vm, &c->statics);
  gcMarkObjField(vm, &c->fieldNames);
  gcMarkObjField(vm, &c->fieldDefaults);
  gcMarkObjField(vm, &c->seed);  // T022：转移树种子（全部子 Shape 经 transitions 链可达）
}

void msObjInstanceMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjInstance* i = (MsObjInstance*)obj;
  gcMarkObjField(vm, &i->klass);
  gcMarkObjField(vm, &i->shape);  // 构造窗口内可为 NULL
  for (int32_t s = 0; s < MS_SHAPE_INLINE; s++) {  // 内联槽全标（未用槽恒 nil）
    gcMarkSlot(vm, &i->inline_[s]);
  }
  gcMarkObjField(vm, &i->overflow);
}

bool msClassMroContains(const MsObjClass* x, const MsObjClass* target) {
  if (x->mro == NULL) {
    return x == target;
  }
  for (int32_t i = 0; i < x->mro->count; i++) {
    if (x->mro->items[i].as.obj == (const MsObj*)target) {
      return true;
    }
  }
  return false;
}
