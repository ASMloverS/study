// card_table.h — card marking 记忆集（T026，23-gc §5）：old/perm 块 512B 卡脏位 + 全局区间注册表
#ifndef INCLUDE_MS_GC_CARD_TABLE_H_
#define INCLUDE_MS_GC_CARD_TABLE_H_

#include "gc/gc.h"
#include "gc/gc_old.h"

// 地址区间注册表项（有序数组，二分查找）：block 与 slab arena 两种宿主
typedef struct GcRange {
  ms_u8* start;              // 数据区起点（block: base；arena: 首 chunk 地址）
  ms_u8* end;                // 数据区终点（block: limit；arena: 末 chunk 尾）
  struct GcBlock* block;     // 块宿主（NULL ⇒ arena 宿主）
  struct GcSlabArena* arena;
} GcRange;

void gcRangeAdd(GcHeap* h, ms_u8* start, ms_u8* end, struct GcBlock* block, struct GcSlabArena* arena);
void gcRangeRemove(GcHeap* h, ms_u8* start);  // 按 start 定位删除（块/arena 释放时）
GcRange* gcRangeFind(GcHeap* h, ms_u8* addr);  // 二分：addr ∈ [start,end)，无则 NULL
void gcCardMark(GcHeap* h, const MsObj* host);  // host 所在宿主的卡置位（跨卡对象只标首卡——扫描按区间相交）
void gcCardsClear(GcHeap* h);                    // 全部宿主位图清零（minor/full 收尾）
int gcCardDirtyCount(const GcHeap* h);           // 脏卡总数（测试/统计）

#endif  // INCLUDE_MS_GC_CARD_TABLE_H_
