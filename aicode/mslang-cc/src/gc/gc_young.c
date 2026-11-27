// young 双半空间复制式 GC 实现（T026，23-gc §3）
// minor（STW，Cheney）：roots + 脏卡（old/perm 块按交卡扫描）+ 全部在用 slab chunk
// （Task 4 复审裁决：slab 构造期 young 存储免挂钩面）→ to-space 复制 / 年龄晋升 /
// 槽修正 → 交换半空间 + 粘性卡重标（Task 5 复审 I1 裁决：槽修正后仍指 young 的
// old/perm/slab 宿主保持脏卡，杜绝"下次 minor 失忆"）。
// gcCollectAll（T027 起，23-gc §2 强制路径）：gcMinor + 同步标记-清扫 major 周期（周期控制见 gc/gc_mark.c）；
// T026 疏散式 full 退役——old 区回收归非移动标记-清扫。
#include "gc/gc_young.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"
#include "gc/gc_stats.h"
#include "gc/gc_sweep.h"
#include "obj/obj_func.h"
#include "obj/obj_string.h"

// 活跃半空间 bump：余量契约由调用方保证（msObjAlloc 路由越界先触发 minor 后重试）
MsObj* gcYoungAlloc(MsVM* vm, MsObjType type, size_t size) {
  GcHeap* heap = vm->heap;
  MS_ASSERT((size & 15) == 0);  // walk 协议：块/半空间按 16 对齐尺寸步进
  MS_ASSERT((size_t)(heap->youngLimit - heap->youngBump) >= size);
  MsObj* obj = (MsObj*)heap->youngBump;
  heap->youngBump += size;
  heap->youngBytes += size;
  heap->youngCount++;
  obj->type = (ms_u8)type;
  obj->flags = 0;
  obj->size = size;
  obj->next = NULL;  // 转发指针位清零（FORWARDED 置位前 next 不可读）
  return obj;
}

// 复制/晋升：年龄 +1（上限 3）；age>=2 或 to-space 无余量 → 晋升 old bump；
// 载荷整块 memcpy；STRING runeIndex 重置（自引用随副本悬垂，惰性重建）；
// UPVALUE 闭合自指重定向；源置 FORWARDED + next=目标；副本入扫描队列（Cheney BFS）
static MsObj* gcCopyOf(MsVM* vm, MsObj* src) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(gcIsYoung(heap, src));  // slab/perm/large 禁入（gcForwardSlot 已分流）
  int age = MS_OBJ_AGE_OF(src->flags) + 1;
  if (age > 3) {
    age = 3;  // 年龄位饱和（3 后不再晋升判定漂移）
  }
  size_t size16 = src->size;
  bool promote = age >= 2 || (size_t)(heap->toLimit - heap->toBump) < size16;
  MsObj* dest;
  if (promote) {
    dest = gcOldAlloc(vm, size16);  // oldBytes/oldCount 块分配器内维护
  } else {
    dest = (MsObj*)heap->toBump;
    heap->toBump += size16;
    heap->toCount++;
  }
  size_t granted = promote ? dest->size : size16;
  memcpy(dest, src, size16);
  dest->size = granted;
  // MARK/FORWARDED 清零；PERMANENT 保留（永久语义跨代携带，obj.h"仅保自身"契约）；
  // 晋升副本的诞生色（spec §5）：MARKING 期即黑——本周期不扫描，构造直填豁免
  dest->flags = (ms_u8)(MS_OBJ_AGE(age) | (src->flags & MS_OBJ_PERMANENT) |
                       (promote ? gcBornFlags(heap) : 0));
  if (dest->type == MS_OBJ_STRING) {
    ((MsObjString*)dest)->runeIndex = NULL;  // 保留区指针指向源对象内区域，随副本失效
  }
  if (dest->type == MS_OBJ_UPVALUE &&
      ((MsObjUpvalue*)src)->location == &((MsObjUpvalue*)src)->closed) {
    ((MsObjUpvalue*)dest)->location = &((MsObjUpvalue*)dest)->closed;  // 闭合自指重定向
  }
  src->flags |= MS_OBJ_FORWARDED;
  src->next = dest;  // 转发指针（对象链表已退役，next 专用于此）
  MS_ARRAY_PUSH(heap->gray, heap->grayCount, heap->grayCap, dest);
  if (promote) {
    heap->promotedBytes += size16;
  }
  return dest;
}

// FORWARD 模式槽修正（gc.c gcMarkSlot 分派入口——收集期热路径）：young 复制/转发；
// minor 下 old/perm/slab/large 不动（T027：old 回收归标记-清扫，非移动）
void gcForwardSlot(MsVM* vm, MsValue* slot) {
  if (slot->kind != MS_VAL_OBJ) {
    return;
  }
  GcHeap* heap = vm->heap;
  MsObj* t = slot->as.obj;
  if (!gcIsYoung(heap, t)) {
    return;
  }
  slot->as.obj = (t->flags & MS_OBJ_FORWARDED) != 0 ? t->next : gcCopyOf(vm, t);
  if (heap->cardScanOwner != NULL && gcYoungSide(heap, slot->as.obj)) {
    // 粘性卡：old/perm/slab 宿主槽仍指 young（to-space 副本）→ 收尾清卡后重标宿主卡
    MS_ARRAY_PUSH(heap->sticky, heap->stickyCount, heap->stickyCap, heap->cardScanOwner);
  }
}

// 扫描队列驱动：宿主按代别置 cardScanOwner（young 副本 NULL——young→young 引用无需卡）
static void gcDrainGray(MsVM* vm) {
  GcHeap* heap = vm->heap;
  while (heap->grayCount > 0) {
    MsObj* obj = heap->gray[--heap->grayCount];
    heap->cardScanOwner = gcYoungSide(heap, obj) ? NULL : obj;
    gcMarkChildren(vm, obj);
    heap->cardScanOwner = NULL;
  }
}

// 对象 [addr, addr+size) 与块内任一脏卡相交（对象跨卡时全区间判定）
static bool objHitsDirtyCard(const GcBlock* blk, const ms_u8* addr, size_t size) {
  size_t first = (size_t)(addr - blk->base) / MS_CARD;
  size_t last = (size_t)(addr + size - 1 - blk->base) / MS_CARD;
  for (size_t c = first; c <= last; c++) {
    if ((blk->cards[c >> 3] & (ms_u8)(1u << (c & 7))) != 0) {
      return true;
    }
  }
  return false;
}

static bool blockAnyDirty(const GcBlock* blk) {
  for (size_t b = 0; b < sizeof(blk->cards); b++) {
    if (blk->cards[b] != 0) {
      return true;
    }
  }
  return false;
}

// minor 扫描集：脏卡（old/perm 块对象交卡即扫）+ 全部在用 slab chunk；
// 直接 markFn 扫描（对象本体不复制，young 子对象经槽修正复制/转发）
static void gcScanRemembered(MsVM* vm) {
  GcHeap* heap = vm->heap;
  for (int32_t i = 0; i < heap->rangeCount; i++) {
    GcRange* r = &heap->ranges[i];
    if (r->block == NULL) {
      continue;  // arena 宿主：下方统一全量 slab 扫描（卡位图冗余不消费）
    }
    GcBlock* blk = r->block;
    if (!blockAnyDirty(blk)) {
      continue;
    }
    if (blk->large) {  // 单对象块：cards[0] 约定（跨 128KB 位图界整块扫）
      heap->cardScanOwner = (MsObj*)blk->base;
      gcMarkChildren(vm, (MsObj*)blk->base);
      heap->cardScanOwner = NULL;
      continue;
    }
    ms_u8* walkEnd = blk->bump;  // 快照：扫描中晋升副本可前移 bump（其复扫经 gray drain 补齐）
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < walkEnd;
         obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      if (obj->flags & MS_OBJ_FREE) {
        continue;  // T027 空闲节点非对象（type = 0xFF 越界 markFn 表；段首 size 覆盖整段）
      }
      if (objHitsDirtyCard(blk, (const ms_u8*)obj, obj->size)) {
        heap->cardScanOwner = obj;
        gcMarkChildren(vm, obj);
        heap->cardScanOwner = NULL;
      }
    }
  }
  for (int p = 0; p < MS_SLAB_COUNT; p++) {
    size_t chunkSize = heap->slabChunk[p];
    if (chunkSize == 0) {
      continue;  // 未注册池类
    }
    for (GcSlabArena* a = heap->slabArena[p]; a != NULL; a = a->next) {
      ms_u8* data = (ms_u8*)(a + 1);
      for (int32_t idx = 0; idx < a->chunkCount; idx++) {
        if ((a->inUse[idx >> 3] & (ms_u8)(1u << (idx & 7))) == 0) {
          continue;  // free-list 回收洞 / 未发 chunk：无有效对象头（in-use 位即死 chunk 防复活栅）
        }
        MsObj* chunk = (MsObj*)(data + (size_t)idx * chunkSize);
        heap->cardScanOwner = chunk;
        gcMarkChildren(vm, chunk);
        heap->cardScanOwner = NULL;
      }
    }
  }
}

// 诊断投毒（MS_GC_STRESS）：minor 后 from-space 全数失效（幸存者已复制，转发址在头）——
// 载荷区覆写毒值，令越窗沿用旧 C 指针的读写当场显形；头 24B 保留（FORWARDED/next 可读）
static void poisonFromSpace(ms_u8* from, ms_u8* bump) {
  for (ms_u8* p = from; p < bump; p += ((MsObj*)p)->size) {
    size_t size = ((MsObj*)p)->size;
    MS_ASSERT(size >= sizeof(MsObj) && (size & 15) == 0);  // walk 协议：头未失效即可步进
    memset(p + sizeof(MsObj), (ms_u8)0xDD, size - sizeof(MsObj));
  }
}

void gcMinor(MsVM* vm) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(!heap->collecting);  // D6 纪律：markFn 内不得分配（嵌套收集破坏半空间状态机）
  MS_ASSERT(heap->grayCount == 0);
  bool lk = heap->conc != NULL;
  if (lk) {
    gcLock(vm);  // T027：与 GC 线程步互斥——全程持锁，晋升经 gcOldAlloc 重入取锁
  }
  heap->collecting = true;
  heap->mode = GC_FORWARD;
  struct timespec tsStart;
  timespec_get(&tsStart, TIME_UTC);
  // to-space = 非活跃侧（youngFrom 收集期保持指向 from-space）
  heap->toBase = heap->youngFrom == heap->youngA ? heap->youngB : heap->youngA;
  heap->toBump = heap->toBase;
  heap->toLimit = heap->toBase + heap->youngSize;
  heap->toCount = 0;
  heap->stickyCount = 0;
  // (a) roots（栈槽原地修正——root 集自身即引用居所）
  heap->cardScanOwner = NULL;
  gcMarkRoots(vm);
  // (b) 扫描集：脏卡 + 在用 slab chunk
  gcScanRemembered(vm);
  // (c) 扫描队列（Cheney BFS：副本出队→markFn→子槽复制/转发）
  gcDrainGray(vm);
  // (d) from-space 死对象：freeFn 释放外部数组（半空间整体废弃，无逐对象 free）；
  // PERMANENT 死对象仅保自身（obj.h 语义：不追踪 children）
  for (MsObj* obj = (MsObj*)heap->youngFrom; (ms_u8*)obj < heap->youngBump;
       obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    if (obj->flags & MS_OBJ_FORWARDED) {
      continue;  // 副本已接管载荷
    }
    if (obj->flags & MS_OBJ_PERMANENT) {
      (void)gcCopyOf(vm, obj);  // 复制保身（入队，下方复扫）
      continue;
    }
    gcFreeData(obj);  // 死 young 释放外部数组（半空间整体废弃，无逐对象 free）
  }
  gcDrainGray(vm);  // PERMANENT 副本出队（重复引用经 FORWARDED 早退，不死循环）
  // (e) pin 修正（pins 非 root：对象存活性须另行保证）
  for (int32_t i = 0; i < heap->pinCount; i++) {
    MsObj* pinned = *heap->pins[i];
    if ((pinned->flags & MS_OBJ_FORWARDED) != 0) {
      *heap->pins[i] = pinned->next;
    }
  }
  // (f) 交换半空间 + 计数重算（from-space 整体废弃，幸存者全数居 to-space/old）
  ms_u8* deadFrom = heap->youngFrom;  // 诊断投毒用快照（stress 关闭时零成本）
  ms_u8* deadBump = heap->youngBump;
  heap->youngFrom = heap->toBase;
  heap->youngBump = heap->toBump;
  heap->youngLimit = heap->toLimit;
  heap->youngBytes = (size_t)(heap->youngBump - heap->youngFrom);
  heap->youngCount = heap->toCount;
  // (g) 清卡后粘性重标：仍持 young 引用的宿主保持脏卡（I1 裁决；清的是无 young 引用者）
  gcCardsClear(heap);
  for (int32_t i = 0; i < heap->stickyCount; i++) {
    gcCardMark(heap, heap->sticky[i]);  // 幂等：重复宿主无害
  }
  // 首轮 full 前 pacer 基线（23-gc §9）：heapGoal 尚为 SIZE_MAX（未历 full）时以本轮存活
  //（old+slab+young）× goalRatio 与 MS_GC_FULL_FLOOR 取大初始化——防 old 垃圾在首个 full 前
  // 无界增长；后续由 major 收尾 gcSweepFinalize 按存活重算覆盖
  if (heap->heapGoal == SIZE_MAX) {
    double goal = (double)(heap->oldBytes + heap->slabBytes + heap->youngBytes) * heap->goalRatio;
    size_t live = goal >= (double)SIZE_MAX ? SIZE_MAX : (size_t)goal;  // 溢出封顶
    heap->heapGoal = live < heap->fullFloor ? heap->fullFloor : live;
  }
  struct timespec tsEnd;
  timespec_get(&tsEnd, TIME_UTC);
  heap->mode = GC_MARK;
  heap->collecting = false;
  heap->minorCount++;
  ms_u64 ns = (ms_u64)(tsEnd.tv_sec - tsStart.tv_sec) * 1000000000u +
              (ms_u64)(tsEnd.tv_nsec - tsStart.tv_nsec);
  gcStatSample(heap->minorNs, &heap->minorNsCount, ns);  // 与 STW 环共用采样：保留最近 64 次
  if (lk) {
    gcUnlock(vm);
  }
  MS_ASSERT(heap->grayCount == 0);
  if (heap->stress) {
    poisonFromSpace(deadFrom, deadBump);  // 计时外：投毒非收集成本
  }
}

// minor 耗时样本分位（µs）：拷贝 ≤64 样本插入排序后线性插值（样本小，排序代价可忽略）
unsigned long long gcMinorPercentile(GcHeap* heap, double pct) {  // 分位实现见 gc_stats.c（T027 抽出）
  return gcRingPercentile(heap->minorNs, heap->minorNsCount, pct);
}

// 强制 full（23-gc §2 强制路径；T036 runtime.gc() 复用）：gcMinor + 同步完整 major 周期（spec §2）。
// 周期进行中则先同步完成之（gcMajorFinish 幂等）。仅经安全点/显式调用进入——同 minor 的调度面安全契约
void gcCollectAll(MsVM* vm) {
  gcMajorFinish(vm);
  gcMinor(vm);
  gcMajorStart(vm);
  gcMajorFinish(vm);
}

void gcSafepoint(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->collecting) {
    return;  // 防御：收集期内不得重入（markFn 内无分配，正常不可达）
  }
  if (heap->stress) {
    gcMinor(vm);  // 诊断压测（T026 语义不变：诊断门不消费 gcPendingFull；MS_FORCE_GC 同设时 STRESS 优先）
    return;
  }
  if (heap->forceGc) {
    gcCollectAll(vm);  // T027 诊断开关 MS_FORCE_GC：每安全点强制 full
  }
  GcPhase phase = gcPhaseLoad(heap);
  if (phase == GC_PHASE_SWEEP_DONE) {
    gcSweepFinalize(vm);  // 清扫已完：释放待释放块、重算 heapGoal、阶段 → OFF
    phase = GC_PHASE_OFF;
  }
  if (phase == GC_PHASE_MARKING) {
    gcMajorSafepoint(vm);  // 终止握手（STW#2）/ assist
  }
  if (heap->gcPendingFull) {
    heap->gcPendingFull = false;
    size_t total = heap->youngBytes + (heap->oldBytes - heap->oldFree) + heap->permBytes + heap->slabBytes;
    if (total >= heap->threshold) {
      gcCollectAll(vm);  // HEAP_MAX：同步 full（周期进行中亦先完成）
      total = heap->youngBytes + (heap->oldBytes - heap->oldFree) + heap->permBytes + heap->slabBytes;
      if (total >= heap->threshold) {
        snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory (MS_GC_HEAP_MAX=%llu)",
                 (unsigned long long)heap->threshold);
        vm->hasError = true;  // 安全点处置槽：PRE_DISPATCH 即接管，无分配方 NULL 传播面
        return;
      }
    } else if (gcPhaseLoad(heap) == GC_PHASE_OFF && gcOldActive(heap) >= heap->heapGoal) {
      // pacer：oldActive ≥ heapGoal → 启动 major 周期（STW#1）。按当前值复核：同点先行完成的周期
      //（MS_FORCE_GC 强制 full）已按存活重算 heapGoal，记账时的条件可能已不再成立——免得同点连跑两轮
      gcMajorStart(vm);
      if (heap->gcThreadOff) {
        gcMajorFinish(vm);  // GC 线程停用：同点同步完成
      }
    }
  }
  // 待收（曾溢出）或主动线（young ≥ 7/8：先于溢出回收，短命对象不外溢 old）
  if (heap->gcPending || heap->youngBytes >= heap->youngSize - (heap->youngSize >> 3)) {
    heap->gcPending = false;
    gcMinor(vm);
  }
}
