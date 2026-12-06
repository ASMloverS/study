// VM 公共面（T011，20 §1/21 §6）：无堆值表示、值栈/帧/全局表、错误槽、trace
#ifndef INCLUDE_MS_VM_VM_H_
#define INCLUDE_MS_VM_VM_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "common/common.h"
#include "compiler/chunk.h"

typedef struct MsObj MsObj;           // 对象头（obj/obj.h，T012）
typedef struct MsObjString MsObjString;  // 字符串对象（obj/obj_string.h；StrForm 返回型，按指针避免头环）
typedef struct MsObjClosure MsObjClosure;  // 闭包对象（obj/obj_func.h，T018；帧持有按指针避免头环）
typedef struct MsObjUpvalue MsObjUpvalue;  // upvalue 对象（obj/obj_func.h，T018；开放链按指针避免头环）
typedef struct MsIcSlot MsIcSlot;     // IC 块槽（vm/ic.h，T022；帧缓存基址，按指针避免头环）
typedef struct MsObjClass MsObjClass;  // 类对象（obj/obj_class.h，T020；excClasses 缓存，按指针避免头环）
typedef struct MsTryRecord MsTryRecord;  // try 记录（vm/errors.h，T023；tryStack 元素，按指针避免头环）
typedef struct MsSched MsSched;          // 调度器（sched/sched.h，T028；按指针避免头环）
typedef struct MsG MsG;                  // G 执行上下文（sched/sched.h，T028；按指针避免头环）

// 值类别（22 §1 五 tag + T011 过渡 kind；过渡项归宿：STRING→T013 已完成、FUNCTION/NATIVE→T018）
typedef enum MsValueKind {
  MS_VAL_NIL,
  MS_VAL_BOOL,
  MS_VAL_I64,
  MS_VAL_F64,
  MS_VAL_OBJ,      // 堆对象指针（T012；string 即 MS_OBJ_STRING）
  MS_VAL_FUNCTION, // 过渡：函数 chunk 引用（MsObjFunction 归 T018）
  MS_VAL_NATIVE,   // 过渡：C 内置函数（MsObjNative 归 T018）
  MS_VAL_SLICE,    // 过渡：切片描述（BUILD_SLICE → GET_INDEX 栈上瞬态；T014/T015 复用）
} MsValueKind;

typedef struct MsVM MsVM;
typedef struct MsValue MsValue;
typedef MsValue (*MsNativeFn)(MsVM* vm, int32_t argc, const MsValue* args);

typedef struct MsValue {
  MsValueKind kind;
  union {
    bool b;
    ms_i64 i;
    double f;
    MsObj* obj;
    const Chunk* func;
    MsNativeFn native;
    struct {
      ms_i64 start, end, step;
      ms_u8 mask;  // bit0/1/2：start/end/step 显式给出
    } slice;
  } as;
} MsValue;

// 判型内联族（22 §1；28 §1 bool 谓词命名）
static inline bool msIsNil(const MsValue* v) { return v->kind == MS_VAL_NIL; }
static inline bool msIsBool(const MsValue* v) { return v->kind == MS_VAL_BOOL; }
static inline bool msIsI64(const MsValue* v) { return v->kind == MS_VAL_I64; }
static inline bool msIsF64(const MsValue* v) { return v->kind == MS_VAL_F64; }
static inline bool msIsObj(const MsValue* v) { return v->kind == MS_VAL_OBJ; }

// 调用帧（T018 函数帧执行：call.c 帧装配/切换；closure 供 LOAD/STORE_UPVAL 寻宿主）
typedef struct MsFrame {
  const Chunk* chunk;
  int32_t ip;
  int32_t base;  // 帧值栈基
  MsObjClosure* closure;  // 执行中闭包（LOAD/STORE_UPVAL 与 CLOSURE 间接捕获宿主；普通函数帧 NULL）
  MsIcSlot* ic;  // 帧 chunk 的 IC 块基址（创建时装配；NULL = 恒慢路径）
  struct MsObjList* defers;  // T023：帧 defer 调度表（vm/errors.h 管理；NULL = 无；生成器挂起随 try 记录迁入协程——Task 8）。
  // 记录 = [callee, a1..an, argc]（bound 展开 [fn, recv, a1..an, argc+1]，末位 argc 定界；recv 居实参首——call.c 契约）
} MsFrame;

struct GcHeap;  // gc/gc.h；msVmInit 创建、msVmFree 销毁
typedef struct MsInternTable MsInternTable;  // obj/obj_string.h；按指针持有避免 vm.h ↔ obj 头环
struct MsObjMap;  // obj/obj_map.h；全局表承载（T015），按指针避免头环

struct MsVM {
  MsValue* stack;
  int32_t stackTop, stackCap;
  MsFrame* frames;
  int32_t frameCount, frameCap;
  int32_t callDepth;  // C 层重入深度（msVmCallValue 脚本路径；上限防原生栈溢出）
  struct MsObjMap* globals;  // 全局表（T015 map 承载；键 = intern 名；msVmRun 首入分配，root 由 markRoots 标记）
  struct MsModuleRegistry* modules;  // T024：模块注册表（module/module.h；解析路径 → 模块；GC root）
  char* entryFile;  // T024：入口脚本绝对路径（msVmRun 首入登记；第 2 级解析根；msVmFree 释放）
  void* icReg;  // IC 注册表（ic.c；按指针避免头环）
  MsObjUpvalue* openUpvalues;  // 开放 upvalue 链（按栈槽地址降序；GC root；帧返回/CLOSE_UPVAL 闭合）
  struct GcHeap* heap;
  MsInternTable* intern;  // intern 表（T013；obj/obj_string.h 完整类型，按指针避免头环）
  FILE* out;    // print 输出（默认 stdout；单测重定向 tmpfile）
  FILE* trace;  // --trace 逐步日志（NULL 关闭；20 §6）
  MsObjClass* excClasses[19];  // T023：内置异常类缓存（= MS_EXC__COUNT，errors.h 静态断言互钉；惰性填充）
  MsValue curExc;              // T023：unwind 进行中异常（GC root；nil = 无）
  MsTryRecord* tryStack;       // T023：try 记录栈（纯整数无 GC 值；MS_ARRAY_PUSH 倍增）
  int32_t tryCount, tryCap;    // T023：try 栈顶/容量
  bool hasError;  // 运行时错误槽（28 §6：不 longjmp，主循环统一 unwind）
  char errMsg[240];
  int32_t errLine;
  int32_t safepointBudget;  // CHECK_SAFEPOINT 预算递减（抢占归 T029）
  MsSched* sched;           // T028：调度器（workers/runq/allG；msVmInit 创建、msVmFree 销毁）
  MsG* g;  // T028：当前 G——活寄存器即本结构 stack/frames/tryStack 等字段（msSchedMain 返回后恒非空 = 主 G）
  // T029：后台 G uncaught 回调——死亡时、该 G 仍换入（VM 错误槽即其错误态）调用；NULL = msVmPrintUncaught 打印到 stderr
  void (*onUncaught)(MsVM* vm, void* ud);
  void* hostUd;
#ifdef MS_VM_STATS
  struct {
    ms_u64 instrs;  // dispatch 指令计数
    ms_u64 icHit, icMiss, icMega;  // IC 探测（Task 3+ 接线）
    ms_u64 cacheHit, cacheMiss;    // T025：.msc 缓存命中/未命中（module.c 计数）
  } stats;
  bool statsEnabled;  // env MS_VM_STATS 非空：msVmFree 报表（编译期开关内的运行时打印门控）
#endif
};

// 契约：初始化后 MsVM 不得按值拷贝/移动——GC 线程（T027）与调度器（T028）持有其地址；释放须对同一地址调用 msVmFree
void msVmInit(MsVM* vm);
// 释放全部资源后 VM 处于零态（不再隐式重建堆）；复用须重新 msVmInit
void msVmFree(MsVM* vm);
// 执行模块 chunk 至 RETURN；错误置槽后由调用方打印 + 退出码 1（27 §10）
// T028：每 VM 恰一次——调度器随之启动一次（msSchedStart 断言 started == 0），主 G 终态 DEAD 后不可再跑
void msVmRun(MsVM* vm, const Chunk* chunk);

// T029：uncaught traceback 的 VM 层形态（首行错误文本 + Traceback + 各帧 `  at fn (file:line)`；彩色 / 源码行 ^
// 指示属宿主形态，tools/ms.c 经 vm->onUncaught 自备）。读取当前 G 的错误槽与 curExc 的 trace 字段
void msVmPrintUncaught(MsVM* vm, FILE* out);

// 值栈压入（GC root 面）：溢出置错误槽（StackOverflowError）返回 false，调用方按需检查；
// str_methods.c 等方法实现借 VM 栈 root 中间对象（D6 纪律），须在返回前弹净自压部分（pop 保持 VM 内部）
bool msVmPush(MsVM* vm, MsValue v);

// builtins.c：LOAD_GLOBAL 未命中用户全局时的内置回查（函数表 + __name__/__version__ 内置变量；
// 表命中零分配，变量首查 intern 一次后属永久代）
bool msBuiltinLookup(MsVM* vm, const char* name, int32_t len, MsValue* out);

// str_methods.c：string 实例方法表（T013，10 §2；机制 D5 供容器复用）
typedef struct MsMethodRef {
  MsNativeFn fn;
  const char* name;
  int32_t nameLen;
} MsMethodRef;
bool msStringMethodLookup(const char* name, int32_t len, MsMethodRef* out);  // 未命中 false
// list_methods.c：list 实例方法表（T014，10 §3；机制同 D5）
bool msListMethodLookup(const char* name, int32_t len, MsMethodRef* out);  // 未命中 false
// map/set/tuple 实例方法表（T015，10 §4）
bool msMapMethodLookup(const char* name, int32_t len, MsMethodRef* out);
bool msSetMethodLookup(const char* name, int32_t len, MsMethodRef* out);
bool msTupleMethodLookup(const char* name, int32_t len, MsMethodRef* out);
// num_methods.c：int/bigint 实例方法表（T016，10 §4）
bool msNumMethodLookup(const char* name, int32_t len, MsMethodRef* out);
// iter_methods.c：iterator 实例方法表（T017，10 §4）
bool msIterMethodLookup(const char* name, int32_t len, MsMethodRef* out);
// weakref_methods.c：WeakRef 实例方法表（T027，10 §1）
bool msWeakrefMethodLookup(const char* name, int32_t len, MsMethodRef* out);
// value.c：栈顶 n 个已 root 值 → list（BUILD_LIST 同款；split/map 共用面；错误路径不恢复 stackTop）
MsValue msVmCollectStackToList(MsVM* vm, int32_t n);
// value.c：原生函数调用公共面（list_methods/obj_iter/iter_methods/builtins 共用）：
// argv 值拷贝逐个压栈（调用窗口 GC root）后调用并弹净实参；错误槽已置返回 false
bool msVmCallNative(MsVM* vm, const MsValue* f, const MsValue* argv, int32_t argc, MsValue* out);

// ---- value.c：值操作助手 ----
MsValue msValueNil(void);
MsValue msValueBool(bool b);
MsValue msValueInt(ms_i64 v);
MsValue msValueFloat(double v);
MsValue msValueObj(MsObj* obj);
bool msValueIsTruthy(const MsValue* v);  // 仅 false/nil 为假（02 §2）
bool msValueEqual(const MsValue* a, const MsValue* b);  // == 语义（int/float 数值互比）
bool msValueEqualVm(MsVM* vm, const MsValue* a, const MsValue* b, bool* out);  // T021 vm-ful 深相等
bool msValueOrder(const MsValue* a, const MsValue* b, int32_t* outCmp);  // false = 不可比较
// 通用 '+' 语义（数值塔 + string/list 拼接；sum 等 Tier0 内置共用）；list+list 分支自带双压栈
// root（concat 先分配后拷源）；失败仅写 errMsg 不置 hasError（调用方翻译置位）
bool msValueAdd(MsVM* vm, const MsValue* a, const MsValue* b, MsValue* out);
const char* msValueTypeName(const MsValue* v);
// print str 形态（nil/bool/int/float；string 由 print 直写不经此函数）
void msValueToStr(const MsValue* v, char* buf, size_t cap);
void msFormatFloat(char* buf, size_t cap, double v);  // 最短往返 + ".0" 保形
MsValue msValueFromConst(MsVM* vm, const ConstEntry* e, bool* okOut);  // BIGINT 置 *okOut=false；STRING/RAWSTRING 解码/intern 并按 VM 缓存
// str/repr 形态（T013 D10；__str__/__repr__ 归 T021）：返回新建 MsObjString（string 自身直接返回）；
// OOM 返回 NULL 不置错误槽（调用方处理）；list 递归构建期间产物经 VM 栈 root（D10 GC 纪律）
MsObjString* msValueStrForm(MsVM* vm, const MsValue* v);
MsObjString* msValueReprForm(MsVM* vm, const MsValue* v);
// 深度携带入口（T023）：异常 msg 链形态递归（errors.c 消费）；depth 计入 MS_FORM_MAX_DEPTH 预算
MsObjString* msValueStrFormDepth(MsVM* vm, const MsValue* v, int32_t depth);
MsObjString* msValueReprFormDepth(MsVM* vm, const MsValue* v, int32_t depth);

#endif  // INCLUDE_MS_VM_VM_H_
