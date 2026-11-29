// Handle 注册表实现（T027）
#include "gc/handles.h"

MsGcHandle gcHandleRoot(MsVM* vm, MsValue v) {
  GcHeap* heap = vm->heap;
  if (heap->handleFreeCount > 0) {  // 空位复用：索引稳定
    int32_t idx = heap->handleFree[--heap->handleFreeCount];
    heap->handles[idx] = v;
    return idx;
  }
  MS_ARRAY_PUSH(heap->handles, heap->handleCount, heap->handleCap, v);
  return heap->handleCount - 1;
}

MsValue gcHandleValue(MsVM* vm, MsGcHandle handle) {
  if (handle < 0 || handle >= vm->heap->handleCount) {
    return msValueNil();
  }
  return vm->heap->handles[handle];
}

void gcHandleUnroot(MsVM* vm, MsGcHandle handle) {
  GcHeap* heap = vm->heap;
  if (handle < 0 || handle >= heap->handleCount) {
    return;
  }
#ifndef NDEBUG
  for (int32_t i = 0; i < heap->handleFreeCount; i++) {
    MS_ASSERT(heap->handleFree[i] != handle);  // 重复解除会使同一索引被两次复用（契约不可达）
  }
#endif
  heap->handles[handle] = msValueNil();
  MS_ARRAY_PUSH(heap->handleFree, heap->handleFreeCount, heap->handleFreeCap, handle);
}

int32_t gcHandleCount(const GcHeap* heap) {
  return heap->handleCount - heap->handleFreeCount;
}
