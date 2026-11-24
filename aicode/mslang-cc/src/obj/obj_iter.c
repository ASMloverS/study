// MsObjIter 实现（T017，22 §4）：构造族 + 统一推进 + 值→迭代器/收集公共面
// GC 纪律（D6）：本文件所有分配点的存活引用均经调用方 root（迭代器自身在栈/寄存器调用窗口）；
// 推进途中产出的中间值先压 VM 栈再进后续分配（msVmCallValue/ENUMERATE/ZIP 同 seqForm 纪律）
#include "obj/obj_iter.h"

#include <stdio.h>

#include "gc/gc.h"
#include "obj/obj_coroutine.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"
#include "obj/obj_map.h"
#include "obj/obj_set.h"
#include "obj/obj_string.h"
#include "obj/obj_tuple.h"
#include "obj/slab.h"
#include "vm/call.h"
#include "vm/dunder.h"
#include "vm/generator.h"

// 统一零态分配：MsValue 字段先置 nil（markFn 纪律，同 msObjBoundNew）
static MsObjIter* iterAlloc(MsVM* vm, ms_u8 kind) {
  MsObjIter* it = (MsObjIter*)msSlabAlloc(vm, MS_OBJ_ITERATOR, sizeof(MsObjIter));  // T022 slab 池
  if (it == NULL) {
    return NULL;
  }
  it->kind = kind;
  it->src = msValueNil();
  it->src2 = msValueNil();
  it->fn = msValueNil();
  it->cur = 0;
  it->stop = 0;
  it->step = 0;
  it->i = -1;
  it->version = 0;
  it->flags = 0;
  return it;
}

void msObjIterMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjIter* it = (MsObjIter*)obj;
  gcMarkSlot(vm, &it->src);
  gcMarkSlot(vm, &it->src2);
  gcMarkSlot(vm, &it->fn);
}

MsObjIter* msObjIterRangeNew(MsVM* vm, ms_i64 start, ms_i64 stop, ms_i64 step) {
  MsObjIter* it = iterAlloc(vm, MS_ITER_RANGE);
  if (it == NULL) {
    return NULL;
  }
  it->cur = start;
  it->stop = stop;
  it->step = step;
  return it;
}

// ---- T026 移动修正：构造族源值 root 纪律 ----
// 壳分配（slab guard）是 GC 窗口：按值/按参传入的源引用（C 副本）跨窗即旧址——直接存入壳字段，迭代器
// 自诞生起指向失效对象。源值先落栈 root，分配后经槽取现值再弹。
// vals[0..n) 落栈 root（n ≤ 2）；返回 root 组基址下标，-1 = 栈溢出（槽已置，已弹净）
static int32_t iterRoot(MsVM* vm, const MsValue* vals, int32_t n) {
  for (int32_t i = 0; i < n; i++) {
    if (!msVmPush(vm, vals[i])) {
      vm->stackTop -= i;
      return -1;
    }
  }
  return vm->stackTop - n;
}

// 单源构造公共面：vals[0] 落栈 root → 分配 kind 壳 → 写入窗口后现值
static MsObjIter* iterNewOver(MsVM* vm, ms_u8 kind, const MsValue* src) {
  const int32_t base = iterRoot(vm, src, 1);
  if (base < 0) {
    return NULL;
  }
  MsObjIter* it = iterAlloc(vm, kind);
  MsValue srcNow = vm->stack[base];
  vm->stackTop -= 1;
  if (it == NULL) {
    return NULL;
  }
  it->src = srcNow;
  return it;
}

MsObjIter* msObjIterMapNew(MsVM* vm, struct MsObjMap* m) {
  MsValue src = msValueObj(&m->head);  // m 由调用方 root
  return iterNewOver(vm, MS_ITER_MAP, &src);
}

MsObjIter* msObjIterSetNew(MsVM* vm, struct MsObjSet* st) {
  MsValue src = msValueObj(&st->head);  // st 由调用方 root
  return iterNewOver(vm, MS_ITER_SET, &src);
}

MsObjIter* msObjIterTupleNew(MsVM* vm, struct MsObjTuple* t) {
  MsValue src = msValueObj(&t->head);  // t 由调用方 root
  MsObjIter* it = iterNewOver(vm, MS_ITER_TUPLE, &src);
  if (it != NULL) {
    it->i = 0;
  }
  return it;
}

MsObjIter* msObjIterReverseNew(MsVM* vm, MsValue seq) {
  // 仅 list/string/tuple；其余返回 NULL（调用方可预验证，错误翻译自负）
  if (seq.kind != MS_VAL_OBJ) {
    return NULL;
  }
  ms_u8 t = seq.as.obj->type;
  if (t != MS_OBJ_LIST && t != MS_OBJ_STRING && t != MS_OBJ_TUPLE) {
    return NULL;
  }
  ms_i64 i = 0;
  ms_u32 version = 0;
  if (t == MS_OBJ_LIST) {  // 初值先于分配窗口取（窗口后 seq 即旧址）
    const MsObjList* list = (const MsObjList*)seq.as.obj;
    i = list->count - 1;
    version = list->version;
  } else if (t == MS_OBJ_STRING) {
    i = (ms_i64)((const MsObjString*)seq.as.obj)->charLen - 1;
  } else {
    i = (ms_i64)((const MsObjTuple*)seq.as.obj)->count - 1;
  }
  MsObjIter* it = iterNewOver(vm, MS_ITER_REVERSE, &seq);  // seq 由调用方 root
  if (it == NULL) {
    return NULL;
  }
  it->i = i;
  it->version = version;
  return it;
}

MsObjIter* msObjIterEnumerateNew(MsVM* vm, MsValue srcIter, ms_i64 start) {
  MsObjIter* it = iterNewOver(vm, MS_ITER_ENUMERATE, &srcIter);  // srcIter 由调用方 root
  if (it != NULL) {
    it->cur = start;
  }
  return it;
}

MsObjIter* msObjIterZipNew(MsVM* vm, MsValue a, MsValue b, bool strict) {
  MsValue vals[2] = {a, b};  // a/b 由调用方 root
  const int32_t base = iterRoot(vm, vals, 2);
  if (base < 0) {
    return NULL;
  }
  MsObjIter* it = iterAlloc(vm, MS_ITER_ZIP);
  a = vm->stack[base];
  b = vm->stack[base + 1];
  vm->stackTop -= 2;
  if (it == NULL) {
    return NULL;
  }
  it->src = a;
  it->src2 = b;
  it->flags = (ms_u8)(strict ? 1 : 0);
  return it;
}

// 适配器公共构造（map/filter）：vals = [srcIter, fn] → src/fn（二者由调用方 root）
static MsObjIter* iterAdaptNew(MsVM* vm, ms_u8 kind, MsValue srcIter, MsValue fn) {
  MsValue vals[2] = {srcIter, fn};
  const int32_t base = iterRoot(vm, vals, 2);
  if (base < 0) {
    return NULL;
  }
  MsObjIter* it = iterAlloc(vm, kind);
  srcIter = vm->stack[base];
  fn = vm->stack[base + 1];
  vm->stackTop -= 2;
  if (it == NULL) {
    return NULL;
  }
  it->src = srcIter;
  it->fn = fn;
  return it;
}

MsObjIter* msObjIterMapFnNew(MsVM* vm, MsValue srcIter, MsValue fn) {
  return iterAdaptNew(vm, MS_ITER_MAPFN, srcIter, fn);
}

MsObjIter* msObjIterFilterNew(MsVM* vm, MsValue srcIter, MsValue fn) {
  return iterAdaptNew(vm, MS_ITER_FILTER, srcIter, fn);
}

MsObjIter* msObjIterTakeNew(MsVM* vm, MsValue srcIter, ms_i64 n) {
  MsObjIter* it = iterNewOver(vm, MS_ITER_TAKE, &srcIter);
  if (it != NULL) {
    it->cur = n;
  }
  return it;
}

MsObjIter* msObjIterDropNew(MsVM* vm, MsValue srcIter, ms_i64 n) {
  MsObjIter* it = iterNewOver(vm, MS_ITER_DROP, &srcIter);
  if (it != NULL) {
    it->i = n;
  }
  return it;
}

// 错误置槽（不置 errLine：vm.c FOR_ITER 经 RUNTIME_ERROR 补行号，同 bridgeErr 约定）
static void iterErr(MsVM* vm, const char* msg) {
  snprintf(vm->errMsg, sizeof(vm->errMsg), "%s", msg);
  vm->hasError = true;
}

// 错误契约（非对称，调用方须知）：不可迭代 TypeError → 仅写 errMsg 不置 hasError
// （OP_GET_ITER 等调用方经 RUNTIME_ERROR 翻译并补行号）；构造 OOM → hasError 一并置（iterErr），
// 调用方见 false + hasError 直接止步。v 由调用方 root（OP_GET_ITER peek）：各构造分配窗口内源均存活
bool msIterFromValue(MsVM* vm, MsValue v, MsValue* out) {
  if (v.kind != MS_VAL_OBJ) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: '%s' is not iterable", msValueTypeName(&v));
    return false;  // errMsg 已置不置 hasError：调用方翻译
  }
  switch (v.as.obj->type) {
    case MS_OBJ_ITERATOR:
      *out = v;  // 迭代器直通
      return true;
    case MS_OBJ_COROUTINE:  // T019：生成器即迭代器（GET_ITER 返回自身，05 §4）
      *out = v;
      return true;
    case MS_OBJ_STRING: {
      MsObjStrIter* it = msObjStrIterNew(vm, (MsObjString*)v.as.obj, false);  // rune 模式
      if (it == NULL) {
        break;
      }
      *out = msValueObj(&it->head);
      return true;
    }
    case MS_OBJ_LIST: {
      MsObjListIter* it = msObjListIterNew(vm, (MsObjList*)v.as.obj);
      if (it == NULL) {
        break;
      }
      *out = msValueObj(&it->head);
      return true;
    }
    case MS_OBJ_MAP: {
      MsObjIter* it = msObjIterMapNew(vm, (MsObjMap*)v.as.obj);
      if (it == NULL) {
        break;
      }
      *out = msValueObj(&it->head);
      return true;
    }
    case MS_OBJ_SET: {
      MsObjIter* it = msObjIterSetNew(vm, (MsObjSet*)v.as.obj);
      if (it == NULL) {
        break;
      }
      *out = msValueObj(&it->head);
      return true;
    }
    case MS_OBJ_TUPLE: {
      MsObjIter* it = msObjIterTupleNew(vm, (MsObjTuple*)v.as.obj);
      if (it == NULL) {
        break;
      }
      *out = msValueObj(&it->head);
      return true;
    }
    case MS_OBJ_INSTANCE: {  // T021：__iter__（06 §5）
      MsValue r = msValueNil();
      MsDuStatus du = msDunderInvoke(vm, (const MsObjInstance*)v.as.obj, "__iter__", 8, NULL, 0, &r);
      if (du == MS_DU_ERR) {
        return false;  // 槽已置；errMsg 由调用方翻译
      }
      if (du == MS_DU_OK) {
        *out = r;  // 返回值原样为迭代器（通常 return this + __next__）
        return true;
      }
      snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: 'instance' is not iterable");
      return false;  // MISS：errMsg 已置不置 hasError（同 default 契约）
    }
    default:
      snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: '%s' is not iterable", msValueTypeName(&v));
      return false;
  }
  iterErr(vm, "RuntimeError: out of memory");
  return false;
}

// fn 参数种类校验（MAPFN/FILTER 共用）：非函数 → TypeError；失败置错误槽
static bool checkIterFn(MsVM* vm, const MsValue* fn) {
  if (fn->kind == MS_VAL_NATIVE || msIsCallableObj(fn)) {
    return true;
  }
  iterErr(vm, "TypeError: expects a function argument");
  return false;
}

// ENUMERATE 推进（msIterNext 分支体）：产出 (cur++, v) 二元组；v 先压栈 root 再进 tuple 分配
static bool advEnumerate(MsVM* vm, MsObjIter* p, MsValue* out) {
  MsValue v;
  if (!msIterNext(vm, p->src, &v)) {
    return false;  // 内层耗尽/错误直通
  }
  if (!msVmPush(vm, v)) {
    return false;  // StackOverflow 槽已置
  }
  MsObjTuple* t = msObjTupleNew(vm, 2);  // 分配点：v 已压栈 root
  if (t == NULL) {
    iterErr(vm, "RuntimeError: out of memory");
    vm->stackTop--;
    return false;
  }
  t->items[0] = msValueInt(p->cur++);
  t->items[1] = vm->stack[vm->stackTop - 1];  // 重读（值语义无碍，防御栈搬移）
  vm->stackTop--;
  *out = msValueObj(&t->head);
  return true;
}

// ZIP 推进（msIterNext 分支体）：strict 失配（单侧产出）报 ValueError；双侧同尽干净收尾；
// 非 strict 首 source 尽即止——不探 src2（CPython 语义：长侧保留余量不消费）
static bool advZip(MsVM* vm, MsObjIter* p, MsValue* out) {
  MsValue a;
  bool hasA = msIterNext(vm, p->src, &a);
  if (vm->hasError) {
    return false;
  }
  if (!hasA) {
    if ((p->flags & 1) == 0) {
      return false;  // 非 strict：src 尽即耗尽（src2 不消费，余量保留）
    }
    MsValue probe;
    bool hasB = msIterNext(vm, p->src2, &probe);  // strict：探 src2 判等长
    if (vm->hasError) {
      return false;
    }
    if (hasB) {
      iterErr(vm, "ValueError: zip() strict: iterables have unequal lengths");
      return false;
    }
    return false;  // 双侧同尽：等长干净收尾
  }
  if (!msVmPush(vm, a)) {
    return false;  // StackOverflow 槽已置
  }
  MsValue b;
  bool hasB = msIterNext(vm, p->src2, &b);
  if (vm->hasError || !hasB) {
    vm->stackTop--;
    if (vm->hasError) {
      return false;  // 内层错误直通
    }
    if ((p->flags & 1) != 0) {  // strict：src2 先尽而 src 仍有产出（a 已消费弃置，同 CPython）
      iterErr(vm, "ValueError: zip() strict: iterables have unequal lengths");
      return false;
    }
    return false;  // 耗尽
  }
  if (!msVmPush(vm, b)) {
    vm->stackTop--;
    return false;
  }
  MsObjTuple* t = msObjTupleNew(vm, 2);  // 分配点：a/b 均已压栈 root
  if (t == NULL) {
    iterErr(vm, "RuntimeError: out of memory");
    vm->stackTop -= 2;
    return false;
  }
  t->items[0] = vm->stack[vm->stackTop - 2];
  t->items[1] = vm->stack[vm->stackTop - 1];
  vm->stackTop -= 2;
  *out = msValueObj(&t->head);
  return true;
}

bool msIterNext(MsVM* vm, MsValue it, MsValue* out) {
  if (it.kind == MS_VAL_OBJ && it.as.obj->type == MS_OBJ_COROUTINE) {  // T019：生成器恢复推进
    return msVmResumeGenerator(vm, (MsObjCoroutine*)it.as.obj, out);
  }
  if (it.kind == MS_VAL_OBJ && it.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__next__ 协议（适配器源）
    MsValue r = msValueNil();
    MsDuStatus du = msDunderInvoke(vm, (const MsObjInstance*)it.as.obj, "__next__", 8, NULL, 0, &r);
    if (du == MS_DU_ERR) {
      return false;  // 槽已置（hasError 真：耗尽语义由此区分）
    }
    if (du == MS_DU_MISS) {
      iterErr(vm, "TypeError: iterator has no __next__");
      return false;
    }
    if (r.kind == MS_VAL_NIL) {
      return false;  // nil 哨兵表耗尽（无错误）
    }
    *out = r;
    return true;
  }
  MsObjIterShell* shell = (MsObjIterShell*)it.as.obj;
  switch (shell->kind) {
    case MS_ITER_STR:
      return msStrIterNext(vm, (MsObjStrIter*)shell, out);
    case MS_ITER_LIST: {
      bool modified = false;
      if (!msListIterNext((MsObjListIter*)shell, out, &modified)) {
        if (modified) {  // 22 §4：版本失配翻译（调用方协议）
          iterErr(vm, "IteratorError: list modified during iteration");
        }
        return false;
      }
      return true;
    }
    case MS_ITER_RANGE: {
      MsObjIter* p = (MsObjIter*)shell;
      ms_i64 cur = p->cur;
      ms_i64 step = p->step;
      if (!(step > 0 ? cur < p->stop : cur > p->stop)) {
        return false;  // 耗尽
      }
      *out = msValueInt(cur);
      // 推进（饱和到 stop 防 INT64 边界回绕，原 FOR_ITER inline 语义）
      if (step > 0 ? cur > INT64_MAX - step : cur < INT64_MIN - step) {
        p->cur = p->stop;
      } else {
        p->cur = cur + step;
      }
      return true;
    }
    case MS_ITER_MAP:
    case MS_ITER_SET: {  // 活插入序 seq 链游走（无版本号）：结构性修改后游标失真 → 槽态校验翻译 IteratorError
      MsObjIter* p = (MsObjIter*)shell;
      const MsObjMap* m = p->kind == MS_ITER_SET ? ((const MsObjSet*)p->src.as.obj)->map
                                                  : (const MsObjMap*)p->src.as.obj;
      // 游标硬化：上轮产出槽此后须仍 active（再哈希搬移/删除转墓碑/clear 即失配）
      if (p->i >= m->cap || (p->i >= 0 && m->slots[p->i].state != MS_MSS_ACTIVE)) {
        iterErr(vm, "IteratorError: map modified during iteration");
        return false;
      }
      ms_i64 slot = p->i < 0 ? msObjMapFirst(m) : msObjMapNext(m, p->i);
      if (slot < 0) {
        return false;  // 耗尽
      }
      if (slot >= m->cap || m->slots[slot].state != MS_MSS_ACTIVE) {  // 后继槽防御（再哈希残留游标）
        iterErr(vm, "IteratorError: map modified during iteration");
        return false;
      }
      p->i = slot;
      *out = *msObjMapKeyAt(m, slot);
      return true;
    }
    case MS_ITER_TUPLE: {
      MsObjIter* p = (MsObjIter*)shell;
      const MsObjTuple* t = (const MsObjTuple*)p->src.as.obj;
      if (p->i >= t->count) {
        return false;
      }
      *out = t->items[p->i++];
      return true;
    }
    case MS_ITER_REVERSE: {
      MsObjIter* p = (MsObjIter*)shell;
      if (p->i < 0) {
        return false;  // 越过首元素即耗尽
      }
      if (p->src.kind == MS_VAL_OBJ && p->src.as.obj->type == MS_OBJ_STRING) {
        ms_u32 cp = 0;
        // runeIndex 惰性建为分配点：src 经迭代器（调用方 root）标记存活
        if (!msObjStringRuneAt(vm, (MsObjString*)p->src.as.obj, p->i, &cp)) {
          return false;  // 防御（i 起始即 charLen-1 界内）
        }
        p->i--;
        *out = msValueInt((ms_i64)cp);
        return true;
      }
      if (p->src.kind == MS_VAL_OBJ && p->src.as.obj->type == MS_OBJ_LIST) {
        MsObjList* list = (MsObjList*)p->src.as.obj;
        if (p->version != list->version) {
          iterErr(vm, "IteratorError: list modified during iteration");
          return false;
        }
        if (!msObjListGet(list, p->i, out)) {
          return false;
        }
        p->i--;
        return true;
      }
      if (p->src.kind == MS_VAL_OBJ && p->src.as.obj->type == MS_OBJ_TUPLE) {
        const MsValue* item = msObjTupleGet((const MsObjTuple*)p->src.as.obj, p->i);
        if (item == NULL) {
          return false;  // 防御
        }
        *out = *item;
        p->i--;
        return true;
      }
      iterErr(vm, "RuntimeError: unknown iterator kind");
      return false;  // 构造器已拒其余类型：防御
    }
    case MS_ITER_ENUMERATE:
      return advEnumerate(vm, (MsObjIter*)shell, out);
    case MS_ITER_ZIP:
      return advZip(vm, (MsObjIter*)shell, out);
    case MS_ITER_MAPFN: {
      MsObjIter* p = (MsObjIter*)shell;
      if (!checkIterFn(vm, &p->fn)) {
        return false;
      }
      MsValue v;
      if (!msIterNext(vm, p->src, &v)) {
        return false;  // 内层耗尽/错误直通
      }
      // v C 局部安全：msVmCallValue 首压即 root（压前无分配窗口）；嵌套 runFrames 期间
      // 外层 dispatch 的 ip 在 C 局部（FOR_ITER 处理体内），返回后原位续行——帧/ip 不失协
      return msVmCallValue(vm, &p->fn, &v, 1, out);
    }
    case MS_ITER_FILTER: {
      MsObjIter* p = (MsObjIter*)shell;
      if (!checkIterFn(vm, &p->fn)) {
        return false;
      }
      for (;;) {
        MsValue v;
        if (!msIterNext(vm, p->src, &v)) {
          return false;  // 内层耗尽/错误直通
        }
        // T026：嵌套运行窗口可移动对象——谓词（脚本函数）运行期可命中回边 GC，v 的 C 副本跨窗即旧址；
        // 先落栈 root，调用后经槽重取（v 作实参首压即 root，调用时刻仍新鲜）
        if (!msVmPush(vm, v)) {
          return false;  // StackOverflow 槽已置
        }
        MsValue keep;
        if (!msVmCallValue(vm, &p->fn, &v, 1, &keep)) {
          return false;  // 错误路径不恢复 stackTop（整场 run 经 unwind 废弃）
        }
        v = vm->stack[vm->stackTop - 1];
        vm->stackTop--;  // 弹 v root
        if (msValueIsTruthy(&keep)) {
          *out = v;  // keep 消费后窗口内无分配：v 寄存器值安全
          return true;
        }
      }
    }
    case MS_ITER_TAKE: {
      MsObjIter* p = (MsObjIter*)shell;
      if (p->cur <= 0) {
        return false;  // 额度耗尽
      }
      if (!msIterNext(vm, p->src, out)) {
        return false;  // 内层先尽
      }
      p->cur--;
      return true;
    }
    case MS_ITER_DROP: {
      MsObjIter* p = (MsObjIter*)shell;
      if ((p->flags & 2) == 0) {  // 首次推进：跳过 i 个
        p->flags |= 2;
        while (p->i > 0) {
          MsValue skip;
          if (!msIterNext(vm, p->src, &skip)) {
            return false;
          }
          p->i--;
        }
      }
      return msIterNext(vm, p->src, out);
    }
    default:
      iterErr(vm, "RuntimeError: unknown iterator kind");
      return false;
  }
}

bool msIterCollectList(MsVM* vm, MsValue it, MsValue* out) {
  // T026：嵌套运行窗口可移动对象——推进可恢复生成器/调实例 __next__（嵌套运行命中回边即 GC）：
  // 按值传入的迭代器 C 副本轮即旧址（次轮推进读毒值即崩）。自身先落栈 root 槽，每轮经槽下标重取
  if (!msVmPush(vm, it)) {
    return false;  // StackOverflow 槽已置
  }
  const int32_t itSlot = vm->stackTop - 1;
  int32_t startTop = vm->stackTop;
  for (;;) {
    MsValue item;  // 元素逐个压栈（推进途中分配窗口内全部存活）
    if (!msIterNext(vm, vm->stack[itSlot], &item)) {
      if (vm->hasError) {
        return false;  // 错误：stackTop 不恢复（同 seqForm 纪律）
      }
      break;  // 耗尽
    }
    if (!msVmPush(vm, item)) {
      return false;  // StackOverflow 槽已置；stackTop 不恢复（同上）
    }
  }
  // 收集契约（value.c）：消费栈顶 n 个源值、返回 list（寄存器安全）；OOM/溢出置槽返回 nil
  *out = msVmCollectStackToList(vm, vm->stackTop - startTop);
  vm->stackTop--;  // 弹迭代器 root 槽（结果已物化：此后无分配）
  return !vm->hasError;
}
