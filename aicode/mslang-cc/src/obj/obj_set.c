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
  st = (MsObjSet*)vm->stack[vm->stackTop - 1].as.obj;  // T026：窗口后经槽重取（旧址挂接/返回即 set 永失内层 map）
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

MsMapOp msObjSetRemove(MsVM* vm, MsObjSet* st, const MsValue* v) {
  return msObjMapRemove(vm, st->map, v, NULL);
}

void msObjSetClear(MsVM* vm, MsObjSet* st) {
  msObjMapClear(vm, st->map);
}

int32_t msObjSetCount(const MsObjSet* st) {
  return st->map->liveCount;
}

// 插入序快照（22 §4）：list 直填路径（模式同 list_methods.c lstCopy）
MsObjList* msObjSetToList(MsVM* vm, const MsObjSet* st) {
  if (!msVmPush(vm, msValueObj((MsObj*)&st->head))) {  // T026：源自栈 root（下方分配窗口可移动）
    return NULL;  // StackOverflow 槽已置
  }
  MsObjList* list = msObjListNew(vm);  // GC 触发点
  st = (const MsObjSet*)vm->stack[vm->stackTop - 1].as.obj;  // 窗口后重取
  vm->stackTop--;  // 弹源 root（此后仅 malloc 路径）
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

// ---- T026 移动修正：运算族源/结果全程经栈槽取用 ----
// 结果创建与每元素 __hash__/__eq__ 皆是 GC 窗口：按参/按值持有的 C 指针跨窗即旧址（源迭代读垃圾、
// 结果 add 落死对象）。约定 root 序：源在前（[a(, b)]），结果 r 恒居栈顶。

// 源集合落栈 root，返回其槽下标；-1 = 栈溢出（槽已置，未留 root）
static int32_t setRoot(MsVM* vm, const MsObjSet* st) {
  if (!msVmPush(vm, msValueObj((MsObj*)&st->head))) {
    return -1;
  }
  return vm->stackTop - 1;
}

// 源二元组落栈 root [a, b]，返回 a 的槽下标（b = 其 +1）；-1 同上
static int32_t setRoot2(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  const int32_t aSlot = setRoot(vm, a);
  if (aSlot < 0) {
    return -1;
  }
  if (!msVmPush(vm, msValueObj((MsObj*)&b->head))) {
    vm->stackTop--;  // 弹 a root
    return -1;
  }
  return aSlot;
}

// 槽下标 → 集合现址
static MsObjSet* setAt(MsVM* vm, int32_t slot) {
  return (MsObjSet*)vm->stack[slot].as.obj;
}

// 拷贝（T021 vm-ful）：逐元素 dunder add；源受护快照失守 → RuntimeError 中止
MsObjSet* msObjSetCopy(MsVM* vm, const MsObjSet* st) {
  const int32_t srcSlot = setRoot(vm, st);  // root 序 [st, r]
  if (srcSlot < 0) {
    return NULL;
  }
  MsObjSet* r = setOpBegin(vm);
  if (r == NULL) {
    vm->stackTop = srcSlot;
    return NULL;
  }
  st = setAt(vm, srcSlot);                   // 结果创建窗口后重取
  const MsMapSlot* slots0 = st->map->slots;  // 结构快照：__hash__/__eq__ 窗口内源可被再哈希/增删
  int32_t live0 = st->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(st->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    if (!setIterStep(setAt(vm, srcSlot), slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setAddOk(vm, msDunderSetAdd(vm, setAt(vm, vm->stackTop - 1), &k));
    cur = next;  // 后继先行读出；下轮顶部快照复验窗口内变更
  }
  r = setAt(vm, vm->stackTop - 1);  // 结果现址
  vm->stackTop = srcSlot;            // 弹 r/st root（失败：孤儿 r 交 GC；成功：此后无分配）
  return ok ? r : NULL;
}

// 并（02 §5.4 `|`）：copy(a) 后并入 b 全量——重复键改写占位槽无害，左序在前
MsObjSet* msObjSetUnion(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  const int32_t aSlot = setRoot2(vm, a, b);  // root 序 [a, b, r]
  if (aSlot < 0) {
    return NULL;
  }
  MsObjSet* r = msObjSetCopy(vm, setAt(vm, aSlot));  // 失败槽已置
  if (r == NULL || !msVmPush(vm, msValueObj(&r->head))) {  // D6：结果 root（复压窗口无分配）
    vm->stackTop = aSlot;
    return NULL;
  }
  b = setAt(vm, aSlot + 1);                 // copy 窗口后重取
  const MsMapSlot* slots0 = b->map->slots;
  int32_t live0 = b->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(b->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    if (!setIterStep(setAt(vm, aSlot + 1), slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    ok = setAddOk(vm, msDunderSetAdd(vm, setAt(vm, vm->stackTop - 1), &k));
    cur = next;
  }
  r = setAt(vm, vm->stackTop - 1);
  vm->stackTop = aSlot;  // 弹 a/b/r root
  return ok ? r : NULL;
}

// 交（02 §5.4 `&`）：留 a 中亦在 b 的键——a 序保持（b 窗口内变更由探测内部重启纪律消化）
MsObjSet* msObjSetIntersect(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  const int32_t aSlot = setRoot2(vm, a, b);  // root 序 [a, b, r]
  if (aSlot < 0) {
    return NULL;
  }
  MsObjSet* r = setOpBegin(vm);
  if (r == NULL) {
    vm->stackTop = aSlot;
    return NULL;
  }
  a = setAt(vm, aSlot);
  const MsMapSlot* slots0 = a->map->slots;
  int32_t live0 = a->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(a->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    bool has = false;
    if (!setIterStep(setAt(vm, aSlot), slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    // T026：嵌套运行窗口可移动对象——k 跨 has→add 两个 dunder 窗口：先落栈 root 槽 kSlot，
    // 二次使用经槽重取（C 副本跨窗即旧址；结果 r 居其下一槽）
    if (!msVmPush(vm, k)) {
      ok = false;  // StackOverflow 槽已置
      break;
    }
    const int32_t kSlot = vm->stackTop - 1;
    ok = setHasOk(vm, msDunderSetHas(vm, setAt(vm, aSlot + 1), &vm->stack[kSlot]), &has) &&
         (!has || setAddOk(vm, msDunderSetAdd(vm, setAt(vm, kSlot - 1), &vm->stack[kSlot])));
    vm->stackTop--;  // 弹 k root
    cur = next;
  }
  r = setAt(vm, vm->stackTop - 1);
  vm->stackTop = aSlot;  // 弹 a/b/r root
  return ok ? r : NULL;
}

// 差（02 §5.4 `-`）：留 a 中不在 b 的键——a 序保持
MsObjSet* msObjSetDiff(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  const int32_t aSlot = setRoot2(vm, a, b);  // root 序 [a, b, r]
  if (aSlot < 0) {
    return NULL;
  }
  MsObjSet* r = setOpBegin(vm);
  if (r == NULL) {
    vm->stackTop = aSlot;
    return NULL;
  }
  a = setAt(vm, aSlot);
  const MsMapSlot* slots0 = a->map->slots;
  int32_t live0 = a->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(a->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    bool has = true;
    if (!setIterStep(setAt(vm, aSlot), slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    // T026：嵌套运行窗口可移动对象——k 跨 has→add 两个 dunder 窗口：先落栈 root 槽 kSlot，
    // 二次使用经槽重取（C 副本跨窗即旧址；结果 r 居其下一槽）
    if (!msVmPush(vm, k)) {
      ok = false;  // StackOverflow 槽已置
      break;
    }
    const int32_t kSlot = vm->stackTop - 1;
    ok = setHasOk(vm, msDunderSetHas(vm, setAt(vm, aSlot + 1), &vm->stack[kSlot]), &has) &&
         (has || setAddOk(vm, msDunderSetAdd(vm, setAt(vm, kSlot - 1), &vm->stack[kSlot])));
    vm->stackTop--;  // 弹 k root
    cur = next;
  }
  r = setAt(vm, vm->stackTop - 1);
  vm->stackTop = aSlot;  // 弹 a/b/r root
  return ok ? r : NULL;
}

// 对称差（02 §5.4 `^`）：diff(a,b) 后并入 b-only——a-only 序在前、b-only 在后
MsObjSet* msObjSetSymDiff(MsVM* vm, const MsObjSet* a, const MsObjSet* b) {
  const int32_t aSlot = setRoot2(vm, a, b);  // root 序 [a, b, r]
  if (aSlot < 0) {
    return NULL;
  }
  MsObjSet* r = msObjSetDiff(vm, setAt(vm, aSlot), setAt(vm, aSlot + 1));  // 失败槽已置
  if (r == NULL || !msVmPush(vm, msValueObj(&r->head))) {  // D6：结果 root（复压窗口无分配）
    vm->stackTop = aSlot;
    return NULL;
  }
  b = setAt(vm, aSlot + 1);                 // diff 窗口后重取
  const MsMapSlot* slots0 = b->map->slots;
  int32_t live0 = b->map->liveCount;
  bool ok = true;
  for (ms_i64 cur = msObjMapFirst(b->map); ok && cur >= 0;) {
    MsValue k;
    ms_i64 next;
    bool has = true;
    if (!setIterStep(setAt(vm, aSlot + 1), slots0, live0, cur, &k, &next)) {
      setOpFail(vm, "RuntimeError: container changed during set operation");
      break;
    }
    // T026：嵌套运行窗口可移动对象——k 跨 has→add 两个 dunder 窗口：先落栈 root 槽 kSlot，
    // 二次使用经槽重取（C 副本跨窗即旧址）
    if (!msVmPush(vm, k)) {
      ok = false;  // StackOverflow 槽已置
      break;
    }
    const int32_t kSlot = vm->stackTop - 1;
    ok = setHasOk(vm, msDunderSetHas(vm, setAt(vm, aSlot), &vm->stack[kSlot]), &has) &&
         (has || setAddOk(vm, msDunderSetAdd(vm, setAt(vm, kSlot - 1), &vm->stack[kSlot])));
    vm->stackTop--;  // 弹 k root
    cur = next;
  }
  r = setAt(vm, vm->stackTop - 1);
  vm->stackTop = aSlot;  // 弹 a/b/r root
  return ok ? r : NULL;
}

// 构造窗口内 map 可为 NULL（set 已入栈、内层未建）：NULL 守卫内建于 gcMarkObjField
void msObjSetMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjSet* st = (MsObjSet*)obj;
  gcMarkObjField(vm, &st->map);  // 内层 map 为独立堆对象，GC 自行释放
}
