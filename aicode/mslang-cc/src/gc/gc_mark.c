// 并发标记 major（T027）：GC 锁（对 mutator 可重入）与并发基础设施；三色置色/扫描/STW#1/STW#2/assist/
// 同步完成与校验；GC 标记线程主循环（每步持锁、步间让出）。
// 互斥模型（spec §3）：GC 线程每步持锁，单对象扫描中途不释放；mutator 的屏障写、结构性变更、minor、STW 持锁
#include "gc/gc_mark.h"

#include <math.h>
#include <stdlib.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_old.h"
#include "gc/gc_stats.h"
#include "gc/gc_sweep.h"
#include "gc/weakref.h"
#include "obj/obj_func.h"
#include "obj/slab.h"
#include "plat/plat_time.h"

#define GC_ASSIST_MAX_OBJECTS 256         // 单次 assist 对象数上限
#define GC_MARK_BATCH 256                 // 每步对象数上限
#define GC_MARK_BATCH_BYTES (16u * 1024u)  // 每步字节上限
#define GC_STW2_MAX_QUEUE 4096            // STW#2 重扫后灰队列放弃阈
#define GC_STW2_MAX_ABORTS 4              // STW#2 连续放弃上限

void gcLock(MsVM* vm) {
  GcConcurrent* c = vm->heap->conc;
  MS_ASSERT(c != NULL);
  ms_u64 self = platThreadId();
  if ((ms_u64)platAtomicLoad(&c->lockOwner, memory_order_relaxed) == self) {
    c->lockDepth++;  // 重入：持锁的 mutator 在嵌套路径再次取锁（minor 晋升期分配、锁区间内 STW）
    return;
  }
  platMutexLock(&c->lock);  // 非 owner 读到陈旧值也无害：只会多等一次互斥量
  platAtomicStore(&c->lockOwner, (ms_i64)self, memory_order_relaxed);
  c->lockDepth = 1;
}

void gcUnlock(MsVM* vm) {
  GcConcurrent* c = vm->heap->conc;
  MS_ASSERT(c != NULL && (ms_u64)platAtomicLoad(&c->lockOwner, memory_order_relaxed) == platThreadId());
  if (--c->lockDepth > 0) {
    return;
  }
  platAtomicStore(&c->lockOwner, 0, memory_order_relaxed);
  platMutexUnlock(&c->lock);
}

bool gcLockIfActive(MsVM* vm) {
  if (vm->heap->conc == NULL) {
    return false;
  }
  gcLock(vm);
  return true;
}

void gcUnlockIfActive(MsVM* vm, bool locked) {
  if (locked) {
    gcUnlock(vm);
  }
}

void gcConcurrentEnsure(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->conc != NULL) {
    return;
  }
  GcConcurrent* c = calloc(1, sizeof(GcConcurrent));
  MS_ASSERT(c != NULL);
  platMutexInit(&c->lock);
  platCondInit(&c->wake);
  platAtomicInit(&c->lockOwner, 0);  // 原子对象显式初始化（calloc 零字节不构成 C11 原子初始化）
  heap->conc = c;
}

void gcConcurrentFree(GcHeap* heap) {  // gcHeapFree 首步：先停线程再释放堆
  GcConcurrent* c = heap->conc;
  if (c == NULL) {
    return;
  }
  // 持 GC 锁调用 gcHeapFree 会与下方停线程的裸锁自死锁（当前无触发路径）
  MS_ASSERT(platAtomicLoad(&c->lockOwner, memory_order_relaxed) != (ms_i64)platThreadId());
  if (c->thread != NULL) {
    platMutexLock(&c->lock);
    c->exit = true;
    platCondSignal(&c->wake);
    platMutexUnlock(&c->lock);
    platThreadJoin(c->thread);
    platThreadDestroy(c->thread);
    c->thread = NULL;
  }
  platCondDestroy(&c->wake);
  platMutexDestroy(&c->lock);
  free(c->gray);
  free(c->visit);
  free(c);
  heap->conc = NULL;
}

// 屏障槽位契约的免解引校验（Debug 绊线；返回 false = 槽位持有过期/悬垂引用）。判定只用堆的结构性知识，
// 确认落在存活的常规块内之后才读 flags：young 活跃侧 [youngFrom, youngBump) → 有效，非活跃半空间 → 过期；
// 区间注册表查不到 → 过期（finalize 已除名并释放的块在此显形，无需解引用）；块在待释放表内 → 过期；
// slab arena（注册表项 block == NULL）→ 该 chunk 须在用；常规块内存恒映射 → 读 flags，含 MS_OBJ_FREE → 过期。
// 盲区：指向块内 bump 之上的零基区的垃圾指针
bool gcSlotRefValid(MsVM* vm, const MsValue* v) {
  if (v->kind != MS_VAL_OBJ) {
    return true;
  }
  GcHeap* heap = vm->heap;
  MsObj* obj = v->as.obj;
  ms_u8* addr = (ms_u8*)obj;
  if (addr >= heap->youngFrom && addr < heap->youngBump) {
    return true;
  }
  if (gcYoungSide(heap, obj)) {
    return false;  // 非活跃半空间 / 活跃侧 bump 之上：上轮 minor 的残骸或未分配区
  }
  GcRange* r = gcRangeFind(heap, addr);
  if (r == NULL) {
    return false;
  }
  if (r->block == NULL) {
    return msSlabChunkInUse(heap, obj);
  }
  for (int32_t i = 0; i < heap->releasedCount; i++) {
    if (heap->releasedBlocks[i] == r->block) {
      return false;  // 已摘链的待释放块：内存尚未 free，但对象已死
    }
  }
  return (obj->flags & MS_OBJ_FREE) == 0;
}

// 删除屏障（spec §4）：槽即将脱离扫描面（count--/墓碑/clear）时对其旧值调用——MARKING 期 shade(旧值) 防失联。
// 协议：先把旧值拷入局部（或在结构变更前对仍在位的槽调用）→ 结构变更 → 对旧值置色（置色在锁区间外进行：
// 区间内只做结构变更）。置色晚于断链是安全的：清扫须待 mutator 停在回边安全点，而调用点处于 C 直线段中

void gcWriteBarrierSlow(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal) {
  GcHeap* heap = vm->heap;
  gcLock(vm);
  MS_ASSERT(gcSlotRefValid(vm, slot));  // 屏障槽位契约绊线（持锁：与清扫步互斥）；只校验 *slot——newVal 是 mutator 当前持有的值
  gcShade(heap, *slot);   // Yuasa 删除：被覆写的旧值不失联
  gcShade(heap, newVal);  // Dijkstra 插入：新值对黑宿主可见
  *slot = newVal;         // 写入与 GC 线程的整对象扫描互斥（消除多字 MsValue 的撕裂读）
  gcUnlock(vm);
  gcCardMarkIfCross(heap, host, newVal);  // T026 标卡（区间表仅 mutator 改写：锁外安全）
}

void gcWriteBarrierRemoveSlow(MsVM* vm, MsValue* slot) {
  GcHeap* heap = vm->heap;
  gcLock(vm);
  MS_ASSERT(gcSlotRefValid(vm, slot));  // 屏障槽位契约绊线（同上）
  gcShade(heap, *slot);
  gcUnlock(vm);
}

// 结构性变更（realloc/memmove/清零等）与 GC 扫描互斥：并发基础设施存在（heap->conc != NULL）即持 GC 锁。
// 加/解锁对同一稳定谓词求值（conc 仅在首次 major 置位、heapFree 清除），故无需回传加锁状态——
// 不存在"丢弃返回值 → 永久持锁"的误用类（MSVC 的 C 模式无法对丢弃返回值做编译期强制）。
// 代价：首次 major 之后阶段 OFF 时也取一次锁——GC 线程此时休眠，为无竞争锁；Push/Set/Put 单槽写不经本锁。
// 纪律：锁区间内只做内存结构变更（无分配/无安全点），conc 在区间内无翻转窗口

void gcWriteBarrierLock(MsVM* vm) {
  if (vm->heap->conc != NULL) {  // 基础设施存在即加锁（阶段无关）：谓词在堆生命周期内稳定，加/解锁对称
    gcLock(vm);
  }
}

void gcWriteBarrierUnlock(MsVM* vm) {
  if (vm->heap->conc != NULL) {
    gcUnlock(vm);
  }
}

void gcShade(GcHeap* heap, MsValue v) {
  if (v.kind != MS_VAL_OBJ) {
    return;
  }
  MsObj* obj = v.as.obj;
  if ((obj->flags & MS_OBJ_MARK) != 0 || gcIsYoung(heap, obj)) {
    return;  // 已置色 / young（major 不回收 young；其 old 目标由 STW#1 young 走查覆盖）
  }
  obj->flags |= MS_OBJ_MARK;
  GcConcurrent* c = heap->conc;
  if (c->markIdle) {  // 终止握手撤销：新工作入队即唤醒 GC 线程
    c->markIdle = false;
    platCondSignal(&c->wake);
  }
  MS_ARRAY_PUSH(c->gray, c->grayCount, c->grayCap, obj);
}

void gcBornOldNote(MsVM* vm, size_t bytes) {
  GcHeap* heap = vm->heap;
  if (heap->conc == NULL || !gcIsMarking(heap)) {
    return;
  }
  GcConcurrent* c = heap->conc;
  c->assistDebt += bytes;  // 按分配量分摊标记（23 §8）
  c->markTotalEst += bytes;
}

// 对象扫描（持锁）：开放 upvalue 的 location 是 VM 栈槽——仅由 STW 根扫描覆盖，标记方不读
static void gcScanObject(MsVM* vm, MsObj* obj) {
  if (obj->type == MS_OBJ_UPVALUE) {
    MsObjUpvalue* u = (MsObjUpvalue*)obj;
    if (u->location != &u->closed) {
      return;
    }
  }
  gcMarkChildren(vm, obj);  // MARK 模式：gcMarkSlot → gcShade（young 目标跳过）
}

// 出栈扫描至多 maxObjects 个对象（字节预算 GC_MARK_BATCH_BYTES：单对象超限独占一步）；false = 队列已空。
// 一次 markFn 调用（单对象完整走查）在一次持锁内完成、中途不释放——
// map 的 seq 链摘除与墓碑载荷清空的无锁改动（obj_map.c）依赖此前提
static bool gcMarkStepLocked(MsVM* vm, int32_t maxObjects) {
  GcConcurrent* c = vm->heap->conc;
  if (c->grayCount == 0) {
    return false;
  }
  size_t bytes = 0;
  for (int32_t n = 0; n < maxObjects && c->grayCount > 0; n++) {
    MsObj* obj = c->gray[--c->grayCount];
    gcScanObject(vm, obj);
    bytes += obj->size;
    if (bytes >= GC_MARK_BATCH_BYTES) {
      break;
    }
  }
  c->markScannedBytes += bytes;
  return true;
}

// perm 永不清扫：每周期全数置灰（对象头走查，不读字段），其子引用经扫描保活；STW#2 再走一遍补扫周期内新建者
static void gcEnqueuePerm(GcHeap* heap) {
  for (const GcBlock* blk = heap->permBlocks; blk != NULL; blk = blk->next) {
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < blk->bump; obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      gcShade(heap, msValueObj(obj));
    }
  }
}

// young 走查（STW#1，持锁）：逐对象 markFn，仅给非 young 目标置色——覆盖"Young 对象独占引用的 old 对象"
// （spec §5 基例；young 对象本身不置色：major 不回收 young）
static void gcWalkYoung(MsVM* vm) {
  GcHeap* heap = vm->heap;
  for (MsObj* obj = (MsObj*)heap->youngFrom; (ms_u8*)obj < heap->youngBump;
       obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    gcMarkChildren(vm, obj);
  }
}

// GC 线程条件变量休眠（持锁调用，返回时重新持锁）：SRW 锁随等待原子释放，期间 mutator 的加/解锁会把
// lockOwner/lockDepth 改写成"无人持锁"——醒来须恢复本线程的持锁记号，否则其后 gcUnlock 的 owner 断言必挂
static void gcThreadWait(MsVM* vm) {
  GcConcurrent* c = vm->heap->conc;
  platCondWait(&c->wake, &c->lock);  // 释放锁休眠；虚假唤醒由调用方重判
  platAtomicStore(&c->lockOwner, (ms_i64)platThreadId(), memory_order_relaxed);
  c->lockDepth = 1;
}

// GC 标记线程主循环（23-gc §10：1 mutator + 1 GC 线程）：每步持锁（一批对象 / 一块或一个 arena），
// 步间解锁让出；无工作时条件变量休眠。MARKING 排空 → 置 markIdle（终止握手）；SWEEPING 清完 → SWEEP_DONE
static void gcThreadMain(void* arg) {
  MsVM* vm = (MsVM*)arg;
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  for (;;) {
    if (c->exit) {
      break;
    }
    bool worked = false;
    GcPhase phase = gcPhaseLoad(heap);
    if (!c->threadHold && phase == GC_PHASE_MARKING) {
      worked = gcMarkStepLocked(vm, GC_MARK_BATCH);
      if (!worked) {
        c->markIdle = true;
      }
    } else if (!c->threadHold && phase == GC_PHASE_SWEEPING) {
      worked = gcSweepStep(vm);
      if (!worked) {
        platAtomicStore(&heap->phase, GC_PHASE_SWEEP_DONE, memory_order_relaxed);  // 待 mutator 安全点 finalize
      }
    }
    if (!worked) {
      gcThreadWait(vm);  // 释放锁休眠；唤醒后重判（含虚假唤醒）
      continue;
    }
    gcUnlock(vm);  // 步间让出：mutator 的屏障写与分配慢路径得以插入
    platThreadYield();
    gcLock(vm);
  }
  gcUnlock(vm);
}

// 惰性创建（STW#1 持锁期间调用：新线程阻塞在取锁上，待 STW#1 结束方见 MARKING）；
// 创建失败 → 降级为 mutator 自行标记（安全点同点同步完成），不再重试
static void gcThreadStart(MsVM* vm) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  if (c->threadTried || heap->gcThreadOff) {
    return;
  }
  c->threadTried = true;
  if (!platThreadCreate(&c->thread, gcThreadMain, vm)) {
    c->thread = NULL;
    heap->gcThreadOff = true;  // 降级：mutator 自行标记（安全点同点同步完成）
  }
}

// assist（持锁，mutator；23 §8）：all = 排空（STW#2）；否则配额 = 欠账 × 剩余标记量 / (heapGoal − oldActive)，
// 单次至多 GC_ASSIST_MAX_OBJECTS 个对象——比例随标记进度动态变化
static void gcAssistLocked(MsVM* vm, bool all) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  ms_i64 t0 = platTimeMonotonicNs();
  size_t active = gcOldActive(heap);
  double headroom = (double)(heap->heapGoal > active ? heap->heapGoal - active : 1);  // 分母下限 1
  ms_u64 remaining = c->markTotalEst > c->markScannedBytes ? c->markTotalEst - c->markScannedBytes : 0;
  double quota = all ? HUGE_VAL : (double)c->assistDebt * (double)remaining / headroom;
  c->assistDebt = 0;
  ms_u64 before = c->markScannedBytes;
  int32_t n = 0;
  while (c->grayCount > 0 && (all || (n < GC_ASSIST_MAX_OBJECTS &&
                                       (double)(c->markScannedBytes - before) < quota))) {
    (void)gcMarkStepLocked(vm, 1);
    n++;
  }
  heap->assistCount++;
  heap->assistBytes += c->markScannedBytes - before;
  heap->assistNs += (ms_u64)(platTimeMonotonicNs() - t0);
}

// STW#2（持锁，mutator）：重扫 roots + perm → 排空残余灰 → 统计 → 置 SWEEPING（清扫游标已备）。
// false = 本次放弃（重扫后队列过长且放弃次数未满：保持 MARKING，GC 线程续跑，稍后重试）
static bool gcStw2Locked(MsVM* vm) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  ms_i64 t0 = platTimeMonotonicNs();
  gcMarkRoots(vm);
  gcEnqueuePerm(heap);
  if (!heap->gcThreadOff && c->grayCount > GC_STW2_MAX_QUEUE && c->stw2Aborts < GC_STW2_MAX_ABORTS) {
    c->stw2Aborts++;
    c->markIdle = false;
    platCondSignal(&c->wake);
    return false;
  }
  gcAssistLocked(vm, true);  // 排空残余灰（计入 assist 统计）
  gcWeakClearDead(vm);       // T027：排空后全部可达者已置色——先于 sweep 释放：get() 不会取得悬垂指针
  c->markIdle = true;
  heap->majorCount++;  // 标记终止即计一次 major
  ms_u64 stw2Ns = (ms_u64)(platTimeMonotonicNs() - t0);
  gcStatSample(heap->stw2Ns, &heap->stw2Count, stw2Ns);
  heap->majorNs += c->lastStw1Ns + stw2Ns;  // major STW 总量（ns 累加；29 §4 口径）
  platAtomicStore(&heap->phase, GC_PHASE_SWEEPING, memory_order_relaxed);
  gcSweepBegin(vm);
  platCondSignal(&c->wake);
  return true;
}

void gcMajorStart(MsVM* vm) {  // STW#1（23-gc §4 阶段 1）
  GcHeap* heap = vm->heap;
  MS_ASSERT(gcPhaseLoad(heap) == GC_PHASE_OFF);
  gcConcurrentEnsure(vm);
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  heap->collecting = true;
  ms_i64 t0 = platTimeMonotonicNs();
  c->grayCount = 0;
  c->markIdle = false;
  c->stw2Aborts = 0;
  c->markScannedBytes = 0;
  c->markTotalEst = gcOldActive(heap) + heap->permBytes;  // perm 对象在 STW#1 全部入灰队列，属本周期标记量（spec §6）
  c->assistDebt = 0;
  platAtomicStore(&heap->phase, GC_PHASE_MARKING, memory_order_relaxed);  // 先置位：gcMarkSlot 进入置色态
  gcMarkRoots(vm);      // 固定 roots（栈/globals/upvalue 对象/IC/异常/模块表/intern）
  gcEnqueuePerm(heap);
  gcWalkYoung(vm);
  gcThreadStart(vm);
  platCondSignal(&c->wake);
  c->lastStw1Ns = (ms_u64)(platTimeMonotonicNs() - t0);
  gcStatSample(heap->stw1Ns, &heap->stw1Count, c->lastStw1Ns);
  heap->collecting = false;
  gcUnlock(vm);
}

void gcMajorSafepoint(MsVM* vm) {  // MARKING 期安全点（23-gc §6 握手）
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  if (gcPhaseLoad(heap) == GC_PHASE_MARKING) {  // 持锁复核（GC 线程可推进阶段）
    heap->collecting = true;
    if (heap->gcThreadOff) {
      // GC 线程停用：无人推进清扫——本安全点同步完成整个周期（STW#2 → 清扫全部 → finalize）
      (void)gcStw2Locked(vm);
      while (gcSweepStep(vm)) {
      }
      gcSweepFinalize(vm);
    } else if (c->markIdle) {
      (void)gcStw2Locked(vm);  // GC 线程已排空：STW#2（清扫交 GC 线程）
    } else if (c->assistDebt > 0) {
      gcMarkRoots(vm);  // 栈重扫：新入栈对象尽早置色，减小 STW#2
      gcAssistLocked(vm, false);
    }
    heap->collecting = false;
  }
  gcUnlock(vm);
}

void gcMajorFinishMark(MsVM* vm) {  // 同步完成的 STW#2（不放弃）
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  if (gcPhaseLoad(heap) == GC_PHASE_MARKING) {
    heap->collecting = true;
    c->stw2Aborts = GC_STW2_MAX_ABORTS;  // 同步路径必须排空
    (void)gcStw2Locked(vm);
    heap->collecting = false;
  }
  gcUnlock(vm);
}

void gcMajorFinish(MsVM* vm) {  // 同步完成：标记 → 清扫全部 → finalize（→ OFF）；无周期 no-op
  GcHeap* heap = vm->heap;
  if (heap->conc == NULL || gcPhaseLoad(heap) == GC_PHASE_OFF) {
    return;
  }
  gcMajorFinishMark(vm);
  gcLock(vm);
  heap->collecting = true;
  while (gcSweepStep(vm)) {
  }
  gcSweepFinalize(vm);
  heap->collecting = false;
  gcUnlock(vm);
}

void gcSetGcThreadEnabled(GcHeap* heap, bool enabled) {
  heap->gcThreadOff = !enabled;
}

// 测试钩子：按住 / 放行 GC 线程（持锁写，消除与线程锁内读的数据竞争；放行即唤醒）。
// 无并发基础设施时为 no-op——同 gcWriteBarrierLock 的谓词纪律（断言在 NDEBUG 下不兜底，NULL 会落入 gcLock 解引用）
void gcSetGcThreadHold(MsVM* vm, bool hold) {
  GcConcurrent* c = vm->heap->conc;
  if (c == NULL) {
    return;
  }
  gcLock(vm);
  c->threadHold = hold;
  if (!hold) {
    platCondSignal(&c->wake);
  }
  gcUnlock(vm);
}

// 测试模式校验（spec §5）：标记完成后自 roots 遍历，返回"可达但未置色"的非 young 对象数（0 = 三色不变式成立）。
// 以 MS_OBJ_VISIT 作访问位（独立访问队列：不污染灰队列与 MARK 位），结束清位
int32_t gcDebugValidateMarks(MsVM* vm) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  MS_ASSERT(gcPhaseLoad(heap) != GC_PHASE_OFF);  // 须在标记完成、清扫开始前调用
  gcLock(vm);
  c->validating = true;
  c->visitCount = 0;
  gcMarkRoots(vm);
  gcWalkYoung(vm);  // young→old 边由 STW#1 的 young 走查覆盖：一并校验（young 对象本身不入访问队列）
  for (int32_t i = 0; i < c->visitCount; i++) {
    gcScanObject(vm, c->visit[i]);  // validating 态：gcMarkSlot → gcVisitPush
  }
  int32_t bad = 0;
  for (int32_t i = 0; i < c->visitCount; i++) {
    MsObj* obj = c->visit[i];
    if ((obj->flags & MS_OBJ_MARK) == 0) {
      bad++;
    }
    obj->flags &= (ms_u8)~MS_OBJ_VISIT;
  }
  c->validating = false;
  gcUnlock(vm);
  return bad;
}
