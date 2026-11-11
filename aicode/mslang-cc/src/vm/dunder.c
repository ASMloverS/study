// dunder 协议分派实现（T021）：面契约见 dunder.h。
// GC 纪律（设计 §3 / T021 review）：inst 与 argv 全部先压栈 root 再做任何可分配操作
// （intern miss 首次分配可触发 GC，调用方 C 局部 argv 在该窗口内不失根）；
// 调用实参自 root 槽复制入 C 数组——跨 msVmCallValue 内栈扩容搬移稳定（栈指针作 argv 即悬垂）；
// 非 moving GC 下 C 局部 MsValue 跨调用稳定，但对象存活性依赖栈 root
#include "vm/dunder.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "obj/obj_func.h"
#include "obj/obj_string.h"
#include "vm/call.h"
#include "vm/class_ops.h"

// 错误槽快捷（不覆盖已置错误）
static void duErr(MsVM* vm, const char* fmt, ...) {
  if (vm->hasError) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(vm->errMsg, sizeof(vm->errMsg), fmt, ap);
  va_end(ap);
  vm->hasError = true;
}

bool msDunderFind(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                  MsValue* outMethod) {
  MsObjString* n = msInternBytes(vm, name, (int32_t)nameLen);  // 永久代：命中纯哈希无分配
  if (n == NULL) {
    duErr(vm, "RuntimeError: out of memory");
    return false;
  }
  MsValue m;
  bool isMethod;
  if (!msInstanceFindAttr(inst, n, &m, &isMethod) || !isMethod || !msIsCallableObj(&m)) {
    return false;  // 字段/静态值命中不算 dunder（06 §5）
  }
  *outMethod = m;
  return true;
}

MsDuStatus msDunderInvoke(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                          const MsValue* argv, int32_t argc, MsValue* out) {
  MS_ASSERT(argc >= 0 && argc <= 3);  // dunder 实参 ≤ 2（receiver + 2）；防御上限 3
  if (!msVmPush(vm, msValueObj((MsObj*)inst))) {  // inst 先落栈 root（intern/调用窗口内可达）
    return MS_DU_ERR;  // StackOverflow 槽已置
  }
  for (int32_t i = 0; i < argc; i++) {  // argv 同样先 root：intern miss 分配窗口内不失根（T021 review）
    if (!msVmPush(vm, argv[i])) {
      vm->stackTop -= i + 1;  // 弹已压 inst+argv（无分配窗口，纯弹）
      return MS_DU_ERR;
    }
  }
  MsValue m;
  if (!msDunderFind(vm, inst, name, nameLen, &m)) {
    vm->stackTop -= argc + 1;
    return vm->hasError ? MS_DU_ERR : MS_DU_MISS;  // OOM 复现为 ERR
  }
  // root 槽对 [inst, argv...] 复制入 C 数组作实参：callee 压栈可 realloc 搬移 vm->stack
  // （vm.c 扩容纪律），栈内指针作 argv 即悬垂；C 数组跨搬移稳定（call.c 只承诺压栈即 root）
  MsValue args2[4];
  for (int32_t i = 0; i <= argc; i++) {
    args2[i] = vm->stack[vm->stackTop - argc - 1 + i];
  }
  bool ok = msVmCallValue(vm, &m, args2, argc + 1, out);  // callee/argv 压栈即 root（call.c 契约）
  vm->stackTop -= argc + 1;  // 弹 root 对（结果已物化 *out / 错误槽已置）
  return ok ? MS_DU_OK : MS_DU_ERR;
}

// 算术/位 dunder 名（MsDuOp 序；03 §6 映射表）
static const char* kBinaryDunderNames[] = {"__add__", "__sub__", "__mul__", "__truediv__",
                                           "__mod__", "__pow__",  "__and__", "__or__",
                                           "__xor__", "__shl__",  "__shr__"};

MsDuStatus msDunderBinary(MsVM* vm, MsDuOp op, const MsValue* a, const MsValue* b, MsValue* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;  // 左非实例（含右实例）：无反射，调用方报 TypeError（03 §6）
  }
  const char* name = kBinaryDunderNames[op];
  return msDunderInvoke(vm, (const MsObjInstance*)a->as.obj, name, strlen(name), b, 1, out);
}

MsDuStatus msDunderUnary(MsVM* vm, bool invert, const MsValue* a, MsValue* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;
  }
  const char* name = invert ? "__invert__" : "__neg__";
  return msDunderInvoke(vm, (const MsObjInstance*)a->as.obj, name, strlen(name), NULL, 0, out);
}

bool msDunderEqual(MsVM* vm, const MsValue* a, const MsValue* b, bool* out) {
  if (msValueEqual(a, b)) {  // 纯快路径：同引用/纯域相等（引用相等实例短路——vm-ful 必真）
    *out = true;
    return true;
  }
  if (!msVmPush(vm, *a) || !msVmPush(vm, *b)) {  // root：深递归 __eq__ 窗口内两操作数可达
    return false;  // StackOverflow 槽已置（错误路径整场废弃，不恢复 stackTop）
  }
  bool ok = msValueEqualVm(vm, a, b, out);  // 传原始指针（C 局部稳定；栈槽地址会随扩容搬移悬垂）
  vm->stackTop -= 2;  // 弹 root 对（嵌套 push/pop 均在本对之上）
  return ok;
}
