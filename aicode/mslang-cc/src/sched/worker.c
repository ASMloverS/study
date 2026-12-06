// worker 循环（T028）：执行 G / 取 G / park / 线程池启停 / 主线程入口（spec §3）。
// T029：字节码 G 持 vmLock 运行（单 mutator 时间片），一次运行以让出 / await 挂起 / 结束三态收口
#include "sched/sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_class.h"
#include "plat/plat_time.h"
#include "sched/future.h"
#include "vm/call.h"

// 后台 G（go 产生，带 Future）结束（仍换入、持 vmLock）：uncaught → traceback 即时打印 + Future FAILED（07 §3：仅终止本
// G，退出码不受影响）；否则 Future DONE（返回值留存 stack[0]：OP_RETURN 的入口帧分支）
static void finishBytecodeG(MsVM* vm, MsG* g) {
  if (g->future == NULL) {
    return;  // 主 G：uncaught 的物化与打印属宿主，不得在此改写其错误槽
  }
  if (vm->hasError) {
    if (msIsNil(&vm->curExc)) {  // 直写槽来源（SyntaxError / OOM 兜底等）：先物化为真实异常（同 msVmUnwind 的兜底）
      vm->hasError = false;
      msVmRaiseFromSlot(vm, vm->errLine);
    }
    if (msIsInstance(&vm->curExc)) {  // 钩子与缺省打印假定异常实例；物化失败（堆耗尽）时退错误文本
      if (vm->onUncaught != NULL) {
        vm->onUncaught(vm, vm->hostUd);
      } else {
        msVmPrintUncaught(vm, stderr);
      }
    } else {
      fprintf(stderr, "%s\n", vm->errMsg);
    }
    if (g->future != NULL) {
      msFutureFail(vm, g->owner, g->future, &vm->curExc);
    }
  } else if (g->future != NULL) {
    msFutureComplete(vm, g->owner, g->future, &vm->stack[0]);
  }
}

// 字节码 G 的一次运行（持 vmLock）；返回 true = G 已结束（入口帧弹出）。让出 → RUNNABLE 入全局 runq 尾
// （msSchedDefer：不唤醒——本 worker 的 findWork 紧随其后）
static bool runBytecodeG(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  MsVM* vm = s->vm;
  platAtomicAdd(&s->vmWaiting, 1, memory_order_acq_rel);  // 在途：令 vmLock 持有者在下一检查点让出
  platMutexLock(&s->vmLock);  // T029 单 mutator：同一时刻至多一个 worker 执行字节码
  platAtomicAdd(&s->vmWaiting, -1, memory_order_acq_rel);
  const ms_i64 epoch = platAtomicAdd(&s->vmLockEpoch, 1, memory_order_acq_rel) + 1;  // 本次取锁的代际
  const ms_i64 t0 = platTimeMonotonicNs();  // 时间片自取到锁起算（不含等待）
  msGEnter(vm, g);
  if (vm->frameCount > 0) {
    msVmRunFrames(vm);
  }
  const bool finished = vm->frameCount == 0 || vm->hasError;  // 直写槽错误（curExc 为 nil）不 unwind 而留帧：同样是结束
  if (finished) {
    finishBytecodeG(vm, g);
  } else if (g->state == MS_G_RUNNING) {  // MS_G_WAITING（await 挂起，已在 future->waiters）不入队
    msGSetState(s, g, MS_G_RUNNABLE);
    msSchedDefer(s, g);
    s->yieldCount++;
  }
  s->sliceNs += (ms_u64)(platTimeMonotonicNs() - t0);
  s->sliceCount++;
  if (finished && g != s->mainG && vm->openUpvalues != NULL) {
    msVmCloseUpvalues(
        vm, vm->stack);  // 直写槽错误不 unwind 而留帧：先闭合其全部开放 upvalue（值留 closed），才可回收栈缓冲
  }
  msGLeave(vm);
  if (finished && g != s->mainG) {
    // T029 即死即收（T028 遗留 (c)）：非主 G 的缓冲与 thunk 随结束释放；主 G 保留（宿主 run 后读 stackCap）
    free(g->ctx.stack);
    free(g->ctx.frames);
    free(g->ctx.tryStack);
    free(g->thunk);                      // 单块 calloc；chunk.code 自指体内
    memset(&g->ctx, 0, sizeof(g->ctx));  // DEAD G 仍留在 allG 被 root 枚举：指针置 NULL 的同时计数必须归零
    g->thunk = NULL;
    g->future = NULL;  // Future 存活性自此只由脚本引用决定
  }
  // 持锁期间读在途数：此刻计数者必在等待（取到锁者已自减）；释放后等取锁代际变化（= 已有他人取到锁）再去找活。
  // 有界退让（28 §7：禁自旋 > 1000 次）：超限按原行为继续，无死锁路径
  const ms_i64 waiters = platAtomicLoad(&s->vmWaiting, memory_order_acquire);
  platMutexUnlock(&s->vmLock);
  for (int32_t i = 0; waiters > 0 && i < 1000 && platAtomicLoad(&s->vmLockEpoch, memory_order_acquire) == epoch; i++) {
    platThreadYield();
  }
  return finished;
}

// 执行一个 G 至让出 / 结束：C 入口直调；字节码 G 换入 → msVmRunFrames → 换出。结束时终态 DEAD（T028 假 G 语义不变）
void msWorkerRun(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  msGSetState(s, g, MS_G_RUNNING);
  m->current = g;
  g->owner = m;
  bool finished = true;
  if (g->fn != NULL) {
    g->fn(g);
  } else {
    finished = runBytecodeG(m, g);
  }
  m->current = NULL;
  if (!finished) {
    return;
  }
  msGSetState(s, g, MS_G_DEAD);
  platMutexLock(&s->mu);
  s->completedCount++;
  // 有等待者才唤醒。必须 broadcast 而非 signal：cond 由空闲 worker（msSchedPark，谓词不含完成数）与主循环
  // （msSchedWaitChange）共用，单个 signal 可被先入睡的空闲 worker 吃掉——它无事可做重新 park，主循环却永远等不到
  if (s->sleepingCount > 0) {
    platCondBroadcast(&s->cond);
  }
  platMutexUnlock(&s->mu);
}

// 取 G 顺序（24 §4）：本地 runq → 全局 runq → 随机窃取 → [netpoller 非阻塞探询：桩，T032] → NULL
MsG* msSchedFindWork(MsM* m) {
  MsG* g = msSchedRunqPop(m);
  if (g != NULL) {
    return g;
  }
  g = msSchedGlobalPop(m->sched);
  if (g != NULL) {
    return g;
  }
  if (msSchedSteal(m) > 0) {
    return msSchedRunqPop(m);
  }
  return NULL;
}

void msWorkerLoop(MsM* m) {
  while (!msSchedStopping(m->sched)) {
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      msSchedPark(m);
      continue;
    }
    msWorkerRun(m, g);
  }
}

static void workerEntry(void* arg) { msWorkerLoop((MsM*)arg); }

void msSchedStart(MsSched* s) {
  MS_ASSERT(s->started == 0);  // 一个调度器只启动一次（T028：每 VM 一次 run）
  s->started = 1;              // worker 0 = 主线程恒在
  for (int32_t i = 1; i < s->workerCount; i++) {
    if (!platThreadCreate(&s->workers[i].thread, workerEntry, &s->workers[i])) {
      fprintf(stderr, "ms: scheduler: worker %d failed to start; running with %d worker(s)\n", i, i);
      break;
    }
    s->started = i + 1;
  }
}

void msSchedStop(MsSched* s) {
  platMutexLock(&s->mu);
  s->stop = true;
  platCondBroadcast(&s->cond);
  platMutexUnlock(&s->mu);
  for (int32_t i = 1; i < s->started; i++) {
    platThreadJoin(s->workers[i].thread);
    platThreadDestroy(s->workers[i].thread);
    s->workers[i].thread = NULL;
  }
}

// 主 G 是否已结束（state 可由任一 worker 写：经 mu 读，不裸读跨线程写的状态）
static bool mainGDead(MsSched* s) {
  platMutexLock(&s->mu);
  const bool dead = s->mainG->state == MS_G_DEAD;
  platMutexUnlock(&s->mu);
  return dead;
}

// 除主 G 外正在运行的 G 数（他 worker 上在途的时间片）: 退出策略据区分"已无可运行"与"有 G 正在别处跑"
static int32_t runningBackground(MsSched* s) {
  platMutexLock(&s->mu);
  int32_t n = 0;
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    n += g != s->mainG && g->state == MS_G_RUNNING ? 1 : 0;
  }
  platMutexUnlock(&s->mu);
  return n;
}

// 主 G 换回 VM（spec 裁决 4）：让出 / 在其他 worker 上结束的主 G 由本线程换回——宿主 run 后读错误槽 / stackCap 不变
static void restoreMainG(MsVM* vm) {
  MsSched* s = vm->sched;
  platMutexLock(&s->vmLock);
  if (vm->g != s->mainG) {
    msGEnter(vm, s->mainG);
  }
  platMutexUnlock(&s->vmLock);
}

// 死锁报错（08 §9；退出码 2 由 ms.c 按 sched->deadlock 路由）。错误槽属于当前 G: 持 vmLock 换回主 G 后在临界区内写——
// 不依赖"死锁成立 ⇒ 此刻无人持 vmLock"的论证
static void failDeadlock(MsVM* vm) {
  MsSched* s = vm->sched;
  platMutexLock(&s->vmLock);
  if (vm->g != s->mainG) {
    msGEnter(vm, s->mainG);
  }
  snprintf(vm->errMsg, sizeof(vm->errMsg), "DeadlockError: all goroutines are asleep");
  vm->errLine = -1;
  vm->hasError = true;
  s->deadlock = true;
  platMutexUnlock(&s->vmLock);
}

// 主线程入口（worker 0）：start → 主 G 直接运行（首次不入 runq）→ 退出策略循环 → stop → 换回主 G。
// 退出策略（24 §4）：主 G DEAD 且 backgroundWaitMs ≤ 0 → 立即退出；否则至多等到收尾截止——后台 G 全部结束
// （无可运行且无在途）则提前返回。等待带时限：在途 G 可能不发任何状态变化信号（见 sched.c waitChange 注释）
void msSchedMain(MsVM* vm) {
  MsSched* s = vm->sched;
  MsM* m = &s->workers[0];
  msSchedStart(s);
  msWorkerRun(m, s->mainG);
  int32_t seen = 0;  // 已观测的 completedCount：msSchedWaitChange 据此判定有无新完成的 G
  bool deadlineArmed = false;
  while (!msSchedStopping(s)) {
    int32_t waitMs = -1;  // 本轮取不到 G 时的等待上限；-1 = 无限（仅主 G 结束后的收尾窗口有限时）
    if (mainGDead(s)) {
      if (s->backgroundWaitMs <= 0) {
        break;
      }
      const ms_i64 now = platTimeMonotonicMs();
      if (!deadlineArmed) {
        platAtomicStore(&s->bgDeadline, now + s->backgroundWaitMs, memory_order_release);
        deadlineArmed = true;
      }
      const ms_i64 deadline = platAtomicLoad(&s->bgDeadline, memory_order_acquire);
      if (now >= deadline) {
        // 弃置仅对最外层执行层的 G 成立（spec 裁决 6）：嵌套层热循环不可抢占（msSchedSafePoint 直接放行）——它在别的
        // worker 上时 join 等到它返回，被主循环取到则在 msWorkerRun 内不返回；MS_BG_WAIT_MS 对其不构成上限
        break;  // 收尾截止已过：仍在跑的后台 G 弃置（其 worker 在下一检查点因 stop 让出，msSchedStop 的 join 收口）
      }
      if (!msSchedHasRunnable(s) && runningBackground(s) == 0) {
        break;  // 后台 G 全部结束（T028 语义：全员等待的后台 G 不等）
      }
      waitMs = (int32_t)(deadline - now);
    }
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      if (msSchedDeadlocked(s)) {
        failDeadlock(vm);
        break;
      }
      // 不可改用 msSchedPark：其谓词忽略 G 完成——后台 G 结束后主循环将睡死，退出策略 / 死锁判定不再被评估
      seen = waitMs >= 0 ? msSchedWaitChangeMs(m, seen, waitMs) : msSchedWaitChange(m, seen);
      continue;
    }
    msWorkerRun(m, g);
  }
  msSchedStop(s);
  restoreMainG(vm);
}
