// 调度器骨架实现（T028）：G/M 结构、生命周期、状态机、寄存器换入换出、runq/窃取、判定
#include "sched/sched.h"

#include <stdlib.h>
#include <string.h>

#include "plat/plat_time.h"
#include "gc/gc.h"
#include "obj/obj_func.h"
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

// ---- 本地 runq（owner 尾进头出 FIFO；窃取者持锁从头取半队）----
static int32_t runqLen(const MsRunq* q) { return q->tail - q->head; }

static bool runqPushLocked(MsRunq* q, MsG* g) {
  if (runqLen(q) >= q->cap) {
    return false;
  }
  q->items[q->tail % q->cap] = g;
  q->tail++;
  return true;
}

static MsG* runqPopLocked(MsRunq* q) {
  if (runqLen(q) == 0) {
    return NULL;
  }
  MsG* g = q->items[q->head % q->cap];
  q->head++;
  if (q->head >= q->cap) {  // 同步回绕：head/tail 保持 [0, 2cap)，int32 永不溢出
    q->head -= q->cap;
    q->tail -= q->cap;
  }
  return g;
}

static void globalPushLocked(MsSched* s, MsG* g);

void msSchedRunqPush(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  platMutexLock(&m->runq.lock);
  if (runqPushLocked(&m->runq, g)) {
    platMutexUnlock(&m->runq.lock);
    return;
  }
  MsG* spill[MS_RUNQ_CAP / 2];  // 满：旧半队（头侧）溢入全局 runq，再尾进新 G
  int32_t n = 0;
  for (; n < MS_RUNQ_CAP / 2; n++) {
    spill[n] = runqPopLocked(&m->runq);
  }
  (void)runqPushLocked(&m->runq, g);
  platMutexUnlock(&m->runq.lock);
  platMutexLock(&s->mu);
  for (int32_t i = 0; i < n; i++) {
    globalPushLocked(s, spill[i]);
  }
  if (s->sleepingCount > 0) {
    platCondSignal(&s->cond);
  }
  platMutexUnlock(&s->mu);
}

MsG* msSchedRunqPop(MsM* m) {
  platMutexLock(&m->runq.lock);
  MsG* g = runqPopLocked(&m->runq);
  platMutexUnlock(&m->runq.lock);
  return g;
}

int32_t msSchedRunqLen(MsM* m) {
  platMutexLock(&m->runq.lock);
  const int32_t n = runqLen(&m->runq);
  platMutexUnlock(&m->runq.lock);
  return n;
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
  platMutexInit(&s->vmLock);  // T029
  platAtomicInit(&s->stealCount, 0);
  platAtomicInit(&s->bgDeadline, -1);  // T029：< 0 = 收尾截止未起算
  platAtomicInit(&s->vmWaiting, 0);  // T029：无在途 G
  platAtomicInit(&s->vmLockEpoch, 0);  // T029：取锁代际
  s->backgroundWaitMs = msBackgroundWaitMs();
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
  msGLeave(vm);                           // 活寄存器写回当前 G
  for (MsG* g = s->allG; g != NULL;) {
    MsG* next = g->nextAll;
    free(g->ctx.stack);
    free(g->ctx.frames);
    free(g->ctx.tryStack);
    free(g->thunk);  // T029：未跑完的 go 入口 thunk（单块 calloc；chunk.code 自指体内，不可 chunkFree）
    free(g);
    g = next;
  }
  for (int32_t i = 0; i < s->workerCount; i++) {
    runqFree(&s->workers[i].runq);
  }
  free(s->workers);
  free(s->globalRunq);
  platCondDestroy(&s->cond);
  platMutexDestroy(&s->vmLock);  // T029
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
  platAtomicInit(&g->cancel, 0);  // T029
  g->ctx.errLine = -1;  // T029：换出态错误槽自创建即"无错误"基线（同 msVmInit）——首次换入得到的才是干净槽
  g->ctx.safepointBudget = MS_SAFEPOINT_BUDGET;  // T029：新 G 以满预算起步（同主 G）——首个判定点在约一个预算周期之后，
                                                 // 刚 spawn 即被取消的 G 其 CancelledError 落在函数体入 try 之后的循环检查点
  platMutexLock(&s->mu);
  g->id = s->nextGId++;
  g->nextAll = s->allG;
  s->allG = g;
  platMutexUnlock(&s->mu);
  return g;
}

void msGSetState(MsSched* s, MsG* g, MsGState st) {
  // 24 §2：DEAD 终态；RUNNABLE → RUNNING；RUNNING → yield/return/await/sleep；WAITING/SLEEPING → 事件就绪 / 取消 / 再等
  static const bool legal[5][5] = {
      // [from][to]，序同 MsGState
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
  // T029：错误槽 / C 层重入深度随 G 换入（MsVM 错误槽恒属于 vm->g）
  vm->hasError = c->hasError;
  memcpy(vm->errMsg, c->errMsg, sizeof(vm->errMsg));
  vm->errLine = c->errLine;
  vm->curExc = c->curExc;
  vm->callDepth = c->callDepth;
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
  // T029：错误槽 / C 层重入深度随 G 换出（parked G 的 curExc 由 msSchedMarkRoots 标记）
  c->hasError = vm->hasError;
  memcpy(c->errMsg, vm->errMsg, sizeof(vm->errMsg));
  c->errLine = vm->errLine;
  c->curExc = vm->curExc;
  c->callDepth = vm->callDepth;
  vm->hasError = false;
  vm->errMsg[0] = '\0';
  vm->errLine = -1;
  vm->curExc = msValueNil();
  vm->callDepth = 0;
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

int32_t msSchedStealCount(MsSched* s) { return (int32_t)platAtomicLoad(&s->stealCount, memory_order_relaxed); }

// ---- 全局 runq（简单 FIFO；mu 保护）----
static void globalPushLocked(MsSched* s, MsG* g) {
  if (s->globalTail == s->globalCap) {
    if (s->globalHead > 0) {  // 先压缩
      memmove(s->globalRunq, s->globalRunq + s->globalHead, sizeof(MsG*) * (size_t)(s->globalTail - s->globalHead));
      s->globalTail -= s->globalHead;
      s->globalHead = 0;
    } else {
      const int32_t newCap = s->globalCap == 0 ? 64 : s->globalCap * 2;
      MsG** p = realloc(s->globalRunq, sizeof(MsG*) * (size_t)newCap);
      MS_ASSERT(p != NULL);
      s->globalRunq = p;
      s->globalCap = newCap;
    }
  }
  s->globalRunq[s->globalTail++] = g;
}

void msSchedEnqueue(MsSched* s, MsG* g) {
  platMutexLock(&s->mu);
  globalPushLocked(s, g);
  if (s->sleepingCount > 0) {
    platCondSignal(&s->cond);
  }
  platMutexUnlock(&s->mu);
}

MsG* msSchedGlobalPop(MsSched* s) {
  platMutexLock(&s->mu);
  MsG* g = NULL;
  if (s->globalHead < s->globalTail) {
    g = s->globalRunq[s->globalHead++];
    if (s->globalHead == s->globalTail) {
      s->globalHead = s->globalTail = 0;
    }
  }
  platMutexUnlock(&s->mu);
  return g;
}

int32_t msSchedGlobalLen(MsSched* s) {
  platMutexLock(&s->mu);
  const int32_t n = s->globalTail - s->globalHead;
  platMutexUnlock(&s->mu);
  return n;
}

void msSchedDefer(MsSched* s, MsG* g) {  // 不唤醒：让出方自身的 findWork 立即取回（或被清醒的 worker 取走）
  platMutexLock(&s->mu);
  globalPushLocked(s, g);
  platMutexUnlock(&s->mu);
}

// ---- 窃取：随机起点轮询其他 M，首个非空受害者取 len/2（≥1）；返回偷得数 ----
static int32_t stealHalf(MsM* v, MsM* t) {
  MsG* got[MS_RUNQ_CAP / 2];
  platMutexLock(&v->runq.lock);
  const int32_t len = runqLen(&v->runq);
  const int32_t n = len > 1 ? len / 2 : len;
  for (int32_t i = 0; i < n; i++) {
    got[i] = runqPopLocked(&v->runq);
  }
  platMutexUnlock(&v->runq.lock);
  if (n == 0) {
    return 0;
  }
  platMutexLock(&t->runq.lock);
  int32_t pushed = 0;
  for (; pushed < n; pushed++) {
    if (!runqPushLocked(&t->runq, got[pushed])) {
      break;
    }
  }
  platMutexUnlock(&t->runq.lock);
  // 防御路径——thief 本地非空且已满，余量入全局。今日自 msSchedFindWork 不可达：窃取仅在本地 runq 空时发起，推入的
  // ≤ MS_RUNQ_CAP / 2 个 G 填不满本地 runq；仅直接调用 API 或将来跨 M 投递可达。无须唤醒（signal）：park 谓词基于
  // 状态（入队 G 皆 RUNNABLE），余量入全局不改变 RUNNABLE 集合
  if (pushed < n) {
    platMutexLock(&t->sched->mu);
    for (int32_t i = pushed; i < n; i++) {
      globalPushLocked(t->sched, got[i]);
    }
    platMutexUnlock(&t->sched->mu);
  }
  return n;
}

int32_t msSchedSteal(MsM* m) {
  MsSched* s = m->sched;
  const int32_t n = s->workerCount;
  if (n <= 1) {
    return 0;
  }
  m->rng ^= m->rng << 13;  // xorshift32
  m->rng ^= m->rng >> 17;
  m->rng ^= m->rng << 5;
  const int32_t start = (int32_t)(m->rng % (uint32_t)n);
  int32_t total = 0;
  for (int32_t i = 0; i < n && total == 0; i++) {
    MsM* v = &s->workers[(start + i) % n];
    if (v != m) {
      total = stealHalf(v, m);
    }
  }
  if (total > 0) {
    platAtomicAdd(&s->stealCount, 1, memory_order_relaxed);
  }
  return total;
}

// ---- 判定 / park / safepoint ----
static bool hasRunnableLocked(const MsSched* s) {
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    if (g->state == MS_G_RUNNABLE) {
      return true;
    }
  }
  return false;
}

bool msSchedHasRunnable(MsSched* s) {
  platMutexLock(&s->mu);
  const bool r = hasRunnableLocked(s);
  platMutexUnlock(&s->mu);
  return r;
}

void msSchedPark(MsM* m) {  // 24 §4 (4)：无活则条件变量休眠；谓词循环（存在虚假唤醒）
  MsSched* s = m->sched;
  platMutexLock(&s->mu);
  s->sleepingCount++;  // 先于谓词求值计数（宁可多算：只驱动入队者的 signal 决策）；判定与计数须同在 mu 内，否则丢唤醒
  while (!s->stop && !hasRunnableLocked(s)) {
    platCondWait(&s->cond, &s->mu);
  }
  s->sleepingCount--;
  platMutexUnlock(&s->mu);
}

// 主循环专用——休眠至 stop / 有 RUNNABLE / 有 G 完成（completedCount != seenCompleted）/（limitMs ≥ 0 时）超时；
// 返回当前 completedCount。限时变体供收尾截止使用：他 worker 上长跑或"截止让出 → 全局重入队 → 再取走"弹跳的 G
// 不发出任何状态变化信号（defer 不唤醒、只有 DEAD 才 broadcast），无限等待会错过截止
static int32_t waitChange(MsM* m, int32_t seenCompleted, int32_t limitMs) {
  MsSched* s = m->sched;
  const ms_i64 wakeAt = limitMs >= 0 ? platTimeMonotonicMs() + limitMs : -1;
  platMutexLock(&s->mu);
  while (!s->stop && !hasRunnableLocked(s) && s->completedCount == seenCompleted) {
    s->sleepingCount++;  // 仅环绕阻塞等待（与 msSchedPark 先计数的口径不同，各自正确）；判定 / 计数 / 等待勿移出 mu
    if (wakeAt >= 0) {
      const ms_i64 now = platTimeMonotonicMs();
      if (now >= wakeAt) {
        s->sleepingCount--;
        break;
      }
      platCondTimedWait(&s->cond, &s->mu, (uint32_t)(wakeAt - now));
    } else {
      platCondWait(&s->cond, &s->mu);
    }
    s->sleepingCount--;
  }
  const int32_t completed = s->completedCount;
  platMutexUnlock(&s->mu);
  return completed;
}

int32_t msSchedWaitChange(MsM* m, int32_t seenCompleted) { return waitChange(m, seenCompleted, -1); }

int32_t msSchedWaitChangeMs(MsM* m, int32_t seenCompleted, int32_t limitMs) {
  MS_ASSERT(limitMs >= 0);  // 负值会落入无限等待分支——契约错误在此显形而非挂死
  return waitChange(m, seenCompleted, limitMs);
}

// 让出判定（stop 与 RUNNABLE 同在 mu 内：一次加锁）
static bool yieldWantedLocked(const MsSched* s) {
  return s->stop || hasRunnableLocked(s);
}

// CHECK_SAFEPOINT 统一入口（预算耗尽时调用，spec §3.2）。调用方为持 vmLock 的 mutator
MsSafePoint msSchedSafePoint(MsVM* vm) {
  MsSched* s = vm->sched;
  MsG* g = vm->g;
  if (platAtomicLoad(&g->cancel, memory_order_relaxed) != 0) {  // 取消注入（08 §7）：标记取走即交付一次
    platAtomicStore(&g->cancel, 0, memory_order_relaxed);
    return MS_SP_CANCEL;
  }
  if (g->runDepth != 1) {
    return MS_SP_RUN;  // 嵌套执行层（原生回调 / 模块 init / 生成器恢复）的 C 栈无法安全回卷——不让出
  }
  if (s->backgroundWaitMs > 0) {  // 收尾截止已过：让出后由主循环收口（该 G 不再被取走）
    const ms_i64 deadline = platAtomicLoad(&s->bgDeadline, memory_order_acquire);
    if (deadline >= 0 && platTimeMonotonicMs() >= deadline) {
      return MS_SP_YIELD;
    }
  }
  if (platAtomicLoad(&s->vmWaiting, memory_order_acquire) > 0) {
    return MS_SP_YIELD;  // 在途 G（已置 RUNNING、正等 vmLock）不计入 RUNNABLE——不让出它就永远轮不到
  }
  platMutexLock(&s->mu);
  const bool yield = yieldWantedLocked(s);
  platMutexUnlock(&s->mu);
  return yield ? MS_SP_YIELD : MS_SP_RUN;  // 单 G 时零让出：既有语义不变
}

// 死锁判定（08 §9 框架）：无 RUNNABLE/RUNNING ∧ 至少一个 WAITING/SLEEPING ∧ eventsPending == 0。
// 全 DEAD / 无 G 非死锁；eventsPending = 定时器 / netpoller / bpool / 就绪 channel 待办（T028 恒 0）
static bool isDeadlockedLocked(const MsSched* s) {
  if (s->eventsPending > 0) {
    return false;
  }
  bool waiting = false;
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    if (g->state == MS_G_RUNNABLE || g->state == MS_G_RUNNING) {
      return false;
    }
    waiting = waiting || g->state == MS_G_WAITING || g->state == MS_G_SLEEPING;
  }
  return waiting;
}

bool msSchedDeadlocked(MsSched* s) {
  platMutexLock(&s->mu);
  const bool r = isDeadlockedLocked(s);
  platMutexUnlock(&s->mu);
  return r;
}

// gcMarkRoots 尾接（24 §8：parked G 的栈由调度器持有作 root）。活 G（vm->g）的栈已由 gcMarkRoots 既有循环扫描；
// 其余 G 扫 ctx：栈段（FORWARD 模式原地修正）+ 各帧 closure/defers（同 msErrorsMarkRoots）+ 开放 upvalue 链
// allG 无锁遍历：T029 单 mutator 时间片——字节码 G 的枚举（GC）与入链 msGNew（SPAWN）同在持 vmLock 的线程
void msSchedMarkRoots(MsVM* vm) {
  for (MsG* g = vm->sched->allG; g != NULL; g = g->nextAll) {
    gcMarkObjField(vm, &g->future);  // T029：go-Future 是 G 的 root（脚本弃置 Future 后子 G 仍须安全完成）
    if (g == vm->g) {
      continue;
    }
    MsGCtx* c = &g->ctx;
    gcMarkValueRange(vm, c->stack, c->stackTop);
    gcMarkSlot(vm, &c->curExc);  // T029：parked G 进行中的异常（nil 时 gcMarkSlot 自行跳过）
    for (int32_t i = 0; i < c->frameCount; i++) {
      gcMarkObjField(vm, &c->frames[i].closure);
      gcMarkObjField(vm, &c->frames[i].defers);
    }
    for (MsObjUpvalue** link = &c->openUpvalues; *link != NULL;) {
      gcMarkObjField(vm, link);
      link = &(*link)->next;
    }
  }
}

// goroutineStats 一行文本（24 §9；runtime 模块与 MS_VM_STATS 报表共用）
int32_t msSchedStatsLine(MsSched* s, char* buf, int32_t cap) {
  int32_t runq = msSchedGlobalLen(s);
  for (int32_t i = 0; i < s->workerCount; i++) {
    runq += msSchedRunqLen(&s->workers[i]);
  }
  const ms_u64 sliceUs = s->sliceCount > 0 ? s->sliceNs / s->sliceCount / 1000u : 0;
  return snprintf(buf, cap,
                  "sched: runnable=%d running=%d waiting=%d sleeping=%d dead=%d runq=%d steals=%d "
                  "spawned=%llu yields=%llu slice_us=%llu",
                  msSchedCountState(s, MS_G_RUNNABLE), msSchedCountState(s, MS_G_RUNNING),
                  msSchedCountState(s, MS_G_WAITING), msSchedCountState(s, MS_G_SLEEPING),
                  msSchedCountState(s, MS_G_DEAD), runq, msSchedStealCount(s), (unsigned long long)s->spawnCount,
                  (unsigned long long)s->yieldCount, (unsigned long long)sliceUs);
}

// env MS_BG_WAIT_MS（十进制 ms）：前导空白（strtol 自行跳过，须前置拦截）/ 尾随垃圾 / 非正 / 超一小时回落 0
int32_t msBackgroundWaitMs(void) {
  const char* env = getenv("MS_BG_WAIT_MS");
  if (env != NULL && env[0] > ' ') {
    char* end = NULL;
    const long v = strtol(env, &end, 10);
    if (end != env && *end == '\0' && v > 0 && v <= 3600000L) {
      return (int32_t)v;
    }
  }
  return 0;
}
