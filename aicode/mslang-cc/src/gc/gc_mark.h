// 并发标记 major（T027，23-gc §4 §6 §8）：GC 锁/条件变量/GC 线程/灰队列状态与周期控制接口。
// 互斥模型见 docs/superpowers/specs/2026-11-26-t027-concurrent-mark-design.md §3
#ifndef INCLUDE_MS_GC_GC_MARK_H_
#define INCLUDE_MS_GC_GC_MARK_H_

#include <stdbool.h>

#include "plat/plat_thread.h"
#include "gc/gc.h"

// GcHeap::conc：首次 major 惰性分配（gcConcurrentEnsure），gcHeapFree 首步释放（gcConcurrentFree）
typedef struct GcConcurrent {
  PlatMutex lock;     // GC 锁：GC 线程每步（一批对象/一块）全程持有；mutator 屏障写/结构性变更/minor/STW 持有；对持锁线程可重入
  PlatCond wake;      // GC 线程休眠/唤醒
  PlatThread* thread; // GC 标记线程（惰性创建；NULL = 未创建）
  bool threadTried;   // 已尝试创建线程（失败 → heap->gcThreadOff 降级，不再重试）
  bool exit;          // 退出请求（gcHeapFree）
  bool threadHold;    // 测试钩子：置位则 GC 线程仅休眠（mutator 独自分摊/驱动清扫）；仅经 gcSetGcThreadHold 持锁写
  bool markIdle;      // GC 线程已排空灰队列：终止握手请求（mutator 下一安全点执行 STW#2）
  MsObj** gray;       // 标记 worklist（与 minor 的 heap->gray 分离）
  int32_t grayCount, grayCap;
  ms_u64 markScannedBytes;  // 本周期已扫描字节（assist 配额依据）
  ms_u64 markTotalEst;      // 本周期标记量估计（STW#1 时 oldActive + permBytes + 周期内 old 分配）
  ms_u64 assistDebt;        // 未偿还 assist 欠账字节
  ms_u64 lastStw1Ns;        // 最近 STW#1 耗时（majorNs 累计用）
  int32_t stw2Aborts;       // STW#2 连续放弃次数
  bool validating;          // gcDebugValidateMarks 进行中（gcMarkSlot 改走访问队列）
  MsObj** visit;            // 校验访问队列
  int32_t visitCount, visitCap;
  PlatAtomic lockOwner;     // 持锁线程标识（0 = 无人；GC 锁重入判定）
  int32_t lockDepth;        // 重入深度（仅持锁者读写）
} GcConcurrent;

void gcLock(MsVM* vm);                // 持 GC 锁（conc 须存在；对持锁线程可重入——lockOwner + lockDepth）
void gcUnlock(MsVM* vm);
bool gcLockIfActive(MsVM* vm);        // conc 存在即加锁并返回 true（分配慢路径用）
void gcUnlockIfActive(MsVM* vm, bool locked);
void gcConcurrentEnsure(MsVM* vm);    // 惰性分配 conc + 锁/条件变量
void gcConcurrentFree(GcHeap* heap);  // 停线程（Task 5）并释放；幂等

// 屏障 API（msWriteBarrier/gcWriteBarrierRemove 及慢路径、结构性变更锁）的声明与契约见 gc/gc.h
void gcShade(GcHeap* heap, MsValue v);      // 持锁调用：置色入灰队列（非 OBJ / young / 已置色 → 空操作）
void gcBornOldNote(MsVM* vm, size_t bytes);  // old 侧分配记账（MARKING 期：assist 欠账 + 标记量估计）
void gcMajorStart(MsVM* vm);        // STW#1（安全点；OFF → MARKING）
void gcMajorSafepoint(MsVM* vm);    // MARKING 期安全点：终止握手（STW#2）/ assist
void gcMajorFinishMark(MsVM* vm);   // STW#2 不放弃版：MARKING → SWEEPING（清扫游标已备）
void gcMajorFinish(MsVM* vm);       // 同步完成：标记 → 清扫 → finalize（→ OFF）；无周期 no-op
// false：mutator 自行标记（单测确定性 / 降级）。仅对尚未创建线程的堆生效（gcMajorStart 时判定）；
// 线程已存在时用 gcSetGcThreadHold
void gcSetGcThreadEnabled(GcHeap* heap, bool enabled);
// 测试钩子：按住 / 放行 GC 线程（持锁写，消除与线程锁内读的数据竞争；放行即唤醒）；无并发基础设施时为 no-op
void gcSetGcThreadHold(MsVM* vm, bool hold);
// 标记完成后校验：返回"可达但未置色"的非 young 对象数。
// 须在 GC 线程被按住或停用时调用——真线程下清扫步会清 MARK 位而误报
int32_t gcDebugValidateMarks(MsVM* vm);
// 屏障槽位契约的免解引校验（Debug 绊线；返回 false = 槽位持有过期/悬垂引用）。判定只用堆的结构性知识，
// 确认落在存活的常规块内之后才读 flags：young 活跃侧 [youngFrom, youngBump) → 有效，非活跃半空间 → 过期；
// 区间注册表查不到 → 过期（finalize 已除名并释放的块在此显形，无需解引用）；块在待释放表内 → 过期；
// slab arena（注册表项 block == NULL）→ 该 chunk 须在用；常规块内存恒映射 → 读 flags，含 MS_OBJ_FREE → 过期。
// 盲区：指向块内 bump 之上的零基区的垃圾指针
bool gcSlotRefValid(MsVM* vm, const MsValue* v);

#endif  // INCLUDE_MS_GC_GC_MARK_H_
