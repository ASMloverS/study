// dunder 协议分派实现（T021）：面契约见 dunder.h。
// GC 纪律（设计 §3 / T021 review）：inst 与 argv 全部先压栈 root 再做任何可分配操作
// （intern miss 首次分配可触发 GC，调用方 C 局部 argv 在该窗口内不失根）；
// 调用实参自 root 槽复制入 C 数组——跨 msVmCallValue 内栈扩容搬移稳定（栈指针作 argv 即悬垂）；
// 非 moving GC 下 C 局部 MsValue 跨调用稳定，但对象存活性依赖栈 root；
// T026：移动式 minor 下 C 局部 MsValue/裸指针跨用户代码窗口即旧址——窗口后一律经 root 槽重取
#include "vm/dunder.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "gc/gc.h"
#include "obj/obj_bigint.h"
#include "obj/obj_func.h"
#include "obj/obj_string.h"
#include "vm/call.h"
#include "vm/class_ops.h"
#include "vm/errors.h"

// 错误槽快捷（不覆盖已置错误）；T023 Task 4：errMsg 先行后 raiseFromSlot 收口为真实异常
static void duErr(MsVM* vm, const char* fmt, ...) {
  if (vm->hasError) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(vm->errMsg, sizeof(vm->errMsg), fmt, ap);
  va_end(ap);
  msVmRaiseFromSlot(vm, -1);  // native 无行号语境：-1
}

bool msDunderFind(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                  MsValue* outMethod) {
  // T026 移动修正：inst 自栈 root——嵌套运行窗口（调用方可再入用户代码命中回边安全点——
  // 分配点自身恒不回收，安全线由回边回收）窗口后经槽重取（按值/按参传入的 C 指针跨窗即旧址）
  if (!msVmPush(vm, msValueObj((MsObj*)inst))) {
    return false;  // StackOverflow 槽已置（调用方按 hasError 甄别）
  }
  MsObjString* n = msInternBytes(vm, name, (int32_t)nameLen);  // 永久代：命中纯哈希无分配
  bool found = false;
  if (n == NULL) {
    duErr(vm, "RuntimeError: out of memory");
  } else {
    MsValue m;
    bool isMethod;
    // 字段/静态值命中不算 dunder（06 §5）
    found = msInstanceFindAttr((const MsObjInstance*)vm->stack[vm->stackTop - 1].as.obj, n, &m, &isMethod) &&
            isMethod && msIsCallableObj(&m);
    if (found) {
      *outMethod = m;
    }
  }
  vm->stackTop--;  // 弹 inst root
  return found;
}

MsDuStatus msDunderInvoke(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                          const MsValue* argv, int32_t argc, MsValue* out) {
  MS_ASSERT(argc >= 0 && argc <= 3);  // dunder 实参 ≤ 2（receiver + 2）；防御上限 3
  if (!msVmPush(vm, msValueObj((MsObj*)inst))) {  // inst 先落栈 root（intern/调用窗口内可达）
    return MS_DU_ERR;  // StackOverflow 槽已置
  }
  for (int32_t i = 0; i < argc; i++) {  // argv 同样先 root：intern miss 分配窗口内不失根（T021 review）
    if (!msVmPush(vm, argv[i])) {
      vm->stackTop -= i + 1;  // 弹已压 inst+argv（无分配窗口，纯弹）
      return MS_DU_ERR;
    }
  }
  MsValue m;
  if (!msDunderFind(vm, inst, name, nameLen, &m)) {
    vm->stackTop -= argc + 1;
    return vm->hasError ? MS_DU_ERR : MS_DU_MISS;  // OOM 复现为 ERR
  }
  // root 槽对 [inst, argv...] 复制入 C 数组作实参：callee 压栈可 realloc 搬移 vm->stack
  // （vm.c 扩容纪律），栈内指针作 argv 即悬垂；C 数组跨搬移稳定（call.c 只承诺压栈即 root）
  MsValue args2[4];
  for (int32_t i = 0; i <= argc; i++) {
    args2[i] = vm->stack[vm->stackTop - argc - 1 + i];
  }
  bool ok = msVmCallValue(vm, &m, args2, argc + 1, out);  // callee/argv 压栈即 root（call.c 契约）
  vm->stackTop -= argc + 1;  // 弹 root 对（结果已物化 *out / 错误槽已置）
  return ok ? MS_DU_OK : MS_DU_ERR;
}

// 算术/位 dunder 名（MsDuOp 序；03 §6 映射表）
static const char* kBinaryDunderNames[] = {"__add__", "__sub__", "__mul__", "__truediv__",
                                           "__mod__", "__pow__",  "__and__", "__or__",
                                           "__xor__", "__shl__",  "__shr__"};

MsDuStatus msDunderBinary(MsVM* vm, MsDuOp op, const MsValue* a, const MsValue* b, MsValue* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;  // 左非实例（含右实例）：无反射，调用方报 TypeError（03 §6）
  }
  const char* name = kBinaryDunderNames[op];
  return msDunderInvoke(vm, (const MsObjInstance*)a->as.obj, name, strlen(name), b, 1, out);
}

MsDuStatus msDunderUnary(MsVM* vm, bool invert, const MsValue* a, MsValue* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;
  }
  const char* name = invert ? "__invert__" : "__neg__";
  return msDunderInvoke(vm, (const MsObjInstance*)a->as.obj, name, strlen(name), NULL, 0, out);
}

bool msDunderEqual(MsVM* vm, const MsValue* a, const MsValue* b, bool* out) {
  if (msValueEqual(a, b)) {  // 纯快路径：同引用/纯域相等（引用相等实例短路——vm-ful 必真）
    *out = true;
    return true;
  }
  // T026：嵌套运行窗口可移动对象——公共面内 a/b 先落栈 root 槽再递归（深相等期间两操作数可达；
  // 调用方存储可为 C 局部/栈内指针，跨 __eq__ 窗口即旧址，不可透传）
  return msValueEqualVm(vm, a, b, out);
}

MsDuStatus msDunderOrder(MsVM* vm, MsDuCmp k, const MsValue* a, const MsValue* b, bool* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;  // 左非实例（含右实例）：数值侧永不调实例 dunder（03 §6）→ 调用方 TypeError
  }
  const MsObjInstance* ia = (const MsObjInstance*)a->as.obj;
  static const char* kOwn[] = {  // 显式有序 dunder（designated 显式关联，防错位）
      [MS_DU_CMP_LT] = "__lt__", [MS_DU_CMP_LE] = "__le__",
      [MS_DU_CMP_GT] = "__gt__", [MS_DU_CMP_GE] = "__ge__",
  };
  _Static_assert(sizeof(kOwn) / sizeof(kOwn[0]) == MS_DU_CMP_GE + 1,
                 "kOwn must cover every MsDuCmp member");
  MsValue r = msValueNil();
  MsDuStatus du = msDunderInvoke(vm, ia, kOwn[k], 6, b, 1, &r);
  if (du != MS_DU_MISS) {
    if (du == MS_DU_ERR) {
      return MS_DU_ERR;
    }
    *out = msValueIsTruthy(&r);
    return MS_DU_OK;
  }
  bool bInst = msIsInstance(b);
  switch (k) {  // 推导（06 §5）：a>b≡b<a、a>=b≡!(a<b)、a<=b≡!(b<a)；推导左须为实例（无反射）
    case MS_DU_CMP_GT:
      if (bInst) {
        du = msDunderInvoke(vm, (const MsObjInstance*)b->as.obj, "__lt__", 6, a, 1, &r);
        if (du == MS_DU_ERR) {
          return MS_DU_ERR;
        }
        if (du == MS_DU_OK) {
          *out = msValueIsTruthy(&r);
          return MS_DU_OK;
        }
      }
      break;
    case MS_DU_CMP_GE:
      du = msDunderInvoke(vm, ia, "__lt__", 6, b, 1, &r);
      if (du == MS_DU_ERR) {
        return MS_DU_ERR;
      }
      if (du == MS_DU_OK) {
        *out = !msValueIsTruthy(&r);
        return MS_DU_OK;
      }
      break;
    case MS_DU_CMP_LE:
      if (bInst) {
        du = msDunderInvoke(vm, (const MsObjInstance*)b->as.obj, "__lt__", 6, a, 1, &r);
        if (du == MS_DU_ERR) {
          return MS_DU_ERR;
        }
        if (du == MS_DU_OK) {
          *out = !msValueIsTruthy(&r);
          return MS_DU_OK;
        }
      }
      break;
    case MS_DU_CMP_LT:
      break;
  }
  return MS_DU_MISS;
}

// 实例键 hash（设计 §4）：齐备规则（06 §7：__eq__+__hash__ 同时定义）+ __hash__ 调用 + 数值塔归一（02 §7）。
// key 须已 root（调用方栈上/容器内）；true=OK；false 且 hasError=用户/类型错误；
// false 且 !hasError 且 *unhashable=true=不可哈希
static bool duHashKey(MsVM* vm, const MsValue* key, ms_u64* out, bool* unhashable) {
  *unhashable = false;
  if (!msIsInstance(key)) {
    if (msValueHash(key, out) != MS_HASH_OK) {
      *unhashable = true;
    }
    return !*unhashable;
  }
  const MsObjInstance* inst = (const MsObjInstance*)key->as.obj;
  MsValue eqm;
  MsValue hm;
  bool hasEq = msDunderFind(vm, inst, "__eq__", 6, &eqm);
  bool hasHash = hasEq ? msDunderFind(vm, inst, "__hash__", 8, &hm) : false;  // 短路省查表
  if (vm->hasError) {
    return false;  // OOM 槽已置
  }
  if (!hasEq || !hasHash) {
    *unhashable = true;  // 06 §7：齐备才可哈希
    return false;
  }
  MsValue r = msValueNil();
  // T026：key 须为 root 槽（契约）——上方查找窗口可移动其实例，经槽重取现址
  if (msDunderInvoke(vm, (const MsObjInstance*)key->as.obj, "__hash__", 8, NULL, 0, &r) != MS_DU_OK) {
    return false;  // 用户错误槽已置
  }
  if (r.kind == MS_VAL_I64) {
    *out = msHashNumericI64(r.as.i);
    return true;
  }
  if (r.kind == MS_VAL_F64) {
    *out = msHashNumericF64(r.as.f);
    return true;
  }
  if (msIsBigint(&r)) {
    *out = msHashNumericBigint((const MsObjBigInt*)r.as.obj);
    return true;
  }
  duErr(vm, "TypeError: __hash__ must return a number");
  return false;
}

MsHashStatus msDunderHash(MsVM* vm, const MsValue* v, ms_u64* out) {
  bool unhashable = false;
  if (!duHashKey(vm, v, out, &unhashable)) {
    return MS_HASH_UNHASHABLE;  // 用户错误：hasError 已置（调用方区分）
  }
  return MS_HASH_OK;
}

typedef enum { DU_MAP_GET = 0, DU_MAP_PUT, DU_MAP_REMOVE } DuMapKind;

// vm-ful 探测（设计 §3）：线性步进；实例槽键经 msDunderEqual（__hash__/__eq__ 可执行用户代码）；
// 每次用户窗口后校验快照（cap/usedCount/槽 state+hash+占据者身份），失守整体重启（不设上限，同 CPython）；
// 记录墓穴提交前复验（窗口内复用即重启）。key/value 须由调用方 root（OP peek 栈槽/natives args/
// 容器内部）——本函数不再压栈
// root 组体：基址 root 处 [map, key(, value)]（mapOpVm 压栈）——__hash__/__eq__ 用户窗口可
// 触发 GC（对象移动）或值栈扩容，窗口后一律经下标重取（C 指针旧址即悬垂；下标跨搬移稳定）
static MsMapOp mapOpRooted(MsVM* vm, int32_t root, MsValue* outOld, DuMapKind kind) {
  const bool put = kind == DU_MAP_PUT;
  ms_u64 hash = 0;
  bool unhashable = false;
  if (!duHashKey(vm, &vm->stack[root + 1], &hash, &unhashable)) {
    return MS_MAP_UNHASHABLE;  // 用户错误：hasError 已置（调用方先查）
  }
  MsObjMap* m = (MsObjMap*)vm->stack[root].as.obj;  // hash 窗口后重取（m 可被移动）
  const MsValue* key = &vm->stack[root + 1];        // 槽内指针已被 GC 槽修正
  const MsValue* value = put ? &vm->stack[root + 2] : NULL;
  for (;;) {
    if (put && !msMapEnsureRoom(vm, m)) {
      return MS_MAP_OOM;
    }
    if (m->cap == 0) {
      return MS_MAP_NOENT;
    }
    int32_t cap0 = m->cap;
    int32_t used0 = m->usedCount;
    ms_i64 mask = m->cap - 1;
    ms_i64 idx = (ms_i64)(hash & (ms_u64)mask);
    ms_i64 insert = -1;  // 首个墓穴（无墓穴则 EMPTY 落点；全表皆活 → -1 满表防御路径）
    bool insertWasTomb = false;  // insert 源自探测期记录的墓穴（跨用户窗口，提交前须复验）
    bool restart = false;
    ms_i64 hit = -1;
    for (int32_t n = 0; n < m->cap; n++) {
      const MsMapSlot* s = &m->slots[idx];
      if (s->state == MS_MSS_EMPTY) {
        if (insert < 0) {
          insert = idx;  // 无墓穴：EMPTY 落点（窗口后观察——安全，insertWasTomb 保持 false）
        }
        break;  // 探测终止
      }
      if (s->state == MS_MSS_TOMBSTONE) {
        if (insert < 0) {
          insert = idx;
          insertWasTomb = true;
        }
      } else if (s->hash == hash) {
        MsValue sk = s->key;  // 拷贝：__eq__ 内再哈希可迁/清槽载荷
        // T026：嵌套运行窗口可移动对象——sk 落栈 root：下方占据者身份复验须与 GC 槽修正同步
        //（C 副本不随移动前移 → 窗口内 GC 移动槽键后，活键被误判"占据者被换"而整体重启：
        // 用户 __hash__/__eq__ 白跑一轮，压测下每个含回边的 __eq__ 皆如此）
        if (!msVmPush(vm, sk)) {
          return MS_MAP_OOM;  // StackOverflow 槽已置（沿 OOM 通道上抛）
        }
        bool eq = false;
        if (!msDunderEqual(vm, &vm->stack[vm->stackTop - 1], key, &eq)) {
          vm->stackTop--;  // 弹 sk root（错误路径对称收口）
          return MS_MAP_UNHASHABLE;  // hasError 已置
        }
        sk = vm->stack[vm->stackTop - 1];  // 窗口后经槽重取
        vm->stackTop--;                     // 弹 sk root
        // T026 移动修正：__eq__ 用户窗口可触发 GC/栈扩容——map/key/value 经 root 槽重取
        m = (MsObjMap*)vm->stack[root].as.obj;
        key = &vm->stack[root + 1];
        if (put) {
          value = &vm->stack[root + 2];
        }
        if (m->cap != cap0 || m->usedCount != used0 || m->slots[idx].state != MS_MSS_ACTIVE ||
            m->slots[idx].hash != hash || m->slots[idx].key.kind != sk.kind ||
            (sk.kind == MS_VAL_OBJ && m->slots[idx].key.as.obj != sk.as.obj)) {
          restart = true;  // 快照失守：结构变更或占据者被换（CPython startkey 同款身份校验）
          break;
        }
        if (eq) {
          hit = idx;
          break;
        }
      }
      idx = (idx + 1) & mask;
    }
    if (restart) {
      continue;
    }
    if (hit >= 0) {
      if (kind == DU_MAP_PUT) {
        msWriteBarrier(vm, &m->head, &m->slots[hit].value,
                       *value);  // 改值不动序（22 §4）；T027 混合写屏障（执行写入）：内联改值（不经 msObjMapPut）
        return MS_MAP_OK;
      }
      if (kind == DU_MAP_GET) {
        if (outOld != NULL) {
          *outOld = m->slots[hit].value;
        }
        return MS_MAP_OK;
      }
      // DU_MAP_REMOVE：墓碑 + seq 链摘除（同 msObjMapRemove 语义）
      MsMapSlot* s = &m->slots[hit];
      MsValue oldKey = s->key;
      MsValue oldValue = s->value;
      if (outOld != NULL) {
        *outOld = oldValue;
      }
      s->state = MS_MSS_TOMBSTONE;
      if (s->seqPrev >= 0) {
        m->slots[s->seqPrev].seqNext = s->seqNext;
      } else {
        m->seqHead = s->seqNext;
      }
      if (s->seqNext >= 0) {
        m->slots[s->seqNext].seqPrev = s->seqPrev;
      } else {
        m->seqTail = s->seqPrev;
      }
      m->liveCount--;
      gcWriteBarrierRemove(vm, &oldKey);
      gcWriteBarrierRemove(vm, &oldValue);
      // 屏障槽位契约（同 msObjMapRemove）：墓碑载荷清为 nil，原位复用时屏障不读过期指针。
      // 免锁依据：载荷置 nil 在程序序上后于紧邻的删除屏障——载荷为 OBJ 时屏障取锁，必阻塞到并发扫描该对象结束；
      // 载荷非 OBJ 时 kind（4B）按位原子，撕裂组合拼不出 MS_VAL_OBJ。前提：单对象扫描在一次持锁内完成。勿删/挪屏障
      s->key = msValueNil();
      s->value = msValueNil();
      return MS_MAP_OK;
    }
    if (kind == DU_MAP_PUT) {
      if (insertWasTomb && m->slots[insert].state != MS_MSS_TOMBSTONE) {
        continue;  // 记录墓穴被 __eq__ 窗口内复用：重启探测
      }
      if (insert < 0) {
        if (!msMapRehash(vm, m, m->cap * 2)) {  // 满表防御（负载门控下不可达；纯面同款）
          return MS_MAP_OOM;
        }
        continue;  // 扩容后重探（必有 EMPTY 落点）
      }
      bool reuseTomb = m->slots[insert].state == MS_MSS_TOMBSTONE;
      MsMapSlot* s = &m->slots[insert];
      // 载荷先写后入链：扫描仅走 seq 链，不会读到未入链槽的陈旧载荷
      msWriteBarrier(vm, &m->head, &s->key,
                     *key);  // T027 混合写屏障（执行写入）：新槽键写（对象键/set 元素即键，值恒 bool）
      msWriteBarrier(vm, &m->head, &s->value, *value);  // T027 混合写屏障（执行写入）：新槽内联写入（同上）
      s->hash = hash;
      s->state = MS_MSS_ACTIVE;
      s->seqPrev = m->seqTail;
      s->seqNext = -1;
      if (m->seqTail >= 0) {
        m->slots[m->seqTail].seqNext = insert;
      } else {
        m->seqHead = insert;
      }
      m->seqTail = insert;
      m->liveCount++;
      if (!reuseTomb) {
        m->usedCount++;
      }
      return MS_MAP_OK;
    }
    return MS_MAP_NOENT;
  }
}

// T026 root 组入口：[map, key(, value)] 先落栈——__hash__/__eq__ 用户窗口可触发 GC，C 形参与
// 调用方局部皆旧址；窗口后经 root 槽重取（mapOpRooted 内完成）。outOld 写回发生在无窗口区
static MsMapOp mapOpVm(MsVM* vm, MsObjMap* m, const MsValue* key, const MsValue* value, MsValue* outOld,
                       DuMapKind kind) {
  const bool put = kind == DU_MAP_PUT;
  if (!msVmPush(vm, msValueObj(&m->head))) {
    return MS_MAP_OOM;  // StackOverflow 槽已置（沿 OOM 通道上抛）
  }
  if (!msVmPush(vm, *key)) {
    vm->stackTop--;
    return MS_MAP_OOM;
  }
  if (put && !msVmPush(vm, *value)) {
    vm->stackTop -= 2;
    return MS_MAP_OOM;
  }
  MsMapOp ret = mapOpRooted(vm, vm->stackTop - (put ? 3 : 2), outOld, kind);
  vm->stackTop -= put ? 3 : 2;  // 弹 root 组
  return ret;
}

MsMapOp msDunderMapGet(MsVM* vm, const MsObjMap* m, const MsValue* key, MsValue* outValue) {
  return mapOpVm(vm, (MsObjMap*)m, key, NULL, outValue, DU_MAP_GET);  // GET 只读，const 安全
}

MsMapOp msDunderMapPut(MsVM* vm, MsObjMap* m, const MsValue* key, const MsValue* value) {
  return mapOpVm(vm, m, key, value, NULL, DU_MAP_PUT);
}

MsMapOp msDunderMapRemove(MsVM* vm, MsObjMap* m, const MsValue* key, MsValue* outOld) {
  return mapOpVm(vm, m, key, NULL, outOld, DU_MAP_REMOVE);
}

MsMapOp msDunderSetAdd(MsVM* vm, MsObjSet* st, const MsValue* v) {
  MsValue ph = msValueBool(true);  // 值占位（obj_set.c 同款）
  return mapOpVm(vm, st->map, v, &ph, NULL, DU_MAP_PUT);
}

MsMapOp msDunderSetHas(MsVM* vm, const MsObjSet* st, const MsValue* v) {
  return mapOpVm(vm, st->map, v, NULL, NULL, DU_MAP_GET);
}

MsMapOp msDunderSetRemove(MsVM* vm, MsObjSet* st, const MsValue* v) {
  return mapOpVm(vm, st->map, v, NULL, NULL, DU_MAP_REMOVE);
}
