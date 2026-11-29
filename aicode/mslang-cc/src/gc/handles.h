// Handle 注册表（T027，25 §4 前置）：C API 的稳定根槽——GC 扫描为 root，对象移动由 FORWARD 模式原地修正。
// handle 为稳定槽索引（非指针）；空位经栈复用；scope 栈与 ms.h 包装归 T033
#ifndef INCLUDE_MS_GC_HANDLES_H_
#define INCLUDE_MS_GC_HANDLES_H_

#include "gc/gc.h"

// 稳定槽索引（非指针）。越界 handle 取值得 nil；已解除且槽未复用时为 nil——槽复用后旧 handle 读到新值
//（索引型无世代号，不检测陈旧）。C 局部契约：handle 是 C 局部引用跨 GC 点保活目标的手段
//（裸 MsObj*/MsValue 局部不是 root：目标可被回收或移动）
typedef int32_t MsGcHandle;

MsGcHandle gcHandleRoot(MsVM* vm, MsValue v);          // 注册为 root（OOM 为设计上致命：MS_ARRAY_PUSH 断言）
MsValue gcHandleValue(MsVM* vm, MsGcHandle handle);    // 槽现值（对象移动后即新址）
void gcHandleUnroot(MsVM* vm, MsGcHandle handle);      // 解除：槽置 nil，索引入空位栈（重复解除属契约不可达）
int32_t gcHandleCount(const GcHeap* heap);             // 在用句柄数

#endif  // INCLUDE_MS_GC_HANDLES_H_
