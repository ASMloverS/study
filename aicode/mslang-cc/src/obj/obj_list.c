// MsObjList 数据面（T014，22 §4）：倍增数组 + 结构版本号 + 核心 mutator
// GC 纪律：push/insert 的 realloc 非 GC 分配点（不走 msObjAlloc，无 guard）；
// 向 list 放入新分配对象的调用方须保证值已可达（栈/全局）——BUILD_LIST 源值先落栈，
// split/join 内部使用时元素先落栈或逐个 push 前保持源串存活
#include "obj/obj_list.h"

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "obj/obj_string.h"
#include "obj/slab.h"

MsObjList* msObjListNew(MsVM* vm) {
  MsObjList* list = (MsObjList*)msObjAlloc(vm, MS_OBJ_LIST, sizeof(MsObjList));
  if (list == NULL) {
    return NULL;
  }
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
  list->version = 0;
  return list;
}

// 永久 list（T026 perm 载荷路由：perm 容器的构造窗口裸挂接不经值屏障——载荷须同 perm，
// 使 perm 裸字段只指 perm）；items 数组仍为外部 malloc（随 freeFn/heapFree 释放）
MsObjList* msObjListNewPerm(MsVM* vm) {
  MsObjList* list = (MsObjList*)msObjAllocPerm(vm, MS_OBJ_LIST, sizeof(MsObjList));
  if (list == NULL) {
    return NULL;
  }
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
  list->version = 0;
  return list;
}

// 容量倍增（Push/Insert 共用；realloc 与 GC 扫描互斥）；失败 false 且列表不变。置于 msObjListPush 之前。
// 新槽位 nil 初始化：append 的混合屏障会读新槽位的"旧值"（Yuasa 删除置色），而 realloc 的新区是未初始化内存
static bool listGrow(MsVM* vm, MsObjList* list) {
  int32_t cap = list->cap == 0 ? 8 : list->cap * 2;
  gcWriteBarrierLock(vm);
  MsValue* items = realloc(list->items, sizeof(MsValue) * (size_t)cap);
  bool grown = items != NULL;
  if (grown) {
    for (int32_t i = list->cap; i < cap; i++) {
      items[i] = msValueNil();  // [旧 cap, 新 cap)：屏障读到的"旧值"须是合法 MsValue
    }
    list->items = items;
    list->cap = cap;
  }
  gcWriteBarrierUnlock(vm);
  return grown;
}

bool msObjListPush(MsVM* vm, MsObjList* list, MsValue v) {
  if (list->count == list->cap && !listGrow(vm, list)) {
    return false;  // 原块不动：列表保持不变
  }
  msWriteBarrier(vm, &list->head, &list->items[list->count], v);  // T027 混合写屏障（执行写入）
  list->count++;
  list->version++;  // 结构性修改（22 §4）
  return true;
}

bool msObjListReserve(MsVM* vm, MsObjList* list, int32_t n) {
  if (n <= list->cap) {
    return true;  // 容量已足（n 为 BUILD_LIST u8 计数，恒 >= 0）
  }
  int32_t cap = n < 8 ? 8 : n;
  int32_t oldCap = list->cap;
  gcWriteBarrierLock(vm);  // 与 listGrow 一致：realloc 搬迁与置 nil 对 GC 扫描互斥
  MsValue* items = realloc(list->items, sizeof(MsValue) * (size_t)cap);
  if (items == NULL) {
    gcWriteBarrierUnlock(vm);
    return false;
  }
  for (int32_t i = oldCap; i < cap; i++) {
    items[i] = msValueNil();  // 预留区 nil 初始化（同 listGrow）：此后的 append 会读其"旧值"
  }
  list->items = items;
  list->cap = cap;
  gcWriteBarrierUnlock(vm);
  return true;
}

bool msObjListGet(const MsObjList* list, ms_i64 i, MsValue* out) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0 || i >= list->count) {
    return false;
  }
  *out = list->items[i];
  return true;
}

bool msObjListSet(MsVM* vm, MsObjList* list, ms_i64 i, MsValue v) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0 || i >= list->count) {
    return false;
  }
  // 原位替换非结构性：不 bump（22 §4 仅结构修改失效迭代器）
  msWriteBarrier(vm, &list->head, &list->items[i], v);
  return true;
}

bool msObjListInsert(MsVM* vm, MsObjList* list, ms_i64 i, MsValue v) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0) {
    i = 0;  // 越界钳位（Python insert 语义）
  }
  if (i > list->count) {
    i = list->count;
  }
  if (list->count == list->cap && !listGrow(vm, list)) {
    return false;
  }
  gcWriteBarrierLock(vm);  // T027：memmove 挪位与 GC 扫描互斥
  memmove(&list->items[i + 1], &list->items[i], sizeof(MsValue) * (size_t)(list->count - (int32_t)i));
  gcWriteBarrierUnlock(vm);
  msWriteBarrier(vm, &list->head, &list->items[i], v);
  list->count++;
  list->version++;
  return true;
}

bool msObjListRemoveAt(MsVM* vm, MsObjList* list, ms_i64 i, MsValue* out) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0 || i >= list->count) {
    return false;
  }
  int32_t at = (int32_t)i;
  *out = list->items[at];
  gcWriteBarrierLock(vm);  // T027：memmove 挪位与 GC 扫描互斥
  memmove(&list->items[at], &list->items[at + 1], sizeof(MsValue) * (size_t)(list->count - at - 1));
  list->count--;
  list->items[list->count] = msValueNil();  // 腾空的新尾槽置 nil：[count, cap) 恒为 nil（后续 append/尾插的屏障会读它）
  gcWriteBarrierUnlock(vm);
  gcWriteBarrierRemove(vm, out);  // 被移除值脱离扫描面（锁外置色：置色自身持锁）
  list->version++;
  return true;
}

void msObjListClear(MsVM* vm, MsObjList* list) {
  for (int32_t i = 0; i < list->count; i++) {
    gcWriteBarrierRemove(vm, &list->items[i]);  // T027 删除屏障：全部元素脱离扫描面
  }
  gcWriteBarrierLock(vm);  // 置 nil 与扫描互斥：扫描器若已读到旧 count，无锁并发的多字 MsValue 写会造成撕裂读
  for (int32_t i = 0; i < list->count; i++) {
    list->items[i] = msValueNil();  // 屏障槽位契约：清空后载荷不得留存过期指针
  }
  list->count = 0;  // 容量保留（复用免再分配）
  gcWriteBarrierUnlock(vm);
  list->version++;
}

void msObjListReverse(MsVM* vm, MsObjList* list) {
  int32_t i = 0;
  int32_t j = list->count - 1;
  gcWriteBarrierLock(vm);  // T027：成对交换与 GC 扫描互斥（纯置换：无需置色）
  while (i < j) {
    MsValue t = list->items[i];
    list->items[i] = list->items[j];
    list->items[j] = t;
    i++;
    j--;
  }
  gcWriteBarrierUnlock(vm);
  list->version++;
}

int32_t msObjListIndexOf(const MsObjList* list, const MsValue* v) {
  for (int32_t i = 0; i < list->count; i++) {
    if (msValueEqual(&list->items[i], v)) {
      return i;
    }
  }
  return -1;
}

void msObjListMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjList* list = (MsObjList*)obj;
  for (int32_t i = 0; i < list->count; i++) {
    gcMarkSlot(vm, &list->items[i]);
  }
}

void msObjListFreeData(MsObj* obj) {
  free(((MsObjList*)obj)->items);  // items 可为 NULL（free(NULL) 无害）
}

// ---- 切片/拼接/重复（msObjListNew 为 GC 触发点：源由调用方 root） ----

static ms_i64 sliceCount(ms_i64 start, ms_i64 stop, ms_i64 step) {
  ms_i64 span = step > 0 ? stop - start : start - stop;
  ms_i64 inc = step > 0 ? step : -step;
  return (span + inc - 1) / inc;  // 规范化后 span >= 0：上取整计元素数
}

MsObjList* msObjListSlice(MsVM* vm, const MsObjList* list, bool hasA, ms_i64 a, bool hasB, ms_i64 b,
                          bool hasC, ms_i64 c, bool* errStepZero) {
  *errStepZero = false;
  ms_i64 start = 0;
  ms_i64 stop = 0;
  ms_i64 step = 1;
  if (!msSliceRange(list->count, hasA, a, hasB, b, hasC, c, &start, &stop, &step)) {
    *errStepZero = true;  // 与 string 同一规范切片算法（T013 抽出复用点）
    return NULL;
  }
  ms_i64 n = sliceCount(start, stop, step);
  if (n > INT32_MAX) {
    return NULL;
  }
  MsObjList* r = msObjListNew(vm);  // 分配点：源 list 由调用方 root
  if (r == NULL) {
    return NULL;
  }
  if (n > 0 && !msObjListReserve(vm, r, (int32_t)n)) {
    return NULL;  // r 挂堆但不可达，交 GC 回收
  }
  for (ms_i64 k = 0; k < n; k++) {
    r->items[k] = list->items[start + k * step];
  }
  r->count = (int32_t)n;
  return r;
}

MsObjList* msObjListConcat(MsVM* vm, const MsObjList* a, const MsObjList* b) {
  if ((ms_i64)a->count + b->count > INT32_MAX) {
    return NULL;
  }
  MsObjList* r = msObjListNew(vm);  // 分配点：a/b 由调用方 root
  if (r == NULL) {
    return NULL;
  }
  if (!msObjListReserve(vm, r, a->count + b->count)) {
    return NULL;
  }
  if (a->count > 0) {
    memcpy(r->items, a->items, sizeof(MsValue) * (size_t)a->count);
  }
  if (b->count > 0) {
    memcpy(r->items + a->count, b->items, sizeof(MsValue) * (size_t)b->count);
  }
  r->count = a->count + b->count;
  return r;
}

MsObjList* msObjListRepeat(MsVM* vm, const MsObjList* a, ms_i64 n) {
  if (n < 0) {
    n = 0;  // 负数重复为空（Python 语义，同 string repeat）
  }
  MsObjList* r = msObjListNew(vm);  // 分配点：源由调用方 root
  if (r == NULL) {
    return NULL;
  }
  if (a->count == 0 || n == 0) {
    return r;
  }
  if (n > (ms_i64)(INT32_MAX / a->count)) {  // 除法式防乘法溢出（同 obj_string.c repeat）
    return NULL;
  }
  ms_i64 total = (ms_i64)a->count * n;
  if (!msObjListReserve(vm, r, (int32_t)total)) {
    return NULL;
  }
  for (ms_i64 k = 0; k < total; k++) {
    r->items[k] = a->items[k % a->count];
  }
  r->count = (int32_t)total;
  return r;
}

// ---- 原地稳定归并排序（temp 缓冲 ping-pong；比较失败原序保持） ----

static MsListSortResult mergeHalves(MsValue* dst, const MsValue* src, ms_i64 lo, ms_i64 mid,
                                    ms_i64 hi) {
  ms_i64 i = lo;
  ms_i64 j = mid;
  ms_i64 k = lo;
  while (i < mid && j < hi) {
    int32_t cmp = 0;
    if (!msValueOrder(&src[i], &src[j], &cmp)) {
      return MS_LIST_SORT_TYPE;
    }
    dst[k++] = cmp <= 0 ? src[i++] : src[j++];  // <= 保稳定（相等取左半）
  }
  if (i < mid) {
    memcpy(&dst[k], &src[i], sizeof(MsValue) * (size_t)(mid - i));
  } else if (j < hi) {
    memcpy(&dst[k], &src[j], sizeof(MsValue) * (size_t)(hi - j));
  }
  return MS_LIST_SORT_OK;
}

MsListSortResult msObjListSort(MsVM* vm, MsObjList* list) {
  int32_t n = list->count;
  if (n < 2) {
    return MS_LIST_SORT_OK;  // 无结构变化：不 bump
  }
  MsValue* tmp = malloc(sizeof(MsValue) * (size_t)n);  // 非 GC 分配点
  if (tmp == NULL) {
    return MS_LIST_SORT_OOM;
  }
  gcWriteBarrierLock(vm);  // T027：归并写回与 GC 扫描互斥（纯置换：无需置色）
  MsValue* src = list->items;
  MsValue* dst = tmp;
  MsListSortResult result = MS_LIST_SORT_OK;
  for (ms_i64 width = 1; width < n && result == MS_LIST_SORT_OK; width *= 2) {
    for (ms_i64 lo = 0; lo < n && result == MS_LIST_SORT_OK; lo += 2 * width) {
      ms_i64 mid = lo + width < n ? lo + width : n;
      ms_i64 hi = lo + 2 * width < n ? lo + 2 * width : n;
      if (mid == hi) {
        memcpy(&dst[lo], &src[lo], sizeof(MsValue) * (size_t)(hi - lo));  // 尾段直通
        continue;
      }
      result = mergeHalves(dst, src, lo, mid, hi);
    }
    if (result != MS_LIST_SORT_OK) {
      break;  // 元素多重集不变（偶数趟 items 原序未动）；快照恢复归 T021 cmp 协议
    }
    MsValue* swap = src;
    src = dst;
    dst = swap;
  }
  if (result == MS_LIST_SORT_OK && src != list->items) {
    memcpy(list->items, src, sizeof(MsValue) * (size_t)n);
  }
  gcWriteBarrierUnlock(vm);
  free(tmp);
  if (result == MS_LIST_SORT_OK) {
    list->version++;
  }
  return result;
}

// ---- list 迭代器（22 §4：游标 + 结构版本快照） ----

MsObjListIter* msObjListIterNew(MsVM* vm, MsObjList* list) {
  MsObjListIter* it = (MsObjListIter*)msSlabAlloc(vm, MS_OBJ_ITERATOR, sizeof(MsObjListIter));  // T022 slab 池
  if (it == NULL) {
    return NULL;
  }
  it->kind = MS_ITER_LIST;
  it->list = list;  // 分配期间源由调用方 root（GET_ITER peek）
  it->pos = 0;
  it->version = list->version;
  return it;
}

bool msListIterNext(MsObjListIter* it, MsValue* out, bool* errModified) {
  *errModified = false;
  if (it->version != it->list->version) {
    *errModified = true;  // 22 §4：修改即失效，继续 next 抛 IteratorError（调用方翻译）
    return false;
  }
  if (it->pos >= it->list->count) {
    return false;  // 耗尽
  }
  *out = it->list->items[it->pos++];
  return true;
}
