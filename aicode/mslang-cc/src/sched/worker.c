// worker 循环（T028）：执行 G / 取 G / park / 线程池启停 / 主线程入口（spec §3）。
// T029：字节码 G 持 vmLock 运行（单 mutator 时间片），一次运行以让出 / 结束收口
#include "sched/sched.h"

#include <stdio.h>
#include <stdlib.h>

#include "plat/plat_time.h"
#include "vm/call.h"

// 字节码 G 的一次运行（持 vmLock）；返回 true = G 已结束（入口帧弹出）。让出 → RUNNABLE 入全局 runq 尾
// （msSchedDefer：不唤醒——本 worker 的 findWork 紧随其后）
static bool runBytecodeG(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  MsVM* vm = s->vm;
  platMutexLock(&s->vmLock);  // T029 单 mutator：同一时刻至多一个 worker 执行字节码
  const ms_i64 t0 = platTimeMonotonicNs();
  msGEnter(vm, g);
  if (vm->frameCount > 0) {
    msVmRunFrames(vm);
  }
  const bool finished = vm->frameCount == 0 || vm->hasError;  // 直写槽错误（curExc 为 nil）不 unwind 而留帧：同样是结束
  if (!finished && g->state == MS_G_RUNNING) {
    msGSetState(s, g, MS_G_RUNNABLE);
    msSchedDefer(s, g);
    s->yieldCount++;
  }
  s->sliceNs += (ms_u64)(platTimeMonotonicNs() - t0);
  s->sliceCount++;
  msGLeave(vm);
  platMutexUnlock(&s->vmLock);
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

// 主 G 换回 VM（spec 裁决 4）：让出 / 在其他 worker 上结束的主 G 由本线程换回——宿主 run 后读错误槽 / stackCap 不变
static void restoreMainG(MsVM* vm) {
  MsSched* s = vm->sched;
  platMutexLock(&s->vmLock);
  if (vm->g != s->mainG) {
    msGEnter(vm, s->mainG);
  }
  platMutexUnlock(&s->vmLock);
}

// 主线程入口（worker 0）：start → 主 G 直接运行（首次不入 runq）→ 退出策略循环 → stop → 换回主 G。
// 退出策略（24 §4）：主 G DEAD 且（backgroundWaitMs ≤ 0 ∨ 无 RUNNABLE ∨ 已过收尾截止）→ 退出；
// T029：截止自主 G 结束起算，运行中的 G 在下一检查点让出（msSchedSafePoint 读 bgDeadline）
void msSchedMain(MsVM* vm) {
  MsSched* s = vm->sched;
  MsM* m = &s->workers[0];
  msSchedStart(s);
  msWorkerRun(m, s->mainG);
  int32_t seen = 0;  // 已观测的 completedCount：msSchedWaitChange 据此判定有无新完成的 G
  bool deadlineArmed = false;
  while (!msSchedStopping(s)) {
    if (mainGDead(s)) {
      if (s->backgroundWaitMs <= 0) {
        break;
      }
      if (!deadlineArmed) {
        platAtomicStore(&s->bgDeadline, platTimeMonotonicMs() + s->backgroundWaitMs, memory_order_release);
        deadlineArmed = true;
      }
      const ms_i64 deadline = platAtomicLoad(&s->bgDeadline, memory_order_acquire);
      if (!msSchedHasRunnable(s) || platTimeMonotonicMs() >= deadline) {
        break;
      }
    }
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      if (msSchedDeadlocked(s)) {  // 08 §9：退出码 2 由 ms.c 按 sched->deadlock 路由（T028 接线）
        restoreMainG(vm);  // 错误槽属于当前 G：先换回主 G 再报，否则被换回覆盖
        snprintf(vm->errMsg, sizeof(vm->errMsg), "DeadlockError: all goroutines are asleep");
        vm->errLine = -1;
        vm->hasError = true;
        s->deadlock = true;
        break;
      }
      // 不可改用 msSchedPark：其谓词忽略 G 完成——后台 G 结束后主循环将睡死，退出策略 / 死锁判定不再被评估
      seen = msSchedWaitChange(m, seen);
      continue;
    }
    msWorkerRun(m, g);
  }
  msSchedStop(s);
  restoreMainG(vm);
}
