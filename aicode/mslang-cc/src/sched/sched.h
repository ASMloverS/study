// 调度器骨架（T028，24 §1-§4 §8 §9）：G（执行上下文 + 状态）/ M（worker + 本地 runq）/ 全局 runq / 窃取 / park；
// 寄存器换入换出（spec §2 不变式）。T029：单 mutator 时间片——字节码 G 的执行由 vmLock 串行化（真并行见 T029 spec §8）
#ifndef INCLUDE_MS_SCHED_SCHED_H_
#define INCLUDE_MS_SCHED_SCHED_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/common.h"
#include "plat/plat_atomic.h"
#include "plat/plat_thread.h"
#include "vm/errors.h"
#include "vm/vm.h"

#define MS_SCHED_DEFAULT_MAX 8   // 缺省 worker 封顶（任务书 §6：大核机器默认偏高）
#define MS_SCHED_MAX_WORKERS 64  // MS_SCHED_WORKERS 显式上限（workers 数组维度）
#define MS_RUNQ_CAP 256          // 本地 runq 容量（满则旧半队溢入全局 runq）
#define MS_SAFEPOINT_BUDGET \
  1000  // CHECK_SAFEPOINT 预算（Debug MSVC ≈ 1ms 量级；耗尽时求值一次让出 / 取消判定）——新 G 以满预算起步

typedef enum MsGState { MS_G_DEAD = 0, MS_G_RUNNABLE, MS_G_RUNNING, MS_G_WAITING, MS_G_SLEEPING } MsGState;

typedef struct MsG MsG;
typedef void (*MsGFn)(MsG* g);  // C 入口（假 G；T029 go 入口同形）

// 换出态：运行中这些数据居 MsVM 同名字段（活寄存器），parked 时居此（所有权随之转移）
typedef struct MsGCtx {
  MsValue* stack;
  int32_t stackTop, stackCap;
  MsFrame* frames;
  int32_t frameCount, frameCap;
  struct MsObjUpvalue* openUpvalues;
  MsTryRecord* tryStack;
  int32_t tryCount, tryCap;
  int32_t safepointBudget;
  // T029：错误槽与 C 层重入深度按 G 换入换出（异常隔离的根 mechanism，spec 裁决 2）；curExc 为 GC root
  bool hasError;
  char errMsg[240];
  int32_t errLine;
  MsValue curExc;
  int32_t callDepth;
} MsGCtx;

typedef struct MsM MsM;
typedef struct MsObjFuture MsObjFuture;    // Future 对象（sched/future.h；按指针避免头环）
typedef struct MsSpawnThunk MsSpawnThunk;  // go 入口 thunk（vm/spawn.h；按指针避免头环）

struct MsG {
  MsGState state;
  MsGFn fn;  // 非 NULL = C 入口 G（不进入 VM）
  void* arg;
  MsGCtx ctx;            // RUNNING 期间全零（活寄存器在 MsVM）
  size_t stackMaxBytes;  // 栈字节预算（sched->stackMaxBytes 快照）
  int32_t id;
  MsM* owner;  // 最近运行的 worker（NULL = 未运行过）；写者 = 正在运行该 G 的 worker；跨线程读（Task 5 GC roots）须经
               // safepoint 同步
  MsG* nextAll;  // allG 链
  // ---- T029（字节码 G）：除 cancel 外均由运行它的 worker 在 vmLock 内读写 ----
  MsObjFuture* future;  // go-Future：G 的 GC root（msSchedMarkRoots）；G 死亡时置 NULL
  MsSpawnThunk* thunk;  // go 入口 thunk；G 死亡 / msSchedFree 时 free（单块分配）
  int32_t runDepth;     // msVmRunFrames 嵌套深度；1 = 最外层（唯一可让出 / 挂起的层）
  PlatAtomic cancel;  // 取消标记：runtime.cancel 置位，目标 G 下一预算耗尽的检查点消费（relaxed）
};

// 本地 runq（owner 尾进头出 FIFO；窃取者持锁从头取半队）
typedef struct MsRunq {
  MsG** items;
  int32_t cap, head, tail;  // [head, tail)；head ≥ cap 时两者同步回绕，保持 [0, 2cap)
  PlatMutex lock;
} MsRunq;

struct MsM {
  struct MsSched* sched;
  int32_t idx;
  PlatThread* thread;  // worker 0 恒 NULL（主线程）
  MsRunq runq;
  MsG* current;  // 正在运行的 G（NULL = 空闲）；写者 = 正在运行该 G 的 worker；跨线程读（Task 5 GC roots）须经
                 // safepoint 同步
  void* nursery;  // 该 worker 的 nursery 身份句柄（T028 全部 = heap->youngA；分区见 spec §6）
  uint32_t rng;   // 窃取受害者随机起点（xorshift32）
};

typedef struct MsSched MsSched;
struct MsSched {
  MsVM* vm;
  int32_t workerCount;  // workers 数组长度（env / 缺省决定）
  int32_t started;      // msSchedStart 实际拉起数 + 1（0 = 未启动）；主线程专用，无锁
  MsM* workers;
  MsG* mainG;  // 主 G（msVmInit 创建；活于 VM）
  // 全部 G；入链（msGNew）受 mu 保护，整链拆解（msSchedFree）在全部 worker join 后进行；
  // T029：root 枚举无锁——字节码 G 的枚举与入链同在持 vmLock 的线程，依据见 msSchedMarkRoots 注释
  MsG* allG;
  int32_t nextGId;
  PlatMutex mu;   // 保护 allG / 全局 runq / sleepingCount / stop / G 状态迁移
  PlatCond cond;  // 空闲 worker 休眠
  int32_t sleepingCount;
  int32_t completedCount;  // G 进入 DEAD 时 +1：主循环等待后台 G 结束的变更信号（mu 保护）
  bool stop;
  int32_t
      backgroundWaitMs;  // runtime.backgroundWaitMs（24 §4；env MS_BG_WAIT_MS；缺省 0 = 主 G 结束即退出；模块归 T036）
  PlatAtomic bgDeadline;  // T029：主 G 结束后的收尾截止（ms，单调钟；< 0 = 未起算）。写者主线程（release），
                          // 读者为持 vmLock 的 worker（acquire）
  PlatMutex vmLock;  // T029 单 mutator 大锁：字节码 G 的 enter / 执行 / leave / GC 枚举 / 错误槽读写只在持锁线程
  PlatAtomic vmWaiting;  // T029：已取走字节码 G、正阻塞在 vmLock 上的 worker 数（在途 G——取 G 时即置 RUNNING，不计入
                         // RUNNABLE）。 持有者据此在检查点让出；acq_rel 自增先于加锁、自减紧随取锁
  PlatAtomic vmLockEpoch;  // T029：vmLock 的取锁代际（每次取到锁 +1）。释放者等它变化 = 已有他人取到锁（SRWLock 非 FIFO
                           // 的交接保障）
  // ---- T029 统计（vmLock 内写；msSchedStatsLine 读）----
  ms_u64 spawnCount;      // SPAWN 次数
  ms_u64 yieldCount;      // 让出次数
  ms_u64 sliceCount;      // 字节码 G 时间片（一次运行）计数
  ms_u64 sliceNs;         // 时间片累计耗时（ns）
  int32_t eventsPending;  // 死锁判定：定时器 / IO / 就绪 channel 待办计数（T028 恒 0）
  bool deadlock;          // msSchedMain 判定死锁退出（ms.c → 退出码 2）
  size_t stackMaxBytes;   // 新 G 的缺省栈预算（env 解析一次）
  PlatAtomic stealCount;
  MsG** globalRunq;  // 全局 runq（简单 FIFO，mu 保护）
  int32_t globalHead, globalTail, globalCap;
};

// ---- API ----
// 生命周期
int32_t msSchedDefaultWorkers(void);  // MS_SCHED_WORKERS：十进制 ≥1（上限 MS_SCHED_MAX_WORKERS）否则 min(platCpuCount,
                                      // 8)；首尾空白/尾随垃圾均回落缺省
void msSchedInit(MsVM* vm);  // vm->heap 就绪后调用：workers / runq / 主 G；不拉线程
void msSchedFree(MsVM* vm);  // msGLeave 同步活寄存器后释放全部 G 与调度器（vm->sched / g 清零）
MsG* msGNew(MsSched* s, MsGFn fn, void* arg);       // RUNNABLE，入 allG；NULL = OOM
void msGSetState(MsSched* s, MsG* g, MsGState st);  // 24 §2 合法迁移（MS_ASSERT 守卫；同态幂等）
int32_t msSchedCountState(MsSched* s, MsGState st);
// 寄存器换入换出（spec §2）：enter 时若 vm->g != g 先 leave 当前 G；leave 把活寄存器写回 vm->g->ctx
void msGEnter(MsVM* vm, MsG* g);
void msGLeave(MsVM* vm);
// runq / 窃取（Task 3）
void msSchedRunqPush(MsM* m, MsG* g);  // owner 本地尾进（满则旧半队溢入全局 runq + 唤醒）
MsG* msSchedRunqPop(MsM* m);           // owner 本地头出
int32_t msSchedRunqLen(MsM* m);
// 唤醒设计所依赖的不变式：G 自创建即 RUNNABLE，直至 worker 弹出并置 RUNNING——状态谓词（hasRunnable）对已入队与在途 G
// 一视同仁；禁止在入队时改状态，或把谓词改为按队列长度判定
void msSchedEnqueue(MsSched* s, MsG* g);  // 全局 runq 尾进 + 唤醒一个休眠 worker
MsG* msSchedGlobalPop(MsSched* s);
int32_t msSchedGlobalLen(MsSched* s);
int32_t msSchedSteal(MsM* m);  // 随机受害者偷半队入本地；返回偷得数（0 = 无）
// worker（Task 4）
void msWorkerRun(MsM* m, MsG* g);  // 执行一个 G 至结束（fn 直调 / 换入 runFrames 换出）；终态 DEAD
void msWorkerLoop(MsM* m);         // 取 G → 运行；无活 → park；直到 stop
void msSchedStart(MsSched* s);     // 拉起 worker 1..N-1（失败降级 + stderr 提示）
void msSchedStop(MsSched* s);      // stop + broadcast + join
void msSchedMain(MsVM* vm);        // 主线程入口：start → 主 G 直接运行 → 退出策略循环 → stop
MsG* msSchedFindWork(MsM* m);      // 本地 → 全局 → 窃取 → [netpoll 桩] → NULL
void msSchedPark(MsM* m);          // 条件变量休眠直至 stop 或有 RUNNABLE
int32_t msSchedWaitChange(
    MsM* m, int32_t seenCompleted);  // 主循环专用——休眠至 stop / 有 RUNNABLE / 有 G 完成；返回当前 completedCount
// 限时变体（收尾截止）：limitMs ≥ 0 时至多等到时限——他 worker 上长跑 / 让出弹跳的 G
// 不发任何状态变化信号，无限等待会错过截止
int32_t msSchedWaitChangeMs(MsM* m, int32_t seenCompleted, int32_t limitMs);
// 判定 / 观测
bool msSchedHasRunnable(MsSched* s);
bool msSchedDeadlocked(MsSched* s);  // spec §3：无 RUNNABLE/RUNNING ∧ 全员 WAITING/SLEEPING ∧ eventsPending == 0
bool msSchedStopping(MsSched* s);
int32_t msSchedSleepingCount(MsSched* s);
int32_t msSchedStealCount(MsSched* s);
// ---- T029 ----
typedef enum MsSafePoint { MS_SP_RUN = 0, MS_SP_YIELD, MS_SP_CANCEL } MsSafePoint;
// CHECK_SAFEPOINT 统一入口（预算耗尽时调用，spec §3.2）。CANCEL = 取消标记已取走（调用方抛 CancelledError）；
// YIELD = 当前 G 应让出（调用方保存 ip 后退出 dispatch）；RUN = 续行。调用方为持 vmLock 的 mutator
MsSafePoint msSchedSafePoint(MsVM* vm);
// 让出的 G 入全局 runq 尾且不唤醒 worker（findWork 本地优先——回本地尾会饿死全局队列的 G；Go 同款）
void msSchedDefer(MsSched* s, MsG* g);
// goroutineStats 一行文本（24 §9；runtime 模块与 MS_VM_STATS 报表共用）；返回 snprintf 语义长度。
// 调用方须为持 vmLock 的 mutator，或调度器已停（内部取 mu / runq 锁）
int32_t msSchedStatsLine(MsSched* s, char* buf, int32_t cap);
// env MS_BG_WAIT_MS（十进制 ms）：前导空白 / 尾随垃圾 / 非正 / 超一小时一律回落 0
int32_t msBackgroundWaitMs(void);
void msSchedMarkRoots(MsVM* vm);  // gcMarkRoots 尾接：parked G 的 ctx（Task 5）

#endif  // INCLUDE_MS_SCHED_SCHED_H_
