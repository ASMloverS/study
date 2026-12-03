// 调度器骨架实现（T028）：G/M 结构、生命周期、状态机、寄存器换入换出、runq/窃取、判定
#include "sched/sched.h"

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "sched/stack.h"

// ---- runq 基座 ----
static void runqInit(MsRunq* q, int32_t cap) {
  q->items = malloc(sizeof(MsG*) * (size_t)cap);
  MS_ASSERT(q->items != NULL);
  q->cap = cap;
  q->head = q->tail = 0;
  platMutexInit(&q->lock);
}

static void runqFree(MsRunq* q) {
  platMutexDestroy(&q->lock);
  free(q->items);
  q->items = NULL;
}

int32_t msSchedDefaultWorkers(void) {
  const char* env = getenv("MS_SCHED_WORKERS");
  if (env != NULL && env[0] > ' ') {  // 拒前导空白（strtol 族自行跳过，须前置拦截）；尾随垃圾由 *end 判定
    char* end = NULL;
    long v = strtol(env, &end, 10);
    if (end != env && *end == '\0' && v >= 1) {
      return v > MS_SCHED_MAX_WORKERS ? MS_SCHED_MAX_WORKERS : (int32_t)v;
    }
  }
  const int32_t cpu = platCpuCount();
  return cpu < MS_SCHED_DEFAULT_MAX ? cpu : MS_SCHED_DEFAULT_MAX;
}

void msSchedInit(MsVM* vm) {
  MsSched* s = calloc(1, sizeof(MsSched));
  MS_ASSERT(s != NULL);
  vm->sched = s;
  s->vm = vm;
  s->workerCount = msSchedDefaultWorkers();
  s->stackMaxBytes = msStackMaxBytes();
  platMutexInit(&s->mu);
  platCondInit(&s->cond);
  platAtomicInit(&s->stealCount, 0);
  s->workers = calloc((size_t)s->workerCount, sizeof(MsM));
  MS_ASSERT(s->workers != NULL);
  for (int32_t i = 0; i < s->workerCount; i++) {
    MsM* m = &s->workers[i];
    m->sched = s;
    m->idx = i;
    runqInit(&m->runq, MS_RUNQ_CAP);
    m->nursery = vm->heap->youngA;  // T028：全部 worker 共享堆的 young 半空间对（spec §6）
    m->rng = 0x9E3779B9u ^ (uint32_t)i * 2654435761u;
  }
  s->mainG = msGNew(s, NULL, NULL);
  MS_ASSERT(s->mainG != NULL);
  s->mainG->state = MS_G_RUNNING;  // 自 init 活于 VM（活寄存器在 MsVM 字段；不入 runq）
  vm->g = s->mainG;
}

void msSchedFree(MsVM* vm) {
  MsSched* s = vm->sched;
  if (s == NULL) {
    return;
  }
  MS_ASSERT(s->started == 0 || s->stop);  // 线程须已 join（msSchedMain / msSchedStop 收口）
  msGLeave(vm);  // 活寄存器写回当前 G
  for (MsG* g = s->allG; g != NULL;) {
    MsG* next = g->nextAll;
    free(g->ctx.stack);
    free(g->ctx.frames);
    free(g->ctx.tryStack);
    free(g);
    g = next;
  }
  for (int32_t i = 0; i < s->workerCount; i++) {
    runqFree(&s->workers[i].runq);
  }
  free(s->workers);
  free(s->globalRunq);
  platCondDestroy(&s->cond);
  platMutexDestroy(&s->mu);
  free(s);
  vm->sched = NULL;
  vm->g = NULL;
}

// ---- G 生命周期 / 状态 / 换入换出 / 观测 ----
MsG* msGNew(MsSched* s, MsGFn fn, void* arg) {
  MsG* g = calloc(1, sizeof(MsG));
  if (g == NULL) {
    return NULL;
  }
  g->state = MS_G_RUNNABLE;
  g->fn = fn;
  g->arg = arg;
  g->stackMaxBytes = s->stackMaxBytes;
  platMutexLock(&s->mu);
  g->id = s->nextGId++;
  g->nextAll = s->allG;
  s->allG = g;
  platMutexUnlock(&s->mu);
  return g;
}

void msGSetState(MsSched* s, MsG* g, MsGState st) {
  // 24 §2：DEAD 终态；RUNNABLE → RUNNING；RUNNING → yield/return/await/sleep；WAITING/SLEEPING → 事件就绪 / 取消 / 再等
  static const bool legal[5][5] = {  // [from][to]，序同 MsGState
      {true, false, false, false, false},  // DEAD
      {true, true, true, false, false},    // RUNNABLE
      {true, true, true, true, true},      // RUNNING
      {true, true, false, true, true},     // WAITING
      {true, true, false, true, true},     // SLEEPING
  };
  platMutexLock(&s->mu);
  MS_ASSERT(legal[g->state][st]);  // 合法性与写入同在 mu 内：check-then-write 原子
  g->state = st;
  platMutexUnlock(&s->mu);
}

int32_t msSchedCountState(MsSched* s, MsGState st) {
  int32_t n = 0;
  platMutexLock(&s->mu);
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    n += g->state == st ? 1 : 0;
  }
  platMutexUnlock(&s->mu);
  return n;
}

void msGEnter(MsVM* vm, MsG* g) {
  MS_ASSERT(g != NULL);
  if (vm->g == g) {
    return;
  }
  msGLeave(vm);
  MsGCtx* c = &g->ctx;
  vm->stack = c->stack;
  vm->stackTop = c->stackTop;
  vm->stackCap = c->stackCap;
  vm->frames = c->frames;
  vm->frameCount = c->frameCount;
  vm->frameCap = c->frameCap;
  vm->openUpvalues = c->openUpvalues;
  vm->tryStack = c->tryStack;
  vm->tryCount = c->tryCount;
  vm->tryCap = c->tryCap;
  vm->safepointBudget = c->safepointBudget;
  memset(c, 0, sizeof(*c));  // 所有权移出：RUNNING 期间 ctx 全零（不变式）
  vm->g = g;
}

void msGLeave(MsVM* vm) {
  MsG* g = vm->g;
  if (g == NULL) {
    return;
  }
  MsGCtx* c = &g->ctx;
  c->stack = vm->stack;
  c->stackTop = vm->stackTop;
  c->stackCap = vm->stackCap;
  c->frames = vm->frames;
  c->frameCount = vm->frameCount;
  c->frameCap = vm->frameCap;
  c->openUpvalues = vm->openUpvalues;
  c->tryStack = vm->tryStack;
  c->tryCount = vm->tryCount;
  c->tryCap = vm->tryCap;
  c->safepointBudget = vm->safepointBudget;
  vm->stack = NULL;
  vm->stackTop = vm->stackCap = 0;
  vm->frames = NULL;
  vm->frameCount = vm->frameCap = 0;
  vm->openUpvalues = NULL;
  vm->tryStack = NULL;
  vm->tryCount = vm->tryCap = 0;
  vm->safepointBudget = 0;
  vm->g = NULL;
}

bool msSchedStopping(MsSched* s) {
  platMutexLock(&s->mu);
  const bool stop = s->stop;
  platMutexUnlock(&s->mu);
  return stop;
}

int32_t msSchedSleepingCount(MsSched* s) {
  platMutexLock(&s->mu);
  const int32_t n = s->sleepingCount;
  platMutexUnlock(&s->mu);
  return n;
}

int32_t msSchedStealCount(MsSched* s) {
  return (int32_t)platAtomicLoad(&s->stealCount, memory_order_relaxed);
}
