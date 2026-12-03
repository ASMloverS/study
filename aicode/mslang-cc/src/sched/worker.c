// worker 循环（T028）：执行 G / 取 G / park / 线程池启停 / 主线程入口（spec §3）
#include "sched/sched.h"

#include <stdio.h>

#include "vm/call.h"

// 执行一个 G 至结束：C 入口直调；字节码 G 换入 → msVmRunFrames → 换出。T028 无 yield → 终态恒 DEAD
//（T029：RUNNABLE 让出时改为重入队）。主 G 自 init 活于 VM：不换入换出（宿主 run 后仍用 VM 栈）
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
}
