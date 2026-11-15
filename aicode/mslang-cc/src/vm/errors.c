// 异常系统实现（T023）：GC root 标记 + raise/unwind/defer 占位（Task 3/7 实装）
#include "vm/errors.h"

#include "gc/gc.h"
#include "obj/obj_class.h"
#include "obj/obj_list.h"

// gc.c markRoots 尾接入：惰性构建中途亦安全（逐槽判空）；curExc 为 nil 时 gcMarkValue 自行跳过
void msErrorsMarkRoots(MsVM* vm) {
  for (int i = 0; i < MS_EXC__COUNT; i++) {
    if (vm->excClasses[i] != NULL) {
      gcMarkValue(vm, msValueObj(&vm->excClasses[i]->head));
    }
  }
  gcMarkValue(vm, vm->curExc);
  for (int32_t i = 0; i < vm->frameCount; i++) {  // 各帧 defer 调度表（NULL = 无）
    if (vm->frames[i].defers != NULL) {
      gcMarkValue(vm, msValueObj(&vm->frames[i].defers->head));
    }
  }
}

// ---- 以下占位（Task 3/7 实装；本任务仅保链接） ----

bool msExcHasTrace(const struct MsObjInstance* inst) {
  (void)inst;
  return false;
}

bool msExcAttachTrace(MsVM* vm, struct MsObjInstance* inst) {
  (void)vm;
  (void)inst;
  return false;
}

void msVmRaise(MsVM* vm, const MsValue* excValue) {
  (void)vm;
  (void)excValue;
}

void msVmRaiseFromSlot(MsVM* vm, int32_t errLine) {
  (void)vm;
  (void)errLine;
}

void msVmUnwind(MsVM* vm, int32_t entry, bool* resumed, int32_t* outIp, int32_t* outStackTop) {
  (void)vm;
  (void)entry;
  (void)outIp;
  (void)outStackTop;
  *resumed = false;
}

bool msRunFrameDefers(MsVM* vm, int32_t frameIdx, MsValue* outLastErr) {
  (void)vm;
  (void)frameIdx;
  (void)outLastErr;
  return true;
}
