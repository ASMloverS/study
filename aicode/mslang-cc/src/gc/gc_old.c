// old/perm bump block 分配器实现（T026，23-gc §1）：单次 calloc 块头 + 数据区（含 16B 对齐冗余），
// base 16 对齐保证块内对象均可用指针对齐访问；大对象（超单块容量或显式 gcLargeAlloc）独立成块
// 挂 old 链，不参与后续 bump 复用。块枚举协议：base 起 按 obj->size（对齐尺寸）步进至 bump
#include "gc/gc_old.h"

#include <stdlib.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/gc_sweep.h"

static size_t align16(size_t size) { return (size + 15) & ~(size_t)15; }

// 新块：calloc 整体零基；bump=base（空块），limit=base+dataSize（数据区精确界）
static GcBlock* blockNew(GcHeap* heap, size_t dataSize, bool large, bool perm) {
  GcBlock* blk = calloc(1, sizeof(GcBlock) + 16 + dataSize);
  MS_ASSERT(blk != NULL);
  ms_u8* data = (ms_u8*)blk + sizeof(GcBlock);
  blk->base = (ms_u8*)(((uintptr_t)data + 15) & ~(uintptr_t)15);
  blk->bump = blk->base;
  blk->limit = blk->base + dataSize;
  blk->large = large;
  blk->perm = perm;
  gcRangeAdd(heap, blk->base, blk->limit, blk, NULL);  // T026：块数据区入区间注册表（gcCardMark 宿主反查）
  return blk;
}

// 尾插：head/tail 为堆内链头/链尾槽位
static void chainAppend(GcBlock** head, GcBlock** tail, GcBlock* blk) {
  if (*head == NULL) {
    *head = blk;
  } else {
    (*tail)->next = blk;
  }
  *tail = blk;
}

// 块内 bump（perm/old 计数分轨）；free-list 复用内存非零基，头字段由 oldObjReady/gcPermAlloc 显式补写
static MsObj* blockBump(GcBlock* blk, size_t size16) {
  MsObj* obj = (MsObj*)blk->bump;
  blk->bump += size16;
  blk->objCount++;
  obj->size = size16;
  return obj;
}

static bool chainHasRoom(const GcBlock* blk, size_t size16) {
  return blk != NULL && !blk->large && (size_t)(blk->limit - blk->bump) >= size16;
}

// old 对象就绪：类型由调用方补写；诞生色见 spec §5
static MsObj* oldObjReady(GcHeap* heap, MsObj* obj, size_t size16) {
  obj->type = 0;
  obj->flags = gcBornFlags(heap);
  obj->next = NULL;
  obj->size = size16;
  return obj;
}

// 慢路径（调用方持 GC 锁）：已清扫块的空闲段优先于扩块；SWEEPING 中惰性 assist 清扫一块再试
static MsObj* gcOldAllocSlow(MsVM* vm, size_t size16) {
  GcHeap* heap = vm->heap;
  if (size16 <= MS_OLD_BLOCK) {
    for (int attempt = 0; attempt < GC_SWEEP_ASSIST_MAX; attempt++) {
      MsObj* obj = gcFreeListTake(heap, size16);
      if (obj != NULL) {
        heap->oldCount++;
        return oldObjReady(heap, obj, obj->size);  // 整段授予时 obj->size > size16：须以段长为准，尾部不留孤儿残隙
      }
      if (gcPhaseLoad(heap) != GC_PHASE_SWEEPING || !gcSweepStep(vm)) {
        break;
      }
    }
  }
  bool oversize = size16 > MS_OLD_BLOCK;  // 超单块容量：独立成块接尾（不参与后续 bump 复用）
  gcSealTailResidual(heap);  // 现尾块即将被超越：其余量先封口（必须在尾指针变更之前）
  GcBlock* blk = blockNew(heap, oversize ? size16 : MS_OLD_BLOCK, oversize, false);
  chainAppend(&heap->oldBlocks, &heap->oldTail, blk);
  heap->oldBytes += size16;
  heap->oldCount++;
  return oldObjReady(heap, blockBump(blk, size16), size16);
}

// old 侧分配入口：并发基础设施存在即整体持锁（Task 4 起 mutator 的 GC 锁可重入——minor GC 晋升期已持锁）。
// 计数（oldBytes/oldCount/objCount）只许在锁内改动：与清扫器的递减互斥，免丢失更新
MsObj* gcOldAlloc(MsVM* vm, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  GcBlock* tail = heap->oldTail;
  MsObj* obj;
  if (size16 <= MS_OLD_BLOCK && chainHasRoom(tail, size16)) {
    heap->oldBytes += size16;
    heap->oldCount++;
    obj = oldObjReady(heap, blockBump(tail, size16), size16);  // 快路径：尾块 bump
  } else {
    obj = gcOldAllocSlow(vm, size16);
  }
  gcBornOldNote(vm, obj->size);  // old 侧分配记账（spec §6）——所有 old 侧入口由构造覆盖
  gcUnlockIfActive(vm, lk);
  return obj;
}

MsObj* gcLargeAlloc(MsVM* vm, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  gcSealTailResidual(heap);  // 常规尾块被 large 块超越：其余量（可达近 128KB）先封口，否则永久搁置
  GcBlock* blk = blockNew(heap, size16, true, false);  // 独立块：数据区恰容纳单对象
  chainAppend(&heap->oldBlocks, &heap->oldTail, blk);
  blk->bump = blk->limit;  // 单对象占满：枚举协议一次步进出块
  blk->objCount = 1;
  heap->oldBytes += size16;
  heap->oldCount++;
  MsObj* obj = oldObjReady(heap, (MsObj*)blk->base, size16);
  gcBornOldNote(vm, obj->size);  // old 侧分配记账（spec §6）——所有 old 侧入口由构造覆盖
  gcUnlockIfActive(vm, lk);
  return obj;
}

MsObj* gcPermAlloc(MsVM* vm, MsObjType type, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);  // 追加与清扫步的 perm 清位走查互斥（permTail/bump 读写）；函数内无嵌套取锁
  bool oversize = size16 > MS_OLD_BLOCK;
  if (oversize || !chainHasRoom(heap->permTail, size16)) {  // 尾块不足 → 新块（perm 链仅 bump：不回收不释放）
    chainAppend(&heap->permBlocks, &heap->permTail, blockNew(heap, oversize ? size16 : MS_OLD_BLOCK, oversize, true));
  }
  MsObj* obj = blockBump(heap->permTail, size16);
  heap->permBytes += size16;
  heap->permCount++;
  obj->type = (ms_u8)type;
  obj->flags = MS_OBJ_PERMANENT;
  obj->next = NULL;
  gcUnlockIfActive(vm, lk);
  return obj;
}

bool gcObjInBlocks(const GcBlock* head, const MsObj* obj) {
  for (const GcBlock* blk = head; blk != NULL; blk = blk->next) {
    if ((const ms_u8*)obj >= blk->base && (const ms_u8*)obj < blk->limit) {
      return true;  // 命中数据区 [base, limit)
    }
  }
  return false;
}

void gcBlocksFree(GcHeap* heap, GcBlock* head) {  // 整链释放块内存并除名区间（对象外部数组由调用方 freeFn 走查先行释放）
  while (head != NULL) {
    GcBlock* next = head->next;
    gcRangeRemove(heap, head->base);  // T026：块数据区除名（防悬挂区间）
    free(head);
    head = next;
  }
}
