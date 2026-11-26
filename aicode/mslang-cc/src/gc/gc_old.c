// old/perm bump block 分配器实现（T026，23-gc §1）：单次 calloc 块头 + 数据区（含 16B 对齐冗余），
// base 16 对齐保证块内对象均可用指针对齐访问；大对象（超单块容量或显式 gcLargeAlloc）独立成块
// 挂 old 链，不参与后续 bump 复用。块枚举协议：base 起 按 obj->size（对齐尺寸）步进至 bump
#include "gc/gc_old.h"

#include <stdlib.h>

#include "common/common.h"
#include "gc/card_table.h"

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

// 链上 bump 分配公共面：尾块无空间（大块不参与复用）→ 新 128KB 块；超单块容量独立成块
// 计数双轨：块 objCount + 堆 bytes/count（perm 链记 permBytes/permCount）
static MsObj* chainBump(GcHeap* heap, bool perm, size_t size16) {
  GcBlock** head = perm ? &heap->permBlocks : &heap->oldBlocks;
  GcBlock** tail = perm ? &heap->permTail : &heap->oldTail;
  bool oversize = size16 > MS_OLD_BLOCK;
  if (oversize || *tail == NULL || (*tail)->large || (size_t)((*tail)->limit - (*tail)->bump) < size16) {
    chainAppend(head, tail, blockNew(heap, oversize ? size16 : MS_OLD_BLOCK, oversize, perm));
  }
  GcBlock* blk = *tail;
  MsObj* obj = (MsObj*)blk->bump;
  blk->bump += size16;
  blk->objCount++;
  if (perm) {
    heap->permBytes += size16;
    heap->permCount++;
  } else {
    heap->oldBytes += size16;
    heap->oldCount++;
  }
  obj->size = size16;  // 对齐尺寸：块枚举按 size 步进；type/flags/next 保持零基由调用方补写
  return obj;
}

MsObj* gcOldAlloc(MsVM* vm, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  return chainBump(vm->heap, false, size16);
}

MsObj* gcLargeAlloc(MsVM* vm, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcBlock* blk = blockNew(vm->heap, size16, true, false);  // 独立块：数据区恰容纳单对象
  chainAppend(&vm->heap->oldBlocks, &vm->heap->oldTail, blk);
  MsObj* obj = (MsObj*)blk->base;
  blk->bump = blk->limit;  // 单对象占满：枚举协议一次步进出块
  blk->objCount = 1;
  vm->heap->oldBytes += size16;
  vm->heap->oldCount++;
  obj->size = size16;
  return obj;
}

MsObj* gcPermAlloc(MsVM* vm, MsObjType type, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  MsObj* obj = chainBump(vm->heap, true, size16);
  obj->type = (ms_u8)type;
  obj->flags = MS_OBJ_PERMANENT;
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
