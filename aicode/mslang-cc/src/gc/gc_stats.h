// gc_stats.h — GC 统计埋点（T027，23-gc §9 / 29 §4）：耗时样本环（µs，各 64）与分位
#ifndef INCLUDE_MS_GC_GC_STATS_H_
#define INCLUDE_MS_GC_GC_STATS_H_

#include "gc/gc.h"

// 样本入环（ns → µs）：count 封顶 64 兼作有效样本数——环满后整体前移淘汰最旧、最新居尾（恒按时间序）
void gcStatSample(ms_u64* ring, int32_t* count, ms_u64 ns);
// 环内样本分位（µs；pct ∈ [0,1]；count ≤ 0 返回 0；count ≤ 64 为内部不变量断言）：拷贝后插入排序 + 线性插值
unsigned long long gcRingPercentile(const ms_u64* ring, int32_t count, double pct);
// major STW 分位：stw = 1 取 STW#1 环，否则 STW#2 环
unsigned long long gcStwPercentile(const GcHeap* heap, int stw, double pct);

#endif  // INCLUDE_MS_GC_GC_STATS_H_
