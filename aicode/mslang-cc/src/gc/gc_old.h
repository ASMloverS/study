// old/perm bump block 分配器（T026，23-gc §1）：128KB 块链 + 大对象独立块；块可按 size 步进枚举
#ifndef INCLUDE_MS_GC_GC_OLD_H_
#define INCLUDE_MS_GC_GC_OLD_H_

#include <stdbool.h>
#include <stddef.h>

#include "gc/gc.h"
#include "obj/obj.h"

#define MS_OLD_BLOCK (128u * 1024u)  // 23-gc §1：128KB/块
#define MS_LARGE_OBJ (32u * 1024u)   // >32KB 大对象直入 old（独立块，不复制）
#define MS_CARD (512u)               // card 粒度（23-gc §5；位图挂块头）

typedef struct GcBlock {
  struct GcBlock* next;
  ms_u8 *base, *bump, *limit;
  int32_t objCount;
  ms_u8 cards[MS_OLD_BLOCK / MS_CARD / 8];  // 256 card = 32B 脏位图
  bool large;
  bool perm;
  bool live;  // T026 full 疏散：large 块存活标记（引用经脏卡/roots 触达即置位；死块整释）
} GcBlock;

MsObj* gcOldAlloc(MsVM* vm, size_t size);                    // 尾块不足→新块；晋升/young 溢出目的地
MsObj* gcLargeAlloc(MsVM* vm, size_t size);                  // 大对象独立块（单对象，挂 old 链）
MsObj* gcPermAlloc(MsVM* vm, MsObjType type, size_t size);   // perm 链 + MS_OBJ_PERMANENT
bool gcObjInBlocks(const GcBlock* head, const MsObj* obj);   // 线性块区间判定
void gcBlocksFree(GcHeap* heap, GcBlock* head);  // 释放整链并除名区间（块内对象暂无外部数据；freeFn 遍历归 Task 6）

#endif  // INCLUDE_MS_GC_GC_OLD_H_
