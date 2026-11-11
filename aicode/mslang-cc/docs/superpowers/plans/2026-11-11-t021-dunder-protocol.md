# T021 dunder 全协议实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 实现 ms 语言全部 dunder 协议（运算/等价序/hash/字符串形态/容器/迭代/调用），出口为 roadmap 期 5 完成（06 文档用例全过）。

**Architecture:** 新增 `src/vm/dunder.c/.h` 作为唯一协议分派面（实例慢路径 + vm-ful map/set 探测）；纯函数面 `msObjMap*/msValueHash/msValueEqual` 原样保留（内部字符串键表永不遇实例）。设计规格：`docs/superpowers/specs/2026-11-11-t021-dunder-protocol-design.md`。

**Tech Stack:** C11（MSVC /W4 /WX + GCC/Clang 双编译）、CMake + CTest、既有 test_harness 断言宏与 golden 跑器（fixtures glob 自动注册）。

**纪律（全程适用）：**
- 每个 Task 走 红→绿→提交；提交格式 `<gitmoji> <type>(<scope>): <message>`。
- 构建命令统一：`cmake --build build --config Debug`；测试 `ctest --test-dir build -C Debug -R <pattern> --output-on-failure`。
- 所有新文本文件 UTF-8 无 BOM、LF、无尾随空白；C 代码遵循 `docs/language/28-style-c.md`。
- 基线：161 测试全绿（Worktree `.worktrees/t021-dunder-protocol`，分支 `feature/t021-dunder-protocol`）。
- GC/再入总纪律（设计规格 §3）：dunder 调用统一经 `msDunderInvoke`（inst 先压栈 root 再 intern/调用）；跨 `__eq__/__hash__` 调用不持 slots 槽指针；vm-ful map 探测快照失守自动重启。

**文件结构（最终态）：**

| 文件 | 动作 | 职责 |
|------|------|------|
| `src/vm/dunder.h/.c` | 新增 | 协议分派面：三态枚举、invoke/find、算术/一元/等价/有序/hash、vm-ful map/set |
| `src/vm/vm.c` | 修改 | OP_BINARY/UNARY/COMPARE/IN/GET_INDEX/SET_INDEX/BUILD_MAP/BUILD_SET/CALL/FOR_ITER 慢路径接入 |
| `src/vm/value.c` | 修改 | 实例 str/repr 形态、默认形态带地址、形态函数防再入、vm-ful 深相等族 |
| `src/vm/builtins.c` | 修改 | len/hash/next/callable 实例路径（str/repr/iter 经 value.c/obj_iter.c 自动获得） |
| `src/obj/obj_iter.c` | 修改 | msIterFromValue 实例 `__iter__` 分支 |
| `src/obj/obj_map.c/.h` | 修改 | mapRehash/mapEnsureRoom 去-static 导出（dunder 复用，防复制漂移） |
| `tests/unit/test_dunder.c` | 新增 | 任务表 11 行用例（runSrc 脚本断言为主 + C 直构三态） |
| `tests/fixtures/dunder/*.ms` | 新增 | vector/iterable/container_cls/call_callable/no_reflect/derive_cmp/str_fallback/deep_eq |
| `CMakeLists.txt`、`tests/CMakeLists.txt` | 修改 | 注册 dunder.c 与 test_dunder |
| `docs/tasks/T021-dunder-protocol.md`、`docs/tasks/README.md` | 修改 | 状态 ⬜→✅（Task 9） |

**任务总览：** Task 1 骨架+invoke+str/repr 形态 → Task 2 算术/位/一元 → Task 3 vm-ful 深相等 → Task 4 hash+vm-ful map/set → Task 5 有序推导 → Task 6 容器协议 → Task 7 迭代协议 → Task 8 调用协议 → Task 9 DoD 终验+状态。

---

### Task 1: dunder 模块骨架 + invoke/find + 实例 str/repr 形态

**Files:**
- Create: `src/vm/dunder.h`、`src/vm/dunder.c`
- Modify: `src/vm/value.c`（strFormDepth/reprFormDepth 实例分支、instanceForm、形态函数防再入）
- Modify: `CMakeLists.txt`（追加 dunder.c）、`tests/CMakeLists.txt`（注册 test_dunder）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/str_fallback.ms` + `.out`

- [ ] **Step 1: 写失败测试（测试文件 + 注册）**

`tests/unit/test_dunder.c`（骨架：runSrc 驱动复制自 test_class.c 同款，仅换文件头注释）：

```c
// T021：dunder 全协议单测——str/repr 形态、运算符慢路径、等价序、hash/容器/迭代/调用协议
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "binder/binder.h"
#include "compiler/chunk.h"
#include "compiler/compiler.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "test_harness.h"
#include "vm/dunder.h"
#include "vm/vm.h"

// 执行驱动（同 test_class.c）：scan → parse → bind → compile → run（stdout 捕获 tmpfile）
typedef struct RunResult {
  char* out;
  bool compileOk;
  bool hasError;
  char err[240];
  int32_t errLine;
} RunResult;

static char* slurpTmp(FILE* f) {
  fflush(f);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* buf = malloc((size_t)len + 1);
  size_t got = fread(buf, 1, (size_t)len, f);
  buf[got] = '\0';
  fclose(f);
  return buf;
}

static RunResult runSrc(const char* src) {
  RunResult r = {NULL, false, false, "", -1};
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "t.ms", &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod != NULL) {
    Binder b;
    binderInit(&b, &arena, "t.ms", &diags);
    binderBind(&b, mod);
    binderDestroy(&b);
    Chunk c;
    if (compilerCompile(mod, &c, "t.ms", &diags)) {
      r.compileOk = true;
      MsVM vm;
      msVmInit(&vm);
      FILE* f = tmpfile();
      vm.out = f;
      msVmRun(&vm, &c);
      r.hasError = vm.hasError;
      snprintf(r.err, sizeof(r.err), "%s", vm.errMsg);
      r.errLine = vm.errLine;
      r.out = slurpTmp(f);
      msVmFree(&vm);
      chunkFree(&c);
    }
  }
  astArenaDestroy(&arena);
  if (r.out == NULL) {
    r.out = calloc(1, 1);
  }
  return r;
}

TEST(strReprFallback) {  // __str__ 未定义回落 __repr__（06 §5）；都未定义默认形态带地址
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __repr__() -> \"P(${this.x})\"\n"
      "}\n"
      "print(str(P(7)))\n"
      "print(repr(P(7)))\n"
      "print(\"interp ${P(8)}\")\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "P(7)\nP(7)\ninterp P(8)\n", r.out);
}

TEST(strDefaultForm) {  // 无 __str__/__repr__ → <Name instance at 0x...>（06 §5）
  RunResult r = runSrc(
      "class Q {\n"
      "    func __init__(x) { this.x = x }\n"
      "}\n"
      "print(str(Q(1)))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strncmp("<Q instance at 0x", r.out, 17) == 0);
}

TEST(reprNotUsedByStrWhenBoth) {  // 两者齐备：str 走 __str__、repr 走 __repr__
  RunResult r = runSrc(
      "class R {\n"
      "    func __str__() -> \"S\"\n"
      "    func __repr__() -> \"RP\"\n"
      "}\n"
      "print(str(R()))\n"
      "print(repr(R()))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "S\nRP\n", r.out);
}

TEST(strMustReturnString) {  // __str__ 返回非 string → TypeError
  RunResult r = runSrc(
      "class T {\n"
      "    func __str__() -> 1\n"
      "}\n"
      "print(str(T()))\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  EXPECT(ctx, strstr(r.err, "__str__") != NULL);
}

int main(void) {
  TestCtx ctx = {0};
  strReprFallback(&ctx);
  strDefaultForm(&ctx);
  reprNotUsedByStrWhenBoth(&ctx);
  strMustReturnString(&ctx);
  if (ctx.failures > 0) {
    fprintf(stderr, "dunder: %d failure(s)\n", ctx.failures);
    return 1;
  }
  return 0;
}
```

`tests/CMakeLists.txt` 末尾追加：

```cmake
ms_add_test(dunder ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T021 dunder 协议
```

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：编译失败（`vm/dunder.h` 不存在）。

- [ ] **Step 3: 写 dunder.h（完整首版）**

`src/vm/dunder.h`：

```c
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
bool msDunderFind(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen, MsValue* outMethod);

// 调用实例 dunder 方法（argv 不含接收者）；GC 纪律：inst 先压栈 root 再 intern/调用（设计 §3）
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
```

- [ ] **Step 4: 写 dunder.c 首版（find/invoke 实现）**

`src/vm/dunder.c`：

```c
// dunder 协议分派实现（T021）：面契约见 dunder.h。
// GC 纪律（设计 §3）：inst 先压栈 root 再做任何可分配操作（intern 首次分配可触发 GC）；
// 非 moving GC 下 C 局部 MsValue 跨调用稳定，但对象存活性依赖栈 root
#include "vm/dunder.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "obj/obj_bigint.h"
#include "vm/class_ops.h"

// 错误槽快捷（不覆盖已置错误）
static void duErr(MsVM* vm, const char* fmt, ...) {
  if (vm->hasError) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(vm->errMsg, sizeof(vm->errMsg), fmt, ap);
  va_end(ap);
  vm->hasError = true;
}

bool msDunderFind(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                  MsValue* outMethod) {
  MsObjString* n = msInternBytes(vm, name, (int32_t)nameLen);  // 永久代：命中纯哈希无分配
  if (n == NULL) {
    duErr(vm, "RuntimeError: out of memory");
    return false;
  }
  MsValue m;
  bool isMethod;
  if (!msInstanceFindAttr(inst, n, &m, &isMethod) || !isMethod || !msIsCallableObj(&m)) {
    return false;  // 字段/静态值命中不算 dunder（06 §5）
  }
  *outMethod = m;
  return true;
}

MsDuStatus msDunderInvoke(MsVM* vm, const MsObjInstance* inst, const char* name, size_t nameLen,
                          const MsValue* argv, int32_t argc, MsValue* out) {
  if (!msVmPush(vm, msValueObj((MsObj*)inst))) {  // inst 先落栈 root（intern/调用窗口内可达）
    return MS_DU_ERR;  // StackOverflow 槽已置
  }
  MsValue m;
  if (!msDunderFind(vm, inst, name, nameLen, &m)) {
    vm->stackTop--;
    return vm->hasError ? MS_DU_ERR : MS_DU_MISS;  // OOM 复现为 ERR
  }
  MsValue args2[4];  // dunder 实参 ≤ 2（receiver + 2）；防御上限 3
  args2[0] = vm->stack[vm->stackTop - 1];
  int32_t n = argc < 3 ? argc : 3;
  for (int32_t i = 0; i < n; i++) {
    args2[i + 1] = argv[i];
  }
  bool ok = msVmCallValue(vm, &m, args2, n + 1, out);  // callee/argv 压栈即 root（call.c 契约）
  vm->stackTop--;  // 弹 root 槽（结果已物化 *out / 错误槽已置）
  return ok ? MS_DU_OK : MS_DU_ERR;
}
```

`CMakeLists.txt` 在 `target_sources(ms_vm PRIVATE src/vm/class_ops.c)` 行后追加：

```cmake
# T021：dunder 协议分派面（慢路径 + hash/eq/形态/迭代/调用协议）
target_sources(ms_vm PRIVATE src/vm/dunder.c)
```

- [ ] **Step 5: value.c 实例形态接入（str/repr/默认形态）**

`src/vm/value.c`：`#include` 区追加 `#include "vm/dunder.h"`（在现有 vm 头之后按字母序）。`classForm`（488-496 行）之后新增：

```c
// 实例默认形态（T021，06 §5）：<ClassName instance at 0x...>；截断钳制同 classForm
static MsObjString* instanceForm(MsVM* vm, const MsObjInstance* inst) {
  char buf[96];
  const MsObjClass* c = inst->klass;
  int len = snprintf(buf, sizeof(buf), "<%.*s instance at %p>", (int)c->name->byteLen, c->name->bytes,
                     (const void*)inst);
  if (len < 0 || len >= (int)sizeof(buf)) {
    len = (int)sizeof(buf) - 1;
  }
  return msObjStringNew(vm, buf, len);
}

// dunder 形态返回值校验：非 string → TypeError 槽置 + NULL（沿 form NULL+hasError 收口契约）
static MsObjString* instFormResult(MsVM* vm, const MsObjInstance* inst, const char* who,
                                   const MsValue* r) {
  if (!msIsString(r)) {
    const MsObjClass* c = inst->klass;
    snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: %s of %.*s must return a string", who,
             (int)c->name->byteLen, c->name->bytes);
    vm->hasError = true;
    return NULL;
  }
  return (MsObjString*)r->as.obj;
}

// 实例形态（T021，06 §5）：str 侧 __str__ → __repr__ → 默认；repr 侧仅 __repr__ → 默认。
// v 由调用方持有处 root（既有形态纪律）；__str__/__repr__ 调用经 msDunderInvoke 自 root
static MsObjString* instanceStrForm(MsVM* vm, const MsObjInstance* inst, bool strSide) {
  MsValue r;
  if (strSide) {
    MsDuStatus du = msDunderInvoke(vm, inst, "__str__", 7, NULL, 0, &r);
    if (du == MS_DU_ERR) {
      return NULL;  // 槽已置
    }
    if (du == MS_DU_OK) {
      return instFormResult(vm, inst, "__str__", &r);
    }
  }
  MsDuStatus du = msDunderInvoke(vm, inst, "__repr__", 8, NULL, 0, &r);
  if (du == MS_DU_ERR) {
    return NULL;
  }
  if (du == MS_DU_OK) {
    return instFormResult(vm, inst, "__repr__", &r);
  }
  return instanceForm(vm, inst);
}
```

`strFormDepth` 中实例分支（649-654 行）替换为：

```c
    if (v->as.obj->type == MS_OBJ_INSTANCE) {  // T021：__str__ → __repr__ → 默认形态
      const MsObjInstance* inst = (const MsObjInstance*)v->as.obj;
      if (inst->klass != NULL && inst->klass->name != NULL) {
        return instanceStrForm(vm, inst, true);
      }
    }
```

`reprFormDepth` 中实例分支（695-700 行）替换为：

```c
    if (v->as.obj->type == MS_OBJ_INSTANCE) {  // T021：repr 侧不走 __str__（06 §5）
      const MsObjInstance* inst = (const MsObjInstance*)v->as.obj;
      if (inst->klass != NULL && inst->klass->name != NULL) {
        return instanceStrForm(vm, inst, false);
      }
    }
```

`classForm` 的 `isInstance` 分支随之恒不可达——将 `classForm` 签名收窄为仅类形态（删除 `isInstance` 参数与实例分支，`strFormDepth`/`reprFormDepth` 类分支改 `classForm(vm, c)`），避免死代码。

- [ ] **Step 6: 形态函数防再入（元素 `__repr__` 可变容器）**

`seqForm`（508-546 行）阶段一/阶段二循环替换为按下标重取（items 指针与 count 不跨元素调用持有）：

```c
  int32_t startTop = vm->stackTop;
  int32_t count0 = count;  // 快照仅作上界：元素 form 内可变容器（T021 __repr__ 再入）
  for (int32_t i = 0; i < count0; i++) {
    const MsValue* item =
        isTuple ? &((const MsObjTuple*)v->as.obj)->items[i] : &((const MsObjList*)v->as.obj)->items[i];
    if (i >= (isTuple ? ((const MsObjTuple*)v->as.obj)->count : ((const MsObjList*)v->as.obj)->count)) {
      break;  // 容器被缩短：以现 count 为准
    }
    MsObjString* f = reprFormDepth(vm, item, depth + 1);
    if (f == NULL || !msVmPush(vm, msValueObj(&f->head))) {
      return NULL;  // OOM；或 push 置 StackOverflow 槽（hasError 已真）
    }
  }
  int32_t pushed = vm->stackTop - startTop;  // 实际产出数（容器再入后可少于 count0）
  FormBuf b = {NULL, 0, 0};
  bool ok = formAppend(&b, open, (int32_t)strlen(open));
  for (int32_t i = 0; ok && i < pushed; i++) {
    const MsObjString* f = (const MsObjString*)vm->stack[startTop + i].as.obj;
    ok = (i == 0 || formAppend(&b, ", ", 2)) && formAppend(&b, f->bytes, (int32_t)f->byteLen);
  }
  if (ok && trailingComma && pushed == 1) {
    ok = formAppend(&b, ",", 1);  // 单元素 tuple：close 前尾随逗号（`(1,)` 无空格）
  }
```

（`count`/`items` 局部快照行 511-521 保留——`isTuple` 判定仍用；阶段二其余行不动。）`mapForm`（566-584 行）两处循环同理：阶段一每槽 `reprFormDepth` 后 push；阶段二以 `pushed = (vm->stackTop - startTop) / 2` 为界、仅按下标读 `vm->stack[startTop + i*2(+1)]`（不再重走 seq 链）。`setForm`（603-614 行）同 mapForm 单列版。三处均在阶段二循环结束后保留 `vm->stackTop = startTop` 收口行。

- [ ] **Step 7: 构建 + 跑测试确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：4 用例 PASS。

- [ ] **Step 8: golden fixture**

`tests/fixtures/dunder/str_fallback.ms`：

```ms
class Point {
    var x, y

    func __init__(x, y) {
        this.x = x
        this.y = y
    }

    func __repr__() -> "Point(${this.x}, ${this.y})"
}

class Bare {
    func __init__() {}
}

print(str(Point(1, 2)))
print(repr(Point(3, 4)))
var b = Bare()
print(str(b) is str(b))
print(str(b) != "Bare()")
```

`tests/fixtures/dunder/str_fallback.out`：

```text
Point(1, 2)
Point(3, 4)
false
true
```

（默认形态每次新串 → `is` false；且不等于空构造形态。）

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_str_fallback --output-on-failure
```

预期 PASS。跑全量 `ctest --test-dir build -C Debug` 预期 165 全绿（161 + 4 单测；fixture 计入后以实际枚举数为准，0 失败）。

- [ ] **Step 9: 提交**

```powershell
git add src/vm/dunder.h src/vm/dunder.c src/vm/value.c CMakeLists.txt tests/CMakeLists.txt tests/unit/test_dunder.c tests/fixtures/dunder/str_fallback.ms tests/fixtures/dunder/str_fallback.out
git commit -m "✨ feat(vm/dunder): protocol face with __str__/__repr__ forms"
```

---

### Task 2: 算术/位/一元慢路径（`__add__` 族 / `__neg__` / `__invert__`）

**Files:**
- Modify: `src/vm/dunder.c`（msDunderBinary/msDunderUnary）
- Modify: `src/vm/vm.c`（arithBinary 末段、OP_UNARY_NEG、OP_UNARY_INVERT）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/no_reflect.ms` + golden

- [ ] **Step 1: 写失败测试（test_dunder.c 追加用例 + main 注册）**

```c
TEST(binaryAddSub) {  // Vector 标准样例（任务表 1 行）；03 §6 映射
  RunResult r = runSrc(
      "class Vector {\n"
      "    func __init__(x, y) { this.x = x; this.y = y }\n"
      "    func __repr__() -> \"Vector(${this.x}, ${this.y})\"\n"
      "    func __add__(o) -> Vector(this.x + o.x, this.y + o.y)\n"
      "    func __sub__(o) -> Vector(this.x - o.x, this.y - o.y)\n"
      "    func __mul__(k) -> Vector(this.x * k, this.y * k)\n"
      "}\n"
      "print(Vector(1, 2) + Vector(3, 4))\n"
      "print(Vector(5, 5) - Vector(1, 2))\n"
      "print(Vector(2, 3) * 3)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "Vector(4, 6)\nVector(4, 3)\nVector(6, 9)\n", r.out);
}

TEST(noReflectNumericLeft) {  // 1 + v：数值侧永不调实例 dunder → TypeError（03 §6）
  RunResult r = runSrc(
      "class V {\n"
      "    func __add__(o) -> 99\n"
      "}\n"
      "var x = 1 + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}

TEST(noReflectStringLeft) {  // "a" + v：左 string 无 dunder、右实例 → TypeError（无反射）
  RunResult r = runSrc(
      "class V {\n"
      "    func __add__(o) -> 99\n"
      "}\n"
      "var x = \"a\" + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}

TEST(instanceNoDunder) {  // 左实例无 __add__ → TypeError（非静默）
  RunResult r = runSrc(
      "class V {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var x = V() + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}

TEST(unaryNegInvert) {  // __neg__ / __invert__（03 §6 一元）
  RunResult r = runSrc(
      "class Num {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __neg__() -> Num(-this.v)\n"
      "    func __invert__() -> Num(~this.v)\n"
      "    func __repr__() -> \"Num(${this.v})\"\n"
      "}\n"
      "print(-Num(5))\n"
      "print(~Num(5))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "Num(-5)\nNum(-6)\n", r.out);
}

TEST(bitwiseDunders) {  // & | ^ << >>（03 §6 位族）
  RunResult r = runSrc(
      "class B {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __and__(o) -> B(this.v & o.v)\n"
      "    func __or__(o) -> B(this.v | o.v)\n"
      "    func __xor__(o) -> B(this.v ^ o.v)\n"
      "    func __shl__(o) -> B(this.v << o.v)\n"
      "    func __shr__(o) -> B(this.v >> o.v)\n"
      "    func __repr__() -> \"B(${this.v})\"\n"
      "}\n"
      "print(B(6) & B(3))\nprint(B(6) | B(3))\nprint(B(6) ^ B(3))\n"
      "print(B(1) << B(3))\nprint(B(-8) >> B(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "B(2)\nB(7)\nB(5)\nB(8)\nB(-4)\n", r.out);
}
```

`main` 中按序追加调用行：`binaryAddSub(&ctx); noReflectNumericLeft(&ctx); noReflectStringLeft(&ctx); instanceNoDunder(&ctx); unaryNegInvert(&ctx); bitwiseDunders(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：新增 6 用例 FAIL（TypeError / 输出不匹配），原 4 用例 PASS。

- [ ] **Step 3: dunder.c 实现 binary/unary**

在 `msDunderInvoke` 之后追加：

```c
// 算术/位 dunder 名（MsDuOp 序；03 §6 映射表）
static const char* kBinaryDunderNames[] = {"__add__",  "__sub__",   "__mul__", "__truediv__",
                                           "__mod__",  "__pow__",   "__and__", "__or__",
                                           "__xor__",  "__shl__",   "__shr__"};

MsDuStatus msDunderBinary(MsVM* vm, MsDuOp op, const MsValue* a, const MsValue* b, MsValue* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;  // 左非实例（含右实例）：无反射，调用方报 TypeError（03 §6）
  }
  const char* name = kBinaryDunderNames[op];
  return msDunderInvoke(vm, (const MsObjInstance*)a->as.obj, name, strlen(name), b, 1, out);
}

MsDuStatus msDunderUnary(MsVM* vm, bool invert, const MsValue* a, MsValue* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;
  }
  const char* name = invert ? "__invert__" : "__neg__";
  return msDunderInvoke(vm, (const MsObjInstance*)a->as.obj, name, strlen(name), NULL, 0, out);
}
```

（strlen 编译期常量长度——保持与调用点字面量一致即可，MSVC /W4 无警告。）

- [ ] **Step 4: vm.c 接线**

`#include` 区追加 `#include "vm/dunder.h"`。`BinArith` 枚举（195 行）后追加映射表：

```c
// T021：BinArith → dunder 算符（同序显式表，防枚举漂移）
static const MsDuOp kBinArithToDu[] = {MS_DU_OP_ADD,    MS_DU_OP_SUB,      MS_DU_OP_MUL,
                                       MS_DU_OP_DIV,    MS_DU_OP_MOD,      MS_DU_OP_POW,
                                       MS_DU_OP_BIT_AND, MS_DU_OP_BIT_OR,  MS_DU_OP_BIT_XOR,
                                       MS_DU_OP_SHL,    MS_DU_OP_SHR};
```

`arithBinary` 末段（462 行 `TypeError: unsupported operand types` 之前）插入：

```c
  if (a.kind == MS_VAL_OBJ && a.as.obj->type == MS_OBJ_INSTANCE) {  // T021 慢路径：左实例 dunder
    MsValue r;
    MsDuStatus du = msDunderBinary(vm, kBinArithToDu[k], &a, &b, &r);
    if (du == MS_DU_OK) {
      *out = r;
      return true;
    }
    if (du == MS_DU_ERR) {
      return false;  // 槽已置
    }
    // MISS：左实例无该 dunder → 落入下方通用 TypeError（措辞含 instance）
  }
```

`OP_UNARY_NEG`（985 行）`else if (msIsBigint(&a))` 分支之后、最终 `else` 之前插入：

```c
        } else if (msIsInstance(&a)) {  // T021：__neg__
          MsValue r;
          MsDuStatus du = msDunderUnary(vm, false, &a, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            msVmPush(vm, r);
            NEXT();
          }
          RUNTIME_ERROR("TypeError: unary '-' requires a numeric operand, got '%s'", msValueTypeName(&a));
```

`OP_UNARY_INVERT`（1020 行）同位置插入同构分支（`true` 传 invert，错误措辞 `"'~' requires int or bigint operand, got '%s'"`）。

- [ ] **Step 5: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 10 用例 PASS；全量 0 失败。

- [ ] **Step 6: golden fixture（no_reflect）**

`tests/fixtures/dunder/no_reflect.ms`：

```ms
class V {
    func __init__(n) { this.n = n }

    func __repr__() -> "V(${this.n})"

    func __add__(o) -> V(this.n + o.n)
}

var v = V(1)
print(v + V(2))
print(v + 3)
print(3 + v)
```

`tests/fixtures/dunder/no_reflect.out`：

```text
V(3)
V(4)
```

`tests/fixtures/dunder/no_reflect.code`：内容 `1`（无换行）。
`tests/fixtures/dunder/no_reflect.err`：内容 `TypeError: unsupported operand types for '+'`。

（第三行 `3 + v` 运行时 TypeError：stderr 命中 needle、退出码 1；.out 为前两行 print。）

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_no_reflect --output-on-failure
```

- [ ] **Step 7: 提交**

```powershell
git add src/vm/dunder.c src/vm/vm.c tests/unit/test_dunder.c tests/fixtures/dunder/no_reflect.*
git commit -m "✨ feat(vm/dunder): arithmetic/bitwise/unary operator slow paths"
```

---

### Task 3: vm-ful 深相等（`==`/`!=` + 容器递归 `__eq__`）

**Files:**
- Modify: `src/vm/value.c`（valueEqualVmDepth 族 + msValueEqualVm 导出）
- Modify: `src/vm/dunder.c`（msDunderEqual）
- Modify: `src/vm/vm.c`（OP_COMPARE_EQ/NE 重写、OP_IN 整体重写为 peek 纪律 + list/tuple 分支 vm-ful）
- Modify: `src/vm/list_methods.c`、`src/vm/tuple_methods.c`（index/count 族 vm-ful）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/deep_eq.ms` + golden

**边界说明（顺序依赖）**：实例在 Task 4 之前无法成为 map/set 键（纯 msValueHash 判 UNHASHABLE），故本任务 mapEqual/setEqual 仅升级"值/元素比较"为 vm-ful；实例键探测在 Task 4 随 vm-ful map 面补齐。

- [ ] **Step 1: 写失败测试（test_dunder.c 追加）**

```c
TEST(eqDunderOverride) {  // __eq__ 覆盖 + != 取反（02 §6）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "}\n"
      "print(P(1) == P(1))\nprint(P(1) == P(2))\n"
      "print(P(1) != P(2))\nprint(P(1) != P(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\nfalse\n", r.out);
}

TEST(eqDefaultRefCompare) {  // 无 __eq__：引用比较（02 §6）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "}\n"
      "var a = P(1)\nprint(a == a)\nprint(P(1) == P(1))\nprint(P(1) == 1)\nprint(1 == P(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\nfalse\nfalse\n", r.out);
}

TEST(eqDeepInContainers) {  // 容器递归（02 §6 全量 vm 化）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> o is not nil && this.x == o.x\n"
      "}\n"
      "print([P(1)] == [P(1)])\nprint([P(1)] == [P(2)])\n"
      "print((P(1),) == (P(1),))\nprint({1: P(1)} == {1: P(1)})\n"
      "print([P(1)] == [1])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\ntrue\nfalse\n", r.out);
}

TEST(eqInListAndTuple) {  // v in [w] / list.index 走 __eq__
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "}\n"
      "var xs = [P(1), P(2)]\n"
      "print(P(2) in xs)\nprint(P(9) in xs)\n"
      "print(xs.index(P(1)))\n"
      "print(P(1) in (P(3), P(1)))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\n0\ntrue\n", r.out);
}
```

`main` 追加：`eqDunderOverride(&ctx); eqDefaultRefCompare(&ctx); eqDeepInContainers(&ctx); eqInListAndTuple(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：4 新用例 FAIL（true/false 颠倒或 index 报错）。

- [ ] **Step 3: value.c vm-ful 深相等族**

在 `valueEqualDepth`（227 行）之前插入（与其共享 MS_EQ_MAX_DEPTH）：

```c
// vm-ful 深相等（T021，02 §6 全量 vm 化）：实例走 __eq__（真值化）、容器逐元素递归；
// 容器元素按下标/槽位重取（__eq__ 内可变容器）；map 键查找仍走纯面（实例键归 Task 4）
static bool valueEqualVmDepth(MsVM* vm, const MsValue* a, const MsValue* b, int32_t depth, bool* out);

static bool listEqualVmDepth(MsVM* vm, const MsValue* a, const MsValue* b, int32_t depth, bool* out) {
  if (a->as.obj == b->as.obj) {
    *out = true;
    return true;
  }
  const MsObjList* la = (const MsObjList*)a->as.obj;
  const MsObjList* lb = (const MsObjList*)b->as.obj;
  int32_t count = la->count < lb->count ? la->count : lb->count;  // 入界快照（再入变更防护配合实时校验）
  if (la->count != lb->count) {
    *out = false;  // 计数先比（再入变更后至终值仍以 false 为准——文档风险自负）
    return true;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  for (int32_t i = 0; i < count && i < la->count && i < lb->count; i++) {  // 实时界：__eq__ 内可缩短
    bool eq = false;
    if (!valueEqualVmDepth(vm, &la->items[i], &lb->items[i], depth + 1, &eq) || !eq) {
      *out = false;
      return true;
    }
  }
  *out = true;
  return true;
}
```

（`tupleEqualVmDepth` 同构，容器类型换 MsObjTuple；两函数体唯一差异是 items 取值。）继续插入：

```c
static bool mapEqualVmDepth(MsVM* vm, const MsValue* a, const MsValue* b, int32_t depth, bool* out) {
  if (a->as.obj == b->as.obj) {
    *out = true;
    return true;
  }
  const MsObjMap* ma = (const MsObjMap*)a->as.obj;
  const MsObjMap* mb = (const MsObjMap*)b->as.obj;
  if (ma->liveCount != mb->liveCount) {
    *out = false;
    return true;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  for (ms_i64 cur = msObjMapFirst(ma); cur >= 0; cur = msObjMapNext(ma, cur)) {
    MsValue ov = msValueNil();
    if (msObjMapGet(mb, msObjMapKeyAt(ma, cur), &ov) != MS_MAP_OK) {  // 键纯面（实例键归 Task 4）
      *out = false;
      return true;
    }
    bool eq = false;
    if (!valueEqualVmDepth(vm, msObjMapValueAt(ma, cur), &ov, depth + 1, &eq) || !eq) {
      *out = false;
      return true;
    }
  }
  *out = true;
  return true;
}

static bool valueEqualVmDepth(MsVM* vm, const MsValue* a, const MsValue* b, int32_t depth, bool* out) {
  if (a->kind == MS_VAL_OBJ && a->as.obj->type == MS_OBJ_INSTANCE) {  // 实例侧：__eq__ 或引用比较
    if (b->kind != MS_VAL_OBJ || b->as.obj->type != MS_OBJ_INSTANCE) {
      *out = false;  // 跨类型恒 false（02 §6；不报错）
      return true;
    }
    const MsObjInstance* ia = (const MsObjInstance*)a->as.obj;
    MsValue r;
    MsDuStatus du = msDunderInvoke(vm, ia, "__eq__", 6, b, 1, &r);
    if (du == MS_DU_ERR) {
      return false;  // 槽已置
    }
    *out = du == MS_DU_OK ? msValueIsTruthy(&r) : a->as.obj == b->as.obj;  // 无 __eq__ → 引用
    return true;
  }
  if (a->kind == MS_VAL_OBJ && b->kind == MS_VAL_OBJ) {
    if (a->as.obj->type == MS_OBJ_LIST && b->as.obj->type == MS_OBJ_LIST) {
      return listEqualVmDepth(vm, a, b, depth, out);
    }
    if (a->as.obj->type == MS_OBJ_TUPLE && b->as.obj->type == MS_OBJ_TUPLE) {
      return tupleEqualVmDepth(vm, a, b, depth, out);
    }
    if (a->as.obj->type == MS_OBJ_MAP && b->as.obj->type == MS_OBJ_MAP) {
      return mapEqualVmDepth(vm, a, b, depth, out);
    }
  }
  *out = false;  // 其余组合：纯面已判 false（msDunderEqual 快路径先行），此处不必再判 set（元素纯域）
  return true;
}

// vm-ful 深相等公共面（dunder.c msDunderEqual 委托；false 仅表错误槽已置）
bool msValueEqualVm(MsVM* vm, const MsValue* a, const MsValue* b, bool* out) {
  return valueEqualVmDepth(vm, a, b, 0, out);
}
```

`vm.h` 值助手声明区追加：

```c
bool msValueEqualVm(MsVM* vm, const MsValue* a, const MsValue* b, bool* out);  // T021 vm-ful 深相等
```

- [ ] **Step 4: dunder.c 实现 msDunderEqual**

```c
bool msDunderEqual(MsVM* vm, const MsValue* a, const MsValue* b, bool* out) {
  if (msValueEqual(a, b)) {  // 纯快路径：同引用/纯域相等（引用相等实例短路——vm-ful 必真）
    *out = true;
    return true;
  }
  if (!msVmPush(vm, *a) || !msVmPush(vm, *b)) {  // root：深递归 __eq__ 窗口内两操作数可达
    return false;  // StackOverflow 槽已置
  }
  bool ok = valueEqualVmDepthRooted(vm, &vm->stack[vm->stackTop - 2], &vm->stack[vm->stackTop - 1], out);
  vm->stackTop -= 2;
  return ok;
}
```

其中 `valueEqualVmDepthRooted` 为 value.c 私有——直接改为调用导出面 `msValueEqualVm`，但入口即递归 root 语义要求栈上槽指针。简化实现（等价且无新导出）：

```c
bool msDunderEqual(MsVM* vm, const MsValue* a, const MsValue* b, bool* out) {
  if (msValueEqual(a, b)) {
    *out = true;
    return true;
  }
  if (!msVmPush(vm, *a) || !msVmPush(vm, *b)) {
    return false;
  }
  bool ok = msValueEqualVm(vm, &vm->stack[vm->stackTop - 2], &vm->stack[vm->stackTop - 1], out);
  vm->stackTop -= 2;  // 弹 root（栈定容不搬移：期间嵌套 push/pop 均在本对之上）
  return ok;
}
```

（`msValueEqualVm` 收到的是栈槽地址：嵌套 `__eq__` 调用内 GC 经栈扫描保活 ✓。）

- [ ] **Step 5: vm.c 接线（COMPARE/IN）**

`COMPARE_CASE(OP_COMPARE_EQ, ...)`/`COMPARE_CASE(OP_COMPARE_NE, ...)` 两行（1046-1047）替换为展开形式：

```c
      OPCODE(OP_COMPARE_EQ) {  // T021：vm-ful 深相等（__eq__ 覆盖，02 §6）
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        bool eq = false;
        if (!msDunderEqual(vm, &a, &b, &eq)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, msValueBool(eq));
        NEXT();
      }

      OPCODE(OP_COMPARE_NE) {
        MsValue b = pop(vm);
        MsValue a = pop(vm);
        bool eq = false;
        if (!msDunderEqual(vm, &a, &b, &eq)) {
          RUNTIME_ERROR("%s", vm->errMsg);
        }
        msVmPush(vm, msValueBool(!eq));
        NEXT();
      }
```

`OP_IN`（1068-1105）整体替换（peek 纪律：容器/探针在 vm-ful 相等调用窗口内留栈 root）：

```c
      OPCODE(OP_IN) {  // 03 §5：probe in container；T021 peek 纪律 + __contains__（Task 6）
        MsValue b = vm->stack[vm->stackTop - 1];  // 编译序 lhs=probe → rhs=container（21 §3）
        MsValue a = vm->stack[vm->stackTop - 2];
        bool hit = false;
        if (msIsString(&b)) {  // string 语义为子串包含；probe 须 string（03 §5）
          if (!msIsString(&a)) {
            RUNTIME_ERROR("TypeError: 'in' on string expects a string operand");
          }
          const MsObjString* h = (const MsObjString*)b.as.obj;
          const MsObjString* n = (const MsObjString*)a.as.obj;
          for (int32_t i = 0; !hit && (ms_i64)i + n->byteLen <= (ms_i64)h->byteLen; i++) {
            hit = n->byteLen == 0 ||
                  (h->bytes[i] == n->bytes[0] && memcmp(h->bytes + i, n->bytes, n->byteLen) == 0);
          }
        } else if (b.kind == MS_VAL_OBJ && b.as.obj->type == MS_OBJ_LIST) {  // T021：vm-ful 元素相等
          const MsObjList* l = (const MsObjList*)b.as.obj;
          for (int32_t i = 0; !hit && i < l->count; i++) {
            bool eq = false;
            if (!msDunderEqual(vm, &l->items[i], &a, &eq)) {
              RUNTIME_ERROR("%s", vm->errMsg);
            }
            hit = eq;
          }
        } else if (b.kind == MS_VAL_OBJ && b.as.obj->type == MS_OBJ_TUPLE) {
          const MsObjTuple* t = (const MsObjTuple*)b.as.obj;
          for (int32_t i = 0; !hit && i < t->count; i++) {
            bool eq = false;
            if (!msDunderEqual(vm, &t->items[i], &a, &eq)) {
              RUNTIME_ERROR("%s", vm->errMsg);
            }
            hit = eq;
          }
        } else if (b.kind == MS_VAL_OBJ &&
                   (b.as.obj->type == MS_OBJ_MAP || b.as.obj->type == MS_OBJ_SET)) {
          // map 键 / set 元素：set 直探内层 map——msObjSetHas 对不可 hash 恒 false，无法区分 TypeError
          const MsObjMap* m = b.as.obj->type == MS_OBJ_MAP ? (const MsObjMap*)b.as.obj
                                                           : ((const MsObjSet*)b.as.obj)->map;
          MsMapOp mop = msObjMapGet(m, &a, NULL);  // 纯面（实例探测键归 Task 4 升级）
          if (mop == MS_MAP_UNHASHABLE) {
            RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&a));
          }
          hit = mop == MS_MAP_OK;
        } else {
          RUNTIME_ERROR("TypeError: 'in' not supported for '%s'", msValueTypeName(&b));
        }
        vm->stackTop -= 2;
        msVmPush(vm, msValueBool(hit));
        NEXT();
      }
```

- [ ] **Step 6: list/tuple 方法 index/count 切 vm-ful**

`src/vm/list_methods.c`：`index`/`count`/`contains`（如有）内 `msObjListIndexOf(...)` / `msValueEqual(...)` 循环替换为：

```c
    bool eq = false;
    if (!msDunderEqual(vm, &list->items[i], &args[1], &eq)) {
      return msValueNil();  // 槽已置
    }
```

（接收者与实参由 CALL_METHOD peek 保栈 root——文件头既有纪律；include 追加 `vm/dunder.h`。）
`src/vm/tuple_methods.c` 三处 `msValueEqual(&t->items[i], &args[1])` 同样替换（31/46/60 行）。

- [ ] **Step 7: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 14 用例 PASS；全量 0 失败（vm_basic/builtins 等 OP_IN/COMPARE 相关回归必须全绿）。

- [ ] **Step 8: golden fixture（deep_eq）**

`tests/fixtures/dunder/deep_eq.ms`：

```ms
class P {
    func __init__(x) { this.x = x }

    func __eq__(o) -> o is not nil && this.x == o.x
}

print([P(1), [P(2)]] == [P(1), [P(2)]])
print({1: P(1)} == {1: P(1)})
print((P(1), P(2)) == (P(1), P(2)))
print([P(1)] == [P(2)])
print(P(1) == 1)
```

`tests/fixtures/dunder/deep_eq.out`：

```text
true
true
true
false
false
```

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_deep_eq --output-on-failure
```

- [ ] **Step 9: 提交**

```powershell
git add src/vm/value.c src/vm/vm.h src/vm/dunder.c src/vm/vm.c src/vm/list_methods.c src/vm/tuple_methods.c tests/unit/test_dunder.c tests/fixtures/dunder/deep_eq.*
git commit -m "✨ feat(vm/dunder): vm-ful deep equality with __eq__ override"
```

---

### Task 4: hash 协议 + vm-ful map/set 面（实例可作键）

**Files:**
- Modify: `src/obj/obj_map.c/.h`（mapRehash/mapEnsureRoom 去 static 导出）
- Modify: `src/vm/dunder.c`（duHashKey/mapOpVm/公共面/msDunderHash）
- Modify: `src/vm/value.c`（mapEqualVmDepth 键查找切 vm-ful、setEqualVmDepth 新增 + 分派）
- Modify: `src/vm/vm.c`（OP_GET_INDEX map 分支、OP_SET_INDEX 重写、OP_IN map/set 分支、BUILD_MAP/BUILD_SET）
- Modify: `src/vm/map_methods.c`、`src/vm/set_methods.c`、`src/vm/builtins.c`（nativeHash）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/vector.ms` + golden

- [ ] **Step 1: 写失败测试（test_dunder.c 追加）**

```c
TEST(hashBothUsableAsKey) {  // __eq__+__hash__ 齐备 → 可作 map 键（任务表 3 行）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() -> this.x\n"
      "}\n"
      "var m = {}\n"
      "m[K(1)] = \"a\"\n"
      "print(m[K(1)])\n"
      "print(K(1) in m)\n"
      "var s = {}\n"
      "print(hash(K(5)) == hash(5))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "a\ntrue\ntrue\n", r.out);
}

TEST(hashEqOnlyRejected) {  // 只 __eq__ → TypeError（02 §7 防坑）
  RunResult r = runSrc(
      "class K {\n"
      "    func __eq__(o) -> true\n"
      "}\n"
      "var m = {}\n"
      "m[K(1)] = 1\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  EXPECT(ctx, strstr(r.err, "unhashable") != NULL);
}

TEST(hashDefaultInstanceRejected) {  // 无 dunder 默认不可哈希（06 §7）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var s = set()\n"
      "s.add(K(1))\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}

TEST(hashMustReturnNumber) {  // __hash__ 返回 string → TypeError
  RunResult r = runSrc(
      "class K {\n"
      "    func __eq__(o) -> true\n"
      "    func __hash__() -> \"x\"\n"
      "}\n"
      "var v = hash(K(1))\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "__hash__") != NULL);
}

TEST(mapEqualInstanceKeys) {  // 实例键 map 相等（值递归已绿，键补齐）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() -> this.x\n"
      "}\n"
      "var a = {}\nvar b = {}\n"
      "a[K(1)] = 1\nb[K(1)] = 1\n"
      "print(a == b)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\n", r.out);
}
```

`main` 追加：`hashBothUsableAsKey(&ctx); hashEqOnlyRejected(&ctx); hashDefaultInstanceRejected(&ctx); hashMustReturnNumber(&ctx); mapEqualInstanceKeys(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：5 新用例 FAIL。

- [ ] **Step 3: obj_map.c 导出再哈希/扩容**

`src/obj/obj_map.c`：`mapRehash`/`mapEnsureRoom` 去 `static` 并更名 `msMapRehash`/`msMapEnsureRoom`（函数内引用同步）；`src/obj/obj_map.h` 追加：

```c
// T021：dunder.c vm-ful 面复用（探测自带；再哈希/扩容不涉 __eq__，导出防复制漂移）
bool msMapRehash(MsObjMap* m, int32_t newCap);
bool msMapEnsureRoom(MsVM* vm, MsObjMap* m);
```

- [ ] **Step 4: dunder.c vm-ful map/set 实现**

追加（`msDunderEqual` 之后）：

```c
// 实例键 hash（设计 §4）：齐备规则（06 §7）+ __hash__ 调用 + 数值塔归一（02 §7）。
// key 须已 root（调用方栈上）；true=OK；false 且 hasError=用户/类型错误；false 且 !hasError 且
// *unhashable=true=不可哈希
static bool duHashKey(MsVM* vm, const MsValue* key, ms_u64* out, bool* unhashable) {
  *unhashable = false;
  if (!msIsInstance(key)) {
    if (msValueHash(key, out) != MS_HASH_OK) {
      *unhashable = true;
    }
    return !*unhashable;
  }
  const MsObjInstance* inst = (const MsObjInstance*)key->as.obj;
  MsValue eqm;
  MsValue hm;
  bool hasEq = msDunderFind(vm, inst, "__eq__", 6, &eqm);
  bool hasHash = hasEq ? msDunderFind(vm, inst, "__hash__", 8, &hm) : false;  // 短路省一次查表
  if (vm->hasError) {
    return false;  // OOM 槽已置
  }
  if (!hasEq || !hasHash) {
    *unhashable = true;  // 06 §7：齐备才可哈希
    return false;
  }
  MsValue r;
  if (msDunderInvoke(vm, inst, "__hash__", 8, NULL, 0, &r) != MS_DU_OK) {
    return false;  // 用户错误槽已置
  }
  if (r.kind == MS_VAL_I64) {
    *out = msHashNumericI64(r.as.i);
    return true;
  }
  if (r.kind == MS_VAL_F64) {
    *out = msHashNumericF64(r.as.f);
    return true;
  }
  if (msIsBigint(&r)) {
    *out = msHashNumericBigint((const MsObjBigInt*)r.as.obj);
    return true;
  }
  duErr(vm, "TypeError: __hash__ must return a number");
  return false;
}

MsHashStatus msDunderHash(MsVM* vm, const MsValue* v, ms_u64* out) {
  bool unhashable = false;
  if (!duHashKey(vm, v, out, &unhashable)) {
    return MS_HASH_UNHASHABLE;  // 用户错误：hasError 已置（调用方区分）
  }
  return MS_HASH_OK;
}
```

继续追加探测与公共面：

```c
typedef enum { DU_MAP_GET = 0, DU_MAP_PUT, DU_MAP_REMOVE } DuMapKind;

// vm-ful 探测（设计 §3）：线性步进；实例槽键经 msDunderEqual；每次 __eq__ 后校验快照，
// 失守（表扩容/改键/迁墓）整体重启。key/value 由调用方栈 root。
static MsMapOp mapOpVm(MsVM* vm, MsObjMap* m, const MsValue* key, const MsValue* value, MsValue* outOld,
                       DuMapKind kind) {
  ms_u64 hash = 0;
  bool unhashable = false;
  if (!duHashKey(vm, key, &hash, &unhashable)) {
    return MS_MAP_UNHASHABLE;  // 用户错误：hasError 已置（调用方先查）
  }
  for (;;) {
    if (kind == DU_MAP_PUT && !msMapEnsureRoom(vm, m)) {
      return MS_MAP_OOM;
    }
    if (m->cap == 0) {
      return MS_MAP_NOENT;
    }
    int32_t cap0 = m->cap;
    int32_t used0 = m->usedCount;
    ms_i64 mask = m->cap - 1;
    ms_i64 idx = (ms_i64)(hash & (ms_u64)mask);
    ms_i64 insert = -1;  // 首个墓穴
    bool restart = false;
    ms_i64 hit = -1;
    for (int32_t n = 0; n < m->cap; n++) {
      const MsMapSlot* s = &m->slots[idx];
      if (s->state == MS_MSS_EMPTY) {
        break;  // 探测终止（insert 若无墓穴即此位）
      }
      if (s->state == MS_MSS_TOMBSTONE) {
        if (insert < 0) {
          insert = idx;
        }
      } else if (s->hash == hash) {
        MsValue sk = s->key;  // 拷贝：__eq__ 内再哈希可迁/清槽载荷
        bool eq = false;
        if (!msDunderEqual(vm, &sk, key, &eq)) {
          return MS_MAP_UNHASHABLE;  // hasError 已置
        }
        if (m->cap != cap0 || m->usedCount != used0 || m->slots[idx].state != MS_MSS_ACTIVE ||
            m->slots[idx].hash != hash) {
          restart = true;  // 快照失守：重启（不设上限，同 CPython）
          break;
        }
        if (eq) {
          hit = idx;
          break;
        }
      }
      idx = (idx + 1) & mask;
    }
    if (restart) {
      continue;
    }
    if (hit >= 0) {
      if (kind == DU_MAP_PUT) {
        m->slots[hit].value = *value;  // 改值不动序（22 §4）
        return MS_MAP_OK;
      }
      if (kind == DU_MAP_GET) {
        if (outOld != NULL) {
          *outOld = m->slots[hit].value;
        }
        return MS_MAP_OK;
      }
      // DU_MAP_REMOVE：墓碑 + seq 链摘除（同 msObjMapRemove 语义）
      MsMapSlot* s = &m->slots[hit];
      if (outOld != NULL) {
        *outOld = s->value;
      }
      s->state = MS_MSS_TOMBSTONE;
      if (s->seqPrev >= 0) {
        m->slots[s->seqPrev].seqNext = s->seqNext;
      } else {
        m->seqHead = s->seqNext;
      }
      if (s->seqNext >= 0) {
        m->slots[s->seqNext].seqPrev = s->seqPrev;
      } else {
        m->seqTail = s->seqPrev;
      }
      m->liveCount--;
      return MS_MAP_OK;
    }
    if (kind == DU_MAP_PUT) {
      if (insert < 0) {
        insert = idx;  // 终止于 EMPTY：落点
      }
      bool reuseTomb = m->slots[insert].state == MS_MSS_TOMBSTONE;
      MsMapSlot* s = &m->slots[insert];
      s->key = *key;
      s->value = *value;
      s->hash = hash;
      s->state = MS_MSS_ACTIVE;
      s->seqPrev = m->seqTail;
      s->seqNext = -1;
      if (m->seqTail >= 0) {
        m->slots[m->seqTail].seqNext = insert;
      } else {
        m->seqHead = insert;
      }
      m->seqTail = insert;
      m->liveCount++;
      if (!reuseTomb) {
        m->usedCount++;
      }
      return MS_MAP_OK;
    }
    return MS_MAP_NOENT;
  }
}

MsMapOp msDunderMapGet(MsVM* vm, const MsObjMap* m, const MsValue* key, MsValue* outValue) {
  return mapOpVm(vm, (MsObjMap*)m, key, NULL, outValue, DU_MAP_GET);  // GET 只读，const 安全
}

MsMapOp msDunderMapPut(MsVM* vm, MsObjMap* m, const MsValue* key, const MsValue* value) {
  return mapOpVm(vm, m, key, value, NULL, DU_MAP_PUT);
}

MsMapOp msDunderMapRemove(MsVM* vm, MsObjMap* m, const MsValue* key, MsValue* outOld) {
  return mapOpVm(vm, m, key, NULL, outOld, DU_MAP_REMOVE);
}

MsMapOp msDunderSetAdd(MsVM* vm, MsObjSet* st, const MsValue* v) {
  MsValue ph = msValueBool(true);  // 值占位（obj_set.c 同款）
  return mapOpVm(vm, st->map, v, &ph, NULL, DU_MAP_PUT);
}

MsMapOp msDunderSetHas(MsVM* vm, const MsObjSet* st, const MsValue* v) {
  return mapOpVm(vm, st->map, v, NULL, NULL, DU_MAP_GET);
}

MsMapOp msDunderSetRemove(MsVM* vm, MsObjSet* st, const MsValue* v) {
  return mapOpVm(vm, st->map, v, NULL, NULL, DU_MAP_REMOVE);
}
```

- [ ] **Step 5: value.c 深相等补齐（实例键 map/set）**

`mapEqualVmDepth` 键查找行替换：

```c
    MsValue ov = msValueNil();
    MsMapOp mop = msDunderMapGet(vm, mb, msObjMapKeyAt(ma, cur), &ov);  // T021：实例键 vm-ful
    if (vm->hasError) {
      return false;  // 键 __hash__/__eq__ 用户错误
    }
    if (mop != MS_MAP_OK) {
      *out = false;
      return true;
    }
```

`mapEqualVmDepth` 之后新增（map/set 元素自 Task 4 起可为实例）：

```c
// set 深相等 vm-ful（T021）：元素经 msDunderSetHas 探测（元素可为实例键）
static bool setEqualVmDepth(MsVM* vm, const MsValue* a, const MsValue* b, int32_t depth, bool* out) {
  if (a->as.obj == b->as.obj) {
    *out = true;
    return true;
  }
  const MsObjSet* sa = (const MsObjSet*)a->as.obj;
  const MsObjSet* sb = (const MsObjSet*)b->as.obj;
  if (msObjSetCount(sa) != msObjSetCount(sb)) {
    *out = false;
    return true;
  }
  if (depth >= MS_EQ_MAX_DEPTH) {
    *out = false;
    return true;
  }
  for (ms_i64 cur = msObjMapFirst(sa->map); cur >= 0; cur = msObjMapNext(sa->map, cur)) {
    MsMapOp mop = msDunderSetHas(vm, sb, msObjMapKeyAt(sa->map, cur));
    if (vm->hasError) {
      return false;
    }
    if (mop != MS_MAP_OK) {
      *out = false;
      return true;
    }
  }
  *out = true;
  return true;
}
```

`valueEqualVmDepth` 容器分派追加（MAP 分支后）：

```c
    if (a->as.obj->type == MS_OBJ_SET && b->as.obj->type == MS_OBJ_SET) {
      return setEqualVmDepth(vm, a, b, depth, out);
    }
```

- [ ] **Step 6: vm.c 全接线**

`OP_GET_INDEX` map 分支（1165-1177）替换：

```c
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_MAP) {  // T015 键 hashable；T021 vm-ful
          MsValue out = msValueNil();
          MsMapOp mop = msDunderMapGet(vm, (const MsObjMap*)obj.as.obj, &idx, &out);
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);  // 键 __hash__/__eq__ 用户错误
          }
          if (mop == MS_MAP_OK) {
            vm->stackTop -= 2;
            msVmPush(vm, out);
            NEXT();
          }
          if (mop == MS_MAP_NOENT) {
            RUNTIME_ERROR("KeyError: key not found");
          }
          RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&idx));
        }
```

`OP_SET_INDEX`（1194-1222）整体替换（peek 纪律：vm-ful put 可执行用户代码）：

```c
      OPCODE(OP_SET_INDEX) {  // 求值序 obj→idx→v 已在编译侧定型；T021 peek：调用窗口 root
        MsValue val = vm->stack[vm->stackTop - 1];
        MsValue idx = vm->stack[vm->stackTop - 2];
        MsValue obj = vm->stack[vm->stackTop - 3];
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_MAP) {  // T015/T021 vm-ful put
          MsMapOp mop = msDunderMapPut(vm, (MsObjMap*)obj.as.obj, &idx, &val);
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (mop == MS_MAP_UNHASHABLE) {
            RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&idx));
          }
          if (mop == MS_MAP_OOM) {
            RUNTIME_ERROR("RuntimeError: out of memory");
          }
          vm->stackTop -= 3;
          NEXT();
        }
        vm->stackTop -= 3;  // 以下纯路径：弹入局部（原纪律——无用户代码窗口）
        if (msIsString(&obj)) {
          RUNTIME_ERROR("TypeError: 'string' does not support item assignment");
        }
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_LIST) {  // T014：负索引/越界
          if (idx.kind != MS_VAL_I64) {
            RUNTIME_ERROR("TypeError: list indices must be int");
          }
          if (!msObjListSet((MsObjList*)obj.as.obj, idx.as.i, val)) {
            RUNTIME_ERROR("IndexError: list index out of range");
          }
          NEXT();
        }
        RUNTIME_ERROR("TypeError: '%s' does not support item assignment", msValueTypeName(&obj));
      }
```

`OP_IN` map/set 分支（Task 3 版）中 `msObjMapGet(m, &a, NULL)` 替换：

```c
          MsMapOp mop = msDunderMapGet(vm, m, &a, NULL);  // T021：实例探测键/槽键 vm-ful
          if (vm->hasError) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
```

`OP_BUILD_MAP`（2117 附近）`msObjMapPut` 替换为 `msDunderMapPut`，返回处理改：

```c
            MsMapOp mop = msDunderMapPut(vm, map, &src[2 * i], &src[2 * i + 1]);
            if (vm->hasError) {
              vm->errLine = chunkLineAt(chunk, instrOff);
              goto dispatchExit;  // 键用户错误
            }
            if (mop == MS_MAP_UNHASHABLE) {
              RUNTIME_ERROR("TypeError: unhashable type: '%s'", msValueTypeName(&src[2 * i]));
            }
            if (mop == MS_MAP_OOM) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
```

`OP_BUILD_SET`（2159）同构替换为 `msDunderSetAdd`（含 hasError 先查）。

- [ ] **Step 7: map/set 方法与 nativeHash 切换**

`src/vm/map_methods.c`：`get`/`has_key`/`remove`（48/63/86 行 `msObjMapGet`/`msObjMapRemove`）与拷贝类循环（118/197 行 `msObjMapPut`）替换为 dunder 面 + `if (vm->hasError) return msValueNil();` 先查（include 追加 `vm/dunder.h`）。
`src/vm/set_methods.c`：`add`/`discard`/`remove`/`contains` 与拷贝循环同构替换（`msObjSetAdd/Has/Remove` → dunder 面）。
`src/vm/builtins.c` `nativeHash`（462-473）替换：

```c
static MsValue nativeHash(MsVM* vm, int32_t argc, const MsValue* args) {  // 数值塔归一（02 §7）；T021 实例协议
  if (argc != 1) {
    bErr(vm, "ArgumentError: hash expects 1 argument");
    return msValueNil();
  }
  ms_u64 h = 0;
  if (msDunderHash(vm, &args[0], &h) != MS_HASH_OK) {
    if (vm->hasError) {
      return msValueNil();  // __hash__ 用户错误/返回类型错误槽已置
    }
    bErr(vm, "TypeError: unhashable type: '%s'", msValueTypeName(&args[0]));
    return msValueNil();
  }
  return msValueInt((ms_i64)h);
}
```

- [ ] **Step 8: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 19 用例 PASS；全量 0 失败（test_obj_map/test_builtins 等纯面回归必须全绿——纯 API 未动）。

- [ ] **Step 9: golden fixture（vector，任务文档 §5.2 原样）**

`tests/fixtures/dunder/vector.ms`：

```ms
class Vector {
    func __init__(x, y) { this.x = x; this.y = y }
    func __repr__() -> "Vector(${this.x}, ${this.y})"
    func __add__(o) -> Vector(this.x + o.x, this.y + o.y)
    func __eq__(o) -> this.x == o.x && this.y == o.y
    func __hash__() -> this.x * 31 + this.y
}
var m = {}
m[Vector(1, 2)] = "a"
print(Vector(1, 2) + Vector(3, 4))     // Vector(4, 6)
print(m[Vector(1, 2)])                 // a
```

`tests/fixtures/dunder/vector.out`：

```text
Vector(4, 6)
a
```

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_vector --output-on-failure
```

- [ ] **Step 10: 提交**

```powershell
git add src/obj/obj_map.c src/obj/obj_map.h src/vm/dunder.c src/vm/value.c src/vm/vm.c src/vm/map_methods.c src/vm/set_methods.c src/vm/builtins.c tests/unit/test_dunder.c tests/fixtures/dunder/vector.*
git commit -m "✨ feat(vm/dunder): hash protocol and vm-ful map/set with instance keys"
```

---

### Task 5: 有序比较与推导（`__lt__` 族 + `>` `>=` `<=` 自动推导）

**Files:**
- Modify: `src/vm/dunder.c`（msDunderOrder）
- Modify: `src/vm/vm.c`（ORDERED_COMPARE_CASE 宏重写）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/derive_cmp.ms` + golden

- [ ] **Step 1: 写失败测试（test_dunder.c 追加）**

```c
TEST(orderExplicitLtLe) {  // __lt__/__le__ 显式（03 §6）
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "    func __le__(o) -> this.v <= o.v\n"
      "}\n"
      "print(N(1) < N(2))\nprint(N(2) < N(1))\n"
      "print(N(1) <= N(1))\nprint(N(2) <= N(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\nfalse\n", r.out);
}

TEST(orderDerivedFromLtOnly) {  // 仅 __lt__：> >= <= 推导（06 §5 公式）
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "}\n"
      "print(N(2) > N(1))\nprint(N(1) > N(2))\n"   // a>b ≡ b<a
      "print(N(1) >= N(1))\nprint(N(2) >= N(1))\n"  // a>=b ≡ !(a<b)
      "print(N(1) <= N(1))\nprint(N(1) <= N(2))\n"  // a<=b ≡ !(b<a)
      );
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\nfalse\ntrue\ntrue\n", r.out);
}

TEST(orderMixedNumericRight) {  // 左实例×右数值：>= 经 !(a<b) 可用；> 需右实例 __lt__ → TypeError
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "}\n"
      "print(N(5) >= 5)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\n", r.out);

  RunResult e = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "}\n"
      "var x = N(5) > 4\n");
  EXPECT(ctx, e.hasError);
  EXPECT(ctx, strstr(e.err, "TypeError") == e.err);
}

TEST(orderNumericLeftRejected) {  // 5 < v：数值侧永不调实例 dunder → TypeError
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> true\n"
      "}\n"
      "var x = 5 < N(1)\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}
```

`main` 追加：`orderExplicitLtLe(&ctx); orderDerivedFromLtOnly(&ctx); orderMixedNumericRight(&ctx); orderNumericLeftRejected(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：4 新用例 FAIL。

- [ ] **Step 3: dunder.c 实现 msDunderOrder**

```c
MsDuStatus msDunderOrder(MsVM* vm, MsDuCmp k, const MsValue* a, const MsValue* b, bool* out) {
  if (!msIsInstance(a)) {
    return MS_DU_MISS;  // 左非实例（含右实例）：数值侧永不调实例 dunder（03 §6）→ 调用方 TypeError
  }
  const MsObjInstance* ia = (const MsObjInstance*)a->as.obj;
  static const char* kOwn[] = {"__lt__", "__le__", "__gt__", "__ge__"};  // MsDuCmp 序
  MsValue r;
  MsDuStatus du = msDunderInvoke(vm, ia, kOwn[k], 6, b, 1, &r);
  if (du != MS_DU_MISS) {
    if (du == MS_DU_ERR) {
      return MS_DU_ERR;
    }
    *out = msValueIsTruthy(&r);
    return MS_DU_OK;
  }
  bool bInst = msIsInstance(b);
  switch (k) {  // 推导（06 §5）：a>b≡b<a、a>=b≡!(a<b)、a<=b≡!(b<a)；推导左须为实例（无反射）
    case MS_DU_CMP_GT:
      if (bInst) {
        du = msDunderInvoke(vm, (const MsObjInstance*)b->as.obj, "__lt__", 6, a, 1, &r);
        if (du == MS_DU_ERR) {
          return MS_DU_ERR;
        }
        if (du == MS_DU_OK) {
          *out = msValueIsTruthy(&r);
          return MS_DU_OK;
        }
      }
      break;
    case MS_DU_CMP_GE:
      du = msDunderInvoke(vm, ia, "__lt__", 6, b, 1, &r);
      if (du == MS_DU_ERR) {
        return MS_DU_ERR;
      }
      if (du == MS_DU_OK) {
        *out = !msValueIsTruthy(&r);
        return MS_DU_OK;
      }
      break;
    case MS_DU_CMP_LE:
      if (bInst) {
        du = msDunderInvoke(vm, (const MsObjInstance*)b->as.obj, "__lt__", 6, a, 1, &r);
        if (du == MS_DU_ERR) {
          return MS_DU_ERR;
        }
        if (du == MS_DU_OK) {
          *out = !msValueIsTruthy(&r);
          return MS_DU_OK;
        }
      }
      break;
    case MS_DU_CMP_LT:
      break;
  }
  return MS_DU_MISS;
}
```

- [ ] **Step 4: vm.c ORDERED_COMPARE_CASE 宏重写**

宏（1050-1061）替换为：

```c
#define ORDERED_COMPARE_CASE(opname, symbol, duCmp)                            \
  OPCODE(opname) {                                                             \
    MsValue b = pop(vm);                                                       \
    MsValue a = pop(vm);                                                       \
    if (msIsInstance(&a) || msIsInstance(&b)) {  /* T021：实例参与即走协议 */   \
      bool res = false;                                                        \
      MsDuStatus du = msDunderOrder(vm, (duCmp), &a, &b, &res);                \
      if (du == MS_DU_ERR) {                                                   \
        RUNTIME_ERROR("%s", vm->errMsg);                                       \
      }                                                                        \
      if (du == MS_DU_OK) {                                                    \
        msVmPush(vm, msValueBool(res));                                        \
        NEXT();                                                                \
      }                                                                        \
      RUNTIME_ERROR("TypeError: '%s' not supported between '%s' and '%s'", symbol, \
                    msValueTypeName(&a), msValueTypeName(&b));                 \
    }                                                                          \
    int32_t cmp = 0;                                                           \
    if (!msValueOrder(&a, &b, &cmp)) {                                         \
      RUNTIME_ERROR("TypeError: '%s' not supported between '%s' and '%s'", symbol, \
                    msValueTypeName(&a), msValueTypeName(&b));                 \
    }                                                                          \
    msVmPush(vm, msValueBool(okExpr));                                         \
    NEXT();                                                                    \
  }
```

四个使用行改（`duCmp` 实参传入）：

```c
      ORDERED_COMPARE_CASE(OP_COMPARE_LT, "<", MS_DU_CMP_LT, cmp < 0)
      ORDERED_COMPARE_CASE(OP_COMPARE_LE, "<=", MS_DU_CMP_LE, cmp <= 0)
      ORDERED_COMPARE_CASE(OP_COMPARE_GT, ">", MS_DU_CMP_GT, cmp > 0)
      ORDERED_COMPARE_CASE(OP_COMPARE_GE, ">=", MS_DU_CMP_GE, cmp >= 0)
```

（宏内 `okExpr` 由第四实参展开——纯路径沿用原比较式。）

- [ ] **Step 5: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 23 用例 PASS；全量 0 失败。

- [ ] **Step 6: golden fixture（derive_cmp）**

`tests/fixtures/dunder/derive_cmp.ms`：

```ms
class Ver {
    func __init__(major, minor) { this.major = major; this.minor = minor }

    func __lt__(o) -> this.major < o.major || (this.major == o.major && this.minor < o.minor)

    func __eq__(o) -> this.major == o.major && this.minor == o.minor

    func __repr__() -> "${this.major}.${this.minor}"
}

var a = Ver(1, 2)
var b = Ver(1, 3)
var c = Ver(1, 2)
print(a < b)
print(b < a)
print(a > b)
print(a >= c)
print(a <= c)
print(a != b)
print(a != c)
```

`tests/fixtures/dunder/derive_cmp.out`：

```text
true
false
false
true
true
true
false
```

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_derive_cmp --output-on-failure
```

- [ ] **Step 7: 提交**

```powershell
git add src/vm/dunder.c src/vm/vm.c tests/unit/test_dunder.c tests/fixtures/dunder/derive_cmp.*
git commit -m "✨ feat(vm/dunder): ordered comparisons with lt-only derivation"
```

---

### Task 6: 容器协议（`__len__`/`__getitem__`/`__setitem__`/`__contains__` + slice tuple）

**Files:**
- Modify: `src/vm/vm.c`（OP_GET_INDEX/OP_SET_INDEX 实例分支、OP_IN 实例分支）
- Modify: `src/vm/builtins.c`（nativeLen 实例分支）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/container_cls.ms` + golden

- [ ] **Step 1: 写失败测试（test_dunder.c 追加）**

```c
TEST(containerLenContains) {  // __len__ / __contains__（任务表 6/5 行）
  RunResult r = runSrc(
      "class Bag {\n"
      "    func __init__() { this.n = 0 }\n"
      "    func __len__() -> this.n\n"
      "    func __contains__(x) -> x == 42\n"
      "}\n"
      "var b = Bag()\n"
      "print(len(b))\n"
      "print(42 in b)\nprint(1 in b)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "0\ntrue\nfalse\n", r.out);
}

TEST(containerGetSetIndex) {  // __getitem__/__setitem__（负索引用户自理）
  RunResult r = runSrc(
      "class Grid {\n"
      "    func __init__(n) { this.xs = []\n"
      "        for i in range(n) { this.xs.append(i * i) } }\n"
      "    func __getitem__(i) -> this.xs[i]\n"
      "    func __setitem__(i, v) { this.xs[i] = v }\n"
      "}\n"
      "var g = Grid(3)\n"
      "print(g[2])\n"
      "g[0] = 9\n"
      "print(g[0])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "4\n9\n", r.out);
}

TEST(containerGetitemSliceTuple) {  // obj[1:3] 收 tuple(1,3,1)；省略位 nil、step 缺省 1（06 §5）
  RunResult r = runSrc(
      "class S {\n"
      "    func __getitem__(k) -> k\n"
      "}\n"
      "var s = S()\n"
      "var k = s[1:3]\n"
      "print(type(k))\nprint(len(k))\n"
      "print(k[0])\nprint(k[1])\nprint(k[2])\n"
      "var k2 = s[1:]\n"
      "print(k2[0])\nprint(k2[1])\nprint(k2[2])\n"
      "var k3 = s[1:9:2]\n"
      "print(k3[2])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "tuple\n3\n1\n3\n1\n1\nnil\n1\n2\n", r.out);
}

TEST(lenMustReturnInt) {  // __len__ 返回非 int → TypeError
  RunResult r = runSrc(
      "class B {\n"
      "    func __len__() -> \"x\"\n"
      "}\n"
      "var n = len(B())\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "__len__") != NULL);
}
```

`main` 追加：`containerLenContains(&ctx); containerGetSetIndex(&ctx); containerGetitemSliceTuple(&ctx); lenMustReturnInt(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：4 新用例 FAIL。

- [ ] **Step 3: vm.c OP_GET_INDEX 实例分支**

tuple 分支之后、`not indexable` 兜底（1190-1191）之前插入：

```c
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__getitem__
          MsObjInstance* inst = (MsObjInstance*)obj.as.obj;
          MsValue arg = idx;
          if (idx.kind == MS_VAL_SLICE) {  // slice → (start, stop, step)（06 §5：省略位 nil、step 缺省 1）
            MsObjTuple* t = msObjTupleNew(vm, 3);  // obj/idx 在栈 root
            if (t == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            if (!msVmPush(vm, msValueObj(&t->head))) {
              goto dispatchExit;  // StackOverflow 槽已置
            }
            t->items[0] = (idx.as.slice.mask & 1) != 0 ? msValueInt(idx.as.slice.start) : msValueNil();
            t->items[1] = (idx.as.slice.mask & 2) != 0 ? msValueInt(idx.as.slice.end) : msValueNil();
            t->items[2] = (idx.as.slice.mask & 4) != 0 ? msValueInt(idx.as.slice.step) : msValueInt(1);
            arg = vm->stack[vm->stackTop - 1];
          }
          MsValue r;
          MsDuStatus du = msDunderInvoke(vm, inst, "__getitem__", 11, &arg, 1, &r);
          if (idx.kind == MS_VAL_SLICE) {
            vm->stackTop--;  // 弹 tuple root 槽（r 已物化）
          }
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            vm->stackTop -= 2;
            msVmPush(vm, r);
            NEXT();
          }
          RUNTIME_ERROR("TypeError: 'instance' is not indexable");
        }
```

- [ ] **Step 4: vm.c OP_SET_INDEX 实例分支**

Task 4 版 OP_SET_INDEX 的 map 分支之后、`vm->stackTop -= 3` 纯路径行之前插入：

```c
        if (obj.kind == MS_VAL_OBJ && obj.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__setitem__
          MsObjInstance* inst = (MsObjInstance*)obj.as.obj;
          MsValue arg = idx;
          if (idx.kind == MS_VAL_SLICE) {
            MsObjTuple* t = msObjTupleNew(vm, 3);
            if (t == NULL) {
              RUNTIME_ERROR("RuntimeError: out of memory");
            }
            if (!msVmPush(vm, msValueObj(&t->head))) {
              goto dispatchExit;
            }
            t->items[0] = (idx.as.slice.mask & 1) != 0 ? msValueInt(idx.as.slice.start) : msValueNil();
            t->items[1] = (idx.as.slice.mask & 2) != 0 ? msValueInt(idx.as.slice.end) : msValueNil();
            t->items[2] = (idx.as.slice.mask & 4) != 0 ? msValueInt(idx.as.slice.step) : msValueInt(1);
            arg = vm->stack[vm->stackTop - 1];
          }
          MsValue dargs[2];
          dargs[0] = arg;
          dargs[1] = val;
          MsValue r;
          MsDuStatus du = msDunderInvoke(vm, inst, "__setitem__", 11, dargs, 2, &r);
          if (idx.kind == MS_VAL_SLICE) {
            vm->stackTop--;
          }
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            vm->stackTop -= 3;
            NEXT();
          }
          RUNTIME_ERROR("TypeError: 'instance' does not support item assignment");
        }
```

- [ ] **Step 5: vm.c OP_IN 实例分支 + nativeLen**

OP_IN map/set 分支之后、兜底 `else` 之前插入：

```c
        } else if (b.kind == MS_VAL_OBJ && b.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__contains__
          MsValue r;
          MsDuStatus du =
              msDunderInvoke(vm, (const MsObjInstance*)b.as.obj, "__contains__", 11, &a, 1, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_OK) {
            hit = msValueIsTruthy(&r);
          } else {
            RUNTIME_ERROR("TypeError: 'in' not supported for '%s'", msValueTypeName(&b));
          }
```

（a/b peek 在栈 root ✓；miss 走右侧容器 TypeError 语义。）
`src/vm/builtins.c` `nativeLen` 兜底 `bErr` 之前插入：

```c
  if (msIsInstance(&args[0])) {  // T021：__len__（10 §1）
    MsValue r;
    MsDuStatus du = msDunderInvoke(vm, (const MsObjInstance*)args[0].as.obj, "__len__", 7, NULL, 0, &r);
    if (du == MS_DU_ERR) {
      return msValueNil();  // 槽已置
    }
    if (du == MS_DU_OK && r.kind == MS_VAL_I64) {
      return r;
    }
    bErr(vm, du == MS_DU_OK ? "TypeError: __len__ must return an int"
                            : "TypeError: len expects an object with __len__");
    return msValueNil();
  }
```

（builtins.c include 追加 `vm/dunder.h`。）

- [ ] **Step 6: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 27 用例 PASS；全量 0 失败。

- [ ] **Step 7: golden fixture（container_cls，栈类样例）**

`tests/fixtures/dunder/container_cls.ms`：

```ms
class Stack {
    func __init__() { this.xs = [] }

    func __len__() -> len(this.xs)

    func __contains__(x) -> x in this.xs

    func __getitem__(i) -> this.xs[i]

    func __setitem__(i, v) { this.xs[i] = v }

    func push(v) { this.xs.append(v) -> this }
}

var s = Stack()
s.push(1)
s.push(2)
s.push(3)
print(len(s))
print(2 in s)
print(9 in s)
print(s[0])
print(s[-1])
s[0] = 10
print(s[0])
```

`tests/fixtures/dunder/container_cls.out`：

```text
3
true
false
1
3
10
```

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_container_cls --output-on-failure
```

- [ ] **Step 8: 提交**

```powershell
git add src/vm/vm.c src/vm/builtins.c tests/unit/test_dunder.c tests/fixtures/dunder/container_cls.*
git commit -m "✨ feat(vm/dunder): container protocol with slice tuples"
```

---

### Task 7: 迭代协议（`__iter__`/`__next__` 接入 for / 推导式 / iter() / next()）

**Files:**
- Modify: `src/obj/obj_iter.c`（msIterFromValue 实例分支）
- Modify: `src/vm/vm.c`（OP_FOR_ITER 实例迭代器分支）
- Modify: `src/vm/builtins.c`（nativeNext 实例分支）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/iterable.ms` + golden

- [ ] **Step 1: 写失败测试（test_dunder.c 追加）**

```c
TEST(iterForLoop) {  // Countdown for + 推导式（任务表 8 行 / DoD 4）
  RunResult r = runSrc(
      "class Countdown {\n"
      "    func __init__(n) { this.n = n }\n"
      "    func __iter__() -> this\n"
      "    func __next__() {\n"
      "        if this.n <= 0 { return nil }\n"
      "        this.n = this.n - 1\n"
      "        return this.n + 1\n"
      "    }\n"
      "}\n"
      "for x in Countdown(3) { print(x) }\n"
      "print([x * x for x in Countdown(3)])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "3\n2\n1\n[9, 4, 1]\n", r.out);
}

TEST(iterNextBuiltins) {  // iter()/next()：nil 表耗尽（06 §5）
  RunResult r = runSrc(
      "class C {\n"
      "    func __iter__() -> this\n"
      "    func __next__() -> nil\n"
      "}\n"
      "var i = iter(C())\n"
      "print(next(i))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "nil\n", r.out);
}

TEST(iterNotIterable) {  // 无 __iter__ → TypeError
  RunResult r = runSrc(
      "class C {\n"
      "    func __init() -> nil\n"
      "}\n"
      "for x in C() { print(x) }\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}
```

`main` 追加：`iterForLoop(&ctx); iterNextBuiltins(&ctx); iterNotIterable(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：3 新用例 FAIL。

- [ ] **Step 3: obj_iter.c `__iter__` 分支**

`msIterFromValue` 内（string/list/map/set/tuple 分支之后、TypeError 兜底之前）插入（include 追加 `vm/dunder.h`）：

```c
  if (v.kind == MS_VAL_OBJ && v.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__iter__（06 §5）
    MsValue r;
    MsDuStatus du =
        msDunderInvoke(vm, (const MsObjInstance*)v.as.obj, "__iter__", 8, NULL, 0, &r);
    if (du == MS_DU_ERR) {
      return false;  // 槽已置；errMsg 由调用方翻译
    }
    if (du == MS_DU_OK) {
      *out = r;  // 返回值原样为迭代器（通常 return this + __next__）
      return true;
    }
    snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: 'instance' is not iterable");
    return false;
  }
```

（`v` 由调用方 root：GET_ITER 源在栈、nativeIter 实参在栈 ✓。）

- [ ] **Step 4: vm.c OP_FOR_ITER 实例迭代器分支**

`MsValue it = vm->stack[vm->stackTop - 1];` 之后、`msIsIterator` 校验之前插入：

```c
        if (it.kind == MS_VAL_OBJ && it.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__next__ 协议
          MsValue r;
          MsDuStatus du =
              msDunderInvoke(vm, (const MsObjInstance*)it.as.obj, "__next__", 8, NULL, 0, &r);
          if (du == MS_DU_ERR) {
            RUNTIME_ERROR("%s", vm->errMsg);
          }
          if (du == MS_DU_MISS) {
            RUNTIME_ERROR("TypeError: FOR_ITER over non-iterator '%s'", msValueTypeName(&it));
          }
          if (r.kind == MS_VAL_NIL) {  // nil 哨兵表耗尽（06 §5）
            (void)pop(vm);
            ip = t;
            frame = &vm->frames[vm->frameCount - 1];  // 嵌套扩 frames 后重取（同下方路径）
            NEXT();
          }
          msVmPush(vm, r);
          frame = &vm->frames[vm->frameCount - 1];
          NEXT();
        }
```

- [ ] **Step 5: builtins.c nativeNext 实例分支**

`nativeNext`（890 行附近，实参校验后、`msIterNext` 调用前）插入：

```c
  if (msIsInstance(&args[0])) {  // T021：实例 __next__（nil 即耗尽 → nil）
    MsValue r;
    MsDuStatus du = msDunderInvoke(vm, (const MsObjInstance*)args[0].as.obj, "__next__", 8, NULL, 0, &r);
    if (du == MS_DU_ERR) {
      return msValueNil();  // 槽已置
    }
    if (du == MS_DU_MISS) {
      bErr(vm, "TypeError: next expects an iterator");
      return msValueNil();
    }
    return r;  // 耗尽 nil 语义与 nativeNext 一致
  }
```

- [ ] **Step 6: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 30 用例 PASS；全量 0 失败。

- [ ] **Step 7: golden fixture（iterable，任务文档 §5.2）**

`tests/fixtures/dunder/iterable.ms`：

```ms
class Countdown {
    func __init__(n) { this.n = n }

    func __iter__() -> this

    func __next__() {
        if this.n <= 0 {
            return nil
        }
        this.n = this.n - 1
        return this.n + 1
    }
}

for x in Countdown(5) {
    print(x)
}

var squares = [x * x for x in Countdown(4)]
print(squares)

var it = iter(Countdown(2))
print(next(it))
print(next(it))
print(next(it))
```

`tests/fixtures/dunder/iterable.out`：

```text
5
4
3
2
1
[16, 9, 4, 1]
2
1
nil
```

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_iterable --output-on-failure
```

- [ ] **Step 8: 提交**

```powershell
git add src/obj/obj_iter.c src/vm/vm.c src/vm/builtins.c tests/unit/test_dunder.c tests/fixtures/dunder/iterable.*
git commit -m "✨ feat(vm/dunder): iteration protocol for for/comprehensions"
```

---

### Task 8: 调用协议（`__call__` + callable()）

**Files:**
- Modify: `src/vm/vm.c`（OP_CALL 实例被调分支）
- Modify: `src/vm/builtins.c`（nativeCallable）
- Test: `tests/unit/test_dunder.c`、`tests/fixtures/dunder/call_callable.ms` + golden

- [ ] **Step 1: 写失败测试（test_dunder.c 追加）**

```c
TEST(callDunder) {  // instance(...) 触发 __call__（任务表 9 行）
  RunResult r = runSrc(
      "class Adder {\n"
      "    func __init__(k) { this.k = k }\n"
      "    func __call__(x) -> x + this.k\n"
      "}\n"
      "var f = Adder(10)\n"
      "print(f(5))\nprint(f(32))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "15\n42\n", r.out);
}

TEST(callableBuiltin) {  // callable()：__call__ 实例 true / 普通实例 false / 类 true（10 §1）
  RunResult r = runSrc(
      "class F {\n"
      "    func __call__() -> 1\n"
      "}\n"
      "class P {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "print(callable(F()))\n"
      "print(callable(P()))\n"
      "print(callable(F))\n"
      "print(callable(print))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\ntrue\n", r.out);
}

TEST(callNotCallable) {  // 无 __call__ 实例被调 → TypeError
  RunResult r = runSrc(
      "class P {\n"
      "    func hi() -> 1\n"
      "}\n"
      "var p = P()\n"
      "p()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
}
```

（`P` 类体 `__init_` 为普通方法名——验证 callable 对"仅有普通方法"实例为 false。）`main` 追加：`callDunder(&ctx); callableBuiltin(&ctx); callNotCallable(&ctx);`

- [ ] **Step 2: 运行确认失败**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
```

预期：3 新用例 FAIL。

- [ ] **Step 3: vm.c OP_CALL 实例分支**

`msIsCallableObj(&callee)` 分支（1472 行）之后、`TypeError: not callable` 兜底（1498）之前插入：

```c
        if (callee.kind == MS_VAL_OBJ && callee.as.obj->type == MS_OBJ_INSTANCE) {  // T021：__call__
          MsObjInstance* inst = (MsObjInstance*)callee.as.obj;
          MsValue fn;
          if (msDunderFind(vm, inst, "__call__", 8, &fn) && !vm->hasError) {
            // 栈形 [callee, a1..an] → [fn, inst, a1..an]（inst 作帧 slot 0 = this；同 __init__ 装配）
            if (!msVmPush(vm, msValueNil())) {  // 上移占位（扩容安全；溢出槽已置）
              goto dispatchExit;
            }
            MsValue* slot0 = &vm->stack[vm->stackTop - argc - 2];
            memmove(slot0 + 1, slot0, sizeof(MsValue) * (size_t)(argc + 1));
            *slot0 = fn;  // fn 落栈 root（setupCall rest 分配 GC 安全）
            slot0[1] = msValueObj(&inst->head);
            frame->ip = ip;
            if (!msVmSetupCall(vm, argc + 1)) {
              vm->errLine = chunkLineAt(chunk, instrOff);
              goto dispatchExit;
            }
            if ((vm->frames[vm->frameCount - 1].chunk->flags & MS_CHUNK_GENERATOR) != 0) {
              msVmGeneratorSuspendEntry(vm);  // 生成器 __call__ → 入口挂起（协程即结果，同 bound）
              if (vm->hasError) {
                goto dispatchExit;
              }
              frame = &vm->frames[vm->frameCount - 1];
              chunk = frame->chunk;
              code = chunk->code;
              consts = chunk->consts;
              ip = frame->ip;
              NEXT();
            }
            frame = &vm->frames[vm->frameCount - 1];
            chunk = frame->chunk;
            code = chunk->code;
            consts = chunk->consts;
            ip = frame->ip;
            NEXT();
          }
          if (vm->hasError) {
            goto dispatchExit;  // find OOM 槽已置
          }
        }
```

（memmove 窗口含 callee 槽——`[callee, a1..an]` 上移一位后 slot0=fn、slot1=inst：与 `__init__` 路径同构；inst 引用经 callee 槽改写仍存活 ✓。）

- [ ] **Step 4: builtins.c nativeCallable**

替换（979-987）：

```c
// callable(x)：函数/原生/bound/类/__call__ 实例（10 §1；T021 激活类与 __call__ 桩）
static MsValue nativeCallable(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    bErr(vm, "ArgumentError: callable expects 1 argument");
    return msValueNil();
  }
  const MsValue* v = &args[0];
  if (msIsClass(v)) {
    return msValueBool(true);  // 类可调用（实例化）
  }
  if (msIsInstance(v)) {  // __call__ 实例（06 §5）
    MsValue fn;
    bool has = msDunderFind(vm, (const MsObjInstance*)v->as.obj, "__call__", 8, &fn);
    if (!has && vm->hasError) {
      return msValueNil();  // OOM 槽已置
    }
    return msValueBool(has);
  }
  return msValueBool(v->kind == MS_VAL_NATIVE || v->kind == MS_VAL_FUNCTION || msIsCallableObj(v) ||
                     (v->kind == MS_VAL_OBJ && v->as.obj->type == MS_OBJ_BOUND_METHOD));
}
```

- [ ] **Step 5: 构建 + 确认绿**

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug -R ^dunder$ --output-on-failure
ctest --test-dir build -C Debug
```

预期：dunder 33 用例 PASS；全量 0 失败。

- [ ] **Step 6: golden fixture（call_callable，任务文档 §5.2）**

`tests/fixtures/dunder/call_callable.ms`：

```ms
class Multiplier {
    func __init__(k) { this.k = k }

    func __call__(x) -> x * this.k
}

var twice = Multiplier(2)
var triple = Multiplier(3)
print(twice(21))
print(triple(14))
print(callable(twice))
print(callable(Multiplier))

class Plain {
    func hi() -> "hi"
}

print(callable(Plain()))
```

`tests/fixtures/dunder/call_callable.out`：

```text
42
42
true
true
false
```

```powershell
ctest --test-dir build -C Debug -R fixture_dunder_call_callable --output-on-failure
```

- [ ] **Step 7: 提交**

```powershell
git add src/vm/vm.c src/vm/builtins.c tests/unit/test_dunder.c tests/fixtures/dunder/call_callable.*
git commit -m "✨ feat(vm/dunder): __call__ protocol and callable()"
```

---

### Task 9: DoD 终验 + 任务状态更新

**Files:**
- Modify: `docs/tasks/T021-dunder-protocol.md`（状态 ⬜→✅ + DoD 勾选）
- Modify: `docs/tasks/README.md`（总表 T021 行 ⬜→✅）

- [ ] **Step 1: DoD 逐项验证（对照任务文档 §4）**

| DoD 项 | 验证载体（须全绿） |
|--------|--------------------|
| 06 §5 表逐行 dunder 用例 | fixtures：str_fallback（字符串行）、derive_cmp/deep_eq/vector（等价序行）、no_reflect/`binaryAddSub`/`bitwiseDunders`（算术/位/一元行）、container_cls（容器行）、iterable（迭代行）、call_callable（调用行） |
| 03 §6 映射表全运算符 + 无反射 TypeError | `bitwiseDunders` + `noReflectNumericLeft/StringLeft` + no_reflect fixture |
| Vector 标准样例 | fixture vector（`Vector(4, 6)` + map 取值 `a`） |
| 自定义可迭代接入 for 与推导式 | fixture iterable（for 5 行 + 推导式 + next 耗尽 nil） |
| `__getitem__` 切片 tuple/负索引 | `containerGetitemSliceTuple`（tuple(1,3,1)/nil 省略位/step 2）+ container_cls 负索引 |
| hash/eq 规则 | `hashBothUsableAsKey`/`hashEqOnlyRejected`/`hashDefaultInstanceRejected` |

```powershell
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

预期：全量 0 失败（dunder 单测 33 + fixtures 8 + 基线 161）。

- [ ] **Step 2: Release 配置复验（CI 矩阵含 Debug/Release）**

```powershell
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

预期：0 失败。（两个配置共用 build/，符合 AGENTS.md 单一 build 目录约束。）

- [ ] **Step 3: 06 §5/03 §6 文档用例抽验**

对照 `docs/language/06-classes.md` §5 表与 `docs/language/03-expressions.md` §6 表逐行人工核对 fixtures/单测已覆盖；发现缺口 → 补用例后再继续（不缺口则直接过）。

- [ ] **Step 4: 状态更新**

`docs/tasks/T021-dunder-protocol.md` 头部：`- 状态: 未开始` → `- 状态: ✅`；§4 六个 DoD 复选框全部 `- [ ]` → `- [x]`。
`docs/tasks/README.md` 总表 T021 行：`⬜` → `✅`。

- [ ] **Step 5: 提交**

```powershell
git add docs/tasks/T021-dunder-protocol.md docs/tasks/README.md
git commit -m "✅ docs(tasks): mark T021 dunder protocol complete"
```

- [ ] **Step 6: 终验汇总**

```powershell
git log --oneline -10
ctest --test-dir build -C Debug
```

确认 9 个提交齐全（设计规格 + Task 1-9 各一）；全量测试 0 失败。至此 T021 完成，进入 finishing-a-development-branch 流程（合并回 main 由用户决定）。

---

## 自审记录（writing-plans Self-Review）

1. **Spec 覆盖**：设计 §2.1 接口 → Task 1/2/3/4/5 分步落地齐（dunder.h 一次性给出全量声明，实现按任务递进）；§2.2 VM 接线 → Task 2/3/4/5/6/7/8；§2.3 深相等/形态 → Task 1/3/4；§2.4 内置/迭代 → Task 6/7/8；§3 再入纪律 → Task 4 探测实现；§4 语义表 → 各任务用例逐行对应；§6 测试策略 → 单测 33 + fixtures 8。缺口：无。
2. **占位扫描**：无 TBD/TODO/"适当处理"；所有代码块完整。
3. **类型一致性**：`MsDuStatus/MS_DU_*`、`MsDuOp/MS_DU_OP_*`、`MsDuCmp/MS_DU_CMP_*`、`msDunder*` 全文名一致；`kBinArithToDu` 映射表元素序与 BinArith/MsDuOp 声明序一致（ADD..SHR）；`msMapRehash/msMapEnsureRoom` 更名在 Task 4 Step 3 与 Step 4 引用一致。
4. **已知执行期注意**：value.c `listEqualVmDepth` 循环界同时校验 `i < la->count && i < lb->count`（`__eq__` 再入缩短容器防护）；mapForm/setForm 阶段二以实际 push 数为界（Task 1 Step 6 已写）。
