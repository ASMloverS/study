// 协程对象实现（T019）：分配/children 标记/独立数据释放
#include "obj/obj_coroutine.h"

#include <stdlib.h>

#include "gc/gc.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"

MsObjCoroutine* msObjCoroutineNew(MsVM* vm, const Chunk* chunk, MsObjClosure* closure) {
  MsObjCoroutine* co = (MsObjCoroutine*)msObjAlloc(vm, MS_OBJ_COROUTINE, sizeof(MsObjCoroutine));
  if (co == NULL) {
    return NULL;
  }
  co->chunk = chunk;
  co->closure = closure;
  co->stack = NULL;
  co->stackTop = co->stackCap = 0;
  co->ip = 0;
  co->state = MS_CORO_START;
  co->links = NULL;
  co->linkCount = co->linkCap = 0;
  co->parked = NULL;  // T023 Task 8：try 暂存/defer 接管面
  co->parkedCount = co->parkedCap = 0;
  co->defers = NULL;
  return co;
}

void msObjCoroutineMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjCoroutine* co = (MsObjCoroutine*)obj;
  if (co->closure != NULL) {
    gcMarkValue(vm, msValueObj(&co->closure->head));
  }
  gcMarkValueRange(vm, co->stack, co->stackTop);  // 挂起帧槽（T028 G 栈扫描复用同一面）
  for (int32_t i = 0; i < co->linkCount; i++) {
    gcMarkValue(vm, msValueObj(&co->links[i].upv->head));
  }
  if (co->defers != NULL) {  // 挂起期间接管的帧 defer 表（T023 Task 8；parked 纯整数免标）
    gcMarkValue(vm, msValueObj(&co->defers->head));
  }
}

void msObjCoroutineFreeData(MsObj* obj) {
  MsObjCoroutine* co = (MsObjCoroutine*)obj;
  free(co->stack);
  free(co->links);
  free(co->parked);  // defers 为堆对象归 GC sweep（协程不可达即整体回收）
}
