// dunder 协议分派面（T021，06 §5/03 §6/02 §6-§7）：实例慢路径 + hash/eq/形态/迭代/调用协议公共入口
// 公开内部接口（非 ms.h；T034+ stdlib 原生类经本面复用协议语义）
#ifndef INCLUDE_MS_VM_DUNDER_H_
#define INCLUDE_MS_VM_DUNDER_H_

#include <stdbool.h>
#include <stddef.h>

#include "obj/obj_class.h"
#include "obj/obj_map.h"
#include "obj/obj_set.h"
#include "vm/vm.h"

// 三态：MISS=无该 dunder（调用方走自身兜底）/ OK=*out 已置 / ERR=错误槽已置（errMsg+hasError）
typedef enum { MS_DU_MISS = 0, MS_DU_OK, MS_DU_ERR } MsDuStatus;

// 算术/位运算符种类（03 §6 映射；vm.c BinArith 经 kBinArithToDu 显式映射）
typedef enum {
  MS_DU_OP_ADD,
  MS_DU_OP_SUB,
  MS_DU_OP_MUL,
  MS_DU_OP_DIV,
  MS_DU_OP_MOD,
  MS_DU_OP_POW,
  MS_DU_OP_BIT_AND,
  MS_DU_OP_BIT_OR,
  MS_DU_OP_BIT_XOR,
  MS_DU_OP_SHL,
  MS_DU_OP_SHR,
} MsDuOp;

// 有序比较种类（推导规则见 msDunderOrder）
typedef enum { MS_DU_CMP_LT = 0, MS_DU_CMP_LE, MS_DU_CMP_GT, MS_DU_CMP_GE } MsDuCmp;

// dunder 方法查找（MRO；isMethod=false 或非可调用视为未定义）；
// false=未定义（OOM 置槽亦 false——调用方经 vm->hasError 区分，后续路径必然复现）
bool msDunderFind(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                  MsValue* outMethod);

// 调用实例 dunder 方法（argv 不含接收者）；GC 纪律：inst 与 argv 先压栈 root 再 intern/调用（intern miss 分配窗口与调用窗口内均可达）
// argv 须引用调用方持有存储（C 局部/容器槽），不得别名 vm->stack 内部（扩容搬移悬垂）
MsDuStatus msDunderInvoke(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                          const MsValue* argv, int32_t argc, MsValue* out);

// 算术/位：左实例有 dunder → 调用；左非实例（含右实例场景）→ MISS 由调用方报 TypeError（无反射）
MsDuStatus msDunderBinary(MsVM* vm, MsDuOp op, const MsValue* a, const MsValue* b, MsValue* out);

// 一元：invert=false → __neg__；true → __invert__
MsDuStatus msDunderUnary(MsVM* vm, bool invert, const MsValue* a, MsValue* out);

// vm-ful 深相等（02 §6）：__eq__ 覆盖/容器递归；false 仅表错误（槽已置）
bool msDunderEqual(MsVM* vm, const MsValue* a, const MsValue* b, bool* out);

// 有序比较：显式 dunder 或文档推导式（a>b≡b<a 需右实例；a>=b≡!(a<b) 用左实例）；
// MISS=不可比较（调用方 TypeError）；ERR=dunder 内错误
MsDuStatus msDunderOrder(MsVM* vm, MsDuCmp k, const MsValue* a, const MsValue* b, bool* out);

// hash：实例须 __eq__+__hash__ 齐备（06 §7），调 __hash__ 数值归一；
// 返回 UNHASHABLE 时查 vm->hasError 区分用户错误（真）与不可哈希（假）
MsHashStatus msDunderHash(MsVM* vm, const MsValue* v, ms_u64* out);

// vm-ful map/set 面（探测含 __eq__/__hash__；快照失守自动重启）：
// 返回非 OK 时调用方先查 vm->hasError（用户错误传播），再按返回码翻译 TypeError/KeyError/OOM
MsMapOp msDunderMapGet(MsVM* vm, const MsObjMap* m, const MsValue* key, MsValue* outValue);
MsMapOp msDunderMapPut(MsVM* vm, MsObjMap* m, const MsValue* key, const MsValue* value);
MsMapOp msDunderMapRemove(MsVM* vm, MsObjMap* m, const MsValue* key, MsValue* outOld);
MsMapOp msDunderSetAdd(MsVM* vm, MsObjSet* st, const MsValue* v);
MsMapOp msDunderSetHas(MsVM* vm, const MsObjSet* st, const MsValue* v);
MsMapOp msDunderSetRemove(MsVM* vm, MsObjSet* st, const MsValue* v);

#endif  // INCLUDE_MS_VM_DUNDER_H_
