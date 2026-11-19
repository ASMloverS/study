// young 双半空间复制式 GC（T026，23-gc §3）：Cheney 复制 + 年龄晋升 + 卡记忆集扫描
#ifndef INCLUDE_MS_GC_GC_YOUNG_H_
#define INCLUDE_MS_GC_GC_YOUNG_H_

#include "gc/gc.h"

// 活跃半空间 bump（无余量由 msObjAlloc 路由/调用方触发 minor 后重试；size 须已 16 对齐）
MsObj* gcYoungAlloc(MsVM* vm, MsObjType type, size_t size);
// Cheney minor：roots + 脏卡 + 全部在用 slab chunk → 复制/晋升/槽修正 → 交换半空间 + 粘性卡
void gcMinor(MsVM* vm);
// FORWARD 模式槽修正（Task 4 预留实装；gc.c gcMarkSlot 分派入口）：young 复制/转发，
// fullEvac 下 perm/slab/large 追踪存活、常规 old 疏散复制
void gcForwardSlot(MsVM* vm, MsValue* slot);
// minor 耗时样本分位值（µs；pct ∈ (0,1]；无样本返回 0）：统计/测试用（29 §4 口径）
unsigned long long gcMinorPercentile(GcHeap* heap, double pct);

#endif  // INCLUDE_MS_GC_GC_YOUNG_H_
