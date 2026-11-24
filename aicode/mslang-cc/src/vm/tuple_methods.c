// tuple 方法族（T015，10 §4）：args[0] 恒为接收者；错误约定同 list_methods.c
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_list.h"
#include "obj/obj_tuple.h"
#include "vm/dunder.h"
#include "vm/errors.h"
#include "vm/vm.h"

// T023 Task 4：errMsg 先行后 raiseFromSlot 收口为真实异常（幂等护栏：hasError 已置不重复 raise）
static void methodError(MsVM* vm, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(vm->errMsg, sizeof(vm->errMsg), fmt, ap);
  va_end(ap);
  msVmRaiseFromSlot(vm, -1);  // native 无行号语境：-1
}

static const MsObjTuple* recvTuple(const MsValue* args) {
  return (const MsObjTuple*)args[0].as.obj;
}

// T026：嵌套运行窗口可移动对象——带 __eq__ 用户窗口的方法须每轮经 CALL_METHOD 栈槽重取接收者
//（args 即 vm->stack 内部；栈基下标跨压栈搬移稳定，按值/按参的 C 副本跨窗即旧址）
static const MsObjTuple* recvTupleSlot(const MsVM* vm, int32_t base) {
  return (const MsObjTuple*)vm->stack[base].as.obj;
}

static MsValue tupCount(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: count expects 1 argument");
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：tuple/needle 每轮经栈槽重取（[base+1]=needle）
  int32_t n = 0;
  for (int32_t i = 0; i < recvTupleSlot(vm, base)->count; i++) {  // T021 vm-ful（tuple 定长，无实时界问题）
    bool eq = false;
    if (!msDunderEqual(vm, &recvTupleSlot(vm, base)->items[i], &vm->stack[base + 1], &eq)) {
      return msValueNil();  // 槽已置
    }
    if (eq) {
      n++;
    }
  }
  return msValueInt(n);
}

// indexOf(x)：未命中 -1（同 list.indexOf 约定）
static MsValue tupIndexOf(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: indexOf expects 1 argument");
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：tuple/needle 每轮经栈槽重取（tupCount 同款）
  for (int32_t i = 0; i < recvTupleSlot(vm, base)->count; i++) {
    bool eq = false;
    if (!msDunderEqual(vm, &recvTupleSlot(vm, base)->items[i], &vm->stack[base + 1], &eq)) {
      return msValueNil();  // 槽已置
    }
    if (eq) {
      return msValueInt(i);
    }
  }
  return msValueInt(-1);
}

static MsValue tupContains(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: contains expects 1 argument");
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：tuple/needle 每轮经栈槽重取（tupCount 同款）
  for (int32_t i = 0; i < recvTupleSlot(vm, base)->count; i++) {
    bool eq = false;
    if (!msDunderEqual(vm, &recvTupleSlot(vm, base)->items[i], &vm->stack[base + 1], &eq)) {
      return msValueNil();  // 槽已置
    }
    if (eq) {
      return msValueBool(true);
    }
  }
  return msValueBool(false);
}

static MsValue tupToList(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: toList expects 0 arguments");
    return msValueNil();
  }
  const MsObjTuple* t = recvTuple(args);  // 接收者在 CALL_METHOD 栈 root
  MsObjList* r = msObjListNew(vm);
  if (r == NULL || !msObjListReserve(vm, r, t->count)) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  if (t->count > 0) {
    memcpy(r->items, t->items, sizeof(MsValue) * (size_t)t->count);
  }
  r->count = t->count;
  return msValueObj(&r->head);
}

// ---- 方法表（10 §4 行序） ----

typedef struct TupleMethodEntry {
  const char* name;
  MsNativeFn fn;
} TupleMethodEntry;

static const TupleMethodEntry kTupleMethods[] = {
    {"count", tupCount}, {"indexOf", tupIndexOf}, {"contains", tupContains}, {"toList", tupToList},
};

bool msTupleMethodLookup(const char* name, int32_t len, MsMethodRef* out) {
  for (size_t i = 0; i < sizeof(kTupleMethods) / sizeof(kTupleMethods[0]); i++) {
    const char* n = kTupleMethods[i].name;
    if ((int32_t)strlen(n) == len && memcmp(n, name, (size_t)len) == 0) {
      *out = (MsMethodRef){kTupleMethods[i].fn, n, (int32_t)strlen(n)};
      return true;
    }
  }
  return false;
}
