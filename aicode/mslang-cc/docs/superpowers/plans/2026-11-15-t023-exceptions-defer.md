# T023 异常系统与 defer — 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 实现 ms 语言异常系统（内置类树、throw/try/catch/finally、unwind、traceback、uncaught 彩色输出）与 defer，并把既有 ~95 处错误槽切换为真实异常对象。

**Architecture:** unwinder = VM 级 C 数组 tryStack（纯整数记录）+ 帧持有 MsObjList defers；异常类树为 18 个真实 MsObjClass（惰性构建、GC root 标记）；错误槽经单一收口 msVmRaiseFromSlot 按 "TypeName: msg" 前缀分类构造异常实例后 unwind；finally 用状态槽状态机（normal/unwind/return）；defer 立即求值快照入帧表，RETURN/unwind 统一 LIFO 执行。

**Tech Stack:** C11（MSVC /W4 /WX + GCC/Clang -Wall -Wextra -Werror）、CMake msvc preset、ctest。

**规格:** docs/superpowers/specs/2026-11-15-t023-exceptions-defer-design.md（含 unwind 弹出纪律与 inCatch 相位推演——实现前必读）

**约定（全任务适用）:**
- 构建验证: `cmake --build build --config Debug`；测试: `ctest --test-dir build -C Debug`（worktree 根 = 仓库 mslang-cc/）
- 单测驱动复用 tests/unit/test_class.c 的 runSrcCommon 形态（scan→parse→bind→compile→run，stdout 捕获 tmpfile）
- commit 格式 `<gitmoji> <type>(<scope>): <msg>`；每任务一 commit 以上
- 弹出纪律速查（详见 spec §2.2/2.3 + Task 3 msVmUnwind 注释）：catch 匹配进入**不弹记录、置 inCatch 相位**（防 catch 体内再抛自捕获）；记录弹出三途互斥——①编译器 POP_TRY（catch-only：try 体正常尾 + catch 体尾 + break/continue/return 跨越处；finally-try：L_fin_pop 入口唯一弹出点）②VM unwind 直入 finally/catch 相位再抛时弹出③帧耗尽弹帧随帧消亡。finally-try 的 catch 体尾走"置 state=0 + JMP L_fin_body"（不 POP_TRY——记录由 L_fin_pop 或 VM 弹）

---

### Task 1: 异常类树构建与注册（exceptions_data.c + errors.h 骨架）

**Files:**
- Create: `src/vm/errors.h`
- Create: `src/vm/errors.c`
- Create: `src/vm/exceptions_data.c`
- Modify: `src/vm/CMakeLists.txt`（若 vm 是 glob 则跳过；先查 `src/CMakeLists.txt`）
- Modify: `src/vm/vm.h`（MsVM 增 excClasses/curExc 字段与 errors.h include 或前向声明）
- Modify: `src/vm/vm.c`（msVmInit 清零新字段；msVmFree 无需释放——缓存数组属静态存储）
- Modify: `src/vm/builtins.c`（msBuiltinLookup 增 18 名回查）
- Modify: `src/gc/gc.c`（markRoots 增 msErrorsMarkRoots 调用）
- Test: `tests/unit/test_exceptions.c`、`tests/CMakeLists.txt`

- [ ] **Step 1.1: 写失败测试（树形关系 + builtin 可见性）**

`tests/unit/test_exceptions.c`（驱动骨架抄 test_class.c:1-90 的 runSrcCommon，文件名改 "t.ms"→"t.ms" 保持一致；本任务先只接 C 面）:

```c
// T023：异常类树构建/注册 + throw/try/catch/finally/defer 全语义（任务书 §5.1 表）
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "binder/binder.h"
#include "compiler/chunk.h"
#include "compiler/compiler.h"
#include "obj/obj_class.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "test_harness.h"
#include "vm/errors.h"
#include "vm/vm.h"

// runSrcCommon：照抄 tests/unit/test_class.c 同名驱动（RunResult{out,compileOk,hasError,err[240],errLine}）
#include "run_src_drive.h"  /* 见 Step 1.2：抽公共驱动头 */

TEST(exc_class_tree) {
  MsVM vm;
  msVmInit(&vm);
  EXPECT(ctx, msExceptionsEnsure(&vm));
  // 18 类全建 + 层级（07 §2）：抽查根/父子/孙链
  MsObjClass* err = vm.excClasses[MS_EXC_ERROR];
  EXPECT(ctx, err != NULL);
  EXPECT_STREQ(ctx, "Error", err->name->bytes);
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_VALUE_ERROR], err));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_ZERO_DIV], vm.excClasses[MS_EXC_ARITH]));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_ZERO_DIV], err));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_FILE_NOT_FOUND], vm.excClasses[MS_EXC_IO]));
  EXPECT(ctx, !msClassMroContains(err, vm.excClasses[MS_EXC_VALUE_ERROR]));  // 反向不含
  EXPECT_EQ(ctx, MS_EXC__COUNT, 19);  // 07 §2 树 18 类 + AssertionError
  msVmFree(&vm);
}

TEST(exc_builtin_lookup) {
  MsVM vm;
  msVmInit(&vm);
  MsValue v;
  EXPECT(ctx, msBuiltinLookup(&vm, "ValueError", 10, &v));
  EXPECT(ctx, msIsClass(&v));
  MsObjClass* k = (MsObjClass*)v.as.obj;
  EXPECT_STREQ(ctx, "ValueError", k->name->bytes);
  EXPECT(ctx, !msBuiltinLookup(&vm, "NoSuchError", 11, &v));
  msVmFree(&vm);
}
```

`tests/unit/run_src_drive.h`：把 test_class.c 的 runSrcCommon 驱动（RunResult 结构、slurpTmp、runSrcCommon、runSrc 包装）**原样抽出**为本任务与后续复用的公共头（test_class.c 本任务不动）。

main 函数：抄 test_class.c 末尾 main 形态，先注册上述两用例。

`tests/CMakeLists.txt` 仿 class 行加：
```cmake
ms_add_test(exceptions ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T023：异常与 defer
```

- [ ] **Step 1.2: 跑测试确认失败**

Run: `cmake --build build --config Debug --target test_exceptions 2>&1 | Select-Object -Last 5`
Expected: 编译失败——`vm/errors.h` 不存在。

- [ ] **Step 1.3: 实现 errors.h + exceptions_data.c**

`src/vm/errors.h`:

```c
// 异常系统公共面（T023，07 §2/§3、21 §3.7）：类树注册、raise/unwind、defer 执行
#ifndef INCLUDE_MS_VM_ERRORS_H_
#define INCLUDE_MS_VM_ERRORS_H_

#include <stdbool.h>

#include "vm/vm.h"

// 内置异常类序（07 §2 全树；索引即 vm->excClasses 下标）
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

// try 记录（vm->tryStack 元素；纯整数无 GC 值——GC 无需标记）
typedef struct MsTryRecord {
  int32_t frameBase;      // 所属帧 base（帧边界归属判定）
  int32_t catchEntry;     // catch 链入口偏移（0 = 无）
  int32_t finallyEntry;   // finally 体入口偏移（0 = 无；指向 L_fin_body——POP_TRY 之后）
  int32_t savedStackTop;  // PUSH_TRY 时操作数栈顶（unwind 截断基线）
  int32_t stateSlot;      // finally 状态槽（帧基偏移；无 finally 无效）
  bool inCatch;           // 已进入 catch 相位（此间再抛 → 直入 finally，防自捕获循环）
} MsTryRecord;

bool msExceptionsEnsure(MsVM* vm);  // 惰性构建 18 类；OOM false（errMsg 已置）
// 类名 → 内置类（内置回查面；用户全局遮蔽由 globals 先查保证）；未命中 NULL
MsObjClass* msExcClassByName(const char* name, int32_t len);
// MRO 含内置 Error（异常类判定；klass/mro NULL 安全）
bool msExcIsExceptionClass(const MsObjClass* klass);

// 实例 trace 字段已存在则 true（首抛挂 trace、重抛保留）
bool msExcHasTrace(const struct MsObjInstance* inst);
// THROW 点展开 frames 建 list[string] "file:line:fn" 挂实例 trace 字段；OOM false
bool msExcAttachTrace(MsVM* vm, struct MsObjInstance* inst);

// raise：置 curExc=root + 挂 trace（首抛）+ errMsg 兼容同步（str 形态文本）+ hasError；
// OOM 兜底（trace/str 分配失败）退回纯 errMsg 路径
void msVmRaise(MsVM* vm, const MsValue* excValue);
// 错误槽收口：errMsg 按 "TypeName: msg" 前缀解析分类 → 实例化 → msVmRaise；
// errLine 供 trace 兜底行号；无前缀匹配按 MS_EXC_ERROR
void msVmRaiseFromSlot(MsVM* vm, int32_t errLine);

// unwind 主循环（错误已置位后调用）：自当前帧向上搜 tryStack 记录至 entry 帧（不含更外）。
// 命中 handler → 弹至该帧、截断栈、压异常值、（finally）写状态槽、清 hasError、*resumed=true
// 且 *outIp/outStackTop 给出续点；未命中 → 逐帧 msRunFrameDefers（LIFO 尽力，失败值替换 curExc）
// + 闭合 upvalue + 弹帧至 entry-1，hasError 保持、*resumed=false（调用方 dispatchExit）
void msVmUnwind(MsVM* vm, int32_t entry, bool* resumed, int32_t* outIp, int32_t* outStackTop);

// 帧函数出口 defer 执行（RETURN/unwind 共用）：LIFO 逐个 msVmCallValue；
// 失败不阻后续（记录最后失败值写 *outLastErr）；全部成功 true。frame 须为当前顶帧
bool msRunFrameDefers(MsVM* vm, int32_t frameIdx, MsValue* outLastErr);

// gc.c markRoots 接入：excClasses 缓存 + curExc + 各帧 defers 表
void msErrorsMarkRoots(MsVM* vm);

#endif  // INCLUDE_MS_VM_ERRORS_H_
```

`src/vm/exceptions_data.c`（树构建；借鉴 obj_class.c 构造纪律——类压栈 root）:

```c
// 内置异常类树（T023，07 §2）：18 类惰性构建 + 名字表 + mro 手工线性化（单继承链）
#include <string.h>

#include "obj/obj_class.h"
#include "obj/obj_string.h"
#include "vm/errors.h"

// (kind, name, parentKind)——parent = MS_EXC_ERROR 即根直子
static const struct {
  MsExcKind kind;
  const char* name;
  MsExcKind parent;
} kExcTree[MS_EXC__COUNT - 1] = {  // Error 自身除外
    {MS_EXC_VALUE_ERROR, "ValueError", MS_EXC_ERROR},
    {MS_EXC_TYPE_ERROR, "TypeError", MS_EXC_ERROR},
    {MS_EXC_KEY_ERROR, "KeyError", MS_EXC_ERROR},
    {MS_EXC_INDEX_ERROR, "IndexError", MS_EXC_ERROR},
    {MS_EXC_ARITH, "ArithmeticError", MS_EXC_ERROR},
    {MS_EXC_ZERO_DIV, "ZeroDivisionError", MS_EXC_ARITH},
    {MS_EXC_OVERFLOW, "OverflowError", MS_EXC_ERROR},
    {MS_EXC_ARGUMENT, "ArgumentError", MS_EXC_ERROR},
    {MS_EXC_ATTRIBUTE, "AttributeError", MS_EXC_ERROR},
    {MS_EXC_RUNTIME, "RuntimeError", MS_EXC_ERROR},
    {MS_EXC_STACK_OVERFLOW, "StackOverflowError", MS_EXC_RUNTIME},
    {MS_EXC_ITERATOR, "IteratorError", MS_EXC_RUNTIME},
    {MS_EXC_IMPORT, "ImportError", MS_EXC_ERROR},
    {MS_EXC_IO, "IOError", MS_EXC_ERROR},
    {MS_EXC_FILE_NOT_FOUND, "FileNotFoundError", MS_EXC_IO},
    {MS_EXC_CHANNEL, "ChannelError", MS_EXC_ERROR},
    {MS_EXC_CANCELLED, "CancelledError", MS_EXC_ERROR},
    {MS_EXC_ASSERT, "AssertionError", MS_EXC_ERROR},
};

// 每 VM 独立构建（多 VM 各自 heap 不可跨引）；幂等判 excClasses[0]
bool msExceptionsEnsure(MsVM* vm) {
  if (vm->excClasses[0] != NULL) {
    return true;
  }
  for (int i = 0; i < MS_EXC__COUNT; i++) {
    vm->excClasses[i] = NULL;
  }
  const char* rootName = "Error";
  MsObjString* rn = msInternBytes(vm, rootName, (int32_t)strlen(rootName));
  if (rn == NULL) {
    return false;
  }
  if (!msVmPush(vm, msValueObj(&rn->head))) {  // 构造窗口 root（类创建可触发 GC）
    return false;
  }
  MsObjClass* root = msObjClassNew(vm, rn);
  vm->stackTop--;  // 弹名串（类已建；下方 bases push 前）
  if (root == NULL) {
    return false;
  }
  if (!msVmPush(vm, msValueObj(&root->head))) {
    return false;
  }
  root->mro = msObjListNew(vm);  // 手工 MRO（INHERIT_INIT 不可用于 C 面；单继承链无冲突）
  if (root->mro == NULL || !msObjListPush(vm, root->mro, msValueObj(&root->head))) {
    return false;
  }
  vm->excClasses[MS_EXC_ERROR] = root;
  for (int i = 0; i < (int32_t)(sizeof(kExcTree) / sizeof(kExcTree[0])); i++) {
    MsExcKind kind = kExcTree[i].kind;
    MsObjString* n = msInternBytes(vm, kExcTree[i].name, (int32_t)strlen(kExcTree[i].name));
    if (n == NULL) {
      return false;
    }
    if (!msVmPush(vm, msValueObj(&n->head))) {
      return false;
    }
    MsObjClass* k = msObjClassNew(vm, n);
    vm->stackTop--;
    if (k == NULL) {
      return false;
    }
    if (!msVmPush(vm, msValueObj(&k->head))) {
      return false;
    }
    MsObjClass* parent = vm->excClasses[kExcTree[i].parent];
    if (!msObjListPush(vm, k->bases, msValueObj(&parent->head))) {  // 声明基类
      return false;
    }
    // 手工 mro：自身 → 父 mro 全拷（单继承链，无冲突）
    if (!msObjListPush(vm, k->mro, msValueObj(&k->head))) {
      return false;
    }
    for (int m = 0; m < parent->mro->count; m++) {
      if (!msObjListPush(vm, k->mro, parent->mro->items[m])) {
        return false;
      }
    }
    vm->excClasses[kind] = k;
  }
  vm->stackTop--;  // 弹 root 类（全树既成，引用经 excClasses 缓存保持——msErrorsMarkRoots 保活）
  return true;
}
```

注意：msObjClassNew 建的空类 `mro == NULL`——首类（Error）须先置 `root->mro = msObjListNew(vm)` 且首元素为自身（循环内 `parent->mro` 引用前提）。构建每 VM 独立（无进程级静态缓存——多 VM 各自 heap 不可跨引；ensure 幂等判 `vm->excClasses[0] != NULL` 直接返回 true）。失败路径 `return false` 时栈上残留由调用方容忍（ensure 在 lookup/raise 中调用，错误槽路径整场废弃——同现有 OOM 契约）。**实现时以 obj_class.c 实际 API 为准**（msObjListNew 头 obj_list.h；bases/mro 空表由 msObjClassNew 提供）。

`msExcClassByName`：遍历 kExcTree 名对照 + "Error" 根名（惰性 ensure 后取 `vm->excClasses[kind]`；OOM NULL）。签名 `MsObjClass* msExcClassByName(MsVM* vm, const char* name, int32_t len)`。

`msExcIsExceptionClass`：`klass != NULL && klass->mro != NULL && msClassMroContains(klass, vm->excClasses[MS_EXC_ERROR])`——签名 `bool msExcIsExceptionClass(const MsVM* vm, const MsObjClass* klass)`（未 ensure 时 excClasses[0] 为 NULL → 判 false，调用方均为已 ensure 语境）。

- [ ] **Step 1.4: vm.h/vm.c/builtins.c/gc.c 接线**

vm.h `struct MsVM` 增（heap 字段后）:
```c
  MsObjClass* excClasses[19];  // T023：内置异常类缓存（= MS_EXC__COUNT；exceptions_data.c 惰性填充）
  MsValue curExc;              // T023：unwind 进行中异常（root；nil = 无）
  MsTryRecord* tryStack;       // T023：try 记录栈（纯整数）
  int32_t tryCount, tryCap;
```
vm.h 头部加 `typedef struct MsTryRecord MsTryRecord;` 前向 + `#include` 不引入（errors.h 反引 vm.h——前向声明够）。MsFrame 增:
```c
  struct MsObjList* defers;  // T023：帧 defer 表（扁平 [callee, argc, args…]；NULL = 无）
```
（前向 `struct MsObjList;` 已有。）vm.c msVmInit 对应清零：`vm->curExc = msValueNil(); vm->tryStack = NULL; vm->tryCount = vm->tryCap = 0;` 帧构造两处（msVmRun initFrame、call.c setupCall、generator.c resume）初始化 `defers=NULL`——C99 designated 或补位初始化（现有聚合初始化按序补 NULL 尾项）。msVmFree：`free(vm->tryStack);`。

errors.c（本任务仅桩）:
```c
#include "vm/errors.h"
void msErrorsMarkRoots(MsVM* vm) {
  for (int i = 0; i < (int32_t)(sizeof(vm->excClasses) / sizeof(vm->excClasses[0])); i++) {
    if (vm->excClasses[i] != NULL) {
      gcMarkValue(vm, msValueObj(&vm->excClasses[i]->head));
    }
  }
  gcMarkValue(vm, &vm->curExc);
  for (int32_t f = 0; f < vm->frameCount; f++) {
    if (vm->frames[f].defers != NULL) {
      gcMarkValue(vm, msValueObj(&vm->frames[f].defers->head));
    }
  }
}
```
（gcMarkValue 需 gc.h——errors.c include "gc/gc.h"；gc.c markRoots 尾部加 `msErrorsMarkRoots(vm);` + include errors.h。）

builtins.c msBuiltinLookup 函数表扫描前插:
```c
  {  // T023：内置异常类（用户全局遮蔽经 LOAD_GLOBAL globals 先查天然保证）
    MsObjClass* k = msExcClassByName(vm, name, len);
    if (k != NULL) {
      *out = msValueObj(&k->head);
      return true;
    }
  }
```
（builtins.c include vm/errors.h；放在 __name__ 判定后、函数表扫描前。）

CMake：查 src/CMakeLists.txt 的 ms_vm 库源列表——若显式列 .c 则追加 `vm/errors.c vm/exceptions_data.c`；若 glob 自动纳入则免。

- [ ] **Step 1.5: 跑测试通过 + 全量回归**

Run: `cmake --build build --config Debug 2>&1 | Select-Object -Last 3; ctest --test-dir build -C Debug`
Expected: 新增 exceptions 测试 PASS（树/lookup 两用例），全量 175/175（173+新）。

- [ ] **Step 1.6: Commit**

```bash
git add -A && git commit -m "✨ feat(vm/errors): builtin exception class tree with lazy registration and GC roots"
```

---

### Task 2: 异常对象语义（构造 msg、str/repr 形态、.str()/.repr() 回退）

**Files:**
- Modify: `src/vm/errors.c`（新增 excStrForm/excReprForm/构造注入助手）
- Modify: `src/vm/vm.c`（OP_CALL 类构造路径：无 __init__ 且异常类 → msg 注入）
- Modify: `src/vm/value.c`（instanceStrForm/instanceForm 异常分支）
- Test: `tests/unit/test_exceptions.c`

- [ ] **Step 2.1: 写失败测试**

test_exceptions.c 追加用例（runSrc 驱动断言 stdout）:

```c
TEST(exc_construct_and_msg) {
  RunResult r = runSrc("var e = ValueError(\"boom\")\nprint(e.msg)\nprint(e.str())\nprint(str(e))\nprint(e)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "boom\nValueError: boom\nValueError: boom\nValueError: boom\n", r.out);
}

TEST(exc_construct_default_and_reject) {
  RunResult r = runSrc("var e = KeyError()\nprint(e.msg)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "nil\n", r.out);
  RunResult r2 = runSrc("var e = KeyError(1, 2)\n");
  EXPECT(ctx, r2.hasError);
  EXPECT(ctx, strstr(r2.err, "ArgumentError") != NULL);  // err 槽文本仍兼容前缀形态
}

TEST(exc_repr_form) {
  RunResult r = runSrc("print(repr(ValueError(\"boom\")))\nprint(repr(KeyError()))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ValueError(\"boom\")\nKeyError(nil)\n", r.out);
}

TEST(exc_custom_subclass) {
  RunResult r = runSrc(
      "class AppError : Error {\n"
      "    func __init__(msg, code) { this.msg = msg; this.code = code }\n"
      "}\n"
      "var e = AppError(\"db down\", 42)\n"
      "print(e.str())\nprint(e.code)\nprint(isinstance(e, Error))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "AppError: db down\n42\ntrue\n", r.out);
}

TEST(exc_subclass_str_precedence) {  // 自定义 __str__ 覆盖异常默认形态（06 §5 序：__str__ 优先）
  RunResult r = runSrc(
      "class W : Error { func __str__() { return \"W!\" } }\n"
      "print(W(\"m\").str())\nprint(str(W(\"m\")))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "W!\nW!\n", r.out);
}
```

- [ ] **Step 2.2: 跑测试确认失败**

Run: `cmake --build build --config Debug --target test_exceptions; ctest --test-dir build -C Debug -R exceptions`
Expected: FAIL——`ValueError("boom")` 报 ArgumentError（无 __init__ 传参路径）。

- [ ] **Step 2.3: 实现**

errors.c 增（include obj_class.h/obj_string.h/obj_list.h）:

```c
// "TypeName: msg"（str 侧）；msg 非 string 经递归 strForm；OOM NULL
MsObjString* msExcStrForm(MsVM* vm, const struct MsObjInstance* inst);
// "TypeName(msgRepr)"（repr 侧；nil msg → "nil"）
MsObjString* msExcReprForm(MsVM* vm, const struct MsObjInstance* inst);
```

实现要点：`inst->klass->name`（mro 首位恒自身——异常类无重名遮蔽）+ 字段 "msg" 经 `msShapeFieldGet`（miss → nil）。构建：两段 push root（name 段 + msg form 段）后 `msObjStringFmt` 不存在则 snprintf 到栈缓冲再 `msObjStringFromBytes`（以 obj_string.h 实际 API 为准；msg 段 recursion 深度：仅一层——msg 的 form 用 msValueStrForm）。

vm.c OP_CALL 类路径（__init__ miss 分支，现 `if (argc != 0)` ArgumentError 处，行 ~1674）改:

```c
          if (msExcIsExceptionClass(vm, klass)) {  // T023：内置异常语义构造（无自定义 __init__ 时）
            if (argc > 1) {
              RUNTIME_ERROR("ArgumentError: %.*s() takes at most 1 argument, got %d", klen, kname, argc);
            }
            MsObjString* msgName = msInternBytes(vm, "msg", 3);
            if (msgName != NULL) {
              MsValue m = argc == 1 ? vm->stack[vm->stackTop - argc] : msValueNil();
              (void)msShapeFieldSet(vm, inst, msgName, &m);  // OOM 由下方防线兜底（实例仍可用）
            }
            vm->stackTop -= argc;  // 弹 args（instance 即结果）
            NEXT();
          }
          if (argc != 0) { ... 原 ArgumentError ... }
```

（klen/kname 变量在该分支作用域已有——见现 1674-1682；插入位置在原 `if (argc != 0)` 前。自定义 __init__ 已在上方走正常路径——异常类判定仅在 miss 后。）

value.c `instanceStrForm`（行 ~731）改：str 侧 `__str__` MISS 后、`__repr__` 前插异常分支；repr 侧 `__repr__` MISS 后、`instanceForm` 前插异常分支:

```c
  // str 侧（instanceStrForm 内，msDunderInvoke __str__ 返回 MS_DU_MISS 后）：
  if (msExcIsExceptionClass(vm, inst->klass)) {  // T023：异常默认形态 "TypeName: msg"
    MsObjString* s = msExcStrForm(vm, inst);
    if (s != NULL) {
      return s;
    }
    return instanceForm(vm, inst);  // OOM 兜底（错误槽已置，调用方处理）
  }
  // repr 侧（__repr__ MISS 后）：
  if (msExcIsExceptionClass(vm, inst->klass)) {
    MsObjString* s = msExcReprForm(vm, inst);
    if (s != NULL) {
      return s;
    }
  }
```

`.str()`/`.repr()` 方法回退：vm.c OP_CALL_METHOD 实例分支 `if (!have)`（行 ~1854 后、AttributeError ~1947 前）插:

```c
          if (!have && msIsInstance(&args[0]) &&
              msExcIsExceptionClass(vm, ((MsObjInstance*)args[0].as.obj)->klass)) {
            // T023：异常实例 .str()/.repr() 内建（方法表无此名时；用户类方法优先）
            const char* mn = consts[k].as.text.start;
            int32_t ml = consts[k].as.text.len;
            if ((ml == 3 && memcmp(mn, "str", 3) == 0) || (ml == 4 && memcmp(mn, "repr", 4) == 0)) {
              MsObjString* s = ml == 3 ? msExcStrForm(vm, (MsObjInstance*)args[0].as.obj)
                                       : msExcReprForm(vm, (MsObjInstance*)args[0].as.obj);
              if (s == NULL) {
                goto dispatchExit;  // OOM 槽已置
              }
              vm->stackTop -= argc + 1;  // 弹 recv + args（argc 应为 0；防御兼容）
              msVmPush(vm, msValueObj(&s->head));
              frame = &vm->frames[vm->frameCount - 1];
              NEXT();
            }
          }
```

（args[0] 在栈 root——s 构建后 push 前先弹 recv；IC 槽 `is` 不参与本回退路径——恒慢路径，冷路径可接受。若 `argc != 0` → TypeError 惯例文本："TypeError: str() takes no arguments"——在回退内判定。）

- [ ] **Step 2.4: 跑测试通过 + 回归**

Run: `ctest --test-dir build -C Debug`
Expected: exceptions 全 PASS；全量绿（无行为回归——非异常类路径未动）。

- [ ] **Step 2.5: Commit**

```bash
git add -A && git commit -m "✨ feat(vm/errors): exception instance construction msg and str/repr forms"
```

---

### Task 3: raise/unwind 核心 + throw 编译 + trace 构建

**Files:**
- Modify: `src/vm/errors.c`（msVmRaise/msVmRaiseFromSlot/msVmUnwind/msRunFrameDefers/msExcAttachTrace 真身）
- Modify: `src/compiler/chunk.h/chunk.c`（Chunk 增 `const char* file; int32_t fileLen;`——借用 src 缓冲，同 name 纪律；chunkInit 不改签名，finishChunk 后写）
- Modify: `src/compiler/compiler.c`（finishChunk 写 c->file = fs->file；compileStmt 增 AST_THROW 分支；FuncState 增 catchStack）
- Modify: `src/vm/vm.c`（OP_THROW/OP_RERAISE/OP_PUSH_TRY/OP_POP_TRY handler 上线——本任务 PUSH_TRY/POP_TRY 先接 trap 防御版：PUSH_TRY 记录入栈、POP_TRY 弹出（try 编译归 Task 5）；RUNTIME_ERROR 宏切 msVmRaiseFromSlot + unwind-resume）
- Test: `tests/unit/test_exceptions.c`

- [ ] **Step 3.1: 写失败测试**

```c
TEST(throw_uncaught) {
  RunResult r = runSrc("func f() {\n    throw ValueError(\"boom\")\n}\nf()\nprint(\"unreachable\")\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "", r.out);  // print 不达
  EXPECT(ctx, strstr(r.err, "ValueError: boom") != NULL);
  EXPECT_EQ(ctx, 2, r.errLine);  // throw 行
}

TEST(throw_arbitrary_value_uncaught) {  // throw 任意表达式（07 §1）：非实例照常传播
  RunResult r = runSrc("throw 42\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "42") != NULL);
}

TEST(throw_trace_lines) {  // trace 在 THROW 点构建（throw 行号在首帧）
  RunResult r = runSrc(
      "func inner() {\n    throw ValueError(\"x\")\n}\n"   // 行 2
      "func outer() { inner() }\n"                        // 行 4
      "try { outer() } catch e { print(e.trace[0]) }\n"); // 行 5
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strstr(r.out, ":2:") != NULL);  // 首帧 file:line:fn，line=2
  EXPECT(ctx, strstr(r.out, "inner") != NULL);
}
```

注意：trace 用例依赖 catch（Task 5）——本任务先跑前两用例（throw_uncaught/throw_arbitrary），trace_lines 留 Task 5 启用。**测试代码一次写全，用例名先入 main；trace_lines 暂以 `if (false)` 门控注释标注 "// Task 5 启用"，Task 5 解门控。**（避免占位失败噪音。）

- [ ] **Step 3.2: 跑测试确认失败**

Run: `ctest --test-dir build -C Debug -R exceptions`
Expected: FAIL——"statement form is not supported yet"（compileOk=false 或诊断）。

- [ ] **Step 3.3: 实现——chunk file + compileThrow**

chunk.h Chunk 结构体 name 字段旁增:
```c
  const char* file;      // T023：源文件名（traceback 用；借用 src 缓冲，同 name 生命周期纪律）
  int32_t fileLen;
```
chunk.c chunkInit 尾部：`c->file = NULL; c->fileLen = 0;`。compiler.c finishChunk 开头：`c->file = fs->file; c->fileLen = (int32_t)strlen(fs->file);`（fs->file 恒非空——compilerCompile 形参传入）。

compiler.c FuncState 增字段:
```c
  int32_t* catchStack;  // T023：活动 catch 子句 excTemp 槽栈（bare throw 取栈顶重抛源）
  int32_t catchSp, catchCap;
```
compilerCompile 尾部 free(fs.catchStack)。compileStmt 增:

```c
    case AST_THROW: {  // T023：throw expr | 裸 throw（catch 内重抛）
      if (n->as.exprStmt.expr != NULL) {
        compileExpr(fs, n->as.exprStmt.expr);
        emitOp(fs, OP_THROW, n->line);
      } else {
        if (fs->catchSp == 0) {
          compErr(fs, n, 5, "bare 'throw' is only allowed inside a catch block");
          emitOp(fs, OP_LOAD_NIL, n->line);  // 占位维持发射面
          break;
        }
        localOp(fs, OP_LOAD_LOCAL, fs->catchStack[fs->catchSp - 1], n->line);
        emitOp(fs, OP_RERAISE, n->line);  // 同 THROW；trace 首抛已挂即保留
      }
      break;
    }
```

- [ ] **Step 3.4: 实现——errors.c 核心**

```c
// trace 构建：frames 顶→底每帧 "file:line:fn"（模块帧名 <module>）；首挂有效（HasTrace 短路）
bool msExcAttachTrace(MsVM* vm, MsObjInstance* inst) {
  if (!msVmPush(vm, msValueObj(&inst->head))) {
    return false;
  }
  MsObjList* trace = msObjListNew(vm);
  bool ok = trace != NULL && msVmPush(vm, msValueObj(&trace->head));
  if (ok) {
    for (int32_t i = vm->frameCount - 1; i >= 0; i--) {
      const MsFrame* f = &vm->frames[i];
      const Chunk* c = f->chunk;
      int32_t line = chunkLineAt(c, f->ip > 0 ? f->ip - 1 : 0);
      const char* fn = c->nameLen > 0 ? c->name : "<module>";
      int32_t fnLen = c->nameLen > 0 ? c->nameLen : 8;
      char buf[512];
      int n = snprintf(buf, sizeof(buf), "%.*s:%d:%.*s", c->fileLen > 0 ? c->fileLen : 6,
                       c->fileLen > 0 ? c->file : "t.ms", line > 0 ? line : 0, fnLen, fn);
      MsObjString* s = msObjStringFromBytes(vm, buf, n);  // 以 obj_string.h API 为准
      if (s == NULL || !msObjListPush(vm, trace, msValueObj(&s->head))) {
        ok = false;
        break;
      }
    }
    vm->stackTop--;  // 弹 trace
  }
  if (ok) {
    MsObjString* tn = msInternBytes(vm, "trace", 5);
    ok = tn != NULL && msShapeFieldSet(vm, inst, tn, &(MsValue){MS_VAL_OBJ, {.obj = &trace->head}});
  }
  vm->stackTop--;  // 弹 inst
  return ok;
}

void msVmRaise(MsVM* vm, const MsValue* excValue) {
  vm->curExc = *excValue;
  if (msIsInstance(excValue)) {
    MsObjInstance* inst = (MsObjInstance*)excValue->as.obj;
    if (!msExcHasTrace(inst)) {
      (void)msExcAttachTrace(vm, inst);  // 失败容忍：trace 缺席不影响 unwind
    }
  }
  // 兼容面：errMsg 同步 str 形态文本（ms.c 旧打印路径 / 既有 fixtures .err 针）
  MsObjString* s = msValueStrForm(vm, excValue);
  if (s != NULL) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "%.*s", (int)s->byteLen, s->bytes);
  }
  vm->hasError = true;
}

void msVmRaiseFromSlot(MsVM* vm, int32_t errLine) {
  if (!msExceptionsEnsure(vm)) {
    return;  // errMsg 已含 OOM 文本；旧路径直报
  }
  // 前缀解析："TypeName: msg" → 内置类；无匹配按 Error
  const char* colon = strchr(vm->errMsg, ':');
  MsExcKind kind = MS_EXC_ERROR;
  if (colon != NULL) {
    MsObjClass* k = msExcClassByName(vm, vm->errMsg, (int32_t)(colon - vm->errMsg));
    for (int i = 0; i < MS_EXC__COUNT; i++) {  // 名→kind（ClassByName 无 kind 回带——树表内联小查）
      if (k == vm->excClasses[i]) {
        kind = (MsExcKind)i;
        break;
      }
    }
  }
  vm->errLine = errLine;
  MsObjClass* klass = vm->excClasses[kind];
  // 实例化（类构造语义不走 OP_CALL——C 直构：msg 字段注入同 Task 2）
  MsObjInstance* inst = msObjInstanceNew(vm, klass);
  if (inst == NULL) {
    return;  // OOM：errMsg 保底旧路径
  }
  if (!msVmPush(vm, msValueObj(&inst->head))) {
    return;
  }
  MsObjString* mn = msInternBytes(vm, "msg", 3);
  const char* msgText = colon != NULL ? colon + 2 : vm->errMsg;  // ": " 后
  // 若原 msg 起始即 "x: y" 形态且类名非 x——只在首个 ':' 切（分類名仅 18 名全字匹配，上步保证）
  MsObjString* m = msObjStringFromBytes(vm, msgText, (int32_t)strlen(msgText));
  bool ok = mn != NULL && m != NULL && msShapeFieldSet(vm, inst, mn, &(MsValue){MS_VAL_OBJ, {.obj = &m->head}});
  vm->stackTop--;
  if (!ok) {
    return;  // OOM 保底
  }
  MsValue v = msValueObj(&inst->head);
  msVmRaise(vm, &v);
}
```

msVmUnwind 真身（errors.c；**catch 匹配不弹记录、置 inCatch 相位**——相位标记防 catch 体内再抛时自捕获循环；记录弹出纪律：finally-try 的记录经 L_fin_pop/catch 体尾 POP_TRY 弹出，catch-only 的记录经 try 体尾/catch 体尾 POP_TRY 弹出，VM 仅在 inCatch 再抛与 finally 直入路径弹）:

```c
void msVmUnwind(MsVM* vm, int32_t entry, bool* resumed, int32_t* outIp, int32_t* outStackTop) {
  *resumed = false;
  while (vm->frameCount >= entry) {
    MsFrame* frame = &vm->frames[vm->frameCount - 1];
    while (vm->tryCount > 0 && vm->tryStack[vm->tryCount - 1].frameBase == frame->base) {
      MsTryRecord* rec = &vm->tryStack[vm->tryCount - 1];
      if (!rec->inCatch && rec->catchEntry != 0) {
        rec->inCatch = true;  // catch 相位：体内再抛不再自捕获（走下方 inCatch 分支）
        vm->stackTop = rec->savedStackTop;
        msVmPush(vm, vm->curExc);
        *outIp = rec->catchEntry;
        *outStackTop = vm->stackTop;
        *resumed = true;
        vm->hasError = false;
        return;
      }
      if (rec->inCatch || rec->catchEntry == 0) {
        if (rec->finallyEntry != 0) {  // 直入 finally（catchless 或 catch 相位再抛）
          vm->tryCount--;
          vm->stackTop = rec->savedStackTop;
          msVmPush(vm, vm->curExc);
          vm->stack[frame->base + rec->stateSlot] = msValueInt(1);  // unwind 态
          *outIp = rec->finallyEntry;
          *outStackTop = vm->stackTop;
          *resumed = true;
          vm->hasError = false;
          return;
        }
        vm->tryCount--;  // catch 相位再抛且无 finally：弹出继续外搜
        continue;
      }
      break;  // 纯防御（catchEntry/finallyEntry 至少其一非 0）
    }
    // 本帧无可用记录：defers（LIFO 尽力，失败值替换）→ 闭合 upvalue → 弹帧
    MsValue lastErr = msValueNil();
    if (frame->defers != NULL && frame->defers->count > 0) {
      if (!msRunFrameDefers(vm, vm->frameCount - 1, &lastErr)) {
        vm->curExc = lastErr;  // defer 异常替换进行中的退出
        if (msIsNil(&lastErr)) {
          msVmRaiseFromSlot(vm, vm->errLine);  // OOM 兜底复建（curExc 仍 nil）
        } else {
          MsObjString* s = msValueStrForm(vm, &lastErr);
          if (s != NULL) {
            snprintf(vm->errMsg, sizeof(vm->errMsg), "%.*s", (int)s->byteLen, s->bytes);
          }
        }
        continue;  // 替换异常继续外搜（含本帧更外记录——同帧记录已在上循环耗尽）
      }
    }
    msVmCloseUpvalues(vm, &vm->stack[frame->base]);
    vm->frameCount--;
    if (vm->frameCount < entry) {
      break;
    }
  }
  *resumed = false;  // uncaught：hasError 保持，curExc 交上层
}
```

（`continue` 替换异常路径回到内层记录循环——同帧更外记录对**新**异常再匹配；防御性正确。）

msRunFrameDefers（errors.c；LIFO 逐个尽力，失败续跑）:

```c
bool msRunFrameDefers(MsVM* vm, int32_t frameIdx, MsValue* outLastErr) {
  MsObjList* ds = vm->frames[frameIdx].defers;
  bool allOk = true;
  while (ds->count > 0) {
    int32_t argc = (int32_t)ds->items[ds->count - 1].as.i;      // 末尾 argc
    int32_t calleeAt = ds->count - 2 - argc;                     // 本记录起点
    MsValue callee = ds->items[calleeAt];
    MsValue r;
    bool ok = msVmCallValue(vm, &callee, &ds->items[calleeAt + 1], argc, &r);
    if (!ok) {
      allOk = false;
      *outLastErr = vm->curExc;  // 最后失败值
      vm->hasError = false;      // 清槽续跑其余 defer（调用方按 allOk 终态复原）
    }
    ds->count = calleeAt;        // 弹本记录（含 callee/args）
  }
  return allOk;
}
```

（argv 指向 ds->items 内槽——msVmCallValue 契约"压栈即 root"满足；list 不缩容仅 count 前移，槽复用安全。msVmCallValue 失败时 curExc 为 defer 抛出的异常——raise 路径已置；若失败源于 OOM 兜底（curExc=nil）则 *outLastErr 保持 nil，调用方以 errMsg 文本重建。）

- [ ] **Step 3.5: 实现——vm.c 指令与宏**

RUNTIME_ERROR 宏改（唯一收口切换，95 调用点零改动）:

```c
#define RUNTIME_ERROR(...)                                             \
  do {                                                                 \
    snprintf(vm->errMsg, sizeof(vm->errMsg), __VA_ARGS__);             \
    msVmRaiseFromSlot(vm, chunkLineAt(chunk, instrOff));               \
    if (vm->hasError) {                                                \
      bool resumed_ = false;                                           \
      int32_t ip_ = 0, top_ = 0;                                       \
      msVmUnwind(vm, entry, &resumed_, &ip_, &top_);                   \
      if (!resumed_) {                                                 \
        goto dispatchExit;                                             \
      }                                                                \
      vm->stackTop = top_;                                             \
      frame = &vm->frames[vm->frameCount - 1];                         \
      chunk = frame->chunk;                                            \
      code = chunk->code;                                              \
      consts = chunk->consts;                                          \
      ip = ip_;                                                        \
    }                                                                  \
    NEXT();                                                            \
  } while (0)
```

注意：raise 失败（OOM 兜底）时 hasError 已置 → unwind 尝试（defer 仍跑）→ dispatchExit。`NEXT()` 位于 if 外——resumed 续跑/未置位直续（防御：raise 成功必置 hasError，无第三态）。

SET_HANDLER 增 7 行（OP_THROW/OP_RERAISE/OP_PUSH_TRY/OP_POP_TRY/OP_MATCH_CATCH/OP_PUSH_DEFER/OP_RUN_DEFERS），handler:

```c
      OPCODE(OP_THROW) {  // T023：抛栈顶值（trace 首抛挂；unwind-resume 同 RUNTIME_ERROR）
        MsValue v = pop(vm);
        if (!msExceptionsEnsure(vm)) {
          goto dispatchExit;  // OOM 槽已置
        }
        msVmRaise(vm, &v);
        bool resumed = false;
        int32_t nip = 0, ntop = 0;
        msVmUnwind(vm, entry, &resumed, &nip, &ntop);
        if (!resumed) {
          goto dispatchExit;
        }
        vm->stackTop = ntop;
        frame = &vm->frames[vm->frameCount - 1];
        chunk = frame->chunk;
        code = chunk->code;
        consts = chunk->consts;
        ip = nip;
        NEXT();
      }

      OPCODE(OP_RERAISE) {  // 同 THROW（值由编译码 LOAD excTemp 预置；trace 首抛已挂保留）
        /* 与 OP_THROW 共体：编译为 fallthrough——实现时 RERAISE label 直落 THROW 体 */
      }

      OPCODE(OP_PUSH_TRY) {  // <t catch> <t finally> <u8 stateSlot>（本任务 trap 防御版，Task 5 真接）
        READ_OPERAND(catch_);
        READ_OPERAND(finally_);
        ms_u8 stateSlot = code[ip++];
        MsTryRecord rec = {frame->base, catch_, finally_, vm->stackTop, stateSlot, false};
        MS_ARRAY_PUSH(vm->tryStack, vm->tryCount, vm->tryCap, rec);
        NEXT();
      }

      OPCODE(OP_POP_TRY) {
        if (vm->tryCount > 0) {
          vm->tryCount--;
        }
        NEXT();
      }
```

OP_RERAISE 实现为独立 label 直落 OP_THROW 体（C 标签 fallthrough：`OPCODE(OP_RERAISE) OPCODE(OP_THROW) { ... }`——switch 形态同 case 连写；computed-goto 两个标签相邻即可）。

msVmRun 出口（模块帧 RETURN 后 hasError 时）不变——curExc 交 tools/ms.c（T9 用）；本任务 ms.c 不动（errMsg 兼容打印已由 msVmRaise 同步——**运行 runSrc 驱动单测时 err 槽即 str 形态文本，测试断言成立**）。

嵌套执行点复核：vm.c 各 `if (vm->hasError) goto dispatchExit;`（嵌套 runFrames 返回后）——嵌套内已 unwind 至其 entry，外层 dispatchExit 直收（entry 帧以下无残留——msVmUnwind 弹至 entry-1? 不：**嵌套 entry 帧（如 __init__ 帧）自身也要弹**——msVmUnwind(vm, entry) 循环条件 `frameCount >= entry`，entry = 嵌套入口时的 frameCount（即嵌套首帧序）→ 首帧也参与（其 base >= entry 帧序）→ 弹至 frameCount == entry - 1 后 break。核对 msVmRunFrames entry 语义：`const int32_t entry = vm->frameCount;` 在 PUSH 首帧**前**取——msVmUnwind 弹至 entry-1 正确留下调用方帧。✓）

- [ ] **Step 3.6: 跑测试通过 + 全量回归**

Run: `ctest --test-dir build -C Debug`
Expected: throw_uncaught/throw_arbitrary PASS；全量绿（**关键回归点**：全部既有 fixtures 的 .err 针与 .code=1——RUNTIME_ERROR 切换后文本经 msVmRaise errMsg 同步保持逐字兼容；若有失败，diff 首行文本修复 msVmRaiseFromSlot 切分逻辑）。

- [ ] **Step 3.7: Commit**

```bash
git add -A && git commit -m "✨ feat(vm/errors): raise/unwind core with trace attach and throw compilation"
```

---

### Task 4: 错误槽全量切换（bErr/callErr/methodErr 族收口 + 既有错误点回归）

**Files:**
- Modify: `src/vm/builtins.c`（bErr 尾部收口）
- Modify: `src/vm/call.c`（callErr）
- Modify: `src/vm/dunder.c`（dunder.c 的 duErr——同名形态定位）
- Modify: `src/vm/list_methods.c`/`map_methods.c`/`set_methods.c`/`str_methods.c`/`tuple_methods.c`/`num_methods.c`/`iter_methods.c`（methodError 族——逐一 grep `errMsg` 直写点）
- Modify: `src/obj/*`（obj_iter.c 等错误契约点——grep `errMsg`）
- Test: `tests/unit/test_exceptions.c` + 全量 fixtures 回归

- [ ] **Step 4.1: 写失败测试（内部错误点成为可捕获异常）**

```c
TEST(exc_internal_raise_catchable) {  // T011-T017 错误点 → 真异常（语义统一回归）
  RunResult r = runSrc("try { print(1 / 0) } catch e { print(e.str()) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ZeroDivisionError: division by zero\n", r.out);
  // 注：catch 依赖 Task 5——本测试以 hasError 旧形态先行：
  // 实现顺序上本用例入 main 时先断言 r.hasError && strstr(r.err, "ArithmeticError: division by zero")
  // Task 5 完成后改回 catch 形态断言（计划内两段切换，见 Step 4.3 备注）
}
```

本任务先用旧形态断言（catch 语法尚未编译）：

```c
TEST(exc_internal_raise_catchable) {
  RunResult r = runSrc("print(1 / 0)\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "ArithmeticError: division by zero") != NULL);
  EXPECT_EQ(ctx, 1, r.errLine);
}
TEST(exc_missing_key_text) {
  RunResult r = runSrc("var m = {}\nprint(m[\"k\"])\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "KeyError") != NULL);
}
```

- [ ] **Step 4.2: 跑测试确认现状**

Run: `ctest --test-dir build -C Debug -R exceptions`
Expected: PASS（Task 3 的 RUNTIME_ERROR 切换已使 dispatch 层错误点成为异常；本任务收口的是 native 方法层直写点）。若已 PASS 则测试作为回归护栏保留，继续收口。

- [ ] **Step 4.3: 实现——native 层错误宏收口**

各文件错误宏/函数尾部统一加 `msVmRaiseFromSlot`（include vm/errors.h）。以 builtins.c bErr 为模板:

```c
static void bErr(MsVM* vm, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(vm->errMsg, sizeof(vm->errMsg), fmt, ap);
  va_end(ap);
  vm->errLine = -1;
  msVmRaiseFromSlot(vm, -1);  // T023：真实异常对象（OOM 兜底退回纯 errMsg——hasError 已置）
}
```

同构收口点（grep `vm->hasError = true` 全仓复核）:
- call.c `callErr`（行 ~15 同形态）
- dunder.c `duErr`（行 ~20）
- list_methods.c / map_methods.c / set_methods.c / str_methods.c / tuple_methods.c / num_methods.c / iter_methods.c 的 `methodError` 族
- obj_iter.c（msIterFromValue 契约点——只写 errMsg 不置位者**不改**，其调用方已走 RUNTIME_ERROR/bErr 收口）
- obj_string.c/obj_list.c 等 concat 契约点同上（"失败仅写 errMsg 不置 hasError"的调用方翻译点保持）

**幂等保护**：msVmRaiseFromSlot 入口加 `if (vm->hasError) { return; }`（防止 defer 续跑清槽后重复收口时双重 raise 覆盖既有 curExc；bErr 类调用方均在未置位语境调用，防御零成本）。

**Step 4.3 备注**：native 内抛出后 `return msValueNil()` 的既有模式不变——调用方（OP_CALL native 分支）`if (vm->hasError) goto dispatchExit` 改为统一 unwind-resume（见下）。vm.c OP_CALL native 分支与 OP_CALL_METHOD native 分支的 `goto dispatchExit` 处（行 ~2012/2030 等）替换为 unwind-resume 五行组（同 Task 3 THROW 体——**抽公共宏**）:

```c
#define UNWIND_OR_EXIT()                                              \
  do {                                                                \
    if (vm->hasError) {                                               \
      bool resumed_ = false;                                          \
      int32_t ip_ = 0, top_ = 0;                                      \
      msVmUnwind(vm, entry, &resumed_, &ip_, &top_);                  \
      if (!resumed_) {                                                \
        goto dispatchExit;                                            \
      }                                                               \
      vm->stackTop = top_;                                            \
      frame = &vm->frames[vm->frameCount - 1];                        \
      chunk = frame->chunk;                                           \
      code = chunk->code;                                             \
      consts = chunk->consts;                                         \
      ip = ip_;                                                       \
    }                                                                 \
  } while (0)
```

（RUNTIME_ERROR 宏体内复用 UNWIND_OR_EXIT 后 NEXT()；各 `if (vm->hasError) goto dispatchExit;` 点改 `if (vm->hasError) { UNWIND_OR_EXIT(); NEXT(); }`——native 分支逐点替换，嵌套 runFrames 返回点（__init__ 等）保持 dispatchExit 直收：嵌套内部已 unwind，外层无 handler 可续时 dispatchExit 等价、有 handler 时… **嵌套返回点也须 UNWIND_OR_EXIT**——外层 try 可包住类构造调用。统一替换。）

- [ ] **Step 4.4: 全量回归**

Run: `ctest --test-dir build -C Debug`
Expected: 全绿。既有 fixtures .err 针（前缀子串）与 .code=1 不变——首行文本经 msVmRaise errMsg 同步逐字保持。

- [ ] **Step 4.5: Commit**

```bash
git add -A && git commit -m "✨ feat(vm/errors): switch all native-layer error sites to real exceptions"
```

---

### Task 5: compileTry（catch 段）+ MATCH_CATCH + PUSH_TRY 真接线

**Files:**
- Modify: `src/compiler/compiler.c`（compileTry catch-only 全量；AST_DEFER 报"归 Task 7"占位错误暂缓——本任务 defer 仍 unsupported）
- Modify: `src/compiler/chunk.c`（msOpLayouts：PUSH_TRY → OPL_JUMP_JUMP_U8 新布局；decodeAt/disasm 注释 `; -> 目标` 支持三操作数——OPL_JUMP_JUMP_U8 前两跳转绝对目标注释）
- Modify: `src/vm/vm.c`（OP_MATCH_CATCH/OP_PUSH_TRY 真语义）
- Test: `tests/unit/test_exceptions.c`

- [ ] **Step 5.1: 写失败测试（任务书 §5.1 前五行 + trace 用例解门控）**

```c
TEST(catch_by_type) {
  RunResult r = runSrc(
      "try { throw TypeError(\"t\") } catch ValueError { print(\"v\") } catch TypeError { print(\"T\") }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "T\n", r.out);
}
TEST(catch_multi_type) {
  RunResult r = runSrc("try { throw TypeError(\"x\") } catch ValueError, TypeError { print(\"vt\") }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "vt\n", r.out);
}
TEST(catch_propagate) {
  RunResult r = runSrc(
      "func inner() { throw ValueError(\"keep\") }\n"
      "try { inner() } catch TypeError { print(\"t\") } catch e { print(e.msg) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "keep\n", r.out);
}
TEST(catch_subclass_match) {
  RunResult r = runSrc(
      "try { throw ZeroDivisionError(\"z\") } catch ArithmeticError { print(\"arith\") } catch e { print(\"bare\") }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "arith\n", r.out);
}
TEST(catch_bind_and_unbound) {
  RunResult r = runSrc(
      "try { throw ValueError(\"m\") } catch ValueError { print(\"novar\") } catch e { print(\"bad\") }\n"
      "try { throw KeyError(\"k\") } catch e { print(e.msg) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "novar\nk\n", r.out);
}
TEST(catch_uncaught_still_exits) {
  RunResult r = runSrc("try { throw ValueError(\"x\") } catch TypeError { print(\"t\") }\nprint(\"after\")\n");
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "", r.out);
}
TEST(throw_trace_lines) {  // Task 3 门控用例解封
  ...（同 Task 3 原文）
}
```

- [ ] **Step 5.2: 跑测试确认失败**

Expected: FAIL——try 语句 "not supported yet"。

- [ ] **Step 5.3: 实现——chunk.c 布局**

MsOpndLayout 枚举（chunk.h ~行 121 区域）增 `OPL_JUMP_JUMP_U8`；msOpLayouts 表 PUSH_TRY 行改之；decodeAt switch 增分支（三操作数：两跳转 + 一 u8——bytes[0..2]=1,1,1 且 operand 类型标注：disasm 注释只对前两操作数打 `; -> %04d`，实现时在 disasm.c 注释分支加 layout 判定）。

- [ ] **Step 5.4: 实现——compileTry（catch-only；finally 结构位预留）**

compiler.c（compileSwitch 后）:

```c
// T023：try/catch/finally 编译（07 §1；spec §2.3 状态机）
// catch-only 布局（无 finally）：
//   PUSH_TRY <catch> <0> <stateSlot=0>
//   <try body>
//   POP_TRY; JMP end
// catch:                    ← unwind 压异常入栈跳此（记录已置 inCatch 未弹）
//   每类型子句: DUP; MATCH_CATCH k; JMP_IF_FALSE Lnext; POP; [STORE bind|POP]; <body>; POP_TRY; JMP end
//   裸绑定子句: [STORE bind|POP]; <body>; POP_TRY; JMP end
//   链尾（有类型子句且全未中）: THROW（异常仍在栈顶→重入 unwind 外搜）
// finally 布局（Task 6 补 body/dispatch；本任务留结构位）：
//   PUSH_TRY <catch|0> <L_fin_body> <stateSlot>
//   <try body> … state=0; JMP L_fin_pop
// L_fin_pop: POP_TRY
// L_fin_body: （VM unwind 直入点 = finallyEntry 操作数；正常路径 state≠1 无栈上异常）
//   state==1 ? excTemp←top,POP
//   <finally body>
//   dispatch: state==0→end / ==1→LOAD excTemp,THROW / ==2→LOAD retTemp,RETURN
static void compileTry(FuncState* fs, AstNode* n) {
  const int32_t line = n->line;
  bool hasFinally = n->as.tryStmt.finallyBlock != NULL;
  int32_t stateSlot = 0;
  if (hasFinally) {
    stateSlot = fs->nextTemp++;  // finally 状态槽（Task 6 消费；本任务预留分配保槽位稳定）
  }
  // PUSH_TRY 占位（catch/finally 目标后补）
  emitOp(fs, OP_PUSH_TRY, line);
  emitByte(fs, 0);
  emitByte(fs, 0);
  emitByte(fs, (ms_u8)stateSlot);
  int32_t pushTryAt = fs->chunk->codeLen - 1;  // 操作数区起点（回填用——经 jumps 表：占位跳转须走 emitJump 机制）
  ... // 见下：跳转操作数须经 ChunkJump 回填（EXT 宽度二次物化）——
```

**跳转操作数回填机制**：PUSH_TRY 的 catch/finally 操作数是**跳转目标**，必须经 `emitJump` 式占位 + `fs->jumps` 表回填（finishChunk EXT 宽度物化只处理 jumps 表内记录）。方案：PUSH_TRY 经 emitJump 特殊化——`emitJump(fs, OP_PUSH_TRY, line)` 只占 1 操作数字节，需 3 操作数。**实现：新增 `emitTryHeader` 助手**——发射 `OP_PUSH_TRY + 0 + 0 + stateSlot` 后手工登记两条 ChunkJump（instrOffset 都指向 PUSH_TRY 指令偏移；finishChunk 物化时同指令多跳转操作数各自 EXT 扩展——查 finishChunk/posMap 对同偏移多 jumps 的支持：现循环 `if (j < jumpCount && jumps[j].instrOffset == off)` 单跳假设！**需扩展物化器支持同指令 2 跳转操作数**（newOff 增量 = 2 + 2*w1 + 2*w2 + 1）。这是本任务最重的编译器改动——物化器扩展 + jumpWidthFor 逐操作数。备选简化（**采纳**）：PUSH_TRY 操作数走**常量池间接**——`PUSH_TRY <const idx>`，常量 CONST_INTERP 挪用不佳；**更简：操作数仅存 catch 偏移 + finally 偏移各一 u16 由 EXTENDED_ARG 前置扩宽、跳转目标编译期已知时直接绝对偏移编码**（跳转目标在发射时多已可知？catch 段在 try 体后——未知）。**最终采纳：扩展现有物化器**（ChunkJump 增 `opndIdx` 字段标注第几操作数，0=既有单跳；PUSH_TRY 登记 opndIdx 0/1 两条；物化循环对同 off 多记录合并计宽——侵入 finishChunk ~30 行，属结构性扩展，一次到位供 finally 复用）。

catch 段发射（类型子句多类型逐个 MATCH_CATCH；bindSlot 来自 binder declareStrict 的 catch 作用域槽——AST 查 `c->block` 首语句 bindKind？**bindName 槽位在 binder 已写入 catches[i] 关联节点**——实现时 grep binder.c declareStrict 落槽路径：绑定名子句的 block 内 IDENT 节点 bindSlot；compileTry 需在编译 catch 子句作用域时对 bindName 做 STORE_LOCAL 到 c 内声明槽——binder 对 catch bind 的声明落在 c->block 作用域首槽，编译器经 `findLocalByName` 不存在——**实现路径：仿 compileFor 目标绑定模式**（grep compiler.c "AST_BIND_LOCAL" 用例），bindName 子句编译为 STORE_LOCAL <node->as.ident.bindSlot>，node 从 c->types[0]？无——裸绑定子句无 types 节点。**结论：binder 需补 catch bindName 槽登记**（binder.c AST_TRY 分支 declareStrict 后将槽位写回 AstCatchClause 新字段 `bindSlot`——ast.h 增 `int32_t bindSlot;`，-1 = 无绑定。**本任务含此 binder 增量**））:

```c
  // catch 段
  int32_t catchStart = fs->chunk->codeLen;
  for (int32_t i = 0; i < n->as.tryStmt.catchCount; i++) {
    AstCatchClause* c = &n->as.tryStmt.catches[i];
    if (c->typeCount > 0) {
      for (int32_t t = 0; t < c->typeCount; t++) {
        int32_t k = nameConst(fs, c->types[t]->as.ident.name, c->types[t]->as.ident.nameLen);
        emitOp(fs, OP_DUP, line);
        emitConstOp(fs, OP_MATCH_CATCH, k, line);
        int32_t jNext = emitJump(fs, OP_JMP_IF_FALSE, line);
        emitOp(fs, OP_POP, line);  // 弹匹配 bool
        if (c->bindSlot >= 0) {
          localOp(fs, OP_STORE_LOCAL, c->bindSlot, line);  // 弹异常值入绑定槽
        } else {
          emitOp(fs, OP_POP, line);  // 弹异常值（不绑）
        }
        MS_ARRAY_PUSH(fs->catchStack, fs->catchSp, fs->catchCap, excTempSlot);  // 裸 throw 重抛源
        compileStmt(fs, c->block);
        fs->catchSp--;
        if (!hasFinally) {
          emitOp(fs, OP_POP_TRY, line);  // catch 体尾弹记录（inCatch 记录在此弹出）
        } else {
          // finally-try：置 state=0 → JMP L_fin_body（Task 6 接线；本任务 hasFinally 路径整体延后到 Task 6——此处结构位）
        }
        int32_t jEnd = emitJump(fs, OP_JMP, line);
        patchJump(fs, jNext);
      }
      // 全类型未中：链尾 THROW（异常在 DUP 后仍栈顶下二层？——逐子句 DUP/MATCH/JMP_IF_FALSE 弹 bool 落回原状：
      // 栈顶恒为异常值（DUP 复制后 MATCH 消 bool，未中回到 [.., exc]）✓ 链尾：
      emitOp(fs, OP_THROW, line);  // 重入 unwind（同帧记录 inCatch=true → 外搜）
      // 多子句外层循环需对每子句 jEnd 收集——endJumps 数组 MS_ARRAY_PUSH 模式（仿 compileSwitch）
    } else {
      // 裸绑定子句（必最后）：
      if (c->bindSlot >= 0) {
        localOp(fs, OP_STORE_LOCAL, c->bindSlot, line);
      } else {
        emitOp(fs, OP_POP, line);
      }
      ... 同上体编译/POP_TRY/JMP end
    }
  }
```

excTempSlot：每 catch 子句独立临时槽（`fs->nextTemp++`）存 unwound 异常值——但 STORE bind 已弹走异常值……裸 throw 需要它：**修正如上——绑定/弹除前先 DUP 存 excTemp**：

```c
        // 子句体前（命中路径）：
        emitOp(fs, OP_DUP, line);                       // [exc, exc]
        localOp(fs, OP_STORE_LOCAL, excTempSlot, line); // excTemp ← exc
        if (c->bindSlot >= 0) {
          localOp(fs, OP_STORE_LOCAL, c->bindSlot, line);
        } else {
          emitOp(fs, OP_POP, line);
        }
```

excTemp 临时槽分配随子句（catchStack push/pop 配对，槽复用经 nextTemp 生命周期——嵌套 try 各自子句独立槽 ✓）。

try 体 + 收尾:

```c
  int32_t jBodyEnd = -1;
  {  // 回填 PUSH_TRY 操作数后编译 try 体（体在 catch 段之前发射——顺序：先体后段，jumps 回填衔接）
    // 实现顺序调整：PUSH_TRY 占位 → try 体 → POP_TRY + JMP end → catchStart 段 → 回填
  }
  emitOp(fs, OP_POP_TRY, line);
  jBodyEnd = emitJump(fs, OP_JMP, line);
  // ……catch 段发射（如上）……
  // 回填：PUSH_TRY catch 操作数 → catchStart；finally 操作数 → 0（本任务）
  // end：
  for (每个 jEnd) patchJump(fs, jEnd);
  patchJump(fs, jBodyEnd);
```

（编译Stmt 分派：`case AST_TRY: compileTry(fs, n); break;`；AST_DEFER 维持 unsupported——Task 7。）

- [ ] **Step 5.5: 实现——VM OP_MATCH_CATCH/OP_PUSH_TRY 真语义**

```c
      OPCODE(OP_MATCH_CATCH) {  // <const name>：栈顶下一值 instanceof 解析类 → 压 bool（peek 不弹异常）
        READ_OPERAND(k);
        MsValue exc = vm->stack[vm->stackTop - 1];
        bool hit = false;
        if (msIsInstance(&exc)) {
          MsObjString* cn = msInternBytes(vm, consts[k].as.text.start, consts[k].as.text.len);
          MsValue cv;
          if (cn != NULL && (msObjMapGet(vm->globals, &(MsValue){MS_VAL_OBJ, {.obj = &cn->head}}, &cv) ||
                             msBuiltinLookup(vm, consts[k].as.text.start, consts[k].as.text.len, &cv))) {
            if (msIsClass(&cv)) {
              hit = msClassMroContains(((MsObjInstance*)exc.as.obj)->klass, (MsObjClass*)cv.as.obj);
            }
          }
        }
        msVmPush(vm, msValueBool(hit));
        NEXT();
      }
```

（msObjMapGet 签名以 obj_map.h 为准（MS_MAP_OK 返参形态）；globals NULL 防御。）

OP_PUSH_TRY 已在 Task 3 上线（操作数三读：两 READ_OPERAND + u8）——Task 3 版本即真语义。

- [ ] **Step 5.6: 跑测试通过 + 全量回归**

Run: `ctest --test-dir build -C Debug`
Expected: 新 7 用例 PASS（含 trace_lines 解封）；全量绿。**编译器物化器扩展回归点**：conformance .bc 快照（PUSH_TRY 新布局不影响既有指令文本——若 .bc 快照含指令尺寸重排，复查 conformance label 全绿即证）。

- [ ] **Step 5.7: Commit**

```bash
git add -A && git commit -m "✨ feat(compiler/vm): try/catch compilation with MATCH_CATCH and multi-operand jump fixup"
```

---

### Task 6: finally 状态机（编译 + VM 入口 + return 跨越）

**Files:**
- Modify: `src/compiler/compiler.c`（compileTry 补 finally 段/L_fin_pop/L_fin_body/dispatch/return 跨越链；AST_RETURN 分支改 emitReturn 走跨越链；TryCtx 栈）
- Modify: `src/vm/vm.c`（无新指令——finally VM 侧全在 msVmUnwind 既有入口；OP_RETURN defer 集成归 Task 7）
- Test: `tests/unit/test_exceptions.c`

- [ ] **Step 6.1: 写失败测试（任务书 §5.1 finally 行 + 四路径）**

```c
TEST(finally_runs_on_all_paths) {
  RunResult a = runSrc("try { print(\"a\") } finally { print(\"f\") }\nprint(\"after\")\n");
  EXPECT_STREQ(ctx, "a\nf\nafter\n", a.out);
  RunResult b = runSrc("try { throw ValueError(\"x\") } catch e { print(\"c\") } finally { print(\"f\") }\n");
  EXPECT(ctx, !b.hasError);
  EXPECT_STREQ(ctx, "c\nf\n", b.out);
  RunResult c = runSrc("try { throw ValueError(\"x\") } catch TypeError { print(\"t\") } finally { print(\"f\") }\n");
  EXPECT(ctx, c.hasError);
  EXPECT_STREQ(ctx, "f\n", c.out);  // 再抛路径 finally 先行
  RunResult d = runSrc(
      "func f() { try { throw ValueError(\"x\") } finally { print(\"f\") } }\n"
      "try { f() } catch e { print(\"outer:\" + e.msg) }\n");
  EXPECT(ctx, !d.hasError);
  EXPECT_STREQ(ctx, "f\nouter:x\n", d.out);  // 嵌套：内 finally 先于外 catch
}
TEST(finally_overrides_return) {
  RunResult r = runSrc(
      "func f() { try { return 1 } finally { return 2 } }\nprint(f())\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "2\n", r.out);
}
TEST(finally_overrides_throw) {
  RunResult r = runSrc(
      "func f() { try { throw ValueError(\"a\") } finally { throw ValueError(\"b\") } }\n"
      "try { f() } catch e { print(e.msg) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "b\n", r.out);
}
TEST(return_through_finally) {
  RunResult r = runSrc(
      "func f() { try { try { return \"deep\" } finally { print(\"in\") } } finally { print(\"out\") } }\nprint(f())\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "in\nout\ndeep\n", r.out);  // 双层 finally 链 + 值保持
}
TEST(reraise_preserves_trace) {  // 任务书 §5.1 RERAISE 行
  RunResult r = runSrc(
      "func inner() {\n    throw ValueError(\"x\")\n}\n"                // 行 2
      "func mid() { try { inner() } catch e { throw } }\n"             // 行 4 catch 内裸 throw
      "try { mid() } catch e2 { print(e2.trace[0]) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strstr(r.out, ":2:") != NULL);  // 原 throw 点行号保留（非行 4）
  EXPECT(ctx, strstr(r.out, "inner") != NULL);
}
```

- [ ] **Step 6.2: 跑测试确认失败**

Expected: FAIL（finally 语法编译 still unsupported——Task 5 版 compileTry 对 finallyBlock 非空走 compErr 占位）。

- [ ] **Step 6.3: 实现——TryCtx 栈 + compileTry finally 段**

FuncState 增:
```c
  typedef struct TryCtx {   // 编译期 try 上下文栈（文件级——置 compiler.c 内 enum/struct 区）
    bool hasFinally;
    int32_t finPopJump;   // L_fin_pop 入口跳转登记（jumps 表 idx）
    int32_t finBody;      // L_fin_body 偏移（PUSH_TRY finally 操作数回填值）
    int32_t stateSlot;    // 帧基状态槽
    int32_t excTempSlot;  // finally excTemp（unwind 入口存栈上异常）
    bool inFinallyBody;   // 正在编译 finally 体（return 链跳过本层）
  } TryCtx;
  TryCtx* tries; int32_t trySp, tryCap;   // 命名避 vm->tryStack 混淆——编译期上下文
  int32_t retTempSlot;  // return 跨越值槽（-1 未分配；函数级单槽）
```
compilerCompile/compileFuncDecl 尾 free(fs.tries)。loopDepth 联动：LoopCtx 增 `int32_t tryDepth;`（beginLoop 时记 fs->trySp）。

compileTry finally 路径全量（catch 段已有；增量）:

```c
  if (hasFinally) {
    int32_t excTempSlot = fs->nextTemp++;
    // PUSH_TRY finally 操作数 ← L_fin_body（回填）
    // try 体尾：state=0 → JMP L_fin_pop
    // L_fin_pop: POP_TRY
    // L_fin_body:（VM unwind 直入：异常已压栈、state 已写 1）
    //   LOAD state; LOAD_CONST 1; COMPARE_EQ; JMP_IF_FALSE L_nostore;
    //   STORE excTemp; POP;
    //   L_nostore: <finally body>
    //   dispatch:
    //     LOAD state; LOAD_CONST 0; COMPARE_EQ; JMP_IF_TRUE→end
    //     LOAD state; LOAD_CONST 1; COMPARE_EQ; JMP_IF_TRUE→L_reraise
    //     （state==2 → return 链：见 emitReturn）
    //     L_reraise: LOAD excTemp; THROW
  }
```

catch 子句尾（hasFinally 路径，Task 5 结构位补全）——**统一经 L_fin_pop**（唯一编译器弹出点）:
```c
        // state=0；JMP L_fin_pop（catch 命中路径记录未弹——L_fin_pop 的 POP_TRY 弹出）
        emitConstOp(fs, OP_LOAD_CONST, constInt(fs, 0), line);
        localOp(fs, OP_STORE_LOCAL, stateSlot, line);
        int32_t jFin = emitJump(fs, OP_JMP, line);  // patch 至 L_fin_pop
```

（**速查更新**：L_fin_pop = 唯一编译器弹出点，try 体正常尾/catch 体尾/return 跨越链均经它；VM 弹出仅 unwind 直入。）

emitReturn（AST_RETURN 分支重构；正确序 = 最内未执行 finally 为链首，其间 catch-only 逐层 POP_TRY）:

```c
static int32_t retTempEnsure(FuncState* fs) {
  if (fs->retTempSlot < 0) {
    fs->retTempSlot = fs->nextTemp++;
  }
  return fs->retTempSlot;
}

static void emitReturn(FuncState* fs, AstNode* n) {
  const int32_t line = n->line;
  if (n->as.exprStmt.expr != NULL) {
    compileExpr(fs, n->as.exprStmt.expr);
  } else {
    emitOp(fs, OP_LOAD_NIL, line);
  }
  // 链首：最内层 hasFinally && !inFinallyBody 的 try（return 语句正处其保护区内）
  int32_t i0 = 0;
  for (int32_t i = fs->trySp; i > 0; i--) {
    const TryCtx* t = &fs->tries[i - 1];
    if (t->hasFinally && !t->inFinallyBody) {
      i0 = i;
      break;
    }
  }
  if (i0 == 0) {
    // 无 finally 跨越：弹穿越 catch-only 记录后直返
    for (int32_t j = fs->trySp; j > 0; j--) {
      if (!fs->tries[j - 1].hasFinally) {
        emitOp(fs, OP_POP_TRY, line);
      }
    }
    emitOp(fs, OP_RETURN, line);
    return;
  }
  // 链首内层（(i0, trySp]）catch-only 逐层 POP_TRY（内层 finally-try 不存在于 i0 与 return 间——
  // 若存在则 i0 不是最内；catch-only 不含 finally 体，直接弹出语义正确）
  for (int32_t j = fs->trySp; j > i0; j--) {
    if (!fs->tries[j - 1].hasFinally) {
      emitOp(fs, OP_POP_TRY, line);
    }
  }
  localOp(fs, OP_STORE_LOCAL, retTempEnsure(fs), line);  // 值存 retTemp
  // tries[i0-1].stateSlot = 2：
  emitConstOp(fs, OP_LOAD_CONST, constInt(fs, 2), line);
  localOp(fs, OP_STORE_LOCAL, fs->tries[i0 - 1].stateSlot, line);
  int32_t j = emitJump(fs, OP_JMP, line);
  fs->tries[i0 - 1].retJumps 收集 j;  // patch 到该层 L_fin_pop（compileTry 收尾统一回填——TryCtx 增 retJumps 数组）
}
```

（TryCtx 增 `int32_t* retJumps; int32_t retJumpCount, retJumpCap;`——compileTry 退出前统一 patchJump 至 L_fin_pop 并 free。constInt = chunkAddConstInt 包装（现名核对——compiler.c 已有 `constInt`/`nameConst` 助手则复用）。）

finally dispatch 尾（state==2 分支）:

```c
    // LOAD state; LOAD_CONST 2; COMPARE_EQ; JMP_IF_FALSE L_fall;
    //   外层链：找 j < 本层且 hasFinally && !inFinallyBody 的最近层：
    //     有 → 中间 catch-only POP_TRY ×；state(外)=2；JMP 外 L_fin_pop
    //     无 → LOAD retTemp; OP_RETURN
    // L_fall:（state 异常防御）LOAD_NIL; RETURN
```

（dispatch 内嵌套 POP_TRY：外链路上 catch-only 属于本层与外层 finally 之间——编译期静态可知，逐层发射。）

break/continue 跨 finally：compileStmt 的 emitBreak/emitContinue 前置检查——路径上存在 hasFinally && !inFinallyBody 层时 `compErr "break/continue across finally is not supported yet"`（spec 记限；catch-only 穿越发 POP_TRY × (fs->trySp - loop.tryDepth) 后照常 JMP）。

- [ ] **Step 6.4: 跑测试通过 + 全量回归**

Run: `ctest --test-dir build -C Debug`
Expected: finally 族 6 用例 PASS；全量绿。

- [ ] **Step 6.5: Commit**

```bash
git add -A && git commit -m "✨ feat(compiler/vm): finally state machine with return override semantics"
```

---

### Task 7: defer（编译 + PUSH_DEFER + RETURN/unwind 集成）

**Files:**
- Modify: `src/compiler/compiler.c`（compileDefer；AST_DEFER 分派）
- Modify: `src/compiler/chunk.c`（msOpLayouts：PUSH_DEFER → OPL_U8）
- Modify: `src/vm/vm.c`（OP_PUSH_DEFER/OP_RUN_DEFERS handler；OP_RETURN 增 defers 前置）
- Test: `tests/unit/test_exceptions.c`

- [ ] **Step 7.1: 写失败测试（任务书 §5.1 defer 三行 + 风险点）**

```c
TEST(defer_lifo) {
  RunResult r = runSrc(
      "func f() {\n"
      "    defer print(\"a\")\n    defer print(\"b\")\n    defer print(\"c\")\n"
      "    print(\"body\")\n}\nf()\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "body\nc\nb\na\n", r.out);
}
TEST(defer_runs_before_catch) {  // 07 §4 原例
  RunResult r = runSrc(
      "func work() {\n    defer print(\"always\")\n    throw ValueError(\"boom\")\n}\n"
      "try { work() } catch e { print(e.str()) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "always\nValueError: boom\n", r.out);
}
TEST(defer_exception_chain) {
  RunResult r = runSrc(
      "func f() {\n"
      "    defer print(\"d1\")\n"
      "    defer func() { throw ValueError(\"in-defer\") }()\n"
      "    defer print(\"d3\")\n"
      "}\n"
      "try { f() } catch e { print(e.msg) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "d3\nd1\nin-defer\n", r.out);  // 中 defer 抛异常不阻后续；末值替换退出
}
TEST(defer_replaces_return_value) {
  RunResult r = runSrc(
      "func f() {\n    defer func() { throw ValueError(\"ov\") }()\n    return 1\n}\n"
      "try { print(f()) } catch e { print(e.msg) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ov\n", r.out);  // defer 异常替换 return 进行值
}
TEST(defer_before_upvalue_close) {  // 风险点专设：defer 闭包读帧局部（先 defers 后 closeUpvalues）
  RunResult r = runSrc(
      "func mk() {\n"
      "    var x = 41\n"
      "    defer print(\"x=\" + str(x))\n"
      "    var g = func() { x = x + 1; return x }\n"
      "    g()\n"
      "    return g\n"
      "}\n"
      "var h = mk()\nprint(h())\nprint(h())\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "x=42\n43\n44\n", r.out);  // defer 时读 x=42（g() 后）；upvalue 未闭合可继续写
}
TEST(defer_arg_snapshot) {  // 立即求值实参快照（04 §7）
  RunResult r = runSrc(
      "func f() {\n    var i = 1\n    defer print(i)\n    i = 2\n    return i\n}\nvar r = f()\nprint(r)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n2\n", r.out);  // defer 打印快照 1（注册时求值）；return 值 2
}

- [ ] **Step 7.2: 跑测试确认失败**

Expected: FAIL——defer "not supported yet"。

- [ ] **Step 7.3: 实现——compileDefer**

```c
static void compileDefer(FuncState* fs, AstNode* n) {  // T023：defer <call>（04 §7）
  const int32_t line = n->line;
  AstNode* call = n->as.exprStmt.expr;
  if (call == NULL || call->kind != AST_CALL ||
      (call->as.call.count > 0 && call->as.call.spread[call->as.call.count - 1])) {
    compErr(fs, n, 5, "defer requires a call expression without spread");
    return;
  }
  if (call->as.call.count > 254) {
    compErr(fs, n, 1, "too many arguments in defer call");
    return;
  }
  // callee + args 依序求值（立即求值快照）：
  // s.m(args) → [bound_method, args…]（GET_ATTR 物化 bound）；f(args) → [f, args…]
  if (call->as.call.callee->kind == AST_MEMBER && !isSuperRef(call->as.call.callee->as.memberExpr.obj)) {
    const AstNode* m = call->as.call.callee;
    compileExpr(fs, m->as.memberExpr.obj);
    int32_t k = nameConst(fs, m->as.memberExpr.name, m->as.memberExpr.nameLen);
    emitConstOp(fs, OP_GET_ATTR, k, line);  // 物化 bound（defer 冷路径：icSlot 恒慢）
    emitByte(fs, 0);
    for (int32_t i = 0; i < call->as.call.count; i++) {
      compileExpr(fs, call->as.call.args[i]);
    }
  } else {
    compileExpr(fs, call->as.call.callee);
    for (int32_t i = 0; i < call->as.call.count; i++) {
      compileExpr(fs, call->as.call.args[i]);
    }
  }
  emitOp(fs, OP_PUSH_DEFER, line);
  emitByte(fs, (ms_u8)call->as.call.count);
}
```

（super.f(args) 形态：GENERIC OP_CALL 路径 callee 物化同款——super 引用走既有 GET_SUPER 分支即可，无须特判。）

- [ ] **Step 7.4: 实现——VM OP_PUSH_DEFER/OP_RUN_DEFERS/OP_RETURN 集成**

```c
      OPCODE(OP_PUSH_DEFER) {  // <u8 argc>：栈顶 [callee, a1..an] → 帧 defers 表（快照）
        ms_u8 argc = code[ip++];
        MsFrame* f = &vm->frames[vm->frameCount - 1];
        if (f->defers == NULL) {
          f->defers = msObjListNew(vm);
          if (f->defers == NULL) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
        }
        bool ok = msVmPush(vm, msValueObj(&f->defers->head)) &&  // 表 root（下方 push 窗口）
                  msObjListPush(vm, f->defers, vm->stack[vm->stackTop - argc - 1]);
        for (int32_t i = 0; ok && i < argc; i++) {
          ok = msObjListPush(vm, f->defers, vm->stack[vm->stackTop - argc + i]);
        }
        vm->stackTop--;  // 弹表 root
        if (!ok) {
          RUNTIME_ERROR("RuntimeError: out of memory");
        }
        vm->stackTop -= argc + 1;  // 弹快照（已入表）
        frame = &vm->frames[vm->frameCount - 1];
        NEXT();
      }

      OPCODE(OP_RUN_DEFERS) {  // <u8 n>：显式面（n=0 = 当前帧全部）——主要调试/一致性保留
        ms_u8 n = code[ip++];
        (void)n;  // 帧出口语义由 OP_RETURN/msVmUnwind 内部统一执行；本指令 no-op 防御
        NEXT();
      }
```

OP_RETURN 改造（行 ~2041；defers 前置 + 失败替换）:

```c
      OPCODE(OP_RETURN) {
        MsValue ret = pop(vm);
        MsFrame* cur = &vm->frames[vm->frameCount - 1];
        if (cur->defers != NULL && cur->defers->count > 0) {  // T023：先 defers 后闭合 upvalue
          MsValue lastErr = msValueNil();
          if (!msRunFrameDefers(vm, vm->frameCount - 1, &lastErr)) {
            if (msIsNil(&lastErr)) {
              msVmRaiseFromSlot(vm, -1);  // OOM 兜底
            } else {
              msVmRaise(vm, &lastErr);  // defer 异常替换 return 值（trace 首抛挂——defer 内 THROW 已挂）
            }
            bool resumed = false;
            int32_t nip = 0, ntop = 0;
            msVmUnwind(vm, entry, &resumed, &nip, &ntop);  // 本帧 defers 已耗尽——unwind 不再重跑
            if (!resumed) {
              goto dispatchExit;
            }
            vm->stackTop = ntop;
            frame = &vm->frames[vm->frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = nip;
            NEXT();
          }
        }
        int32_t base = cur->base;
        msVmCloseUpvalues(vm, &vm->stack[base]);
        ... 原有弹帧续行 ...
      }
```

（msRunFrameDefers 内部对失败 defer 已清 hasError 续跑（Task 3）——RETURN 路径此处于收尾统一 raise 替换值；msVmUnwind 对该帧 defers count==0 不重跑 ✓。msVmRaise 重复 raise 场景 trace 保留（首抛已挂）✓。）

- [ ] **Step 7.5: 跑测试通过 + 全量回归**

Run: `ctest --test-dir build -C Debug`
Expected: defer 族 6 用例 PASS；全量绿。

- [ ] **Step 7.6: Commit**

```bash
git add -A && git commit -m "✨ feat(vm/defer): defer registration snapshots and frame-exit execution"
```

---

### Task 8: 生成器 try 记录迁移（YIELD 挂起/恢复/释放）

**Files:**
- Modify: `src/obj/obj_coroutine.h/.c`（MsTryPark {catchEntry, finallyEntry, savedOff, stateSlot, inCatch} 数组 + FreeData 释放）
- Modify: `src/vm/generator.c`（YIELD 挂起迁出本帧记录；RESUME 迁回；msObjCoroutineNew 初始化）
- Modify: `src/vm/vm.c`（OP_YIELD 挂起点调迁出——实际在 generator.c msVmGeneratorYield）
- Test: `tests/unit/test_exceptions.c`

- [ ] **Step 8.1: 写失败测试**

```c
TEST(generator_try_across_yield) {
  RunResult r = runSrc(
      "func g() {\n"
      "    try {\n"
      "        yield 1\n"
      "        throw ValueError(\"after\")\n"
      "    } catch e { yield \"c:\" + e.msg }\n"
      "}\n"
      "var it = g()\nprint(next(it))\nprint(next(it))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\nc:after\n", r.out);
}
TEST(generator_defer_on_exhaust) {
  RunResult r = runSrc(
      "func g() {\n    defer print(\"d\")\n    yield 1\n    yield 2\n}\n"
      "var it = g()\nprint(next(it))\nprint(next(it))\nprint(next(it))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n2\nd\nnil\n", r.out);  // RETURN 时 defers 跑；耗尽 next → nil
}
```

（next(it) 耗尽返回 nil 断言以 T017 语义为准——若耗尽报错则改断言 hasError 或 hasNext 形态；实现时核对 tests/fixtures/gen 现例。）

- [ ] **Step 8.2: 跑测试确认失败**

Expected: generator_try_across_yield FAIL（YIELD 挂起时记录残留 frameBase 旧值 → resume 后异常穿透不捕获，`c:after` 不达）；generator_defer_on_exhaust 可能已过（RETURN 正常路径 Task 7 已覆盖）——作为护栏保留。

- [ ] **Step 8.3: 实现**

obj_coroutine.h 增:
```c
typedef struct MsTryPark {   // T023：挂起帧 try 记录暂存（偏移形态）
  int32_t catchEntry, finallyEntry;
  int32_t savedOff;   // savedStackTop - frameBase
  int32_t stateSlot;
  bool inCatch;
} MsTryPark;
// MsObjCoroutine 增:
  MsTryPark* parked;  int32_t parkedCount, parkedCap;
```
obj_coroutine.c FreeData 增 `free(co->parked);`；MarkChildren 不需（纯整数）。

generator.c YIELD 挂起（msVmGeneratorYield——拷栈快照处）后迁出:
```c
  // T023：本帧 try 记录迁入协程（偏移化；vm->tryStack 相应弹除）
  MsFrame* genFrame = &vm->frames[vm->frameCount - 1];  // 挂起帧（弹帧前）
  while (vm->tryCount > 0 && vm->tryStack[vm->tryCount - 1].frameBase == genFrame->base) {
    MsTryRecord* rec = &vm->tryStack[vm->tryCount - 1];
    MsTryPark p = {rec->catchEntry, rec->finallyEntry, rec->savedStackTop - genFrame->base,
                   rec->stateSlot, rec->inCatch};
    MS_ARRAY_PUSH(co->parked, co->parkedCount, co->parkedCap, p);
    vm->tryCount--;
  }
```
（顺序保持：栈记录自顶迁即逆序入 parked——恢复时逆迁还原 LIFO。）

resume（msVmGeneratorResume 建帧后）:
```c
  for (int32_t i = co->parkedCount - 1; i >= 0; i--) {  // T023：记录迁回（新 frameBase）
    MsTryPark* p = &co->parked[i];
    MsTryRecord rec = {base, p->catchEntry, p->finallyEntry, base + p->savedOff, p->stateSlot, p->inCatch};
    MS_ARRAY_PUSH(vm->tryStack, vm->tryCount, vm->tryCap, rec);
  }
  co->parkedCount = 0;  // 归零（再次挂起重迁）
```

- [ ] **Step 8.4: 跑测试通过 + 全量回归**

Run: `ctest --test-dir build -C Debug`
Expected: 生成器 2 用例 PASS；gen 族 fixtures 全绿（T019 回归）。

- [ ] **Step 8.5: Commit**

```bash
git add -A && git commit -m "✨ feat(vm/generator): migrate try records across yield suspend and resume"
```

---

### Task 9: uncaught 彩色 traceback + fixtures 全套 + 文档收尾

**Files:**
- Create: `src/plat/plat_term.h/.c`（VT 一次性探测）
- Modify: `src/CMakeLists.txt`（plat_term 入 ms_plat；若显式列源）
- Modify: `tools/ms.c`（runCmd uncaught 分支：curExc 存在 → traceback 打印）
- Create: `tests/fixtures/exception/{basics,defer_unwind,finally_paths,traceback,custom_error,err_mapping}.ms` + 侧车
- Modify: `docs/tasks/T023-exceptions-defer.md`（状态 ✅ + DoD 勾选 + break/continue 跨 finally 限制备注）
- Modify: `docs/tasks/README.md`（总表 T023 行 ✅）
- Test: 全量

- [ ] **Step 9.1: 写失败 fixtures（先落盘 .ms + 期望侧车）**

`tests/fixtures/exception/basics.ms`（07 §1 逐字）:
```ms
try {
    throw ValueError("bad input: ${-1}")
} catch e {
    print(e.str())          // ValueError: bad input: -1
}
try { risky() } catch ValueError, TypeError { print("vt") } catch e { print("all") }
func risky() { throw TypeError("r") }
```
basics.out:
```
ValueError: bad input: -1
vt
```
（`risky()` 定义在使用后——ms 顶层 DEF_GLOBAL 时序：函数声明经 var 风格提升？**ms 语义按序执行**——risky 定义移文件首。落盘版调整序：定义在前。）

`defer_unwind.ms`（07 §4 原例 + 资源惯用法 io 伪句柄版）:
```ms
func work() {
    defer print("always")
    throw ValueError("boom")
}
try { work() } catch e { print(e.str()) }

class Handle {
    var closed = false
    func close() { this.closed = true; print("closed") }
}
func use() {
    var h = Handle()
    defer h.close()
    print("using")
    return h
}
var h2 = use()
print(h2.closed)
```
defer_unwind.out:
```
always
ValueError: boom
using
closed
false
```

`finally_paths.ms`:
```ms
func a() { try { print("a-try") } finally { print("a-fin") } }
func b() { try { throw ValueError("b") } catch e { print("b-catch") } finally { print("b-fin") } }
func c() { try { throw ValueError("c") } catch TypeError { print("never") } finally { print("c-fin") } }
func d() {
    try {
        try { throw ValueError("d") } finally { print("d-in") }
    } catch e { print("d-outer:" + e.msg) } finally { print("d-out") }
}
func e() { try { return 1 } finally { return 2 } }
a()
b()
try { c() } catch e { print("c-prop:" + e.msg) }
d()
print(e())
```
finally_paths.out:
```
a-try
a-fin
b-catch
b-fin
c-fin
c-prop:c
d-in
d-outer:d
d-out
2
```

`custom_error.ms`:
```ms
class AppError : Error {
    func __init__(msg, code) { this.msg = msg; this.code = code }
}
func fail(code) { throw AppError("app-" + str(code), code) }
try {
    fail(7)
} catch AppError e {
    print(e.msg)
    print(e.code)
    print(isinstance(e, Error))
} catch e {
    print("wrong")
}
```
custom_error.out:
```
app-7
7
true
```
（`catch AppError e`——带绑定类型子句语法核对：07 §1 类型子句绑定形如 `catch ValueError e`? 原文 "类型子句的 e 绑定可选：`catch ValueError { }`（不需要异常对象时）"——绑定形应为 `catch ValueError e {}`。核对 parser.c 单 ID 解析：`catch AppError e` 双 token = 类型+绑定 ✓ T008 已支持。）

`err_mapping.ms`:
```ms
func d() { try { print(1 / 0) } catch e { print(e.str()) } }
func k() { var m = {}; try { print(m["x"]) } catch e { print(e.str()) } }
func i() { var l = [1]; try { print(l[5]) } catch e { print(e.str()) } }
d()
k()
i()
```
err_mapping.out（KeyError/IndexError 消息文本以现仓实际为准——`KeyError: 'x'` / `IndexError: index out of range` 类；实现时跑 `ms` 实测对齐 .out）:
```
ZeroDivisionError: division by zero
KeyError: <实测>
IndexError: <实测>
```

`traceback.ms`:
```ms
func deep() {
    throw ValueError("deep boom")
}
func mid() {
    deep()
}
mid()
```
traceback.code: `1`
traceback.err（首行针）: `ValueError: deep boom`
traceback.out: （空——stderr 全量）

- [ ] **Step 9.2: 跑 fixtures 确认失败**

Run: `cmake --build build --config Debug; ctest --test-dir build -C Debug -L fixture`
Expected: exception 族 FAIL（traceback 打印未实现/消息未对齐）。

- [ ] **Step 9.3: 实现——plat_term + ms.c traceback 打印**

`src/plat/plat_term.h`:
```c
// 终端色彩能力一次性探测（T023，07 §3）：VT 可用且非 NO_COLOR 且 stderr 是 TTY → true
#ifndef INCLUDE_MS_PLAT_PLAT_TERM_H_
#define INCLUDE_MS_PLAT_PLAT_TERM_H_
#include <stdbool.h>
bool msPlatColorsEnabled(void);  // 进程级缓存（首次调用探测）
#endif
```
`plat_term.c`: Windows `GetStdHandle(STD_ERROR_HANDLE)` + `GetConsoleMode` 试置 `ENABLE_VIRTUAL_TERMINAL_PROCESSING` 后复原（探测不改变用户终端状态——置后即复原文值）；POSIX `isatty(2)`；`getenv("NO_COLOR")` 非空即 false。（CMake ms_plat 源表追加——grep src/CMakeLists.txt plat_time.c 所在列表。）

tools/ms.c runCmd uncaught 分支改:
```c
      if (vm.hasError) {
        if (!msIsNil(&vm.curExc) && msIsInstance(&vm.curExc)) {
          printUncaught(&vm, path, src);  // T023：彩色 traceback（首行 file:line: TypeName: msg 兼容）
        } else {
          fprintf(stderr, "%s:%d: %s\n", path, vm.errLine > 0 ? vm.errLine : 0, vm.errMsg);
        }
        exitCode = strncmp(vm.errMsg, "SyntaxError:", 12) == 0 ? 3 : 1;
      }
```

`printUncaught`（tools/ms.c 静态函数）:
```c
// T023：uncaught traceback（07 §3 / 20 §1 风格）：
//   <file>:<line>: <TypeName: msg>            ← 首行（.err 针兼容）
//   Traceback (most recent call last):
//     at <fn> (<file>:<line>)                 ← e.trace 逐帧（throw 点在前）
//   <源码行原文>
//   <tab 展开对齐的 ^ 指示行>
// 彩色：文件:行 蓝、消息 红、^ 绿（NO_COLOR/非 VT 纯文本）
static void printUncaught(MsVM* vm, const char* path, const char* src) {
  MsObjInstance* inst = (MsObjInstance*)vm->curExc.as.obj;
  MsValue trace;
  bool hasTrace = msShapeFieldGet(inst, <intern "trace">, &trace);  // 实现经 class_ops API
  ... 取 msg / str 形态文本（msExcStrForm 或 msValueStrForm）；
  行号 = 首帧 "file:line:fn" 解析或 vm.errLine 兜底；
  fprintf(stderr, "%s%s:%d:%s %s%s%s\n", ..., msg);
  fprintf(stderr, "Traceback (most recent call last):\n");
  逐帧 fprintf(stderr, "  at %.*s (%.*s)\n", ...);
  源码行提取：src 内按行号定位（LF 已归一）+ 下一行 '^'（列偏移 = errLine? 指示整行宽度 min(len, 40) 或 throw 列——throw 列不可得时指示至行尾）；
  ANSI 码经 msPlatColorsEnabled() 门控。
}
```

（trace 首行解析行号：`e.trace` 元素 "file:line:fn" 字符串——末段冒号前数字；或 vm.errLine（raise 时已写）。源码行定位用 src 缓冲逐行扫描。^ 指示：`throw` 关键字列——本任务取整行长度指示（简化，DoD 只求"指示"存在）；文件宽 >80 截断省略。）

- [ ] **Step 9.4: fixtures 对齐 + 全量回归**

Run: `python run_tests.py tests/fixtures/exception --update`（或手工实测对齐 .out——err_mapping 实测消息、traceback.err 首行核对）
再: `ctest --test-dir build -C Debug`
Expected: 全绿（173 基线 + 新增 fixture/unit）。NO_COLOR 门控：test_runner 子进程非 TTY → 纯文本路径恒走——traceback.err 针无 ANSI 码 ✓（CTest 环境 stderr 重定向非终端）。

- [ ] **Step 9.5: 文档收尾**

- `docs/tasks/T023-exceptions-defer.md`：头部状态 → ✅；DoD 六项勾选 `[x]`；§6 备注追加："break/continue 跨 finally 暂不支持（编译错'break/continue across finally is not supported yet'）——后续任务或 T037 前补齐；defer 不支持 `*spread` 尾参"
- `docs/tasks/README.md` 总表：`| T023 | 异常系统与 defer | ... | ✅ |`
- 07 文档 §1-§5 示例逐字核对（basics/defer_unwind golden 即证）

- [ ] **Step 9.6: 全量最终验证**

Run: `cmake --build build --config Debug; ctest --test-dir build -C Debug --output-on-failure`
Expected: 100% tests passed, 0 failed。

- [ ] **Step 9.7: Commit**

```bash
git add -A && git commit -m "✨ feat(tools): uncaught traceback with color and exception fixtures; T023 complete"
```

---

## 自审记录（writing-plans Self-Review）

1. **Spec 覆盖**：类树（T1）/构造-str-repr（T2）/raise-unwind-trace（T3）/错误槽全量切换（T4）/catch（T5）/finally 状态机+覆盖（T6）/defer+upvalue 顺序（T7）/生成器迁移（T8）/uncaught 彩色+DoD 文档（T9）——spec §2.1-2.5 与 DoD 六项全映射。spec §2.3 "catch 裸绑定复核不改判" 落在 T5（保持裸绑定语义）✓。
2. **占位扫描**：`<实测>` 仅 err_mapping.out 两行（以仓内实际消息为准的显式对齐步骤 Step 9.4 收口）；无 TBD/TODO 型空洞。
3. **类型一致性**：MsTryRecord 五字段贯穿（T1 定义/T3 unwind/T8 迁移偏移化 MsTryPark）；msExcClassByName 带 vm 参数（T1 定义 = T3/T5 使用）；OP_PUSH_TRY 三操作数（T1 布局预告/T3 handler/T5 布局表 OPL_JUMP_JUMP_U8）一致；catchStack/catchSp 命名统一（T3 引入 catchDepth2 已改 catchSp）。



