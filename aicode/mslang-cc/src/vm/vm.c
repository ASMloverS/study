// VM 核心（T011，21 §6 / 20 §7）：dispatch 双路径 + 基础指令执行
// dispatch 采用 computed goto（GCC/Clang）/ switch（MSVC）双展开、单一指令处理体；
// 运行时错误经 RUNTIME_ERROR 收口为真实异常（T023：raise + unwind-resume；uncaught 落 dispatchExit）
#include "vm/vm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_stats.h"
#include "gc/gc_young.h"
#include "module/module.h"
#include "obj/obj_bigint.h"
#include "obj/obj_class.h"
#include "obj/obj_coroutine.h"
#include "obj/obj_func.h"
#include "obj/obj_iter.h"
#include "obj/obj_list.h"
#include "obj/obj_map.h"
#include "obj/obj_set.h"
#include "obj/obj_string.h"
#include "obj/obj_tuple.h"
#include "obj/shape.h"
#include "plat/plat_math.h"
#include "sched/future.h"
#include "sched/sched.h"
#include "sched/stack.h"
#include "vm/call.h"
#include "vm/class_ops.h"
#include "vm/dunder.h"
#include "vm/errors.h"
#include "vm/generator.h"
#include "vm/ic.h"
#include "vm/spawn.h"

#define MS_SAFEPOINT_BUDGET 1000  // CHECK_SAFEPOINT 预算（Debug MSVC ≈ 1ms 量级；耗尽时求值一次让出 / 取消判定，T029）

// bound 方法 children 标记（T013 D5 / T020 泛化）：receiver + 方法值（native 对象或函数/闭包）
static void boundMark(MsVM* vm, MsObj* obj) {
  MsObjBoundMethod* b = (MsObjBoundMethod*)obj;
  gcMarkSlot(vm, &b->receiver);
  gcMarkSlot(vm, &b->method);  // T020：方法值（native 对象或函数/闭包）
}

// 迭代器 children 标记（T013 D8 / T014 / T017 泛化）：共享 MS_OBJ_ITERATOR tag，按首载荷 kind 分派；
// str/list 壳走各自源指针，其余种类统一 MsObjIter（src/src2/fn）
static void iterMark(MsVM* vm, MsObj* obj) {
  ms_u8 kind = ((MsObjIterShell*)obj)->kind;
  if (kind == MS_ITER_LIST) {
    gcMarkObjField(vm, &((MsObjListIter*)obj)->list);
    return;
  }
  if (kind == MS_ITER_STR) {
    gcMarkObjField(vm, &((MsObjStrIter*)obj)->str);
    return;
  }
  msObjIterMarkChildren(vm, obj);
}

// 方法查找公共面（T013 string / T014 list / T015 map,set,tuple / T017 iterator）：命中 0；未命中 -1
static int methodRefLookup(const MsValue* recv, const char* name, int32_t len, MsMethodRef* out) {
  if (msIsString(recv)) {
    return msStringMethodLookup(name, len, out) ? 0 : -1;
  }
  if (recv->kind == MS_VAL_OBJ && recv->as.obj->type == MS_OBJ_LIST) {
    return msListMethodLookup(name, len, out) ? 0 : -1;
  }
  if (msIsMap(recv)) {
    return msMapMethodLookup(name, len, out) ? 0 : -1;
  }
  if (msIsSet(recv)) {
    return msSetMethodLookup(name, len, out) ? 0 : -1;
  }
  if (msIsTuple(recv)) {
    return msTupleMethodLookup(name, len, out) ? 0 : -1;
  }
  if (msIsIterator(recv)) {
    return msIterMethodLookup(name, len, out) ? 0 : -1;
  }
  if (recv->kind == MS_VAL_OBJ && recv->as.obj->type == MS_OBJ_WEAKREF) {  // T027：WeakRef.get()
    return msWeakrefMethodLookup(name, len, out) ? 0 : -1;
  }
  if (recv->kind == MS_VAL_I64 || msIsBigint(recv)) {
    return msNumMethodLookup(name, len, out) ? 0 : -1;
  }
  return -1;
}

void msVmInit(MsVM* vm) {
  vm->stack = NULL;
  vm->stackTop = vm->stackCap = 0;
  vm->frames = NULL;
  vm->frameCount = vm->frameCap = 0;
  vm->callDepth = 0;
  vm->globals = NULL;  // 全局表 msVmRun 首入分配（T015 map 承载；保持 init 后零堆基线）
  vm->modules = NULL;  // T024：模块注册表（下方 msModuleRegistryInit 分配）
  vm->entryFile = NULL;  // T024：入口绝对路径 msVmRun 首入登记
  vm->icReg = NULL;  // T022：IC 注册表首块惰性分配（ic.c）
  vm->heap = malloc(sizeof(GcHeap));
  MS_ASSERT(vm->heap != NULL);
  gcHeapInit(vm->heap);
  gcSetMarkFn(MS_OBJ_LIST, msObjListMarkChildren);  // D6：children 标记统一注册（进程级表，幂等）
  gcSetFreeFn(MS_OBJ_LIST, msObjListFreeData);  // items 数组随对象释放（sweep/heapFree 前回调）
  gcSetMarkFn(MS_OBJ_TUPLE, msObjTupleMarkChildren);  // T015：FAM 元素（单块分配无 freeFn）
  gcSetMarkFn(MS_OBJ_MAP, msObjMapMarkChildren);  // T015：entry 键值（seq 链遍历）
  gcSetFreeFn(MS_OBJ_MAP, msObjMapFreeData);  // slots 数组随对象释放
  gcSetMarkFn(MS_OBJ_SET, msObjSetMarkChildren);  // T015：内层 map（无独立数据，freeFn 不需）
  gcSetMarkFn(MS_OBJ_BOUND_METHOD, boundMark);  // D5：bound 持 receiver + 方法值（T020 泛化）
  gcSetMarkFn(MS_OBJ_CLASS, msObjClassMarkChildren);  // T020：类 name/bases/mro/方法与静态表/字段默认
  gcSetMarkFn(MS_OBJ_INSTANCE, msObjInstanceMarkChildren);  // T020：实例 klass + 字段表
  gcSetMarkFn(MS_OBJ_SHAPE, msShapeMarkChildren);  // T022：Shape parent/字段表/迁移表
  gcSetMarkFn(MS_OBJ_ITERATOR, iterMark);  // D8/T014：迭代器持 str/list（kind 分派，T017 泛化）
  gcSetMarkFn(MS_OBJ_FUNCTION, msObjFunctionMarkChildren);  // T018：默认参值
  gcSetMarkFn(MS_OBJ_CLOSURE, msObjClosureMarkChildren);  // T018：fn + upvalue 数组
  gcSetMarkFn(MS_OBJ_UPVALUE, msObjUpvalueMarkChildren);  // T018：开放栈槽/闭合值
  gcSetMarkFn(MS_OBJ_COROUTINE, msObjCoroutineMarkChildren);  // T019：闭包/挂起栈/重联表 upvalue
  gcSetFreeFn(MS_OBJ_COROUTINE, msObjCoroutineFreeData);      // stack 与 links 数组随对象释放
  msFutureInit();  // T029：Future 对象 mark / free（进程级表，幂等）
  gcSetMarkFn(MS_OBJ_MODULE, msObjModuleMarkChildren);  // T024：name/file/ns（对象本体永久代 + 注册表 root）
  msModuleRegistryInit(vm);  // T024：注册表（calloc；零 GC 基线不受扰）
  vm->openUpvalues = NULL;  // 开放链空（捕获归 Task 4）
  vm->intern = malloc(sizeof(MsInternTable));
  MS_ASSERT(vm->intern != NULL);
  msInternInit(vm->intern);
  vm->out = stdout;
  vm->trace = NULL;
  vm->onUncaught = NULL;  // T029：后台 G uncaught 缺省打印到 stderr（宿主可注册钩子）
  vm->hostUd = NULL;
  for (int i = 0; i < (int)(sizeof(vm->excClasses) / sizeof(vm->excClasses[0])); i++) {
    vm->excClasses[i] = NULL;  // T023：异常类缓存惰性填充（exceptions_data.c msExceptionsEnsure）
  }
  vm->curExc = msValueNil();  // T023：无进行中异常
  vm->tryStack = NULL;  // T023：try 记录栈（PUSH_TRY 首入分配）
  vm->tryCount = vm->tryCap = 0;
  vm->hasError = false;
  vm->errMsg[0] = '\0';
  vm->errLine = -1;
  vm->safepointBudget = MS_SAFEPOINT_BUDGET;
  msSchedInit(vm);  // T028：调度器 + 主 G（须在 heap/intern/错误槽初始化之后）
#ifdef MS_VM_STATS
  vm->stats.instrs = 0;
  vm->stats.icHit = 0;
  vm->stats.icMiss = 0;
  vm->stats.icMega = 0;
  vm->stats.cacheHit = 0;
  vm->stats.cacheMiss = 0;
  const char* statsEnv = getenv("MS_VM_STATS");
  vm->statsEnabled = statsEnv != NULL && statsEnv[0] != '\0';
#endif
}

void msVmFree(MsVM* vm) {
#ifdef MS_VM_STATS
  if (vm->statsEnabled) {  // 20 §6 先行：指令计数 + IC 命中率（GC/调度器指标归后续任务）
    fprintf(stderr, "vm: instrs=%llu\n", (unsigned long long)vm->stats.instrs);
    fprintf(stderr, "ic: hits=%llu misses=%llu mega=%llu\n",
            (unsigned long long)vm->stats.icHit, (unsigned long long)vm->stats.icMiss,
            (unsigned long long)vm->stats.icMega);
    fprintf(stderr, "vm: cache hit=%llu miss=%llu\n", (unsigned long long)vm->stats.cacheHit,
            (unsigned long long)vm->stats.cacheMiss);
    char schedLine[192];  // T029：goroutineStats（各状态计数 / runq 深度 / 窃取 / 时间片）；调度器此时尚在
    msSchedStatsLine(vm->sched, schedLine, sizeof(schedLine));
    fprintf(stderr, "%s\n", schedLine);
    if (vm->heap != NULL) {  // T022：slab 池三计数（22 §9；零态 VM 无 heap；先于 gcHeapFree 读取）
      // malloc= 标签沿用：口径=池空新块（T026 起为 arena bump 新 chunk），打印名不变保金样兼容
      static const char* kSlabNames[MS_SLAB_COUNT] = {"upvalue", "bound", "iter", "striter", "listiter", "weakref"};
      for (int p = 0; p < MS_SLAB_COUNT; p++) {
        fprintf(stderr, "slab: %s hit=%llu malloc=%llu recycle=%llu\n", kSlabNames[p],
                (unsigned long long)vm->heap->slabHit[p], (unsigned long long)vm->heap->slabMalloc[p],
                (unsigned long long)vm->heap->slabRecycle[p]);
      }
      // T026 GC 统计（23-gc §3/§9；29 §4 口径；先于 gcHeapFree 读取）
      fprintf(stderr, "gc: minor=%llu promoted=%llu major=%llu\n",
              (unsigned long long)vm->heap->minorCount, (unsigned long long)vm->heap->promotedBytes,
              (unsigned long long)vm->heap->majorCount);
      fprintf(stderr, "gc: minor p50=%lluus p99=%lluus\n",
              (unsigned long long)gcMinorPercentile(vm->heap, 0.5),
              (unsigned long long)gcMinorPercentile(vm->heap, 0.99));
      fprintf(stderr, "gc: major total=%lluus\n", (unsigned long long)(vm->heap->majorNs / 1000u));
      // T027 major 统计（29 §4：STW 两段分位；assist / 清扫 / 存活）
      fprintf(stderr, "gc: major=%llu stw1 p50=%lluus p99=%lluus stw2 p50=%lluus p99=%lluus\n",
              (unsigned long long)vm->heap->majorCount, (unsigned long long)gcStwPercentile(vm->heap, 1, 0.5),
              (unsigned long long)gcStwPercentile(vm->heap, 1, 0.99),
              (unsigned long long)gcStwPercentile(vm->heap, 2, 0.5),
              (unsigned long long)gcStwPercentile(vm->heap, 2, 0.99));
      fprintf(stderr, "gc: major assist=%llu sweep=%lluus live=%llu\n", (unsigned long long)vm->heap->assistCount,
              (unsigned long long)(vm->heap->sweepNs / 1000u), (unsigned long long)vm->heap->majorLiveBytes);
    }
  }
#endif
  msIcRegistryFree(vm);  // T022：IC 块与注册表（先于堆释放：不再有标记面）
  if (vm->heap != NULL) {
    gcHeapFree(vm->heap);
    free(vm->heap);
    vm->heap = NULL;
  }
  if (vm->intern != NULL) {  // 槽位数组释放；intern 对象已随上句 gcHeapFree 归堆释放
    msInternFree(vm->intern);
    free(vm->intern);
    vm->intern = NULL;
  }
  msSchedFree(vm);  // T028：活寄存器写回主 G 后释放全部 G 的缓冲（值栈/帧/try 栈）与调度器
  free(vm->entryFile);  // T024：入口绝对路径（纯 C 缓冲）
  msModuleRegistryFree(vm);  // T024：模块源/chunk/键（此后无 GC 触发——ic.h 契约）
  // globals map 归堆所有：随上方 gcHeapFree 释放（T015）
  memset(vm, 0, sizeof(*vm));  // 零态收尾：不重建堆（避免每周期泄漏一个 GcHeap）；复用需再 msVmInit
}

bool msVmPush(MsVM* vm, MsValue v) {
  // T028：字节预算 + ×2 迁移（开放 upvalue 重定基在 stack.c）。超预算时应急余量已保证落槽容量——先落槽后 raise：
  // 值在 raise 的分配窗口（异常实例 / trace 串）居栈 root 面而非仅存 C 局部；忽略返回值的调用方续跑至指令边界
  // （PRE_DISPATCH 统一 unwind）期间栈形平衡。检查返回值的调用方不受影响（其 unwind 截断 stackTop）
  const bool ok = msGStackMakeRoom(vm, 1);
  vm->stack[vm->stackTop++] = v;
  return ok || msGStackRaiseOverflow(vm);  // false = StackOverflowError 已 raise（调用方按错误槽处理）
}

static MsValue pop(MsVM* vm) {
  MS_ASSERT(vm->stackTop > 0);  // 编译器生成的代码维持栈平衡
  return vm->stack[--vm->stackTop];
}

// 全局名 → intern 键（T015）：miss 建 PERMANENT 串——跨 GC 存活（未定义名探测的无害残留），
// 临时串入表前无分配窗口（intern.c 消费式契约）；NULL = OOM，调用方翻译 RuntimeError
static MsObjString* globalKey(MsVM* vm, const char* name, int32_t len) {
  return msInternBytes(vm, name, len);
}

// ---- 数值塔（T016，02 §3）：int/int 快路径（plat_math 溢出三件套）+ bigint 域 + float 域 ----

static bool intPow(ms_i64 base, ms_i64 e, ms_i64* r) {
  if (base >= -1 && base <= 1) {  // |base| ≤ 1：任意非负 e 结果在 {-1,0,1}
    *r = base == -1 ? (e % 2 == 0 ? 1 : -1) : base;
    return true;
  }
  if (e >= 64) {  // |base| ≥ 2 且 e ≥ 64 必溢出
    return false;
  }
  ms_i64 acc = 1;
  for (ms_i64 i = 0; i < e; i++) {
    if (msMulOverflowI64(acc, base, &acc)) {
      return false;
    }
  }
  *r = acc;
  return true;
}

typedef enum BinArith {
  BA_ADD,
  BA_SUB,
  BA_MUL,
  BA_DIV,
  BA_MOD,
  BA_POW,
  BA_BIT_AND,
  BA_BIT_OR,
  BA_BIT_XOR,
  BA_SHL,
  BA_SHR,
} BinArith;

static const char* kBinArithNames[] = {"+", "-", "*", "/", "%", "**", "&", "|", "^", "<<", ">>"};

// T021：BinArith → dunder 算符（designated 显式关联；长度断言防中部插项静默错位）
static const MsDuOp kBinArithToDu[] = {
    [BA_ADD] = MS_DU_OP_ADD,   [BA_SUB] = MS_DU_OP_SUB,     [BA_MUL] = MS_DU_OP_MUL,
    [BA_DIV] = MS_DU_OP_DIV,   [BA_MOD] = MS_DU_OP_MOD,     [BA_POW] = MS_DU_OP_POW,
    [BA_BIT_AND] = MS_DU_OP_BIT_AND, [BA_BIT_OR] = MS_DU_OP_BIT_OR,
    [BA_BIT_XOR] = MS_DU_OP_BIT_XOR, [BA_SHL] = MS_DU_OP_SHL, [BA_SHR] = MS_DU_OP_SHR,
};
_Static_assert(sizeof(kBinArithToDu) / sizeof(kBinArithToDu[0]) == BA_SHR + 1,
               "kBinArithToDu must cover every BinArith member");

static bool isNumVal(const MsValue* v) {  // 数值域（02 §3.4）：int/float/bigint（bool 排除）
  if (v->kind == MS_VAL_I64 || v->kind == MS_VAL_F64) {
    return true;
  }
  return msIsBigint(v);
}

static double numToF64(const MsValue* v) {
  return v->kind == MS_VAL_I64 ? (double)v->as.i
                               : (v->kind == MS_VAL_F64 ? v->as.f
                                                        : msObjBigintToF64((const MsObjBigInt*)v->as.obj));
}

// bigErr → 错误槽（已置槽错误如 StackOverflow 不覆盖）
static bool bigErrSet(MsVM* vm, MsBigErr e) {
  if (vm->hasError) {
    return false;
  }
  switch (e) {
    case MS_BIG_OOM:
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
      break;
    case MS_BIG_PARSE:
      snprintf(vm->errMsg, sizeof(vm->errMsg), "ValueError: invalid bigint literal");
      break;
    case MS_BIG_DIVZERO:
      snprintf(vm->errMsg, sizeof(vm->errMsg), "ArithmeticError: division by zero");
      break;
    case MS_BIG_RANGE:
      snprintf(vm->errMsg, sizeof(vm->errMsg), "OverflowError: bigint result too large");
      break;
    case MS_BIG_OK:
      break;
  }
  return false;
}

// int⊗bigint / bigint⊗{int,bigint} 全域（02 §3.4 表）。操作数为 C 局部（弹栈）：
// obj_bigint 层约定分配窗口后不再读输入 limbs → 安全（21 §3.2，同 string concat 契约）
static bool bigArith(MsVM* vm, BinArith k, MsValue a, MsValue b, MsValue* out) {
  MsBigView va, vb;
  uint32_t ba[2], bb[2];
  if (a.kind == MS_VAL_I64) {
    msBigViewI64(&va, ba, a.as.i);
  } else {
    msBigViewOf(&va, (const MsObjBigInt*)a.as.obj);
  }
  if (b.kind == MS_VAL_I64) {
    msBigViewI64(&vb, bb, b.as.i);
  } else {
    msBigViewOf(&vb, (const MsObjBigInt*)b.as.obj);
  }
  MsObjBigInt* r = NULL;
  MsBigErr e = MS_BIG_OK;
  if ((k == BA_DIV || k == BA_MOD) && vb.len == 0) {
    snprintf(vm->errMsg, sizeof(vm->errMsg),
             k == BA_DIV ? "ArithmeticError: division by zero" : "ArithmeticError: modulo by zero");
    return false;
  }
  switch (k) {
    case BA_ADD:
      e = msBigAdd(vm, &va, &vb, &r);
      break;
    case BA_SUB:
      e = msBigSub(vm, &va, &vb, &r);
      break;
    case BA_MUL:
      e = msBigMul(vm, &va, &vb, &r);
      break;
    case BA_DIV:
      e = msBigDiv(vm, &va, &vb, &r);
      break;
    case BA_MOD:
      e = msBigMod(vm, &va, &vb, &r);
      break;
    case BA_POW: {
      ms_i64 ev = 0;
      if (b.kind != MS_VAL_I64) {  // bigint 指数：可容 i64 且非负才可用
        if (!msObjBigintFitsI64((const MsObjBigInt*)b.as.obj, &ev) || ev < 0) {
          snprintf(vm->errMsg, sizeof(vm->errMsg), "ValueError: pow exponent must be a non-negative int");
          return false;
        }
        e = msBigPow(vm, &va, ev, &r);
        break;
      }
      if (b.as.i < 0) {  // 负指数浮点幂（与 int 路径一致，02 §3）
        *out = msValueFloat(pow(numToF64(&a), (double)b.as.i));
        return true;
      }
      e = msBigPow(vm, &va, b.as.i, &r);
      break;
    }
    case BA_BIT_AND:
      e = msBigBitOp(vm, MS_BIG_BIT_AND, &va, &vb, &r);
      break;
    case BA_BIT_OR:
      e = msBigBitOp(vm, MS_BIG_BIT_OR, &va, &vb, &r);
      break;
    case BA_BIT_XOR:
      e = msBigBitOp(vm, MS_BIG_BIT_XOR, &va, &vb, &r);
      break;
    case BA_SHL:
    case BA_SHR: {
      if (b.kind != MS_VAL_I64) {
        snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: shift count must be int");
        return false;
      }
      if (b.as.i < 0) {
        snprintf(vm->errMsg, sizeof(vm->errMsg), "ValueError: negative shift count");
        return false;
      }
      e = k == BA_SHL ? msBigShl(vm, &va, b.as.i, &r) : msBigShr(vm, &va, b.as.i, &r);
      break;
    }
  }
  if (e != MS_BIG_OK) {
    return bigErrSet(vm, e);
  }
  *out = msValueObj(&r->head);
  return true;
}

// 二元算术（T016 数值塔，02 §3.4）：int/int 快路径 + bigint 域 + float 域；失败 → false + errMsg
static bool arithBinary(MsVM* vm, BinArith k, MsValue a, MsValue b, MsValue* out) {
  bool aNum = isNumVal(&a);
  bool bNum = isNumVal(&b);
  if (aNum && bNum && a.kind == MS_VAL_I64 && b.kind == MS_VAL_I64) {  // int/int 快路径
    ms_i64 r = 0;
    switch (k) {
      case BA_ADD:
        if (msAddOverflowI64(a.as.i, b.as.i, &r)) {
          return bigArith(vm, k, a, b, out);  // 溢出升 bigint（02 §3.1）
        }
        break;
      case BA_SUB:
        if (msSubOverflowI64(a.as.i, b.as.i, &r)) {
          return bigArith(vm, k, a, b, out);
        }
        break;
      case BA_MUL:
        if (msMulOverflowI64(a.as.i, b.as.i, &r)) {
          return bigArith(vm, k, a, b, out);
        }
        break;
      case BA_DIV:
        if (b.as.i == 0) goto divZero;
        if (a.as.i == INT64_MIN && b.as.i == -1) {
          return bigArith(vm, k, a, b, out);  // 2^63 超 int64 → bigint
        }
        r = a.as.i / b.as.i;  // C 截断除法 == Go 语义（-7/2 == -3）
        break;
      case BA_MOD:
        if (b.as.i == 0) goto modZero;
        r = b.as.i == -1 ? 0 : a.as.i % b.as.i;  // INT64_MIN % -1 == 0（避免 UB）
        break;
      case BA_POW:
        if (b.as.i < 0) {  // 负指数转浮点幂（Python 语义）
          *out = msValueFloat(pow((double)a.as.i, (double)b.as.i));
          return true;
        }
        if (!intPow(a.as.i, b.as.i, &r)) {
          return bigArith(vm, k, a, b, out);  // 溢出升 bigint
        }
        break;
      case BA_SHL:
        if (b.as.i < 0) goto negShift;
        if (b.as.i >= 64) {
          return bigArith(vm, k, a, b, out);  // 超宽移位精确升 bigint（T016，替代 Go-0）
        }
        r = (ms_i64)((ms_u64)a.as.i << b.as.i);  // 无符号左移良定义；溢出检测用回移比对
        if ((r >> b.as.i) != a.as.i) {
          return bigArith(vm, k, a, b, out);  // 结果超 i64 → 精确升 bigint（与 binder 折叠/数值塔一致）
        }
        break;
      case BA_SHR:
        if (b.as.i < 0) goto negShift;
        r = b.as.i >= 64 ? (a.as.i < 0 ? -1 : 0) : a.as.i >> b.as.i;  // 算术右移 = floor
        break;
      case BA_BIT_AND:
        r = a.as.i & b.as.i;
        break;
      case BA_BIT_OR:
        r = a.as.i | b.as.i;
        break;
      case BA_BIT_XOR:
        r = a.as.i ^ b.as.i;
        break;
    }
    *out = msValueInt(r);
    return true;
  }
  if (aNum && bNum) {
    if (a.kind != MS_VAL_F64 && b.kind != MS_VAL_F64) {
      return bigArith(vm, k, a, b, out);  // bigint 域（02 §3.4 表）
    }
    if (k >= BA_BIT_AND) {  // 位运算拒绝 float（02 §3.1）
      snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: bit operation '%s' requires int or bigint operands",
               kBinArithNames[k]);
      return false;
    }
    double da = numToF64(&a);  // 含 float：升 double（bigint 转 double 允许精度损失，02 §3.3）
    double db = numToF64(&b);
    switch (k) {
      case BA_ADD:
        *out = msValueFloat(da + db);
        return true;
      case BA_SUB:
        *out = msValueFloat(da - db);
        return true;
      case BA_MUL:
        *out = msValueFloat(da * db);
        return true;
      case BA_DIV:
        if (db == 0.0) goto divZero;
        *out = msValueFloat(da / db);  // float 真除
        return true;
      case BA_MOD:
        if (db == 0.0) goto modZero;
        *out = msValueFloat(fmod(da, db));  // 符号随被除数 == C fmod
        return true;
      case BA_POW:
        *out = msValueFloat(pow(da, db));
        return true;
      default:
        break;  // 位运算已在上方拒绝（防御）
    }
    snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: unreachable float arith path");
    return false;
  }
  if (k == BA_ADD && a.kind == MS_VAL_OBJ && b.kind == MS_VAL_OBJ &&
      a.as.obj->type == MS_OBJ_STRING && b.as.obj->type == MS_OBJ_STRING) {
    const MsObjString* sa = (const MsObjString*)a.as.obj;
    const MsObjString* sb = (const MsObjString*)b.as.obj;
    MsObjString* r = msObjStringConcat(vm, sa, sb->bytes, (int32_t)sb->byteLen);
    if (r == NULL) {
      snprintf(vm->errMsg, sizeof(vm->errMsg), "OverflowError: string concatenation result too large");
      return false;
    }
    *out = msValueObj((MsObj*)r);
    return true;
  }
  if (k == BA_MUL && a.kind == MS_VAL_OBJ && a.as.obj->type == MS_OBJ_STRING &&
      b.kind == MS_VAL_I64) {
    MsObjString* s = msObjStringRepeat(vm, (const MsObjString*)a.as.obj, b.as.i);
    if (s != NULL) {
      *out = msValueObj((MsObj*)s);
      return true;
    }
    snprintf(vm->errMsg, sizeof(vm->errMsg), "OverflowError: string repetition result too large");
    return false;
  }
  if (a.kind == MS_VAL_OBJ && a.as.obj->type == MS_OBJ_INSTANCE) {  // T021 慢路径：左实例 dunder
    MsValue r;
    MsDuStatus du = msDunderBinary(vm, kBinArithToDu[k], &a, &b, &r);
    if (du == MS_DU_OK) {
      *out = r;
      return true;
    }
    if (du == MS_DU_ERR) {
      return false;  // 槽已置
    }
    // MISS：左实例无该 dunder → 落入下方通用 TypeError（措辞含 instance）
  }
  snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: unsupported operand types for '%s': '%s' and '%s'",
           kBinArithNames[k], msValueTypeName(&a), msValueTypeName(&b));
  return false;
divZero:
  snprintf(vm->errMsg, sizeof(vm->errMsg), "ArithmeticError: division by zero");
  return false;
modZero:
  snprintf(vm->errMsg, sizeof(vm->errMsg), "ArithmeticError: modulo by zero");
  return false;
negShift:
  snprintf(vm->errMsg, sizeof(vm->errMsg), "ValueError: negative shift count");
  return false;
}

// 通用 '+' 语义（数值塔 + string/list 拼接；sum 等 Tier0 内置共用）
// list+list：OP_BINARY_ADD 为 peek 栈 root 专用路径，此处为 C 实参形态——先双压栈 root 再进
// concat 分配窗口（msObjListConcat 先 New 后 memcpy 源元素，非"先拷源后分配"安全序，与 string
// concat 契约相反，见 obj_list.c）；失败仅写 errMsg 不置 hasError（同 arithBinary 契约，
// OP_BINARY_*/nativeSum 等调用方翻译置位；StackOverflow 例外：msVmPush 已置）
bool msValueAdd(MsVM* vm, const MsValue* a, const MsValue* b, MsValue* out) {
  if (a->kind == MS_VAL_OBJ && b->kind == MS_VAL_OBJ && a->as.obj->type == MS_OBJ_LIST &&
      b->as.obj->type == MS_OBJ_LIST) {
    if (!msVmPush(vm, *a) || !msVmPush(vm, *b)) {
      return false;  // StackOverflow 槽已置；栈由 unwind 废弃（不恢复 stackTop）
    }
    MsObjList* r = msObjListConcat(vm, (const MsObjList*)vm->stack[vm->stackTop - 2].as.obj,
                                   (const MsObjList*)vm->stack[vm->stackTop - 1].as.obj);
    vm->stackTop -= 2;  // 弹两操作数（干净恢复：成败均不再触分配；结果寄存器值安全）
    if (r == NULL) {
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
      return false;
    }
    *out = msValueObj(&r->head);
    return true;
  }
  return arithBinary(vm, BA_ADD, *a, *b, out);
}

// ---- dispatch 双路径框架（20 §7：GCC/Clang computed goto；MSVC switch） ----
// 单一指令处理体：OPCODE(op) 起标签/case，NEXT() 取下一条；PRE_DISPATCH 含错误检查与 trace

#define GLUE(a, b) a##b
#define LBL(op) GLUE(L_, op)

void msVmRun(MsVM* vm, const Chunk* chunk) {
  if (vm->hasError) {
    return;
  }
  bool freshGlobals = vm->globals == NULL;  // T024：入口 __name__/__file__ 仅首建命名空间时定义（复跑不重置）
  if (freshGlobals) {  // 全局表首入落堆（T015）：值栈此时为空，分配窗口无未根对象
    // T026 perm 路由：chunk->ns 与 IC GLOBAL gslot 为未经追踪的裸指针（chunk 属编译器内存）——
    // 全局表须永不变址（同模块 ns map 先例）；值写入经 msObjMapPut 屏障标卡，minor 扫描覆盖
    vm->globals = msObjMapNewPerm(vm);
    if (vm->globals == NULL) {
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
      vm->errLine = -1;
      vm->hasError = true;
      return;
    }
  }
  chunkBindNs(chunk, vm->globals);  // T024：入口 chunk 归属入口命名空间（set-once）
  if (freshGlobals && chunk->file != NULL) {
    // 09 §8：入口 __name__ = "__main__"、__file__ = 入口书写路径（被导入模块在加载器内另置其名）
    msModuleSetEntryFile(vm, chunk->file);  // 第 2 级解析根（内部绝对化；纯 C 缓冲，失败容忍降级）
    MsObjString* kName = msInternBytes(vm, "__name__", 8);
    MsObjString* vMain = msInternBytes(vm, "__main__", 8);
    MsObjString* kFile = msInternBytes(vm, "__file__", 8);
    // GC 纪律：vFile 为非 intern 新串，put 再哈希窗口内须在栈 root（intern 键/值属永久代免 root）
    bool ok = kName != NULL && vMain != NULL && kFile != NULL && msVmPush(vm, msValueNil());  // 占位槽
    MsObjString* vFile = ok ? msObjStringNew(vm, chunk->file, chunk->fileLen) : NULL;
    if (vFile != NULL) {
      vm->stack[vm->stackTop - 1] = msValueObj(&vFile->head);  // 占位槽即刻回填（root）
    } else {
      ok = false;
    }
    if (ok) {
      MsValue kv = msValueObj(&kName->head);
      MsValue vv = msValueObj(&vMain->head);
      ok = msObjMapPut(vm, vm->globals, &kv, &vv) != MS_MAP_OOM;
      kv = msValueObj(&kFile->head);
      ok = ok && msObjMapPut(vm, vm->globals, &kv, &vm->stack[vm->stackTop - 1]) != MS_MAP_OOM;
      vm->stackTop--;  // put 成功后弹净入口栈（帧装配要求零基线）
    }
    if (!ok) {
      vm->stackTop = 0;  // 失败路径同样清栈（保持"入口栈空"不变量）
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
      vm->errLine = -1;
      vm->hasError = true;
      return;
    }
  }
  MsFrame initFrame = {chunk, 0, 0, NULL, msIcBlockFor(vm, chunk), NULL};  // 模块帧
  if (!msGFramePush(vm, initFrame)) {
    return;  // StackOverflowError 已 raise；栈由 unwind 废弃
  }
  for (int32_t i = 0; i < chunk->localCount; i++) {  // 帧局部区（推导式临时槽/参数区）：入帧即 GC root
    if (!msVmPush(vm, msValueNil())) {
      vm->frameCount--;
      return;  // StackOverflow 槽已置；栈由 unwind 废弃（不恢复 stackTop）
    }
  }
  msSchedMain(vm);  // T028：主 G 在调度器骨架上运行（worker 0 = 主线程）
}

// T023：raise + unwind 单点封装（RUNTIME_ERROR 宏体共用）：true = 已 resume（outIp/outStackTop 有效）
static bool msVmRaiseUnwind(MsVM* vm, int32_t entry, int32_t errLine, int32_t* outIp, int32_t* outStackTop) {
  msVmRaiseFromSlot(vm, errLine);
  bool resumed = false;
  msVmUnwind(vm, entry, &resumed, outIp, outStackTop);
  return resumed;
}

// 可重入 dispatch 核心（T018，21 §6）：执行至当前入口帧 RETURN 弹出；OP_CALL 帧切换经 msVmSetupCall
void msVmRunFrames(MsVM* vm) {
  vm->g->runDepth++;  // T029：嵌套深度；1 = 最外层（唯一可让出 / await 挂起的层）
  // T029：最外层的 entry 恒为 G 的基底帧——让出后重入时 frameCount 可能 > 1，若以当前 frameCount 为 entry，
  // 其后每弹一帧都会被当作"嵌套收口"而退出（多一次调度往返），异常 unwind 也会在重入深度处截断（外层帧的 catch / defer 被跳过）
  const int32_t entry = vm->g->runDepth == 1 ? 1 : vm->frameCount;  // 嵌套层：弹出即收口（msVmCallValue）
  MsFrame* frame = &vm->frames[vm->frameCount - 1];
  const Chunk* chunk = frame->chunk;
  const ms_u8* code = chunk->code;
  const ConstEntry* consts = chunk->consts;
  int32_t ip = frame->ip;
  int32_t extAcc = 0;    // EXTENDED_ARG 累积（21 §1）
  int32_t instrOff = 0;  // 当前指令起始偏移（trace / 行号）
  ms_u8 op = OP_NOP;
  bool unwResumed_ = false;          // T023：unwind-resume 共享结果（宏展开面——函数级声明控栈帧体积）
  int32_t unwIp_ = 0, unwTop_ = 0;   // T023：resume 点回带（同上）

// T023：错误槽已置位时的统一 unwind-resume（raise 后调用）：捕获命中 → 刷新帧缓存续跑；
// 否则直落 dispatchExit 收口（resume 时 stackTop = catch 基线 + 异常值，窗口内脏值已弃）。
// resume 点经函数级共享变量回带（逐点展开局部量会按调用点数撑大 msVmRunFrames 栈帧——
// 1MB 默认栈 × 32 层 C 重入的预算约束，见 MS_VM_MAX_CALL_DEPTH 注）
#define UNWIND_OR_EXIT()                                          \
  do {                                                            \
    unwResumed_ = false;                                          \
    msVmUnwind(vm, entry, &unwResumed_, &unwIp_, &unwTop_);       \
    if (!unwResumed_) {                                           \
      goto dispatchExit;                                          \
    }                                                             \
    vm->stackTop = unwTop_;                                       \
    frame = &vm->frames[vm->frameCount - 1];                      \
    chunk = frame->chunk;                                         \
    code = chunk->code;                                           \
    consts = chunk->consts;                                       \
    ip = unwIp_;                                                  \
  } while (0)

// T023：dispatch 层错误点唯一收口——errMsg 置文 + 真实异常实例化（前缀分类）+ unwind-resume。
// 尾跳经 ERROR_RESUME_NEXT()：switch 形态 NEXT=break 会绑住本宏 do-while（落穿处理体尾）——标签直跳；
// computed-goto 形态 NEXT 尾即真 goto 不落穿。C 循环体内仍禁直用（须先出循环）
#define RUNTIME_ERROR(...)                                             \
  do {                                                                 \
    snprintf(vm->errMsg, sizeof(vm->errMsg), __VA_ARGS__);             \
    frame = &vm->frames[vm->frameCount - 1];                           \
    frame->ip = ip; /* 顶帧行号同步：trace[0] = 错误点（post-operand ip，同 OP_THROW 约定；*/ \
                     /* frame 先重取——嵌套执行可搬移 frames，C 局部旧值禁直写）*/          \
    if (!msVmRaiseUnwind(vm, entry, chunkLineAt(chunk, instrOff), &unwIp_, &unwTop_)) { \
      goto dispatchExit;                                               \
    }                                                                  \
    vm->stackTop = unwTop_;                                            \
    frame = &vm->frames[vm->frameCount - 1];                           \
    chunk = frame->chunk;                                              \
    code = chunk->code;                                                \
    consts = chunk->consts;                                            \
    ip = unwIp_;                                                       \
    ERROR_RESUME_NEXT();                                               \
  } while (0)

// READ_OPERAND(k)：EXT 链拼接操作数（const/jump），读后清零累积器
#define READ_OPERAND(k)                                                    \
  int32_t k = (int32_t)(((ms_u32)extAcc << 8) | (ms_u32)code[ip++]); \
  extAcc = 0

#ifdef MS_VM_STATS
#define MS_STATS_INSTR(vm) ((vm)->stats.instrs++)
#define MS_STATS_IC_HIT(vm) ((vm)->stats.icHit++)
#define MS_STATS_IC_MISS(vm) ((vm)->stats.icMiss++)
#else
#define MS_STATS_INSTR(vm) ((void)0)
#define MS_STATS_IC_HIT(vm) ((void)0)
#define MS_STATS_IC_MISS(vm) ((void)0)
#endif

#define PRE_DISPATCH()                                          \
  do {                                                          \
    if (vm->hasError) {                                         \
      goto dispatchExit;                                        \
    }                                                           \
    instrOff = ip;                                              \
    op = code[ip++];                                            \
    MS_STATS_INSTR(vm);                                         \
    if (vm->trace != NULL) {                                    \
      fprintf(vm->trace, "%04d %s\n", instrOff, msOpNames[op]); \
    }                                                           \
  } while (0)

#if MS_USE_COMPUTED_GOTO
  static void* dispatchTable[OP__COUNT];
  for (int i = 0; i < OP__COUNT; i++) {
    dispatchTable[i] = &&L_TRAP;  // 未启用指令统一陷阱（T010 §6 分组启用约定）
  }
#define SET_HANDLER(opname) dispatchTable[(opname)] = &&LBL(opname)
  SET_HANDLER(OP_NOP);
  SET_HANDLER(OP_EXTENDED_ARG);
  SET_HANDLER(OP_POP);
  SET_HANDLER(OP_DUP);
  SET_HANDLER(OP_DUP2);
  SET_HANDLER(OP_ROT);
  SET_HANDLER(OP_SWAP);
  SET_HANDLER(OP_LOAD_NIL);
  SET_HANDLER(OP_LOAD_TRUE);
  SET_HANDLER(OP_LOAD_FALSE);
  SET_HANDLER(OP_LOAD_CONST);
  SET_HANDLER(OP_LOAD_LOCAL);
  SET_HANDLER(OP_STORE_LOCAL);
  SET_HANDLER(OP_LOAD_UPVAL);
  SET_HANDLER(OP_STORE_UPVAL);
  SET_HANDLER(OP_LOAD_GLOBAL);
  SET_HANDLER(OP_LOAD_GLOBAL_IC);  // T022：全局名内联缓存（21 §5）
  SET_HANDLER(OP_STORE_GLOBAL);
  SET_HANDLER(OP_DEF_GLOBAL);
  SET_HANDLER(OP_BINARY_ADD);
  SET_HANDLER(OP_BINARY_SUB);
  SET_HANDLER(OP_BINARY_MUL);
  SET_HANDLER(OP_BINARY_DIV);
  SET_HANDLER(OP_BINARY_MOD);
  SET_HANDLER(OP_BINARY_POW);
  SET_HANDLER(OP_BINARY_AND);
  SET_HANDLER(OP_BINARY_OR);
  SET_HANDLER(OP_BINARY_XOR);
  SET_HANDLER(OP_BINARY_SHL);
  SET_HANDLER(OP_BINARY_SHR);
  SET_HANDLER(OP_UNARY_NEG);
  SET_HANDLER(OP_UNARY_NOT);
  SET_HANDLER(OP_UNARY_INVERT);
  SET_HANDLER(OP_COMPARE_EQ);
  SET_HANDLER(OP_COMPARE_NE);
  SET_HANDLER(OP_COMPARE_LT);
  SET_HANDLER(OP_COMPARE_LE);
  SET_HANDLER(OP_COMPARE_GT);
  SET_HANDLER(OP_COMPARE_GE);
  SET_HANDLER(OP_IS);
  SET_HANDLER(OP_IN);
  SET_HANDLER(OP_GET_INDEX);
  SET_HANDLER(OP_SET_INDEX);
  SET_HANDLER(OP_BUILD_SLICE);
  SET_HANDLER(OP_MAKE_FUNCTION);
  SET_HANDLER(OP_CLOSURE);
  SET_HANDLER(OP_CLOSE_UPVAL);
  SET_HANDLER(OP_CALL);
  SET_HANDLER(OP_CALL_METHOD);
  SET_HANDLER(OP_RETURN);
  SET_HANDLER(OP_NEW_CLASS);      // T020：类创建/成员登记/MRO
  SET_HANDLER(OP_DEFINE_METHOD);
  SET_HANDLER(OP_INHERIT_INIT);
  SET_HANDLER(OP_SET_ATTR);
  SET_HANDLER(OP_GET_ATTR);
  SET_HANDLER(OP_GET_SUPER);    // T020：super 属性分派（定义类 MRO 下一类起）
  SET_HANDLER(OP_JMP);
  SET_HANDLER(OP_JMP_IF_FALSE);
  SET_HANDLER(OP_JMP_IF_TRUE);
  SET_HANDLER(OP_JMP_IF_FALSE_OR_POP);
  SET_HANDLER(OP_JMP_IF_TRUE_OR_POP);
  SET_HANDLER(OP_POP_JUMP_IF_NIL);
  SET_HANDLER(OP_CHECK_TYPE);
  SET_HANDLER(OP_GET_ITER);
  SET_HANDLER(OP_FOR_ITER);
  SET_HANDLER(OP_YIELD);
  SET_HANDLER(OP_RESUME);
  SET_HANDLER(OP_BUILD_LIST);
  SET_HANDLER(OP_BUILD_MAP);
  SET_HANDLER(OP_BUILD_TUPLE);
  SET_HANDLER(OP_BUILD_SET);
  SET_HANDLER(OP_UNPACK_SEQ);
  SET_HANDLER(OP_UNPACK_STAR);
  SET_HANDLER(OP_FORMAT_STRING);
  SET_HANDLER(OP_CHECK_SAFEPOINT);
  SET_HANDLER(OP_SPAWN);   // T029：go 表达式（返回 Future）
  SET_HANDLER(OP_AWAIT);   // T029：await 最小形态（join）
  SET_HANDLER(OP_PUSH_TRY);  // T023：try 记录栈（compileTry 发射）
  SET_HANDLER(OP_PUSH_FINALLY);  // T023：finallyEntry 修订（Task 6 发射方）
  SET_HANDLER(OP_POP_TRY);
  SET_HANDLER(OP_THROW);  // 抛出/重抛 + unwind-resume
  SET_HANDLER(OP_RERAISE);
  SET_HANDLER(OP_MATCH_CATCH);  // T023：catch 链类型探测（compileTry 发射）
  SET_HANDLER(OP_PUSH_DEFER);  // T023：帧出口 defer 注册（compileDefer 发射，Task 7）
  SET_HANDLER(OP_IMPORT);       // T024：运行期模块加载（compileImportStmt 发射）
  SET_HANDLER(OP_IMPORT_FROM);  // T024：from-import 具名成员
  SET_HANDLER(OP_IMPORT_STAR);  // T024：from-import * 并入命名空间
#define OPCODE(opname) LBL(opname):
#define NEXT()               \
  do {                       \
    PRE_DISPATCH();          \
    goto *dispatchTable[op]; \
  } while (0)
#define ERROR_RESUME_NEXT() NEXT()  // T023：NEXT 尾即真 goto——宏 do-while 内不落穿
#define RESUME_DISPATCH() NEXT()  // T028：dispatchExit 续跑点（catch 命中后重入 dispatch；同上真 goto）
#define TRAP_DEFAULT() L_TRAP:
  PRE_DISPATCH();
  goto *dispatchTable[op];
#else
#define OPCODE(opname) case opname:
#define NEXT() break
// T023：RUNTIME_ERROR 宏尾续跑专用——NEXT=break 会绑住宏体 do-while 落穿处理体尾，故标签直跳
// 回循环顶重走 PRE_DISPATCH 于新 ip（continue 同病：亦绑 do-while）
#define ERROR_RESUME_NEXT() goto dispatchResume_
#define RESUME_DISPATCH() goto dispatchResume_  // T028：dispatchExit 续跑——自循环外跳回循环顶标签（同上）
#define TRAP_DEFAULT() default:
  for (;;) {
  dispatchResume_:  // T023：resume 续跑点（RUNTIME_ERROR 宏尾跳入）
    PRE_DISPATCH();
    switch (op) {
#endif

      OPCODE(OP_NOP)
      NEXT();

      OPCODE(OP_EXTENDED_ARG)
      extAcc = (int32_t)(((ms_u32)extAcc << 8) | (ms_u32)code[ip++]);
      NEXT();

      OPCODE(OP_POP)
      (void)pop(vm);
      NEXT();

      OPCODE(OP_DUP) {
        MsValue v = vm->stack[vm->stackTop - 1];
        msVmPush(vm, v);
        NEXT();
      }

      OPCODE(OP_DUP2) {  // a b → a b a b
        MsValue a = vm->stack[vm->stackTop - 2];
        msVmPush(vm, a);
        MsValue b = vm->stack[vm->stackTop - 2];
        msVmPush(vm, b);
        NEXT();
      }

      OPCODE(OP_ROT) {  // a b c → b c a
        MsValue a = vm->stack[vm->stackTop - 3];
        vm->stack[vm->stackTop - 3] = vm->stack[vm->stackTop - 2];
        vm->stack[vm->stackTop - 2] = vm->stack[vm->stackTop - 1];
        vm->stack[vm->stackTop - 1] = a;
        NEXT();
      }

      OPCODE(OP_SWAP) {
        MsValue t = vm->stack[vm->stackTop - 1];
        vm->stack[vm->stackTop - 1] = vm->stack[vm->stackTop - 2];
        vm->stack[vm->stackTop - 2] = t;
        NEXT();
      }

      OPCODE(OP_LOAD_NIL)
      msVmPush(vm, msValueNil());
      NEXT();

      OPCODE(OP_LOAD_TRUE)
      msVmPush(vm, msValueBool(true));
      NEXT();

      OPCODE(OP_LOAD_FALSE)
      msVmPush(vm, msValueBool(false));
      NEXT();

      OPCODE(OP_LOAD_CONST) {
        READ_OPERAND(k);
        bool ok = false;
        MsValue v = msValueFromConst(vm, &consts[k], &ok);
        if (!ok) {
          RUNTIME_ERROR("RuntimeError: invalid constant (interp strings land in Task 11)");
        }
        msVmPush(vm, v);
        NEXT();
      }

      OPCODE(OP_LOAD_LOCAL) {
        int32_t slot = code[ip++];
        msVmPush(vm, vm->stack[vm->frames[vm->frameCount - 1].base + slot]);
        NEXT();
      }

      OPCODE(OP_STORE_LOCAL) {
        int32_t slot = code[ip++];
        vm->stack[vm->frames[vm->frameCount - 1].base + slot] = pop(vm);
        NEXT();
      }

      OPCODE(OP_LOAD_UPVAL) {  // <u8 idx>：经执行中闭包装载捕获值（开放=栈槽，闭合=对象内快照）
        int32_t idx = code[ip++];
        MsObjClosure* cl = vm->frames[vm->frameCount - 1].closure;
        if (cl == NULL || idx >= cl->fn->chunk->nUpvalues) {  // 防御：普通函数帧无捕获
          RUNTIME_ERROR("RuntimeError: upvalue access outside closure");
        }
        msVmPush(vm, *cl->upvalues[idx]->location);
        NEXT();
      }

      OPCODE(OP_STORE_UPVAL) {  // <u8 idx>：对称落盘（开放槽写入即对全部捕获者可见）
        int32_t idx = code[ip++];
        MsObjClosure* cl = vm->frames[vm->frameCount - 1].closure;
        if (cl == NULL || idx >= cl->fn->chunk->nUpvalues) {
          RUNTIME_ERROR("RuntimeError: upvalue access outside closure");
        }
        MsObjUpvalue* u = cl->upvalues[idx];
        MsValue v = pop(vm);
        if (u->location == &u->closed) {
          msWriteBarrier(vm, &u->head, &u->closed, v);  // T027：闭合 upvalue 值写经混合屏障
        } else {
          *u->location = v;  // 开放：VM 栈槽（root 面，无需屏障）
        }
        NEXT();
      }

      OPCODE(OP_LOAD_GLOBAL) {  // T022：LOAD_GLOBAL_IC 哨兵慢路径逐字对齐本块（改动须两侧同步）
        READ_OPERAND(k);
        const ConstEntry* name = &consts[k];
        MsObjMap* g = frame->chunk->ns != NULL ? frame->chunk->ns : vm->globals;  // T024：chunk 归属命名空间
        MsObjString* key = globalKey(vm, name->as.text.start, name->as.text.len);
        if (key == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        MsValue kv = msValueObj(&key->head);
        MsValue v;
        if (msObjMapGet(g, &kv, &v) == MS_MAP_OK) {
          msVmPush(vm, v);
          NEXT();
        }
        MsValue builtin = msValueNil();
        if (msBuiltinLookup(vm, name->as.text.start, name->as.text.len, &builtin)) {
          msVmPush(vm, builtin);
          NEXT();
        }
        RUNTIME_ERROR("RuntimeError: undefined name '%.*s'", (int)name->as.text.len, name->as.text.start);
      }

      OPCODE(OP_LOAD_GLOBAL_IC) {  // <const name> <u8 icSlot>：全局名缓存（21 §5；键同一性 + 版本双重校验）
        READ_OPERAND(k);
        ms_u8 ics = code[ip++];
        const ConstEntry* name = &consts[k];
        MsObjMap* g = frame->chunk->ns != NULL ? frame->chunk->ns : vm->globals;  // T024：chunk 归属命名空间（IC 块属
        // chunk → 探测恒同 map，版本校验语义不变）
        MsIcSlot* is = ics != MS_ICSentinel && frame->ic != NULL ? &frame->ic[ics] : NULL;
        if (is != NULL && !is->mega) {
          MsIcEntry* e = &is->e[0];  // GLOBAL 单态：站点名唯一（非 PIC；失败仅重填）
          if (e->kind == MS_IC_GLOBAL && e->gver == g->version) {
            const MsMapSlot* gslot = (const MsMapSlot*)e->gslot;
            if (gslot->state == MS_MSS_ACTIVE && gslot->key.as.obj == e->key) {
              MS_STATS_IC_HIT(vm);  // 命中：槽值现读（不缓存值）
              if (!msVmPush(vm, gslot->value)) {
                goto dispatchExit;  // StackOverflow 槽已置
              }
              NEXT();
            }
          }
          MS_STATS_IC_MISS(vm);
          MsObjString* key = globalKey(vm, name->as.text.start, name->as.text.len);
          if (key == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          MsValue kv = msValueObj(&key->head);
          MsMapSlot* slot = NULL;
          if (msObjMapGetSlot(g, &kv, &slot) == MS_MAP_OK) {
            e->key = &key->head;  // 填充/重填：intern 名 + 槽指针 + 当前版本
            e->kind = (ms_u8)MS_IC_GLOBAL;
            e->idx = 0;
            e->val = msValueNil();
            e->gslot = slot;
            e->gver = g->version;
            if (!msVmPush(vm, slot->value)) {
              goto dispatchExit;
            }
            NEXT();
          }
          MsValue builtin = msValueNil();  // 未命中：builtin 回查（不缓存；表查本已廉价）
          if (msBuiltinLookup(vm, name->as.text.start, name->as.text.len, &builtin)) {
            if (!msVmPush(vm, builtin)) {
              goto dispatchExit;
            }
            NEXT();
          }
          RUNTIME_ERROR("RuntimeError: undefined name '%.*s'", (int)name->as.text.len, name->as.text.start);
        }
        // 哨兵/无块路径：逐字对齐 OP_LOAD_GLOBAL（含 builtin 回查与措辞）；改动须两侧同步
        MsObjString* key = globalKey(vm, name->as.text.start, name->as.text.len);
        if (key == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        MsValue kv = msValueObj(&key->head);
        MsValue v;
        if (msObjMapGet(g, &kv, &v) == MS_MAP_OK) {
          msVmPush(vm, v);
          NEXT();
        }
        MsValue builtin = msValueNil();
        if (msBuiltinLookup(vm, name->as.text.start, name->as.text.len, &builtin)) {
          msVmPush(vm, builtin);
          NEXT();
        }
        RUNTIME_ERROR("RuntimeError: undefined name '%.*s'", (int)name->as.text.len, name->as.text.start);
      }

      OPCODE(OP_STORE_GLOBAL) {
        READ_OPERAND(k);
        const ConstEntry* name = &consts[k];
        MsObjMap* g = frame->chunk->ns != NULL ? frame->chunk->ns : vm->globals;  // T024：chunk 归属命名空间
        // GC 纪律（T015 关键序）：先建键、值留栈——intern miss 分配窗口内若值已弹入 C 局部即失根，
        // GC 触发则被收后再写入即悬垂；故 pop 推迟到 put 成功之后
        MsObjString* key = globalKey(vm, name->as.text.start, name->as.text.len);
        if (key == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        MsValue kv = msValueObj(&key->head);
        MsValue cur;
        if (msObjMapGet(g, &kv, &cur) != MS_MAP_OK) {  // 键在而值 nil 亦 OK（按槽态非值判存）
          RUNTIME_ERROR("RuntimeError: assignment to undefined name '%.*s'", (int)name->as.text.len,
                        name->as.text.start);
        }
        if (msObjMapPut(vm, g, &kv, &vm->stack[vm->stackTop - 1]) == MS_MAP_OOM) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stackTop--;  // put 成功后才弹：put 再哈希分配窗口内值仍在栈 root
        NEXT();
      }

      // peek TOS 定义/覆盖（STORE_GLOBAL 随后弹出落盘；
      // 21 §4 声明形态；put 同键原位换值 = 后定义覆盖）
      OPCODE(OP_DEF_GLOBAL) {
        READ_OPERAND(k);
        const ConstEntry* name = &consts[k];
        MsObjMap* g = frame->chunk->ns != NULL ? frame->chunk->ns : vm->globals;  // T024：chunk 归属命名空间
        // GC 纪律：peek 不弹——intern miss 与 put 再哈希的分配窗口内值均在栈 root
        MsObjString* key = globalKey(vm, name->as.text.start, name->as.text.len);
        if (key == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        MsValue kv = msValueObj(&key->head);
        if (msObjMapPut(vm, g, &kv, &vm->stack[vm->stackTop - 1]) == MS_MAP_OOM) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        NEXT();
      }

      OPCODE(OP_IMPORT) {  // <const path>（T024，09 §1：import 执行点运行期加载；编译器不预解析依赖）
        READ_OPERAND(k);
        const ConstEntry* e = &consts[k];
        char fromFile[MS_MODULE_MAX_PATH];  // chunk->file 借用非 NUL → 栈缓冲（相对路径第 1 级锚点）
        size_t fl = (size_t)frame->chunk->fileLen < sizeof(fromFile) - 1 ? (size_t)frame->chunk->fileLen
                                                                         : sizeof(fromFile) - 1;
        memcpy(fromFile, frame->chunk->file != NULL ? frame->chunk->file : "", fl);
        fromFile[fl] = '\0';
        MsValue m;
        if (!msModuleImport(vm, e->as.text.start, e->as.text.len, fromFile, &m)) {
          if (strncmp(vm->errMsg, "SyntaxError:", 12) == 0) {  // 09 §4：被导入模块语法错 = 编译错等价
            vm->errLine = chunkLineAt(chunk, instrOff);        // （不可 catch；ms.c:338 路由退出码 3，
            vm->hasError = true;                               // 先例 OP_INHERIT_INIT MRO 冲突）
            goto dispatchExit;
          }
          if (!vm->hasError) {
            char msg[240];  // 栈副本规避 snprintf(dst, n, "%s", dst) 自拷贝 UB（评审 M4；先例 1133 待清理）
            snprintf(msg, sizeof(msg), "%s", vm->errMsg);
            RUNTIME_ERROR("%s", msg);  // 加载失败（not found）：raise + unwind
          }
          frame = &vm->frames[vm->frameCount - 1];  // 嵌套 run 可扩 frames（realloc 搬移）：unwind 后重取
          frame->ip = ip;                          // 顶帧行号同步（trace 语境，同 RUNTIME_ERROR 纪律）
          UNWIND_OR_EXIT();  // 模块体运行错误已在嵌套 run 内 raise：仅续行外层 unwind 搜索（先例方法内置槽）
          NEXT();  // resume：外层 catch 命中（import 值不压栈）
        }
        if (!msVmPush(vm, m)) {
          goto dispatchExit;  // StackOverflow 槽已置
        }
        frame = &vm->frames[vm->frameCount - 1];  // 嵌套执行可搬移 frames：重取缓存（先例 vm.c CALL_METHOD）
        NEXT();
      }

      OPCODE(OP_IMPORT_FROM) {  // <const name>（T024，09 §2 §3）：peek 模块压导出成员；不弹模块
        READ_OPERAND(k);
        const ConstEntry* e = &consts[k];
        MsValue mv = vm->stack[vm->stackTop - 1];
        if (!msIsModule(&mv)) {  // 防御：编译器发射序保证模块在栈顶
          RUNTIME_ERROR("RuntimeError: import target is not a module");
        }
        MsObjModule* mod = (MsObjModule*)mv.as.obj;
        const char* nm = e->as.text.start;
        int32_t nlen = e->as.text.len;
        if (msModuleIsPrivate(nm, nlen)) {  // 09 §3：单 _ 前缀模块私有（dunder 豁免）
          RUNTIME_ERROR("ImportError: cannot import private name '%.*s'", (int)nlen, nm);
        }
        MsValue v;
        if (!msModuleGetExport(vm, mod, nm, nlen, &v)) {  // 缺名（含加载中未完成命名空间）
          RUNTIME_ERROR("ImportError: cannot import name '%.*s' from '%.*s'", (int)nlen, nm,
                        (int)mod->name->byteLen, mod->name->bytes);
        }
        if (!msVmPush(vm, v)) {
          goto dispatchExit;  // StackOverflow 槽已置
        }
        NEXT();
      }

      OPCODE(OP_IMPORT_STAR) {  // T024（09 §2）：弹模块，非 _ 前缀符号并入当前命名空间（REPL 语义；
        // 脚本侧限制归 fmt/linter T038；函数内 import * 亦落模块 ns——局部槽为编译期概念）
        MsValue mv = pop(vm);
        if (!msIsModule(&mv)) {
          RUNTIME_ERROR("RuntimeError: import target is not a module");
        }
        MsObjMap* dst = frame->chunk->ns != NULL ? frame->chunk->ns : vm->globals;
        if (!msModuleMergeExports(vm, (MsObjModule*)mv.as.obj, dst)) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        NEXT();
      }

// 分配纪律：两操作数先弹入 C 局部再进 arithBinary——string concat/repeat 的分配窗口内操作数
// 不在栈 root。安全依赖 msObjStringConcat/msObjStringRepeat 的次序契约：源字节先 memcpy 进
// malloc 缓冲、之后才经 newString 触发 GC（见 obj_string.c），此序不可倒。
#define BINARY_ARITH_CASE(opname, kind)       \
  OPCODE(opname) {                            \
    MsValue b = pop(vm);                      \
    MsValue a = pop(vm);                      \
    MsValue r;                                \
    if (!arithBinary(vm, (kind), a, b, &r)) { \
      RUNTIME_ERROR("%s", vm->errMsg);        \
    }                                         \
    msVmPush(vm, r);                              \
    NEXT();                                   \
  }

      OPCODE(OP_BINARY_ADD) {  // list+list 拼接 peek（分配窗口 operands 栈 root）；其余走 arithBinary
        if (vm->stack[vm->stackTop - 1].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 1].as.obj->type == MS_OBJ_LIST &&
            vm->stack[vm->stackTop - 2].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 2].as.obj->type == MS_OBJ_LIST) {
          MsObjList* r = msObjListConcat(vm, (MsObjList*)vm->stack[vm->stackTop - 2].as.obj,
                                         (MsObjList*)vm->stack[vm->stackTop - 1].as.obj);
          if (r == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stackTop -= 2;
          msVmPush(vm, msValueObj(&r->head));
          NEXT();
        }
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        MsValue r;
        if (!arithBinary(vm, BA_ADD, a, b, &r)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, r);
        NEXT();
      }

      OPCODE(OP_BINARY_MUL) {  // list*int 重复 peek（02 §5.1 单向，同 string*int）；其余走 arithBinary
        if (vm->stack[vm->stackTop - 2].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 2].as.obj->type == MS_OBJ_LIST &&
            vm->stack[vm->stackTop - 1].kind == MS_VAL_I64) {
          MsObjList* r = msObjListRepeat(vm, (MsObjList*)vm->stack[vm->stackTop - 2].as.obj,
                                         vm->stack[vm->stackTop - 1].as.i);
          if (r == NULL) {
            RUNTIME_ERROR("OverflowError: list repetition result too large");
          }
          vm->stackTop -= 2;
          msVmPush(vm, msValueObj(&r->head));
          NEXT();
        }
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        MsValue r;
        if (!arithBinary(vm, BA_MUL, a, b, &r)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, r);
        NEXT();
      }

      OPCODE(OP_BINARY_SUB) {  // set-set 差集 peek（02 §5.4）：操作数留栈 root 过分配窗口；其余走 arithBinary
        if (vm->stack[vm->stackTop - 1].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 1].as.obj->type == MS_OBJ_SET &&
            vm->stack[vm->stackTop - 2].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 2].as.obj->type == MS_OBJ_SET) {
          MsObjSet* r = msObjSetDiff(vm, (MsObjSet*)vm->stack[vm->stackTop - 2].as.obj,
                                     (MsObjSet*)vm->stack[vm->stackTop - 1].as.obj);
          if (r == NULL) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 元素 __hash__/__eq__ 用户错误或 OOM（槽已置；T021）
          }
          vm->stackTop -= 2;
          msVmPush(vm, msValueObj(&r->head));
          NEXT();
        }
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        MsValue r;
        if (!arithBinary(vm, BA_SUB, a, b, &r)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, r);
        NEXT();
      }

      BINARY_ARITH_CASE(OP_BINARY_DIV, BA_DIV)
      BINARY_ARITH_CASE(OP_BINARY_MOD, BA_MOD)
      BINARY_ARITH_CASE(OP_BINARY_POW, BA_POW)

      OPCODE(OP_BINARY_AND) {  // set-set 交集 peek（02 §5.4）；其余走 arithBinary
        if (vm->stack[vm->stackTop - 1].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 1].as.obj->type == MS_OBJ_SET &&
            vm->stack[vm->stackTop - 2].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 2].as.obj->type == MS_OBJ_SET) {
          MsObjSet* r = msObjSetIntersect(vm, (MsObjSet*)vm->stack[vm->stackTop - 2].as.obj,
                                          (MsObjSet*)vm->stack[vm->stackTop - 1].as.obj);
          if (r == NULL) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 元素 __hash__/__eq__ 用户错误或 OOM（槽已置；T021）
          }
          vm->stackTop -= 2;
          msVmPush(vm, msValueObj(&r->head));
          NEXT();
        }
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        MsValue r;
        if (!arithBinary(vm, BA_BIT_AND, a, b, &r)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, r);
        NEXT();
      }

      OPCODE(OP_BINARY_OR) {  // set-set 并集 peek（02 §5.4）；其余走 arithBinary
        if (vm->stack[vm->stackTop - 1].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 1].as.obj->type == MS_OBJ_SET &&
            vm->stack[vm->stackTop - 2].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 2].as.obj->type == MS_OBJ_SET) {
          MsObjSet* r = msObjSetUnion(vm, (MsObjSet*)vm->stack[vm->stackTop - 2].as.obj,
                                      (MsObjSet*)vm->stack[vm->stackTop - 1].as.obj);
          if (r == NULL) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 元素 __hash__/__eq__ 用户错误或 OOM（槽已置；T021）
          }
          vm->stackTop -= 2;
          msVmPush(vm, msValueObj(&r->head));
          NEXT();
        }
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        MsValue r;
        if (!arithBinary(vm, BA_BIT_OR, a, b, &r)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, r);
        NEXT();
      }

      OPCODE(OP_BINARY_XOR) {  // set-set 对称差 peek（02 §5.4）；其余走 arithBinary
        if (vm->stack[vm->stackTop - 1].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 1].as.obj->type == MS_OBJ_SET &&
            vm->stack[vm->stackTop - 2].kind == MS_VAL_OBJ &&
            vm->stack[vm->stackTop - 2].as.obj->type == MS_OBJ_SET) {
          MsObjSet* r = msObjSetSymDiff(vm, (MsObjSet*)vm->stack[vm->stackTop - 2].as.obj,
                                        (MsObjSet*)vm->stack[vm->stackTop - 1].as.obj);
          if (r == NULL) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 元素 __hash__/__eq__ 用户错误或 OOM（槽已置；T021）
          }
          vm->stackTop -= 2;
          msVmPush(vm, msValueObj(&r->head));
          NEXT();
        }
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        MsValue r;
        if (!arithBinary(vm, BA_BIT_XOR, a, b, &r)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, r);
        NEXT();
      }

      BINARY_ARITH_CASE(OP_BINARY_SHL, BA_SHL)
      BINARY_ARITH_CASE(OP_BINARY_SHR, BA_SHR)

      OPCODE(OP_UNARY_NEG) {
        MsValue a = pop(vm);
        if (a.kind == MS_VAL_I64) {
          if (a.as.i == INT64_MIN) {  // 溢出升 bigint：-INT64_MIN = 2^63（02 §3.1）
            uint32_t limbs[2] = {0, 0x80000000u};
            MsObjBigInt* r = msObjBigintNew(vm, limbs, 2, 1);
            if (r == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            msVmPush(vm, msValueObj(&r->head));
            NEXT();
          }
          msVmPush(vm, msValueInt(-a.as.i));
        } else if (a.kind == MS_VAL_F64) {
          msVmPush(vm, msValueFloat(-a.as.f));
        } else if (msIsBigint(&a)) {  // T016 bigint 取负
          MsBigView v;
          msBigViewOf(&v, (const MsObjBigInt*)a.as.obj);
          MsObjBigInt* r = NULL;
          if (msBigNeg(vm, &v, &r) != MS_BIG_OK) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          msVmPush(vm, msValueObj(&r->head));
        } else if (msIsInstance(&a)) {  // T021：__neg__
          MsValue r;
          MsDuStatus du = msDunderUnary(vm, false, &a, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            msVmPush(vm, r);
            NEXT();
          }
          RUNTIME_ERROR("TypeError: unary '-' requires a numeric operand, got '%s'", msValueTypeName(&a));
        } else {
          RUNTIME_ERROR("TypeError: unary '-' requires a numeric operand, got '%s'", msValueTypeName(&a));
        }
        NEXT();
      }

      OPCODE(OP_UNARY_NOT) {  // ! 返回 bool（03 §2）：真值取反
        MsValue a = pop(vm);
        msVmPush(vm, msValueBool(!msValueIsTruthy(&a)));
        NEXT();
      }

      OPCODE(OP_UNARY_INVERT) {
        MsValue a = pop(vm);
        if (a.kind == MS_VAL_I64) {
          msVmPush(vm, msValueInt(~a.as.i));
        } else if (msIsBigint(&a)) {  // ~a = -(a+1)
          MsBigView v;
          msBigViewOf(&v, (const MsObjBigInt*)a.as.obj);
          MsObjBigInt* r = NULL;
          if (msBigNot(vm, &v, &r) != MS_BIG_OK) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          msVmPush(vm, msValueObj(&r->head));
        } else if (msIsInstance(&a)) {  // T021：__invert__
          MsValue r;
          MsDuStatus du = msDunderUnary(vm, true, &a, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            msVmPush(vm, r);
            NEXT();
          }
          RUNTIME_ERROR("TypeError: '~' requires int or bigint operand, got '%s'", msValueTypeName(&a));
        } else {
          RUNTIME_ERROR("TypeError: '~' requires int or bigint operand, got '%s'", msValueTypeName(&a));
        }
        NEXT();
      }

#define COMPARE_CASE(opname, expr) \
  OPCODE(opname) {                 \
    MsValue b = pop(vm);           \
    MsValue a = pop(vm);           \
    msVmPush(vm, msValueBool(expr));   \
    NEXT();                        \
  }

      OPCODE(OP_COMPARE_EQ) {  // T021：vm-ful 深相等（__eq__ 覆盖，02 §6）
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        bool eq = false;
        if (!msDunderEqual(vm, &a, &b, &eq)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, msValueBool(eq));
        NEXT();
      }

      OPCODE(OP_COMPARE_NE) {  // T021：!= = vm-ful 相等取反（02 §6）
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        bool eq = false;
        if (!msDunderEqual(vm, &a, &b, &eq)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, msValueBool(!eq));
        NEXT();
      }

      COMPARE_CASE(OP_IS, msValueEqual(&a, &b))  // T011 即值同一；堆对象身份 T012 修正

#define ORDERED_COMPARE_CASE(opname, symbol, duCmp, okExpr)                     \
  OPCODE(opname) {                                                              \
    MsValue b = pop(vm);                                                        \
    MsValue a = pop(vm);                                                        \
    if (msIsInstance(&a) || msIsInstance(&b)) { /* T021：实例参与即走协议 */     \
      bool res = false;                                                         \
      MsDuStatus du = msDunderOrder(vm, (duCmp), &a, &b, &res);                 \
      if (du == MS_DU_ERR) {                                                    \
        RUNTIME_ERROR("%s", vm->errMsg);                                        \
      }                                                                         \
      if (du == MS_DU_OK) {                                                     \
        msVmPush(vm, msValueBool(res));                                         \
        NEXT();                                                                 \
      }                                                                         \
      RUNTIME_ERROR("TypeError: '%s' not supported between '%s' and '%s'", symbol, \
                    msValueTypeName(&a), msValueTypeName(&b));                  \
    }                                                                           \
    int32_t cmp = 0;                                                            \
    if (!msValueOrder(&a, &b, &cmp)) {                                          \
      RUNTIME_ERROR("TypeError: '%s' not supported between '%s' and '%s'", symbol, \
                    msValueTypeName(&a), msValueTypeName(&b));                  \
    }                                                                           \
    msVmPush(vm, msValueBool(okExpr));                                          \
    NEXT();                                                                     \
  }

      ORDERED_COMPARE_CASE(OP_COMPARE_LT, "<", MS_DU_CMP_LT, cmp < 0)
      ORDERED_COMPARE_CASE(OP_COMPARE_LE, "<=", MS_DU_CMP_LE, cmp <= 0)
      ORDERED_COMPARE_CASE(OP_COMPARE_GT, ">", MS_DU_CMP_GT, cmp > 0)
      ORDERED_COMPARE_CASE(OP_COMPARE_GE, ">=", MS_DU_CMP_GE, cmp >= 0)

      OPCODE(OP_IN) {  // 03 §5：probe in container；T021 peek 纪律 + vm-ful 元素相等/实例 __contains__
        MsValue b = vm->stack[vm->stackTop - 1];  // 编译序 lhs=probe → rhs=container（21 §3）
        MsValue a = vm->stack[vm->stackTop - 2];
        bool hit = false;
        if (msIsString(&b)) {  // string 语义为子串包含；probe 须 string（03 §5）
          if (!msIsString(&a)) {
            RUNTIME_ERROR("TypeError: 'in' on string expects a string operand");
          }
          const MsObjString* h = (const MsObjString*)b.as.obj;
          const MsObjString* n = (const MsObjString*)a.as.obj;
          for (int32_t i = 0; !hit && (ms_i64)i + n->byteLen <= (ms_i64)h->byteLen; i++) {
            // 字节子串扫描（Windows 无 memmem；空 probe 恒命中）
            hit = n->byteLen == 0 ||
                  (h->bytes[i] == n->bytes[0] && memcmp(h->bytes + i, n->bytes, n->byteLen) == 0);
          }
        } else if (b.kind == MS_VAL_OBJ && b.as.obj->type == MS_OBJ_LIST) {  // T021：vm-ful 元素相等
          // T026：嵌套运行窗口可移动对象——__eq__ 用户窗口内 GC 可移动列表/probe：二者仍在栈顶两槽
          // root（[top-2]=probe、[top-1]=container），每轮经槽重取（上方 peek 的 C 副本跨窗即旧址）
          for (int32_t i = 0; !hit; i++) {
            const MsObjList* l = (const MsObjList*)vm->stack[vm->stackTop - 1].as.obj;
            if (i >= l->count) {
              break;
            }
            bool eq = false;
            if (!msDunderEqual(vm, &l->items[i], &vm->stack[vm->stackTop - 2], &eq)) {
              break;  // RUNTIME_ERROR 尾含 NEXT()（switch=break）循环内禁直用——出循环收口
            }
            hit = eq;
          }
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
        } else if (b.kind == MS_VAL_OBJ && b.as.obj->type == MS_OBJ_TUPLE) {
          for (int32_t i = 0; !hit; i++) {  // T026：tuple/probe 每轮经栈顶两槽重取（同 list 分支）
            const MsObjTuple* t = (const MsObjTuple*)vm->stack[vm->stackTop - 1].as.obj;
            if (i >= t->count) {
              break;
            }
            bool eq = false;
            if (!msDunderEqual(vm, &t->items[i], &vm->stack[vm->stackTop - 2], &eq)) {
              break;  // 同上：出循环收口
            }
            hit = eq;
          }
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
        } else if (b.kind == MS_VAL_OBJ &&
                   (b.as.obj->type == MS_OBJ_MAP || b.as.obj->type == MS_OBJ_SET)) {
          // map 键 / set 元素：vm-ful 探测（实例键 __hash__/__eq__；T021）；a 为 peek C 局部（root 于栈）
          const MsObjMap* m = b.as.obj->type == MS_OBJ_MAP ? (const MsObjMap*)b.as.obj
                                                           : ((const MsObjSet*)b.as.obj)->map;
          MsMapOp mop = msDunderMapGet(vm, m, &a, NULL);
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 键 __hash__/__eq__ 用户错误
          }
          if (mop == MS_MAP_UNHASHABLE) {
            RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&a));
          }
          hit = mop == MS_MAP_OK;
        } else if (b.kind == MS_VAL_OBJ && b.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__contains__
          MsValue r = msValueNil();
          MsDuStatus du =
              msDunderInvoke(vm, (const MsObjInstance*)b.as.obj, "__contains__", 12, &a, 1, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            hit = msValueIsTruthy(&r);
          } else {
            RUNTIME_ERROR("TypeError: 'in' not supported for '%s'", msValueTypeName(&b));
          }
        } else {
          RUNTIME_ERROR("TypeError: 'in' not supported for '%s'", msValueTypeName(&b));
        }
        vm->stackTop -= 2;
        msVmPush(vm, msValueBool(hit));
        NEXT();
      }

      OPCODE(OP_GET_INDEX) {  // peek 求值完成后再弹栈（分配窗口内保 root；slice 分支同守 peek 纪律）
        MsValue idx = vm->stack[vm->stackTop - 1];
        MsValue obj = vm->stack[vm->stackTop - 2];
        if (msIsString(&obj)) {
          MsObjString* s = (MsObjString*)obj.as.obj;
          if (idx.kind == MS_VAL_I64) {
            ms_u32 cp = 0;
            if (!msObjStringRuneAt(vm, s, idx.as.i, &cp)) {
              RUNTIME_ERROR("IndexError: string index out of range");
            }
            vm->stackTop -= 2;
            msVmPush(vm, msValueInt((ms_i64)cp));
            NEXT();
          }
          if (idx.kind == MS_VAL_SLICE) {
            bool zero = false;
            MsObjString* r = msObjStringSlice(vm, s, (idx.as.slice.mask & 1) != 0, idx.as.slice.start,
                                              (idx.as.slice.mask & 2) != 0, idx.as.slice.end,
                                              (idx.as.slice.mask & 4) != 0, idx.as.slice.step, &zero);
            if (r == NULL) {  // s 在栈上保 root：msObjStringSlice 分配期间不被回收
              if (zero) {
                RUNTIME_ERROR("ValueError: slice step must not be zero");
              }
              RUNTIME_ERROR("OverflowError: string slice result too large");
            }
            vm->stackTop -= 2;
            msVmPush(vm, msValueObj(&r->head));
            NEXT();
          }
          RUNTIME_ERROR("TypeError: string indices must be int or slice");
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_LIST) {
          if (idx.kind == MS_VAL_SLICE) {  // T014：切片返回新 list（源 peek 保 root）
            bool zero = false;
            MsObjList* r = msObjListSlice(vm, (MsObjList*)obj.as.obj, (idx.as.slice.mask & 1) != 0,
                                          idx.as.slice.start, (idx.as.slice.mask & 2) != 0, idx.as.slice.end,
                                          (idx.as.slice.mask & 4) != 0, idx.as.slice.step, &zero);
            if (r == NULL) {
              if (zero) {
                RUNTIME_ERROR("ValueError: slice step must not be zero");
              }
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            vm->stackTop -= 2;
            msVmPush(vm, msValueObj(&r->head));
            NEXT();
          }
          if (idx.kind != MS_VAL_I64) {
            RUNTIME_ERROR("TypeError: list indices must be int");
          }
          MsValue item;
          if (!msObjListGet((MsObjList*)obj.as.obj, idx.as.i, &item)) {
            RUNTIME_ERROR("IndexError: list index out of range");
          }
          vm->stackTop -= 2;
          msVmPush(vm, item);
          NEXT();
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_MAP) {  // T015 键 hashable；T021 vm-ful
          MsValue out = msValueNil();
          MsMapOp mop = msDunderMapGet(vm, (const MsObjMap*)obj.as.obj, &idx, &out);
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 键 __hash__/__eq__ 用户错误
          }
          if (mop == MS_MAP_OK) {
            vm->stackTop -= 2;
            msVmPush(vm, out);
            NEXT();
          }
          if (mop == MS_MAP_NOENT) {
            RUNTIME_ERROR("KeyError: key not found");
          }
          RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&idx));
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_TUPLE) {  // T015：负索引换算；slice 暂不涉
          if (idx.kind != MS_VAL_I64) {
            RUNTIME_ERROR("TypeError: tuple indices must be int");
          }
          const MsValue* item = msObjTupleGet((const MsObjTuple*)obj.as.obj, idx.as.i);
          if (item == NULL) {
            RUNTIME_ERROR("IndexError: tuple index out of range");
          }
          vm->stackTop -= 2;
          msVmPush(vm, *item);
          NEXT();
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__getitem__
          MsObjInstance* inst = (MsObjInstance*)obj.as.obj;
          MsValue arg = idx;
          if (idx.kind == MS_VAL_SLICE) {  // slice → (start, stop, step)（06 §5：省略位 nil、step 缺省 1）
            MsObjTuple* t = msObjTupleNew(vm, 3);  // obj/idx 在栈 root
            if (t == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            if (!msVmPush(vm, msValueObj(&t->head))) {
              goto dispatchExit;  // StackOverflow 槽已置
            }
            t->items[0] = (idx.as.slice.mask & 1) != 0 ? msValueInt(idx.as.slice.start) : msValueNil();
            t->items[1] = (idx.as.slice.mask & 2) != 0 ? msValueInt(idx.as.slice.end) : msValueNil();
            t->items[2] = (idx.as.slice.mask & 4) != 0 ? msValueInt(idx.as.slice.step) : msValueInt(1);
            arg = vm->stack[vm->stackTop - 1];
          }
          MsValue r = msValueNil();
          MsDuStatus du = msDunderInvoke(vm, inst, "__getitem__", 11, &arg, 1, &r);
          if (idx.kind == MS_VAL_SLICE) {
            vm->stackTop--;  // 弹 tuple root 槽（r 已物化）
          }
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            vm->stackTop -= 2;
            msVmPush(vm, r);
            NEXT();
          }
          RUNTIME_ERROR("TypeError: 'instance' is not indexable");
        }
        // set 不支持索引：落入下方 not indexable 兜底（02 §5.4）
        RUNTIME_ERROR("TypeError: '%s' is not indexable", msValueTypeName(&obj));
      }

      OPCODE(OP_SET_INDEX) {  // 求值序 obj→idx→v 已在编译侧定型；T021 peek：vm-ful put 调用窗口 root
        MsValue val = vm->stack[vm->stackTop - 1];
        MsValue idx = vm->stack[vm->stackTop - 2];
        MsValue obj = vm->stack[vm->stackTop - 3];
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_MAP) {  // T015/T021 vm-ful put
          MsMapOp mop = msDunderMapPut(vm, (MsObjMap*)obj.as.obj, &idx, &val);
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 键 __hash__/__eq__ 用户错误
          }
          if (mop == MS_MAP_UNHASHABLE) {
            RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&idx));
          }
          if (mop == MS_MAP_OOM) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stackTop -= 3;
          NEXT();
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__setitem__
          MsObjInstance* inst = (MsObjInstance*)obj.as.obj;
          MsValue arg = idx;
          if (idx.kind == MS_VAL_SLICE) {  // slice → (start, stop, step)（同 OP_GET_INDEX）
            MsObjTuple* t = msObjTupleNew(vm, 3);  // obj/idx/val 在栈 root
            if (t == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            if (!msVmPush(vm, msValueObj(&t->head))) {
              goto dispatchExit;  // StackOverflow 槽已置
            }
            t->items[0] = (idx.as.slice.mask & 1) != 0 ? msValueInt(idx.as.slice.start) : msValueNil();
            t->items[1] = (idx.as.slice.mask & 2) != 0 ? msValueInt(idx.as.slice.end) : msValueNil();
            t->items[2] = (idx.as.slice.mask & 4) != 0 ? msValueInt(idx.as.slice.step) : msValueInt(1);
            arg = vm->stack[vm->stackTop - 1];
          }
          MsValue dargs[2];
          dargs[0] = arg;
          dargs[1] = val;
          MsValue r = msValueNil();
          MsDuStatus du = msDunderInvoke(vm, inst, "__setitem__", 11, dargs, 2, &r);
          if (idx.kind == MS_VAL_SLICE) {
            vm->stackTop--;  // 弹 tuple root 槽
          }
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            vm->stackTop -= 3;
            NEXT();
          }
          RUNTIME_ERROR("TypeError: 'instance' does not support item assignment");
        }
        vm->stackTop -= 3;  // 以下纯路径：弹入局部（原纪律——无用户代码窗口）
        if (msIsString(&obj)) {
          RUNTIME_ERROR("TypeError: 'string' does not support item assignment");
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_LIST) {  // T014：负索引/越界
          if (idx.kind != MS_VAL_I64) {
            RUNTIME_ERROR("TypeError: list indices must be int");
          }
          if (!msObjListSet(vm, (MsObjList*)obj.as.obj, idx.as.i, val)) {
            RUNTIME_ERROR("IndexError: list index out of range");
          }
          NEXT();
        }
        RUNTIME_ERROR("TypeError: '%s' does not support item assignment", msValueTypeName(&obj));
      }

      OPCODE(OP_BUILD_SLICE) {  // <u8 argc=3>：start/end/step（nil = 省略）→ MS_VAL_SLICE（无分配）
        (void)code[ip++];
        MsValue step = vm->stack[vm->stackTop - 1];
        MsValue end = vm->stack[vm->stackTop - 2];
        MsValue start = vm->stack[vm->stackTop - 3];
        if ((start.kind != MS_VAL_NIL && start.kind != MS_VAL_I64) ||
            (end.kind != MS_VAL_NIL && end.kind != MS_VAL_I64) ||
            (step.kind != MS_VAL_NIL && step.kind != MS_VAL_I64)) {
          RUNTIME_ERROR("TypeError: slice indices must be int");
        }
        vm->stackTop -= 3;
        MsValue v = {MS_VAL_SLICE, {0}};
        v.as.slice.start = start.kind == MS_VAL_I64 ? start.as.i : 0;
        v.as.slice.end = end.kind == MS_VAL_I64 ? end.as.i : 0;
        v.as.slice.step = step.kind == MS_VAL_I64 ? step.as.i : 0;
        v.as.slice.mask = (ms_u8)((start.kind == MS_VAL_I64 ? 1 : 0) | (end.kind == MS_VAL_I64 ? 2 : 0) |
                                  (step.kind == MS_VAL_I64 ? 4 : 0));
        msVmPush(vm, v);
        NEXT();
      }

      OPCODE(OP_MAKE_FUNCTION) {  // <u8 flags>（低 7 位默认参个数 | bit7 rest）；栈形 [proto, d1..dn]
        ms_u8 flags = code[ip++];
        int32_t nDef = flags & 0x7F;
        MsValue proto = vm->stack[vm->stackTop - nDef - 1];  // raw proto 瞬态（CONST_PROTO 产物，借读不出栈）
        MsObjFunction* fn =
            msObjFunctionNew(vm, proto.as.func, nDef, nDef > 0 ? &vm->stack[vm->stackTop - nDef] : NULL);
        if (fn == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        chunkBindNs(fn->chunk, frame->chunk->ns);  // T024：proto 归属命名空间随创建帧传播（set-once 幂等）
        vm->stack[vm->stackTop - nDef - 1] = msValueObj(&fn->head);  // fn 覆盖 proto 槽（即刻 root）
        vm->stackTop -= nDef;  // 弹默认值源（fn 已拷贝）
        NEXT();
      }

      OPCODE(OP_CLOSURE) {  // <const proto>（T018）：栈形 [d1..dn] → 闭包；fn/closure 依次落栈 root
        READ_OPERAND(k);
        const Chunk* proto = consts[k].as.proto;
        chunkBindNs(proto, frame->chunk->ns);  // T024：proto 归属命名空间随创建帧传播（set-once 幂等）
        int32_t nDef = proto->defaultParamCount;  // 默认参元数据在 proto（编译器填充）
        MsObjFunction* fn =
            msObjFunctionNew(vm, proto, nDef, nDef > 0 ? &vm->stack[vm->stackTop - nDef] : NULL);
        if (fn == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stackTop -= nDef;  // 默认值源已拷贝（fn 尚未 root：拷贝后至压栈间无分配点）
        if (!msVmPush(vm, msValueObj(&fn->head))) {
          goto dispatchExit;  // StackOverflow 槽已置
        }
        MsObjClosure* cl = msObjClosureNew(vm, fn);  // 分配点：fn 在栈 root
        if (cl == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        if (!msVmPush(vm, msValueObj(&cl->head))) {
          goto dispatchExit;
        }
        int capFail = 0;  // 0 = 无、1 = OOM、2 = 闭包外捕获（RUNTIME_ERROR 尾含 NEXT()：循环内禁直用）
        for (int32_t i = 0; i < proto->nUpvalues; i++) {  // 捕获装配（每项可为分配点：fn/cl/帧槽均 root）
          const MsUpvalDesc* d = &proto->upvalDescs[i];
          // T026：capture 分配点可移动闭包——每项经 root 槽（栈顶）重取后再挂接
          //（旧址写即活闭包该项恒 NULL，后续 upvalue 读取即崩）
          MsObjClosure* clNow = (MsObjClosure*)vm->stack[vm->stackTop - 1].as.obj;
          if (d->isLocal != 0) {  // 直接捕获定义帧（=当前执行帧）栈槽
            MsObjUpvalue* u = msVmCaptureUpvalue(vm, &vm->stack[frame->base + d->index]);
            if (u == NULL) {
              capFail = 1;
              break;
            }
            ((MsObjClosure*)vm->stack[vm->stackTop - 1].as.obj)->upvalues[i] = u;
          } else if (frame->closure == NULL) {  // 间接透传：取宿主闭包对应项（防御：模块帧）
            capFail = 2;
            break;
          } else {
            clNow->upvalues[i] = frame->closure->upvalues[d->index];
          }
        }
        if (capFail == 1) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        if (capFail == 2) {
          RUNTIME_ERROR("RuntimeError: closure capture outside enclosing closure");
        }
        vm->stack[vm->stackTop - 2] = vm->stack[vm->stackTop - 1];  // closure 覆盖 fn 槽
        vm->stackTop--;
        NEXT();
      }

      OPCODE(OP_CLOSE_UPVAL) {  // <u8 slot>（T018）：闭合 ≥ 帧基+slot 的开放 upvalue（循环每轮新绑定 04 §4）
        int32_t slot = code[ip++];
        msVmCloseUpvalues(vm, &vm->stack[vm->frames[vm->frameCount - 1].base + slot]);
        NEXT();
      }

      OPCODE(OP_CALL) {  // <u8 argc> <u8 flags>（bit0 = 末位 * 展开；高位保留）
        int32_t argc = code[ip++];
        ms_u8 callFlags = code[ip++];
        if ((callFlags & 1) != 0) {  // 先展平：args 指针/argc 随之改变，须先于 callee 读取
          if (!msVmFlattenSpread(vm, &argc)) {
            vm->errLine = chunkLineAt(chunk, instrOff);
            UNWIND_OR_EXIT();  // T023：展平 TypeError/栈错已产真实异常 → 外层捕获可续跑
            NEXT();
          }
        }
        MsValue* args = &vm->stack[vm->stackTop - argc];
        MsValue callee = vm->stack[vm->stackTop - argc - 1];
        if (callee.kind == MS_VAL_OBJ && callee.as.obj->type == MS_OBJ_CLASS) {  // T020：实例化（06 §1）
          MsObjClass* klass = (MsObjClass*)callee.as.obj;
          MsObjInstance* inst = msObjInstanceNew(vm, klass);
          if (inst == NULL) {
            if (!vm->hasError) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            goto dispatchExit;  // StackOverflow 槽已置（构造器内部 push）
          }
          vm->stack[vm->stackTop - argc - 1] = msValueObj(&inst->head);  // callee 槽 ← 实例（args 仍 root）
          // 声明字段默认沿 MRO 并集预置（T5 review I-1）：近→远，近者先置、远者跳过已置 →
          // 子类同名字段默认遮蔽基类；未声明默认即 nil。
          // GC：inst 在栈 root，fname 经 mc ← klass->mro ← inst->klass 可达（分配窗口安全）
          int32_t mroCount = klass->mro != NULL ? klass->mro->count : 0;  // 防御：脚本类恒经 INHERIT_INIT
          bool fieldOom = false;  // RUNTIME_ERROR 尾含 ERROR_RESUME_NEXT()：循环内禁直用，出循环收口
          for (int32_t mi = 0; mi < mroCount && !fieldOom; mi++) {
            MsObjClass* mc = (MsObjClass*)klass->mro->items[mi].as.obj;
            for (int32_t i = 0; i < mc->fieldNames->count; i++) {
              MsObjString* fname = (MsObjString*)mc->fieldNames->items[i].as.obj;
              // T026：上轮 fieldSet 窗口可移动实例——每字段经 callee 槽重取（旧址读写即字段静默丢失）
              inst = (MsObjInstance*)vm->stack[vm->stackTop - argc - 1].as.obj;
              MsValue dflt;
              if (msShapeFieldGet(inst, fname, &dflt)) {
                continue;  // 近类已预置：遮蔽（不覆盖）
              }
              dflt = msValueNil();
              MsValue key = msValueObj(&fname->head);
              (void)msObjMapGet(mc->fieldDefaults, &key, &dflt);  // 未命中保持 nil
              if (!msShapeFieldSet(vm, inst, fname, &dflt)) {
                fieldOom = true;
                break;
              }
            }
          }
          if (fieldOom) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          inst = (MsObjInstance*)vm->stack[vm->stackTop - argc - 1].as.obj;  // T026：预置窗口后重取
          MsObjString* initName = msInternBytes(vm, "__init__", 8);
          if (initName == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          MsValue initFn;
          bool isMethod;
          if (msClassFindAttr(klass, initName, &initFn, &isMethod) && isMethod &&
              msIsCallableObj(&initFn)) {  // __init__ 同步执行（返回值忽略，06 §1）
            if (vm->callDepth >= MS_VM_MAX_CALL_DEPTH) {  // C 层嵌套守卫（msVmCallValue 同款）
              RUNTIME_ERROR("StackOverflowError: call nesting limit exceeded (%d)", MS_VM_MAX_CALL_DEPTH);
            }
            // 栈形 [instance, a1..an] → [fn, instance, a1..an]（instance 作帧 slot 0 = this）
            if (!msVmPush(vm, msValueNil())) {  // 上移占位（扩容安全；溢出槽已置）
              goto dispatchExit;
            }
            MsValue* slot0 = &vm->stack[vm->stackTop - argc - 2];
            memmove(slot0 + 1, slot0, sizeof(MsValue) * (size_t)(argc + 1));
            *slot0 = initFn;
            const int32_t instSlot = vm->stackTop - argc - 1;  // 实例（帧 slot 0 = this）下标：跨扩容稳定
            frame->ip = ip;
            vm->callDepth++;
            if (!msVmSetupCall(vm, argc + 1)) {
              vm->callDepth--;
              vm->errLine = chunkLineAt(chunk, instrOff);
              UNWIND_OR_EXIT();  // T023：__init__ arity 错可捕获（callErr 已产真实异常）
              NEXT();
            }
            // T026：__init__ 嵌套执行窗口内实例可移动（旧址回写结果槽即实例丢失）——经帧槽重取现址后
            // 以 pin 修正表随 minor 重定向（实例经帧 slot 0 保持可达；pins 非 root）；两出口前除名
            inst = (MsObjInstance*)vm->stack[instSlot].as.obj;
            gcPinRegister(vm, (MsObj**)&inst);
            if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
              // 防御：生成器 __init__ 入口即挂起（体不执行）；协程弃置，实例仍为实例化结果
              msVmGeneratorSuspendEntry(vm);
              vm->callDepth--;
              gcPinUnregister(vm, (MsObj**)&inst);
              if (vm->hasError) {
                goto dispatchExit;  // OOM 槽已置
              }
              vm->stack[vm->stackTop - 1] = msValueObj(&inst->head);
            } else {
              msVmRunFrames(vm);  // 嵌套执行至 __init__ RETURN（entry 收口；返回值在栈顶）
              vm->callDepth--;
              gcPinUnregister(vm, (MsObj**)&inst);
              if (vm->hasError) {
                // T023：嵌套执行错误（raise 已置 curExc）→ 外层捕获可续跑；resume 跳过结果槽回写
                UNWIND_OR_EXIT();
                NEXT();
              }
              // RETURN 将整窗折叠为返回值（实例槽已死）：实例回写结果槽（inst 为 pin 修正后的现址）
              vm->stack[vm->stackTop - 1] = msValueObj(&inst->head);
            }
            frame = &vm->frames[vm->frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = frame->ip;
            NEXT();
          }
          int klen = 1;  // 类名（ArgumentError 措辞；C 直构防御 '?'，同 1498 口径）
          const char* kname = "?";
          if (klass->name != NULL) {
            klen = (int)klass->name->byteLen;
            kname = klass->name->bytes;
          }
          if (msExcIsExceptionClass(vm, klass)) {
            // T023：异常类无 __init__ 构造特化（07 §4）——argc≤1 直置 msg 字段（0 → nil），>1 拒绝
            if (argc > 1) {
              RUNTIME_ERROR("ArgumentError: %.*s() expects at most 1 argument, got %d", klen, kname, argc);
            }
            MsObjString* mn = msInternBytes(vm, "msg", 3);
            if (mn == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            MsValue msg = argc == 1 ? vm->stack[vm->stackTop - 1] : msValueNil();  // args[0] 实时读
            inst = (MsObjInstance*)vm->stack[vm->stackTop - argc - 1].as.obj;  // T026：intern 窗口后重取
            if (!msShapeFieldSet(vm, inst, mn, &msg)) {  // inst/args 均栈 root
              if (!vm->hasError) {
                RUNTIME_ERROR("RuntimeError: out of memory");
              }
              goto dispatchExit;  // 槽已置（如 StackOverflow：fieldSet 内部 push 失败）
            }
            vm->stackTop -= argc;  // 弹 args（instance 即结果）
            NEXT();
          }
          if (argc != 0) {  // 无 __init__ 但传参
            RUNTIME_ERROR("ArgumentError: %.*s() expects no arguments, got %d", klen, kname, argc);
          }
          vm->stackTop -= argc;  // 弹 args（instance 即结果）
          NEXT();
        }
        if (callee.kind == MS_VAL_OBJ && callee.as.obj->type == MS_OBJ_BOUND_METHOD) {
          // bound 分派在弹栈前：接收者+实参原位留栈（调用期间为 GC root）
          MsObjBoundMethod* bm = (MsObjBoundMethod*)callee.as.obj;
          MsValue recv = bm->receiver;  // 先读出：调用期间 bm 可能被回收
          if (bm->method.kind == MS_VAL_OBJ && bm->method.as.obj->type == MS_OBJ_NATIVE) {
            // native 方法值（物化 MsObjNative 对象）：fn 先读出（调用期间 bm/native 可能被回收，fn/recv 已在寄存器）
            MsNativeFn fn = ((MsObjNative*)bm->method.as.obj)->fn;
            vm->stack[vm->stackTop - argc - 1] = recv;  // callee 槽改写为接收者，args 原位
            if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
              UNWIND_OR_EXIT();
              NEXT();
            }
            MsValue r = fn(vm, argc + 1, &vm->stack[vm->stackTop - argc - 1]);
            if (vm->hasError) {
              // T023：native 直写槽或内部 raise（可经 msVmCallValue 嵌套）→ 外层捕获可续跑
              UNWIND_OR_EXIT();
              NEXT();  // resume：native 结果压栈跳过（失败无结果）
            }
            vm->stackTop -= argc + 1;
            msVmPush(vm, r);
            frame = &vm->frames[vm->frameCount - 1];  // native 可经 msVmCallValue 嵌套扩 frames（T018）：重取缓存
            NEXT();
          }
          if (msIsCallableObj(&bm->method)) {
            // T020：脚本方法 bound——栈形 [callee, a1..an] → [fn, recv, a1..an]（recv 作帧 slot 0）
            if (!msVmPush(vm, msValueNil())) {  // 上移占位（扩容安全；溢出槽已置）
              goto dispatchExit;
            }
            MsValue* slot0 = &vm->stack[vm->stackTop - argc - 2];
            memmove(slot0 + 1, slot0, sizeof(MsValue) * (size_t)(argc + 1));
            *slot0 = bm->method;
            slot0[1] = recv;
            frame->ip = ip;
            if (!msVmSetupCall(vm, argc + 1)) {
              vm->errLine = chunkLineAt(chunk, instrOff);
              UNWIND_OR_EXIT();  // T023：调用装配错可捕获（callErr 已产真实异常）
              NEXT();
            }
            if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
              msVmGeneratorSuspendEntry(vm);  // T019：生成器 bound 方法 → 入口即挂起（体不执行）
              if (vm->hasError) {
                goto dispatchExit;  // OOM 槽已置
              }
              frame = &vm->frames[vm->frameCount - 1];  // 回调用方帧续执行
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            frame = &vm->frames[vm->frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = frame->ip;
            NEXT();
          }
          RUNTIME_ERROR("TypeError: bound method is not callable");
        }
        if (callee.kind == MS_VAL_NATIVE) {
          if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
            UNWIND_OR_EXIT();
            NEXT();
          }
          args = &vm->stack[vm->stackTop - argc];  // ensure 可扩容搬移：args 重取
          // native 分派在弹栈前：callee+实参原位留栈（调用期间为 GC root，与 bound 路径同纪律）；
          // print/str/repr 内部分配触发回收，实参若先弹即成白对象（Task 11 D10）
          MsValue r = callee.as.native(vm, argc, args);
          if (vm->hasError) {
            // T023：native 直写槽或内部 raise（可经 msVmCallValue 嵌套）→ 外层捕获可续跑
            UNWIND_OR_EXIT();
            NEXT();  // resume：native 结果压栈跳过（失败无结果）
          }
          vm->stackTop -= argc + 1;
          msVmPush(vm, r);
          frame = &vm->frames[vm->frameCount - 1];  // 同上：嵌套执行可 realloc 搬移 frames
          NEXT();
        }
        if (callee.kind == MS_VAL_FUNCTION) {  // raw proto 瞬态被调 = 编译器 bug，防御陷阱
          RUNTIME_ERROR("RuntimeError: raw function proto is not callable");
        }
        if (msIsCallableObj(&callee)) {  // 脚本函数（FUNCTION/CLOSURE）：帧切换（T018 Task 2）
          frame->ip = ip;  // 调用方 ip 落帧（OP_RETURN 回收续点）
          if (!msVmSetupCall(vm, argc)) {
            vm->errLine = chunkLineAt(chunk, instrOff);
            UNWIND_OR_EXIT();  // T023：调用装配错可捕获（callErr 已产真实异常）
            NEXT();
          }
          const Chunk* calleeProto = vm->frames[vm->frameCount - 1].chunk;
          if ((calleeProto->flags & MS_CHUNK_GENERATOR) != 0) {  // T019：生成器调用 → 入口即挂起（体不执行）
            msVmGeneratorSuspendEntry(vm);
            if (vm->hasError) {
              goto dispatchExit;  // OOM 槽已置
            }
            frame = &vm->frames[vm->frameCount - 1];  // 回调用方帧续执行
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = frame->ip;
            NEXT();
          }
          frame = &vm->frames[vm->frameCount - 1];
          chunk = frame->chunk;
          code = chunk->code;
          consts = chunk->consts;
          ip = frame->ip;
          NEXT();
        }
        if (callee.kind == MS_VAL_OBJ && callee.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__call__
          MsObjInstance* inst = (MsObjInstance*)callee.as.obj;
          MsValue fn;
          if (msDunderFind(vm, inst, "__call__", 8, &fn) && !vm->hasError) {
            // 栈形 [callee, a1..an] → [fn, inst, a1..an]（inst 作帧 slot 0 = this；同 __init__ 装配）
            if (!msVmPush(vm, msValueNil())) {  // 上移占位（扩容安全；溢出槽已置）
              goto dispatchExit;
            }
            MsValue* slot0 = &vm->stack[vm->stackTop - argc - 2];
            memmove(slot0 + 1, slot0, sizeof(MsValue) * (size_t)(argc + 1));
            *slot0 = fn;  // fn 落栈 root（setupCall rest 分配 GC 安全）
            slot0[1] = msValueObj(&inst->head);
            frame->ip = ip;
            if (!msVmSetupCall(vm, argc + 1)) {
              vm->errLine = chunkLineAt(chunk, instrOff);
              UNWIND_OR_EXIT();  // T023：调用装配错可捕获（callErr 已产真实异常）
              NEXT();
            }
            if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
              msVmGeneratorSuspendEntry(vm);  // 生成器 __call__ → 入口挂起（协程即结果，同 bound）
              if (vm->hasError) {
                goto dispatchExit;
              }
              frame = &vm->frames[vm->frameCount - 1];  // 回调用方帧续执行
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            frame = &vm->frames[vm->frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = frame->ip;
            NEXT();
          }
          if (vm->hasError) {
            goto dispatchExit;  // find OOM 槽已置
          }
        }
        RUNTIME_ERROR("TypeError: '%s' is not callable", msValueTypeName(&callee));
      }

      OPCODE(OP_CALL_METHOD) {  // <const name> <u8 ic> <u8 argc> <u8 flags>：零分配直调（args[0]=接收者）
        READ_OPERAND(k);
        ms_u8 ics = code[ip++];  // T022：IC 槽（哨兵/无块 → is=NULL 恒慢路径）
        int32_t argc = code[ip++];
        ms_u8 callFlags = code[ip++];
        if ((callFlags & 1) != 0) {  // 先展平：接收者之上的实参区改变，args 指针须重算
          if (!msVmFlattenSpread(vm, &argc)) {
            vm->errLine = chunkLineAt(chunk, instrOff);
            UNWIND_OR_EXIT();  // T023：展平 TypeError/栈错已产真实异常 → 外层捕获可续跑
            NEXT();
          }
        }
        MsValue* args = &vm->stack[vm->stackTop - argc - 1];  // peek：接收者+实参均在栈
        if (args[0].kind == MS_VAL_OBJ && args[0].as.obj->type == MS_OBJ_INSTANCE) {  // T020：实例方法直调
          MsObjInstance* inst = (MsObjInstance*)args[0].as.obj;
          int iklen = 1;  // 类名（AttributeError/TypeError 措辞；C 直构防御 '?'）
          const char* ikname = "?";
          if (inst->klass != NULL && inst->klass->name != NULL) {
            iklen = (int)inst->klass->name->byteLen;
            ikname = inst->klass->name->bytes;
          }
          MsValue mval = msValueNil();  // W4 流分析：命中/慢路径合流下须定初值
          bool isMethod = false;
          bool have = false;
          MsIcSlot* is = ics != MS_ICSentinel && frame->ic != NULL ? &frame->ic[ics] : NULL;
          if (is != NULL && !is->mega) {  // T022：Shape 键 PIC（shape 同一 ⇒ 布局同构）
            const MsIcEntry* ie = msIcProbe(vm, is, (MsObj*)inst->shape);
            if (ie != NULL) {
              mval = ie->kind == MS_IC_FIELD ? msShapeSlotRead(inst, ie->idx) : ie->val;
              isMethod = ie->kind == MS_IC_METHOD;
              have = true;
            }
          }
          if (!have) {
            MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
            if (name == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            if (msInstanceFindAttr(inst, name, &mval, &isMethod)) {
              have = true;
              if (is != NULL && !is->mega) {  // T022：解析结果填充（静态永不缓存，Errata 2026-11-15）
                if (isMethod && msIsCallableObj(&mval)) {
                  msIcFill(vm, is, (MsObj*)inst->shape, MS_IC_METHOD, 0, mval);
                } else {
                  int32_t slot;
                  if (msShapeSlotOf(inst, name, &slot)) {
                    msIcFill(vm, is, (MsObj*)inst->shape, MS_IC_FIELD, (uint16_t)slot, msValueNil());
                  }
                }
              }
            }
          }
          if (have) {
            if (isMethod && msIsCallableObj(&mval)) {
              // 脚本方法：栈形 [recv, a1..an] → [fn, recv, a1..an]（recv 作帧 slot 0 = this）
              if (!msVmPush(vm, msValueNil())) {  // 上移占位（扩容安全；溢出槽已置）
                goto dispatchExit;
              }
              MsValue* slot0 = &vm->stack[vm->stackTop - argc - 2];
              memmove(slot0 + 1, slot0, sizeof(MsValue) * (size_t)(argc + 1));
              *slot0 = mval;
              frame->ip = ip;
              if (!msVmSetupCall(vm, argc + 1)) {
                vm->errLine = chunkLineAt(chunk, instrOff);
                UNWIND_OR_EXIT();  // T023：方法直调装配错可捕获（callErr 已产真实异常）
                NEXT();
              }
              if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
                msVmGeneratorSuspendEntry(vm);  // T019：生成器方法 → 入口即挂起（协程即调用结果）
                if (vm->hasError) {
                  goto dispatchExit;  // OOM 槽已置
                }
                frame = &vm->frames[vm->frameCount - 1];  // 回调用方帧续执行
                chunk = frame->chunk;
                code = chunk->code;
                consts = chunk->consts;
                ip = frame->ip;
                NEXT();
              }
              frame = &vm->frames[vm->frameCount - 1];
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            // 字段/静态值命中：普通调用语义（无 this 注入；OP_CALL 同款三分支）
            if (mval.kind == MS_VAL_NATIVE) {
              vm->stack[vm->stackTop - argc - 1] = mval;  // recv 槽 ← native 值（实参原位 root）
              if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
                UNWIND_OR_EXIT();
                NEXT();
              }
              MsValue r = mval.as.native(vm, argc, &vm->stack[vm->stackTop - argc]);
              if (vm->hasError) {
                UNWIND_OR_EXIT();  // T023：native 内部 raise → 外层捕获可续跑（结果压栈跳过）
                NEXT();
              }
              vm->stackTop -= argc + 1;
              msVmPush(vm, r);
              frame = &vm->frames[vm->frameCount - 1];  // native 可嵌套扩 frames（T018）：重取缓存
              NEXT();
            }
            if (msIsCallableObj(&mval)) {
              vm->stack[vm->stackTop - argc - 1] = mval;  // recv 槽 ← 函数值
              frame->ip = ip;
              if (!msVmSetupCall(vm, argc)) {
                vm->errLine = chunkLineAt(chunk, instrOff);
                UNWIND_OR_EXIT();  // T023：字段/类属性调用装配错可捕获（callErr 已产真实异常）
                NEXT();
              }
              if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
                msVmGeneratorSuspendEntry(vm);  // T019：生成器值调用 → 入口即挂起（体不执行）
                if (vm->hasError) {
                  goto dispatchExit;  // OOM 槽已置
                }
                frame = &vm->frames[vm->frameCount - 1];  // 回调用方帧续执行
                chunk = frame->chunk;
                code = chunk->code;
                consts = chunk->consts;
                ip = frame->ip;
                NEXT();
              }
              frame = &vm->frames[vm->frameCount - 1];
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            RUNTIME_ERROR("TypeError: '%.*s' attribute '%.*s' is not callable", iklen, ikname,
                          (int)consts[k].as.text.len, consts[k].as.text.start);
          }
          if (!have && msExcIsExceptionClass(vm, inst->klass)) {
            // T023：异常实例 .str()/.repr() 回退（07 §4）——属性名查未中才走（用户方法/字段优先）；
            // 复用公共形态面：__str__/__repr__ → 异常形态 → 默认全优先链（nativeStr/nativeRepr 同源）
            bool wantStr = consts[k].as.text.len == 3 && memcmp(consts[k].as.text.start, "str", 3) == 0;
            bool wantRepr = consts[k].as.text.len == 4 && memcmp(consts[k].as.text.start, "repr", 4) == 0;
            if (wantStr || wantRepr) {
              if (argc != 0) {
                RUNTIME_ERROR("ArgumentError: %.*s expects no arguments, got %d", (int)consts[k].as.text.len,
                              consts[k].as.text.start, argc);
              }
              MsValue recv = args[0];  // 值拷贝：形态内部 push 可搬移栈，args 指针不跨分配复用（nativeStr 纪律）
              MsObjString* f = wantStr ? msValueStrForm(vm, &recv) : msValueReprForm(vm, &recv);  // recv 栈 root
              if (f == NULL) {
                if (!vm->hasError) {
                  RUNTIME_ERROR("RuntimeError: out of memory");
                }
                goto dispatchExit;  // 形态链错误槽已置
              }
              MsValue rv = msValueObj(&f->head);
              vm->stackTop -= argc + 1;  // 弹 recv+args（f 在寄存器；push 无 GC 窗口——native 路径同款）
              if (!msVmPush(vm, rv)) {
                goto dispatchExit;  // StackOverflow 槽已置
              }
              frame = &vm->frames[vm->frameCount - 1];  // __str__/__repr__ 可嵌套扩 frames：重取缓存
              NEXT();
            }
          }
          RUNTIME_ERROR("AttributeError: '%.*s' has no attribute '%.*s'", iklen, ikname,
                        (int)consts[k].as.text.len, consts[k].as.text.start);
        }
        if (args[0].kind == MS_VAL_OBJ && args[0].as.obj->type == MS_OBJ_CLASS) {  // T020：类方法/静态直调
          MsObjClass* klass = (MsObjClass*)args[0].as.obj;
          int klen = 1;  // 类名（错误措辞；C 直构防御 '?'）
          const char* kname = "?";
          if (klass->name != NULL) {
            klen = (int)klass->name->byteLen;
            kname = klass->name->bytes;
          }
          MsValue mval = msValueNil();  // W4 流分析：命中/慢路径合流下须定初值
          bool isMethod = false;  // 均按 06 §3 形态调用：static 无 this、普通方法显式传接收者
          bool have = false;
          MsIcSlot* is = ics != MS_ICSentinel && frame->ic != NULL ? &frame->ic[ics] : NULL;
          if (is != NULL && !is->mega) {  // T022：Class 键 PIC（命中仅方法值：按 06 §3 显式形态直调）
            const MsIcEntry* ie = msIcProbe(vm, is, args[0].as.obj);
            if (ie != NULL) {
              mval = ie->val;
              isMethod = false;
              have = true;
            }
          }
          if (!have) {
            MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
            if (name == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            if (msClassFindAttr(klass, name, &mval, &isMethod)) {
              have = true;
              if (is != NULL && !is->mega && isMethod) {  // T022 Errata：仅方法入缓存（statics 可变）
                msIcFill(vm, is, args[0].as.obj, MS_IC_VALUE, 0, mval);
              }
            }
          }
          if (have) {
            if (msIsCallableObj(&mval)) {  // 脚本函数值：recv 槽 ← fn，实参原位（无 this 注入）
              vm->stack[vm->stackTop - argc - 1] = mval;
              frame->ip = ip;
              if (!msVmSetupCall(vm, argc)) {
                vm->errLine = chunkLineAt(chunk, instrOff);
                UNWIND_OR_EXIT();  // T023：字段/类属性调用装配错可捕获（callErr 已产真实异常）
                NEXT();
              }
              if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
                msVmGeneratorSuspendEntry(vm);  // T019：生成器 → 入口即挂起（协程即调用结果）
                if (vm->hasError) {
                  goto dispatchExit;
                }
                frame = &vm->frames[vm->frameCount - 1];  // 回调用方帧续执行
                chunk = frame->chunk;
                code = chunk->code;
                consts = chunk->consts;
                ip = frame->ip;
                NEXT();
              }
              frame = &vm->frames[vm->frameCount - 1];
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            if (mval.kind == MS_VAL_NATIVE) {  // 类属性持有 native 值：直调（实参原位 root）
              vm->stack[vm->stackTop - argc - 1] = mval;  // recv 槽 ← native 值
              if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
                UNWIND_OR_EXIT();
                NEXT();
              }
              MsValue r = mval.as.native(vm, argc, &vm->stack[vm->stackTop - argc]);
              if (vm->hasError) {
                UNWIND_OR_EXIT();  // T023：native 内部 raise → 外层捕获可续跑（结果压栈跳过）
                NEXT();
              }
              vm->stackTop -= argc + 1;
              msVmPush(vm, r);
              frame = &vm->frames[vm->frameCount - 1];  // native 可嵌套扩 frames（T018）：重取缓存
              NEXT();
            }
            RUNTIME_ERROR("TypeError: class '%.*s' attribute '%.*s' is not callable", klen, kname,
                          (int)consts[k].as.text.len, consts[k].as.text.start);
          }
          RUNTIME_ERROR("AttributeError: class '%.*s' has no attribute '%.*s'", klen, kname,
                        (int)consts[k].as.text.len, consts[k].as.text.start);
        }
        if (args[0].kind == MS_VAL_OBJ && args[0].as.obj->type == MS_OBJ_MODULE) {  // T024：模块导出直调
          MsObjModule* mod = (MsObjModule*)args[0].as.obj;
          const char* mn = consts[k].as.text.start;
          int32_t ml = consts[k].as.text.len;
          MsValue mval = msValueNil();
          if (msModuleIsPrivate(mn, ml) || !msModuleGetExport(vm, mod, mn, ml, &mval)) {  // 09 §3 §7
            RUNTIME_ERROR("AttributeError: module '%.*s' has no attribute '%.*s'",
                          (int)mod->name->byteLen, mod->name->bytes, (int)ml, mn);
          }
          if (msIsCallableObj(&mval)) {  // 脚本函数值：recv 槽 ← fn（类静态同款，无 this 注入）
            vm->stack[vm->stackTop - argc - 1] = mval;
            frame->ip = ip;
            if (!msVmSetupCall(vm, argc)) {
              vm->errLine = chunkLineAt(chunk, instrOff);
              UNWIND_OR_EXIT();
              NEXT();
            }
            if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
              msVmGeneratorSuspendEntry(vm);  // T019：生成器 → 入口即挂起（协程即调用结果）
              if (vm->hasError) {
                goto dispatchExit;
              }
              frame = &vm->frames[vm->frameCount - 1];
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            frame = &vm->frames[vm->frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = frame->ip;
            NEXT();
          }
          if (mval.kind == MS_VAL_NATIVE) {  // native 值直调（实参原位 root；类静态同款）
            vm->stack[vm->stackTop - argc - 1] = mval;
            if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
              UNWIND_OR_EXIT();
              NEXT();
            }
            MsValue r = mval.as.native(vm, argc, &vm->stack[vm->stackTop - argc]);
            if (vm->hasError) {
              UNWIND_OR_EXIT();
              NEXT();
            }
            vm->stackTop -= argc + 1;
            msVmPush(vm, r);
            frame = &vm->frames[vm->frameCount - 1];
            NEXT();
          }
          RUNTIME_ERROR("TypeError: module '%.*s' attribute '%.*s' is not callable",
                        (int)mod->name->byteLen, mod->name->bytes, (int)ml, mn);
        }
        MsMethodRef ref;
        if (methodRefLookup(&args[0], consts[k].as.text.start, consts[k].as.text.len, &ref) == 0) {
          if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
            UNWIND_OR_EXIT();
            NEXT();
          }
          args = &vm->stack[vm->stackTop - argc - 1];  // ensure 可扩容搬移：args 重取
          MsValue r = ref.fn(vm, argc + 1, args);
          vm->stackTop -= argc + 1;
          if (vm->hasError) {  // 方法内置槽：统一 unwind（T023：外层捕获可续跑）
            UNWIND_OR_EXIT();
            NEXT();  // resume：方法结果压栈跳过（失败无结果）
          }
          msVmPush(vm, r);
          frame = &vm->frames[vm->frameCount - 1];  // 高阶方法可嵌套扩 frames（T018）：重取缓存
          NEXT();
        }
        RUNTIME_ERROR("TypeError: '%s' has no method '%.*s'", msValueTypeName(&args[0]),
                      (int)consts[k].as.text.len, consts[k].as.text.start);
      }

      OPCODE(OP_RETURN) {
        MsValue ret = vm->stack[vm->stackTop - 1];  // peek 不先弹：C 局部脱离 root 面——defer 调用含
        // GC 窗口（msVmCallValue 分配），pop 入局部后堆对象返回值被扫即悬垂（review High UAF）；
        // 值留栈顶跨 defers 标记，净尽后方弹（失败路径整栈经 unwind 废弃，不经弹点）
        MsFrame* cur = &vm->frames[vm->frameCount - 1];
        int32_t base = cur->base;
        // T023 Task 7：帧出口 defer（04 §7 LIFO 尽力）——先于 try 残弹/upvalue 闭合/弹帧执行；
        // 失败异常替换 return 值（raise + unwind：同帧记录已由编译 POP_TRY 链弹净，unwind 外搜接管）
        if (cur->defers != NULL && cur->defers->count > 0) {
          frame->ip = ip;  // trace 语境同步（defer 调用内再抛时本帧行号准确）
          MsValue lastErr = msValueNil();
          if (!msRunFrameDefers(vm, vm->frameCount - 1, &lastErr)) {
            if (msIsNil(&lastErr)) {
              msVmRaiseFromSlot(vm, chunkLineAt(chunk, instrOff));  // OOM 兜底（curExc nil 直建）
            } else {
              msVmRaise(vm, &lastErr);  // defer 异常替换返回值（trace 首抛已挂即保留）
            }
            UNWIND_OR_EXIT();
            NEXT();  // resume：外层捕获续跑（本帧已被 unwind 弹出）
          }
          cur = &vm->frames[vm->frameCount - 1];  // defer 调用可嵌套扩 frames（realloc 搬移）：重取
          base = cur->base;
          // T026：嵌套运行窗口可移动对象——defer 回调窗口内 GC 可移动返回值对象：入口 peek 的 C 副本
          // 即旧址（旧址回写结果槽 = 调用方拿到失效对象）；值始终留栈顶 root，窗口后重取
          ret = vm->stack[vm->stackTop - 1];
        }
        vm->stackTop--;  // 弹返回值（defers 净尽后；成功路径各调用对称，栈顶即返回值位）
        // T023 防御：弹本帧 try 记录（编译器 Task 5/6 发射 POP_TRY 配对；此处兜早退/穿透路径残留
        // ——防 frameBase 复用错配。错误路径不经此（PRE_DISPATCH 已中止），unwind 自行弹帧无双重弹）
        while (vm->tryCount > 0 && vm->tryStack[vm->tryCount - 1].frameBase >= cur->base) {
          vm->tryCount--;
        }
        msVmCloseUpvalues(vm, &vm->stack[base]);  // 帧返回：闭合其全部仍开放 upvalue（T018 §6）
        vm->frameCount--;
        if (vm->frameCount == 0) {  // 模块帧：返回值弃置，栈归零（主 G）
          if (vm->g == vm->sched->mainG) {
            vm->stackTop = base;
          } else {
            vm->stack[base] = ret;  // T029：go 入口帧——返回值留存栈 root，worker 交 Future
            vm->stackTop = base + 1;
          }
          goto dispatchExit;
        }
        vm->stack[base - 1] = ret;  // callee 槽改写返回值
        vm->stackTop = base;
        if (vm->frameCount < entry) {
          goto dispatchExit;  // 嵌套 runFrames 收口（msVmCallValue 接入点，Task 5）
        }
        frame = &vm->frames[vm->frameCount - 1];
        chunk = frame->chunk;
        code = chunk->code;
        consts = chunk->consts;
        ip = frame->ip;
        NEXT();
      }

      OPCODE(OP_NEW_CLASS) {  // <const name> <u8 baseCount>：栈 [b1..bn] → [class]
        READ_OPERAND(k);
        int32_t n = code[ip++];
        MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
        if (name == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        MsObjClass* klass = msObjClassNew(vm, name);
        if (klass == NULL) {
          if (!vm->hasError) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          goto dispatchExit;  // StackOverflow 槽已置（构造器内部 push）
        }
        if (n == 0) {
          if (!msVmPush(vm, msValueObj(&klass->head))) {  // 无 bases：类即压栈 root
            goto dispatchExit;  // StackOverflow 槽已置
          }
          NEXT();
        }
        bool basesOom = false;  // RUNTIME_ERROR 尾含 ERROR_RESUME_NEXT()：循环内禁直用，出循环收口
        for (int32_t i = 0; i < n; i++) {  // bases 先拷贝（listPush 为 malloc 路径无 GC 点；源槽未动）
          if (!msObjListPush(vm, klass->bases, vm->stack[vm->stackTop - n + i])) {
            basesOom = true;
            break;
          }
        }
        if (basesOom) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stack[vm->stackTop - n] = msValueObj(&klass->head);  // 类占 b1 槽（即刻 root）
        vm->stackTop -= n - 1;  // [b1..bn] → [class]：净弹 n-1（类留栈顶）
        NEXT();
      }

      OPCODE(OP_DEFINE_METHOD) {  // <const name> <u8 flags>：栈 [class, value] → [class]
        READ_OPERAND(k);
        ms_u8 flags = code[ip++];
        MsObjClass* klass = (MsObjClass*)vm->stack[vm->stackTop - 2].as.obj;  // 类为 perm：跨 intern 窗口稳定
        MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
        if (name == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        // T026：嵌套运行窗口（put/push 可再入用户代码命中回边安全点——分配点自身恒不回收，
        // 安全线由回边回收）——value（函数/闭包可 young）自栈槽取用，上方 C 局部副本即旧址
        //（put 存旧址 / owner 写落旧址 → 该方法永久损坏）
        const MsValue* value = &vm->stack[vm->stackTop - 1];
        MsValue key = msValueObj(&name->head);
        bool ok = true;
        if ((flags & MS_DEFM_STATIC) != 0) {
          ok = msObjMapPut(vm, klass->statics, &key, value) == MS_MAP_OK;
        } else if ((flags & MS_DEFM_FIELD) != 0) {
          ok = msObjListPush(vm, klass->fieldNames, key);
          if (ok && (flags & MS_DEFM_FIELD_DEF) != 0) {
            ok = msObjMapPut(vm, klass->fieldDefaults, &key, value) == MS_MAP_OK;
          }
        } else {
          ok = msObjMapPut(vm, klass->methods, &key, value) == MS_MAP_OK;
          if (ok && msIsCallableObj(value)) {  // 普通方法回填 owner（super 用）
            msCallableFn(value)->owner = klass;
          }
        }
        if (!ok) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stackTop--;  // 弹 value（class 留栈顶）
        NEXT();
      }

      OPCODE(OP_INHERIT_INIT) {  // 栈 [class] → [class]：MRO（冲突 = SyntaxError 等价）
        MsObjClass* klass = (MsObjClass*)vm->stack[vm->stackTop - 1].as.obj;
        if (!msClassBuildMro(vm, klass)) {
          vm->errLine = chunkLineAt(chunk, instrOff);
          goto dispatchExit;  // 错误槽已置（SyntaxError/TypeError/OOM/StackOverflow）
        }
        NEXT();
      }

      OPCODE(OP_SET_ATTR) {  // <const name>：弹 [obj, value]（无压栈，SET_INDEX 同款）
        READ_OPERAND(k);
        MsValue obj = vm->stack[vm->stackTop - 2];  // 类型分派即时读（value 一律自栈槽取用，见下）
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_INSTANCE) {  // 实例字段写（首赋创建）
          MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
          if (name == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          // T026：嵌套运行窗口（fieldSet 可再入用户代码命中回边安全点——分配点自身恒不回收，
          // 安全线由回边回收）——obj/value 的上方 C 局部副本即旧址，改自栈槽取用
          if (!msShapeFieldSet(vm, (MsObjInstance*)vm->stack[vm->stackTop - 2].as.obj, name,
                               &vm->stack[vm->stackTop - 1])) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stackTop -= 2;
          NEXT();
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_CLASS) {  // 类属性写（可新建）
          MsObjClass* klass = (MsObjClass*)obj.as.obj;
          MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
          if (name == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          MsValue key = msValueObj(&name->head);
          // T026：value 自栈槽取用（intern 窗口可移动其对象；上方 C 局部副本即旧址）
          if (msObjMapPut(vm, klass->statics, &key, &vm->stack[vm->stackTop - 1]) != MS_MAP_OK) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stackTop -= 2;
          NEXT();
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_MODULE) {  // T024（09 §7）：命名空间只读
          // （模块体内写自身全局走 STORE_GLOBAL 直写 ns，不经本指令——外部写一律拒绝）
          RUNTIME_ERROR("AttributeError: module namespace is read-only");
        }
        RUNTIME_ERROR("TypeError: '%s' does not support attribute assignment", msValueTypeName(&obj));
      }

      OPCODE(OP_GET_ATTR) {  // <const name> <u8 ic>：string/实例方法物化 bound / 实例·类属性读（T020）
        READ_OPERAND(k);
        ms_u8 ics = code[ip++];  // T022：IC 槽（哨兵/无块 → is=NULL 恒慢路径）
        MsValue recv = vm->stack[vm->stackTop - 1];  // peek：物化分配期间接收者在栈
        if (msIsCallableObj(&recv)) {  // 函数内省属性（值语义非方法，05 §6；T018 Task 5）
          MsValue attr;
          if (msFuncAttrGet(vm, &recv, consts[k].as.text.start, consts[k].as.text.len, &attr)) {
            vm->stack[vm->stackTop - 1] = attr;  // 内省产物覆盖接收者槽（分配期接收者在栈 root）
            NEXT();
          }
          if (vm->hasError) {  // 内省 OOM 槽已置（miss 无槽，落下方方法查找）
            goto dispatchExit;
          }
        }
        if (recv.kind == MS_VAL_OBJ && recv.as.obj->type == MS_OBJ_INSTANCE) {  // T020：实例属性读（06 §4）
          MsObjInstance* inst = (MsObjInstance*)recv.as.obj;
          MsIcSlot* is = ics != MS_ICSentinel && frame->ic != NULL ? &frame->ic[ics] : NULL;
          if (is != NULL && !is->mega) {  // T022：Shape 键 PIC（shape 同一 ⇒ 布局同构）
            const MsIcEntry* ie = msIcProbe(vm, is, (MsObj*)inst->shape);
            if (ie != NULL) {
              if (ie->kind == MS_IC_FIELD) {  // 字段直读：内联/溢出槽现取（不缓存值）
                vm->stack[vm->stackTop - 1] = msShapeSlotRead(inst, ie->idx);
                NEXT();
              }
              if (ie->kind == MS_IC_METHOD) {  // 方法物化 bound（ie->val 随注册表 root）；与慢路径物化改动须两侧同步
                msVmPush(vm, ie->val);
                if (vm->hasError) {  // push 溢出：后续 -2 槽操作会越界，须立即 unwind
                  goto dispatchExit;
                }
                MsObjBoundMethod* bound = msObjBoundNew(vm, recv, ie->val);
                if (bound == NULL) {
                  RUNTIME_ERROR("RuntimeError: out of memory");
                }
                vm->stack[vm->stackTop - 2] = msValueObj(&bound->head);
                vm->stackTop--;
                NEXT();
              }
              vm->stack[vm->stackTop - 1] = ie->val;  // VALUE：不可变值现取（方法函数；静态可变不入 IC）
              NEXT();
            }
          }
          MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
          if (name == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          MsValue attr;
          bool isMethod;
          int32_t slot;  // T022：FIELD 填充用槽位（msShapeSlotOf）
          if (msInstanceFindAttr(inst, name, &attr, &isMethod)) {  // 字段 → MRO methods → MRO statics
            if (isMethod && msIsCallableObj(&attr)) {  // 方法物化 bound（06 §3：绑定原实例）；与 IC 命中物化改动须两侧同步
              msVmPush(vm, attr);  // 方法值先落栈 root（接收者槽未动）
              if (vm->hasError) {  // push 溢出：后续 -2 槽操作会越界，须立即 unwind
                goto dispatchExit;
              }
              MsObjBoundMethod* bound = msObjBoundNew(vm, recv, attr);
              if (bound == NULL) {
                RUNTIME_ERROR("RuntimeError: out of memory");
              }
              vm->stack[vm->stackTop - 2] = msValueObj(&bound->head);  // bound 覆盖接收者槽
              vm->stackTop--;  // 弹方法值
              if (is != NULL && !is->mega) {  // T022：填充 METHOD（val=方法值，随注册表 root）
                msIcFill(vm, is, (MsObj*)inst->shape, MS_IC_METHOD, 0, attr);
              }
              NEXT();
            }
            vm->stack[vm->stackTop - 1] = attr;  // 字段/静态值覆盖接收者槽（intern 窗口 recv 在栈 root）
            if (is != NULL && !is->mega && msShapeSlotOf(inst, name, &slot)) {
              // T022：仅字段缓存槽位（命中现读）；MRO 静态可变（类外可写）——值不缓存恒走慢路径
              msIcFill(vm, is, (MsObj*)inst->shape, MS_IC_FIELD, (uint16_t)slot, msValueNil());
            }
            NEXT();
          }
          int iklen = 1;  // 类名（AttributeError 措辞；C 直构防御 '?'）
          const char* ikname = "?";
          if (inst->klass != NULL && inst->klass->name != NULL) {
            iklen = (int)inst->klass->name->byteLen;
            ikname = inst->klass->name->bytes;
          }
          RUNTIME_ERROR("AttributeError: '%.*s' has no attribute '%.*s'", iklen, ikname,
                        (int)consts[k].as.text.len, consts[k].as.text.start);
        }
        if (recv.kind == MS_VAL_OBJ && recv.as.obj->type == MS_OBJ_CLASS) {  // T020：类属性读
          // MRO 查（各级 methods → statics，06 §4）；方法值按 06 §3 显式形式原样返回
          // （Class.method(this, args)）
          MsIcSlot* is = ics != MS_ICSentinel && frame->ic != NULL ? &frame->ic[ics] : NULL;
          if (is != NULL && !is->mega) {  // T022：Class 键（方法值按 06 §3 原样返回）
            const MsIcEntry* ie = msIcProbe(vm, is, recv.as.obj);
            if (ie != NULL) {
              vm->stack[vm->stackTop - 1] = ie->val;
              NEXT();
            }
          }
          MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
          if (name == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          MsValue attr;
          bool isMethod;  // 已按 06 §3 原样返回
          if (msClassFindAttr((MsObjClass*)recv.as.obj, name, &attr, &isMethod)) {
            vm->stack[vm->stackTop - 1] = attr;  // 接收者槽改写（intern 窗口 recv 在栈 root）
            if (is != NULL && !is->mega && isMethod) {
              // T022：仅方法值缓存（函数体恒定）；静态可变（类外可写）——不缓存恒走慢路径
              msIcFill(vm, is, recv.as.obj, MS_IC_VALUE, 0, attr);
            }
            NEXT();
          }
          MsObjClass* klass = (MsObjClass*)recv.as.obj;  // 类名（C 直构防御 '?'）
          int klen = 1;
          const char* kname = "?";
          if (klass->name != NULL) {
            klen = (int)klass->name->byteLen;
            kname = klass->name->bytes;
          }
          RUNTIME_ERROR("AttributeError: class '%.*s' has no attribute '%.*s'", klen, kname,
                        (int)consts[k].as.text.len, consts[k].as.text.start);
        }
        MsMethodRef ref;
        if (recv.kind == MS_VAL_OBJ && recv.as.obj->type == MS_OBJ_MODULE) {  // T024（09 §3 §7）：
          MsObjModule* mod = (MsObjModule*)recv.as.obj;  // __name__/__file__/导出名经 ns 直查；单 _ 私有
          const char* mn = consts[k].as.text.start;      // 不可见（dunder 豁免）；不设 IC（冷路径同函数属性）
          int32_t ml = consts[k].as.text.len;
          if (msModuleIsPrivate(mn, ml) || !msModuleGetExport(vm, mod, mn, ml, &vm->stack[vm->stackTop - 1])) {
            RUNTIME_ERROR("AttributeError: module '%.*s' has no attribute '%.*s'",
                          (int)mod->name->byteLen, mod->name->bytes, (int)ml, mn);
          }
          NEXT();
        }
        if (methodRefLookup(&recv, consts[k].as.text.start, consts[k].as.text.len, &ref) == 0) {
          MsObjNative* native = msObjNativeNew(vm, ref.fn, ref.name, ref.nameLen);
          if (native == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          msVmPush(vm, msValueObj(&native->head));  // native 落栈保活（接收者槽未动：两次分配均有 Root）
          if (vm->hasError) {  // push 溢出：后续裸栈操作（-2 槽）会越界，须立即 unwind（Task 8 review）
            goto dispatchExit;
          }
          MsObjBoundMethod* bound = msObjBoundNew(vm, recv, msValueObj(&native->head));
          if (bound == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stack[vm->stackTop - 2] = msValueObj(&bound->head);  // bound 覆盖接收者槽
          vm->stackTop--;  // 弹 native
          NEXT();
        }
        RUNTIME_ERROR("TypeError: '%s' has no attribute '%.*s'", msValueTypeName(&recv),
                      (int)consts[k].as.text.len, consts[k].as.text.start);
      }

      OPCODE(OP_GET_SUPER) {  // <const name> <u8 ic>：栈 [this] → [bound/值]（定义类 MRO 下一类起查，06 §2）
        READ_OPERAND(k);
        (void)code[ip++];  // icSlot（T022）
        MsValue recv = vm->stack[vm->stackTop - 1];  // this（编译器限定方法直层，slot 0）
        MsObjClosure* cl = frame->closure;           // 方法帧恒闭包（编译器保证：方法必 CLOSURE 物化）
        if (cl == NULL || cl->fn->owner == NULL) {
          RUNTIME_ERROR("RuntimeError: 'super' outside method");
        }
        MsObjClass* owner = cl->fn->owner;
        MsObjString* name = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
        if (name == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        MsValue found;
        bool isMethod;
        if (msClassFindAttrAfter(owner, name, &found, &isMethod)) {
          if (!isMethod) {  // 类属性/静态：原值返回（this 让位）
            vm->stack[vm->stackTop - 1] = found;
            NEXT();
          }
          msVmPush(vm, found);  // 方法值先落栈 root（物化窗口）
          if (vm->hasError) {   // push 溢出：后续 -2 槽操作会越界，须立即 unwind（同 OP_GET_ATTR）
            goto dispatchExit;
          }
          MsObjBoundMethod* bound = msObjBoundNew(vm, recv, found);
          if (bound == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stack[vm->stackTop - 2] = msValueObj(&bound->head);  // bound 覆盖 this 槽（recv 原绑定）
          vm->stackTop--;                                          // 弹方法值
          NEXT();
        }
        RUNTIME_ERROR("AttributeError: 'super' has no attribute '%.*s'", (int)consts[k].as.text.len,
                      consts[k].as.text.start);
      }

      OPCODE(OP_JMP) {
        READ_OPERAND(t);
        if (t < ip) {
          gcSafepoint(vm);  // 反向跳转即回边：GC 安全点（T026——处理器入口无跨操作码裸指针）
          if (vm->hasError) {  // 安全点 OOM 置槽：同步顶帧行号/errLine（同 RUNTIME_ERROR 纪律），
            frame = &vm->frames[vm->frameCount - 1];  // 不重复 raise——PRE_DISPATCH 即收口
            frame->ip = ip;
            vm->errLine = chunkLineAt(chunk, instrOff);
            NEXT();
          }
        }
        ip = t;
        NEXT();
      }

      OPCODE(OP_JMP_IF_FALSE) {
        READ_OPERAND(t);
        MsValue v = pop(vm);
        if (!msValueIsTruthy(&v)) {
          ip = t;
        }
        NEXT();
      }

      OPCODE(OP_JMP_IF_TRUE) {
        READ_OPERAND(t);
        MsValue v = pop(vm);
        if (msValueIsTruthy(&v)) {
          ip = t;
        }
        NEXT();
      }

      OPCODE(OP_JMP_IF_FALSE_OR_POP) {  // &&：假跳保留值 / 真弹出
        READ_OPERAND(t);
        if (!msValueIsTruthy(&vm->stack[vm->stackTop - 1])) {
          ip = t;
        } else {
          (void)pop(vm);
        }
        NEXT();
      }

      OPCODE(OP_JMP_IF_TRUE_OR_POP) {  // ||：真跳保留值 / 假弹出
        READ_OPERAND(t);
        if (msValueIsTruthy(&vm->stack[vm->stackTop - 1])) {
          ip = t;
        } else {
          (void)pop(vm);
        }
        NEXT();
      }

      OPCODE(OP_POP_JUMP_IF_NIL) {
        READ_OPERAND(t);
        MsValue v = pop(vm);
        if (v.kind == MS_VAL_NIL) {
          ip = t;
        }
        NEXT();
      }

      OPCODE(OP_CHECK_TYPE) {  // 类型 switch 比较链（class 归 T020）：弹值压 bool
        READ_OPERAND(k);
        MsValue v = pop(vm);
        const ConstEntry* name = &consts[k];
        const char* tn = msValueTypeName(&v);
        msVmPush(vm, msValueBool((int32_t)strlen(tn) == name->as.text.len &&
                             memcmp(tn, name->as.text.start, (size_t)name->as.text.len) == 0));
        NEXT();
      }

      OPCODE(OP_GET_ITER) {  // 值 → 迭代器（05 §4 协议；分配期源在栈 root）
        MsValue it;
        if (!msIterFromValue(vm, vm->stack[vm->stackTop - 1], &it)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        vm->stack[vm->stackTop - 1] = it;
        NEXT();
      }

      OPCODE(OP_FOR_ITER) {  // <t exit>：有值压值；耗尽弹迭代器并跳出（协议语义等价 nil 哨兵）
        READ_OPERAND(t);
        gcSafepoint(vm);  // 每轮迭代即回边：GC 安全点（T026——处理器入口无跨操作码裸指针）
        if (vm->hasError) {  // 安全点 OOM 置槽：同步顶帧行号/errLine（同 RUNTIME_ERROR 纪律），
          frame = &vm->frames[vm->frameCount - 1];  // 不重复 raise——PRE_DISPATCH 即收口
          frame->ip = ip;
          vm->errLine = chunkLineAt(chunk, instrOff);
          NEXT();
        }
        MsValue it = vm->stack[vm->stackTop - 1];
        if (it.kind == MS_VAL_OBJ && it.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__next__ 协议
          MsValue r = msValueNil();
          MsDuStatus du =
              msDunderInvoke(vm, (const MsObjInstance*)it.as.obj, "__next__", 8, NULL, 0, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_MISS) {
            RUNTIME_ERROR("TypeError: FOR_ITER over non-iterator '%s'", msValueTypeName(&it));
          }
          if (r.kind == MS_VAL_NIL) {  // nil 哨兵表耗尽（06 §5）
            (void)pop(vm);
            ip = t;
            frame = &vm->frames[vm->frameCount - 1];
            NEXT();
          }
          msVmPush(vm, r);
          frame = &vm->frames[vm->frameCount - 1];
          NEXT();
        }
        if (!msIsIterator(&it)) {
          RUNTIME_ERROR("TypeError: FOR_ITER over non-iterator '%s'", msValueTypeName(&it));
        }
        MsValue item;
        if (!msIterNext(vm, it, &item)) {
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          (void)pop(vm);  // 耗尽弹迭代器（再迭代须重新 GET_ITER）
          ip = t;
          frame = &vm->frames[vm->frameCount - 1];  // MAPFN/FILTER 推进可嵌套扩 frames（T018）：重取缓存
          NEXT();
        }
        msVmPush(vm, item);
        frame = &vm->frames[vm->frameCount - 1];  // 同上
        NEXT();
      }

      OPCODE(OP_YIELD) {  // 生成器挂起（05 §4）：帧转协程、值回被调槽、经 entry 机制退出嵌套执行
        MsValue v = pop(vm);
        MsFrame* cur = &vm->frames[vm->frameCount - 1];
        MsValue* coroSlot = &vm->stack[cur->base - 1];
        if (!msIsCoroutine(coroSlot)) {  // 防御：仅 resume 装配的帧可达（编译器仅在生成器 chunk 发射）
          RUNTIME_ERROR("RuntimeError: yield outside generator resume frame");
        }
        MsObjCoroutine* co = (MsObjCoroutine*)coroSlot->as.obj;
        int32_t count = vm->stackTop - cur->base;
        gcWriteBarrierLock(vm);      // T027：已发布协程的快照批量写与 GC 整对象扫描互斥（spec §3）
        if (count > co->stackCap) {  // 快照区扩容（重联设计下无 upvalue 指入：realloc 安全）
          MsValue* grown = realloc(co->stack, sizeof(MsValue) * (size_t)count);
          MS_ASSERT(grown != NULL);
          co->stack = grown;
          co->stackCap = count;
        }
        memcpy(co->stack, &vm->stack[cur->base], sizeof(MsValue) * (size_t)count);
        co->stackTop = count;
        co->ip = ip;  // 恢复点 = YIELD 之后的指令（OPL_NONE，ip 已越过 opcode）
        co->linkCount = 0;  // 重联表重建：先收集 [base, top) 内开放 upvalue，再关闭（关闭自链摘除）
        for (MsObjUpvalue* u = vm->openUpvalues; u != NULL; u = u->next) {
          if (u->location >= &vm->stack[cur->base] && u->location < &vm->stack[vm->stackTop]) {
            MsUpvalLink link = {(int32_t)(u->location - vm->stack) - cur->base, u};
            MS_ARRAY_PUSH(co->links, co->linkCount, co->linkCap, link);
          }
        }
        // T023 Task 8：本帧 try 记录与 defers 迁入协程（偏移化）；vm->tryStack 相应弹除。
        // 自顶（内层）迁出 → parked[0]=最内、parked[count-1]=最外；恢复逆序还原 LIFO。
        // 挂起期间 parked 纯整数免标记；defers 经 markChildren 标记；弃置挂起生成器的 defer
        // 不执行（04 §7 函数出口语义——耗尽/异常到达才执行；close 类比归 T037）
        while (vm->tryCount > 0 && vm->tryStack[vm->tryCount - 1].frameBase == cur->base) {
          MsTryRecord* rec = &vm->tryStack[vm->tryCount - 1];
          MsTryPark p = {rec->catchEntry, rec->finallyEntry, rec->savedStackTop - cur->base,
                         rec->stateSlot, rec->inCatch};
          MS_ARRAY_PUSH(co->parked, co->parkedCount, co->parkedCap, p);
          vm->tryCount--;
        }
        co->defers = cur->defers;  // 接管（可为 NULL）
        if (!gcIsYoung(vm->heap, &co->head)) {
          // old 协程：挂起栈整窗快照（young 局部 memcpy 入 stack）+ defers 裸指针挂接，
          // 均无值写屏障覆盖 → 无条件标宿主卡
          gcCardMark(vm->heap, &co->head);
        }
        cur->defers = NULL;        // 帧即弹——指针防双悬
        gcWriteBarrierUnlock(vm);  // 锁区间内无分配/无用户代码；闭合 upvalue 的屏障在锁外
        msVmCloseUpvalues(vm, &vm->stack[cur->base]);
        vm->frameCount--;
        *coroSlot = v;  // 值覆盖协程槽（协程经调用方变量/迭代槽保活；覆盖至退出间无分配点）
        vm->stackTop = cur->base;
        co->state = MS_CORO_SUSPENDED;
        if (vm->frameCount < entry) {
          goto dispatchExit;  // 嵌套 runFrames 收口（恢复驱动方接管）
        }
        frame = &vm->frames[vm->frameCount - 1];  // 理论不可达（YIELD 帧恒为 resume 装配的入口帧）
        chunk = frame->chunk;
        code = chunk->code;
        consts = chunk->consts;
        ip = frame->ip;
        NEXT();
      }

      OPCODE(OP_RESUME) {  // T019：TOS 协程恢复（编译器不发射；与 C 驱动共用恢复面）
        MsValue v = vm->stack[vm->stackTop - 1];
        if (!msIsCoroutine(&v)) {
          RUNTIME_ERROR("TypeError: resume expects a generator");
        }
        MsValue out;
        if (!msVmResumeGenerator(vm, (MsObjCoroutine*)v.as.obj, &out)) {
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          out = msValueNil();  // 耗尽 → nil
        }
        frame = &vm->frames[vm->frameCount - 1];  // resume 可嵌套扩 frames（T018 同纪律）：重取缓存
        vm->stack[vm->stackTop - 1] = out;
        NEXT();
      }

      OPCODE(OP_BUILD_LIST) {  // <u8 n>：peek 直填（循环零分配）后统一弹栈（D6；GC 纪律）
        int32_t n = code[ip++];
        MsObjList* list = msObjListNew(vm);
        if (list == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        msVmPush(vm, msValueObj(&list->head));  // list 落栈保活
        if (vm->hasError) {  // push 溢出：后续槽位腾挪（-1-n 索引）会越界，须立即 unwind（同 OP_GET_ATTR）
          goto dispatchExit;
        }
        if (!msObjListReserve(vm, list, n)) {  // 分配点：n 个源值仍在栈上安全
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        const MsValue* src = &vm->stack[vm->stackTop - 1 - n];  // 首元素（list 之下）
        for (int32_t i = 0; i < n; i++) {
          list->items[i] = src[i];
        }
        list->count = n;
        vm->stack[vm->stackTop - n - 1] = vm->stack[vm->stackTop - 1];  // list 下移覆盖首源槽
        vm->stackTop -= n;  // 弹出 n 个源值，list 留栈顶（n=0 时为自赋值无害）
        NEXT();
      }

      OPCODE(OP_BUILD_MAP) {  // <u8 2n>：k1 v1 … kn vn → map（重键后者胜，序保持首插位；21 §3.9）
        int32_t n = code[ip++] / 2;
        MsObjMap* map = msObjMapNew(vm);
        if (map == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        msVmPush(vm, msValueObj(&map->head));  // map 落栈保活（源值在其下，均 root）
        if (vm->hasError) {  // push 溢出：后续槽位腾挪（-1-2n 索引）会越界，须立即 unwind（同 OP_BUILD_LIST）
          goto dispatchExit;
        }
        int putFail = 0;  // 0 = 无、1 = UNHASHABLE、2 = OOM（RUNTIME_ERROR 尾含 NEXT()：循环内禁直用）
        MsValue badKey = msValueNil();
        for (int32_t i = 0; i < n; i++) {  // T021 vm-ful put：键 __hash__/__eq__ 可触发 GC/扩栈搬移——
          // 逐轮自 stackTop 实时取源槽（旧 src 指针跨调用可悬垂；成功路径调用前后栈平衡，索引稳定）
          MsValue mk = vm->stack[vm->stackTop - 1 - 2 * n + 2 * i];  // C 局部拷贝（禁持栈内指针过窗口）
          MsValue mv = vm->stack[vm->stackTop - 2 * n + 2 * i];
          // T026：嵌套运行窗口可移动对象——键 __hash__/__eq__ 窗口内 GC 可移动 map：经栈顶 root 槽重取
          MsMapOp mop = msDunderMapPut(vm, (MsObjMap*)vm->stack[vm->stackTop - 1].as.obj, &mk, &mv);
          if (vm->hasError) {
            vm->errLine = chunkLineAt(chunk, instrOff);
            goto dispatchExit;  // 键用户错误
          }
          if (mop == MS_MAP_UNHASHABLE) {
            badKey = mk;
            putFail = 1;
            break;
          }
          if (mop == MS_MAP_OOM) {
            putFail = 2;
            break;
          }
        }
        if (putFail == 1) {
          RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&badKey));
        }
        if (putFail == 2) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stack[vm->stackTop - 2 * n - 1] = vm->stack[vm->stackTop - 1];  // map 下移覆盖首源槽
        vm->stackTop -= 2 * n;  // 弹出 2n 个源值，map 留栈顶（n=0 时为自赋值无害）
        NEXT();
      }

      OPCODE(OP_BUILD_TUPLE) {  // <u8 n>：peek 直填（单块 FAM 分配，items 预 nil）后统一弹栈（D6）
        int32_t n = code[ip++];
        MsObjTuple* t = msObjTupleNew(vm, n);
        if (t == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        msVmPush(vm, msValueObj(&t->head));  // tuple 落栈保活
        if (vm->hasError) {
          goto dispatchExit;  // push 溢出：裸槽位运算前必须 unwind（同 OP_BUILD_LIST）
        }
        const MsValue* src = &vm->stack[vm->stackTop - 1 - n];  // 首元素（tuple 之下）
        memcpy(t->items, src, sizeof(MsValue) * (size_t)n);  // 纯值拷贝无分配窗口
        vm->stack[vm->stackTop - n - 1] = vm->stack[vm->stackTop - 1];  // tuple 下移覆盖首源槽
        vm->stackTop -= n;  // 弹出 n 个源值，tuple 留栈顶（n=0 时为自赋值无害）
        NEXT();
      }

      OPCODE(OP_BUILD_SET) {  // <u8 n>：e1 … en → set（重复元素去重，插入序保持首入位）
        int32_t n = code[ip++];
        MsObjSet* set = msObjSetNew(vm);  // 构造器内部借栈自 root 双分配（D6）；返回至压栈间无分配点
        if (set == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        msVmPush(vm, msValueObj(&set->head));  // set 落栈保活（源值在其下）
        if (vm->hasError) {
          goto dispatchExit;
        }
        int addFail = 0;  // 0 = 无、1 = UNHASHABLE、2 = OOM（RUNTIME_ERROR 尾含 NEXT()：循环内禁直用）
        MsValue badElem = msValueNil();
        for (int32_t i = 0; i < n; i++) {  // T021 vm-ful add：元素 __hash__/__eq__ 可触发 GC/扩栈搬移——
          // 逐轮自 stackTop 实时取源槽（旧 src 指针跨调用可悬垂；成功路径调用前后栈平衡，索引稳定）
          MsValue ev = vm->stack[vm->stackTop - 1 - n + i];  // C 局部拷贝（禁持栈内指针过窗口）
          // T026：嵌套运行窗口可移动对象——元素 __hash__/__eq__ 窗口内 GC 可移动 set：经栈顶 root 槽重取
          MsMapOp mop = msDunderSetAdd(vm, (MsObjSet*)vm->stack[vm->stackTop - 1].as.obj, &ev);
          if (vm->hasError) {
            vm->errLine = chunkLineAt(chunk, instrOff);
            goto dispatchExit;  // 元素用户错误
          }
          if (mop == MS_MAP_UNHASHABLE) {
            badElem = ev;
            addFail = 1;
            break;
          }
          if (mop == MS_MAP_OOM) {
            addFail = 2;
            break;
          }
        }
        if (addFail == 1) {
          RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&badElem));
        }
        if (addFail == 2) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stack[vm->stackTop - n - 1] = vm->stack[vm->stackTop - 1];  // set 下移覆盖首源槽
        vm->stackTop -= n;  // 弹出 n 个源值，set 留栈顶（n=0 时为自赋值无害）
        NEXT();
      }

      OPCODE(OP_UNPACK_SEQ) {  // <u8 n>：TOS list/tuple → 弹源；不足 n 报 ValueError；按序压 items[0..n)（多余丢弃）
        int32_t n = code[ip++];
        MsValue v = vm->stack[vm->stackTop - 1];
        if (v.kind == MS_VAL_OBJ && v.as.obj->type == MS_OBJ_TUPLE) {  // tuple 同 list 语义（22 §4）
          MsObjTuple* t = (MsObjTuple*)v.as.obj;
          if (t->count < n) {
            RUNTIME_ERROR("ValueError: not enough values to unpack (expected %d, got %d)", n, t->count);
          }
          vm->stackTop--;  // 弹源：后续纯值拷贝无分配窗口
          for (int32_t i = 0; i < n; i++) {
            msVmPush(vm, t->items[i]);
          }
          NEXT();
        }
        if (msIsString(&v)) {  // T017：string 按 rune 码点解构（产出 int 序）
          MsObjString* s = (MsObjString*)v.as.obj;
          if (s->charLen < (ms_u32)n) {
            RUNTIME_ERROR("ValueError: not enough values to unpack (expected %d, got %d)", n,
                          (int)s->charLen);
          }
          ms_u32 cps[255];  // n ≤ u8 上限（编译侧 UNPACK_SEQ 计数同限）
          bool runeFail = false;  // RUNTIME_ERROR 尾含 NEXT()：循环内禁直用，出循环收口
          for (int32_t i = 0; i < n; i++) {
            // runeIndex 惰性建为分配点：源仍在栈 root（弹出前完成全部读取）
            if (!msObjStringRuneAt(vm, s, i, &cps[i])) {
              runeFail = true;
              break;
            }
          }
          if (runeFail) {
            RUNTIME_ERROR("IndexError: string index out of range");
          }
          vm->stackTop--;  // 弹源：码点已拷出，后续纯压栈
          for (int32_t i = 0; i < n; i++) {
            msVmPush(vm, msValueInt((ms_i64)cps[i]));
          }
          NEXT();
        }
        if (v.kind != MS_VAL_OBJ || v.as.obj->type != MS_OBJ_LIST) {
          RUNTIME_ERROR("TypeError: cannot unpack '%s' value", msValueTypeName(&v));
        }
        MsObjList* list = (MsObjList*)v.as.obj;
        if (list->count < n) {
          RUNTIME_ERROR("ValueError: not enough values to unpack (expected %d, got %d)", n, list->count);
        }
        vm->stackTop--;  // 弹源：后续纯值拷贝无分配窗口
        for (int32_t i = 0; i < n; i++) {
          msVmPush(vm, list->items[i]);
        }
        NEXT();
      }

      OPCODE(OP_UNPACK_STAR) {  // <u8 before> <u8 after>：前段逐值 + 中段新 list + 后段逐值
        int32_t before = code[ip++];
        int32_t after = code[ip++];
        MsValue v = vm->stack[vm->stackTop - 1];
        const MsValue* items = NULL;  // list/tuple 统一只读视图（tuple 同 list 语义，22 §4；T018 多返回解构）
        int32_t count = 0;
        if (v.kind == MS_VAL_OBJ && v.as.obj->type == MS_OBJ_TUPLE) {
          MsObjTuple* t = (MsObjTuple*)v.as.obj;
          items = t->items;
          count = t->count;
        } else if (v.kind == MS_VAL_OBJ && v.as.obj->type == MS_OBJ_LIST) {
          MsObjList* l = (MsObjList*)v.as.obj;
          items = l->items;
          count = l->count;
        } else {
          RUNTIME_ERROR("TypeError: cannot unpack '%s' value", msValueTypeName(&v));
        }
        if (count < before + after) {
          RUNTIME_ERROR("ValueError: not enough values to unpack (expected at least %d, got %d)", before + after,
                        count);
        }
        // 源保留在栈直至 rest 物化（msObjListNew 为 GC 触发点：源/已压前段均 root）
        int32_t base = vm->stackTop - 1;  // 源槽
        for (int32_t i = 0; i < before; i++) {
          msVmPush(vm, items[i]);
          if (vm->hasError) {  // push 溢出：裸槽位运算前必须 unwind
            goto dispatchExit;
          }
        }
        MsObjList* rest = msObjListNew(vm);
        if (rest == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        msVmPush(vm, msValueObj(&rest->head));
        if (vm->hasError) {
          goto dispatchExit;
        }
        int32_t mid = count - before - after;
        if (mid > 0 && !msObjListReserve(vm, rest, mid)) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        for (int32_t k = 0; k < mid; k++) {
          rest->items[k] = items[before + k];
        }
        rest->count = mid;
        for (int32_t j = 0; j < after; j++) {
          msVmPush(vm, items[before + mid + j]);
          if (vm->hasError) {
            goto dispatchExit;
          }
        }
        // 移除源槽：[src, p…, rest, s…] → [p…, rest, s…]
        memmove(&vm->stack[base], &vm->stack[base + 1],
                sizeof(MsValue) * (size_t)(before + 1 + after));
        vm->stackTop--;
        NEXT();
      }

      OPCODE(OP_CHECK_SAFEPOINT)  // 预算递减；耗尽 → 取消注入 / 抢占让出（T029，spec §3.2）
      if (--vm->safepointBudget <= 0) {
        vm->safepointBudget = MS_SAFEPOINT_BUDGET;
        const MsSafePoint sp = msSchedSafePoint(vm);
        if (sp == MS_SP_YIELD) {
          frame->ip = ip;    // 让出点：本指令之后；worker 换出本 G，恢复即重入 runFrames
          goto dispatchExit;  // 无错误——dispatchExit 的 unwind 块不触发
        }
        if (sp == MS_SP_CANCEL) {
          RUNTIME_ERROR("CancelledError: goroutine cancelled");  // 目标 G 的检查点抛出：try / catch 可捕获
        }
      }
      NEXT();

      OPCODE(OP_SPAWN) {  // <u8 argc> <u8 flags>（T029）：栈 [callee, a1..an] → [Future]；子 G 经 thunk 执行该调用
        int32_t argc = code[ip++];
        ms_u8 spawnFlags = code[ip++];
        if (!msVmSpawn(vm, argc, spawnFlags, frame->chunk, chunkLineAt(chunk, instrOff))) {
          vm->errLine = chunkLineAt(chunk, instrOff);
          UNWIND_OR_EXIT();  // OOM 已置槽并物化（外层可 catch）
          NEXT();
        }
        NEXT();
      }

      OPCODE(OP_AWAIT) {  // T029 最小形态（join，08 §5）：DONE → 结果；FAILED → 重抛；非 Future → 原值；PENDING → 挂起
        MsValue v = vm->stack[vm->stackTop - 1];
        if (!msIsFuture(&v)) {
          NEXT();  // await 非 Future 值直接返回该值（08 §4 容错）
        }
        MsObjFuture* fut = (MsObjFuture*)v.as.obj;
        if (fut->state == MS_FUT_DONE) {
          vm->stack[vm->stackTop - 1] = fut->result;
          NEXT();
        }
        if (fut->state == MS_FUT_FAILED) {
          frame->ip = ip;
          vm->errLine = chunkLineAt(chunk, instrOff);
          if (msIsNil(&fut->err)) {
            RUNTIME_ERROR("RuntimeError: goroutine failed without an exception object");
          }
          msVmRaise(vm, &fut->err);  // 重抛同一实例（trace 首抛已挂即保留）；fut 仍居栈顶 root
          UNWIND_OR_EXIT();
          NEXT();
        }
        if (vm->g->runDepth != 1) {  // 嵌套层（模块 init / 原生回调）的 C 栈无法挂起——T031 解除
          RUNTIME_ERROR("RuntimeError: cannot await a pending Future in this context");
        }
        msFuturePark(vm, fut);
        frame->ip = instrOff;  // 挂起：恢复后重执行本指令（此时 Future 已有终态）
        goto dispatchExit;
      }

      OPCODE(OP_FORMAT_STRING) {  // <const k-interp>：表达式值已在栈顶区；逐段 str 形态拼接（D10）
        // GC 纪律：两阶段全程栈 root——表达式值原位；各 form 逐个 push（list 递归内亦 push），
        // 结果一次性分配后统一弹出（分配窗口内已产出 form 无一失根）
        READ_OPERAND(k);
        const InterpSeg* segs = consts[k].as.interp.segs;
        int32_t count = consts[k].as.interp.count;
        int32_t nExpr = 0;
        for (int32_t i = 0; i < count; i++) {
          nExpr += segs[i].isExpr ? 1 : 0;
        }
        int32_t base = vm->stackTop - nExpr;  // 首表达式值槽（下标语义：push 扩容搬移后仍有效）
        int32_t j = 0;
        bool formOom = false;  // RUNTIME_ERROR 尾含 NEXT()：循环内禁直用，出循环收口
        for (int32_t i = 0; i < count; i++) {  // 阶段一：逐表达式物化 form 落栈 root
          if (!segs[i].isExpr) {
            continue;
          }
          MsObjString* form = msValueStrForm(vm, &vm->stack[base + j]);
          j++;
          if (form == NULL) {
            if (!vm->hasError) {
              formOom = true;
              break;
            }
            goto dispatchExit;  // StrForm 内 push 溢出：槽已置，栈由 dispatchExit 废弃
          }
          if (!msVmPush(vm, msValueObj(&form->head))) {
            goto dispatchExit;  // StackOverflow 槽已置
          }
        }
        if (formOom) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        ms_i64 total = 0;  // 阶段二：总长（字面段 + 栈上 form 段）
        for (int32_t i = 0, f = 0; i < count; i++) {
          if (segs[i].isExpr) {
            total += (int32_t)((const MsObjString*)vm->stack[base + nExpr + f++].as.obj)->byteLen;
          } else {
            total += segs[i].len;
          }
        }
        if (total > INT32_MAX) {
          RUNTIME_ERROR("OverflowError: format string result too large");
        }
        char* buf = malloc((size_t)total + 1);  // +1：零长结果时避开 malloc(0) 语义
        MS_ASSERT(buf != NULL);
        int32_t len = 0;
        for (int32_t i = 0, f = 0; i < count; i++) {
          const char* p;
          int32_t n;
          if (segs[i].isExpr) {
            const MsObjString* form = (const MsObjString*)vm->stack[base + nExpr + f++].as.obj;
            p = form->bytes;
            n = (int32_t)form->byteLen;
          } else {
            p = segs[i].start;
            n = segs[i].len;
          }
          memcpy(buf + len, p, (size_t)n);
          len += n;
        }
        MsObjString* result = msObjStringNew(vm, buf, len);  // 分配点：表达式值与 form 均在栈 root
        free(buf);
        if (result == NULL) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stackTop = base;  // 弹表达式值与全部 form，压结果
        msVmPush(vm, msValueObj(&result->head));
        NEXT();
      }

      // OP_RERAISE 与 OP_THROW 共体：裸 throw 由编译码 LOAD excTemp 预置值后同语义（trace 首抛已挂保留）
      OPCODE(OP_RERAISE) OPCODE(OP_THROW) {  // T023：抛栈顶值（任意值，07 §1）+ unwind-resume
        MsValue v = vm->stack[vm->stackTop - 1];  // peek：首抛探测 intern 窗口内保持栈 root
        bool firstThrow = !msIsInstance(&v) || !msExcHasTrace(vm, (MsObjInstance*)v.as.obj);
        frame->ip = ip;  // 顶帧行号同步：trace 首帧行 = 抛出点
        if (firstThrow) {
          vm->errLine = chunkLineAt(chunk, instrOff);  // M2：首抛置抛出点；重抛保留原 raise 行
        }
        if (!msExceptionsEnsure(vm)) {
          goto dispatchExit;  // OOM 槽已置（failOom errMsg + hasError）
        }
        vm->stackTop--;  // 弹出（ensure 窗口后——v 全程栈 root；raise 首句置 curExc 接管）
        msVmRaise(vm, &v);  // curExc 置位即 GC root：v 的 C 局部引用安全
        UNWIND_OR_EXIT();
        NEXT();
      }

      OPCODE(OP_PUSH_TRY) {  // T023：<t catch> <u8 stateSlot>：try 记录压栈（发射方 compileTry）。
        // finallyEntry 恒 0 起步——带 finally 的 try 由紧随其后的 PUSH_FINALLY 修订（Task 6 发射）
        READ_OPERAND(catchT);
        ms_u8 stateSlot = code[ip++];
        MsTryRecord rec = {frame->base, catchT, 0, vm->stackTop, stateSlot, false};
        MS_ARRAY_PUSH(vm->tryStack, vm->tryCount, vm->tryCap, rec);
        NEXT();
      }

      OPCODE(OP_PUSH_FINALLY) {  // T023：<t finally>：修订栈顶 try 记录 finallyEntry（Task 6 发射方；
        // 防御直驱：无记录 / 顶记录不属于本帧时忽略——不弹不建，维持记录栈一致）
        READ_OPERAND(finT);
        if (vm->tryCount > 0 && vm->tryStack[vm->tryCount - 1].frameBase == frame->base) {
          vm->tryStack[vm->tryCount - 1].finallyEntry = finT;
        }
        NEXT();
      }

      OPCODE(OP_MATCH_CATCH) {  // T023：<const class>：peek 异常 → 类匹配压 bool（异常留栈：未中链续测/重抛源）
        READ_OPERAND(k);
        const ConstEntry* name = &consts[k];
        bool hit = false;
        MsValue exc = vm->stack[vm->stackTop - 1];
        if (exc.kind == MS_VAL_OBJ && exc.as.obj->type == MS_OBJ_INSTANCE) {
          MsObjClass* klass = NULL;
          MsObjString* key = globalKey(vm, name->as.text.start, name->as.text.len);
          if (key != NULL) {  // globals 优先：用户类覆盖同频（映射自 catch 子句类型名）
            MsValue kv = msValueObj(&key->head);
            MsValue cv;
            MsObjMap* g = frame->chunk->ns != NULL ? frame->chunk->ns : vm->globals;  // T024：chunk 归属命名空间
            if (msObjMapGet(g, &kv, &cv) == MS_MAP_OK && msIsClass(&cv)) {
              klass = (MsObjClass*)cv.as.obj;
            }
          }
          if (klass == NULL) {  // builtin 回查（内置异常类经 msExcClassByName 命中）
            MsValue bv = msValueNil();
            if (msBuiltinLookup(vm, name->as.text.start, name->as.text.len, &bv) && msIsClass(&bv)) {
              klass = (MsObjClass*)bv.as.obj;
            }
          }
          if (klass != NULL) {
            hit = msClassMroContains(((const MsObjInstance*)exc.as.obj)->klass, klass);
          }
        }
        if (!msVmPush(vm, msValueBool(hit))) {
          goto dispatchExit;  // StackOverflow 槽已置
        }
        NEXT();
      }

      OPCODE(OP_POP_TRY) {  // T023：弹本帧最近 try 记录（编译码体尾/越界出口发射）
        if (vm->tryCount > 0) {
          vm->tryCount--;
        }
        NEXT();
      }

      OPCODE(OP_PUSH_DEFER) {  // T023 <u8 argc>：栈窗 [callee, a1..an] 快照入帧调度表（04 §7）。
        // bound 方法展开为 [fn|native, recv, a1..an]（argc+1，OP_CALL bound 同款栈形）——
        // 执行侧 msRunFrameDefers 走泛化 msVmCallValue（recv 居实参首的 C 调用面契约）
        const int32_t argc = code[ip++];
        MsFrame* cur = &vm->frames[vm->frameCount - 1];
        if (cur->defers == NULL) {
          cur->defers = msObjListNew(vm);  // 栈窗即 root（分配窗口安全）
          if (cur->defers == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
        }
        if (!msVmPush(vm, msValueObj(&cur->defers->head))) {  // 表落栈 root（拷贝窗口纪律）
          goto dispatchExit;  // StackOverflow 槽已置
        }
        const int32_t win = vm->stackTop - argc - 2;  // 窗口基（表 root 之下的 callee 位）
        MsValue callee = vm->stack[win];
        const int32_t recBase = cur->defers->count;  // 本记录基（半推失败回滚基线）
        int32_t recArgc = argc;  // 表内记录 argc（bound 展开 +1）
        bool ok = true;
        if (callee.kind == MS_VAL_OBJ && callee.as.obj->type == MS_OBJ_BOUND_METHOD) {
          MsObjBoundMethod* bm = (MsObjBoundMethod*)callee.as.obj;  // bm 经栈窗 root
          MsValue m = bm->method;
          if (m.kind == MS_VAL_OBJ && m.as.obj->type == MS_OBJ_NATIVE) {
            m.kind = MS_VAL_NATIVE;  // native 方法值解包 fn（调用面契约，同 OP_CALL bound 路径）
            m.as.native = ((MsObjNative*)m.as.obj)->fn;
          }
          ok = msObjListPush(vm, cur->defers, m) && msObjListPush(vm, cur->defers, bm->receiver);
          recArgc++;
        } else {
          ok = msObjListPush(vm, cur->defers, callee);
        }
        for (int32_t i = 0; ok && i < argc; i++) {  // 原实参逐一拷入（源栈槽稳定：listPush 非 GC 点）
          ok = msObjListPush(vm, cur->defers, vm->stack[win + 1 + i]);
        }
        if (ok) {
          ok = msObjListPush(vm, cur->defers, msValueInt(recArgc));  // 末位 argc（记录定界）
        }
        vm->stackTop--;  // 弹表 root
        if (!ok) {
          cur->defers->count = recBase;  // 回滚半推记录（无 argc 终结符的残表会坏 msRunFrameDefers 定界）
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stackTop -= argc + 1;  // 弹操作数窗口（恒原 argc+1 槽）
        NEXT();
      }

      TRAP_DEFAULT()
      RUNTIME_ERROR("RuntimeError: unimplemented instruction: %s", msOpNames[op]);

#if !MS_USE_COMPUTED_GOTO
    }  // switch
  }    // for(;;)
#endif

dispatchExit:
  // T028：显式出口（push 失败等直落此处的 goto，含忽略返回值的 push 经 PRE_DISPATCH 到此）若携已 raise 而未搜 catch
  // 的异常，补做 unwind-resume——溢出 可否捕获不取决于落在哪个 opcode。已 unwind 为 uncaught 者再调 msVmUnwind
  // 为空操作（frameCount < entry）； nil-curExc 直写槽错误（如 OOM 旧路径直报）仍直退
  if (vm->hasError && !msIsNil(&vm->curExc)) {
    msVmUnwind(vm, entry, &unwResumed_, &unwIp_, &unwTop_);
    if (unwResumed_) {
      vm->stackTop = unwTop_;
      frame = &vm->frames[vm->frameCount - 1];
      chunk = frame->chunk;
      code = chunk->code;
      consts = chunk->consts;
      ip = unwIp_;
      RESUME_DISPATCH();
    }
  }
  vm->g->runDepth--;  // T029：RESUME_DISPATCH 为真 goto，不会落穿到此
  return;
}
