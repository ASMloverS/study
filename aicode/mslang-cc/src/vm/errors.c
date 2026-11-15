// 异常系统实现（T023）：实例形态（07 §4）+ GC root 标记 + raise/unwind/defer 占位（Task 3/7 实装）
#include "vm/errors.h"

#include "gc/gc.h"
#include "obj/obj_class.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/shape.h"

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

// ---- 实例形态（T023，07 §4） ----

// msg 字段读取：未声明/未置归一 nil；intern 失败 false（OOM——形态链 NULL 收口，调用方翻译）
static bool excMsgValue(MsVM* vm, const MsObjInstance* inst, MsValue* out) {
  *out = msValueNil();
  MsObjString* mn = msInternBytes(vm, "msg", 3);  // 永久代：命中纯哈希无分配
  if (mn == NULL) {
    return false;
  }
  (void)msShapeFieldGet(inst, mn, out);  // 未命中保持 nil
  return true;
}

// str 形态 "TypeName: msg"：part 先落栈 root（msg 形态构建是分配窗口）；末段 concat 源字节
// 先拷后分配（obj_string.c 契约）——mf 作 C 局部即安全；msg 形态按 depth+1 计入深度预算
// （msg 链超限截断归 instanceStrForm 入口闸，此处纯传递）
MsObjString* msExcStrForm(MsVM* vm, const MsObjInstance* inst, int32_t depth) {
  MsObjString* part = msObjStringConcat(vm, inst->klass->name, ": ", 2);  // name 经 inst 可达
  if (part == NULL || !msVmPush(vm, msValueObj(&part->head))) {
    return NULL;  // OOM；或 push 置 StackOverflow 槽——错误路径不恢复 stackTop（D10 纪律）
  }
  MsValue msg;
  MsObjString* mf =
      excMsgValue(vm, inst, &msg) ? msValueStrFormDepth(vm, &msg, depth + 1) : NULL;  // msg 经 inst 可达
  MsObjString* r = mf != NULL ? msObjStringConcat(vm, part, mf->bytes, (int32_t)mf->byteLen) : NULL;
  vm->stackTop--;  // 弹 part root
  return r;
}

// repr 形态 "TypeName(msgRepr)"：root/深度纪律同 msExcStrForm（msg 走 repr 形态：string 带引号转义）
MsObjString* msExcReprForm(MsVM* vm, const MsObjInstance* inst, int32_t depth) {
  MsObjString* part = msObjStringConcat(vm, inst->klass->name, "(", 1);  // name 经 inst 可达
  if (part == NULL || !msVmPush(vm, msValueObj(&part->head))) {
    return NULL;
  }
  MsValue msg;
  MsObjString* mf =
      excMsgValue(vm, inst, &msg) ? msValueReprFormDepth(vm, &msg, depth + 1) : NULL;
  MsObjString* mid = mf != NULL ? msObjStringConcat(vm, part, mf->bytes, (int32_t)mf->byteLen) : NULL;
  vm->stackTop--;  // 弹 part root
  return mid != NULL ? msObjStringConcat(vm, mid, ")", 1) : NULL;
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
