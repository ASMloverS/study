// 并发标记 major（T027，23-gc §4 §6 §8）：GC 锁/条件变量/GC 线程/灰队列状态与周期控制接口。
// 互斥模型见 docs/superpowers/specs/2026-11-26-t027-concurrent-mark-design.md §3
#ifndef INCLUDE_MS_GC_GC_MARK_H_
#define INCLUDE_MS_GC_GC_MARK_H_

#include <stdbool.h>

#include "plat/plat_thread.h"
#include "gc/gc.h"

// GcHeap::conc：首次 major 惰性分配（gcConcurrentEnsure），gcHeapFree 首步释放（gcConcurrentFree）
typedef struct GcConcurrent {
  PlatMutex lock;     // GC 锁：GC 线程每步（一批对象/一块）全程持有；mutator 屏障写/结构性变更/minor/STW 持有
  PlatCond wake;      // GC 线程休眠/唤醒
  PlatThread* thread; // GC 标记线程（惰性创建；NULL = 未创建）
  bool threadTried;   // 已尝试创建线程（失败 → heap->gcThreadOff 降级，不再重试）
  bool exit;          // 退出请求（gcHeapFree）
  bool markIdle;      // GC 线程已排空灰队列：终止握手请求（mutator 下一安全点执行 STW#2）
  MsObj** gray;       // 标记 worklist（与 minor 的 heap->gray 分离）
  int32_t grayCount, grayCap;
  ms_u64 markScannedBytes;  // 本周期已扫描字节（assist 配额依据）
  ms_u64 markTotalEst;      // 本周期标记量估计（STW#1 时 oldActive + 周期内 old 分配）
  ms_u64 assistDebt;        // 未偿还 assist 欠账字节
  ms_u64 lastStw1Ns;        // 最近 STW#1 耗时（majorNs 累计用）
  int32_t stw2Aborts;       // STW#2 连续放弃次数
  bool validating;          // gcDebugValidateMarks 进行中（gcMarkSlot 改走访问队列）
  MsObj** visit;            // 校验访问队列
  int32_t visitCount, visitCap;
} GcConcurrent;

void gcLock(MsVM* vm);                // 持 GC 锁（conc 须存在）
void gcUnlock(MsVM* vm);
bool gcLockIfActive(MsVM* vm);        // conc 存在即加锁并返回 true（分配慢路径用）
void gcUnlockIfActive(MsVM* vm, bool locked);
void gcConcurrentEnsure(MsVM* vm);    // 惰性分配 conc + 锁/条件变量
void gcConcurrentFree(GcHeap* heap);  // 停线程（Task 5）并释放；幂等

#endif  // INCLUDE_MS_GC_GC_MARK_H_
