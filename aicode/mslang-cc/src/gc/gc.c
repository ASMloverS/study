// GC 核心（T026）：堆生命周期（gcHeapInit env 解析/gcHeapFree 全释放）+ 标记分派（gcMarkSlot
// MARK 态置灰；FORWARD 态分派 gc_young.c gcForwardSlot）+ root 集扫描 + pin/区间注册表面；
// freeFn 机制（T013）：sweep/heapFree 释放对象前回调 g_freeFns，释放对象内独立分配的数据
// （如 list items）；T015 map/set 等同型容器复用。单块分配类型（string FAM）不注册即无开销
#include "gc/gc.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"
#include "gc/gc_sweep.h"
#include "gc/gc_young.h"
#include "module/module.h"
#include "obj/obj_func.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "obj/slab.h"
#include "sched/sched.h"
#include "vm/errors.h"
#include "vm/ic.h"

#define MS_GC_HEAP_MAX_DEFAULT (4ull * 1024ull * 1024ull * 1024ull)  // 23-gc §9 缺省 4G（T026 §2）

static MarkChildrenFn g_markFns[MS_OBJ_COUNT];  // 未注册 = 无 children
static FreeDataFn g_freeFns[MS_OBJ_COUNT];      // 未注册 = 无独立分配数据

void gcSetMarkFn(MsObjType type, MarkChildrenFn fn) {
  MS_ASSERT((unsigned)type < (unsigned)MS_OBJ_COUNT);  // 无符号单侧比较：规避 GCC -Wtype-limits 恒真告警
  g_markFns[type] = fn;
}

void gcSetFreeFn(MsObjType type, FreeDataFn fn) {
  MS_ASSERT((unsigned)type < (unsigned)MS_OBJ_COUNT);
  g_freeFns[type] = fn;
}

void gcHeapInit(GcHeap* heap) {
  heap->threshold = MS_GC_HEAP_MAX_DEFAULT;
  const char* env = getenv("MS_GC_HEAP_MAX");  // 先行尊重（T012 §2）：十进制字节数
  if (env != NULL && env[0] != '-') {  // 负数/溢出/尾随垃圾/0 一律回落默认
    char* end = NULL;
    errno = 0;
    unsigned long long v = strtoull(env, &end, 10);
    if (errno == 0 && end != env && *end == '\0' && v > 0) {
      heap->threshold = (size_t)v;
    }
  }
  const char* slabEnv = getenv("MS_SLAB_OFF");  // T022 调试开关：非空置位（缺省 false）
  heap->slabOff = slabEnv != NULL && slabEnv[0] != '\0';
  // 诊断压测开关（T026）：非空置位——每分配点强制 minor + 失效 from-space 载荷投毒（gc_young.c）
  const char* stressEnv = getenv("MS_GC_STRESS");
  heap->stress = stressEnv != NULL && stressEnv[0] != '\0';
  heap->gcPending = heap->gcPendingFull = false;
  platAtomicInit(&heap->phase, GC_PHASE_OFF);  // T027：major 周期阶段
  heap->conc = NULL;                           // 首次 major 惰性分配
  heap->oldFree = 0;
  heap->fullFloor = MS_GC_FULL_FLOOR;          // 首轮 pacer 下限；env 十进制字节可覆盖
  const char* floorEnv = getenv("MS_GC_FULL_FLOOR");
  if (floorEnv != NULL && floorEnv[0] != '-') {  // 负数/溢出/尾随垃圾/0 一律回落缺省
    char* end = NULL;
    errno = 0;
    unsigned long long floorBytes = strtoull(floorEnv, &end, 10);
    if (errno == 0 && end != floorEnv && *end == '\0' && floorBytes > 0) {
      heap->fullFloor = (size_t)floorBytes;
    }
  }
  const char* forceEnv = getenv("MS_FORCE_GC");  // 诊断开关：非空置位——每安全点强制 full
  heap->forceGc = forceEnv != NULL && forceEnv[0] != '\0';
  heap->gcThreadOff = false;
  heap->partialBlocks = NULL;
  heap->sweepTail = heap->sweepCursor = heap->sweepPrev = heap->sweepPermCursor = NULL;
  heap->sweepArena = NULL;
  heap->sweepEnd = NULL;
  heap->releasedBlocks = NULL;
  heap->releasedCount = heap->releasedCap = 0;
  heap->sweepPool = 0;
  heap->cycleNo = 0;
  heap->slabSeq = 0;  // T027：slab arena 序号发号器与本周期清扫范围快照零基
  memset(heap->sweepArenaEnd, 0, sizeof(heap->sweepArenaEnd));
  memset(heap->stw1Ns, 0, sizeof(heap->stw1Ns));
  memset(heap->stw2Ns, 0, sizeof(heap->stw2Ns));
  heap->stw1Count = heap->stw2Count = 0;
  heap->assistCount = heap->assistNs = heap->assistBytes = 0;
  heap->sweepNs = 0;
  heap->sweepStartNs = 0;
  heap->majorLiveBytes = 0;
  heap->guardedSeals = 0;
  heap->handles = NULL;  // T027：handle 注册表（槽 + 空位栈）空基
  heap->handleCount = heap->handleCap = 0;
  heap->handleFree = NULL;
  heap->handleFreeCount = heap->handleFreeCap = 0;
  heap->gray = NULL;
  heap->grayCount = heap->grayCap = 0;
  heap->collecting = false;
  for (int p = 0; p < MS_SLAB_COUNT; p++) {  // T022：slab 池头/计数清零（22 §9）
    heap->slabFree[p] = NULL;
    heap->slabHit[p] = 0;
    heap->slabMalloc[p] = 0;
    heap->slabRecycle[p] = 0;
  }
  gcSlabInit(heap);  // T026：chunk 定长尺寸注册 + arena 链头清零（池类 sizeof 编译期来源）
  // ---- T026 分代布局：young 双半空间 + old/perm 记账 + 统计 ----
  size_t youngKb = 256;  // 缺省 256KB（23-gc §1 起步值）
  const char* youngEnv = getenv("MS_GC_YOUNG_KB");  // 十进制 KB；非法/0/溢出一律回落缺省
  if (youngEnv != NULL && youngEnv[0] != '-') {
    char* end = NULL;
    errno = 0;
    unsigned long long kb = strtoull(youngEnv, &end, 10);
    if (errno == 0 && end != youngEnv && *end == '\0' && kb > 0 && kb <= SIZE_MAX / 1024) {
      youngKb = kb < 4 ? 4 : kb;  // 下限 4KB；kb 上限防 *1024 回绕（超限回落缺省）
    }
  }
  heap->youngSize = youngKb * 1024;
  heap->youngA = malloc(heap->youngSize);
  heap->youngB = malloc(heap->youngSize);
  MS_ASSERT(heap->youngA != NULL && heap->youngB != NULL);
  heap->youngFrom = heap->youngA;  // 起步活跃侧 = A
  heap->youngBump = heap->youngA;
  heap->youngLimit = heap->youngA + heap->youngSize;
  heap->youngBytes = 0;
  heap->youngCount = 0;
  heap->oldBlocks = heap->oldTail = NULL;
  heap->permBlocks = heap->permTail = NULL;
  heap->oldBytes = heap->permBytes = heap->slabBytes = 0;
  heap->oldCount = heap->permCount = heap->slabCount = 0;
  heap->mode = GC_MARK;  // 收集期外恒 MARK（收集入口置 FORWARD）
  heap->ranges = NULL;  // T026：区间注册表空基（块/arena 创建时登记）
  heap->rangeCount = heap->rangeCap = 0;
  heap->pins = NULL;
  heap->pinCount = heap->pinCap = 0;
  heap->toBase = heap->toBump = heap->toLimit = NULL;  // Cheney to-space 游标（收集期有效）
  heap->toCount = 0;
  heap->cardScanOwner = NULL;  // 扫描宿主（收集期外恒 NULL）
  heap->sticky = NULL;         // 粘性卡宿主向量（容量跨次复用）
  heap->stickyCount = heap->stickyCap = 0;
  heap->minorCount = heap->majorCount = heap->promotedBytes = 0;
  memset(heap->minorNs, 0, sizeof(heap->minorNs));  // 统计零基
  heap->minorNsCount = 0;
  heap->majorNs = 0;  // full 耗时累计（ns）零基（Task 7 统计输出）
  heap->heapGoal = heap->fullFloor;  // pacer 初值即下限：首个 major 前同样受约束（含只分配大对象、从不 minor 的程序）
  heap->goalRatio = 2.0;      // MS_GC_GOAL 缺省（23-gc §9）
  const char* goalEnv = getenv("MS_GC_GOAL");
  if (goalEnv != NULL) {
    char* end = NULL;
    errno = 0;
    double goal = strtod(goalEnv, &end);
    if (errno == 0 && end != goalEnv && *end == '\0' && goal > 0.0 && goal < HUGE_VAL) {
      // 非法/负/零/inf 回落缺省（"1e999" 溢出置 ERANGE 亦拒收）
      heap->goalRatio = goal;
    }
  }
}

// old/perm 块链逐对象 freeFn（释放外部数组；块本体随后 gcBlocksFree 整链释放）
static void blocksFreeData(const GcBlock* head) {
  for (const GcBlock* blk = head; blk != NULL; blk = blk->next) {
    if (blk->large) {  // 单对象块
      gcFreeData((MsObj*)blk->base);
      continue;
    }
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < blk->bump;
         obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      if (obj->flags & MS_OBJ_FREE) {
        continue;  // T027 空闲节点非对象（段首 size 覆盖整段）
      }
      gcFreeData(obj);
    }
  }
}

void gcHeapFree(GcHeap* heap) {
  gcConcurrentFree(heap);  // T027：先停 GC 线程
  // young 活跃侧步进 freeFn（对象自持外部数组：items/slots 等）；半空间整体废弃免逐对象 free，
  // 非活跃侧自上次 minor 起即空（T026 分代布局）
  for (MsObj* obj = (MsObj*)heap->youngFrom; (ms_u8*)obj < heap->youngBump;
       obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    gcFreeData(obj);
  }
  free(heap->gray);
  for (int p = 0; p < MS_SLAB_COUNT; p++) {  // T026：arena 整体释放（chunk 不可独立 free；free-list 头随之失效清空）
    heap->slabFree[p] = NULL;
    for (GcSlabArena* a = heap->slabArena[p]; a != NULL;) {
      GcSlabArena* next = a->next;
      gcRangeRemove(heap, (ms_u8*)(a + 1));  // T026：arena 数据区除名（start = 首 chunk 地址）
      free(a->inUse);
      free(a);
      a = next;
    }
    heap->slabArena[p] = heap->slabArenaTail[p] = NULL;
  }
  heap->gray = NULL;
  heap->grayCount = heap->grayCap = 0;
  heap->collecting = false;
  // ---- T026：young 缓冲释放与分代字段复位 ----
  free(heap->youngA);
  free(heap->youngB);
  heap->youngA = heap->youngB = NULL;
  heap->youngFrom = heap->youngBump = heap->youngLimit = NULL;
  heap->youngSize = heap->youngBytes = 0;
  heap->youngCount = 0;
  blocksFreeData(heap->oldBlocks);  // old/perm 对象外部数组先释放（list items/map slots 等）
  blocksFreeData(heap->permBlocks);
  for (int32_t i = 0; i < heap->releasedCount; i++) {  // 已摘链的待释放块（死 large / 整块空闲）：除名区间并释放
    gcRangeRemove(heap, heap->releasedBlocks[i]->base);
    free(heap->releasedBlocks[i]);
  }
  heap->releasedCount = 0;
  gcBlocksFree(heap, heap->oldBlocks);  // 块链整链释放 + 区间除名
  gcBlocksFree(heap, heap->permBlocks);
  MS_ASSERT(heap->rangeCount == 0);  // 块/arena 全数除名后注册表必空（防悬挂区间）
  free(heap->ranges);
  heap->ranges = NULL;
  heap->rangeCount = heap->rangeCap = 0;
  heap->oldBlocks = heap->oldTail = heap->permBlocks = heap->permTail = NULL;
  heap->oldBytes = heap->permBytes = heap->slabBytes = 0;
  heap->oldCount = heap->permCount = heap->slabCount = 0;
  heap->mode = GC_MARK;
  heap->gcPending = heap->gcPendingFull = false;
  free(heap->pins);  // pin 修正表（槽位属调用方，仅释放数组）
  heap->pins = NULL;
  heap->pinCount = heap->pinCap = 0;
  free(heap->sticky);  // 粘性卡宿主向量
  heap->sticky = NULL;
  heap->stickyCount = heap->stickyCap = 0;
  heap->cardScanOwner = NULL;
  heap->toBase = heap->toBump = heap->toLimit = NULL;
  heap->toCount = 0;
  heap->minorCount = heap->majorCount = heap->promotedBytes = 0;
  heap->minorNsCount = 0;
  heap->majorNs = 0;  // major 耗时累计（ns）清零
  heap->sweepStartNs = 0;
  // T027：major 周期状态复位（phase/conc/partialBlocks/releasedBlocks）
  platAtomicInit(&heap->phase, GC_PHASE_OFF);
  heap->conc = NULL;
  heap->partialBlocks = NULL;
  free(heap->releasedBlocks);
  heap->releasedBlocks = NULL;
  heap->releasedCount = heap->releasedCap = 0;
  free(heap->handles);  // T027：handle 注册表（槽值非拥有——所指对象已在上方释放）
  heap->handles = NULL;
  heap->handleCount = heap->handleCap = 0;
  free(heap->handleFree);
  heap->handleFree = NULL;
  heap->handleFreeCount = heap->handleFreeCap = 0;
}

size_t gcHeapBytes(const MsVM* vm) {
  const GcHeap* h = vm->heap;
  return h->youngBytes + (h->oldBytes - h->oldFree) + h->permBytes + h->slabBytes;  // 空闲段不计入"在用"
}

int32_t gcHeapObjCount(const MsVM* vm) {
  const GcHeap* h = vm->heap;
  return h->youngCount + h->oldCount + h->permCount + h->slabCount;
}

// ---- 标记清除（root = 栈 + 全局表；模块帧值栈即整个栈，无 native 帧）----

// 校验访问队列入队（gcDebugValidateMarks；持锁）：young 不入队（其 old 目标经 young 走查校验）
static void gcVisitPush(MsVM* vm, MsObj* obj) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  if (gcIsYoung(heap, obj) || (obj->flags & MS_OBJ_VISIT) != 0) {
    return;
  }
  obj->flags |= MS_OBJ_VISIT;
  MS_ARRAY_PUSH(c->visit, c->visitCount, c->visitCap, obj);
}

// 模式分派追踪入口（T026）：MARK=标记清除；FORWARD=槽修正（gcForwardSlot，gc_young.c 实装）
void gcMarkSlot(MsVM* vm, MsValue* slot) {
  if (slot->kind != MS_VAL_OBJ) {
    return;  // NIL/BOOL/I64/F64 直存；过渡 kind 借用非堆存储
  }
  GcHeap* heap = vm->heap;
  if (heap->mode == GC_FORWARD) {
    gcForwardSlot(vm, slot);  // 收集期热路径：槽修正（young 复制/转发）
    return;
  }
  GcConcurrent* c = heap->conc;
  if (c == NULL || (!c->validating && !gcIsMarking(heap))) {
    return;  // 无 major 周期：MARK 模式不置色（minor/full 的 FORWARD 路径已在上方分派）
  }
  MsObj* obj = slot->as.obj;
  if (c->validating) {
    gcVisitPush(vm, obj);  // 校验态：访问队列（MS_OBJ_VISIT 作访问位，不污染 MARK 位）
    return;
  }
  gcShade(heap, *slot);
}

// 值语义兼容壳：局部值只读标记用途（无槽地址，FORWARD 模式不可用）
void gcMarkValue(MsVM* vm, MsValue v) {
  gcMarkSlot(vm, &v);
}

// 裸对象指针字段追踪（slot-idiom）：包装为 MsValue 槽追踪后回写（memcpy 读写免别名 UB）
void gcMarkObjField(MsVM* vm, void* field) {
  MsObj* cur;
  memcpy(&cur, field, sizeof(cur));
  if (cur == NULL) {
    return;
  }
  MsValue v = msValueObj(cur);
  gcMarkSlot(vm, &v);
  MsObj* out = v.as.obj;  // MARK 模式恒等回写；FORWARD 模式已重定向
  memcpy(field, &out, sizeof(out));
}

// Cheney 槽修正（T026 Task 6）：实装移驻 gc/gc_young.c（gc.h 声明保留；MARK 模式不可达）

void gcMarkValueRange(MsVM* vm, MsValue* values, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    gcMarkSlot(vm, &values[i]);
  }
}

void gcMarkRoots(MsVM* vm) {
  for (int32_t i = 0; i < vm->stackTop; i++) {
    gcMarkSlot(vm, &vm->stack[i]);
  }
  // 全局表 map 对象（T015 承载；children 由 markFn 展开键值；msVmRun 前未落堆）
  gcMarkObjField(vm, &vm->globals);
  // T018：开放链 root——link 恒指存储槽（链首字段/前驱 next）：FORWARD 模式经其逐节点重定向（栈槽地址降序不变）
  for (MsObjUpvalue** link = &vm->openUpvalues; *link != NULL;) {
    gcMarkObjField(vm, link);
    link = &(*link)->next;
  }
  msIcMarkRoots(vm);  // T022：IC 缓存值（Shape/Class/方法值）；ms_gc→ms_vm 符号依赖系有意——
  // 静态库符号在最终链接统一解析（上方 msValueObj 同款跨库调用），无需库间接线
  msErrorsMarkRoots(vm);  // T023：异常类缓存 + curExc + 各帧 defers 表（vm/errors.h 同款跨库）
  msModuleRegistryMarkRoots(vm);  // T024：模块注册表（module/module.h 同款跨库；ns 经 markFn 展开）
  msInternMarkRoots(vm);  // T026：intern 表（动态 intern 的 young 串经 root 覆盖；perm 串天然不移动）
  gcMarkValueRange(vm, vm->heap->handles, vm->heap->handleCount);  // T027：handle 注册表（root）
  msSchedMarkRoots(vm);  // T028：parked G 的栈 / 帧 defers / 开放 upvalue 链（sched/sched.h 同款跨库）
}

// 类型 markFn 分发（gc_young.c 扫描驱动与 gcCollectAll drain 共用）：未注册 = 无 children
void gcMarkChildren(MsVM* vm, MsObj* obj) {
  MarkChildrenFn fn = g_markFns[obj->type];
  if (fn != NULL) {
    fn(vm, obj);
  }
}

// 类型 freeFn 分发：死对象（sweep/疏散 from-space 死走）/heapFree 释放前回调
void gcFreeData(MsObj* obj) {
  FreeDataFn freeFn = g_freeFns[obj->type];
  if (freeFn != NULL) {
    freeFn(obj);
  }
}

void gcPinRegister(MsVM* vm, MsObj** pin) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(pin != NULL && *pin != NULL);
  MS_ARRAY_PUSH(heap->pins, heap->pinCount, heap->pinCap, pin);
}

void gcPinUnregister(MsVM* vm, MsObj** pin) {
  GcHeap* heap = vm->heap;
  for (int32_t i = 0; i < heap->pinCount; i++) {
    if (heap->pins[i] == pin) {
      heap->pins[i] = heap->pins[--heap->pinCount];  // swap-pop（表无序）
      return;
    }
  }
  MS_ASSERT(false);  // 未注册指针不可除名（契约）
}

// 整堆回收（T027 起：gcMinor + 同步标记-清扫 major 周期）：实现居 gc/gc_young.c（gc.h 声明保留）；
// 周期控制（STW#1/STW#2/清扫/finalize）见 gc/gc_mark.c 与 gc/gc_sweep.c。runtime.gc() 全量路径归 T036

bool msVmAllocGuard(MsVM* vm) {
  // T027 触发口径：总量（空闲段不计）≥ HEAP_MAX → 安全点同步 full + OOM 判定；
  // 阶段 OFF 且 oldActive ≥ heapGoal → 安全点启动 major 周期（STW#1）。分配点只记账不回收。
  // heapGoal 初值即下限（gcHeapInit），conc == NULL 时照此判定（gcPhaseLoad 读堆字段，无需求助特判）
  GcHeap* heap = vm->heap;
  size_t total = heap->youngBytes + (heap->oldBytes - heap->oldFree) + heap->permBytes + heap->slabBytes;
  if (total >= heap->threshold) {
    heap->gcPendingFull = true;
  } else if (gcPhaseLoad(heap) == GC_PHASE_OFF && gcOldActive(heap) >= heap->heapGoal) {
    heap->gcPendingFull = true;
  }
  return false;
}
