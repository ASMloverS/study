// 值操作助手（T011）：构造/真值/相等/排序/类型名/str 形态/浮点格式
// T013：string 归 MS_VAL_OBJ（值相等/字典序经 obj_string；字面量经 intern 合一）
#include "vm/vm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "module/module.h"
#include "obj/obj_bigint.h"
#include "obj/obj_class.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"
#include "obj/obj_map.h"
#include "obj/obj_set.h"
#include "obj/obj_string.h"
#include "obj/obj_tuple.h"
#include "sched/stack.h"
#include "vm/dunder.h"
#include "vm/errors.h"

MsValue msValueNil(void) {
  MsValue v = {MS_VAL_NIL, {0}};
  return v;
}

MsValue msValueBool(bool b) {
  MsValue v = {MS_VAL_BOOL, {0}};
  v.as.b = b;
  return v;
}

MsValue msValueInt(ms_i64 i) {
  MsValue v = {MS_VAL_I64, {0}};
  v.as.i = i;
  return v;
}

MsValue msValueFloat(double f) {
  MsValue v = {MS_VAL_F64, {0}};
  v.as.f = f;
  return v;
}

MsValue msValueObj(MsObj* obj) {
  MsValue v = {MS_VAL_OBJ, {0}};
  v.as.obj = obj;
  return v;
}

// 数值域（T016 精确化）：int/float/bigint（bool 排除）
static bool isNumeric(const MsValue* v) {
  if (v->kind == MS_VAL_I64 || v->kind == MS_VAL_F64) {
    return true;
  }
  return v->kind == MS_VAL_OBJ && v->as.obj->type == MS_OBJ_BIGINT;
}

// int vs float 精确比较（不经 double 舍入：≥2^53 域 i64 不失真）；NaN → 2 无序哨兵
static int cmpI64F64(ms_i64 i, double f) {
  if (isnan(f)) {
    return 2;
  }
  if (f >= 9223372036854775808.0) {  // f ≥ 2^63 > 任何 i64
    return -1;
  }
  if (f < -9223372036854775808.0) {  // f < -2^63 < 任何 i64
    return 1;
  }
  ms_i64 ti = (ms_i64)trunc(f);  // |trunc(f)| ≤ 2^63 可表示（-2^63 恰为 INT64_MIN）
  if (i != ti) {
    return i < ti ? -1 : 1;
  }
  return f == trunc(f) ? 0 : (f > ti ? -1 : 1);  // i == trunc(f)：分数存在时 f 越过 ti（正域 f>ti → i<f；负域 trunc 向零 → f<ti → i>f）
}

// 数值塔全序比较（02 §6）：NaN 无序 → false（相等门控同走 false → 不等）
static bool numericCmp(const MsValue* a, const MsValue* b, int32_t* outCmp) {
  bool aBig = a->kind == MS_VAL_OBJ;  // isNumeric 已保证 obj ⇒ bigint
  bool bBig = b->kind == MS_VAL_OBJ;
  int c = 0;
  if (!aBig && !bBig) {
    if (a->kind == MS_VAL_I64 && b->kind == MS_VAL_I64) {
      c = a->as.i < b->as.i ? -1 : (a->as.i > b->as.i ? 1 : 0);
    } else if (a->kind == MS_VAL_F64 && b->kind == MS_VAL_F64) {
      if (isnan(a->as.f) || isnan(b->as.f)) {
        return false;
      }
      c = a->as.f < b->as.f ? -1 : (a->as.f > b->as.f ? 1 : 0);
    } else if (a->kind == MS_VAL_I64) {
      c = cmpI64F64(a->as.i, b->as.f);
      if (c == 2) {
        return false;
      }
    } else {
      c = cmpI64F64(b->as.i, a->as.f);
      if (c == 2) {
        return false;
      }
      c = -c;
    }
  } else if (aBig && bBig) {
    c = msObjBigintCompare((const MsObjBigInt*)a->as.obj, (const MsObjBigInt*)b->as.obj);
  } else if (aBig) {
    if (b->kind == MS_VAL_I64) {
      c = msObjBigintCmpI64((const MsObjBigInt*)a->as.obj, b->as.i);
    } else {
      c = msObjBigintCmpF64((const MsObjBigInt*)a->as.obj, b->as.f);
      if (c == 2) {
        return false;
      }
    }
  } else {
    if (a->kind == MS_VAL_I64) {
      c = msObjBigintCmpI64((const MsObjBigInt*)b->as.obj, a->as.i);
      c = -c;
    } else {
      c = msObjBigintCmpF64((const MsObjBigInt*)b->as.obj, a->as.f);
      if (c == 2) {
        return false;
      }
      c = -c;
    }
  }
  *outCmp = c;
  return true;
}

// 容器深相等递归（T015 list/tuple 共用；深度限幅 T014 review：互引环超限判 false 不爆栈；环检测归 T021 __eq__ 协议）
#define MS_EQ_MAX_DEPTH 100

static bool valueEqualDepth(const MsValue* a, const MsValue* b, int32_t depth);

static bool listEqualDepth(const MsValue* a, const MsValue* b, int32_t depth) {
  if (a->as.obj == b->as.obj) {
    return true;  // 同一对象短路（自引用安全）
  }
  const MsObjList* la = (const MsObjList*)a->as.obj;
  const MsObjList* lb = (const MsObjList*)b->as.obj;
  if (la->count != lb->count) {
    return false;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    return false;  // 深嵌套/互引环截断（保守判不等）
  }
  for (int32_t i = 0; i < la->count; i++) {
    if (!valueEqualDepth(&la->items[i], &lb->items[i], depth + 1)) {
      return false;
    }
  }
  return true;
}

// tuple 深相等（T015，22 §4）：与 list 同构——身份短路、计数、深度限幅、逐元素
static bool tupleEqualDepth(const MsValue* a, const MsValue* b, int32_t depth) {
  if (a->as.obj == b->as.obj) {
    return true;  // 同一对象短路（自引用安全）
  }
  const MsObjTuple* ta = (const MsObjTuple*)a->as.obj;
  const MsObjTuple* tb = (const MsObjTuple*)b->as.obj;
  if (ta->count != tb->count) {
    return false;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    return false;  // 深嵌套/互引环截断（保守判不等）
  }
  for (int32_t i = 0; i < ta->count; i++) {
    if (!valueEqualDepth(&ta->items[i], &tb->items[i], depth + 1)) {
      return false;
    }
  }
  return true;
}

// map 深相等（T015，22 §4）：键集与键值逐对等价（插入序无关）；键必可 hash（入表即证），
// msObjMapGet 触发 tuple 键 hash 缓存写入（纯位写无分配，非 GC 窗口）
static bool mapEqualDepth(const MsValue* a, const MsValue* b, int32_t depth) {
  if (a->as.obj == b->as.obj) {
    return true;  // 同一对象短路（自引用安全）
  }
  const MsObjMap* ma = (const MsObjMap*)a->as.obj;
  const MsObjMap* mb = (const MsObjMap*)b->as.obj;
  if (ma->liveCount != mb->liveCount) {
    return false;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    return false;  // 深嵌套/互引环截断（保守判不等）
  }
  for (ms_i64 cur = msObjMapFirst(ma); cur >= 0; cur = msObjMapNext(ma, cur)) {
    MsValue ov = msValueNil();
    if (msObjMapGet(mb, msObjMapKeyAt(ma, cur), &ov) != MS_MAP_OK) {
      return false;  // 键缺失
    }
    if (!valueEqualDepth(msObjMapValueAt(ma, cur), &ov, depth + 1)) {
      return false;
    }
  }
  return true;
}

// set 深相等（T015，22 §4）：元素集等价（插入序无关）；元素必可 hash（入表即证），
// 经 msObjSetHas 探测比对（同 mapEqualDepth 键路径：纯位写无分配，非 GC 窗口）
static bool setEqualDepth(const MsValue* a, const MsValue* b, int32_t depth) {
  if (a->as.obj == b->as.obj) {
    return true;  // 同一对象短路（自引用安全）
  }
  const MsObjSet* sa = (const MsObjSet*)a->as.obj;
  const MsObjSet* sb = (const MsObjSet*)b->as.obj;
  if (msObjSetCount(sa) != msObjSetCount(sb)) {
    return false;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    return false;  // 深嵌套/互引环截断（保守判不等）
  }
  for (ms_i64 cur = msObjMapFirst(sa->map); cur >= 0; cur = msObjMapNext(sa->map, cur)) {
    if (!msObjSetHas(sb, msObjMapKeyAt(sa->map, cur))) {
      return false;  // 元素缺失
    }
  }
  return true;
}

bool msValueIsTruthy(const MsValue* v) {
  if (v->kind == MS_VAL_BOOL) {
    return v->as.b;
  }
  return v->kind != MS_VAL_NIL;  // 其余（含 0/""/迭代器）均为真（02 §2）
}

// vm-ful 深相等（T021，02 §6 全量 vm 化）：实例走 __eq__（真值化）、容器逐元素递归；
// T026：嵌套运行窗口可移动对象——__eq__ 用户窗口后，C 局部 MsValue 副本与容器裸指针皆旧址：
// 操作数全程居 VM 栈 root 槽（aSlot/bSlot 为下标，跨栈扩容稳定，槽值随 GC 槽修正），容器每轮经槽
// 重取、元素先拷入 root 槽再递归；map/set 键探测走 dunder 面（实例键 __hash__/__eq__）；
// __eq__ 内变更容器 → 保守判不等（文档化语义）
static bool valueEqualVmDepth(MsVM* vm, int32_t aSlot, int32_t bSlot, int32_t depth, bool* out);

static bool listEqualVmDepth(MsVM* vm, int32_t aSlot, int32_t bSlot, int32_t depth, bool* out) {
  {
    MsValue a = vm->stack[aSlot];
    MsValue b = vm->stack[bSlot];
    if (a.as.obj == b.as.obj) {
      *out = true;  // 同一对象短路（自引用安全）
      return true;
    }
    if (((const MsObjList*)a.as.obj)->count != ((const MsObjList*)b.as.obj)->count) {
      *out = false;  // 计数先比（__eq__ 再入变更后保守 false——风险自负语义）
      return true;
    }
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  for (int32_t i = 0;; i++) {  // 实时界：__eq__ 内可缩短容器
    const MsObjList* la = (const MsObjList*)vm->stack[aSlot].as.obj;  // 每轮经 root 槽重取
    const MsObjList* lb = (const MsObjList*)vm->stack[bSlot].as.obj;
    if (i >= la->count || i >= lb->count) {
      break;
    }
    if (!msVmPush(vm, la->items[i]) || !msVmPush(vm, lb->items[i])) {
      return false;  // StackOverflow 槽已置
    }
    bool eq = false;
    bool ok = valueEqualVmDepth(vm, vm->stackTop - 2, vm->stackTop - 1, depth + 1, &eq);
    vm->stackTop -= 2;  // 弹元素 root 对
    if (!ok) {
      return false;  // 槽已置
    }
    if (!eq) {
      *out = false;
      return true;
    }
  }
  *out = true;
  return true;
}

// tuple vm-ful（与 listEqualVmDepth 同构）：身份短路、计数、深度限幅、逐元素
static bool tupleEqualVmDepth(MsVM* vm, int32_t aSlot, int32_t bSlot, int32_t depth, bool* out) {
  {
    MsValue a = vm->stack[aSlot];
    MsValue b = vm->stack[bSlot];
    if (a.as.obj == b.as.obj) {
      *out = true;  // 同一对象短路（自引用安全）
      return true;
    }
    if (((const MsObjTuple*)a.as.obj)->count != ((const MsObjTuple*)b.as.obj)->count) {
      *out = false;
      return true;
    }
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  for (int32_t i = 0; i < ((const MsObjTuple*)vm->stack[aSlot].as.obj)->count; i++) {
    const MsObjTuple* ta = (const MsObjTuple*)vm->stack[aSlot].as.obj;  // 每轮经 root 槽重取
    const MsObjTuple* tb = (const MsObjTuple*)vm->stack[bSlot].as.obj;
    if (!msVmPush(vm, ta->items[i]) || !msVmPush(vm, tb->items[i])) {
      return false;  // StackOverflow 槽已置
    }
    bool eq = false;
    bool ok = valueEqualVmDepth(vm, vm->stackTop - 2, vm->stackTop - 1, depth + 1, &eq);
    vm->stackTop -= 2;  // 弹元素 root 对
    if (!ok) {
      return false;  // 槽已置
    }
    if (!eq) {
      *out = false;
      return true;
    }
  }
  *out = true;
  return true;
}

// map vm-ful 深相等（T021）：键查找经 msDunderMapGet（键可为实例）、值递归 vm-ful；
// 快照双表结构（slots 指针 + liveCount），__hash__/__eq__ 窗口内变更任一侧 → 保守判不等
// （cursor 失守显式化，同 mapForm 快照哲学）
static bool mapEqualVmDepth(MsVM* vm, int32_t aSlot, int32_t bSlot, int32_t depth, bool* out) {
  const MsObjMap* ma = (const MsObjMap*)vm->stack[aSlot].as.obj;
  const MsObjMap* mb = (const MsObjMap*)vm->stack[bSlot].as.obj;
  if (ma == mb) {
    *out = true;  // 同一对象短路（自引用安全）
    return true;
  }
  if (ma->liveCount != mb->liveCount) {
    *out = false;
    return true;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  const MsMapSlot* slotsA0 = ma->slots;  // 结构快照：指针变 = 再哈希（realloc）；liveCount 变 = 增删/清空
  const MsMapSlot* slotsB0 = mb->slots;
  int32_t liveA0 = ma->liveCount;
  int32_t liveB0 = mb->liveCount;
  for (ms_i64 cur = msObjMapFirst(ma); cur >= 0;
       cur = msObjMapNext((const MsObjMap*)vm->stack[aSlot].as.obj, cur)) {
    // T026：每轮经 root 槽重取双表（上轮键/值 __eq__ 窗口可移动它们）
    ma = (const MsObjMap*)vm->stack[aSlot].as.obj;
    mb = (const MsObjMap*)vm->stack[bSlot].as.obj;
    if (ma->slots != slotsA0 || mb->slots != slotsB0 || ma->liveCount != liveA0 ||
        mb->liveCount != liveB0) {
      *out = false;  // 结构失守：__eq__ 内变更（布局无关快照检测）
      return true;
    }
    MsValue mk = *msObjMapKeyAt(ma, cur);  // 槽键拷贝：__hash__/__eq__ 内再哈希可迁槽载荷
    MsValue ov = msValueNil();
    MsMapOp mop = msDunderMapGet(vm, mb, &mk, &ov);  // T021：实例键 vm-ful
    if (vm->hasError) {
      return false;  // 键 __hash__/__eq__ 用户错误
    }
    ma = (const MsObjMap*)vm->stack[aSlot].as.obj;
    mb = (const MsObjMap*)vm->stack[bSlot].as.obj;
    if (ma->slots != slotsA0 || mb->slots != slotsB0 || ma->liveCount != liveA0 ||
        mb->liveCount != liveB0 || mop != MS_MAP_OK) {
      *out = false;  // 键窗口失守或键缺失（保守判不等）
      return true;
    }
    MsValue av = *msObjMapValueAt(ma, cur);  // 槽值拷贝：值 __eq__ 窗口内 ma 可再哈希迁槽
    if (!msVmPush(vm, av) || !msVmPush(vm, ov)) {  // root 对：值窗口内源槽可被再入清除（C1 同款锚定）
      return false;  // StackOverflow 槽已置
    }
    bool eq = false;
    bool okv = valueEqualVmDepth(vm, vm->stackTop - 2, vm->stackTop - 1, depth + 1, &eq);
    vm->stackTop -= 2;  // 弹 root 对
    if (!okv) {
      return false;  // 槽已置
    }
    ma = (const MsObjMap*)vm->stack[aSlot].as.obj;
    mb = (const MsObjMap*)vm->stack[bSlot].as.obj;
    if (ma->slots != slotsA0 || mb->slots != slotsB0 || ma->liveCount != liveA0 ||
        mb->liveCount != liveB0 || !eq) {
      *out = false;  // 窗口闭合校验（结构或值）
      return true;
    }
  }
  *out = true;
  return true;
}

// set 深相等 vm-ful（T021）：元素经 msDunderSetHas 探测（元素可为实例键）；
// 快照双表结构，__hash__/__eq__ 窗口失守保守判不等（同 mapEqualVmDepth 哲学）
static bool setEqualVmDepth(MsVM* vm, int32_t aSlot, int32_t bSlot, int32_t depth, bool* out) {
  const MsObjSet* sa = (const MsObjSet*)vm->stack[aSlot].as.obj;
  const MsObjSet* sb = (const MsObjSet*)vm->stack[bSlot].as.obj;
  if (sa == sb) {
    *out = true;  // 同一对象短路（自引用安全）
    return true;
  }
  if (msObjSetCount(sa) != msObjSetCount(sb)) {
    *out = false;
    return true;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  const MsMapSlot* slotsA0 = sa->map->slots;  // 结构快照（mapEqualVmDepth 同款）
  const MsMapSlot* slotsB0 = sb->map->slots;
  int32_t liveA0 = sa->map->liveCount;
  int32_t liveB0 = sb->map->liveCount;
  for (ms_i64 cur = msObjMapFirst(sa->map); cur >= 0;
       cur = msObjMapNext(((const MsObjSet*)vm->stack[aSlot].as.obj)->map, cur)) {
    sa = (const MsObjSet*)vm->stack[aSlot].as.obj;  // T026：每轮经 root 槽重取（同 mapEqualVmDepth）
    sb = (const MsObjSet*)vm->stack[bSlot].as.obj;
    MsValue k = *msObjMapKeyAt(sa->map, cur);  // 槽键拷贝（再哈希防护）
    MsMapOp mop = msDunderSetHas(vm, sb, &k);
    if (vm->hasError) {
      return false;
    }
    sa = (const MsObjSet*)vm->stack[aSlot].as.obj;
    sb = (const MsObjSet*)vm->stack[bSlot].as.obj;
    if (sa->map->slots != slotsA0 || sb->map->slots != slotsB0 || sa->map->liveCount != liveA0 ||
        sb->map->liveCount != liveB0 || mop != MS_MAP_OK) {
      *out = false;  // 结构失守或元素缺失
      return true;
    }
  }
  *out = true;
  return true;
}

static bool valueEqualVmDepth(MsVM* vm, int32_t aSlot, int32_t bSlot, int32_t depth, bool* out) {
  MsValue a = vm->stack[aSlot];  // 槽值副本仅用于入口分派（此刻无用户窗口）
  MsValue b = vm->stack[bSlot];
  if (a.kind == MS_VAL_OBJ && a.as.obj->type == MS_OBJ_INSTANCE) {  // 实例侧：__eq__ 或引用比较
    if (b.kind != MS_VAL_OBJ || b.as.obj->type != MS_OBJ_INSTANCE) {
      *out = false;  // 跨类型恒 false（02 §6；不报错）
      return true;
    }
    MsValue r = msValueNil();
    MsValue bv = b;  // 实参拷贝：msDunderInvoke 契约（argv 不得别名 vm->stack）
    MsDuStatus du = msDunderInvoke(vm, (const MsObjInstance*)a.as.obj, "__eq__", 6, &bv, 1, &r);
    if (du == MS_DU_ERR) {
      return false;  // 槽已置
    }
    // 无 __eq__ → 引用：MISS 路径未经用户窗口，入口副本仍有效
    *out = du == MS_DU_OK ? msValueIsTruthy(&r) : a.as.obj == b.as.obj;
    return true;
  }
  if (a.kind == MS_VAL_OBJ && b.kind == MS_VAL_OBJ) {
    if (a.as.obj->type == MS_OBJ_LIST && b.as.obj->type == MS_OBJ_LIST) {
      return listEqualVmDepth(vm, aSlot, bSlot, depth, out);
    }
    if (a.as.obj->type == MS_OBJ_TUPLE && b.as.obj->type == MS_OBJ_TUPLE) {
      return tupleEqualVmDepth(vm, aSlot, bSlot, depth, out);
    }
    if (a.as.obj->type == MS_OBJ_MAP && b.as.obj->type == MS_OBJ_MAP) {
      return mapEqualVmDepth(vm, aSlot, bSlot, depth, out);
    }
    if (a.as.obj->type == MS_OBJ_SET && b.as.obj->type == MS_OBJ_SET) {  // T021：元素可为实例键
      return setEqualVmDepth(vm, aSlot, bSlot, depth, out);
    }
  }
  *out = msValueEqual(&a, &b);  // 纯域叶子：容器递归不经 msDunderEqual 快路径，此处补判（实例对已被上方分支拦截）
  return true;
}

// vm-ful 深相等公共面（dunder.c msDunderEqual 委托）；false 仅表错误槽已置
// T026：嵌套运行窗口可移动对象——a/b 先落栈 root 槽再递归（调用方存储可为 C 局部：跨 __eq__ 窗口即旧址）
bool msValueEqualVm(MsVM* vm, const MsValue* a, const MsValue* b, bool* out) {
  if (!msVmPush(vm, *a) || !msVmPush(vm, *b)) {
    return false;  // StackOverflow 槽已置（错误路径整场废弃，不恢复 stackTop）
  }
  bool ok = valueEqualVmDepth(vm, vm->stackTop - 2, vm->stackTop - 1, 0, out);
  vm->stackTop -= 2;  // 弹 root 对
  return ok;
}

static bool valueEqualDepth(const MsValue* a, const MsValue* b, int32_t depth) {
  if (isNumeric(a) && isNumeric(b)) {  // 数值塔：int/float/bigint 数值互比（02 §6）；bool 不参与
    int32_t cmp = 0;
    return numericCmp(a, b, &cmp) && cmp == 0;  // NaN 无序 → 不等
  }
  switch (a->kind) {
    case MS_VAL_NIL:
      return b->kind == MS_VAL_NIL;
    case MS_VAL_BOOL:
      return b->kind == MS_VAL_BOOL && a->as.b == b->as.b;
    case MS_VAL_FUNCTION:
      return b->kind == MS_VAL_FUNCTION && a->as.func == b->as.func;
    case MS_VAL_NATIVE:
      return b->kind == MS_VAL_NATIVE && a->as.native == b->as.native;
    case MS_VAL_OBJ: {
      if (b->kind != MS_VAL_OBJ) {
        return false;
      }
      if (a->as.obj->type == MS_OBJ_STRING && b->as.obj->type == MS_OBJ_STRING) {
        return msObjStringEqual((const MsObjString*)a->as.obj, (const MsObjString*)b->as.obj);
      }
      if (a->as.obj->type == MS_OBJ_LIST && b->as.obj->type == MS_OBJ_LIST) {  // 02 §6 逐元素深等价
        return listEqualDepth(a, b, depth);
      }
      if (a->as.obj->type == MS_OBJ_TUPLE && b->as.obj->type == MS_OBJ_TUPLE) {  // T015 定长逐元素
        return tupleEqualDepth(a, b, depth);
      }
      if (a->as.obj->type == MS_OBJ_MAP && b->as.obj->type == MS_OBJ_MAP) {  // T015 键值逐对
        return mapEqualDepth(a, b, depth);
      }
      if (a->as.obj->type == MS_OBJ_SET && b->as.obj->type == MS_OBJ_SET) {  // T015 元素集等价
        return setEqualDepth(a, b, depth);
      }
      return a->as.obj == b->as.obj;  // 其余身份
    }
    default:
      return false;  // 迭代器等仅同一性
  }
}

bool msValueEqual(const MsValue* a, const MsValue* b) {
  return valueEqualDepth(a, b, 0);
}

bool msValueOrder(const MsValue* a, const MsValue* b, int32_t* outCmp) {
  if (isNumeric(a) && isNumeric(b)) {
    return numericCmp(a, b, outCmp);  // NaN → 不可比较（调用方 TypeError）
  }
  if (a->kind == MS_VAL_OBJ && b->kind == MS_VAL_OBJ && a->as.obj->type == MS_OBJ_STRING &&
      b->as.obj->type == MS_OBJ_STRING) {  // string 字典序（22 §3）
    *outCmp = msObjStringCompare((const MsObjString*)a->as.obj, (const MsObjString*)b->as.obj);
    return true;
  }
  return false;  // 其余组合不可比较
}

const char* msValueTypeName(const MsValue* v) {
  switch (v->kind) {
    case MS_VAL_NIL:
      return "nil";
    case MS_VAL_BOOL:
      return "bool";
    case MS_VAL_I64:
      return "int";
    case MS_VAL_F64:
      return "float";
    case MS_VAL_FUNCTION:
    case MS_VAL_NATIVE:
      return "function";
    case MS_VAL_OBJ:
      switch (v->as.obj->type) {
        case MS_OBJ_STRING:
          return "string";
        case MS_OBJ_BIGINT:  // T016
          return "bigint";
        case MS_OBJ_LIST:  // T013 D6 最小桥；其余容器类型名随各容器任务接入
          return "list";
        case MS_OBJ_TUPLE:
          return "tuple";
        case MS_OBJ_MAP:
          return "map";
        case MS_OBJ_SET:
          return "set";
        case MS_OBJ_ITERATOR:  // T017：泛化迭代器（str/list 壳同 tag）
          return "iterator";
        case MS_OBJ_COROUTINE:  // T019：生成器（协程执行态）
          return "generator";
        case MS_OBJ_CLASS:  // T020
          return "class";
        case MS_OBJ_INSTANCE:
          return "instance";
        case MS_OBJ_FUNCTION:  // T018：函数对象（closure 同名）
        case MS_OBJ_CLOSURE:
          return "function";
        case MS_OBJ_MODULE:  // T024
          return "module";
        case MS_OBJ_WEAKREF:  // T027
          return "weakref";
        case MS_OBJ_FUTURE:  // T029
          return "future";
        default:
          return "object";
      }
    case MS_VAL_SLICE:
      return "slice";
  }
  return "unknown";
}

void msFormatFloat(char* buf, size_t cap, double v) {
  if (isnan(v)) {
    snprintf(buf, cap, "nan");
    return;
  }
  if (isinf(v)) {
    snprintf(buf, cap, v < 0 ? "-inf" : "inf");
    return;
  }
  char tmp[40];
  int prec = 17;
  for (int p = 1; p <= 17; p++) {  // 最短往返位数
    snprintf(tmp, sizeof(tmp), "%.*g", p, v);
    if (strtod(tmp, NULL) == v) {
      prec = p;
      break;
    }
  }
  snprintf(tmp, sizeof(tmp), "%.*g", prec, v);
  const char* e = strchr(tmp, 'e');
  if (e != NULL) {  // 温和量级展开为定点（Python 形态：仅 exp < -4 或 ≥ 16 用科学计数）
    int exp10 = atoi(e + 1);
    if (exp10 >= -4 && exp10 < 16) {
      int digitsAfter = prec - 1 - exp10;
      if (digitsAfter < 0) {
        digitsAfter = 0;
      }
      snprintf(buf, cap, "%.*f", digitsAfter, v);
      if (strchr(buf, '.') == NULL) {
        size_t len = strlen(buf);
        snprintf(buf + len, cap - len, ".0");
      }
      return;
    }
  }
  snprintf(buf, cap, "%s", tmp);
  if (strpbrk(buf, ".eE") == NULL) {  // 整值浮点保 ".0"
    size_t len = strlen(buf);
    snprintf(buf + len, cap - len, ".0");
  }
}

void msValueToStr(const MsValue* v, char* buf, size_t cap) {
  switch (v->kind) {
    case MS_VAL_NIL:
      snprintf(buf, cap, "nil");
      break;
    case MS_VAL_BOOL:
      snprintf(buf, cap, v->as.b ? "true" : "false");
      break;
    case MS_VAL_I64:
      snprintf(buf, cap, "%lld", (long long)v->as.i);
      break;
    case MS_VAL_F64:
      msFormatFloat(buf, cap, v->as.f);
      break;
    case MS_VAL_FUNCTION:
      snprintf(buf, cap, "<func %.*s>", (int)v->as.func->nameLen, v->as.func->name);
      break;
    case MS_VAL_NATIVE:
      snprintf(buf, cap, "<native fn>");
      break;
    case MS_VAL_OBJ:  // string/list 由 StrForm/ReprForm 分派（Task 11）；此处仅其余对象兜底
      if (v->as.obj->type == MS_OBJ_BOUND_METHOD) {
        snprintf(buf, cap, "<bound method>");
      } else if (v->as.obj->type == MS_OBJ_ITERATOR) {  // T017：泛化迭代器壳
        snprintf(buf, cap, "<iterator>");
      } else if (v->as.obj->type == MS_OBJ_COROUTINE) {  // T019：生成器
        snprintf(buf, cap, "<generator>");
      } else if (v->as.obj->type == MS_OBJ_WEAKREF) {  // T027：弱引用节点（不透出目标形态）
        snprintf(buf, cap, "<weakref>");
      } else if (v->as.obj->type == MS_OBJ_FUTURE) {  // T029：Future（状态不透出；.then/.catch 归 T031）
        snprintf(buf, cap, "<future>");
      } else if (v->as.obj->type == MS_OBJ_FUNCTION || v->as.obj->type == MS_OBJ_CLOSURE) {  // T018：函数对象
        const Chunk* chunk = msCallableChunk(v);
        snprintf(buf, cap, "<func %.*s>", (int)chunk->nameLen, chunk->name);
      } else {
        snprintf(buf, cap, "<object>");
      }
      break;
    case MS_VAL_SLICE:
      snprintf(buf, cap, "<slice>");
      break;
  }
}

// ---- str/repr 形态（T013 D10；__str__/__repr__ 归 T021） ----

// 动态字节缓冲（形态拼装；malloc 非 GC 分配点，内容即产物字节快照）
typedef struct FormBuf {
  char* data;
  int32_t len;
  int32_t cap;
} FormBuf;

static bool formAppend(FormBuf* b, const char* p, int32_t n) {
  if (n < 0 || b->len > INT32_MAX - n) {
    return false;  // 长度域溢出视同失败
  }
  if (b->len + n > b->cap) {
    ms_i64 cap = b->cap == 0 ? 16 : b->cap;
    while (cap < (ms_i64)b->len + n) {
      cap *= 2;
    }
    if (cap > INT32_MAX) {
      return false;
    }
    char* data = realloc(b->data, (size_t)cap);
    if (data == NULL) {
      return false;
    }
    b->data = data;
    b->cap = (int32_t)cap;
  }
  if (n > 0) {
    memcpy(b->data + b->len, p, (size_t)n);
  }
  b->len += n;
  return true;
}

// repr 转义（与 disasm CONST_STRING 渲染同构）：\\ \" \n \t \r；其余 <0x20 或 >0x7E → \xHH 大写两位
static bool reprAppendEscaped(FormBuf* b, const char* bytes, int32_t len) {
  static const char hex[] = "0123456789ABCDEF";
  for (int32_t i = 0; i < len; i++) {
    ms_u8 ch = (ms_u8)bytes[i];
    char esc[4];
    int32_t n;
    if (ch == '"' || ch == '\\') {
      esc[0] = '\\';
      esc[1] = (char)ch;
      n = 2;
    } else if (ch == '\n' || ch == '\t' || ch == '\r') {
      esc[0] = '\\';
      esc[1] = ch == '\n' ? 'n' : (ch == '\t' ? 't' : 'r');
      n = 2;
    } else if (ch < 0x20 || ch > 0x7E) {
      esc[0] = '\\';
      esc[1] = 'x';
      esc[2] = hex[ch >> 4];
      esc[3] = hex[ch & 0xF];
      n = 4;
    } else {
      esc[0] = (char)ch;
      n = 1;
    }
    if (!formAppend(b, esc, n)) {
      return false;
    }
  }
  return true;
}

// 标量/其余对象：msValueToStr 固定 buf 包裹新建（函数/迭代器/bound 等形态沿此路径）
static MsObjString* fallbackForm(MsVM* vm, const MsValue* v) {
  char buf[64];
  msValueToStr(v, buf, sizeof(buf));
  return msObjStringNew(vm, buf, (int32_t)strlen(buf));
}

// 类形态（T020）：截断安全——snprintf 返回期望长度须钳制，
// 否则超长类名（扫描器无标识符长度上限）下按返回值拷贝越界读栈缓冲（C1）
static MsObjString* classForm(MsVM* vm, const MsObjClass* c) {
  char buf[96];
  int len = snprintf(buf, sizeof(buf), "<class %.*s>", (int)c->name->byteLen, c->name->bytes);
  if (len < 0 || len >= (int)sizeof(buf)) {
    len = (int)sizeof(buf) - 1;  // 截断：拷贝长度以缓冲实际内容为准
  }
  return msObjStringNew(vm, buf, len);
}

// 实例默认形态（T021，06 §5）：<ClassName instance at 0x...>；截断钳制同 classForm
// 地址段 0x%llx 显式前缀：MSVC %p 无 0x 前缀（实现定义行为），沿 msValueToStr 强转可移植模式
static MsObjString* instanceForm(MsVM* vm, const MsObjInstance* inst) {
  char buf[96];
  const MsObjClass* c = inst->klass;
  int len = snprintf(buf, sizeof(buf), "<%.*s instance at 0x%llx>", (int)c->name->byteLen, c->name->bytes,
                     (unsigned long long)(uintptr_t)inst);
  if (len < 0 || len >= (int)sizeof(buf)) {
    len = (int)sizeof(buf) - 1;
  }
  return msObjStringNew(vm, buf, len);
}

// 模块形态（T024，09 §7）：<module 'name' from 'file'>；内置（file NULL）<module 'name' (builtin)>；截断钳制同 classForm
static MsObjString* moduleForm(MsVM* vm, const MsObjModule* m) {
  char buf[MS_MODULE_MAX_PATH + 64];
  int len;
  if (m->file != NULL) {
    len = snprintf(buf, sizeof(buf), "<module '%.*s' from '%.*s'>", (int)m->name->byteLen, m->name->bytes,
                   (int)m->file->byteLen, m->file->bytes);
  } else {
    len = snprintf(buf, sizeof(buf), "<module '%.*s' (builtin)>", (int)m->name->byteLen, m->name->bytes);
  }
  if (len < 0 || len >= (int)sizeof(buf)) {
    len = (int)sizeof(buf) - 1;
  }
  return msObjStringNew(vm, buf, len);
}

// dunder 形态返回值校验：非 string → TypeError 槽置 + NULL（沿 form NULL+hasError 收口契约）
static MsObjString* instFormResult(MsVM* vm, const MsObjInstance* inst, const char* who,
                                   const MsValue* r) {
  if (!msIsString(r)) {
    if (!vm->hasError) {  // 不覆盖已置错误（duErr 同款纪律）
      const MsObjClass* c = inst->klass;
      snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: %s of %.*s must return a string", who,
               (int)c->name->byteLen, c->name->bytes);
      vm->hasError = true;
    }
    return NULL;
  }
  return (MsObjString*)r->as.obj;
}

// 深度限幅（T014 review）：SET_INDEX 落地后自引用/深嵌套可构造，超限层级渲染 `[...]`/`(...)`/`{...}`
// （同 Python 循环 repr 形态；list/tuple/map 容器共用；T023 异常 msg 链同入预算）
#define MS_FORM_MAX_DEPTH 100

// 异常 msg 链截断形态（T023 review I-1）：msg 自引用/深嵌套超限时 msg 部分渲染 "[...]"
// （容器同款标记）；类名段截断钳制同 classForm
static MsObjString* excTruncForm(MsVM* vm, const MsObjInstance* inst, bool strSide) {
  char buf[96];
  const MsObjClass* c = inst->klass;
  int len = strSide ? snprintf(buf, sizeof(buf), "%.*s: [...]", (int)c->name->byteLen, c->name->bytes)
                    : snprintf(buf, sizeof(buf), "%.*s([...])", (int)c->name->byteLen, c->name->bytes);
  if (len < 0 || len >= (int)sizeof(buf)) {
    len = (int)sizeof(buf) - 1;
  }
  return msObjStringNew(vm, buf, len);
}

// 实例形态（T021，06 §5；T023 异常态）：str 侧 __str__ → 异常形态 → __repr__ → 默认；
// repr 侧 __repr__ → 异常形态 → 默认。异常形态（07 §4）不敌本侧用户 dunder（str 侧 __str__、
// repr 侧 __repr__）；压过对侧回退与默认形态。
// v 由调用方持有处 root（既有形态纪律）；__str__/__repr__ 调用经 msDunderInvoke 自 root；
// depth 跨异常 msg 链累计（msg 形态 = depth+1），与容器共用 MS_FORM_MAX_DEPTH 预算
// T026：嵌套运行窗口可移动对象——__str__/__repr__ 用户窗口内 GC 可移动实例：inst 落栈 root 槽，
// 每次调用后经槽重取（按参 C 指针跨窗即旧址——续读 klass/类名即毒值）
static MsObjString* instanceStrForm(MsVM* vm, const MsObjInstance* inst, bool strSide, int32_t depth) {
  MsValue r;
  MsObjString* f = NULL;
  if (!msVmPush(vm, msValueObj((MsObj*)&inst->head))) {
    return NULL;  // StackOverflow 槽已置
  }
  const int32_t instSlot = vm->stackTop - 1;  // 实例 root 槽下标（跨扩容稳定）
  if (strSide) {
    MsDuStatus du = msDunderInvoke(vm, inst, "__str__", 7, NULL, 0, &r);
    inst = (const MsObjInstance*)vm->stack[instSlot].as.obj;  // 窗口后重取
    if (du == MS_DU_ERR) {
      goto done;  // 槽已置
    }
    if (du == MS_DU_OK) {
      f = instFormResult(vm, inst, "__str__", &r);
      goto done;
    }
    if (msExcIsExceptionClass(vm, inst->klass)) {  // T023：异常形态先于 __repr__/默认
      f = depth >= MS_FORM_MAX_DEPTH ? excTruncForm(vm, inst, true)  // msg 链深嵌套/自引用截断
                                     : msExcStrForm(vm, inst, depth);
      goto done;
    }
  }
  MsDuStatus du = msDunderInvoke(vm, inst, "__repr__", 8, NULL, 0, &r);
  inst = (const MsObjInstance*)vm->stack[instSlot].as.obj;  // 窗口后重取
  if (du == MS_DU_ERR) {
    goto done;
  }
  if (du == MS_DU_OK) {
    f = instFormResult(vm, inst, "__repr__", &r);
    goto done;
  }
  if (msExcIsExceptionClass(vm, inst->klass)) {  // T023：异常形态先于默认
    f = depth >= MS_FORM_MAX_DEPTH ? excTruncForm(vm, inst, false) : msExcReprForm(vm, inst, depth);
    goto done;
  }
  f = instanceForm(vm, inst);
done:
  vm->stackTop--;  // 弹 inst root（结果已物化/NULL：此后无分配）
  return f;
}

static MsObjString* strFormDepth(MsVM* vm, const MsValue* v, int32_t depth);
static MsObjString* reprFormDepth(MsVM* vm, const MsValue* v, int32_t depth);

// 序列形态公共拼装（T015 list/tuple 抽出共用）：open + 元素 repr（`, ` 分隔）+ 单元素 tuple 尾随逗号 + close
// GC 纪律（D10）：元素 form 逐个落 VM 栈 root（嵌套容器递归分配窗口内产物不失根）后统一拼装；
// 成功路径弹净自压槽；失败（OOM/栈溢出）返回 NULL 不恢复 stackTop——错误路径整栈由调用场景废弃。
static MsObjString* seqForm(MsVM* vm, const MsValue* v, int32_t depth, const char* open, const char* close,
                            bool trailingComma) {
  bool isTuple = v->as.obj->type == MS_OBJ_TUPLE;
  int32_t count = isTuple ? ((const MsObjTuple*)v->as.obj)->count : ((const MsObjList*)v->as.obj)->count;
  if (depth >= MS_FORM_MAX_DEPTH) {
    return msObjStringNew(vm, isTuple ? "(...)" : "[...]", 5);  // 深嵌套/循环截断（调用方持有处已 root）
  }
  // T026：嵌套运行窗口可移动对象——元素形态可调用户 __str__/__repr__（窗口内 GC 移动容器）：容器自身
  // 先落栈 root 槽 vSlot，每轮经槽重取（按参/按值持有的 C 指针跨窗即旧址）；v 仅入口读取一次
  if (!msVmPush(vm, *v)) {
    return NULL;  // StackOverflow 槽已置
  }
  const int32_t vSlot = vm->stackTop - 1;
  int32_t startTop = vm->stackTop;
  int32_t count0 = count;  // 快照仅作上界：元素 form 内可变容器（T021 __repr__ 再入）
  for (int32_t i = 0; i < count0; i++) {
    const MsObj* seq = vm->stack[vSlot].as.obj;  // 每轮经 root 槽重取
    int32_t live = isTuple ? ((const MsObjTuple*)seq)->count : ((const MsObjList*)seq)->count;
    if (i >= live) {
      break;  // 容器被缩短：以现 count 为准
    }
    const MsValue* item = isTuple ? &((const MsObjTuple*)seq)->items[i] : &((const MsObjList*)seq)->items[i];
    MsObjString* f = reprFormDepth(vm, item, depth + 1);
    if (f == NULL || !msVmPush(vm, msValueObj(&f->head))) {
      return NULL;  // OOM；或 push 置 StackOverflow 槽（hasError 已真）
    }
  }
  int32_t pushed = vm->stackTop - startTop;  // 实际产出数（容器再入后可少于 count0）
  FormBuf b = {NULL, 0, 0};
  bool ok = formAppend(&b, open, (int32_t)strlen(open));
  for (int32_t i = 0; ok && i < pushed; i++) {
    const MsObjString* f = (const MsObjString*)vm->stack[startTop + i].as.obj;
    ok = (i == 0 || formAppend(&b, ", ", 2)) && formAppend(&b, f->bytes, (int32_t)f->byteLen);
  }
  if (ok && trailingComma && pushed == 1) {
    ok = formAppend(&b, ",", 1);  // 单元素 tuple：close 前尾随逗号（`(1,)` 无空格）
  }
  ok = ok && formAppend(&b, close, (int32_t)strlen(close));
  MsObjString* r = ok ? msObjStringNew(vm, b.data, b.len) : NULL;  // 分配点：元素 form 均在栈 root
  free(b.data);
  vm->stackTop = vSlot;  // 弹自压 form 与容器 root（结果已物化/失败均安全：此后无分配）
  return r;
}

// list 形态：`[` + 元素 repr + `]`（空表 `[]`）；str/repr 同构（元素一律 repr）
static MsObjString* listForm(MsVM* vm, const MsValue* v, int32_t depth) {
  return seqForm(vm, v, depth, "[", "]", false);
}

// tuple 形态：`(` + 元素 repr + `)`；单元素尾随逗号 `(1,)`；str/repr 同构（元素一律 repr）
static MsObjString* tupleForm(MsVM* vm, const MsValue* v, int32_t depth) {
  return seqForm(vm, v, depth, "(", ")", ((const MsObjTuple*)v->as.obj)->count == 1);
}

// 渲染期容器结构失守统一出口（T021 再入）：错误槽置（不覆盖已置）+ NULL；
// 不恢复 stackTop：错误路径整场废弃（D10 纪律）
static MsObjString* formMutatedErr(MsVM* vm) {
  if (!vm->hasError) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: container changed during formatting");
    vm->hasError = true;
  }
  return NULL;
}

// map 形态（T015，22 §4）：`{` + `k: v`（`, ` 连接）+ `}`；空表 `{}`；str/repr 同构（键值一律 repr）
// GC 纪律同 seqForm（D10）：键/值 form 逐个落 VM 栈 root（每条目 2 push）后统一拼装；
// 渲染期容器被再入变更 → RuntimeError（结构快照检测，布局无关；T021）
static MsObjString* mapForm(MsVM* vm, const MsValue* v, int32_t depth) {
  const MsObjMap* m = (const MsObjMap*)v->as.obj;
  if (depth >= MS_FORM_MAX_DEPTH) {
    return msObjStringNew(vm, "{...}", 5);  // 深嵌套/循环截断（调用方持有处已 root）
  }
  // T026：嵌套运行窗口可移动对象——键/值形态可调用户 __str__/__repr__（窗口内 GC 移动 map）：map 自身
  // 先落栈 root 槽 mSlot，每个窗口闭合处经槽重取（按参 C 指针跨窗即旧址）；v 仅入口读取一次
  if (!msVmPush(vm, *v)) {
    return NULL;  // StackOverflow 槽已置
  }
  const int32_t mSlot = vm->stackTop - 1;
  int32_t startTop = vm->stackTop;
  const MsMapSlot* slots0 = m->slots;  // 结构快照：指针变 = 再哈希（realloc）；liveCount 变 = 增删/清空
  int32_t live0 = m->liveCount;
  // 键/值槽指针不跨 form 调用持有：每次调用前实时读槽；每用户代码窗口闭合处比对快照
  for (ms_i64 cur = msObjMapFirst(m); cur >= 0; cur = msObjMapNext(m, cur)) {
    m = (const MsObjMap*)vm->stack[mSlot].as.obj;  // 每轮经 root 槽重取
    if (m->slots != slots0 || m->liveCount != live0) {  // 结构失守（布局无关，主防线）
      return formMutatedErr(vm);
    }
    if (cur >= m->cap || m->slots[cur].state != MS_MSS_ACTIVE) {  // 防御纵深：游标指向非活槽
      return formMutatedErr(vm);
    }
    MsObjString* fk = reprFormDepth(vm, msObjMapKeyAt(m, cur), depth + 1);
    if (fk == NULL || !msVmPush(vm, msValueObj(&fk->head))) {
      return NULL;  // OOM；或 push 置 StackOverflow 槽（hasError 已真）
    }
    m = (const MsObjMap*)vm->stack[mSlot].as.obj;  // 窗口后重取
    if (m->slots != slots0 || m->liveCount != live0) {  // 键 form 窗口闭合：值消费前校验
      return formMutatedErr(vm);
    }
    MsObjString* fv = reprFormDepth(vm, msObjMapValueAt(m, cur), depth + 1);
    if (fv == NULL || !msVmPush(vm, msValueObj(&fv->head))) {
      return NULL;
    }
    m = (const MsObjMap*)vm->stack[mSlot].as.obj;  // 窗口后重取
    if (m->slots != slots0 || m->liveCount != live0) {  // 值 form 窗口闭合：Next 消费前校验
      return formMutatedErr(vm);
    }
  }
  FormBuf b = {NULL, 0, 0};
  bool ok = formAppend(&b, "{", 1);
  int32_t pushed = (vm->stackTop - startTop) / 2;  // 实际产出对数（容器再入后可少于快照）
  for (int32_t i = 0; ok && i < pushed; i++) {
    const MsObjString* fk = (const MsObjString*)vm->stack[startTop + i * 2].as.obj;
    const MsObjString* fv = (const MsObjString*)vm->stack[startTop + i * 2 + 1].as.obj;
    ok = (i == 0 || formAppend(&b, ", ", 2)) && formAppend(&b, fk->bytes, (int32_t)fk->byteLen) &&
         formAppend(&b, ": ", 2) && formAppend(&b, fv->bytes, (int32_t)fv->byteLen);
  }
  ok = ok && formAppend(&b, "}", 1);
  MsObjString* r = ok ? msObjStringNew(vm, b.data, b.len) : NULL;  // 分配点：键值 form 均在栈 root
  free(b.data);
  vm->stackTop = mSlot;  // 弹自压 form 与 map root（结果已物化/失败均安全：此后无分配）
  return r;
}

// set 形态（T015，22 §4）：`{` + 元素 repr（`, ` 连接）+ `}`；空集 `set()`（`{}` 为空 map，02 §5.4）
// GC 纪律同 mapForm（D10）：元素 form 逐个落 VM 栈 root 后统一拼装；
// 渲染期容器被再入变更 → RuntimeError（结构快照检测，布局无关；T021）
static MsObjString* setForm(MsVM* vm, const MsValue* v, int32_t depth) {
  const MsObjSet* st = (const MsObjSet*)v->as.obj;
  if (depth >= MS_FORM_MAX_DEPTH) {
    return msObjStringNew(vm, "{...}", 5);  // 深嵌套/循环截断（调用方持有处已 root）
  }
  if (msObjSetCount(st) == 0) {
    return msObjStringNew(vm, "set()", 5);  // 空集（`{}` 已被空 map 占用）
  }
  // T026：嵌套运行窗口可移动对象——元素形态可调用户 __str__/__repr__（窗口内 GC 移动 set）：set 自身
  // 先落栈 root 槽 stSlot，每个窗口闭合处经槽重取（按参 C 指针跨窗即旧址）；v 仅入口读取一次
  if (!msVmPush(vm, *v)) {
    return NULL;  // StackOverflow 槽已置
  }
  const int32_t stSlot = vm->stackTop - 1;
  int32_t startTop = vm->stackTop;
  const MsMapSlot* slots0 = st->map->slots;  // 结构快照（mapForm 同款；set 内层 map）
  int32_t live0 = st->map->liveCount;
  // 元素槽指针不跨 form 调用持有：每次调用前实时读槽；每用户代码窗口闭合处比对快照
  for (ms_i64 cur = msObjMapFirst(st->map); cur >= 0; cur = msObjMapNext(st->map, cur)) {
    st = (const MsObjSet*)vm->stack[stSlot].as.obj;  // 每轮经 root 槽重取
    if (st->map->slots != slots0 || st->map->liveCount != live0) {  // 结构失守（布局无关，主防线）
      return formMutatedErr(vm);
    }
    if (cur >= st->map->cap || st->map->slots[cur].state != MS_MSS_ACTIVE) {  // 防御纵深：非活槽
      return formMutatedErr(vm);
    }
    MsObjString* f = reprFormDepth(vm, msObjMapKeyAt(st->map, cur), depth + 1);
    if (f == NULL || !msVmPush(vm, msValueObj(&f->head))) {
      return NULL;  // OOM；或 push 置 StackOverflow 槽（hasError 已真）
    }
    st = (const MsObjSet*)vm->stack[stSlot].as.obj;  // 窗口后重取
    if (st->map->slots != slots0 || st->map->liveCount != live0) {  // 元素 form 窗口闭合
      return formMutatedErr(vm);
    }
  }
  FormBuf b = {NULL, 0, 0};
  bool ok = formAppend(&b, "{", 1);
  int32_t pushed = vm->stackTop - startTop;  // 实际产出数（容器再入后可少于快照）
  for (int32_t i = 0; ok && i < pushed; i++) {
    const MsObjString* f = (const MsObjString*)vm->stack[startTop + i].as.obj;
    ok = (i == 0 || formAppend(&b, ", ", 2)) && formAppend(&b, f->bytes, (int32_t)f->byteLen);
  }
  ok = ok && formAppend(&b, "}", 1);
  MsObjString* r = ok ? msObjStringNew(vm, b.data, b.len) : NULL;  // 分配点：元素 form 均在栈 root
  free(b.data);
  vm->stackTop = stSlot;  // 弹自压 form 与 set root（结果已物化/失败均安全：此后无分配）
  return r;
}

static MsObjString* strFormDepth(MsVM* vm, const MsValue* v, int32_t depth) {
  if (v->kind == MS_VAL_OBJ) {
    if (v->as.obj->type == MS_OBJ_STRING) {
      return (MsObjString*)v->as.obj;  // string 自身（调用方持有处已 root）
    }
    if (v->as.obj->type == MS_OBJ_BIGINT) {  // T016：v 由调用方持有处 root；toString 内部末端才分配
      return msObjBigintToString(vm, (const MsObjBigInt*)v->as.obj, 10);
    }
    if (v->as.obj->type == MS_OBJ_LIST) {
      return listForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_TUPLE) {
      return tupleForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_MAP) {
      return mapForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_SET) {
      return setForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_CLASS) {  // T020：类形态 <class Name>
      const MsObjClass* c = (const MsObjClass*)v->as.obj;
      if (c->name != NULL) {  // C 直构可无名：回落兜底形态
        return classForm(vm, c);
      }
    }
    if (v->as.obj->type == MS_OBJ_MODULE) {  // T024：模块形态（09 §7）
      return moduleForm(vm, (const MsObjModule*)v->as.obj);
    }
    if (v->as.obj->type == MS_OBJ_INSTANCE) {  // T021/T023：__str__ → 异常形态 → __repr__ → 默认
      const MsObjInstance* inst = (const MsObjInstance*)v->as.obj;
      if (inst->klass != NULL && inst->klass->name != NULL) {
        return instanceStrForm(vm, inst, true, depth);
      }
    }
  }
  return fallbackForm(vm, v);
}

MsObjString* msValueStrForm(MsVM* vm, const MsValue* v) {
  return msValueStrFormDepth(vm, v, 0);
}

// 深度携带公共面（T023）：异常 msg 链递归入口（errors.c 形态消费；depth 计入 MS_FORM_MAX_DEPTH 预算）
MsObjString* msValueStrFormDepth(MsVM* vm, const MsValue* v, int32_t depth) {
  return strFormDepth(vm, v, depth);
}

static MsObjString* reprFormDepth(MsVM* vm, const MsValue* v, int32_t depth) {
  if (v->kind == MS_VAL_OBJ) {
    if (v->as.obj->type == MS_OBJ_STRING) {
      const MsObjString* s = (const MsObjString*)v->as.obj;
      FormBuf b = {NULL, 0, 0};
      bool ok = formAppend(&b, "\"", 1) && reprAppendEscaped(&b, s->bytes, (int32_t)s->byteLen) &&
                formAppend(&b, "\"", 1);
      MsObjString* r = ok ? msObjStringNew(vm, b.data, b.len) : NULL;  // s 由调用方持有处 root
      free(b.data);
      return r;
    }
    if (v->as.obj->type == MS_OBJ_BIGINT) {  // T016：v 由调用方持有处 root；toString 内部末端才分配
      return msObjBigintToString(vm, (const MsObjBigInt*)v->as.obj, 10);
    }
    if (v->as.obj->type == MS_OBJ_LIST) {
      return listForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_TUPLE) {
      return tupleForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_MAP) {
      return mapForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_SET) {
      return setForm(vm, v, depth);
    }
    if (v->as.obj->type == MS_OBJ_CLASS) {  // T020：类形态 <class Name>
      const MsObjClass* c = (const MsObjClass*)v->as.obj;
      if (c->name != NULL) {  // C 直构可无名：回落兜底形态
        return classForm(vm, c);
      }
    }
    if (v->as.obj->type == MS_OBJ_MODULE) {  // T024：模块形态（09 §7；repr 同形）
      return moduleForm(vm, (const MsObjModule*)v->as.obj);
    }
    if (v->as.obj->type == MS_OBJ_INSTANCE) {  // T021/T023：repr 侧不走 __str__（06 §5）→ 异常形态 → 默认
      const MsObjInstance* inst = (const MsObjInstance*)v->as.obj;
      if (inst->klass != NULL && inst->klass->name != NULL) {
        return instanceStrForm(vm, inst, false, depth);
      }
    }
  }
  return fallbackForm(vm, v);
}

MsObjString* msValueReprForm(MsVM* vm, const MsValue* v) {
  return msValueReprFormDepth(vm, v, 0);
}

// 深度携带公共面（T023）：同 msValueStrFormDepth（repr 侧）
MsObjString* msValueReprFormDepth(MsVM* vm, const MsValue* v, int32_t depth) {
  return reprFormDepth(vm, v, depth);
}

// 栈顶 n 个已 root 值 → list（BUILD_LIST 同款 peek 直填 + 收缩；T014 自 str_methods 抽出共用）
// 返回值在寄存器安全（收缩至调用方回压结果间无分配窗口）
// 错误路径不恢复 stackTop：hasError 置位后整场 run 经 dispatchExit 废弃值栈
MsValue msVmCollectStackToList(MsVM* vm, int32_t n) {
  MsObjList* list = msObjListNew(vm);  // 源值均已落栈 root：分配安全
  if (list == NULL) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
    vm->hasError = true;
    return msValueNil();
  }
  msVmPush(vm, msValueObj(&list->head));
  if (vm->hasError) {
    return msValueNil();  // StackOverflow 槽已置
  }
  if (!msObjListReserve(vm, list, n)) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
    vm->hasError = true;
    return msValueNil();
  }
  const MsValue* src = &vm->stack[vm->stackTop - 1 - n];
  for (int32_t i = 0; i < n; i++) {
    list->items[i] = src[i];
  }
  list->count = n;
  MsValue r = vm->stack[vm->stackTop - 1];
  vm->stackTop -= n + 1;  // 弹源值与 list
  return r;
}

// 原生函数调用公共面（list_methods/obj_iter/iter_methods/builtins 共用）：
// argv 值拷贝逐个压栈（调用窗口 GC root；首压前无分配窗口，C 局部实参安全）后调用并弹净实参；
// 错误槽已置返回 false
bool msVmCallNative(MsVM* vm, const MsValue* f, const MsValue* argv, int32_t argc, MsValue* out) {
  // T028：f 可别名值栈（调用方多传 &vm->stack[base + 1]）——入口即按值取 fn（首压前无分配窗口）：下方 ensure 可扩容
  // 搬移栈缓冲，其后再解引用 f 即悬垂。argv 按契约为 C 局部 / 堆列表元素（dunder.c 同款纪律）不别名栈，且压栈循环须
  // 先于 ensure：若先行 ensure，别名栈的 argv 在首迭代前即悬垂
  const MsValue fn = *f;
  for (int32_t i = 0; i < argc; i++) {
    if (!msVmPush(vm, argv[i])) {
      return false;  // StackOverflow 槽已置
    }
  }
  if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {
    return false;  // StackOverflowError 已 raise（错误路径不恢复 stackTop：整场 run 经 unwind 废弃）
  }
  MsValue r = fn.as.native(vm, argc, &vm->stack[vm->stackTop - argc]);
  vm->stackTop -= argc;
  if (vm->hasError) {
    return false;  // 错误槽已置（整栈由 unwind 废弃）
  }
  *out = r;
  return true;
}

MsValue msValueFromConst(MsVM* vm, const ConstEntry* e, bool* okOut) {
  *okOut = true;
  switch (e->kind) {
    case CONST_NIL:
      return msValueNil();
    case CONST_BOOL:
      return msValueBool(e->as.b);
    case CONST_INT:
      return msValueInt(e->as.i);
    case CONST_FLOAT:
      return msValueFloat(e->as.f);
    case CONST_RUNE:
      return msValueInt((ms_i64)e->as.cp);  // rune 即 int 码点（02 §1）
    case CONST_STRING:
    case CONST_RAWSTRING: {
      if (e->strVm == vm && e->strObj != NULL) {
        return msValueObj(e->strObj);  // 缓存命中（intern 产物，永久代存活）
      }
      // 解码/拷贝源均为常量池文本（非 GC 管理）：New 内 guard 收集无窗口
      MsObjString* s = NULL;
      if (e->kind == CONST_STRING) {
        s = msObjStringFromEscaped(vm, e->as.text.start, e->as.text.len);
      } else {
        s = msObjStringNew(vm, e->as.text.start, e->as.text.len);
      }
      if (s == NULL) {
        *okOut = false;
        return msValueNil();
      }
      // 消费式 intern（C1）：miss 落永久副本入表（源字节先拷缓冲，intern.c 契约）——未扎根临时串
      // 无回收窗口；hit 则 s 弃用归垃圾
      MsObjString* interned = msInternObj(vm, s);
      if (interned == NULL) {
        *okOut = false;  // OOM 槽已置（guard）或缓冲分配失败
        return msValueNil();
      }
      // 缓存写入去 const（对调用方透明的按 VM 缓存，D3：跨 VM 复跑按 strVm 失效）
      ((ConstEntry*)e)->strObj = &interned->head;
      ((ConstEntry*)e)->strVm = vm;
      return msValueObj(&interned->head);
    }
    case CONST_PROTO: {
      MsValue v = {MS_VAL_FUNCTION, {0}};
      v.as.func = e->as.proto;
      return v;
    }
    case CONST_BIGINT: {
      MsObjBigInt* b = NULL;
      if (msObjBigintParse(vm, e->as.text.start, e->as.text.len, 0, &b) != MS_BIG_OK) {
        *okOut = false;  // 字面量已过扫描器与 parser 剥缀，理论不可达；防御路径
        return msValueNil();
      }
      return msValueObj(&b->head);  // 每次 LOAD_CONST 现解析（常量池 root 化归后续任务，门 T044）
    }
    case CONST_INTERP:
      *okOut = false;  // 插值执行归 Task 11（FORMAT_STRING 消费）
      return msValueNil();
  }
  return msValueNil();
}
