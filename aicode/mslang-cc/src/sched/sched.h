// 调度器骨架（T028，24 §1-§4 §8 §9）：G（执行上下文 + 状态）/ M（worker + 本地 runq）/ 全局 runq / 窃取 / park；
// 寄存器换入换出（spec §2 不变式）。多 worker 并发执行字节码归 T029（per-worker 活寄存器）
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
} MsGCtx;

typedef struct MsM MsM;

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
  // T028 root 枚举无锁——单 mutator，依据见 msSchedMarkRoots 注释；T029 多 mutator 须 safepoint 停稳
  MsG* allG;
  int32_t nextGId;
  PlatMutex mu;   // 保护 allG / 全局 runq / sleepingCount / stop / G 状态迁移
  PlatCond cond;  // 空闲 worker 休眠
  int32_t sleepingCount;
  int32_t completedCount;  // G 进入 DEAD 时 +1：主循环等待后台 G 结束的变更信号（mu 保护）
  bool stop;
  int32_t backgroundWaitMs;  // runtime.backgroundWaitMs（24 §4；缺省 0 = 主 G 结束即退出；模块归 T036）
  int32_t eventsPending;     // 死锁判定：定时器 / IO / 就绪 channel 待办计数（T028 恒 0）
  bool deadlock;             // msSchedMain 判定死锁退出（ms.c → 退出码 2）
  size_t stackMaxBytes;      // 新 G 的缺省栈预算（env 解析一次）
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
// 判定 / 观测
bool msSchedHasRunnable(MsSched* s);
bool msSchedDeadlocked(MsSched* s);  // spec §3：无 RUNNABLE/RUNNING ∧ 全员 WAITING/SLEEPING ∧ eventsPending == 0
bool msSchedStopping(MsSched* s);
int32_t msSchedSleepingCount(MsSched* s);
int32_t msSchedStealCount(MsSched* s);
void msSchedSafePoint(MsVM* vm);  // CHECK_SAFEPOINT 统一入口（T028 空钩子；T029 抢占决策）
void msSchedMarkRoots(MsVM* vm);  // gcMarkRoots 尾接：parked G 的 ctx（Task 5）

#endif  // INCLUDE_MS_SCHED_SCHED_H_
