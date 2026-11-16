# T023 异常系统与 defer — 设计规格

- 日期: 2026-11-15
- 任务: docs/tasks/T023-exceptions-defer.md（P6，依赖 T020 ✅）
- 分支: feature/t023-exceptions-defer（worktree .worktrees/mslang-t023；目录 move 被会话占用拒绝，名称保留）
- 状态: 已评审通过（用户确认：e.trace = list[string]；unwinder 方案 A）
- 设计文档: docs/language/07-errors.md 全文、04-statements.md §7、21-bytecode.md §3.7

## 1. 决策记录

| 决策点 | 选择 | 备选（否决原因） |
|--------|------|------------------|
| unwinder 表示 | VM 级 C 数组 tryStack（纯整数记录）+ MsFrame 增 `MsObjList* defers`（扁平 [callee, argc, args…]；惰性创建；gc.c markRoots 增帧标记） | 值栈驻留（破坏栈中性纪律，出口路径手工弹 handler 易错）；堆对象记录（热循环 try 每次分配） |
| 异常类树实现 | 18 个真实 MsObjClass（复用 T020-T022 类/Shape/instanceof/构造调用全机制）；exceptions_data.c 惰性构建 + vm 缓存 + root 标记 | 专用 MsObjException 类型（自定义类 `class AppError : Error` 无法天然工作，违背 DoD） |
| 错误槽切换 | 单一收口 msVmRaiseFromSlot：按既有 "TypeName: msg" errMsg 前缀解析分类 → 构造真实异常实例 → unwind；~95 处调用点零改动；errMsg 保留为 OOM 兜底与兼容面 | 逐点改 RUNTIME_ERROR 签名（95 处机械改动，违背外科手术原则） |
| e.trace 形式 | list[string]，每帧 "file:line:fn"（用户确认） | list[map]（重）；单串（不可编程访问） |
| finally 编译 | 受保护执行段 + 状态槽状态机（任务文档指定）：finally 编译一份，状态 temp ∈ {normal, unwind, return, break/continue}，段尾分发；finally 内 return/throw 自然覆盖（状态永不再分发） | 内联复制到各出口（代码膨胀，违背任务文档指定方案） |
| defer 编译 | 立即求值 callee+args → OP_PUSH_DEFER <u8 argc> 弹栈入帧 defers；OP_RETURN 与 unwind 统一调 msRunFrameDefers（LIFO、逐个尽力、defer 异常替换进行中退出）；先 RUN_DEFERS 再闭合 upvalue | 合成 thunk 闭包（捕获是 cell 非值快照，违背"立即求值快照"语义） |
| uncaught 输出 | 首行 `file:line: TypeName: msg`（与现 ms.c 格式逐字兼容，既有 .err 针与 .code=1 不变）+ traceback 帧行 + 源码行 + `^` 指示；ANSI 彩色，NO_COLOR/非 VT 降级（plat 一次性探测） | 全新首行格式（破坏既有 fixtures .err 前缀针） |
| MATCH_CATCH 类解析 | <const name> 运行时按名查：globals（用户类优先）→ 内置异常类回退；catch 路径冷，不缓存 | 编译期解析（类可能后定义）；IC 缓存（YAGNI） |

## 2. 组件设计

### 2.1 异常类树（新增 src/vm/exceptions_data.c，公开面并入 errors.h）

- 树形（07 §2 全 18 类）：Error → ValueError/TypeError/KeyError/IndexError/ArithmeticError(→ZeroDivisionError)/OverflowError/ArgumentError/AttributeError/RuntimeError(→StackOverflowError, IteratorError)/ImportError/IOError(→FileNotFoundError)/ChannelError/CancelledError；AssertionError 亦挂 Error。
- 构建：msExceptionsEnsure(vm) 惰性（首查/首抛时），18 个 MsObjClass 建类 + 挂 bases + 手工 mro（单继承链线性化），缓存于 vm->excClasses[MS_EXC__COUNT]；gc markRoots 增 msErrorsMarkRoots（缓存数组 + vm->curExc + 各帧 defers）。
- Error 根类行为（C 原生注册）：
  - `__init__(msg)`：置 this.msg = msg（缺省 nil）。
  - `__str__()`：`"TypeName: msg"`（msg 缺失/nil 时 "TypeName: nil" 与容器 str 形态一致）；实例自身类名（子类/自定义孙类自动正确）。
  - `trace` 字段不在 __init__ 预置——THROW 点 msExcAttachTrace 惰性写（Shape 转移链自动承接，无预置字段也保证 GET_ATTR miss 回类查找不受影响）。
- 内置可见性：msBuiltinLookup 增 18 名 → 类值（经 msExceptionsEnsure）；用户全局同名遮蔽优先（LOAD_GLOBAL 已保证 globals 先查）。

### 2.2 unwind 核心（新增 src/vm/errors.c/.h）

```c
typedef struct MsTryRecord {       // vm->tryStack 元素（C 数组，无 GC 值）
  int32_t frameBase;               // 所属帧 base（帧边界归属判定）
  int32_t catchEntry, finallyEntry; // 段入口偏移（0 = 无）
  int32_t savedStackTop;           // PUSH_TRY 时操作数栈顶（unwind 截断基线）
} MsTryRecord;

typedef struct MsUnwindResult { bool handled; int32_t newFrameCount; int32_t newIp; int32_t newStackTop;
  MsValue exc; } MsUnwindResult;
```

- msVmRaise(vm, value)：置 vm->curExc = value（root）→ msExcAttachTrace → dispatchExit（置 hasError）。
- msVmRaiseFromSlot(vm)：errMsg 前缀（首个 ':' 前文本）匹配 18 类名 → 实例化（msg = 去前缀文本）→ msVmRaise；无匹配按 Error；实例化失败（OOM）→ 保持 errMsg 旧路径（hasError 直置，curExc=nil）。
- msVmUnwind(vm)：自当前帧向上：
  1. 先弹 tryStack 中 frameBase == 当前帧的记录（LIFO）：有 catchEntry → 进入 MATCH_CATCH 链（编译器生成的逐类试探序列，见 2.3）：命中 → 截断栈至 savedStackTop、压异常、跳 catch 体（handled；catch 体尾经状态 normal 落 finally）；链尽 → 有 finallyEntry 则弹本记录、截断、压 curExc、置状态槽 unwind、跳 finallyEntry（finally 段尾状态分发 unwind → RERAISE 交回 unwind 循环），无 finally 则本记录弹掉继续下一条记录。
  2. 帧无记录命中 → msRunFrameDefers(当前帧)（LIFO 逐个尽力；defer 异常记末值替换 curExc，不阻其余）→ 弹帧 → 上一帧继续。
  3. 模块帧尽 → handled=false（uncaught，交 tools/ms.c）。
- 记录弹出纪律（编译器与 VM 共同维护的不变量）：每条记录在非 unwind 出口路径上恰经一次 OP_POP_TRY（无 finally 的 try：try 体/catch 体尾与 break/continue 跨越处发射；有 finally 的：统一置 finally 段尾状态分发前的单一 POP_TRY）；unwind 入口（catch 未中入 finally 或记录耗尽）由 VM 弹出且该路径永不落入对应 POP_TRY——两侧互斥，无双重弹出。
- msRunFrameDefers(vm, frame)：逐条（LIFO）msVmCallValue(callee, args)；每条失败记录错误后继续；全部执行完若存在失败 → 以最后的失败值替换进行中退出值（return 值或 curExc）重新走 msVmRaise。
- 帧正常 OP_RETURN 改造：先 msRunFrameDefers（成功路径）→ 再 msVmCloseUpvalues（顺序风险点，闭包 defer 场景单测专设）→ 弹帧。
- 跨執行流（生成器 RESUME 内 unwind）：tryStack 记录随帧存活，生成器挂起帧不弹记录（resume 后仍可捕获）；协程/调度器语义归 T028-T031。

### 2.3 编译方案（src/compiler/compiler.c）

- compileThrow：expr != NULL → 求值 + OP_THROW；裸 throw（catch 块内）→ OP_RERAISE（catch 外裸 throw 报编译错——binder 已保证？否，编译器查 FuncState catchDepth > 0）。
- compileDefer（AST_DEFER）：expr 须为 AST_CALL 形态（其余报编译错"defer requires a call"）；按 CALL 语义求值 callee 与 args（立即求值）→ OP_PUSH_DEFER <u8 argc>（弹 argc+1 值入帧 defers）。
- compileTry（AST_TRY）：
  - 布局：PUSH_TRY <t catch> <t finally> → try 体 → （finally 存在时）置状态 normal + JMP finallyEntry；catch 段（每子句：MATCH_CATCH <const name> 命中 JMP 体 / 不命中落下一条；裸绑定子句无试探直入，绑定 e = 栈顶异常 STORE_LOCAL catch 作用域槽）；finally 段（读状态槽分发）；段尾 POP_TRY（配对弹出本记录，多记录嵌套由编译器保证栈深平衡）；各出口（try 体正常尾、catch 体尾、状态分发尾）汇合。
  - finally 状态槽：temp local（复用 nextTemp 机制），四态 {0 normal, 1 unwind, 2 return, 3 break/continue}；break/continue 跨 finally 时 pending 目标由编译器在各自分发尾恢复（loop 栈查询）。
  - return 跨 finally：求值 → 存 pendingRet temp → 逐层（内→外）置状态 return + JMP 对应 finallyEntry；最外层分发尾 load pendingRet + OP_RETURN。
  - finally 内 return/throw：直接发射 RETURN/THROW——状态分发永不执行，覆盖语义天然成立（OP_RETURN 改造保证 finally 帧出口 defers 仍运行）。
  - catch 裸绑定复核（T008 备注归责）：单 ID 子句且 bindName 恰解析为类名（globals/builtin 类）时——保持裸绑定语义不变（07 §1 兜底捕获优先于类型语义复用，行为一致性风险最小；文档已述裸绑定须在最后）。不做改判。
- MATCH_CATCH 编码细节：<const name> 为类型子句每类型一个（多类型子句 = 逐个试探任一命中即跳体）。

### 2.4 VM 指令接线（src/vm/vm.c）

- OP_PUSH_TRY <t catch> <t finally>：tryStack push {frameBase=当前帧 base, catchEntry, finallyEntry, savedStackTop}（catchEntry/finallyEntry 0 = 无——编译器保证 try 至少一个 catch 或 finally）。
- OP_POP_TRY：弹栈顶记录（编译器配对保证归属）。
- OP_THROW：pop 值 → msVmRaise（trace 构建挂实例；非 instance 值照常传播）。
- OP_MATCH_CATCH <const name>：栈顶（peek 不弹）异常值 instanceof 解析类 → 命中压 true 走 JMP（编译器发射配对）不命中压 false；类名解析失败（globals+builtin 均无）→ 编译错已不可能（运行时全局可删？DEF_GLOBAL 后不可删——按 TypeError 试探全不中，等价裸兜底不捕——文档行为）。
- OP_RERAISE：以 vm->curExc 重抛（不重建 trace）。
- OP_PUSH_DEFER <u8 argc>：帧 defers 惰性建 MsObjList → push [callee, argc, args…]（callee+args 自栈顶弹 argc+1 值）。
- OP_RUN_DEFERS <u8 n>：显式面（n=0 语义 = 当前帧全部）；主要供 OP_RETURN/unwind 内部复用 C 函数。
- RUNTIME_ERROR 宏改造：snprintf errMsg 后改调 msVmRaiseFromSlot（宏体一处改动，95 调用点零改动）。
- bErr/callErr/methodErr 同构：各文件宏尾部统一调 msVmRaiseFromSlot（5 处宏定义体改动）。

### 2.5 traceback 与 uncaught（tools/ms.c + src/plat）

- msExcAttachTrace：vm->frames 自顶向下构建 list[string] "file:line:fn"（file = chunk 名；fn = proto 名，模块帧 `<module>`）；写实例 trace 字段（msShapeFieldSet）。
- uncaught 打印（stderr，exit 1）：
  - 首行 `file:line: TypeName: msg`（errLine 取 trace 首帧行；与现格式兼容）。
  - `Traceback (most recent call last):` + 每帧 `  at fn (file:line)`（throw 点在前，调用者递推）。
  - 源码行：读源文件对应行 + 下一行 `^` 指示（TAB 展开对齐）。
  - 彩色：TTY + VT 可用 + 无 NO_COLOR 时 ANSI（文件名/行号蓝、消息红、源码行默认、^ 绿）；plat 层一次性探测（Windows SetConsoleMode ENABLE_VIRTUAL_TERMINAL_PROCESSING，失败静默降级）。
- 兼容兜底：curExc == nil（OOM 路径）→ 沿用旧 `file:line: errMsg` 打印。

## 3. 涉及文件

- 新增: src/vm/errors.c/.h、src/vm/exceptions_data.c、tests/unit/test_exceptions.c、tests/fixtures/exception/{basics,defer_unwind,finally_paths,traceback,custom_error,err_mapping}.ms（+ .out/.err/.code 侧车）
- 修改: src/compiler/compiler.c（compileTry/compileThrow/compileDefer + MATCH_CATCH 配对发射）、src/vm/vm.c（7 指令 handler + RUNTIME_ERROR 改造 + OP_RETURN defers）、src/vm/vm.h（MsFrame.defers、vm->tryStack/curExc/excClasses、API 面）、src/vm/builtins.c（18 名回查）、src/gc/gc.c（msErrorsMarkRoots 接入）、tools/ms.c（uncaught 打印）、src/plat（VT 探测，plat_io 或新 plat_term）、tests/CMakeLists.txt（test_exceptions 注册）
- 修订（实现后勘误）：parser/binder 实际有三处增量——T008 已含 defer/try 语法解析，本任务补 typed-catch 尾随绑定产生式、内置 19 名单 ID 子句改判（parser 表 + binder 重写）、AstCatchClause.bindSlot 登记；spec 初稿"不动: parser/binder"以本行为准

## 4. 验收对照（DoD）

- 07 §1-§5 全部示例输出逐字匹配（含 defer→catch 顺序例）→ fixtures/exception/basics + defer_unwind
- finally 四路径（正常/捕获/再抛/嵌套）+ 覆盖 return/throw → finally_paths
- 裸 throw 重抛保留 traceback（行号断言）→ 单测 RERAISE 用例（trace 首帧行号断言）
- 自定义异常类可抛可捕 → custom_error
- 既有 fixtures "stderr TypeName/退出码 1" 行为不变 → 全量 ctest 回归
- uncaught traceback 格式符合 20 §1 风格 → traceback.ms（.code=1、.err 首行针、.out 全量 golden）

## 5. 风险与缓解

- unwind 与闭包闭合顺序（defer 内闭包读已闭合值）→ 单测专设：defer 注册闭包捕获局部 cell，defer 执行时读值断言。
- MSVC /W4 /WX + 测试代码 C4127 → 沿用 test_harness 豁免宏。
- tryStack 与嵌套 msVmRunFrames（__init__/native 调用）交互：entry 收口语义——嵌套执行内 unwind 只搜其内帧记录；tryStack 记录带 frameBase 且嵌套帧 base 单调递增，天然隔离。
- defer 内异常替换语义与 GC（替换值 root）→ curExc 全程 root 标记。
- 生成器帧挂起时 tryStack 记录滞留 → 记录生命周期 = 帧生命周期；生成器销毁（T019 GC free）须清其记录 → generator free 钩子按 frameBase 扫描弹出（或记录归 generator 对象所有——采用前者，全帧废弃时统一扫弃）。
