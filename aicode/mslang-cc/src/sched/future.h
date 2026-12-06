// Future 对象（T029，24 §7 / 08 §5）：go 表达式的返回值；PENDING → DONE | FAILED 单向；waiters = await 挂起的 G。
// 本任务仅最小形态（join）；.then/.catch/all/race 与 async Future 归 T031
#ifndef INCLUDE_MS_SCHED_FUTURE_H_
#define INCLUDE_MS_SCHED_FUTURE_H_

#include <stdbool.h>
#include <stdint.h>

#include "common/common.h"
#include "obj/obj.h"
#include "sched/sched.h"
#include "vm/vm.h"

typedef enum MsFutureState { MS_FUT_PENDING = 0, MS_FUT_DONE, MS_FUT_FAILED } MsFutureState;
// cancel 仅对 GO 生效（08 §7：async 协程由数据依赖自然终止）
typedef enum MsFutureKind { MS_FUT_KIND_GO, MS_FUT_KIND_ASYNC } MsFutureKind;

typedef struct MsObjFuture {
  MsObj head;
  ms_u8 state;     // MsFutureState
  ms_u8 kind;      // MsFutureKind
  MsValue result;  // DONE: 目标 G 的返回值
  MsValue err;     // FAILED: 未捕获的异常实例
  MsG* g;          // GO: 目标 G（state 离开 PENDING 后不再解引用）
  MsG** waiters;   // WAITING 的 G（FIFO）；完成即释放
  int32_t waiterCount, waiterCap;
} MsObjFuture;

// 进程级 mark / free 表注册（幂等；msVmInit 调用）
void msFutureInit(void);
// 新建 PENDING Future；NULL = OOM（错误槽可能已由分配 guard 置位——调用方经 msVmRaiseFromSlot 收口）
MsObjFuture* msFutureNew(MsVM* vm, MsFutureKind kind);
bool msIsFuture(const MsValue* v);
// 置终态并唤醒全部 waiters（WAITING → RUNNABLE，入 m 本地 runq 尾）。调用方为 mutator（持 vmLock），
// fut 须 PENDING 且此后不再 settle；值的写入经混合屏障（宿主可晋升 old）
void msFutureComplete(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* result);
void msFutureFail(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* err);
// 当前 G 挂起等 fut：入 waiters + RUNNING → WAITING（恢复后重执行 AWAIT）
void msFuturePark(MsVM* vm, MsObjFuture* fut);
// 取消（08 §7）：PENDING 的 go-Future → 目标 G 在其下一预算耗尽的检查点抛 CancelledError，返回 true；
// async Future / 已完成 → false；非 Future → 错误槽置 TypeError 并返回 false
bool msFutureCancel(MsVM* vm, const MsValue* v);

#endif  // INCLUDE_MS_SCHED_FUTURE_H_
