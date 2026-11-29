// Handle 注册表（T027，25 §4 前置）：C API 的稳定根槽——GC 扫描为 root，对象移动由 FORWARD 模式原地修正。
// handle 为稳定槽索引（非指针）；空位经栈复用；scope 栈与 ms.h 包装归 T033
#ifndef INCLUDE_MS_GC_HANDLES_H_
#define INCLUDE_MS_GC_HANDLES_H_

#include "gc/gc.h"

typedef int32_t MsGcHandle;  // 稳定槽索引；对已解除/越界句柄取值得 nil

MsGcHandle gcHandleRoot(MsVM* vm, MsValue v);          // 注册为 root（OOM 为设计上致命：MS_ARRAY_PUSH 断言）
MsValue gcHandleValue(MsVM* vm, MsGcHandle handle);    // 槽现值（对象移动后即新址）
void gcHandleUnroot(MsVM* vm, MsGcHandle handle);      // 解除：槽置 nil，索引入空位栈（重复解除属契约不可达）
int32_t gcHandleCount(const GcHeap* heap);             // 在用句柄数

#endif  // INCLUDE_MS_GC_HANDLES_H_
