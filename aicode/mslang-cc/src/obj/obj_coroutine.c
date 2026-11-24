// 协程对象实现（T019）：分配/children 标记/独立数据释放
#include "obj/obj_coroutine.h"

#include <stdlib.h>

#include "gc/gc.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"

MsObjCoroutine* msObjCoroutineNew(MsVM* vm, const Chunk* chunk, MsObjClosure* closure) {
  // T026 移动修正：closure（可 young）自栈 root——分配点可触发收集，窗口后经槽重取再挂接
  //（存旧址即协程闭包字段自诞生起失效）
  const bool rooted = closure != NULL;
  if (rooted && !msVmPush(vm, msValueObj(&closure->head))) {
    return NULL;  // StackOverflow 槽已置
  }
  MsObjCoroutine* co = (MsObjCoroutine*)msObjAlloc(vm, MS_OBJ_COROUTINE, sizeof(MsObjCoroutine));
  MsObjClosure* closureNow = rooted ? (MsObjClosure*)vm->stack[vm->stackTop - 1].as.obj : NULL;
  if (rooted) {
    vm->stackTop--;  // 弹 closure root（成败路径皆收口）
  }
  if (co == NULL) {
    return NULL;
  }
  co->chunk = chunk;
  co->closure = closureNow;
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
  gcMarkObjField(vm, &co->closure);
  for (int32_t i = 0; i < co->stackTop; i++) {  // 挂起帧槽（T028 G 栈扫描复用同一面）
    gcMarkSlot(vm, &co->stack[i]);
  }
  for (int32_t i = 0; i < co->linkCount; i++) {
    gcMarkObjField(vm, &co->links[i].upv);
  }
  gcMarkObjField(vm, &co->defers);  // 挂起期间接管的帧 defer 表（T023 Task 8；parked 纯整数免标）
}

void msObjCoroutineFreeData(MsObj* obj) {
  MsObjCoroutine* co = (MsObjCoroutine*)obj;
  free(co->stack);
  free(co->links);
  free(co->parked);  // defers 为堆对象归 GC sweep（协程不可达即整体回收）
}
