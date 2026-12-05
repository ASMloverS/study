// 异常系统公共面（T023，07 §2/§3、21 §3.7）：类树注册、raise/unwind、defer 执行
#ifndef INCLUDE_MS_VM_ERRORS_H_
#define INCLUDE_MS_VM_ERRORS_H_

#include <stdbool.h>

#include "vm/vm.h"

struct MsObjInstance;  // obj/obj_class.h 实例；按指针避免头环（trace 挂字段面，Task 3）

// 异常 trace 帧数上限（T028 移除帧深上限；逐帧建串成本随帧数线性；省略条目保序——最内在前）：仅记最内 2048 帧
// （即原帧深上限：T028 前可能的每个栈仍得到逐帧完整的 trace），其余帧以单条 "… (+N frames)" 省略条目收尾
#define MS_EXC_TRACE_MAX_FRAMES 2048

// 内置异常类序（07 §2 全树 + AssertionError；索引即 vm->excClasses 下标）
typedef enum {
  MS_EXC_ERROR = 0,
  MS_EXC_VALUE_ERROR,
  MS_EXC_TYPE_ERROR,
  MS_EXC_KEY_ERROR,
  MS_EXC_INDEX_ERROR,
  MS_EXC_ARITH,
  MS_EXC_ZERO_DIV,
  MS_EXC_OVERFLOW,
  MS_EXC_ARGUMENT,
  MS_EXC_ATTRIBUTE,
  MS_EXC_RUNTIME,
  MS_EXC_STACK_OVERFLOW,
  MS_EXC_ITERATOR,
  MS_EXC_IMPORT,
  MS_EXC_IO,
  MS_EXC_FILE_NOT_FOUND,
  MS_EXC_CHANNEL,
  MS_EXC_CANCELLED,
  MS_EXC_ASSERT,
  MS_EXC__COUNT,
} MsExcKind;

// vm.h excClasses 定长与枚举计数互钉（sizeof 实测 MsVM 字段——改任一侧即编译期炸出）
_Static_assert(sizeof(((MsVM*)0)->excClasses) / sizeof(MsObjClass*) == MS_EXC__COUNT,
               "excClasses capacity must track MsExcKind");

// try 记录（vm->tryStack 元素；纯整数无 GC 值——GC 无需标记；挂起暂存偏移形态见 obj_coroutine.h
// MsTryPark——字段须逐域同步）
typedef struct MsTryRecord {
  int32_t frameBase;      // 所属帧 base（帧边界归属判定）
  int32_t catchEntry;     // catch 链入口偏移（0 = 无）
  int32_t finallyEntry;   // finally 体入口偏移（0 = 无；指向 L_fin_body——POP_TRY 之后）
  int32_t savedStackTop;  // PUSH_TRY 时操作数栈顶（unwind 截断基线）
  int32_t stateSlot;      // finally 状态槽（帧基偏移；无 finally 无效）
  bool inCatch;           // 已进入 catch 相位（此间再抛 → 直入 finally，防自捕获循环）
} MsTryRecord;

bool msExceptionsEnsure(MsVM* vm);  // 惰性构建 19 类（幂等：excClasses[0] 非空即真）；OOM false（errMsg + hasError 置）
// 类名 → 内置类（惰性 ensure；未命中 NULL 不置错误）
MsObjClass* msExcClassByName(MsVM* vm, const char* name, int32_t len);
// MRO 含内置 Error（异常类判定；klass/mro NULL 安全；未 ensure 恒 false）
bool msExcIsExceptionClass(const MsVM* vm, const MsObjClass* klass);

// 异常实例 str 形态（07 §4）："TypeName: msg"（msg 缺失/nil → "TypeName: nil"）
// 前置：inst 由调用方 root 且 klass/klass->name 非空（instanceStrForm 调用面已保证）；
// msg 形态按 depth+1 计入 MS_FORM_MAX_DEPTH 预算；NULL = OOM（不置槽，调用方翻译）或内部栈溢出（槽已置）
MsObjString* msExcStrForm(MsVM* vm, const struct MsObjInstance* inst, int32_t depth);
// 异常实例 repr 形态（07 §4）："TypeName(msgRepr)"（msg repr 形态；缺失/nil → nil）；契约同上
MsObjString* msExcReprForm(MsVM* vm, const struct MsObjInstance* inst, int32_t depth);

// 实例 trace 字段已存在则 true（首抛挂 trace、重抛保留）；vm 取 intern 名（永久代命中零分配）
bool msExcHasTrace(MsVM* vm, const struct MsObjInstance* inst);
// THROW 点展开 frames 建 list[string] "file:line:fn" 挂实例 trace 字段；OOM false（Task 3 实装）
bool msExcAttachTrace(MsVM* vm, struct MsObjInstance* inst);

// raise：置 curExc=root + 挂 trace（首抛）+ errMsg 兼容同步 + hasError（Task 3 实装）
void msVmRaise(MsVM* vm, const MsValue* excValue);
// 错误槽收口：errMsg 按 "TypeName: msg" 前缀解析分类 → 实例化 → msVmRaise（Task 3 实装）
void msVmRaiseFromSlot(MsVM* vm, int32_t errLine);
// unwind 主循环（Task 3 实装）
void msVmUnwind(MsVM* vm, int32_t entry, bool* resumed, int32_t* outIp, int32_t* outStackTop);
// 帧出口 defer 执行（Task 7 实装）：LIFO 尽力逐记录调用；true = 全过；false + outLastErr = 最后失败值
bool msRunFrameDefers(MsVM* vm, int32_t frameIdx, MsValue* outLastErr);
// gc.c markRoots 接入：excClasses 缓存 + curExc + 各帧 defers 表
void msErrorsMarkRoots(MsVM* vm);

#endif  // INCLUDE_MS_VM_ERRORS_H_
