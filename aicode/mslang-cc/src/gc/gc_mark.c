// 并发标记 major（T027）：GC 锁与并发基础设施；三色置色/STW/assist（Task 4）与 GC 线程（Task 5）随后落入。
// 互斥模型（spec §3）：GC 线程每步持锁，单对象扫描中途不释放；mutator 的屏障写、结构性变更、minor、STW 持锁
#include "gc/gc_mark.h"

#include <stdlib.h>

#include "common/common.h"

void gcLock(MsVM* vm) {
  MS_ASSERT(vm->heap->conc != NULL);
  platMutexLock(&vm->heap->conc->lock);
}

void gcUnlock(MsVM* vm) {
  MS_ASSERT(vm->heap->conc != NULL);
  platMutexUnlock(&vm->heap->conc->lock);
}

bool gcLockIfActive(MsVM* vm) {
  if (vm->heap->conc == NULL) {
    return false;
  }
  gcLock(vm);
  return true;
}

void gcUnlockIfActive(MsVM* vm, bool locked) {
  if (locked) {
    gcUnlock(vm);
  }
}

void gcConcurrentEnsure(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->conc != NULL) {
    return;
  }
  GcConcurrent* c = calloc(1, sizeof(GcConcurrent));
  MS_ASSERT(c != NULL);
  platMutexInit(&c->lock);
  platCondInit(&c->wake);
  heap->conc = c;
}

void gcConcurrentFree(GcHeap* heap) {  // gcHeapFree 首步：先停线程再释放堆
  GcConcurrent* c = heap->conc;
  if (c == NULL) {
    return;
  }
  if (c->thread != NULL) {
    platMutexLock(&c->lock);
    c->exit = true;
    platCondSignal(&c->wake);
    platMutexUnlock(&c->lock);
    platThreadJoin(c->thread);
    platThreadDestroy(c->thread);
    c->thread = NULL;
  }
  platCondDestroy(&c->wake);
  platMutexDestroy(&c->lock);
  free(c->gray);
  free(c->visit);
  free(c);
  heap->conc = NULL;
}
