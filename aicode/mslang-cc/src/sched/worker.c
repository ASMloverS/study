// worker 循环（T028）：执行 G / 取 G / park / 线程池启停 / 主线程入口（spec §3）
#include "sched/sched.h"

#include <stdio.h>

#include "vm/call.h"

// 执行一个 G 至结束：C 入口直调；字节码 G 换入 → msVmRunFrames → 换出。T028 无 yield → 终态恒 DEAD
// （T029：RUNNABLE 让出时改为重入队）。主 G 自 init 活于 VM：不换入换出（宿主 run 后仍用 VM 栈）
void msWorkerRun(MsM* m, MsG* g) {
  MsVM* vm = m->sched->vm;
  msGSetState(m->sched, g, MS_G_RUNNING);
  m->current = g;
  g->owner = m;
  if (g->fn != NULL) {
    g->fn(g);
  } else {
    const bool live = vm->g == g;
    if (!live) {
      msGEnter(vm, g);
    }
    msVmRunFrames(vm);
    if (!live) {
      msGLeave(vm);
    }
  }
  m->current = NULL;
  msGSetState(m->sched, g, MS_G_DEAD);
  MsSched* s = m->sched;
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

// 主线程入口（worker 0）：start → 主 G 直接运行（不入 runq：其它 worker 无从窃取）→ 退出策略循环 → stop。
// 退出策略（24 §4）：主 G DEAD 且 backgroundWaitMs <= 0 → 立即退出；否则等后台 G 跑完 / 死锁 / stop
// （T028 无后台 G 可产生：循环仅结构就位）。主 G 活于 VM 不换出——宿主 run 后仍用 VM 栈（traceback 形态）
void msSchedMain(MsVM* vm) {
  MsSched* s = vm->sched;
  MsM* m = &s->workers[0];
  msSchedStart(s);
  msWorkerRun(m, s->mainG);
  int32_t seen = 0;  // 已观测的 completedCount：msSchedWaitChange 据此判定有无新完成的 G
  while (!msSchedStopping(s)) {
    if (s->mainG->state == MS_G_DEAD && (s->backgroundWaitMs <= 0 || !msSchedHasRunnable(s))) {
      break;
    }
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      if (msSchedDeadlocked(s)) {  // 08 §9：退出码 2 由 ms.c 按 sched->deadlock 路由（Task 5 接线）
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
}
