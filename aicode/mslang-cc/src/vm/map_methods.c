// map 方法族（T015，10 §4）：args[0] 恒为接收者（D5 机制复用；错误约定同 list_methods）
// GC 纪律：接收者与实参由 CALL_METHOD peek 保栈 root；keys/values/items 快照逐值落栈后
// msVmCollectStackToList 收集（D10）；T021：键可为实例——get/has/remove/update/copy 经
// dunder 面（__hash__/__eq__ 用户代码窗口），键值一律先拷 C 局部（args 即 vm->stack 内部）
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_list.h"
#include "obj/obj_map.h"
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

static MsObjMap* recvMap(const MsValue* args) {
  return (MsObjMap*)args[0].as.obj;
}

// ---- 查询族 ----

// get(k[, default])：缺键回 default/nil 永不抛（10 §4）；不可 hash 键仍为类型错
static MsValue mapGet(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2 && argc != 3) {
    methodError(vm, "ArgumentError: get expects 1-2 arguments");
    return msValueNil();
  }
  MsObjMap* m = recvMap(args);  // 指针/键值先拷：dunder 窗口可扩栈搬移 args 区
  MsValue k = args[1];
  MsValue dflt = argc == 3 ? args[2] : msValueNil();
  MsValue out = msValueNil();
  MsMapOp mop = msDunderMapGet(vm, m, &k, &out);  // T021：实例键 vm-ful
  if (vm->hasError) {
    return msValueNil();  // 键 __hash__/__eq__ 用户错误槽已置
  }
  if (mop == MS_MAP_UNHASHABLE) {
    methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&k));
    return msValueNil();
  }
  if (mop == MS_MAP_OK) {
    return out;
  }
  return dflt;
}

static MsValue mapHas(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: has expects 1 argument");
    return msValueNil();
  }
  MsObjMap* m = recvMap(args);
  MsValue k = args[1];  // C 局部拷贝：args 即 vm->stack 内部（扩容搬移禁令）
  MsMapOp mop = msDunderMapGet(vm, m, &k, NULL);
  if (vm->hasError) {
    return msValueNil();
  }
  if (mop == MS_MAP_UNHASHABLE) {
    methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&k));
    return msValueNil();
  }
  return msValueBool(mop == MS_MAP_OK);
}

static MsValue mapLen(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: len expects 0 arguments");
    return msValueNil();
  }
  return msValueInt(recvMap(args)->liveCount);
}

// ---- 变更族 ----

// remove(k)：缺键 KeyError；返回 nil（list.remove 先例）
static MsValue mapRemove(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: remove expects 1 argument");
    return msValueNil();
  }
  MsObjMap* m = recvMap(args);
  MsValue k = args[1];  // C 局部拷贝：args 即 vm->stack 内部（扩容搬移禁令）
  MsMapOp mop = msDunderMapRemove(vm, m, &k, NULL);  // T021：实例键 vm-ful
  if (vm->hasError) {
    return msValueNil();
  }
  if (mop == MS_MAP_UNHASHABLE) {
    methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&k));
    return msValueNil();
  }
  if (mop == MS_MAP_NOENT) {
    methodError(vm, "KeyError: key not found");
  }
  return msValueNil();
}

static MsValue mapClear(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: clear expects 0 arguments");
    return msValueNil();
  }
  msObjMapClear(vm, recvMap(args));
  return msValueNil();
}

// update(other)：other 须为 map；既有键原位改值、新键按 other 插入序追加（22 §4）
// T021：键可为实例——put 经 dunder 面；源迭代受护快照失守 → RuntimeError（保守中止）
static MsValue mapUpdate(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 2) {
    methodError(vm, "ArgumentError: update expects 1 argument");
    return msValueNil();
  }
  if (!msIsMap(&args[1])) {
    methodError(vm, "ArgumentError: update expects a map argument");
    return msValueNil();
  }
  MsObjMap* dst = recvMap(args);
  const MsObjMap* other = (const MsObjMap*)args[1].as.obj;
  if (dst == other) {
    return msValueNil();  // 自别名：按语义 no-op（put 再哈希会失效遍历下标，obj_map.h 契约）
  }
  const ms_i64 mbase = vm->stackTop - argc;  // CALL_METHOD 实参基址（recv=mbase, other=mbase+1）
  const MsMapSlot* slots0 = other->slots;  // 结构快照：__hash__/__eq__ 窗口内源可被再哈希/增删
  int32_t live0 = other->liveCount;
  for (ms_i64 cur = msObjMapFirst(other); cur >= 0;) {
    // T026 移动修正：put 用户窗口可触发 GC——dst/other 经 CALL_METHOD root 槽重取
    dst = (MsObjMap*)vm->stack[mbase].as.obj;
    other = (const MsObjMap*)vm->stack[mbase + 1].as.obj;
    if (other->slots != slots0 || other->liveCount != live0 || cur >= other->cap ||
        other->slots[cur].state != MS_MSS_ACTIVE) {  // 防御纵深：游标非活亦失守
      methodError(vm, "RuntimeError: container changed during update");
      return msValueNil();
    }
    MsValue k = other->slots[cur].key;         // 槽载荷拷贝（窗口内可迁移）
    MsValue v = other->slots[cur].value;
    ms_i64 next = other->slots[cur].seqNext;   // 后继先行读出（载荷留存契约）
    if (!msVmPush(vm, k) || !msVmPush(vm, v)) {  // root 对：put 窗口内源槽可被再入清/迁（C1：值载荷墓碑不标记）
      return msValueNil();  // StackOverflow 槽已置
    }
    MsMapOp mop = msDunderMapPut(vm, dst, &k, &v);  // dst/other 均在 CALL_METHOD 栈
    k = vm->stack[vm->stackTop - 2];  // T026：root 槽重取（put 用户窗口可移动键/值对象）
    v = vm->stack[vm->stackTop - 1];
    vm->stackTop -= 2;  // 弹 root 对
    if (vm->hasError) {
      return msValueNil();  // 键 __hash__/__eq__ 用户错误槽已置
    }
    if (mop == MS_MAP_UNHASHABLE) {
      methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&k));
      return msValueNil();
    }
    if (mop == MS_MAP_OOM) {
      methodError(vm, "RuntimeError: out of memory");
      return msValueNil();
    }
    cur = next;  // 下轮顶部快照复验窗口内变更
  }
  return msValueNil();
}

// ---- 派生族（新 list/map） ----

// keys()/values()/items()：沿 seq 链快照（10 §4 插入序）；接收者指针先取（push 扩容使 args 失效）
static MsValue mapKeys(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: keys expects 0 arguments");
    return msValueNil();
  }
  const MsObjMap* m = recvMap(args);
  int32_t n = 0;
  for (ms_i64 s = msObjMapFirst(m); s >= 0; s = msObjMapNext(m, s)) {
    if (!msVmPush(vm, *msObjMapKeyAt(m, s))) {
      return msValueNil();  // StackOverflow 槽已置
    }
    n++;
  }
  return msVmCollectStackToList(vm, n);
}

static MsValue mapValues(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: values expects 0 arguments");
    return msValueNil();
  }
  const MsObjMap* m = recvMap(args);
  int32_t n = 0;
  for (ms_i64 s = msObjMapFirst(m); s >= 0; s = msObjMapNext(m, s)) {
    if (!msVmPush(vm, *msObjMapValueAt(m, s))) {
      return msValueNil();
    }
    n++;
  }
  return msVmCollectStackToList(vm, n);
}

// items()：每条目先建 2-tuple 落栈 root 再填充（tuple 分配可触发 GC；键值在 map 内安全，D10）
static MsValue mapItems(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: items expects 0 arguments");
    return msValueNil();
  }
  const MsObjMap* m = recvMap(args);
  int32_t n = 0;
  for (ms_i64 s = msObjMapFirst(m); s >= 0; s = msObjMapNext(m, s)) {
    MsObjTuple* t = msObjTupleNew(vm, 2);
    if (t == NULL) {
      methodError(vm, "RuntimeError: out of memory");
      return msValueNil();
    }
    if (!msVmPush(vm, msValueObj(&t->head))) {
      return msValueNil();
    }
    t->items[0] = *msObjMapKeyAt(m, s);
    t->items[1] = *msObjMapValueAt(m, s);
    n++;
  }
  return msVmCollectStackToList(vm, n);
}

// copy()：T021 vm-ful——键可为实例（put 经 dunder 面，结果先落栈 root 跨用户代码窗口）；
// 源迭代受护快照失守 → RuntimeError（保守中止）
static MsValue mapCopy(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    methodError(vm, "ArgumentError: copy expects 0 arguments");
    return msValueNil();
  }
  const ms_i64 mbase = vm->stackTop - argc;  // CALL_METHOD 实参基址（recv=mbase；T026 重取锚点）
  const MsObjMap* src = recvMap(args);  // 接收者在 CALL_METHOD 栈 root
  MsObjMap* r = msObjMapNew(vm);
  if (r == NULL) {
    methodError(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  if (!msVmPush(vm, msValueObj(&r->head))) {  // 结果 root：put 窗口用户代码可触发 GC
    return msValueNil();  // StackOverflow 槽已置；孤儿 r 交 GC 回收
  }
  const ms_i64 rslot = vm->stackTop - 1;  // 结果 root 槽下标（跨扩容稳定）
  const MsMapSlot* slots0 = src->slots;  // 结构快照（mapUpdate 同款）
  int32_t live0 = src->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(src); ok && cur >= 0;) {
    // T026 移动修正：put 用户窗口可触发 GC——src/r 经各自 root 槽重取
    src = (const MsObjMap*)vm->stack[mbase].as.obj;
    r = (MsObjMap*)vm->stack[rslot].as.obj;
    if (src->slots != slots0 || src->liveCount != live0 || cur >= src->cap ||
        src->slots[cur].state != MS_MSS_ACTIVE) {
      methodError(vm, "RuntimeError: container changed during copy");
      break;
    }
    MsValue k = src->slots[cur].key;        // 槽载荷拷贝（窗口内可迁移）
    MsValue v = src->slots[cur].value;
    ms_i64 next = src->slots[cur].seqNext;
    if (!msVmPush(vm, k) || !msVmPush(vm, v)) {  // root 对：put 窗口内源槽可被再入清/迁（C1 同 update）
      ok = false;  // StackOverflow 槽已置
      break;
    }
    MsMapOp mop = msDunderMapPut(vm, r, &k, &v);
    k = vm->stack[vm->stackTop - 2];  // T026：root 槽重取（put 用户窗口可移动键/值对象）
    v = vm->stack[vm->stackTop - 1];
    vm->stackTop -= 2;  // 弹 root 对
    if (vm->hasError) {
      ok = false;  // 键 __hash__/__eq__ 用户错误槽已置
      break;
    }
    if (mop == MS_MAP_OOM) {
      methodError(vm, "RuntimeError: out of memory");
      ok = false;
      break;
    }
    if (mop != MS_MAP_OK) {  // UNHASHABLE 防御路径（源键入表即证）
      methodError(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&k));
      ok = false;
      break;
    }
    cur = next;
  }
  r = (MsObjMap*)vm->stack[rslot].as.obj;  // T026：末次重取（循环体窗口后返回值须现址）
  vm->stackTop--;  // 弹 root（失败：孤儿 r 交 GC；成功：此后无分配）
  return ok ? msValueObj(&r->head) : msValueNil();
}

// ---- 方法表（10 §4 行序） ----

typedef struct MapMethodEntry {
  const char* name;
  MsNativeFn fn;
} MapMethodEntry;

static const MapMethodEntry kMapMethods[] = {
    {"get", mapGet},     {"has", mapHas},       {"remove", mapRemove}, {"clear", mapClear},
    {"keys", mapKeys},   {"values", mapValues}, {"items", mapItems},   {"update", mapUpdate},
    {"copy", mapCopy},   {"len", mapLen},
};

bool msMapMethodLookup(const char* name, int32_t len, MsMethodRef* out) {
  for (size_t i = 0; i < sizeof(kMapMethods) / sizeof(kMapMethods[0]); i++) {
    const char* n = kMapMethods[i].name;
    if ((int32_t)strlen(n) == len && memcmp(n, name, (size_t)len) == 0) {
      *out = (MsMethodRef){kMapMethods[i].fn, n, (int32_t)strlen(n)};
      return true;
    }
  }
  return false;
}
