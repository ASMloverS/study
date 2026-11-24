// 内置异常类树（T023，07 §2）：19 类惰性构建 + 名字查找 + 异常类判定
// 单继承链：mro 手工线性化 = [自身] + 父 mro（无 C3 合并必要）；GC 纪律（D6，同 class_ops.c
// msClassBuildMro）：类在 mro/bases 构建窗口内借 VM 栈 root，登记入 excClasses 后弹栈
// （msErrorsMarkRoots 常驻标记接管）；错误路径不恢复 stackTop（整场 run 经 unwind 废弃）
#include "vm/errors.h"

#include <stdio.h>
#include <string.h>

#include "obj/obj_class.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"

// 07 §2 全树（Error 根在外；parent 为枚举下标，父恒先于子声明——构建序即依赖序）
static const struct {
  MsExcKind kind;
  const char* name;
  MsExcKind parent;
} kExcTree[] = {
    {MS_EXC_VALUE_ERROR, "ValueError", MS_EXC_ERROR},
    {MS_EXC_TYPE_ERROR, "TypeError", MS_EXC_ERROR},
    {MS_EXC_KEY_ERROR, "KeyError", MS_EXC_ERROR},
    {MS_EXC_INDEX_ERROR, "IndexError", MS_EXC_ERROR},
    {MS_EXC_ARITH, "ArithmeticError", MS_EXC_ERROR},
    {MS_EXC_ZERO_DIV, "ZeroDivisionError", MS_EXC_ARITH},
    {MS_EXC_OVERFLOW, "OverflowError", MS_EXC_ERROR},
    {MS_EXC_ARGUMENT, "ArgumentError", MS_EXC_ERROR},
    {MS_EXC_ATTRIBUTE, "AttributeError", MS_EXC_ERROR},
    {MS_EXC_RUNTIME, "RuntimeError", MS_EXC_ERROR},
    {MS_EXC_STACK_OVERFLOW, "StackOverflowError", MS_EXC_RUNTIME},
    {MS_EXC_ITERATOR, "IteratorError", MS_EXC_RUNTIME},
    {MS_EXC_IMPORT, "ImportError", MS_EXC_ERROR},
    {MS_EXC_IO, "IOError", MS_EXC_ERROR},
    {MS_EXC_FILE_NOT_FOUND, "FileNotFoundError", MS_EXC_IO},
    {MS_EXC_CHANNEL, "ChannelError", MS_EXC_ERROR},
    {MS_EXC_CANCELLED, "CancelledError", MS_EXC_ERROR},
    {MS_EXC_ASSERT, "AssertionError", MS_EXC_ERROR},
};

// OOM 统一收口：置 hasError + errMsg——错误路径不恢复 stackTop，若仅写 errMsg 则 builtins 回查
// 按未命中放行后函数表命中续跑，遗留栈 root 错位操作数栈；置位后 PRE_DISPATCH 即刻中止，脏栈随之废弃
static bool failOom(MsVM* vm) {
  snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
  vm->hasError = true;
  return false;
}

bool msExceptionsEnsure(MsVM* vm) {
  if (vm->excClasses[MS_EXC_ERROR] != NULL) {  // 幂等：根类即哨兵
    return true;
  }
  for (int i = 0; i < MS_EXC__COUNT; i++) {
    vm->excClasses[i] = NULL;  // msVmInit 已置零；防御半成品 ensure 后重入
  }
  MsObjString* rn = msInternBytes(vm, "Error", 5);  // intern 产物永久代：无需栈 root
  if (rn == NULL) {
    return failOom(vm);
  }
  MsObjClass* root = msObjClassNew(vm, rn);
  if (root == NULL) {
    return vm->hasError ? false : failOom(vm);  // StackOverflow 槽已置时不覆盖
  }
  if (!msVmPush(vm, msValueObj(&root->head))) {  // mro 构建窗口的栈 root
    return false;  // StackOverflow 槽已置
  }
  root->mro = msObjListNewPerm(vm);  // T026 perm 载荷（挂入 perm root）；root 已栈 root：分配窗口安全
  if (root->mro == NULL || !msObjListPush(vm, root->mro, msValueObj(&root->head))) {
    return failOom(vm);  // 半成品 root 交 GC 回收
  }
  vm->excClasses[MS_EXC_ERROR] = root;  // 登记即常驻 root（msErrorsMarkRoots）
  for (int32_t i = 0; i < (int32_t)(sizeof(kExcTree) / sizeof(kExcTree[0])); i++) {
    MsObjString* n = msInternBytes(vm, kExcTree[i].name, (int32_t)strlen(kExcTree[i].name));
    if (n == NULL) {
      return failOom(vm);
    }
    MsObjClass* k = msObjClassNew(vm, n);
    if (k == NULL) {
      return vm->hasError ? false : failOom(vm);
    }
    if (!msVmPush(vm, msValueObj(&k->head))) {  // mro/bases 构建窗口的栈 root
      return false;  // StackOverflow 槽已置
    }
    MsObjClass* parent = vm->excClasses[kExcTree[i].parent];  // 已登记：常驻 root
    k->mro = msObjListNewPerm(vm);  // T026 perm 载荷（挂入 perm k）；k 已栈 root
    bool ok = k->mro != NULL && msObjListPush(vm, k->bases, msValueObj(&parent->head)) &&
              msObjListPush(vm, k->mro, msValueObj(&k->head));  // push 非 GC 点（obj_list.c 头注）
    for (int32_t m = 0; ok && m < parent->mro->count; m++) {  // 单继承链直拷（无合并）
      ok = msObjListPush(vm, k->mro, parent->mro->items[m]);
    }
    if (!ok) {
      return failOom(vm);  // 半成品 k 交 GC 回收
    }
    vm->excClasses[kExcTree[i].kind] = k;
    vm->stackTop--;  // 登记后弹栈 root（excClasses 常驻标记接管）
  }
  vm->stackTop--;  // 弹 root（构建收口：栈净平衡，调用方 stackTop 不受扰）
  return true;
}

MsObjClass* msExcClassByName(MsVM* vm, const char* name, int32_t len) {
  if (!msExceptionsEnsure(vm)) {
    return NULL;  // OOM 槽已置（hasError）：builtins 按未命中放行，PRE_DISPATCH 即刻中止整场 run
  }
  for (int i = 0; i < MS_EXC__COUNT; i++) {  // excClasses[i]->name 即名字表（intern 串）
    MsObjClass* c = vm->excClasses[i];
    if (c != NULL && c->name != NULL && (int32_t)c->name->byteLen == len &&
        memcmp(c->name->bytes, name, (size_t)len) == 0) {
      return c;
    }
  }
  return NULL;
}

bool msExcIsExceptionClass(const MsVM* vm, const MsObjClass* klass) {
  return klass != NULL && klass->mro != NULL && vm->excClasses[MS_EXC_ERROR] != NULL &&
         msClassMroContains(klass, vm->excClasses[MS_EXC_ERROR]);
}
