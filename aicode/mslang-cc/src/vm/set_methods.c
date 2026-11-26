// set 方法族（T015，10 §4）：args[0] 恒为接收者；错误约定同 list_methods.c
// T021：元素可为实例——add/remove/has 经 dunder 面（__hash__/__eq__ 用户代码窗口），
// 元素先拷 C 局部（args 即 vm->stack 内部）；运算族委托 obj_set 助手（vm-ful，槽契约见 obj_set.h）
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_list.h"
#include "obj/obj_set.h"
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

static MsObjSet* recvSet(const MsValue* args) {
  return (MsObjSet*)args[0].as.obj;
}

static MsValue setAdd(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: add expects 1 argument");
    return msValueNil();
  }
  MsObjSet* st = recvSet(args);
  MsValue v = args[1];  // C 局部拷贝：args 即 vm->stack 内部（扩容搬移禁令）
  MsMapOp mop = msDunderSetAdd(vm, st, &v);  // T021：实例元素 vm-ful
  if (vm->hasError) {
    return msValueNil();  // __hash__/__eq__ 用户错误槽已置
  }
  if (mop == MS_MAP_UNHASHABLE) {
    methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&v));
    return msValueNil();
  }
  if (mop != MS_MAP_OK) {
    methodError(vm, "RuntimeError: out of memory");
  }
  return msValueNil();
}

// remove(x)：缺元素 KeyError；返回 nil（list.remove / map.remove 先例）
static MsValue setRemove(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: remove expects 1 argument");
    return msValueNil();
  }
  MsObjSet* st = recvSet(args);
  MsValue v = args[1];  // C 局部拷贝（同 add）
  MsMapOp mop = msDunderSetRemove(vm, st, &v);  // T021：实例元素 vm-ful
  if (vm->hasError) {
    return msValueNil();
  }
  if (mop == MS_MAP_UNHASHABLE) {
    methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&v));
    return msValueNil();
  }
  if (mop == MS_MAP_NOENT) {
    methodError(vm, "KeyError: key not found");
  }
  return msValueNil();
}

static MsValue setHas(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: has expects 1 argument");
    return msValueNil();
  }
  MsObjSet* st = recvSet(args);
  MsValue v = args[1];  // C 局部拷贝（同 add）
  MsMapOp mop = msDunderSetHas(vm, st, &v);  // T021：实例元素 vm-ful
  if (vm->hasError) {
    return msValueNil();
  }
  if (mop == MS_MAP_UNHASHABLE) {
    methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&v));
    return msValueNil();
  }
  return msValueBool(mop == MS_MAP_OK);
}

static MsValue setClear(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: clear expects 0 arguments");
    return msValueNil();
  }
  msObjSetClear(vm, recvSet(args));
  return msValueNil();
}

static MsValue setCopy(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: copy expects 0 arguments");
    return msValueNil();
  }
  MsObjSet* r = msObjSetCopy(vm, recvSet(args));  // 接收者在 CALL_METHOD 栈 root
  if (r == NULL) {
    return msValueNil();  // T021：vm-ful 助手 NULL ⇔ 错误槽已置（用户错误/RuntimeError）
  }
  return msValueObj(&r->head);
}

static MsValue setToList(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: toList expects 0 arguments");
    return msValueNil();
  }
  MsObjList* r = msObjSetToList(vm, recvSet(args));
  if (r == NULL) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  return msValueObj(&r->head);
}

// 运算族公共骨架：实参须为 set（union/intersect/diff/symmetricDiff，10 §4；等价 | & - ^）
static MsValue setAlgebra(MsVM* vm, int32_t argc, const MsValue* args, const char* mname,
                          MsObjSet* (*op)(MsVM*, const MsObjSet*, const MsObjSet*)) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: %s expects 1 argument", mname);
    return msValueNil();
  }
  if (!msIsSet(&args[1])) {
    methodError(vm, "ArgumentError: %s expects a set argument", mname);
    return msValueNil();
  }
  MsObjSet* r = op(vm, recvSet(args), (const MsObjSet*)args[1].as.obj);  // 双源均在栈
  if (r == NULL) {
    return msValueNil();  // T021：vm-ful 助手 NULL ⇔ 错误槽已置（用户错误/RuntimeError）
  }
  return msValueObj(&r->head);
}

static MsValue setUnion(MsVM* vm, int32_t argc, const MsValue* args) {
  return setAlgebra(vm, argc, args, "union", msObjSetUnion);
}

static MsValue setIntersect(MsVM* vm, int32_t argc, const MsValue* args) {
  return setAlgebra(vm, argc, args, "intersect", msObjSetIntersect);
}

static MsValue setDiff(MsVM* vm, int32_t argc, const MsValue* args) {
  return setAlgebra(vm, argc, args, "diff", msObjSetDiff);
}

static MsValue setSymDiff(MsVM* vm, int32_t argc, const MsValue* args) {
  return setAlgebra(vm, argc, args, "symmetricDiff", msObjSetSymDiff);
}

// ---- 方法表（10 §4 行序；len() 内置覆盖，不设 set.len） ----

typedef struct SetMethodEntry {
  const char* name;
  MsNativeFn fn;
} SetMethodEntry;

static const SetMethodEntry kSetMethods[] = {
    {"add", setAdd},           {"remove", setRemove},     {"has", setHas},
    {"union", setUnion},       {"intersect", setIntersect}, {"diff", setDiff},
    {"symmetricDiff", setSymDiff}, {"clear", setClear},   {"copy", setCopy},
    {"toList", setToList},
};

bool msSetMethodLookup(const char* name, int32_t len, MsMethodRef* out) {
  for (size_t i = 0; i < sizeof(kSetMethods) / sizeof(kSetMethods[0]); i++) {
    const char* n = kSetMethods[i].name;
    if ((int32_t)strlen(n) == len && memcmp(n, name, (size_t)len) == 0) {
      *out = (MsMethodRef){kSetMethods[i].fn, n, (int32_t)strlen(n)};
      return true;
    }
  }
  return false;
}
