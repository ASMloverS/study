// list 方法族（T014，10 §3）：args[0] 恒为接收者（D5 机制复用）
// 错误约定：置 vm->hasError + errMsg 后返回 nil（OP_CALL_METHOD 检槽统一 unwind）
// GC 纪律：接收者与实参由 CALL_METHOD peek 保栈 root；map/filter 结果逐个落栈后
// msVmCollectStackToList 收集（D10）；msVmCallValue 调用窗口实参在栈
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_func.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "vm/call.h"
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

static MsObjList* recvList(const MsValue* args) {
  return (MsObjList*)args[0].as.obj;
}

// T026：嵌套运行窗口可移动对象——带用户代码窗口（__eq__/回调）的方法须每轮经 CALL_METHOD 栈槽重取
// 接收者（args 即 vm->stack 内部；栈基下标跨压栈搬移稳定，按值/按参的 C 副本跨窗即旧址）
static MsObjList* recvListSlot(const MsVM* vm, int32_t base) {
  return (MsObjList*)vm->stack[base].as.obj;
}

static bool argInt(MsVM* vm, int32_t i, const MsValue* args, const char* mname, ms_i64* out) {
  if (args[i].kind != MS_VAL_I64) {
    methodError(vm, "ArgumentError: %s expects an int argument", mname);
    return false;
  }
  *out = args[i].as.i;
  return true;
}

static bool argList(MsVM* vm, int32_t i, const MsValue* args, const char* mname, const MsObjList** out) {
  if (args[i].kind != MS_VAL_OBJ || args[i].as.obj->type != MS_OBJ_LIST) {
    methodError(vm, "ArgumentError: %s expects a list argument", mname);
    return false;
  }
  *out = (const MsObjList*)args[i].as.obj;
  return true;
}

// 函数实参形态（T018 起脚本函数值可执行；cmp 协议 T021）
static bool checkFnArg(MsVM* vm, const MsValue* f, const char* mname) {
  if (f->kind == MS_VAL_NATIVE || msIsCallableObj(f)) {
    return true;
  }
  methodError(vm, "TypeError: %s expects a function argument", mname);
  return false;
}

// ---- 变更族 ----

static MsValue lstAppend(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: append expects 1 argument");
    return msValueNil();
  }
  if (!msObjListPush(vm, recvList(args), args[1])) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  return msValueNil();
}

static MsValue lstPop(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1 && argc != 2) {
    methodError(vm, "ArgumentError: pop expects 0-1 arguments");
    return msValueNil();
  }
  MsObjList* list = recvList(args);
  ms_i64 i = list->count - 1;
  if (argc == 2 && !argInt(vm, 1, args, "pop", &i)) {
    return msValueNil();
  }
  MsValue out = msValueNil();
  if (!msObjListRemoveAt(vm, list, i, &out)) {
    methodError(vm, "IndexError: pop index out of range");
    return msValueNil();
  }
  return out;
}

static MsValue lstInsert(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 3) {
    methodError(vm, "ArgumentError: insert expects 2 arguments");
    return msValueNil();
  }
  ms_i64 i = 0;
  if (!argInt(vm, 1, args, "insert", &i)) {
    return msValueNil();
  }
  if (!msObjListInsert(vm, recvList(args), i, args[2])) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  return msValueNil();
}

static MsValue lstRemove(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: remove expects 1 argument");
    return msValueNil();
  }
  // T026：嵌套运行窗口可移动对象——__eq__ 窗口内 GC 可移动 list/needle（二者仍在 CALL_METHOD
  // 栈槽 root：[base]=list、[base+1]=needle），每轮经栈基下标重取
  const int32_t base = (int32_t)(args - vm->stack);
  int32_t at = -1;
  for (int32_t i = 0; at < 0; i++) {  // T021 vm-ful；逐迭代重取 items
    const MsObjList* list = recvListSlot(vm, base);
    if (i >= list->count) {
      break;
    }
    bool eq = false;
    if (!msDunderEqual(vm, &list->items[i], &vm->stack[base + 1], &eq)) {
      return msValueNil();  // 槽已置
    }
    if (eq) {
      at = i;
    }
  }
  if (at < 0) {
    methodError(vm, "ValueError: value not in list");
    return msValueNil();
  }
  MsValue out = msValueNil();
  // __eq__ 窗口内缩短可致 at 越界：RemoveAt 界检失败即静默 no-op（文档化风险自负语义）
  (void)msObjListRemoveAt(vm, recvListSlot(vm, base), at, &out);
  return msValueNil();
}

static MsValue lstClear(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: clear expects 0 arguments");
    return msValueNil();
  }
  msObjListClear(vm, recvList(args));
  return msValueNil();
}

static MsValue lstReverse(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: reverse expects 0 arguments");
    return msValueNil();
  }
  msObjListReverse(vm, recvList(args));
  return msValueNil();
}

static MsValue lstSort(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc > 2) {
    methodError(vm, "ArgumentError: sort expects 0-1 arguments");
    return msValueNil();
  }
  if (argc == 2) {
    methodError(vm, "ArgumentError: sort comparator lands in T021");  // cmp 协议归 T021
    return msValueNil();
  }
  switch (msObjListSort(vm, recvList(args))) {
    case MS_LIST_SORT_OK:
      return msValueNil();
    case MS_LIST_SORT_TYPE:
      methodError(vm, "TypeError: '<' not supported between list elements");
      return msValueNil();
    default:
      methodError(vm, "RuntimeError: out of memory");
      return msValueNil();
  }
}

// ---- 查询族 ----

static MsValue lstIndexOf(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: indexOf expects 1 argument");
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：list/needle 每轮经栈槽重取（lstRemove 同款）
  for (int32_t i = 0;; i++) {  // T021 vm-ful；逐迭代重取 items（__eq__ 内可变更）
    const MsObjList* list = recvListSlot(vm, base);
    if (i >= list->count) {
      break;
    }
    bool eq = false;
    if (!msDunderEqual(vm, &list->items[i], &vm->stack[base + 1], &eq)) {
      return msValueNil();  // 槽已置
    }
    if (eq) {
      return msValueInt(i);
    }
  }
  return msValueInt(-1);
}

static MsValue lstContains(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: contains expects 1 argument");
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：list/needle 每轮经栈槽重取（同 lstIndexOf）
  for (int32_t i = 0;; i++) {
    const MsObjList* list = recvListSlot(vm, base);
    if (i >= list->count) {
      break;
    }
    bool eq = false;
    if (!msDunderEqual(vm, &list->items[i], &vm->stack[base + 1], &eq)) {
      return msValueNil();  // 槽已置
    }
    if (eq) {
      return msValueBool(true);
    }
  }
  return msValueBool(false);
}

static MsValue lstFirst(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: first expects 0 arguments");
    return msValueNil();
  }
  MsValue out = msValueNil();
  if (!msObjListGet(recvList(args), 0, &out)) {
    methodError(vm, "IndexError: first from empty list");
    return msValueNil();
  }
  return out;
}

static MsValue lstLast(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: last expects 0 arguments");
    return msValueNil();
  }
  MsValue out = msValueNil();
  if (!msObjListGet(recvList(args), -1, &out)) {
    methodError(vm, "IndexError: last from empty list");
    return msValueNil();
  }
  return out;
}

// ---- 派生族（新 list） ----

static MsValue lstConcat(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: concat expects 1 argument");
    return msValueNil();
  }
  const MsObjList* other = NULL;
  if (!argList(vm, 1, args, "concat", &other)) {
    return msValueNil();
  }
  MsObjList* r = msObjListConcat(vm, recvList(args), other);  // 接收者/实参均在 CALL_METHOD 栈
  if (r == NULL) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  return msValueObj(&r->head);
}

static MsValue lstCopy(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: copy expects 0 arguments");
    return msValueNil();
  }
  MsObjList* src = recvList(args);
  MsObjList* r = msObjListNew(vm);  // 接收者在 CALL_METHOD 栈 root
  if (r == NULL || !msObjListReserve(vm, r, src->count)) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  if (src->count > 0) {
    memcpy(r->items, src->items, sizeof(MsValue) * (size_t)src->count);
  }
  r->count = src->count;
  return msValueObj(&r->head);
}

static MsValue lstRepeat(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: repeat expects 1 argument");
    return msValueNil();
  }
  ms_i64 n = 0;
  if (!argInt(vm, 1, args, "repeat", &n)) {
    return msValueNil();
  }
  MsObjList* r = msObjListRepeat(vm, recvList(args), n);
  if (r == NULL) {
    methodError(vm, "OverflowError: list repetition result too large");
    return msValueNil();
  }
  return msValueObj(&r->head);
}

// ---- 高阶族（原生/脚本函数实参，T018 起可执行） ----

static MsValue lstMap(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: map expects 1 argument");
    return msValueNil();
  }
  if (!checkFnArg(vm, &args[1], "map")) {
    return msValueNil();
  }
  // T026：嵌套运行窗口可移动对象——回调（脚本函数）运行期可命中回边 GC，f 与接收者的 C 副本/裸指针
  // 跨窗即旧址：二者仍在 CALL_METHOD 栈槽 root（[base]=list、[base+1]=f），每轮经栈基下标重取
  const int32_t base = (int32_t)(args - vm->stack);
  const int32_t startTop = vm->stackTop;
  for (int32_t i = 0; i < recvListSlot(vm, base)->count; i++) {
    MsValue r = msValueNil();
    if (!msVmCallValue(vm, &vm->stack[base + 1], &recvListSlot(vm, base)->items[i], 1, &r)) {
      if (!vm->hasError) {
        methodError(vm, "RuntimeError: out of memory");
      }
      return msValueNil();
    }
    if (!msVmPush(vm, r)) {  // 结果 root（栈溢出槽已置）
      return msValueNil();
    }
  }
  return msVmCollectStackToList(vm, vm->stackTop - startTop);  // 实际产出数（回调内可变更 list）
}

static MsValue lstFilter(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: filter expects 1 argument");
    return msValueNil();
  }
  if (!checkFnArg(vm, &args[1], "filter")) {
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：list/f 每轮经栈槽重取（lstMap 同款）
  int32_t kept = 0;
  for (int32_t i = 0; i < recvListSlot(vm, base)->count; i++) {
    MsValue r = msValueNil();
    if (!msVmCallValue(vm, &vm->stack[base + 1], &recvListSlot(vm, base)->items[i], 1, &r)) {
      if (!vm->hasError) {
        methodError(vm, "RuntimeError: out of memory");
      }
      return msValueNil();
    }
    if (msValueIsTruthy(&r)) {
      if (!msVmPush(vm, recvListSlot(vm, base)->items[i])) {
        return msValueNil();
      }
      kept++;
    }
  }
  return msVmCollectStackToList(vm, kept);
}

static MsValue lstReduce(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2 && argc != 3) {
    methodError(vm, "ArgumentError: reduce expects 1-2 arguments");
    return msValueNil();
  }
  if (!checkFnArg(vm, &args[1], "reduce")) {
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：list/f 每轮经栈槽重取（lstMap 同款）
  int32_t i = 0;
  MsValue acc = msValueNil();  // 累加值为上轮调用结果：下轮调用前无窗口，寄存器安全
  if (argc == 3) {
    acc = args[2];
  } else {
    if (recvListSlot(vm, base)->count == 0) {
      methodError(vm, "ArgumentError: reduce of empty list with no initial value");
      return msValueNil();
    }
    acc = recvListSlot(vm, base)->items[0];
    i = 1;
  }
  for (; i < recvListSlot(vm, base)->count; i++) {
    MsValue argv[2] = {acc, recvListSlot(vm, base)->items[i]};
    if (!msVmCallValue(vm, &vm->stack[base + 1], argv, 2, &acc)) {
      if (!vm->hasError) {
        methodError(vm, "RuntimeError: out of memory");
      }
      return msValueNil();
    }
  }
  return acc;
}

static MsValue lstEach(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: each expects 1 argument");
    return msValueNil();
  }
  if (!checkFnArg(vm, &args[1], "each")) {
    return msValueNil();
  }
  const int32_t base = (int32_t)(args - vm->stack);  // T026：list/f 每轮经栈槽重取（lstMap 同款）
  for (int32_t i = 0; i < recvListSlot(vm, base)->count; i++) {
    MsValue argv[2] = {recvListSlot(vm, base)->items[i], msValueInt(i)};  // 10 §3：f(v, i)
    MsValue r = msValueNil();
    if (!msVmCallValue(vm, &vm->stack[base + 1], argv, 2, &r)) {
      if (!vm->hasError) {
        methodError(vm, "RuntimeError: out of memory");
      }
      return msValueNil();
    }
  }
  return msValueNil();
}

// ---- 方法表（10 §3 表序） ----

typedef struct ListMethodEntry {
  const char* name;
  MsNativeFn fn;
} ListMethodEntry;

static const ListMethodEntry kListMethods[] = {
    {"append", lstAppend},   {"pop", lstPop},         {"insert", lstInsert},
    {"remove", lstRemove},   {"indexOf", lstIndexOf}, {"contains", lstContains},
    {"sort", lstSort},       {"reverse", lstReverse}, {"concat", lstConcat},
    {"repeat", lstRepeat},   {"map", lstMap},         {"filter", lstFilter},
    {"reduce", lstReduce},   {"each", lstEach},       {"clear", lstClear},
    {"copy", lstCopy},       {"first", lstFirst},     {"last", lstLast},
};

bool msListMethodLookup(const char* name, int32_t len, MsMethodRef* out) {
  for (size_t i = 0; i < sizeof(kListMethods) / sizeof(kListMethods[0]); i++) {
    const char* n = kListMethods[i].name;
    if ((int32_t)strlen(n) == len && memcmp(n, name, (size_t)len) == 0) {
      *out = (MsMethodRef){kListMethods[i].fn, n, (int32_t)strlen(n)};
      return true;
    }
  }
  return false;
}
