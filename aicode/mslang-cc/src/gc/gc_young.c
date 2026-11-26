// young 双半空间复制式 GC 实现（T026，23-gc §3）
// minor（STW，Cheney）：roots + 脏卡（old/perm 块按交卡扫描）+ 全部在用 slab chunk
// （Task 4 复审裁决：slab 构造期 young 存储免挂钩面）→ to-space 复制 / 年龄晋升 /
// 槽修正 → 交换半空间 + 粘性卡重标（Task 5 复审 I1 裁决：槽修正后仍指 young 的
// old/perm/slab 宿主保持脏卡，杜绝"下次 minor 失忆"）。
// full 疏散式 gcCollectAll（里程碑 C，23-gc §5）：全量非永久存活对象复制至全新 old 块集
//（young promote-all；常规 old 疏散重定位），large 幸存块原址回挂，perm/slab 锁存不动。
#include "gc/gc_young.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_old.h"
#include "obj/obj_func.h"
#include "obj/obj_string.h"
#include "obj/slab.h"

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

// 复制/晋升：年龄 +1（上限 3）；fullEvac 或 age>=2 或 to-space 无余量 → 晋升 old bump；
// 载荷整块 memcpy；STRING runeIndex 重置（自引用随副本悬垂，惰性重建）；
// UPVALUE 闭合自指重定向；源置 FORWARDED + next=目标；副本入扫描队列（Cheney BFS）
static MsObj* gcCopyOf(MsVM* vm, MsObj* src) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(gcIsYoung(heap, src) || heap->fullEvac);  // slab/perm/large 禁入（gcForwardSlot 已分流）
  int age = MS_OBJ_AGE_OF(src->flags) + 1;
  if (age > 3) {
    age = 3;  // 年龄位饱和（3 后不再晋升判定漂移）
  }
  size_t size16 = src->size;
  bool promote = heap->fullEvac || age >= 2 || (size_t)(heap->toLimit - heap->toBump) < size16;
  MsObj* dest;
  if (promote) {
    dest = gcOldAlloc(vm, size16);  // oldBytes/oldCount 块分配器内维护
  } else {
    dest = (MsObj*)heap->toBump;
    heap->toBump += size16;
    heap->toCount++;
  }
  memcpy(dest, src, size16);
  // MARK/FORWARDED 清零；PERMANENT 保留（永久语义跨代携带，obj.h"仅保自身"契约）
  dest->flags = (ms_u8)(MS_OBJ_AGE(age) | (src->flags & MS_OBJ_PERMANENT));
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

// FORWARD 模式槽修正：young 复制/转发；minor 下 old/perm/slab/large 不动；
// fullEvac 下非 young 全量追踪——perm 链/slab/large 置 MARK 存活（槽不变）、
// 常规 old（含 PERMANENT 位而非 perm 链居者——保身副本/测试直构）疏散复制随槽重定向
void gcForwardSlot(MsVM* vm, MsValue* slot) {
  if (slot->kind != MS_VAL_OBJ) {
    return;
  }
  GcHeap* heap = vm->heap;
  MsObj* t = slot->as.obj;
  if (gcIsYoung(heap, t)) {  // from-space（收集期活跃侧）
    slot->as.obj = (t->flags & MS_OBJ_FORWARDED) != 0 ? t->next : gcCopyOf(vm, t);
    if (!heap->fullEvac && heap->cardScanOwner != NULL && gcYoungSide(heap, slot->as.obj)) {
      // 粘性卡：old/perm/slab 宿主槽仍指 young（to-space 副本）→ 收尾清卡后重标宿主卡
      MS_ARRAY_PUSH(heap->sticky, heap->stickyCount, heap->stickyCap, heap->cardScanOwner);
    }
    return;
  }
  if (!heap->fullEvac) {
    return;  // minor：old/perm/slab/large 由脏卡 + roots + slab 扫描覆盖，槽不动
  }
  // full 疏散：非 young 全量追踪
  GcRange* r = gcRangeFind(heap, (ms_u8*)t);
  if (r == NULL) {
    return;  // 防御：未注册地址（young 已上方分流，理论不可达）
  }
  if (r->block == NULL) {  // slab chunk：置 MARK 存活（msSlabSweep 消费回收判定；槽不变）
    if (!(t->flags & MS_OBJ_MARK)) {  // 追踪锁存（重复槽早退）
      t->flags |= MS_OBJ_MARK;
      MS_ARRAY_PUSH(heap->gray, heap->grayCount, heap->grayCap, t);
    }
    return;
  }
  if (r->block->perm) {  // perm 链永久对象：不复制（槽不变；IC 键/ConstEntry 等裸指针稳定性），
    if (!(t->flags & MS_OBJ_MARK)) {  // 经追踪保其子引用存活（perm 持有的引用不失根）
      t->flags |= MS_OBJ_MARK;
      MS_ARRAY_PUSH(heap->gray, heap->grayCount, heap->grayCap, t);
    }
    return;
  }
  if (r->block->large) {  // 大对象：整块存活标记（不复制，槽不变）
    r->block->live = true;
    if (!(t->flags & MS_OBJ_MARK)) {
      t->flags |= MS_OBJ_MARK;
      MS_ARRAY_PUSH(heap->gray, heap->grayCount, heap->grayCap, t);
    }
    return;
  }
  // 常规 old 块对象：疏散复制（原块居 deadBlocks 链，副本入新 old 链）
  slot->as.obj = (t->flags & MS_OBJ_FORWARDED) != 0 ? t->next : gcCopyOf(vm, t);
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
  heap->collecting = true;
  heap->fullEvac = false;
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
  // 无界增长；后续 full（gcCollectAll）按疏散后存活重算覆盖
  if (heap->heapGoal == SIZE_MAX) {
    double goal = (double)(heap->oldBytes + heap->slabBytes + heap->youngBytes) * heap->goalRatio;
    size_t live = goal >= (double)SIZE_MAX ? SIZE_MAX : (size_t)goal;  // 溢出封顶
    heap->heapGoal = live < MS_GC_FULL_FLOOR ? MS_GC_FULL_FLOOR : live;
  }
  struct timespec tsEnd;
  timespec_get(&tsEnd, TIME_UTC);
  heap->mode = GC_MARK;
  heap->collecting = false;
  heap->minorCount++;
  ms_u64 us = (ms_u64)(tsEnd.tv_sec - tsStart.tv_sec) * 1000000u +
              (ms_u64)(tsEnd.tv_nsec - tsStart.tv_nsec) / 1000u;
  heap->minorNs[heap->minorNsCount % 64] = us;  // 环样本：保留最近 64 次
  if (heap->minorNsCount < 64) {
    heap->minorNsCount++;
  }
  MS_ASSERT(heap->grayCount == 0);
  if (heap->stress) {
    poisonFromSpace(deadFrom, deadBump);  // 计时外：投毒非收集成本
  }
}

// minor 耗时样本分位（µs）：拷贝 ≤64 样本插入排序后线性插值（样本小，排序代价可忽略）
unsigned long long gcMinorPercentile(GcHeap* heap, double pct) {
  int n = heap->minorNsCount;
  if (n <= 0) {
    return 0;
  }
  ms_u64 buf[64];
  memcpy(buf, heap->minorNs, sizeof(ms_u64) * (size_t)n);
  for (int i = 1; i < n; i++) {  // 插入排序
    ms_u64 key = buf[i];
    int j = i - 1;
    while (j >= 0 && buf[j] > key) {
      buf[j + 1] = buf[j];
      j--;
    }
    buf[j + 1] = key;
  }
  double pos = pct * (double)(n - 1);
  int i0 = (int)pos;
  if (i0 >= n - 1) {
    return buf[n - 1];
  }
  double frac = pos - (double)i0;
  return (unsigned long long)((double)buf[i0] + ((double)buf[i0 + 1] - (double)buf[i0]) * frac);
}

// ---- full 疏散式整堆回收（T026 里程碑 C，23-gc §5）----
// old 链整体让位（deadBlocks）：追踪闭包内 gcOldAlloc（gcCopyOf 晋升）重建新链——young 全量
// 晋升（promote-all，无幸存 young，to-space 不用）；常规 old 对象疏散复制（原头 FORWARDED
// 重定向）；large 幸存块原址回挂（live 标记）；perm 链/slab arena 不动（MARK 锁存 + 追踪）。
// 收尾：死面 freeFn → slab sweep → MARK 清位 → pin 修正 → 清卡 → 注册表整体重建（裁决
// 150ac1d2e：免逐块 Remove）→ heapGoal 按存活重算。仅经安全点（gcSafepoint gcPendingFull
// 分支）与显式测试/运行时调用进入——同 minor 的调度面安全契约

// young 死面保身预扫（两遍纪律第一遍）：活跃侧非转发非锁存的 PERMANENT 对象自保复制
//（obj.h"跳过回收"契约，同 minor from-space 走查；children 经复扫保守保活）。复制入队复扫
// 可将更多对象置 FORWARDED——free 遍必须后置于复扫之后，防"先释放后复活"的外部数组悬垂。
// 仅限 from-space：old 链死面无此优待（保身副本落 old 后失根即死——flag 非居所契约，
// 复审 Fix 2 钉定）
static void keepalivePermanent(MsVM* vm, MsObj* obj) {
  if ((obj->flags & (MS_OBJ_FORWARDED | MS_OBJ_MARK)) == 0 && (obj->flags & MS_OBJ_PERMANENT) != 0) {
    (void)gcCopyOf(vm, obj);
  }
}

void gcCollectAll(MsVM* vm) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(!heap->collecting);  // D6 纪律：markFn 内不得分配（嵌套收集破坏疏散状态机）
  MS_ASSERT(heap->grayCount == 0);
  heap->collecting = true;
  heap->fullEvac = true;
  heap->mode = GC_FORWARD;
  struct timespec tsStart;
  timespec_get(&tsStart, TIME_UTC);
  // (a) 链让位：旧 old 链（含 large 块）整链判死；疏散期 gcOldAlloc 落新链（fresh）
  heap->deadBlocks = heap->oldBlocks;
  heap->oldBlocks = NULL;
  heap->oldTail = NULL;
  // (b) roots 全闭包：槽经 gcForwardSlot——young/常规 old 复制转发；perm 链/slab/large 锁存追踪
  heap->cardScanOwner = NULL;
  gcMarkRoots(vm);
  gcDrainGray(vm);
  // (c) young 保身预扫：活跃侧非转发非锁存 PERMANENT（两遍纪律第一遍）
  for (MsObj* obj = (MsObj*)heap->youngFrom; (ms_u8*)obj < heap->youngBump;
       obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    keepalivePermanent(vm, obj);
  }
  gcDrainGray(vm);  // 保身副本出队（重复引用经 FORWARDED 早退，不死循环）
  // (d) large 幸存块原址回挂新链：追踪全部完成（young 保身复扫仍可补标 live）后方可走此步——
  //     先回挂后补标会把幸存者留死链遭释放
  for (GcBlock** link = &heap->deadBlocks; *link != NULL;) {
    GcBlock* blk = *link;
    if (blk->large && blk->live) {
      *link = blk->next;    // 摘出（对象不复制：大对象存活即整块存活）
      blk->next = NULL;
      blk->live = false;  // 存活位复位：跨 full 残留会把后续死块无条件回挂（≥32KB 永久泄漏）
      if (heap->oldBlocks == NULL) {
        heap->oldBlocks = blk;
      } else {
        heap->oldTail->next = blk;
      }
      heap->oldTail = blk;
    } else {
      link = &blk->next;
    }
  }
  // (e) 死面 free：FORWARDED 跳过（副本接管外部数组——误释放即双重 free）；死对象释放外部
  //     数组（list items / map slots / coroutine stack）。never 对疏散原件调 freeFn。
  //     large 死块无转发路径（幸存者上方已整块回挂）——单对象直收
  for (GcBlock* blk = heap->deadBlocks; blk != NULL; blk = blk->next) {
    if (blk->large) {
      gcFreeData((MsObj*)blk->base);
      continue;
    }
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < blk->bump;
         obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      if (!(obj->flags & MS_OBJ_FORWARDED)) {
        gcFreeData(obj);
      }
    }
  }
  for (MsObj* obj = (MsObj*)heap->youngFrom; (ms_u8*)obj < heap->youngBump;
       obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    if (!(obj->flags & MS_OBJ_FORWARDED)) {
      gcFreeData(obj);  // 死 young（半空间整体废弃，无逐对象 free）
    }
  }
  // (f) young 半空间交换废弃（同 minor 纪律：疏散侧不立即复用——FORWARDED 原头与死面在侧内
  //     保持可读，防陈旧 C 指针读点被新分配覆写）：活跃侧切至原非活跃侧（full 不用 to-space，
  //     该侧自上次 minor 起即死面已收/全新），游标复位基址；promote-all ⇒ 无 young 幸存者
  heap->youngFrom = heap->youngFrom == heap->youngA ? heap->youngB : heap->youngA;
  heap->youngBump = heap->youngFrom;
  heap->youngLimit = heap->youngFrom + heap->youngSize;
  heap->youngBytes = 0;
  heap->youngCount = 0;
  // (g) old 记账重算：新链（疏散副本 + 回挂 large + 保身副本）块内 bump 差求和；死链随块释放出账
  heap->oldBytes = 0;
  heap->oldCount = 0;
  for (const GcBlock* blk = heap->oldBlocks; blk != NULL; blk = blk->next) {
    heap->oldBytes += (size_t)(blk->bump - blk->base);
    heap->oldCount += blk->objCount;
  }
  // (h) slab sweep：在用未标记 chunk 入池（幸存 chunk 的 MARK 位随 sweep 清除）
  msSlabSweep(heap);
  // (i) MARK 清位：perm 链对象 + 回挂 large 幸存者（疏散副本 gcCopyOf 建头即清位，同走无害）
  gcClearBlockMarks(heap->oldBlocks);
  gcClearBlockMarks(heap->permBlocks);
  // (j) pin 修正（pins 非 root：存活性由可达性/PERMANENT 语义另行保证）
  for (int32_t i = 0; i < heap->pinCount; i++) {
    MsObj* pinned = *heap->pins[i];
    if ((pinned->flags & MS_OBJ_FORWARDED) != 0) {
      *heap->pins[i] = pinned->next;
    }
  }
  // (k) 注册表整体重建（裁决 150ac1d2e：不做逐块 Remove）：rangeCount 归零后按幸存链/arena
  //     重登记（登记参数镜像 gc_old.c blockNew / slab.c arenaNew）；随后死链释放内的
  //     gcRangeRemove 对已除名地址未命中即静默 no-op。
  //     已知 O(R²) 最坏面：插入有序 Add 在 GB 级块数下退化——T027 复审改批量 append + qsort
  heap->rangeCount = 0;
  for (GcBlock* blk = heap->oldBlocks; blk != NULL; blk = blk->next) {
    gcRangeAdd(heap, blk->base, blk->limit, blk, NULL);
  }
  for (GcBlock* blk = heap->permBlocks; blk != NULL; blk = blk->next) {
    gcRangeAdd(heap, blk->base, blk->limit, blk, NULL);
  }
  for (int p = 0; p < MS_SLAB_COUNT; p++) {
    size_t chunkSize = heap->slabChunk[p];
    if (chunkSize == 0) {
      continue;  // 未注册池类
    }
    for (GcSlabArena* a = heap->slabArena[p]; a != NULL; a = a->next) {
      ms_u8* data = (ms_u8*)(a + 1);
      gcRangeAdd(heap, data, data + chunkSize * (size_t)a->chunkCount, NULL, a);
    }
  }
  // (l) 死链释放（块内存；区间除名未命中静默）+ 清卡（幸存宿主位图归零）
  gcBlocksFree(heap, heap->deadBlocks);
  heap->deadBlocks = NULL;
  gcCardsClear(heap);
  // (m) heapGoal 按存活重算（23-gc §9：存活 × goalRatio；溢出封顶 SIZE_MAX）
  double goal = (double)(heap->oldBytes + heap->permBytes + heap->slabBytes) * heap->goalRatio;
  heap->heapGoal = goal >= (double)SIZE_MAX ? SIZE_MAX : (size_t)goal;
  struct timespec tsEnd;
  timespec_get(&tsEnd, TIME_UTC);
  // (n) 收尾态
  heap->gcPending = false;  // young 已空：溢出待收失义
  heap->fullEvac = false;
  heap->mode = GC_MARK;
  heap->collecting = false;
  heap->majorCount++;
  heap->majorNs += (ms_u64)(tsEnd.tv_sec - tsStart.tv_sec) * 1000000u +
                   (ms_u64)(tsEnd.tv_nsec - tsStart.tv_nsec) / 1000u;  // 单次耗时累计（Task 7 统计）
  MS_ASSERT(heap->grayCount == 0);
}

void gcSafepoint(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->collecting) {
    return;  // 防御：收集期内不得重入（markFn 内无分配，正常不可达）
  }
  if (heap->stress) {
    gcMinor(vm);  // 诊断压测：每个安全点皆 GC 点（其余分配点恒不回收——压测面即设计安全面）。
    // 有意不消费 gcPendingFull（诊断门）：stress 下 full/heap-goal 不经安全点触发——其执行与
    // OOM 语义由里程碑 C 单测在受控非 stress 环境直调 gcCollectAll/gcSafepoint 验证
    return;
  }
  if (heap->gcPendingFull) {
    heap->gcPendingFull = false;
    gcCollectAll(vm);
    size_t total = heap->youngBytes + heap->oldBytes + heap->permBytes + heap->slabBytes;
    if (total >= heap->threshold) {
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory (MS_GC_HEAP_MAX=%llu)",
               (unsigned long long)heap->threshold);
      vm->hasError = true;  // 安全点处置槽：PRE_DISPATCH 即接管，无分配方 NULL 传播面
      return;
    }
  }
  // 待收（曾溢出）或主动线（young ≥ 7/8：先于溢出回收，短命对象不外溢 old）
  if (heap->gcPending || heap->youngBytes >= heap->youngSize - (heap->youngSize >> 3)) {
    heap->gcPending = false;
    gcMinor(vm);
  }
}
