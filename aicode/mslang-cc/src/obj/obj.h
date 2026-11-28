// 对象头与全堆分配器（T012，22 §2/§9）：类型枚举全集 + 头部 + 链表分配；类型行为由 T013+ 各容器任务补
#ifndef INCLUDE_MS_OBJ_OBJ_H_
#define INCLUDE_MS_OBJ_OBJ_H_

#include <stddef.h>

#include "common/common.h"
#include "vm/vm.h"

// 对象类型全集（22 §2 表）；T012 均为 NULL 实现（仅分配挂链，行为归各容器任务）
typedef enum MsObjType {
  MS_OBJ_STRING,
  MS_OBJ_BIGINT,
  MS_OBJ_FUNCTION,
  MS_OBJ_NATIVE,
  MS_OBJ_CLOSURE,
  MS_OBJ_UPVALUE,
  MS_OBJ_CLASS,
  MS_OBJ_INSTANCE,
  MS_OBJ_SHAPE,     // T022：Shape 隐藏类（转移链节点，22 §6）
  MS_OBJ_BOUND_METHOD,
  MS_OBJ_LIST,
  MS_OBJ_MAP,
  MS_OBJ_SET,
  MS_OBJ_TUPLE,
  MS_OBJ_MODULE,
  MS_OBJ_COROUTINE,
  MS_OBJ_CHANNEL,
  MS_OBJ_FUTURE,
  MS_OBJ_ITERATOR,
  MS_OBJ_WEAKREF,
  MS_OBJ_COUNT,
} MsObjType;

#define MS_OBJ_MARK ((ms_u8)(1u << 0))       // 标记清除黑位
// 永久代（intern/常量池雏形）：跳过回收；仅保对象自身——持有子引用的永久对象必须同时为 root（T013 intern 表），
// 否则 children 可能被回收。T026：永生语义实际按居所门控（perm 块链恒生；old 链上带位对象随可达性回收
//（标记-清扫，非移动），见 gc_young.c 保身注记）
#define MS_OBJ_PERMANENT ((ms_u8)(1u << 1))
#define MS_OBJ_AGE0 ((ms_u8)(1u << 2))          // 年龄位 0（T026，22 §2：存活 2 次晋升 old）
#define MS_OBJ_AGE1 ((ms_u8)(1u << 3))          // 年龄位 1
#define MS_OBJ_FORWARDED ((ms_u8)(1u << 4))     // from-space 副本已转发（next 字段复用为目标地址）
#define MS_OBJ_FREE ((ms_u8)(1u << 5))       // old 块 free-list 空闲节点（T027，spec §7）：头即节点，size 为段长、next 为后继
#define MS_OBJ_VISIT ((ms_u8)(1u << 6))       // 校验访问位（gcDebugValidateMarks；仅测试模式置位）
#define MS_OBJ_AGE(x) ((ms_u8)(((x) & 3) << 2))
#define MS_OBJ_AGE_OF(f) ((int)(((f) >> 2) & 3))

typedef struct MsObj {
  ms_u8 type;   // MsObjType
  ms_u8 flags;  // MS_OBJ_* 位集
  struct MsObj* next;  // FORWARDED 置位后复用为转发目标地址（收集期外无链表语义，T026）
  size_t size;  // 本对象 16 对齐占位字节数（含头；半空间/块按 size 步进枚举，T026 walk 协议）
} MsObj;

// 分配整体 size 字节（含 MsObj 头；调用方传 sizeof(具体对象类型)）；OOM 置错误槽时返回 NULL
MsObj* msObjAlloc(MsVM* vm, MsObjType type, size_t size);
// perm 路由（T026，23-gc §1）：永久块 bump + MS_OBJ_PERMANENT（Shape/Class/Module/intern 串；
// 永不移动永不回收——IC 键/ConstEntry.strObj/fn->owner 等裸指针稳定性依赖此）
MsObj* msObjAllocPerm(MsVM* vm, MsObjType type, size_t size);

// 原生方法对象（T013，D5）：实例方法表条目的堆形态（GET_ATTR 物化用；CALL_METHOD 零分配直调不经此）
typedef struct MsObjNative {
  MsObj head;
  MsNativeFn fn;
  const char* name;  // 借用方法表静态串
  int32_t nameLen;
} MsObjNative;

// 绑定方法（T013 D5 / T020 泛化）：接收者 + 方法值（native 对象或函数/闭包）；
// OP_CALL bound 分派按 method 值类型选择 native 直调 / 脚本函数帧切换
typedef struct MsObjBoundMethod {
  MsObj head;
  MsValue receiver;
  MsValue method;  // MS_OBJ_NATIVE 或 FUNCTION/CLOSURE 对象值
} MsObjBoundMethod;

MsObjNative* msObjNativeNew(MsVM* vm, MsNativeFn fn, const char* name, int32_t nameLen);
MsObjBoundMethod* msObjBoundNew(MsVM* vm, MsValue receiver, MsValue method);

// 迭代器壳种类（T014/T017，22 §4）：共享 MS_OBJ_ITERATOR tag，首载荷 kind 判别；
// str/list 沿用各自壳结构，其余种类统一 MsObjIter（obj_iter.h）
typedef enum MsIterKind {
  MS_ITER_STR = 1,
  MS_ITER_LIST,
  MS_ITER_RANGE,     // 惰性 int 序列（cur/stop/step）
  MS_ITER_MAP,       // map 活插入序键游走（迭代中结构性修改 → IteratorError）
  MS_ITER_SET,       // set 内层 map 活插入序键游走（同 MAP）
  MS_ITER_TUPLE,     // tuple 下标游标
  MS_ITER_REVERSE,   // list/string/tuple 反向游标
  MS_ITER_ENUMERATE, // (i, v) 适配器
  MS_ITER_ZIP,       // 双源配对适配器（strict 见 flags）
  MS_ITER_MAPFN,     // it.map(f) 惰性映射
  MS_ITER_FILTER,    // it.filter(f) 惰性过滤
  MS_ITER_TAKE,      // it.take(n)
  MS_ITER_DROP,      // it.drop(n)
} MsIterKind;

// 迭代器对象公共前缀：kind 紧随 head（MsObjStrIter / MsObjListIter 均以本布局起头）
typedef struct MsObjIterShell {
  MsObj head;
  ms_u8 kind;
} MsObjIterShell;

#endif  // INCLUDE_MS_OBJ_OBJ_H_
