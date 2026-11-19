// card_table.c — card marking 记忆集实现（T026，23-gc §5）
// 区间注册表：old/perm 块与 slab arena 创建时登记、释放时除名；gcCardMark 经注册表反查宿主，
// young 半空间/异路径 malloc 对象不在表内 → 无宿主卡（no-op）。脏卡由 Task 6 minor 扫描消费
#include "gc/card_table.h"

#include <string.h>

#include "common/common.h"

// 按 start 升序插入（尾扩一槽后移到有序位）：块/arena 创建即登记，地址无重叠
void gcRangeAdd(GcHeap* h, ms_u8* start, ms_u8* end, struct GcBlock* block, struct GcSlabArena* arena) {
  MS_ARRAY_PUSH(h->ranges, h->rangeCount, h->rangeCap, ((GcRange){0}));
  int32_t i = h->rangeCount - 1;
  while (i > 0 && h->ranges[i - 1].start > start) {
    h->ranges[i] = h->ranges[i - 1];
    i--;
  }
  h->ranges[i] = (GcRange){start, end, block, arena};
}

// 按 start 定位删除：块/arena 释放时除名（表小，线性定位足够；未命中静默）
void gcRangeRemove(GcHeap* h, ms_u8* start) {
  for (int32_t i = 0; i < h->rangeCount; i++) {
    if (h->ranges[i].start == start) {
      memmove(&h->ranges[i], &h->ranges[i + 1], sizeof(GcRange) * (size_t)(h->rangeCount - 1 - i));
      h->rangeCount--;
      return;
    }
  }
}

// 二分：最大 start <= addr 的表项，且 addr < end 即命中（区间互不重叠，命中唯一）
GcRange* gcRangeFind(GcHeap* h, ms_u8* addr) {
  int32_t lo = 0;
  int32_t hi = h->rangeCount - 1;
  int32_t best = -1;
  while (lo <= hi) {
    int32_t mid = lo + (hi - lo) / 2;
    if (h->ranges[mid].start <= addr) {
      best = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  if (best >= 0 && addr < h->ranges[best].end) {
    return &h->ranges[best];
  }
  return NULL;
}

// host 所在宿主的卡置位：块宿主按 (host-base)/512 定卡；large 块位图仅覆 128KB——单对象块
// 恒扫，约定只标 cards[0]；arena 宿主同理按数据区偏移定卡（64KB → 至多 128 卡）
void gcCardMark(GcHeap* h, const MsObj* host) {
  GcRange* r = gcRangeFind(h, (ms_u8*)host);
  if (r == NULL) {
    return;  // young 半空间/异路径 malloc：无宿主卡（young 由 roots 直接扫）
  }
  size_t cardIdx = (size_t)((const ms_u8*)host - r->start) / MS_CARD;
  if (r->block != NULL) {
    if (r->block->large) {
      r->block->cards[0] |= (ms_u8)1u;  // large 单卡约定：跨 128KB 位图界，单对象块整扫
      return;
    }
    MS_ASSERT(cardIdx < MS_OLD_BLOCK / MS_CARD);
    r->block->cards[cardIdx >> 3] |= (ms_u8)(1u << (cardIdx & 7));
    return;
  }
  if (cardIdx >= 128) {
    cardIdx = 0;  // 单超尺 chunk arena 退化 cards[0] 单卡约定，同 large 块（cards[16]=128 位）
  }
  MS_ASSERT(cardIdx < sizeof(r->arena->cards) * 8);
  r->arena->cards[cardIdx >> 3] |= (ms_u8)(1u << (cardIdx & 7));
}

// 全部宿主位图清零（minor/full 收尾）：按注册表逐宿主 memset，O(ranges)
void gcCardsClear(GcHeap* h) {
  for (int32_t i = 0; i < h->rangeCount; i++) {
    const GcRange* r = &h->ranges[i];
    if (r->block != NULL) {
      memset(r->block->cards, 0, sizeof(r->block->cards));
    } else {
      memset(r->arena->cards, 0, sizeof(r->arena->cards));
    }
  }
}

// 脏卡总数（测试/统计）：逐宿主位图 popcount 之和
int gcCardDirtyCount(const GcHeap* h) {
  int count = 0;
  for (int32_t i = 0; i < h->rangeCount; i++) {
    const GcRange* r = &h->ranges[i];
    const ms_u8* bits = r->block != NULL ? r->block->cards : r->arena->cards;
    size_t bytes = r->block != NULL ? sizeof(r->block->cards) : sizeof(r->arena->cards);
    for (size_t b = 0; b < bytes; b++) {
      for (ms_u8 m = bits[b]; m != 0; m &= (ms_u8)(m - 1)) {
        count++;
      }
    }
  }
  return count;
}
