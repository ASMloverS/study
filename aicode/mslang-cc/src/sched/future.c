// Future 对象实现（T029）：完成 / 挂起 / 取消 + GC mark / free
#include "sched/future.h"

#include <stdio.h>
#include <stdlib.h>

#include "gc/gc.h"
#include "vm/errors.h"

static void futureMark(MsVM* vm, MsObj* obj) {  // D6 纪律：children 标记经注册表分派
  MsObjFuture* f = (MsObjFuture*)obj;
  gcMarkSlot(vm, &f->result);
  gcMarkSlot(vm, &f->err);
}

static void futureFree(MsObj* obj) {  // 未完成即被回收的 Future：waiters 数组随对象释放
  free(((MsObjFuture*)obj)->waiters);
  ((MsObjFuture*)obj)->waiters = NULL;
}

void msFutureInit(void) {
  gcSetMarkFn(MS_OBJ_FUTURE, futureMark);
  gcSetFreeFn(MS_OBJ_FUTURE, futureFree);
}

MsObjFuture* msFutureNew(MsVM* vm, MsFutureKind kind) {
  MsObjFuture* fut = (MsObjFuture*)msObjAlloc(vm, MS_OBJ_FUTURE, sizeof(MsObjFuture));
  if (fut == NULL) {
    return NULL;
  }
  fut->state = (ms_u8)MS_FUT_PENDING;
  fut->kind = (ms_u8)kind;
  fut->result = msValueNil();
  fut->err = msValueNil();
  fut->g = NULL;
  fut->waiters = NULL;
  fut->waiterCount = fut->waiterCap = 0;
  return fut;
}

bool msIsFuture(const MsValue* v) { return v->kind == MS_VAL_OBJ && v->as.obj->type == MS_OBJ_FUTURE; }

static void futureSettle(MsVM* vm, MsM* m, MsObjFuture* fut, MsFutureState state, const MsValue* value) {
  MS_ASSERT(fut->state == MS_FUT_PENDING);  // 完成方唯一：目标 G 死亡时所在的 worker
  // 唤醒不变式（T031 接入 .then / 回调链前必读）：本函数不 signal——settle 只发生在目标 G 的死亡路径，msWorkerRun 随后
  // completedCount++ 并 broadcast；若将来引入非死亡的 settle 路径，必须自带唤醒
  msWriteBarrier(vm, &fut->head, state == MS_FUT_DONE ? &fut->result : &fut->err, *value);
  fut->state = (ms_u8)state;
  for (int32_t i = 0; i < fut->waiterCount; i++) {  // 完成方逐一唤醒（24 §7）
    msGSetState(m->sched, fut->waiters[i], MS_G_RUNNABLE);
    msSchedRunqPush(m, fut->waiters[i]);
  }
  free(fut->waiters);
  fut->waiters = NULL;
  fut->waiterCount = fut->waiterCap = 0;
}

void msFutureComplete(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* result) {
  futureSettle(vm, m, fut, MS_FUT_DONE, result);
}

void msFutureFail(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* err) {
  futureSettle(vm, m, fut, MS_FUT_FAILED, err);
}

void msFuturePark(MsVM* vm, MsObjFuture* fut) {
  MS_ASSERT(fut->state == MS_FUT_PENDING);
  MS_ARRAY_PUSH(fut->waiters, fut->waiterCount, fut->waiterCap, vm->g);
  msGSetState(vm->sched, vm->g, MS_G_WAITING);
}

bool msFutureCancel(MsVM* vm, const MsValue* v) {
  if (!msIsFuture(v)) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: cancel() expects a Future, got %s", msValueTypeName(v));
    msVmRaiseFromSlot(vm, -1);  // native 无行号语境：调用方有指令偏移者自行覆写
    return false;
  }
  MsObjFuture* fut = (MsObjFuture*)v->as.obj;
  if (fut->state != MS_FUT_PENDING || fut->kind != MS_FUT_KIND_GO) {
    return false;  // async Future 取消无效（08 §7）；已完成的 Future 无可取消
  }
  MS_ASSERT(fut->g != NULL);  // PENDING ∧ GO ⇒ 目标 G 已发布（msVmSpawn 在 Future 面世前赋值）
  platAtomicStore(&fut->g->cancel, 1, memory_order_relaxed);  // 投递点：目标 G 下一预算耗尽的 CHECK_SAFEPOINT
  return true;
}
