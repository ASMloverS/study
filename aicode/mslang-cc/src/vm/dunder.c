// dunder 协议分派实现（T021）：面契约见 dunder.h。
// GC 纪律（设计 §3）：inst 先压栈 root 再做任何可分配操作（intern 首次分配可触发 GC）；
// 非 moving GC 下 C 局部 MsValue 跨调用稳定，但对象存活性依赖栈 root
#include "vm/dunder.h"

#include <stdarg.h>
#include <stdio.h>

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
  if (!msVmPush(vm, msValueObj((MsObj*)inst))) {  // inst 先落栈 root（intern/调用窗口内可达）
    return MS_DU_ERR;  // StackOverflow 槽已置
  }
  MsValue m;
  if (!msDunderFind(vm, inst, name, nameLen, &m)) {
    vm->stackTop--;
    return vm->hasError ? MS_DU_ERR : MS_DU_MISS;  // OOM 复现为 ERR
  }
  MsValue args2[4];
  MS_ASSERT(argc >= 0 && argc <= 3);  // dunder 实参 ≤ 2（receiver + 2）；防御上限 3
  int32_t n = argc;
  args2[0] = vm->stack[vm->stackTop - 1];
  for (int32_t i = 0; i < n; i++) {
    args2[i + 1] = argv[i];
  }
  bool ok = msVmCallValue(vm, &m, args2, n + 1, out);  // callee/argv 压栈即 root（call.c 契约）
  vm->stackTop--;  // 弹 root 槽（结果已物化 *out / 错误槽已置）
  return ok ? MS_DU_OK : MS_DU_ERR;
}
