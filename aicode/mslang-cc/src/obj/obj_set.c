// MsObjSet 数据面（T015，22 §4）：map 特例——键即元素、值恒占位 true；增删查委托内层 map
// GC 纪律（D6）：构造器两次分配（set + 内层 map）间借 VM 栈临时 root；
// 快照/拷贝/运算族结果创建后即落栈 root 至填充完毕；源集合由调用方 root（方法 peek/操作数栈）。
// T021：元素可携 __hash__/__eq__（实例键）——Copy/Union/Intersect/Diff/SymDiff 内部经 dunder 面
// （每元素用户代码窗口：结果 root 跨窗口 + 源迭代受护快照）；Add 家族纯面保留（C 直构/单测）
#include "obj/obj_set.h"

#include <stdio.h>
#include <stdlib.h>

#include "gc/gc.h"
#include "obj/obj_list.h"
#include "vm/dunder.h"

MsObjSet* msObjSetNew(MsVM* vm) {
  MsObjSet* st = (MsObjSet*)msObjAlloc(vm, MS_OBJ_SET, sizeof(MsObjSet));
  if (st == NULL) {
    return NULL;
  }
  st->map = NULL;  // 构造窗口内 GC 可扫到此 set：markChildren 须容忍 map==NULL
  if (!msVmPush(vm, msValueObj(&st->head))) {  // D6：临时 root（栈溢出槽已置）
    return NULL;  // 孤儿 set 交 GC 回收
  }
  MsObjMap* map = msObjMapNew(vm);  // 第二 GC 触发点：set 已在栈 root
  vm->stackTop--;  // 弹临时 root（此后无分配窗口）
  if (map == NULL) {
    return NULL;  // 孤儿 set 交 GC 回收
  }
  st->map = map;
  return st;
}

MsMapOp msObjSetAdd(MsVM* vm, MsObjSet* st, const MsValue* v) {
  MsValue ph = msValueBool(true);  // 值占位（22 §4）：同键再 Add 改写同槽亦无害
  return msObjMapPut(vm, st->map, v, &ph);
}

bool msObjSetHas(const MsObjSet* st, const MsValue* v) {
  return msObjMapGet(st->map, v, NULL) == MS_MAP_OK;  // 不可 hash → false
}

MsMapOp msObjSetRemove(MsObjSet* st, const MsValue* v) {
  return msObjMapRemove(st->map, v, NULL);
}

void msObjSetClear(MsObjSet* st) {
  msObjMapClear(st->map);
}

int32_t msObjSetCount(const MsObjSet* st) {
  return st->map->liveCount;
}

// 插入序快照（22 §4）：list 直填路径（模式同 list_methods.c lstCopy）
MsObjList* msObjSetToList(MsVM* vm, const MsObjSet* st) {
  MsObjList* list = msObjListNew(vm);  // GC 触发点：源 set 由调用方 root
  if (list == NULL) {
    return NULL;
  }
  if (!msVmPush(vm, msValueObj(&list->head))) {  // D6：结果落栈 root
    return NULL;  // 孤儿 list 交 GC 回收
  }
  int32_t count = 0;
  for (ms_i64 cur = msObjMapFirst(st->map); cur >= 0; cur = msObjMapNext(st->map, cur)) {
    count++;
  }
  if (!msObjListReserve(vm, list, count)) {  // 纯 malloc 路径（非 GC 触发点）
    vm->stackTop--;  // 弹 root；孤儿 list 交 GC 回收
    return NULL;
  }
  for (ms_i64 cur = msObjMapFirst(st->map); cur >= 0; cur = msObjMapNext(st->map, cur)) {
    list->items[list->count++] = *msObjMapKeyAt(st->map, cur);  // 直填无分配
  }
  vm->stackTop--;  // 弹 root（此后无分配）
  return list;
}

// ---- 运算族受护迭代（T021） ----

// 运算失败置槽（不覆盖已置——用户 __hash__/__eq__ 错误优先传播）
static void setOpFail(MsVM* vm, const char* msg) {
  if (!vm->hasError) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "%s", msg);
    vm->hasError = true;
  }
}

// 受护迭代单步：源结构快照（slots 指针 + liveCount，同 mapEqualVmDepth 哲学）与游标活性
// （防御纵深）校验后拷出键与后继——槽载荷可被 __hash__/__eq__ 窗口迁移/清除，读后即弃指针；
// false = 失守（调用方置槽中止）
static bool setIterStep(const MsObjSet* st, const MsMapSlot* slots0, int32_t live0, ms_i64 cur,
                        MsValue* outKey, ms_i64* outNext) {
  if (st->map->slots != slots0 || st->map->liveCount != live0 || cur >= st->map->cap ||
      st->map->slots[cur].state != MS_MSS_ACTIVE) {
    return false;
  }
  *outKey = st->map->slots[cur].key;
  *outNext = st->map->slots[cur].seqNext;
  return true;
}

// dunder add 结果收口：OK → true；OOM/UNHASHABLE（防御路径）置槽后 false（用户错误槽已置）
static bool setAddOk(MsVM* vm, MsMapOp mop) {
  if (mop == MS_MAP_OK) {
    return true;
  }
  setOpFail(vm, "RuntimeError: out of memory");  // UNHASHABLE 不可达（源键入表即证）；用户错误保留
  return false;
}

// dunder has 结果收口：OK/NOENT → 布尔结果；OOM/UNHASHABLE → 置槽 false
static bool setHasOk(MsVM* vm, MsMapOp mop, bool* outHas) {
  if (mop == MS_MAP_OK || mop == MS_MAP_NOENT) {
    *outHas = mop == MS_MAP_OK;
    return true;
  }
  setOpFail(vm, "RuntimeError: out of memory");  // 同上（用户错误保留）
  return false;
}

// 运算公共骨架：首建 + root（T021：put 窗口用户代码可触发 GC）；NULL ⇔ 错误槽已置
static MsObjSet* setOpBegin(MsVM* vm) {
  MsObjSet* r = msObjSetNew(vm);
  if (r == NULL || !msVmPush(vm, msValueObj(&r->head))) {  // D6：结果 root
    setOpFail(vm, "RuntimeError: out of memory");  // push 溢出槽已置则保留
    return NULL;
  }
  return r;
}

// 拷贝（T021 vm-ful）：逐元素 dunder add；源受护快照失守 → RuntimeError 中止
MsObjSet* msObjSetCopy(MsVM* vm, const MsObjSet* st) {
  MsObjSet* r = setOpBegin(vm);
  if (r == NULL) {
    return NULL;
  }
  const MsMapSlot* slots0 = st->map->slots;  // 结构快照：__hash__/__eq__ 窗口内源可被再哈希/增删
  int32_t live0 = st->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(st->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    if (!setIterStep(st, slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setAddOk(vm, msDunderSetAdd(vm, r, &k));
    cur = next;  // 后继先行读出；下轮顶部快照复验窗口内变更
  }
  vm->stackTop--;  // 弹 root（失败：孤儿 r 交 GC；成功：此后无分配）
  return ok ? r : NULL;
}

// 并（02 §5.4 `|`）：copy(a) 后并入 b 全量——重复键改写占位槽无害，左序在前
MsObjSet* msObjSetUnion(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  MsObjSet* r = msObjSetCopy(vm, a);  // 失败槽已置
  if (r == NULL || !msVmPush(vm, msValueObj(&r->head))) {  // D6：结果 root（复压窗口无分配）
    return NULL;
  }
  const MsMapSlot* slots0 = b->map->slots;
  int32_t live0 = b->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(b->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    if (!setIterStep(b, slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setAddOk(vm, msDunderSetAdd(vm, r, &k));
    cur = next;
  }
  vm->stackTop--;  // 弹 root
  return ok ? r : NULL;
}

// 交（02 §5.4 `&`）：留 a 中亦在 b 的键——a 序保持（b 窗口内变更由探测内部重启纪律消化）
MsObjSet* msObjSetIntersect(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  MsObjSet* r = setOpBegin(vm);
  if (r == NULL) {
    return NULL;
  }
  const MsMapSlot* slots0 = a->map->slots;
  int32_t live0 = a->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(a->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    bool has = false;
    if (!setIterStep(a, slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setHasOk(vm, msDunderSetHas(vm, b, &k), &has) &&
         (!has || setAddOk(vm, msDunderSetAdd(vm, r, &k)));
    cur = next;
  }
  vm->stackTop--;  // 弹 root
  return ok ? r : NULL;
}

// 差（02 §5.4 `-`）：留 a 中不在 b 的键——a 序保持
MsObjSet* msObjSetDiff(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  MsObjSet* r = setOpBegin(vm);
  if (r == NULL) {
    return NULL;
  }
  const MsMapSlot* slots0 = a->map->slots;
  int32_t live0 = a->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(a->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    bool has = true;
    if (!setIterStep(a, slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setHasOk(vm, msDunderSetHas(vm, b, &k), &has) &&
         (has || setAddOk(vm, msDunderSetAdd(vm, r, &k)));
    cur = next;
  }
  vm->stackTop--;  // 弹 root
  return ok ? r : NULL;
}

// 对称差（02 §5.4 `^`）：diff(a,b) 后并入 b-only——a-only 序在前、b-only 在后
MsObjSet* msObjSetSymDiff(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  MsObjSet* r = msObjSetDiff(vm, a, b);  // 失败槽已置
  if (r == NULL || !msVmPush(vm, msValueObj(&r->head))) {  // D6：结果 root（复压窗口无分配）
    return NULL;
  }
  const MsMapSlot* slots0 = b->map->slots;
  int32_t live0 = b->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(b->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    bool has = true;
    if (!setIterStep(b, slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setHasOk(vm, msDunderSetHas(vm, a, &k), &has) &&
         (has || setAddOk(vm, msDunderSetAdd(vm, r, &k)));
    cur = next;
  }
  vm->stackTop--;  // 弹 root
  return ok ? r : NULL;
}

// 构造窗口内 map 可为 NULL（set 已入栈、内层未建）：gcMarkValue 不受 NULL 须守卫
void msObjSetMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjSet* st = (MsObjSet*)obj;
  if (st->map != NULL) {
    gcMarkValue(vm, msValueObj(&st->map->head));  // 内层 map 为独立堆对象，GC 自行释放
  }
}
