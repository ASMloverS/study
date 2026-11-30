// gc_stats.c — GC 统计埋点实现（T027）：分位实现自 T026 gcMinorPercentile 抽出，minor 复用
#include "gc/gc_stats.h"

#include <string.h>

unsigned long long gcRingPercentile(const ms_u64* ring, int32_t count, double pct) {
  MS_ASSERT(count <= 64);  // 环容量 64：count 由 gcStatSample 封顶（内部不变量，防栈缓冲溢出）
  if (count <= 0) {
    return 0;
  }
  ms_u64 buf[64];
  memcpy(buf, ring, sizeof(ms_u64) * (size_t)count);
  for (int i = 1; i < count; i++) {  // 插入排序（样本 ≤ 64，排序代价可忽略）
    ms_u64 key = buf[i];
    int j = i - 1;
    while (j >= 0 && buf[j] > key) {
      buf[j + 1] = buf[j];
      j--;
    }
    buf[j + 1] = key;
  }
  double pos = pct * (double)(count - 1);
  int i0 = (int)pos;
  if (i0 >= count - 1) {
    return buf[count - 1];
  }
  double frac = pos - (double)i0;
  return (unsigned long long)((double)buf[i0] + ((double)buf[i0 + 1] - (double)buf[i0]) * frac);
}

void gcStatSample(ms_u64* ring, int32_t* count, ms_u64 ns) {
  ms_u64 us = ns / 1000u;
  if (*count < 64) {
    ring[(*count)++] = us;  // 未满：尾部追加
    return;
  }
  // 环满：count 封顶兼作有效样本数（无独立回绕游标，count % 64 恒 0），故整体前移淘汰最旧、最新居尾
  // （ring 恒按时间序）；每轮收集仅一笔样本，63 字搬移相对收集成本可忽略
  memmove(ring, ring + 1, sizeof(ms_u64) * 63);
  ring[63] = us;
}

unsigned long long gcStwPercentile(const GcHeap* heap, int stw, double pct) {
  return stw == 1 ? gcRingPercentile(heap->stw1Ns, heap->stw1Count, pct)
                  : gcRingPercentile(heap->stw2Ns, heap->stw2Count, pct);
}
