# T029 抢占与 go 语句/Future 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 协作式抢占（CHECK_SAFEPOINT 预算让出）、SPAWN 与 `go` 表达式（返回 Future）、异常跨 goroutine 隔离、await 最小形态
（join）、`runtime.cancel` 语义、`goroutineStats` 埋点与 `MS_BG_WAIT_MS` 退出策略；在单 mutator 时间片模型下 ctest 207 → 215 零回归。

**Architecture:** T028"寄存器换入换出"扩容——错误槽与 `callDepth` 纳入 `MsGCtx` 按 G 换出；`MsSched.vmLock` 串行化全部字节码 G
（GC 核心零改动）；一次运行以"让出 / await 挂起 / 结束"三态收口。`go` 入口 = thunk 微 chunk `[CALL argc flags][RETURN]`（复用 OP_CALL
全部分支）；Future = `MS_OBJ_FUTURE` 堆对象（`g->future` 为 GC root）。spec: `docs/superpowers/specs/2026-12-06-t029-preemption-go-future-design.md`
（§1 裁决 1–16 为准绳）。

**Tech Stack:** C11（MSVC /W4 /WX + GCC/Clang -Wall -Wextra -Werror -Wshadow）、CMake Ninja、ctest、plat 线程/原子封装。

**构建/测试命令（工作目录 = WorkTree 工程 `C:\Workspace\Repositories\study\.worktrees\t029-preemption-go-future\aicode\mslang-cc`，全程一致）：**

- 构建: `cmake --build build`（新增源文件 / 测试后同此命令——`file(GLOB … CONFIGURE_DEPENDS)` 自动重配置）
- 全量: `ctest --test-dir build --output-on-failure`（基线 207/207；Task 1 后 208，Task 3 后 214，Task 4 后 215 = 最终）
- 单测程序: `ctest --test-dir build -R "^go_future$" --output-on-failure`；单用例 `build\tests\test_go_future.exe <序号>`
  （无参跑全部；序号 = 用例表下标，自 0 起）
- fixture 子集: `ctest --test-dir build -R "fixture_(go_|modules_go_await)" --output-on-failure`
- clang 门禁（本机 `C:\Tools\LLVM\bin\clang.exe` 18.x，GNU 前端 + MSVC ABI，无 sanitizer）: 复用同一 `build/`（不新建构建目录）——
  `Remove-Item build\CMakeCache.txt` 后 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang`，
  `cmake --build build` 零告警 + 全量 ctest；门禁后 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=cl`
  切回并 `cmake --build build --clean-first`
- **控制台编码纪律（务必遵守）**: `rules.ninja` 以 CP936 控制台下 `cl /showIncludes` 输出探测依赖前缀；构建时**禁止**改动控制台编码
  （`[Console]::OutputEncoding`、`chcp`、`$OutputEncoding`）——否则 Ninja 静默丢失头文件依赖记录。工具里中文显示为乱码属正常。
- **提交纪律**: emoji 提交信息**不得**写在 PowerShell 命令行（CP936 转码损坏）——用 write 工具把信息写入
  `C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt`（UTF-8），再 `git add <路径>; git commit -q -F <该文件>`。
  格式 `<gitmoji> <type>(<scope>): <message>`；文本 UTF-8 无 BOM、LF、无行尾空白；每次 write/edit ≤ 100 行。
- env 注入（手工复现）: `$env:MS_SCHED_WORKERS='1'; …; $env:MS_SCHED_WORKERS=''`

**关键既有事实（侦察结论；行号为基线 `4d67c4e9a` 的行号，工程师勿重新探索）：**

- `MsGCtx` `src/sched/sched.h:26-35`；`MsG` `:39-49`；`MsSched` `:70-92`；`msSchedSafePoint` 声明 `:132`（T028 空钩子）。
- `src/sched/sched.c`: `msSchedInit` `:104-128`；`msSchedFree` `:130-155`；`msGNew` `:158-173`；`msGEnter` / `msGLeave` `:201-249`；
  `globalPushLocked` `:268`；`msSchedGlobalLen` `:307-312`；`hasRunnableLocked` `:372-379`；`msSchedSafePoint` `:414-416`；
  `msSchedMarkRoots` `:444-460`。
- `src/sched/worker.c` 全文 122 行: `msWorkerRun` `:10-38`、`msSchedFindWork` `:41-54`、`msWorkerLoop` `:56-65`、`msSchedStart` / `msSchedStop`
  `:69-91`、`msSchedMain` `:96-122`。
- `src/vm/vm.h`: `MsVM` `:76-109`（`g` 字段 `:100`、`msVmRun` 声明 `:117`）；`src/vm/vm.c`: `msVmInit` `:89-147`（`vm->out` `:124`、
  `msSchedInit` `:136`）；`msVmFree` 的 `vm: cache hit=` 行 `:156-157`；`msVmRunFrames` 局部 `:645-656`、dispatchTable 初始化 `:727-731`、
  `SET_HANDLER(OP_CHECK_SAFEPOINT)` `:806`；`OP_RETURN` 的 `frameCount == 0` 分支 `:2454-2457`；`OP_CHECK_SAFEPOINT` `:3213-3218`；
  函数尾 `dispatchExit` 块 + `return` `:3419-3436`（唯一出口；`RESUME_DISPATCH` 为真 goto）。
- `src/vm/errors.c`: `msVmRaise` `:175`、`msVmRaiseFromSlot` `:191`（幂等）、`msErrorsMarkRoots` `:16-25`；原生错误约定 = 写 `errMsg` +
  `msVmRaiseFromSlot(vm, -1)`（`builtins.c` `bErr` `:29-35`）。
- `src/vm/value.c`: `msValueTypeName` 的 WEAKREF 行 `:570-571`；`msValueToStr` 的 WEAKREF 行 `:650-651`（非 string 对象经
  `fallbackForm` → `msValueToStr`）。`print` 多参以空格分隔；`type(7)` = `int`。
- `src/compiler/compiler.c`: `compileComprBody` 的 `lTop` `:700`；`compileExpr` 的 `AST_CALL` `:977-1016`、`default:` `:1078-1081`；
  `compileFuncProto` 体发射 `:1765-1772`；`compileFor`（in 式 `lTop` `:1943`、三式 `lTop` `:1981`）；`compileWhile` `lTop` `:2023`。
  `emitConstOp(fs, OP_CALL_METHOD, k, n->line)` 在 `:691` 与 `:1002` 各出现一次（编辑须带上下文）。
- `src/compiler/chunk.c`: `msOpLayouts` 的 SPAWN 行 `:195`（`OPL_NONE`）；`disasm.c:168` `callFlags`；`serialize.h:13`
  `MS_COMPILER_VERSION 1u`（T025 纪律: 改指令编码必须 bump；`test_msc_serialize` 以宏比对，位翻转用例 3 ≠ 2 仍成立）。
- `src/module/builtin_libs.c`: `buildMath` `:23-27`、表 `:29-35`、`msBuiltinLibLookup` `:37-44`、`msBuiltinLibBuild` `:46-74`。
  bare `import "runtime"` 绑定路径基名 `runtime`（`compiler.c:1254-1264`）。
- `tools/ms.c`: `printUncaught` `:264-310`（static，读 `vm->curExc/errMsg/errLine`）、`runScript` `:313-358`（`msVmInit` `:334`）。
- `MS_ARRAY_PUSH`（`common.h:27-36`）OOM 即断言——waiters 直接用该宏。CMake 对静态库循环依赖在 link 行重复展开
  （`ms_module → ms_sched` 新增符号可解析）。
- 测试框架: `tests/unit/test_harness.h`（`TEST(name)` → `static void name(TestCtx* ctx)`；`EXPECT/EXPECT_EQ/EXPECT_STREQ`；
  `EXPECT_EQ` 实参不得带副作用）；`tests/unit/run_src_drive.h`（须首入；`RunResult`/`runSrc`/`slurpTmp`——后者 fclose 入参）；
  `compileSrc` / `main` 驱动模式抄 `tests/unit/test_sched.c:632-651`、`:820-861`。
- conformance `.bc` 快照 5 个（`tests/conformance/21-bc-01..05`，LF）——仅 `21-bc-05-doc-example` 含函数与调用，插桩后实际变化，其余 4 个
  逐字节不变；`05-func-await-toplevel` 现期望 `.code` = 3（await 尚未支持）。
- 另有两处既有期望随 CHECK_SAFEPOINT 插桩变化: `tests/unit/test_compiler_basic.c`（8 用例 50 条按下标断言函数原型的精确指令序列）、
  `tests/fixtures/vm-basic/trace_dump.out`（`--trace` 逐指令日志金样）。
- `msVmRunFrames` 的直写槽错误（`OP_INHERIT_INIT` 的 SyntaxError 等）只置 `hasError`、不 unwind 而留帧返回——worker 的结束判定须把
  "带错误返回"视同 G 结束（见 Step 1.5 代码注释）。
- 模块型 fixture 仅 `tests/fixtures/modules/<case>/main.ms` 注册为用例（其余 `.ms` 为被导入 helper）。

---

## Task 1: 基座——per-G 错误槽、vmLock、让出与收尾截止、stats 行、CHECK_SAFEPOINT 插桩

**Files:**
- Modify: `src/sched/sched.h`、`src/sched/sched.c`、`src/sched/worker.c`（整文件重写）、`src/vm/vm.c`、`src/compiler/compiler.c`、
  `src/compiler/serialize.h`、`tests/CMakeLists.txt`
- Create: `tests/unit/test_go_future.c`
- Regenerate: `tests/conformance/21-bc-01..05.bc`（反汇编快照随 CHECK_SAFEPOINT 插桩变化）

- [ ] **Step 1.1: 写失败测试**（`tests/unit/test_go_future.c` 新建；分三次写入）

第 1 次写入（文件头至输出捕获助手；`onUncaught` 钩子面 Task 2 再加）:

```c
// T029 抢占与 go/Future 单测：让出 / per-G 错误槽 / 退出策略 → Future 与 SPAWN → await 与异常隔离 → cancel 与 runtime
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "plat/plat_time.h"
#include "sched/sched.h"
#include "test_harness.h"

static void setEnv(const char* k, const char* v) {
#ifdef _MSC_VER
  char buf[64];
  snprintf(buf, sizeof(buf), "%s=%s", k, v);
  _putenv(buf);
#else
  setenv(k, v, 1);
#endif
}

// 假 G：向捕获的 stdout 写一行文本（让出用例的"后台工作"替身）
typedef struct Say {
  FILE* out;
  const char* text;
} Say;

static void sayFn(MsG* g) {
  Say* say = g->arg;
  fputs(say->text, say->out);
}

// 前端 + 编译（同 run_src_drive.h 之序）；VM 由调用方接管。false = 编译失败（arena 已清）
static bool compileSrc(const char* src, Chunk* c, AstArena* arena) {
  astArenaInit(arena);
  MsDiagSink diags = {0};
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "t.ms", arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod == NULL) {
    astArenaDestroy(arena);
    return false;
  }
  Binder b;
  binderInit(&b, arena, "t.ms", &diags);
  binderBind(&b, mod);
  binderDestroy(&b);
  if (!compilerCompile(mod, c, "t.ms", &diags)) {
    astArenaDestroy(arena);
    return false;
  }
  return true;
}

// go 用例运行面：stdout 捕获 + run 后的 VM 句柄（调用方观测调度器 / globals，再 goRunFree）
typedef struct GoRun {
  MsVM vm;
  Chunk c;
  AstArena arena;
  FILE* out;
  bool ok;
} GoRun;

static void goRunInit(GoRun* g, const char* src) {
  FILE* out = tmpfile();  // MSVC：声明即初始化形——赋值形触发 C4996（同 test_runner_selftest.c）
  g->out = out;
  g->ok = compileSrc(src, &g->c, &g->arena);
  if (g->ok) {
    msVmInit(&g->vm);
    g->vm.out = g->out;
  }
}

static void goRunFree(GoRun* g) {
  if (g->ok) {
    msVmFree(&g->vm);
    chunkFree(&g->c);
    astArenaDestroy(&g->arena);
  }
  if (g->out != NULL) {
    fclose(g->out);
  }
}

// 取走 stdout 捕获（malloc，调用方 free；文件随之关闭——其后 g->out 不可再用）
static char* goOut(GoRun* g) {
  char* text = slurpTmp(g->out);
  g->out = NULL;
  return text;
}
```

第 2 次写入（追加；用例 0–3）:

```c
TEST(perGErrorSlots) {  // 错误槽 / callDepth 随 G 换入换出（异常隔离的根 mechanism）
  MsVM vm;
  msVmInit(&vm);
  MsG* main = vm.g;
  MsG* f = msGNew(vm.sched, NULL, NULL);
  snprintf(vm.errMsg, sizeof(vm.errMsg), "outer");
  vm.hasError = true;
  vm.errLine = 7;
  vm.callDepth = 3;
  msGEnter(&vm, f);  // f 换入：错误槽是 f 自己的干净状态
  EXPECT(ctx, !vm.hasError && vm.errMsg[0] == '\0' && vm.errLine == -1 && msIsNil(&vm.curExc));
  EXPECT_EQ(ctx, 0, vm.callDepth);
  snprintf(vm.errMsg, sizeof(vm.errMsg), "inner");
  vm.hasError = true;
  msGLeave(&vm);
  EXPECT(ctx, f->ctx.hasError && strcmp(f->ctx.errMsg, "inner") == 0);
  EXPECT(ctx, !vm.hasError && vm.errMsg[0] == '\0');
  msGEnter(&vm, main);  // 主 G 换回：其错误槽原样
  EXPECT(ctx, vm.hasError && strcmp(vm.errMsg, "outer") == 0 && vm.errLine == 7 && vm.callDepth == 3);
  vm.hasError = false;
  msVmFree(&vm);
}

TEST(yieldLetsQueuedGRun) {  // 单 worker + 预入队假 G：主 G 热循环让出，假 G 先于 "main done"；run 后主 G 已换回
  setEnv("MS_SCHED_WORKERS", "1");
  GoRun g;
  goRunInit(&g, "var n = 0\nfor i in range(200000) { n += i }\nprint(\"main done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    Say say = {g.out, "fake\n"};
    msSchedEnqueue(g.vm.sched, msGNew(g.vm.sched, sayFn, &say));
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "fake\nmain done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.g == g.vm.sched->mainG);  // msSchedMain 返回前换回主 G：宿主观测面不变
    EXPECT(ctx, g.vm.sched->yieldCount >= 1);
  }
  setEnv("MS_SCHED_WORKERS", "");
  goRunFree(&g);
}

TEST(singleGNeverYields) {  // 单 G 长循环（跨多次预算耗尽）零让出：既有语义不变
  GoRun g;
  goRunInit(&g, "var n = 0\nfor i in range(20000) { n += i }\nprint(n)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "199990000\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 0, (int32_t)g.vm.sched->yieldCount);
  }
  goRunFree(&g);
}

TEST(deadlineForcesYield) {  // 收尾截止已过（bgDeadline 置于过去）：热循环 G 在检查点让出
  GoRun g;
  goRunInit(&g, "var n = 0\nfor i in range(20000) { n += i }\nprint(n)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    g.vm.sched->backgroundWaitMs = 1;
    platAtomicStore(&g.vm.sched->bgDeadline, platTimeMonotonicMs() - 1, memory_order_release);
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "199990000\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.sched->yieldCount >= 1);
  }
  goRunFree(&g);
}
```
第 3 次写入（追加；用例 4–5 + 驱动）:

```c
TEST(bgWaitEnv) {  // MS_BG_WAIT_MS：十进制正整数生效；前导空白 / 尾随垃圾 / 非正 / 空 = 0；msSchedInit 读入
  setEnv("MS_BG_WAIT_MS", "500");
  EXPECT_EQ(ctx, 500, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", " 12");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "12x");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "-5");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "");
  EXPECT_EQ(ctx, 0, msBackgroundWaitMs());
  setEnv("MS_BG_WAIT_MS", "250");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_BG_WAIT_MS", "");
  EXPECT_EQ(ctx, 250, vm.sched->backgroundWaitMs);
  msVmFree(&vm);
}

TEST(statsLine) {  // goroutineStats 一行：各状态计数 / runq 深度 / 窃取 / spawn / 让出 / 时间片
  GoRun g;
  goRunInit(&g, "print(\"hi\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char line[256];
    const int32_t n = msSchedStatsLine(g.vm.sched, line, sizeof(line));
    EXPECT(ctx, n > 0 && n < (int32_t)sizeof(line));
    EXPECT(ctx, strstr(line, "sched: runnable=0 running=0 waiting=0 sleeping=0 dead=1 runq=0 steals=0 ") == line);
    EXPECT(ctx, strstr(line, " spawned=0 yields=0 slice_us=") != NULL);
  }
  goRunFree(&g);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      perGErrorSlots,
      yieldLetsQueuedGRun,
      singleGNeverYields,
      deadlineForcesYield,
      bgWaitEnv,
      statsLine,
  };
  int total = (int)(sizeof(tests) / sizeof(tests[0]));
  for (int i = 0; i < total; i++) {
    if (only < 0 || only == i) {
      tests[i](&ctx);
    }
  }
  if (ctx.failures == 0) {
    printf("all tests passed\n");
  }
  return ctx.failures == 0 ? 0 : 1;
}
```

- [ ] **Step 1.2: 注册单测并确认红**

`tests/CMakeLists.txt` 末行（`ms_add_test(sched …)  # T028：…`）之后追加:

```cmake
ms_add_test(go_future ms_sched ms_vm ms_obj ms_gc ms_compiler ms_binder)  # T029：抢占 / go / Future
```

Run: `cmake --build build`
Expected: 编译失败——`msBackgroundWaitMs` / `msSchedStatsLine` / `yieldCount` / `bgDeadline`"未定义的标识符"（测试先行红）。

- [ ] **Step 1.3: `src/sched/sched.h`——类型与 API**（6 处编辑）

(1) `MsGCtx` 尾部追加字段——将

```c
  int32_t safepointBudget;
} MsGCtx;
```

替换为

```c
  int32_t safepointBudget;
  // T029：错误槽与 C 层重入深度按 G 换入换出（异常隔离的根 mechanism，spec 裁决 2）；curExc 为 GC root
  bool hasError;
  char errMsg[240];
  int32_t errLine;
  MsValue curExc;
  int32_t callDepth;
} MsGCtx;
```

(2) 前向声明——将 `typedef struct MsM MsM;`（紧邻 `struct MsG {` 之前）替换为

```c
typedef struct MsM MsM;
typedef struct MsObjFuture MsObjFuture;    // Future 对象（sched/future.h；按指针避免头环）
typedef struct MsSpawnThunk MsSpawnThunk;  // go 入口 thunk（vm/spawn.h；按指针避免头环）
```
(3) `MsG` 尾部——将 `  MsG* nextAll;  // allG 链` 及其后的 `};` 替换为

```c
  MsG* nextAll;  // allG 链
  // ---- T029（字节码 G）：除 cancel 外均由运行它的 worker 在 vmLock 内读写 ----
  MsObjFuture* future;  // go-Future：G 的 GC root（msSchedMarkRoots）；G 死亡时置 NULL
  MsSpawnThunk* thunk;  // go 入口 thunk；G 死亡 / msSchedFree 时 free（单块分配）
  int32_t runDepth;     // msVmRunFrames 嵌套深度；1 = 最外层（唯一可让出 / 挂起的层）
  PlatAtomic cancel;    // 取消标记：runtime.cancel 置位，目标 G 下一预算耗尽的检查点消费（relaxed）
};
```

(4) `MsSched`——将 `  int32_t backgroundWaitMs;  // runtime.backgroundWaitMs（24 §4；缺省 0 = 主 G 结束即退出；模块归 T036）` 替换为

```c
  int32_t backgroundWaitMs;  // runtime.backgroundWaitMs（24 §4；env MS_BG_WAIT_MS；缺省 0 = 主 G 结束即退出；模块归 T036）
  PlatAtomic bgDeadline;     // T029：主 G 结束后的收尾截止（ms，单调钟；< 0 = 未起算）。写者主线程（release），
                             // 读者为持 vmLock 的 worker（acquire）
  PlatMutex vmLock;          // T029 单 mutator 大锁：字节码 G 的 enter / 执行 / leave / GC 枚举 / 错误槽读写只在持锁线程
  // ---- T029 统计（vmLock 内写；msSchedStatsLine 读）----
  ms_u64 spawnCount;  // SPAWN 次数
  ms_u64 yieldCount;  // 让出次数
  ms_u64 sliceCount;  // 字节码 G 时间片（一次运行）计数
  ms_u64 sliceNs;     // 时间片累计耗时（ns）
```

(5) API——将 `void msSchedSafePoint(MsVM* vm);  // CHECK_SAFEPOINT 统一入口（T028 空钩子；T029 抢占决策）` 替换为

```c
// ---- T029 ----
typedef enum MsSafePoint { MS_SP_RUN = 0, MS_SP_YIELD, MS_SP_CANCEL } MsSafePoint;
// CHECK_SAFEPOINT 统一入口（预算耗尽时调用，spec §3.2）。CANCEL = 取消标记已取走（调用方抛 CancelledError）；
// YIELD = 当前 G 应让出（调用方保存 ip 后退出 dispatch）；RUN = 续行。调用方为持 vmLock 的 mutator
MsSafePoint msSchedSafePoint(MsVM* vm);
// 让出的 G 入全局 runq 尾且不唤醒 worker（findWork 本地优先——回本地尾会饿死全局队列的 G；Go 同款）
void msSchedDefer(MsSched* s, MsG* g);
// goroutineStats 一行文本（24 §9；runtime 模块与 MS_VM_STATS 报表共用）；返回 snprintf 语义长度。
// 调用方须为持 vmLock 的 mutator，或调度器已停（内部取 mu / runq 锁）
int32_t msSchedStatsLine(MsSched* s, char* buf, int32_t cap);
// env MS_BG_WAIT_MS（十进制 ms）：前导空白 / 尾随垃圾 / 非正 / 超一小时一律回落 0
int32_t msBackgroundWaitMs(void);
```

(6) 文件头第 2 行注释——将 `// 寄存器换入换出（spec §2 不变式）。多 worker 并发执行字节码归 T029（per-worker 活寄存器）` 替换为
`// 寄存器换入换出（spec §2 不变式）。T029：单 mutator 时间片——字节码 G 的执行由 vmLock 串行化（真并行见 T029 spec §8）`

- [ ] **Step 1.4: `src/sched/sched.c`——换入换出、初始化 / 释放、让出与收尾判定、root 标记、stats 行、env**（10 处编辑）

(a) include——在 `#include "gc/gc.h"` 之前插入 `#include "plat/plat_time.h"`（平台头先于项目其他模块）。

(b) `msSchedInit`——将

```c
  platMutexInit(&s->mu);
  platCondInit(&s->cond);
  platAtomicInit(&s->stealCount, 0);
```

替换为

```c
  platMutexInit(&s->mu);
  platCondInit(&s->cond);
  platMutexInit(&s->vmLock);  // T029
  platAtomicInit(&s->stealCount, 0);
  platAtomicInit(&s->bgDeadline, -1);  // T029：< 0 = 收尾截止未起算
  s->backgroundWaitMs = msBackgroundWaitMs();
```

(c) `msSchedFree`——将 `    free(g->ctx.tryStack);` 与其后的 `    free(g);` 两行之间插入

```c
    free(g->thunk);  // T029：未跑完的 go 入口 thunk（单块 calloc；chunk.code 自指体内，不可 chunkFree）
```

并将

```c
  platCondDestroy(&s->cond);
  platMutexDestroy(&s->mu);
```

替换为

```c
  platCondDestroy(&s->cond);
  platMutexDestroy(&s->vmLock);  // T029
  platMutexDestroy(&s->mu);
```
(d) `msGNew`——在 `  g->stackMaxBytes = s->stackMaxBytes;` 之后插入两行

```c
  platAtomicInit(&g->cancel, 0);  // T029
  g->ctx.errLine = -1;  // T029：换出态错误槽自创建即"无错误"基线（同 msVmInit）——首次换入得到的才是干净槽
```

(e) `msGEnter`——将

```c
  vm->safepointBudget = c->safepointBudget;
  memset(c, 0, sizeof(*c));  // 所有权移出：RUNNING 期间 ctx 全零（不变式）
  vm->g = g;
```

替换为

```c
  vm->safepointBudget = c->safepointBudget;
  // T029：错误槽 / C 层重入深度随 G 换入（MsVM 错误槽恒属于 vm->g）
  vm->hasError = c->hasError;
  memcpy(vm->errMsg, c->errMsg, sizeof(vm->errMsg));
  vm->errLine = c->errLine;
  vm->curExc = c->curExc;
  vm->callDepth = c->callDepth;
  memset(c, 0, sizeof(*c));  // 所有权移出：RUNNING 期间 ctx 全零（不变式）
  vm->g = g;
```

(f) `msGLeave`——将

```c
  c->safepointBudget = vm->safepointBudget;
  vm->stack = NULL;
```

替换为

```c
  c->safepointBudget = vm->safepointBudget;
  // T029：错误槽 / C 层重入深度随 G 换出（parked G 的 curExc 由 msSchedMarkRoots 标记）
  c->hasError = vm->hasError;
  memcpy(c->errMsg, vm->errMsg, sizeof(vm->errMsg));
  c->errLine = vm->errLine;
  c->curExc = vm->curExc;
  c->callDepth = vm->callDepth;
  vm->hasError = false;
  vm->errMsg[0] = '\0';
  vm->errLine = -1;
  vm->curExc = msValueNil();
  vm->callDepth = 0;
  vm->stack = NULL;
```

(g) 新增 `msSchedDefer`——在 `msSchedGlobalLen` 函数之后、`static int32_t stealHalf` 之前插入

```c
void msSchedDefer(MsSched* s, MsG* g) {  // 不唤醒：让出方自身的 findWork 立即取回（或被清醒的 worker 取走）
  platMutexLock(&s->mu);
  globalPushLocked(s, g);
  platMutexUnlock(&s->mu);
}
```

(h) `msSchedSafePoint`——将整个函数（`void msSchedSafePoint(MsVM* vm) {  // CHECK_SAFEPOINT 统一入口：T028 无抢占——空操作（T029 预算耗尽且 runq 非空 → yield）`
及其 `(void)vm;` 体）替换为

```c
// 让出判定（stop 与 RUNNABLE 同在 mu 内：一次加锁）
static bool yieldWantedLocked(const MsSched* s) {
  return s->stop || hasRunnableLocked(s);
}

// CHECK_SAFEPOINT 统一入口（预算耗尽时调用，spec §3.2）。调用方为持 vmLock 的 mutator
MsSafePoint msSchedSafePoint(MsVM* vm) {
  MsSched* s = vm->sched;
  MsG* g = vm->g;
  if (platAtomicLoad(&g->cancel, memory_order_relaxed) != 0) {  // 取消注入（08 §7）：标记取走即交付一次
    platAtomicStore(&g->cancel, 0, memory_order_relaxed);
    return MS_SP_CANCEL;
  }
  if (g->runDepth != 1) {
    return MS_SP_RUN;  // 嵌套执行层（原生回调 / 模块 init / 生成器恢复）的 C 栈无法安全回卷——不让出
  }
  if (s->backgroundWaitMs > 0) {  // 收尾截止已过：让出后由主循环收口（该 G 不再被取走）
    const ms_i64 deadline = platAtomicLoad(&s->bgDeadline, memory_order_acquire);
    if (deadline >= 0 && platTimeMonotonicMs() >= deadline) {
      return MS_SP_YIELD;
    }
  }
  platMutexLock(&s->mu);
  const bool yield = yieldWantedLocked(s);
  platMutexUnlock(&s->mu);
  return yield ? MS_SP_YIELD : MS_SP_RUN;  // 单 G 时零让出：既有语义不变
}
```

(i) `msSchedMarkRoots`——将

```c
  for (MsG* g = vm->sched->allG; g != NULL; g = g->nextAll) {
    if (g == vm->g) {
      continue;
    }
    MsGCtx* c = &g->ctx;
    gcMarkValueRange(vm, c->stack, c->stackTop);
```

替换为

```c
  for (MsG* g = vm->sched->allG; g != NULL; g = g->nextAll) {
    gcMarkObjField(vm, &g->future);  // T029：go-Future 是 G 的 root（脚本弃置 Future 后子 G 仍须安全完成）
    if (g == vm->g) {
      continue;
    }
    MsGCtx* c = &g->ctx;
    gcMarkValueRange(vm, c->stack, c->stackTop);
    gcMarkSlot(vm, &c->curExc);  // T029：parked G 进行中的异常（nil 时 gcMarkSlot 自行跳过）
```

并把该函数上方注释行 `// allG 无锁遍历：T028 单 mutator——链唯一写者 msGNew 与 GC 同在主线程；T029 多 mutator 须经 safepoint 停稳后枚举`
替换为 `// allG 无锁遍历：T029 单 mutator 时间片——字节码 G 的枚举（GC）与入链 msGNew（SPAWN）同在持 vmLock 的线程`；
`sched.h` 中 `MsSched.allG` 的第二行注释（`// T028 root 枚举无锁——单 mutator，依据见 msSchedMarkRoots 注释；T029 多 mutator 须 safepoint 停稳`）
同口径替换为 `  // T029：root 枚举无锁——字节码 G 的枚举与入链同在持 vmLock 的线程，依据见 msSchedMarkRoots 注释`。
(j) `src/sched/sched.c` 文件末尾追加两个函数:

```c
// goroutineStats 一行文本（24 §9；runtime 模块与 MS_VM_STATS 报表共用）
int32_t msSchedStatsLine(MsSched* s, char* buf, int32_t cap) {
  int32_t runq = msSchedGlobalLen(s);
  for (int32_t i = 0; i < s->workerCount; i++) {
    runq += msSchedRunqLen(&s->workers[i]);
  }
  const ms_u64 sliceUs = s->sliceCount > 0 ? s->sliceNs / s->sliceCount / 1000u : 0;
  return snprintf(buf, cap,
                  "sched: runnable=%d running=%d waiting=%d sleeping=%d dead=%d runq=%d steals=%d "
                  "spawned=%llu yields=%llu slice_us=%llu",
                  msSchedCountState(s, MS_G_RUNNABLE), msSchedCountState(s, MS_G_RUNNING),
                  msSchedCountState(s, MS_G_WAITING), msSchedCountState(s, MS_G_SLEEPING),
                  msSchedCountState(s, MS_G_DEAD), runq, msSchedStealCount(s), (unsigned long long)s->spawnCount,
                  (unsigned long long)s->yieldCount, (unsigned long long)sliceUs);
}

// env MS_BG_WAIT_MS（十进制 ms）：前导空白（strtol 自行跳过，须前置拦截）/ 尾随垃圾 / 非正 / 超一小时回落 0
int32_t msBackgroundWaitMs(void) {
  const char* env = getenv("MS_BG_WAIT_MS");
  if (env != NULL && env[0] > ' ') {
    char* end = NULL;
    const long v = strtol(env, &end, 10);
    if (end != env && *end == '\0' && v > 0 && v <= 3600000L) {
      return (int32_t)v;
    }
  }
  return 0;
}
```

- [ ] **Step 1.5: `src/sched/worker.c` 整文件重写**（两次写入：A 段用 write 覆盖；B 段用 edit 追加于 A 段末尾）

A 段:

```c
// worker 循环（T028）：执行 G / 取 G / park / 线程池启停 / 主线程入口（spec §3）。
// T029：字节码 G 持 vmLock 运行（单 mutator 时间片），一次运行以让出 / 结束收口
#include "sched/sched.h"

#include <stdio.h>
#include <stdlib.h>

#include "plat/plat_time.h"
#include "vm/call.h"

// 字节码 G 的一次运行（持 vmLock）；返回 true = G 已结束（入口帧弹出）。让出 → RUNNABLE 入全局 runq 尾
// （msSchedDefer：不唤醒——本 worker 的 findWork 紧随其后）
static bool runBytecodeG(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  MsVM* vm = s->vm;
  platMutexLock(&s->vmLock);  // T029 单 mutator：同一时刻至多一个 worker 执行字节码
  const ms_i64 t0 = platTimeMonotonicNs();
  msGEnter(vm, g);
  if (vm->frameCount > 0) {
    msVmRunFrames(vm);
  }
  // 结束 = 入口帧弹出 ∨ 错误槽已置。直写槽错误（OP_INHERIT_INIT 的 SyntaxError 等）只置 hasError、不 unwind 而留帧返回——
  // 若误判为让出会入队 → 取走 → PRE_DISPATCH 见错即退 → 再入队，无限循环。让出 / 挂起路径必无错误（PRE_DISPATCH 把关）
  const bool finished = vm->frameCount == 0 || vm->hasError;
  if (!finished && g->state == MS_G_RUNNING) {
    msGSetState(s, g, MS_G_RUNNABLE);
    msSchedDefer(s, g);
    s->yieldCount++;
  }
  s->sliceNs += (ms_u64)(platTimeMonotonicNs() - t0);
  s->sliceCount++;
  msGLeave(vm);
  platMutexUnlock(&s->vmLock);
  return finished;
}

// 执行一个 G 至让出 / 结束：C 入口直调；字节码 G 换入 → msVmRunFrames → 换出。结束时终态 DEAD（T028 假 G 语义不变）
void msWorkerRun(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  msGSetState(s, g, MS_G_RUNNING);
  m->current = g;
  g->owner = m;
  bool finished = true;
  if (g->fn != NULL) {
    g->fn(g);
  } else {
    finished = runBytecodeG(m, g);
  }
  m->current = NULL;
  if (!finished) {
    return;
  }
  msGSetState(s, g, MS_G_DEAD);
  platMutexLock(&s->mu);
  s->completedCount++;
  // 有等待者才唤醒。必须 broadcast 而非 signal：cond 由空闲 worker（msSchedPark，谓词不含完成数）与主循环
  // （msSchedWaitChange）共用，单个 signal 可被先入睡的空闲 worker 吃掉——它无事可做重新 park，主循环却永远等不到
  if (s->sleepingCount > 0) {
    platCondBroadcast(&s->cond);
  }
  platMutexUnlock(&s->mu);
}

// 取 G 顺序（24 §4）：本地 runq → 全局 runq → 随机窃取 → [netpoller 非阻塞探询：桩，T032] → NULL
MsG* msSchedFindWork(MsM* m) {
  MsG* g = msSchedRunqPop(m);
  if (g != NULL) {
    return g;
  }
  g = msSchedGlobalPop(m->sched);
  if (g != NULL) {
    return g;
  }
  if (msSchedSteal(m) > 0) {
    return msSchedRunqPop(m);
  }
  return NULL;
}

void msWorkerLoop(MsM* m) {
  while (!msSchedStopping(m->sched)) {
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      msSchedPark(m);
      continue;
    }
    msWorkerRun(m, g);
  }
}
```
B 段（用 edit 把 A 段末尾的 `    msWorkerRun(m, g);\n  }\n}` 替换为"自身 + 下列内容"）:

```c
static void workerEntry(void* arg) { msWorkerLoop((MsM*)arg); }

void msSchedStart(MsSched* s) {
  MS_ASSERT(s->started == 0);  // 一个调度器只启动一次（T028：每 VM 一次 run）
  s->started = 1;              // worker 0 = 主线程恒在
  for (int32_t i = 1; i < s->workerCount; i++) {
    if (!platThreadCreate(&s->workers[i].thread, workerEntry, &s->workers[i])) {
      fprintf(stderr, "ms: scheduler: worker %d failed to start; running with %d worker(s)\n", i, i);
      break;
    }
    s->started = i + 1;
  }
}

void msSchedStop(MsSched* s) {
  platMutexLock(&s->mu);
  s->stop = true;
  platCondBroadcast(&s->cond);
  platMutexUnlock(&s->mu);
  for (int32_t i = 1; i < s->started; i++) {
    platThreadJoin(s->workers[i].thread);
    platThreadDestroy(s->workers[i].thread);
    s->workers[i].thread = NULL;
  }
}

// 主 G 是否已结束（state 可由任一 worker 写：经 mu 读，不裸读跨线程写的状态）
static bool mainGDead(MsSched* s) {
  platMutexLock(&s->mu);
  const bool dead = s->mainG->state == MS_G_DEAD;
  platMutexUnlock(&s->mu);
  return dead;
}

// 主 G 换回 VM（spec 裁决 4）：让出 / 在其他 worker 上结束的主 G 由本线程换回——宿主 run 后读错误槽 / stackCap 不变
static void restoreMainG(MsVM* vm) {
  MsSched* s = vm->sched;
  platMutexLock(&s->vmLock);
  if (vm->g != s->mainG) {
    msGEnter(vm, s->mainG);
  }
  platMutexUnlock(&s->vmLock);
}

// 主线程入口（worker 0）：start → 主 G 直接运行（首次不入 runq）→ 退出策略循环 → stop → 换回主 G。
// 退出策略（24 §4）：主 G DEAD 且（backgroundWaitMs ≤ 0 ∨ 无 RUNNABLE ∨ 已过收尾截止）→ 退出；
// T029：截止自主 G 结束起算，运行中的 G 在下一检查点让出（msSchedSafePoint 读 bgDeadline）
void msSchedMain(MsVM* vm) {
  MsSched* s = vm->sched;
  MsM* m = &s->workers[0];
  msSchedStart(s);
  msWorkerRun(m, s->mainG);
  int32_t seen = 0;  // 已观测的 completedCount：msSchedWaitChange 据此判定有无新完成的 G
  bool deadlineArmed = false;
  while (!msSchedStopping(s)) {
    if (mainGDead(s)) {
      if (s->backgroundWaitMs <= 0) {
        break;
      }
      if (!deadlineArmed) {
        platAtomicStore(&s->bgDeadline, platTimeMonotonicMs() + s->backgroundWaitMs, memory_order_release);
        deadlineArmed = true;
      }
      const ms_i64 deadline = platAtomicLoad(&s->bgDeadline, memory_order_acquire);
      if (!msSchedHasRunnable(s) || platTimeMonotonicMs() >= deadline) {
        break;
      }
    }
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      if (msSchedDeadlocked(s)) {  // 08 §9：退出码 2 由 ms.c 按 sched->deadlock 路由（T028 接线）
        restoreMainG(vm);  // 错误槽属于当前 G：先换回主 G 再报，否则被换回覆盖
        snprintf(vm->errMsg, sizeof(vm->errMsg), "DeadlockError: all goroutines are asleep");
        vm->errLine = -1;
        vm->hasError = true;
        s->deadlock = true;
        break;
      }
      // 不可改用 msSchedPark：其谓词忽略 G 完成——后台 G 结束后主循环将睡死，退出策略 / 死锁判定不再被评估
      seen = msSchedWaitChange(m, seen);
      continue;
    }
    msWorkerRun(m, g);
  }
  msSchedStop(s);
  restoreMainG(vm);
}
```

- [ ] **Step 1.6: `src/vm/vm.c`——runDepth、CHECK_SAFEPOINT 处理器、`sched:` 报表行**（4 处编辑）

(a) `msVmRunFrames` 开头——将

```c
void msVmRunFrames(MsVM* vm) {
  const int32_t entry = vm->frameCount;  // 入口帧序：弹出即收口（嵌套执行 msVmCallValue 归 Task 5）
```

替换为（`runDepth++` 须先于 `entry` 的计算；最外层 entry 恒为 G 基底帧的缘由见 Task 1b 背景 1——原稿把 `runDepth++` 放在局部声明
之后、`entry` 取当前 `frameCount`，Task 1b 评审跟进已修正，此处为最终形态）:

```c
void msVmRunFrames(MsVM* vm) {
  vm->g->runDepth++;  // T029：嵌套深度；1 = 最外层（唯一可让出 / await 挂起的层）
  // T029：最外层的 entry 恒为 G 的基底帧——让出后重入时 frameCount 可能 > 1，若以当前 frameCount 为 entry，
  // 其后每弹一帧都会被当作"嵌套收口"而退出（多一次调度往返），异常 unwind 也会在重入深度处截断（外层帧的 catch / defer 被跳过）
  const int32_t entry = vm->g->runDepth == 1 ? 1 : vm->frameCount;  // 嵌套层：弹出即收口（msVmCallValue）
```

(b) 函数尾——将

```c
      RESUME_DISPATCH();
    }
  }
  return;
}
```

替换为

```c
      RESUME_DISPATCH();
    }
  }
  vm->g->runDepth--;  // T029：RESUME_DISPATCH 为真 goto，不会落穿到此
  return;
}
```

(c) `OP_CHECK_SAFEPOINT` 处理器——将

```c
      OPCODE(OP_CHECK_SAFEPOINT)  // 预算递减 NOP（抢占/GC 握手 T029/T026）
      if (--vm->safepointBudget <= 0) {
        vm->safepointBudget = MS_SAFEPOINT_BUDGET;
      }
      msSchedSafePoint(vm);  // T028：G 切换点统一入口（抢占决策 T029）
      NEXT();
```

替换为

```c
      OPCODE(OP_CHECK_SAFEPOINT)  // 预算递减；耗尽 → 取消注入 / 抢占让出（T029，spec §3.2）
      if (--vm->safepointBudget <= 0) {
        vm->safepointBudget = MS_SAFEPOINT_BUDGET;
        const MsSafePoint sp = msSchedSafePoint(vm);
        if (sp == MS_SP_YIELD) {
          frame->ip = ip;    // 让出点：本指令之后；worker 换出本 G，恢复即重入 runFrames
          goto dispatchExit;  // 无错误——dispatchExit 的 unwind 块不触发
        }
        if (sp == MS_SP_CANCEL) {
          RUNTIME_ERROR("CancelledError: goroutine cancelled");  // 目标 G 的检查点抛出：try / catch 可捕获
        }
      }
      NEXT();
```

并把 `#define MS_SAFEPOINT_BUDGET 1000` 的行尾注释改为 `// CHECK_SAFEPOINT 预算（Debug MSVC ≈ 1ms 量级；耗尽时求值一次让出 / 取消判定，T029）`。
(d) `msVmFree` 的 `MS_VM_STATS` 报表——在

```c
    fprintf(stderr, "vm: cache hit=%llu miss=%llu\n", (unsigned long long)vm->stats.cacheHit,
            (unsigned long long)vm->stats.cacheMiss);
```

之后插入

```c
    char schedLine[192];  // T029：goroutineStats（各状态计数 / runq 深度 / 窃取 / 时间片）；调度器此时尚在
    msSchedStatsLine(vm->sched, schedLine, sizeof(schedLine));
    fprintf(stderr, "%s\n", schedLine);
```

- [ ] **Step 1.7: 构建并确认"只剩插桩未做"**

Run: `cmake --build build`，然后 `build\tests\test_go_future.exe`
Expected: 构建零告警；序号 0（perGErrorSlots）、2（singleGNeverYields）、4（bgWaitEnv）、5（statsLine）通过；
序号 1（yieldLetsQueuedGRun）、3（deadlineForcesYield）FAIL——编译器尚未插桩，循环里没有 CHECK_SAFEPOINT 可供让出（Step 1.8 补齐）。
若序号 0/4/5 已失败，停下按根因修（不要进入 Step 1.8）。

- [ ] **Step 1.8: `src/compiler/compiler.c` 三处 CHECK_SAFEPOINT 发射 + `src/compiler/serialize.h` 版本 bump**（7 处编辑）

(1) 函数入口——`compileFuncProto` 中将

```c
  if (body != NULL) {
    for (int32_t i = 0; i < body->as.list.count; i++) {
      compileStmt(&inner, body->as.list.items[i]);
    }
  } else {  // 表达式体（05 §1）：值编译 + 隐式 RETURN
```

替换为

```c
  emitOp(&inner, OP_CHECK_SAFEPOINT, n->line);  // T029：函数入口检查点（21 §6）；生成器恢复自保存的 ip 续跑、不重经此处（其抢占由循环头 / CALL 前检查点覆盖）
  if (body != NULL) {
    for (int32_t i = 0; i < body->as.list.count; i++) {
      compileStmt(&inner, body->as.list.items[i]);
    }
  } else {  // 表达式体（05 §1）：值编译 + 隐式 RETURN
```

(2) 推导式——`compileComprBody` 中将 `  int32_t lTop = fs->chunk->codeLen;` 与其下一行 `  int32_t jExit = emitJump(fs, OP_FOR_ITER, n->line);`
之间插入 `  emitOp(fs, OP_CHECK_SAFEPOINT, n->line);  // T029：循环头检查点（每轮一次；continue 与回边皆落于此）`

(3) for-in——`compileFor` 中将

```c
    int32_t lTop = fs->chunk->codeLen;
    currentLoop(fs)->contTarget = lTop;
```

替换为

```c
    int32_t lTop = fs->chunk->codeLen;
    emitOp(fs, OP_CHECK_SAFEPOINT, n->line);  // T029：循环头检查点
    currentLoop(fs)->contTarget = lTop;
```

(4) for 三式——`compileFor` 中将

```c
  int32_t lTop = fs->chunk->codeLen;
  if (freshCarry) {
    localOp(fs, OP_LOAD_LOCAL, carry, n->line);
```

替换为

```c
  int32_t lTop = fs->chunk->codeLen;
  emitOp(fs, OP_CHECK_SAFEPOINT, n->line);  // T029：循环头检查点
  if (freshCarry) {
    localOp(fs, OP_LOAD_LOCAL, carry, n->line);
```

(5) while——`compileWhile` 中将

```c
  int32_t lTop = fs->chunk->codeLen;
  currentLoop(fs)->contTarget = lTop;
  compileExpr(fs, n->as.whileStmt.cond);
```

替换为

```c
  int32_t lTop = fs->chunk->codeLen;
  emitOp(fs, OP_CHECK_SAFEPOINT, n->line);  // T029：循环头检查点
  currentLoop(fs)->contTarget = lTop;
  compileExpr(fs, n->as.whileStmt.cond);
```

(6) CALL 前——`compileExpr` 的 `AST_CALL` 中将

```c
        int32_t k = nameConst(fs, m->as.memberExpr.name, m->as.memberExpr.nameLen);
        emitConstOp(fs, OP_CALL_METHOD, k, n->line);
```

替换为

```c
        int32_t k = nameConst(fs, m->as.memberExpr.name, m->as.memberExpr.nameLen);
        emitOp(fs, OP_CHECK_SAFEPOINT, n->line);  // T029：CALL 前检查点（21 §6）
        emitConstOp(fs, OP_CALL_METHOD, k, n->line);
```

并将（同 case 内，`compileExpr(fs, call...)` 循环之后）

```c
      emitOp(fs, OP_CALL, n->line);
      emitByte(fs, (ms_u8)n->as.call.count);
```

替换为

```c
      emitOp(fs, OP_CHECK_SAFEPOINT, n->line);  // T029：CALL 前检查点（21 §6）
      emitOp(fs, OP_CALL, n->line);
      emitByte(fs, (ms_u8)n->as.call.count);
```

(7) `src/compiler/serialize.h`——将 `#define MS_COMPILER_VERSION 1u` 替换为

```c
// 2 = T029：CHECK_SAFEPOINT 插桩 + SPAWN 操作数（argc / flags）——旧缓存的代码缺检查点，整体作废重编译
#define MS_COMPILER_VERSION 2u
```
- [ ] **Step 1.9: 重跑 5 个 `.bc` 反汇编快照**（`.ms` 未变、仅指令流变；`--update` 不覆盖快照，须手工重生——实际只有含函数与调用的 `21-bc-05` 变化。

禁止用 PowerShell `>` 重定向（PS 5.1 写 UTF-16LE）。在工程目录执行（.NET 捕获 stdout → CRLF 归一为 LF → UTF-8 无 BOM 回写）:

```powershell
$ms = (Resolve-Path build\ms.exe).Path
foreach ($n in '21-bc-01-arith','21-bc-02-short-circuit','21-bc-03-extended-arg','21-bc-04-peephole','21-bc-05-doc-example') {
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $ms
  $psi.Arguments = "dump tests\conformance\$n.ms"
  $psi.RedirectStandardOutput = $true
  $psi.UseShellExecute = $false
  $psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
  $p = [System.Diagnostics.Process]::Start($psi)
  $text = $p.StandardOutput.ReadToEnd().Replace("`r`n", "`n")
  $p.WaitForExit()
  [System.IO.File]::WriteAllText((Resolve-Path "tests\conformance\$n.bc"), $text, (New-Object System.Text.UTF8Encoding($false)))
}
git diff --stat -- tests/conformance
```

Expected: 仅 `21-bc-05-doc-example.bc` 变更（其余 4 个程序无函数 / 调用 / 循环，逐字节不变——`git diff --stat` 只列 1 个文件）；
差异仅为新增 `CHECK_SAFEPOINT` 行及其引起的偏移 / `code N` 位移。`21-bc-05-doc-example.bc`
重生后应逐字为:

```text
; main
consts 5
  0 proto <func add>
  1 string "add"
  2 string "print"
  3 int 1
  4 int 2
code 29
0000 LOAD_CONST       0 ; <func add>
0002 MAKE_FUNCTION    0
0004 DEF_GLOBAL       1 ; "add"
0006 STORE_GLOBAL     1 ; "add"
0008 LOAD_GLOBAL_IC   2 0 ; "print"
0011 LOAD_GLOBAL_IC   1 1 ; "add"
0014 LOAD_CONST       3 ; 1
0016 LOAD_CONST       4 ; 2
0018 CHECK_SAFEPOINT
0019 CALL             2
0022 CHECK_SAFEPOINT
0023 CALL             1
0026 POP
0027 LOAD_NIL
0028 RETURN
upvalues 0
icslots 2
lines 2
  0000 1
  0008 2
; func add
consts 0
code 7
0000 CHECK_SAFEPOINT
0001 LOAD_LOCAL       0
0003 LOAD_LOCAL       1
0005 BINARY_ADD
0006 RETURN
upvalues 0
icslots 0
lines 1
  0000 1
```

若不一致，停止并核对 Step 1.8 的发射位置（不要改快照迁就实现）。

- [ ] **Step 1.9b: 同步两处随插桩变化的既有测试期望**（编译器输出有意改变——spec 裁决 5；只改期望，不改断言的形式与严格度）

(a) `tests/unit/test_compiler_basic.c`——8 个用例以 `decodeAll` + 下标断言函数原型的精确指令序列。按新发射规则更新每条期望:
函数原型首条为 `OP_CHECK_SAFEPOINT`；原型内 CALL / CALL_METHOD 之前、循环头各一条。只允许两类编辑: 在期望序列的对应位置**插入**
`EXPECT_EQ(ctx, OP_CHECK_SAFEPOINT, ops[<i>]);` 并顺移其后的下标；把 `decodeAll` 返回值期望加上新增条数（数组容量不足时只扩大
`ops` / `operands` 的维度常量）。**禁止**删除断言、把精确相等改成子串 / 过滤（例如让 `decodeAll` 跳过 CHECK_SAFEPOINT）、
或改动与插桩无关的期望。
Run: `cmake --build build`，然后 `ctest --test-dir build -R "^compiler_basic$" --output-on-failure` → 通过。
报告里逐用例列出改动的断言数。

(b) `tests/fixtures/vm-basic/trace_dump.out`——`--trace` 逐指令日志金样。`trace_dump.ms` 只有 `print(b)` 一处函数调用，其前新增
一条 `CHECK_SAFEPOINT`。在工程目录执行 `python run_tests.py trace_dump --update`（只匹配这一个用例）后 `git diff` 复核:
恰新增 1 行 `0022 CHECK_SAFEPOINT`，其后的 `CALL` / `3` / `POP` / `LOAD_NIL` / `RETURN` 偏移各 +1，无其他差异。
Run: `ctest --test-dir build -R "^fixture_vm-basic_trace_dump$" --output-on-failure` → 通过。

- [ ] **Step 1.10: 跑绿 + 全量回归 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure`
Expected: 6/6（若 `yieldLetsQueuedGRun` 输出为 `main done` 在前，说明让出的 G 回了本地 runq——应经 `msSchedDefer` 入全局，
回到 Step 1.4 (g) / Step 1.5 检查）。

Run: `ctest --test-dir build --output-on-failure`
Expected: 208/208（含 `conformance_21_bc_01..05`、`msc_serialize`——版本位翻转用例 3 ≠ 2 仍判不符）。

提交信息写入 `C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt`:

```text
✨ feat(sched): time-slice bytecode Gs on vmLock with per-G error slots
```

Run（工程目录）: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`
Expected: 新提交在 `t029-preemption-go-future` 分支上，其父为分支顶端的文档提交（`git log --oneline -4` 可见其下为计划提交与 spec 提交，均以 📝 开头）。
---

## Task 1b: Task 1 评审跟进——重入基底帧、截止感知的收尾等待、死锁报错入锁、多 worker 确定性用例

**Files:**
- Modify: `src/vm/vm.c`（最外层 `entry` 恒为 1）、`src/plat/plat_thread.h` / `plat_thread.c`（`platCondTimedWait`）、
  `src/sched/sched.h` / `sched.c`（`msSchedWaitChangeMs`）、`src/sched/worker.c`（退出策略循环 + `failDeadlock`）、
  `src/compiler/compiler.c`（一处注释）、`tests/unit/test_go_future.c`（追加 3 用例）

**背景（评审发现，Task 2 起可达）:**
1. **重入截断异常 unwind（正确性）**: `msVmRunFrames` 以 `entry = vm->frameCount` 判定"弹穿入口帧 = 嵌套收口"。让出后重入时
   `frameCount` 可能 > 1（在函数深处让出），此后每弹一帧都被当作嵌套收口而退出（多一次调度往返），**异常 unwind 也在重入深度处
   截断——外层帧的 catch / defer 被跳过**（例: 在 `outer()` 的循环里让出，其后抛出的异常到不了调用方的 catch）。
2. **收尾截止只在主线程清醒时被强制（挂死 / 提前退出）**: 主 G 结束的 broadcast 唤醒空闲 worker，它们窃取后台字节码 G 到别的线程上跑。
   截止过后该 G 进入"让出 → 全局重入队 → 同一 worker 再取走 → 再让出"的弹跳——defer 不唤醒、只有 DEAD 才 broadcast，主循环的
   `msSchedWaitChange` 无超时 → 永远等不到信号（**挂死**）；另一竞态下主循环见"无 RUNNABLE"（G 正在别处 RUNNING）立即退出
   （**提前退出**，而非等到截止）。
3. 多 worker 字节码路径（worker 线程持 `vmLock` 运行、跨线程 enter / leave）无确定性测试。
4. 小项: `compiler.c` 函数入口检查点的注释"生成器每次恢复同样经此"失实（生成器自保存的 ip 续跑）；死锁报错在 `vmLock` 之外裸写错误槽。

- [ ] **Step 1b.1: 写失败测试**（`test_go_future.c`——include 块 + `int main` 之前追加 1 助手 + 3 用例；表尾（`      statsLine,` 之后）追加
  `      yieldPreservesOuterCatch,`、`      waitChangeTimesOut,`、`      bytecodeGOnWorkerThread,`，序号 6–8；分两次写入）

(1) include 块——将

```c
#include "plat/plat_time.h"
#include "sched/sched.h"
#include "test_harness.h"
```

替换为

```c
#include "obj/obj_map.h"
#include "plat/plat_time.h"
#include "sched/sched.h"
#include "sched/stack.h"
#include "test_harness.h"
#include "vm/ic.h"
```

(2) `int main` 之前追加用例——第 1 次写入（用例 6–7）:

```c
TEST(yieldPreservesOuterCatch) {  // 函数深处让出后重入：异常 unwind 不被重入深度截断——外层帧的 catch 仍生效
  setEnv("MS_SCHED_WORKERS", "1");
  GoRun g;
  goRunInit(&g,
            "func inner() {\n"
            "    var n = 0\n"
            "    for i in range(200000) {\n"
            "        n += i\n"
            "    }\n"
            "    throw ValueError(\"deep\")\n"
            "}\n"
            "func outer() {\n"
            "    try {\n"
            "        inner()\n"
            "    } catch e {\n"
            "        print(\"outer caught: ${e}\")\n"
            "    }\n"
            "}\n"
            "outer()\n"
            "print(\"main done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    Say say = {g.out, ""};  // RUNNABLE 的假 G：令主 G 在 inner 的循环里（帧深 3）让出一次
    msSchedEnqueue(g.vm.sched, msGNew(g.vm.sched, sayFn, &say));
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "outer caught: ValueError: deep\nmain done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.sched->yieldCount >= 1);
  }
  setEnv("MS_SCHED_WORKERS", "");
  goRunFree(&g);
}

TEST(waitChangeTimesOut) {  // msSchedWaitChangeMs：无状态变化时于时限附近返回——收尾截止不依赖任何信号
  MsVM vm;
  msVmInit(&vm);
  const ms_i64 t0 = platTimeMonotonicMs();
  const int32_t seen = msSchedWaitChangeMs(&vm.sched->workers[0], 0, 60);
  const ms_i64 dt = platTimeMonotonicMs() - t0;
  EXPECT_EQ(ctx, 0, seen);
  EXPECT(ctx, dt >= 50 && dt < 5000);  // 宽松上界：只防"提前返回 / 永不返回"
  msVmFree(&vm);
}
```
第 2 次写入（用例 8——确定性多 worker 用例，T028 `waitChangeWakesAmongParked` 同款骨架: 先等"worker 已取走 G"这一稳定事实，再等条件变量）:

```c
// 等 RUNNABLE 归零（墙钟上限 maxMs）：先等 worker 取走 G 这一"稳定事实"，再等条件变量
static bool waitNoRunnable(MsSched* s, int32_t maxMs) {
  const ms_i64 deadline = platTimeMonotonicMs() + maxMs;
  while (msSchedHasRunnable(s)) {
    if (platTimeMonotonicMs() >= deadline) {
      return false;
    }
    platThreadSleepMs(1);
  }
  return true;
}

TEST(bytecodeGOnWorkerThread) {  // worker 线程持 vmLock 运行字节码 G：换入时换出活于 VM 的主 G → 运行 → 换出 → DEAD → 完成 broadcast
  setEnv("MS_SCHED_WORKERS", "2");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  FILE* out = tmpfile();  // MSVC：声明即初始化形（同 goRunInit）
  vm.out = out;
  Chunk c;
  AstArena arena;
  const bool ok = compileSrc("var t = 0\nfor i in range(3000) {\n    t += i\n}\nprint(t)\n", &c, &arena);
  if (ok) {
    MsObjMap* ns = msObjMapNewPerm(&vm);  // bg 的全局表（vm.globals 尚未建；print 走内置回查）
    chunkBindNs(&c, ns);
    MsG* bg = msGNew(s, NULL, NULL);
    msGEnter(&vm, bg);  // 主 G 换出；bg 栈首次分配
    MsFrame frame = {&c, 0, 0, NULL, msIcBlockFor(&vm, &c), NULL};
    EXPECT(ctx, msGFramePush(&vm, frame));
    for (int32_t i = 0; i < c.localCount; i++) {
      EXPECT(ctx, msVmPush(&vm, msValueNil()));  // 帧局部区（同 msVmRun 的模块帧装配）
    }
    msGLeave(&vm);
    msGEnter(&vm, s->mainG);  // 主 G 重新活于 VM（T028 契约：run 前恒非空）
    msSchedStart(s);
    msSchedEnqueue(s, bg);  // 全局 runq + 唤醒 worker 1：只有它会取走 bg（本线程不参与 findWork）
    EXPECT(ctx, waitNoRunnable(s, 5000));  // 先等 worker 1 取走 bg，否则 waitChange 见 RUNNABLE 不睡直接返回
    const int32_t seen = msSchedWaitChange(&s->workers[0], 0);  // 本线程扮演主循环：睡到 bg 完成
    EXPECT_EQ(ctx, 1, seen);
    EXPECT(ctx, vm.g == NULL);  // worker 1 换出 bg 后 vm->g == NULL（换回主 G 是 msSchedMain 的事）
    msSchedStop(s);
  }
  char* text = slurpTmp(out);
  EXPECT_STREQ(ctx, "4498500\n", text);  // Σ 0..2999
  free(text);
  msVmFree(&vm);  // 先于 chunkFree：IC 注册表的标记面在 msVmFree 前仍引用 chunk（vm/ic.h 契约）
  if (ok) {
    chunkFree(&c);
    astArenaDestroy(&arena);
  }
}
```

Run: `cmake --build build`
Expected: 编译失败——`msSchedWaitChangeMs` 未定义（测试先行红）。

- [ ] **Step 1b.2: `src/vm/vm.c`——最外层 `entry` 恒为 G 基底帧**

(a) `msVmRunFrames` 开头——将

```c
void msVmRunFrames(MsVM* vm) {
  const int32_t entry = vm->frameCount;  // 入口帧序：弹出即收口（嵌套执行 msVmCallValue 归 Task 5）
```

替换为

```c
void msVmRunFrames(MsVM* vm) {
  vm->g->runDepth++;  // T029：嵌套深度；1 = 最外层（唯一可让出 / await 挂起的层）
  // T029：最外层的 entry 恒为 G 的基底帧——让出后重入时 frameCount 可能 > 1，若以当前 frameCount 为 entry，
  // 其后每弹一帧都会被当作"嵌套收口"而退出（多一次调度往返），异常 unwind 也会在重入深度处截断（外层帧的 catch / defer 被跳过）
  const int32_t entry = vm->g->runDepth == 1 ? 1 : vm->frameCount;  // 嵌套层：弹出即收口（msVmCallValue）
```

(b) 删除原先位于 `  int32_t unwIp_ = 0, unwTop_ = 0;   // T023：resume 点回带（同上）` 之后的那一行
`  vm->g->runDepth++;  // T029：嵌套深度；1 = 最外层（唯一可让出 / await 挂起的层）`（已上移到函数首行）。
- [ ] **Step 1b.3: 限时条件变量等待 + 调度器限时等待**

(a) `src/plat/plat_thread.h`——在 `void platCondWait(PlatCond* c, PlatMutex* m);  // 存在虚假唤醒，调用方必须以谓词循环包裹` 之后插入

```c
bool platCondTimedWait(PlatCond* c, PlatMutex* m, uint32_t ms);  // 限时等待（false = 超时）；虚假唤醒同上
```

(b) `src/plat/plat_thread.c`——Windows 分支在 `void platCondWait(PlatCond* c, PlatMutex* m) { SleepConditionVariableSRW(&c->cond, &m->lock, INFINITE, 0); }`
之后插入

```c
bool platCondTimedWait(PlatCond* c, PlatMutex* m, uint32_t ms) {
  return SleepConditionVariableSRW(&c->cond, &m->lock, ms, 0) != 0;  // 超时返回 0（GetLastError = ERROR_TIMEOUT）
}
```

POSIX 分支: include 块的 `#include <sched.h>` 之前插入 `#include <errno.h>`；在
`void platCondWait(PlatCond* c, PlatMutex* m) { pthread_cond_wait(&c->cond, &m->mutex); }` 之后插入

```c
bool platCondTimedWait(PlatCond* c, PlatMutex* m, uint32_t ms) {
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);  // pthread 条件变量缺省以 CLOCK_REALTIME 计时
  until.tv_sec += (time_t)(ms / 1000u);
  until.tv_nsec += (long)(ms % 1000u) * 1000000L;
  if (until.tv_nsec >= 1000000000L) {
    until.tv_sec += 1;
    until.tv_nsec -= 1000000000L;
  }
  return pthread_cond_timedwait(&c->cond, &m->mutex, &until) != ETIMEDOUT;
}
```

(c) `src/sched/sched.h`——在 `msSchedWaitChange` 的声明（两行）之后插入

```c
// 限时变体（收尾截止）：limitMs ≥ 0 时至多等到时限——他 worker 上长跑 / 让出弹跳的 G 不发任何状态变化信号，无限等待会错过截止
int32_t msSchedWaitChangeMs(MsM* m, int32_t seenCompleted, int32_t limitMs);
```

(d) `src/sched/sched.c`——将整个 `msSchedWaitChange` 函数连同其上方那行注释（`// 主循环专用——休眠至 stop / …`）替换为

```c
// 主循环专用——休眠至 stop / 有 RUNNABLE / 有 G 完成（completedCount != seenCompleted）/（limitMs ≥ 0 时）超时；
// 返回当前 completedCount。限时变体供收尾截止使用：他 worker 上长跑或"截止让出 → 全局重入队 → 再取走"弹跳的 G
// 不发出任何状态变化信号（defer 不唤醒、只有 DEAD 才 broadcast），无限等待会错过截止
static int32_t waitChange(MsM* m, int32_t seenCompleted, int32_t limitMs) {
  MsSched* s = m->sched;
  const ms_i64 wakeAt = limitMs >= 0 ? platTimeMonotonicMs() + limitMs : -1;
  platMutexLock(&s->mu);
  while (!s->stop && !hasRunnableLocked(s) && s->completedCount == seenCompleted) {
    s->sleepingCount++;  // 仅环绕阻塞等待（与 msSchedPark 先计数的口径不同，各自正确）；判定 / 计数 / 等待勿移出 mu
    if (wakeAt >= 0) {
      const ms_i64 now = platTimeMonotonicMs();
      if (now >= wakeAt) {
        s->sleepingCount--;
        break;
      }
      platCondTimedWait(&s->cond, &s->mu, (uint32_t)(wakeAt - now));
    } else {
      platCondWait(&s->cond, &s->mu);
    }
    s->sleepingCount--;
  }
  const int32_t completed = s->completedCount;
  platMutexUnlock(&s->mu);
  return completed;
}

int32_t msSchedWaitChange(MsM* m, int32_t seenCompleted) { return waitChange(m, seenCompleted, -1); }

int32_t msSchedWaitChangeMs(MsM* m, int32_t seenCompleted, int32_t limitMs) {
  return waitChange(m, seenCompleted, limitMs);
}
```
- [ ] **Step 1b.4: `src/sched/worker.c`——截止感知的退出策略 + 死锁报错入锁**

(a) `mainGDead` 之后插入

```c
// 除主 G 外正在运行的 G 数（他 worker 上在途的时间片）: 退出策略据区分"已无可运行"与"有 G 正在别处跑"
static int32_t runningBackground(MsSched* s) {
  platMutexLock(&s->mu);
  int32_t n = 0;
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    n += g != s->mainG && g->state == MS_G_RUNNING ? 1 : 0;
  }
  platMutexUnlock(&s->mu);
  return n;
}
```

(b) `restoreMainG` 之后插入

```c
// 死锁报错（08 §9；退出码 2 由 ms.c 按 sched->deadlock 路由）。错误槽属于当前 G: 持 vmLock 换回主 G 后在临界区内写——
// 不依赖"死锁成立 ⇒ 此刻无人持 vmLock"的论证
static void failDeadlock(MsVM* vm) {
  MsSched* s = vm->sched;
  platMutexLock(&s->vmLock);
  if (vm->g != s->mainG) {
    msGEnter(vm, s->mainG);
  }
  snprintf(vm->errMsg, sizeof(vm->errMsg), "DeadlockError: all goroutines are asleep");
  vm->errLine = -1;
  vm->hasError = true;
  s->deadlock = true;
  platMutexUnlock(&s->vmLock);
}
```

(c) 将整个 `msSchedMain` 函数（含其上方三行注释）替换为

```c
// 主线程入口（worker 0）：start → 主 G 直接运行（首次不入 runq）→ 退出策略循环 → stop → 换回主 G。
// 退出策略（24 §4）：主 G DEAD 且 backgroundWaitMs ≤ 0 → 立即退出；否则至多等到收尾截止——后台 G 全部结束
// （无可运行且无在途）则提前返回。等待带时限：在途 G 可能不发任何状态变化信号（见 sched.c waitChange 注释）
void msSchedMain(MsVM* vm) {
  MsSched* s = vm->sched;
  MsM* m = &s->workers[0];
  msSchedStart(s);
  msWorkerRun(m, s->mainG);
  int32_t seen = 0;  // 已观测的 completedCount：msSchedWaitChange 据此判定有无新完成的 G
  bool deadlineArmed = false;
  while (!msSchedStopping(s)) {
    int32_t waitMs = -1;  // 本轮取不到 G 时的等待上限；-1 = 无限（仅主 G 结束后的收尾窗口有限时）
    if (mainGDead(s)) {
      if (s->backgroundWaitMs <= 0) {
        break;
      }
      const ms_i64 now = platTimeMonotonicMs();
      if (!deadlineArmed) {
        platAtomicStore(&s->bgDeadline, now + s->backgroundWaitMs, memory_order_release);
        deadlineArmed = true;
      }
      const ms_i64 deadline = platAtomicLoad(&s->bgDeadline, memory_order_acquire);
      if (now >= deadline) {
        break;  // 收尾截止已过：仍在跑的后台 G 弃置（其 worker 在下一检查点因 stop 让出，msSchedStop 的 join 收口）
      }
      if (!msSchedHasRunnable(s) && runningBackground(s) == 0) {
        break;  // 后台 G 全部结束（T028 语义：全员等待的后台 G 不等）
      }
      waitMs = (int32_t)(deadline - now);
    }
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      if (msSchedDeadlocked(s)) {
        failDeadlock(vm);
        break;
      }
      // 不可改用 msSchedPark：其谓词忽略 G 完成——后台 G 结束后主循环将睡死，退出策略 / 死锁判定不再被评估
      seen = waitMs >= 0 ? msSchedWaitChangeMs(m, seen, waitMs) : msSchedWaitChange(m, seen);
      continue;
    }
    msWorkerRun(m, g);
  }
  msSchedStop(s);
  restoreMainG(vm);
}
```
- [ ] **Step 1b.5: `src/compiler/compiler.c` 注释更正**——将

`  emitOp(&inner, OP_CHECK_SAFEPOINT, n->line);  // T029：函数入口检查点（21 §6；生成器每次恢复同样经此）`

的行尾注释改为 `// T029：函数入口检查点（21 §6）；生成器恢复自保存的 ip 续跑、不重经此处（其抢占由循环头 / CALL 前检查点覆盖）`

- [ ] **Step 1b.6: 验证 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure`
Expected: 构建零告警；9 用例全过（`yieldPreservesOuterCatch` 在 Step 1b.2 之前为红——主 G 以 uncaught 结束、输出缺 `outer caught` 行）。

Run: `ctest --test-dir build -R "^(go_future|sched)$" --repeat until-fail:30 --output-on-failure`
Expected: 0 失败（含 T028 的 `backgroundWaitPolicy` / `waitChangeWakesAmongParked`——前者在"在途假 G + 1ms 截止"下仍跑完慢 G）。

已知未覆盖（如实记入任务书）: `failDeadlock` 的报错路径在 T029 的脚本层不可达（主 G 已死且无可运行时循环先于死锁判定退出；
await 的目标 Future 终会完成），端到端退出码 2 仍待 T030 的 `deadlock.ms`；POSIX 分支的 `platCondTimedWait` 本机未编译（仅 MSVC /
clang-MSVC-ABI 门禁，同 T028 的"未验证 Linux / macOS"口径）。

Run: `ctest --test-dir build --output-on-failure`
Expected: 208/208。

提交信息:

```text
🐛 fix(sched): base the outermost entry frame on the G and make the exit-policy wait deadline-aware
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`

---

## Task 2: Future 对象、SPAWN（go 入口 thunk）与 await 最小形态

**Files:**
- Create: `src/sched/future.h`、`src/sched/future.c`、`src/vm/spawn.h`、`src/vm/spawn.c`
- Modify: `src/vm/vm.c`（SPAWN / AWAIT 处理器、RETURN 入口帧分支、`msFutureInit` 接入）、`src/sched/worker.c`（结束收尾 + 即死即收）、
  `src/compiler/compiler.c`（`AST_GO` / `AST_AWAIT`）、`src/compiler/chunk.c`、`src/compiler/opcodes.h`、`src/compiler/disasm.c`、
  `src/vm/value.c`（`future` 类型名 / `<future>`）、`CMakeLists.txt`、`tests/unit/test_go_future.c`

- [ ] **Step 2.0: Task 1b 复审遗留的一行防御**（独立小提交）——`src/sched/sched.c` 将

```c
int32_t msSchedWaitChangeMs(MsM* m, int32_t seenCompleted, int32_t limitMs) {
  return waitChange(m, seenCompleted, limitMs);
}
```

替换为

```c
int32_t msSchedWaitChangeMs(MsM* m, int32_t seenCompleted, int32_t limitMs) {
  MS_ASSERT(limitMs >= 0);  // 负值会落入无限等待分支——契约错误在此显形而非挂死
  return waitChange(m, seenCompleted, limitMs);
}
```

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure`
Expected: 零告警；9/9。提交信息:

```text
🐛 fix(sched): assert a non-negative wait limit in msSchedWaitChangeMs
```

- [ ] **Step 2.1: 写失败测试**（`tests/unit/test_go_future.c` 追加 13 用例 + 运行面扩展：分六次写入；表尾（`      bytecodeGOnWorkerThread,`
之后）按下列顺序追加 13 行——spawnResult、spawnCalleeKinds、spawnStorm、droppedFutureSurvivesGc、bgWaitDeadline、bgWaitEarlyReturn、
awaitNonFuture、uncaughtIsolated、failedFutureReraise、errorsIsolatedBetweenGs、childArityErrorFails、preemptInterleave、goRequiresCall，
序号 9–21）

第 1 次写入:

```c
TEST(spawnResult) {  // go 返回 Future：type / await 取回返回值 / 重复 await 同值
  GoRun g;
  goRunInit(&g,
            "var j = go func() { return 7 }()\n"
            "print(type(j))\n"
            "print(await j)\n"
            "print(await j)\n"
            "print(type(await j))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "future\n7\n7\nint\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 1, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}

TEST(spawnCalleeKinds) {  // thunk 复用 OP_CALL 全部分支：类实例化 / native / 生成器（体不执行，协程即结果）
  GoRun g;
  goRunInit(&g,
            "class Point {\n"
            "    var x, y\n"
            "\n"
            "    func __init__(x, y) {\n"
            "        this.x = x\n"
            "        this.y = y\n"
            "    }\n"
            "}\n"
            "var p = await go Point(2, 3)\n"
            "print(p.x + p.y)\n"
            "var q = go print(\"from goroutine\")\n"
            "await q\n"
            "func* nums() {\n"
            "    print(\"body ran\")\n"
            "    yield 1\n"
            "}\n"
            "var c = await go nums()\n"
            "print(next(c))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "5\nfrom goroutine\nbody ran\n1\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 3, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}

TEST(spawnStorm) {  // 100 × go：各自算各自的结果再 await 汇总（不依赖共享写）
  GoRun g;
  goRunInit(&g,
            "var jobs = []\n"
            "for i in range(100) {\n"
            "    jobs.append(go func() { return i * i }())\n"
            "}\n"
            "var total = 0\n"
            "for j in jobs {\n"
            "    total += await j\n"
            "}\n"
            "print(total)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "328350\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 100, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}
```
第 2 次写入:

```c
TEST(droppedFutureSurvivesGc) {  // 弃置的 Future 仍是其 G 的 root：MS_GC_STRESS 投毒 + 最小 young 下子 G 照常完成
  setEnv("MS_GC_STRESS", "1");
  setEnv("MS_GC_YOUNG_KB", "4");
  setEnv("MS_BG_WAIT_MS", "30000");
  GoRun g;
  goRunInit(&g,
            "func work(n) {\n"
            "    var s = \"\"\n"
            "    for i in range(n) {\n"
            "        s = \"${i}\"\n"
            "    }\n"
            "    return len(s)\n"
            "}\n"
            "for k in range(10) {\n"
            "    go work(1000)\n"
            "}\n"
            "print(\"spawned\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "spawned\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 11, msSchedCountState(g.vm.sched, MS_G_DEAD));  // 主 G + 10 子 G 全部跑完（收尾等待内）
  }
  setEnv("MS_GC_STRESS", "");
  setEnv("MS_GC_YOUNG_KB", "");
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
}

// 无限循环的后台 G（收尾截止用例脚本）
static const char* kSpinSrc =
    "go func() {\n"
    "    var n = 0\n"
    "    while true {\n"
    "        n += 1\n"
    "    }\n"
    "}()\n"
    "print(\"main done\")\n";

TEST(bgWaitDeadline) {  // MS_BG_WAIT_MS=200 + 无限循环子 G：msVmRun 于截止后返回；未设时主 G 结束即返回
  setEnv("MS_BG_WAIT_MS", "200");
  GoRun g;
  goRunInit(&g, kSpinSrc);
  EXPECT(ctx, g.ok);
  if (g.ok) {
    const ms_i64 t0 = platTimeMonotonicMs();
    msVmRun(&g.vm, &g.c);
    const ms_i64 dt = platTimeMonotonicMs() - t0;
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "main done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, dt >= 180);  // 宽松下界：截止前不返回（挂死由 ctest TIMEOUT 兜底）
  }
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
  GoRun g2;
  goRunInit(&g2, kSpinSrc);
  EXPECT(ctx, g2.ok);
  if (g2.ok) {
    msVmRun(&g2.vm, &g2.c);
    char* out = goOut(&g2);
    EXPECT_STREQ(ctx, "main done\n", out);
    free(out);
    EXPECT(ctx, !g2.vm.hasError);
    // 未设 MS_BG_WAIT_MS：主 G 结束即退出，子 G 未完成（仍 RUNNABLE——别的 worker 可能已窃取并跑过一个时间片，故不断言让出计数）
    EXPECT_EQ(ctx, 1, msSchedCountState(g2.vm.sched, MS_G_RUNNABLE));
  }
  goRunFree(&g2);
}

TEST(bgWaitEarlyReturn) {  // MS_BG_WAIT_MS=5000 + 短命子 G：后台 G 全部结束后远早于截止返回
  setEnv("MS_BG_WAIT_MS", "5000");
  GoRun g;
  goRunInit(&g,
            "for k in range(5) {\n"
            "    go func() {\n"
            "        var s = 0\n"
            "        for i in range(100) {\n"
            "            s += i\n"
            "        }\n"
            "    }()\n"
            "}\n"
            "print(\"main done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    const ms_i64 t0 = platTimeMonotonicMs();
    msVmRun(&g.vm, &g.c);
    const ms_i64 dt = platTimeMonotonicMs() - t0;
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "main done\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, dt < 4000);
    EXPECT_EQ(ctx, 6, msSchedCountState(g.vm.sched, MS_G_DEAD));
  }
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
}
```

第 3 次写入 = 运行面扩展（5 处编辑）:

(1) include 块——将

```c
#include "obj/obj_map.h"
#include "plat/plat_time.h"
#include "sched/sched.h"
#include "sched/stack.h"
#include "test_harness.h"
#include "vm/ic.h"
```

替换为（`obj/obj_class.h` 供 `uncaughtIsolated` 的 `msIsInstance`）

```c
#include "obj/obj_class.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "plat/plat_time.h"
#include "sched/future.h"
#include "sched/sched.h"
#include "sched/stack.h"
#include "test_harness.h"
#include "vm/ic.h"
```

(2) `GoRun`——将原 typedef（注释行 `// go 用例运行面：stdout 捕获 + run 后的 VM 句柄（调用方观测调度器 / globals，再 goRunFree）`
起至 `} GoRun;`）替换为

```c
// go 用例运行面：stdout 捕获 + uncaught 打印捕获（钩子）+ run 后的 VM 句柄（调用方观测调度器 / globals，再 goRunFree）
typedef struct GoRun {
  MsVM vm;
  Chunk c;
  AstArena arena;
  FILE* out;
  FILE* trace;  // 后台 G uncaught 打印（VM 层缺省形态经钩子写入）
  bool ok;
} GoRun;

// 后台 G uncaught 钩子：VM 层缺省形态写入捕获文件
static void captureUncaught(MsVM* vm, void* ud) { msVmPrintUncaught(vm, (FILE*)ud); }
```

(3) `goRunInit`——将

```c
  FILE* out = tmpfile();  // MSVC：声明即初始化形——赋值形触发 C4996（同 test_runner_selftest.c）
  g->out = out;
  g->ok = compileSrc(src, &g->c, &g->arena);
  if (g->ok) {
    msVmInit(&g->vm);
    g->vm.out = g->out;
  }
```

替换为（`tmpfile` 一律声明即初始化形——赋值形在 MSVC 触发 C4996）:

```c
  FILE* out = tmpfile();  // MSVC：声明即初始化形——赋值形触发 C4996（同 test_runner_selftest.c）
  FILE* trace = tmpfile();
  g->out = out;
  g->trace = trace;
  g->ok = compileSrc(src, &g->c, &g->arena);
  if (g->ok) {
    msVmInit(&g->vm);
    g->vm.out = g->out;
    g->vm.onUncaught = captureUncaught;
    g->vm.hostUd = g->trace;
  }
```

(4) `goRunFree`——将

```c
  if (g->out != NULL) {
    fclose(g->out);
  }
}
```

替换为

```c
  if (g->out != NULL) {
    fclose(g->out);
  }
  if (g->trace != NULL) {
    fclose(g->trace);
  }
}
```

(5) `goOut` 之后追加两个助手:

```c
// 取走 uncaught 打印捕获（malloc，调用方 free；语义同 goOut）
static char* goTrace(GoRun* g) {
  char* text = slurpTmp(g->trace);
  g->trace = NULL;
  return text;
}

// 经 globals 轮询脚本全局（run 后、msVmFree 前；键已 intern——零分配）
static bool globalOf(MsVM* vm, const char* name, MsValue* out) {
  MsObjString* key = msInternBytes(vm, name, (int32_t)strlen(name));
  if (key == NULL) {
    return false;
  }
  MsValue kv = msValueObj(&key->head);
  return msObjMapGet(vm->globals, &kv, out) == MS_MAP_OK;
}
```
第 4 次写入（追加；用例 12–14）:

```c
TEST(awaitNonFuture) {  // await 非 Future 值直接返回该值（08 §4 容错）
  GoRun g;
  goRunInit(&g, "print(await 42)\nprint(await \"hi\")\nvar x = await nil\nprint(x is nil)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "42\nhi\ntrue\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(uncaughtIsolated) {  // G 内 uncaught：仅终止该 G——traceback 经钩子打印、Future FAILED、主 G 不受影响
  setEnv("MS_BG_WAIT_MS", "30000");
  GoRun g;
  goRunInit(&g, "var j = go func() { throw ValueError(\"boom\") }()\nprint(\"main continues\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "main continues\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);  // 主 G 无错：后台异常不传播
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "ValueError: boom") != NULL);
    EXPECT(ctx, strstr(trace, "Traceback (most recent call last):") != NULL);
    EXPECT(ctx, strstr(trace, "at go (t.ms:1)") != NULL);  // thunk 尾帧 = spawn 点
    free(trace);
    MsValue v;
    EXPECT(ctx, globalOf(&g.vm, "j", &v) && msIsFuture(&v));
    if (msIsFuture(&v)) {
      EXPECT_EQ(ctx, MS_FUT_FAILED, ((MsObjFuture*)v.as.obj)->state);  // C 层轮询 Future 终态
      EXPECT(ctx, msIsInstance(&((MsObjFuture*)v.as.obj)->err));
    }
  }
  setEnv("MS_BG_WAIT_MS", "");
  goRunFree(&g);
}

TEST(failedFutureReraise) {  // Future FAILED：await 时重抛同一异常，外层 catch 可捕获；主 G 存活
  GoRun g;
  goRunInit(&g,
            "var j = go func() { throw ValueError(\"boom\") }()\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught: ${e}\")\n"
            "}\n"
            "print(\"still alive\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught: ValueError: boom\nstill alive\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "ValueError: boom") != NULL);  // 子 G 死亡时已打印一次
    free(trace);
  }
  goRunFree(&g);
}
```
第 5 次写入（追加；用例 15–17）:

```c
TEST(errorsIsolatedBetweenGs) {  // 两 G 各自 raise / 捕获互不串扰（错误槽按 G 换入换出）
  GoRun g;
  goRunInit(&g,
            "var j = go func() {\n"
            "    try {\n"
            "        throw ValueError(\"inner\")\n"
            "    } catch e {\n"
            "        return str(e)\n"
            "    }\n"
            "}()\n"
            "try {\n"
            "    throw TypeError(\"outer\")\n"
            "} catch e {\n"
            "    print(\"outer: ${e}\")\n"
            "}\n"
            "print(await j)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "outer: TypeError: outer\nValueError: inner\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(childArityErrorFails) {  // 实参错误在子 G 内以 ArgumentError 失败（thunk 走既有 OP_CALL 装配）
  GoRun g;
  goRunInit(&g,
            "func f(a, b) {\n"
            "    return a + b\n"
            "}\n"
            "var j = go f(1)\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught: ${e}\")\n"
            "}\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught: ArgumentError: f() expects at least 2 argument(s), got 1\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "ArgumentError: f() expects at least 2 argument(s), got 1") != NULL);
    free(trace);
  }
  goRunFree(&g);
}

TEST(preemptInterleave) {  // 两热循环 G（各自写己方计数、中点读对方）对方进度 > 0——让出生效（缺省 worker 数：含子 G 被窃走后"在途"的路径）
  GoRun g;
  goRunInit(&g,
            "var a = 0\n"
            "var b = 0\n"
            "var aSawB = -1\n"
            "var bSawA = -1\n"
            "var j = go func() {\n"
            "    for i in range(200000) {\n"
            "        b += 1\n"
            "        if b == 100000 {\n"
            "            bSawA = a\n"
            "        }\n"
            "    }\n"
            "}()\n"
            "for i in range(200000) {\n"
            "    a += 1\n"
            "    if a == 100000 {\n"
            "        aSawB = b\n"
            "    }\n"
            "}\n"
            "await j\n"
            "print(a, b, aSawB > 0, bSawA > 0)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "200000 200000 true true\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT(ctx, g.vm.sched->yieldCount >= 2);
  }
  goRunFree(&g);
}
```

Run: `cmake --build build`
Expected: 编译失败——`msIsFuture` / `MsObjFuture` / `msVmPrintUncaught` / `onUncaught` / `spawnCount` 相关"未定义的标识符"
（测试先行红；`spawnCount` 在 Task 1 已有，其余随 Step 2.2–2.6 落地）。
第 6 次写入（追加；用例 18）:

```c
TEST(goRequiresCall) {  // go 只作用于调用表达式（go x 编译错）；SPAWN 进入反汇编
  RunResult r = runSrc("var x = 1\ngo x\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
  RunResult r2 = runSrc("func f() {}\ngo f\n");
  EXPECT(ctx, !r2.compileOk);
  free(r2.out);
  AstArena arena;
  Chunk c;
  if (compileSrc("func f(a) {\n    return a\n}\nvar j = go f(1)\n", &c, &arena)) {
    FILE* dis = tmpfile();
    compilerDisasm(&c, dis);
    char* text = slurpTmp(dis);
    EXPECT(ctx, strstr(text, "SPAWN") != NULL);
    free(text);
    chunkFree(&c);
  }
  astArenaDestroy(&arena);
}
```

- [ ] **Step 2.2: 新建 `src/sched/future.h` / `src/sched/future.c`，接入 `msVmInit` 与 CMake**

`src/sched/future.h`（整文件）:

```c
// Future 对象（T029，24 §7 / 08 §5）：go 表达式的返回值；PENDING → DONE | FAILED 单向；waiters = await 挂起的 G。
// 本任务仅最小形态（join）；.then/.catch/all/race 与 async Future 归 T031
#ifndef INCLUDE_MS_SCHED_FUTURE_H_
#define INCLUDE_MS_SCHED_FUTURE_H_

#include <stdbool.h>
#include <stdint.h>

#include "common/common.h"
#include "obj/obj.h"
#include "sched/sched.h"
#include "vm/vm.h"

typedef enum MsFutureState { MS_FUT_PENDING = 0, MS_FUT_DONE, MS_FUT_FAILED } MsFutureState;
// cancel 仅对 GO 生效（08 §7：async 协程由数据依赖自然终止）
typedef enum MsFutureKind { MS_FUT_KIND_GO, MS_FUT_KIND_ASYNC } MsFutureKind;

typedef struct MsObjFuture {
  MsObj head;
  ms_u8 state;  // MsFutureState
  ms_u8 kind;   // MsFutureKind
  MsValue result;  // DONE: 目标 G 的返回值
  MsValue err;     // FAILED: 未捕获的异常实例
  MsG* g;          // GO: 目标 G（state 离开 PENDING 后不再解引用）
  MsG** waiters;   // WAITING 的 G（FIFO）；完成即释放
  int32_t waiterCount, waiterCap;
} MsObjFuture;

// 进程级 mark / free 表注册（幂等；msVmInit 调用）
void msFutureInit(void);
// 新建 PENDING Future；NULL = OOM（错误槽可能已由分配 guard 置位——调用方经 msVmRaiseFromSlot 收口）
MsObjFuture* msFutureNew(MsVM* vm, MsFutureKind kind);
bool msIsFuture(const MsValue* v);
// 置终态并唤醒全部 waiters（WAITING → RUNNABLE，入 m 本地 runq 尾）。调用方为 mutator（持 vmLock），
// fut 须 PENDING 且此后不再 settle；值的写入经混合屏障（宿主可晋升 old）
void msFutureComplete(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* result);
void msFutureFail(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* err);
// 当前 G 挂起等 fut：入 waiters + RUNNING → WAITING（恢复后重执行 AWAIT）
void msFuturePark(MsVM* vm, MsObjFuture* fut);

#endif  // INCLUDE_MS_SCHED_FUTURE_H_
```
`src/sched/future.c`（整文件）:

```c
// Future 对象实现（T029）：完成 / 挂起 + GC mark / free
#include "sched/future.h"

#include <stdlib.h>

#include "gc/gc.h"

static void futureMark(MsVM* vm, MsObj* obj) {  // D6 纪律：children 标记经注册表分派
  MsObjFuture* f = (MsObjFuture*)obj;
  gcMarkSlot(vm, &f->result);
  gcMarkSlot(vm, &f->err);
}

static void futureFree(MsObj* obj) {  // 未完成即被回收的 Future：waiters 数组随对象释放
  free(((MsObjFuture*)obj)->waiters);
  ((MsObjFuture*)obj)->waiters = NULL;
}

void msFutureInit(void) {
  gcSetMarkFn(MS_OBJ_FUTURE, futureMark);
  gcSetFreeFn(MS_OBJ_FUTURE, futureFree);
}

MsObjFuture* msFutureNew(MsVM* vm, MsFutureKind kind) {
  MsObjFuture* fut = (MsObjFuture*)msObjAlloc(vm, MS_OBJ_FUTURE, sizeof(MsObjFuture));
  if (fut == NULL) {
    return NULL;
  }
  fut->state = (ms_u8)MS_FUT_PENDING;
  fut->kind = (ms_u8)kind;
  fut->result = msValueNil();
  fut->err = msValueNil();
  fut->g = NULL;
  fut->waiters = NULL;
  fut->waiterCount = fut->waiterCap = 0;
  return fut;
}

bool msIsFuture(const MsValue* v) { return v->kind == MS_VAL_OBJ && v->as.obj->type == MS_OBJ_FUTURE; }

static void futureSettle(MsVM* vm, MsM* m, MsObjFuture* fut, MsFutureState state, const MsValue* value) {
  MS_ASSERT(fut->state == MS_FUT_PENDING);  // 完成方唯一：目标 G 死亡时所在的 worker
  msWriteBarrier(vm, &fut->head, state == MS_FUT_DONE ? &fut->result : &fut->err, *value);
  fut->state = (ms_u8)state;
  for (int32_t i = 0; i < fut->waiterCount; i++) {  // 完成方逐一唤醒（24 §7）
    msGSetState(m->sched, fut->waiters[i], MS_G_RUNNABLE);
    msSchedRunqPush(m, fut->waiters[i]);
  }
  free(fut->waiters);
  fut->waiters = NULL;
  fut->waiterCount = fut->waiterCap = 0;
}

void msFutureComplete(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* result) {
  futureSettle(vm, m, fut, MS_FUT_DONE, result);
}

void msFutureFail(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* err) {
  futureSettle(vm, m, fut, MS_FUT_FAILED, err);
}

void msFuturePark(MsVM* vm, MsObjFuture* fut) {
  MS_ASSERT(fut->state == MS_FUT_PENDING);
  MS_ARRAY_PUSH(fut->waiters, fut->waiterCount, fut->waiterCap, vm->g);
  msGSetState(vm->sched, vm->g, MS_G_WAITING);
}
```

接线:
- `CMakeLists.txt`——在 `target_sources(ms_sched PRIVATE src/sched/stack.c src/sched/worker.c)` 之后插入
  `target_sources(ms_sched PRIVATE src/sched/future.c)  # T029：Future 对象`
- `src/vm/vm.c`——include 块的 `#include "plat/plat_math.h"` 之后插入 `#include "sched/future.h"`；
  `msVmInit` 中 `gcSetFreeFn(MS_OBJ_COROUTINE, msObjCoroutineFreeData);` 之后插入
  `  msFutureInit();  // T029：Future 对象 mark / free（进程级表，幂等）`
- [ ] **Step 2.3: 新建 `src/vm/spawn.h` / `src/vm/spawn.c`，接入 CMake**

`src/vm/spawn.h`（整文件）:

```c
// go 入口（T029，08 §5 / 03 §8）：SPAWN——子 G 的入口帧执行 thunk 微 chunk [CALL argc flags][RETURN]，
// 复用 OP_CALL 全部分支（脚本函数 / 闭包 / bound / native / 类实例化 / __call__ / 生成器）
#ifndef INCLUDE_MS_VM_SPAWN_H_
#define INCLUDE_MS_VM_SPAWN_H_

#include <stdbool.h>
#include <stdint.h>

#include "compiler/chunk.h"
#include "vm/vm.h"

// go 入口 thunk：子 G 入口帧的 chunk。name = "go"、file / 行号借 spawn 点（trace 尾帧 = at go (file:line)）。
// 单块 calloc：chunk.code / lines 自指体内——释放用 free，不可 chunkFree
typedef struct MsSpawnThunk {
  Chunk chunk;
  ms_u8 code[4];
  SourceRun lines[1];
} MsSpawnThunk;

// SPAWN 执行（栈 [callee, a1..an] → [Future]）：建 Future 与子 G（入口 = thunk），子 G 入 owner 本地 runq。
// false = 父 G 错误槽已置（OOM：调用方补 errLine 后 unwind 收口）。src / line = spawn 点 chunk 与行号
bool msVmSpawn(MsVM* vm, int32_t argc, ms_u8 callFlags, const Chunk* src, int32_t line);

#endif  // INCLUDE_MS_VM_SPAWN_H_
```

`src/vm/spawn.c`（整文件）:

```c
// go 入口实现（T029）：thunk 构造 + SPAWN 五步序（spec §4）
#include "vm/spawn.h"

#include <stdio.h>
#include <stdlib.h>

#include "sched/future.h"
#include "sched/stack.h"
#include "vm/errors.h"

static MsSpawnThunk* thunkNew(const Chunk* src, int32_t argc, ms_u8 callFlags, int32_t line) {
  MsSpawnThunk* t = calloc(1, sizeof(MsSpawnThunk));
  if (t == NULL) {
    return NULL;
  }
  t->code[0] = OP_CALL;
  t->code[1] = (ms_u8)argc;
  t->code[2] = callFlags;
  t->code[3] = OP_RETURN;
  t->chunk.code = t->code;
  t->chunk.codeLen = t->chunk.codeCap = 4;
  t->lines[0].offset = 0;
  t->lines[0].line = line;
  t->chunk.lines = t->lines;
  t->chunk.linesLen = t->chunk.linesCap = 1;
  t->chunk.name = "go";
  t->chunk.nameLen = 2;
  t->chunk.file = src->file;  // 借父 chunk：同源文件缓冲（入口 chunkFree / 模块注册表释放晚于全部 G）
  t->chunk.fileLen = src->fileLen;
  return t;
}

static void failOom(MsVM* vm) {
  snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
  msVmRaiseFromSlot(vm, -1);  // 幂等：分配 guard 已置槽时沿既有错误物化
}
```
（`spawn.c` 续，紧接 `failOom`）:

```c
bool msVmSpawn(MsVM* vm, int32_t argc, ms_u8 callFlags, const Chunk* src, int32_t line) {
  MsSched* s = vm->sched;
  MsG* parent = vm->g;
  const int32_t base = vm->stackTop - argc - 1;  // 父栈窗口 [callee, a1..an]
  MsObjFuture* fut = msFutureNew(vm, MS_FUT_KIND_GO);  // 分配窗口：窗口值仍在父栈 root
  MsG* child = fut != NULL ? msGNew(s, NULL, NULL) : NULL;
  MsSpawnThunk* thunk = child != NULL ? thunkNew(src, argc, callFlags, line) : NULL;
  if (thunk == NULL) {
    if (child != NULL) {  // 子 G 不完整：标 DEAD（无缓冲，msSchedFree 回收结构体）
      msGSetState(s, child, MS_G_DEAD);
    }
    failOom(vm);
    return false;
  }
  fut->g = child;
  child->future = fut;
  child->thunk = thunk;
  msGEnter(vm, child);  // 父 G 换出（窗口值居 parent->ctx.stack，仍是 root）；子 G 首次分配栈。窗口内无 GC 点
  for (int32_t i = 0; i <= argc; i++) {
    msVmPush(vm, parent->ctx.stack[base + i]);  // 返回值不查：子 G 栈溢出落在子 G 自己的错误槽
  }
  MsFrame frame = {&thunk->chunk, 0, 0, NULL, NULL, NULL};
  (void)msGFramePush(vm, frame);
  msGLeave(vm);
  msGEnter(vm, parent);  // 回到父 G：dispatch 循环缓存的 frame / chunk / code 指针重新有效
  vm->stack[base] = msValueObj(&fut->head);  // 父栈窗口 → Future（栈槽直写无屏障；Future 自此居父栈 root）
  vm->stackTop = base + 1;
  s->spawnCount++;
  msSchedRunqPush(parent->owner, child);
  return true;
}
```

接线: `CMakeLists.txt`——在 `target_sources(ms_sched PRIVATE src/sched/future.c)  # T029：Future 对象` 之后插入
`target_sources(ms_vm PRIVATE src/vm/spawn.c)  # T029：go 入口 thunk`

- [ ] **Step 2.4: `src/vm/vm.c`——SPAWN / AWAIT 处理器与 RETURN 入口帧分支**

(a) include——在 `#include "vm/ic.h"` 之后插入 `#include "vm/spawn.h"`。

(b) dispatchTable——在 `  SET_HANDLER(OP_CHECK_SAFEPOINT);` 之后插入

```c
  SET_HANDLER(OP_SPAWN);   // T029：go 表达式（返回 Future）
  SET_HANDLER(OP_AWAIT);   // T029：await 最小形态（join）
```

(c) `OP_RETURN`——将

```c
        if (vm->frameCount == 0) {  // 模块帧：返回值弃置，栈归零
          vm->stackTop = base;
          goto dispatchExit;
        }
```

替换为

```c
        if (vm->frameCount == 0) {  // 模块帧：返回值弃置，栈归零（主 G）
          if (vm->g == vm->sched->mainG) {
            vm->stackTop = base;
          } else {
            vm->stack[base] = ret;  // T029：go 入口帧——返回值留存栈 root，worker 交 Future
            vm->stackTop = base + 1;
          }
          goto dispatchExit;
        }
```
(d) 新处理器——在 `OP_CHECK_SAFEPOINT` 处理器的 `      NEXT();` 之后（`OPCODE(OP_FORMAT_STRING)` 之前）插入

```c
      OPCODE(OP_SPAWN) {  // <u8 argc> <u8 flags>（T029）：栈 [callee, a1..an] → [Future]；子 G 经 thunk 执行该调用
        int32_t argc = code[ip++];
        ms_u8 spawnFlags = code[ip++];
        if (!msVmSpawn(vm, argc, spawnFlags, frame->chunk, chunkLineAt(chunk, instrOff))) {
          vm->errLine = chunkLineAt(chunk, instrOff);
          UNWIND_OR_EXIT();  // OOM 已置槽并物化（外层可 catch）
          NEXT();
        }
        NEXT();
      }

      OPCODE(OP_AWAIT) {  // T029 最小形态（join，08 §5）：DONE → 结果；FAILED → 重抛；非 Future → 原值；PENDING → 挂起
        MsValue v = vm->stack[vm->stackTop - 1];
        if (!msIsFuture(&v)) {
          NEXT();  // await 非 Future 值直接返回该值（08 §4 容错）
        }
        MsObjFuture* fut = (MsObjFuture*)v.as.obj;
        if (fut->state == MS_FUT_DONE) {
          vm->stack[vm->stackTop - 1] = fut->result;
          NEXT();
        }
        if (fut->state == MS_FUT_FAILED) {
          frame->ip = ip;
          vm->errLine = chunkLineAt(chunk, instrOff);
          if (msIsNil(&fut->err)) {
            RUNTIME_ERROR("RuntimeError: goroutine failed without an exception object");
          }
          msVmRaise(vm, &fut->err);  // 重抛同一实例（trace 首抛已挂即保留）；fut 仍居栈顶 root
          UNWIND_OR_EXIT();
          NEXT();
        }
        if (vm->g->runDepth != 1) {  // 嵌套层（模块 init / 原生回调）的 C 栈无法挂起——T031 解除
          RUNTIME_ERROR("RuntimeError: cannot await a pending Future in this context");
        }
        msFuturePark(vm, fut);
        frame->ip = instrOff;  // 挂起：恢复后重执行本指令（此时 Future 已有终态）
        goto dispatchExit;
      }
```

- [ ] **Step 2.5: `src/sched/worker.c`——结束收尾、即死即收（在 vmLock 内）、在途计数**（6 处编辑）

(a) include——`#include "plat/plat_time.h"` 之前插入 `#include "obj/obj_class.h"`（`msIsInstance`），之后插入 `#include "sched/future.h"`；
标准库块（`#include <stdlib.h>` 之后）插入 `#include <string.h>`（`memset`）。

(b) `runBytecodeG` 之前插入（**只管带 Future 的后台 G**——主 G 的 uncaught 报告属宿主: `msVmRun` 返回后读错误槽，`ms.c` 还按
`errMsg` 前缀 `SyntaxError:` 路由退出码 3；若在此把主 G 的 nil-curExc 直写槽错误物化为异常实例，`errMsg` 会被改写而破坏该路由）:

```c
// 后台 G（go 产生，带 Future）结束（仍换入、持 vmLock）：uncaught → traceback 即时打印 + Future FAILED（07 §3：仅终止本 G，
// 退出码不受影响）；否则 Future DONE（返回值留存 stack[0]：OP_RETURN 的入口帧分支）
static void finishBytecodeG(MsVM* vm, MsG* g) {
  if (g->future == NULL) {
    return;  // 主 G：uncaught 的物化与打印属宿主，不得在此改写其错误槽
  }
  if (vm->hasError) {
    if (msIsNil(&vm->curExc)) {  // 直写槽来源（SyntaxError / OOM 兜底等）：先物化为真实异常（同 msVmUnwind 的兜底）
      vm->hasError = false;
      msVmRaiseFromSlot(vm, vm->errLine);
    }
    if (msIsInstance(&vm->curExc)) {  // 钩子与缺省打印假定异常实例；物化失败（堆耗尽）时退错误文本
      if (vm->onUncaught != NULL) {
        vm->onUncaught(vm, vm->hostUd);
      } else {
        msVmPrintUncaught(vm, stderr);
      }
    } else {
      fprintf(stderr, "%s\n", vm->errMsg);
    }
    if (g->future != NULL) {
      msFutureFail(vm, g->owner, g->future, &vm->curExc);
    }
  } else if (g->future != NULL) {
    msFutureComplete(vm, g->owner, g->future, &vm->stack[0]);
  }
}
```

(c) `runBytecodeG`——将

```c
  if (!finished && g->state == MS_G_RUNNING) {
```

替换为（`const bool finished = vm->frameCount == 0 || vm->hasError;` 这一行及其注释原样保留——"错误槽已置"也是结束: 直写槽
错误不 unwind 而留帧，若误判为让出会入队 → 取走 → PRE_DISPATCH 见错即退 → 再入队而死循环）:

```c
  if (finished) {
    finishBytecodeG(vm, g);
  } else if (g->state == MS_G_RUNNING) {  // MS_G_WAITING（await 挂起，已在 future->waiters）不入队
```
(d) `runBytecodeG` 尾部——将

```c
  msGLeave(vm);
  platMutexUnlock(&s->vmLock);
  return finished;
```

替换为（**回收须在 `vmLock` 临界区内**——`msSchedMarkRoots` 无锁遍历 `allG`（含 DEAD G），其"ctx 写入同在 vmLock 内"的前提不可破；
原稿把回收放在 `msWorkerRun` 的锁外且只置空指针不清计数，DEAD G 留在 `allG` 被 root 枚举时 `gcMarkValueRange(NULL, 1)` 解引用 NULL）:

```c
  msGLeave(vm);
  if (finished && g != s->mainG) {
    // T029 即死即收（T028 遗留 (c)）：非主 G 的缓冲与 thunk 随结束释放；主 G 保留（宿主 run 后读 stackCap）
    free(g->ctx.stack);
    free(g->ctx.frames);
    free(g->ctx.tryStack);
    free(g->thunk);  // 单块 calloc；chunk.code 自指体内
    memset(&g->ctx, 0, sizeof(g->ctx));  // DEAD G 仍留在 allG 被 root 枚举：指针置 NULL 的同时计数必须归零
    g->thunk = NULL;
    g->future = NULL;  // Future 存活性自此只由脚本引用决定
  }
  platMutexUnlock(&s->vmLock);
  return finished;
```

（上方代码块的末两行 `platMutexUnlock` / `return` 在 (e) 的"交接等待"里还会再改一次——最终形态见 (e) 末尾。）

并把文件头第 2 行注释 `// T029：字节码 G 持 vmLock 运行（单 mutator 时间片），一次运行以让出 / 结束收口` 改为
`// T029：字节码 G 持 vmLock 运行（单 mutator 时间片），一次运行以让出 / await 挂起 / 结束三态收口`。

(e) **在途计数**（多 worker 抢占的修正: 被窃走的 G 在取 `vmLock` **之前**就被 `msWorkerRun` 置为 RUNNING，持有者的让出判定只看
RUNNABLE → 持有者整个循环不让出、在途 G 饿死——`preemptInterleave` 在缺省 worker 数下 ≈90% 失败）。改法: worker 在等 `vmLock` 前
自增 `vmWaiting`、取到锁后自减；持有者在检查点见其 > 0 即让出（轮到自己时对方同样让出）。

- `src/sched/sched.h` `MsSched`——在 `  PlatMutex vmLock;  // T029 单 mutator 大锁：…` 行之后插入

```c
  PlatAtomic vmWaiting;    // T029：已取走字节码 G、正阻塞在 vmLock 上的 worker 数（在途 G——取 G 时即置 RUNNING，不计入 RUNNABLE）。
                            // 持有者据此在检查点让出；acq_rel 自增先于加锁、自减紧随取锁
  PlatAtomic vmLockEpoch;  // T029：vmLock 的取锁代际（每次取到锁 +1）。释放者等它变化 = 已有他人取到锁（SRWLock 非 FIFO 的交接保障）
```

- `src/sched/sched.c` `msSchedInit`——在 `  platAtomicInit(&s->bgDeadline, -1);  // T029：< 0 = 收尾截止未起算` 之后插入两行:
  `  platAtomicInit(&s->vmWaiting, 0);  // T029：无在途 G` 与 `  platAtomicInit(&s->vmLockEpoch, 0);  // T029：取锁代际`
- `src/sched/sched.c` `msSchedSafePoint`——在 `  platMutexLock(&s->mu);`（`yieldWantedLocked` 之前）插入

```c
  if (platAtomicLoad(&s->vmWaiting, memory_order_acquire) > 0) {
    return MS_SP_YIELD;  // 在途 G（已置 RUNNING、正等 vmLock）不计入 RUNNABLE——不让出它就永远轮不到
  }
```

- `src/sched/worker.c` `runBytecodeG` 开头——将

```c
  platMutexLock(&s->vmLock);  // T029 单 mutator：同一时刻至多一个 worker 执行字节码
  const ms_i64 t0 = platTimeMonotonicNs();
```

替换为

```c
  platAtomicAdd(&s->vmWaiting, 1, memory_order_acq_rel);  // 在途：令 vmLock 持有者在下一检查点让出
  platMutexLock(&s->vmLock);  // T029 单 mutator：同一时刻至多一个 worker 执行字节码
  platAtomicAdd(&s->vmWaiting, -1, memory_order_acq_rel);
  const ms_i64 epoch = platAtomicAdd(&s->vmLockEpoch, 1, memory_order_acq_rel) + 1;  // 本次取锁的代际
  const ms_i64 t0 = platTimeMonotonicNs();  // 时间片自取到锁起算（不含等待）
```

- `src/sched/worker.c` `runBytecodeG` 尾部——**交接等待**（在途计数只保证持有者"让出"，不保证锁"交到"在途者手里: SRWLock 非 FIFO，
  释放者若立刻再取锁会抢在被唤醒的在途者之前——实测同一 worker 连续重取锁 16–192 个时间片、在途 G 首次取到锁晚 103ms；仅有在途
  计数时 `preemptInterleave` 在缺省 worker 数下 11/50）。将 (d) 代码块末尾的

```c
  platMutexUnlock(&s->vmLock);
  return finished;
```

替换为

```c
  // 持锁期间读在途数：此刻计数者必在等待（取到锁者已自减）；释放后等取锁代际变化（= 已有他人取到锁）再去找活。
  // 有界退让（28 §7：禁自旋 > 1000 次）：超限按原行为继续，无死锁路径
  const ms_i64 waiters = platAtomicLoad(&s->vmWaiting, memory_order_acquire);
  platMutexUnlock(&s->vmLock);
  for (int32_t i = 0; waiters > 0 && i < 1000 && platAtomicLoad(&s->vmLockEpoch, memory_order_acquire) == epoch; i++) {
    platThreadYield();
  }
  return finished;
```

- [ ] **Step 2.6: uncaught 回调面——`src/vm/vm.h`（钩子字段 + 声明）、`src/vm/vm.c`（初始化）、`src/vm/errors.c`（缺省打印）**

(a) `src/vm/vm.h`——在 `  MsG* g;  // T028：当前 G——活寄存器即本结构 stack/frames/tryStack 等字段（msVmInit 后恒非空 = 主 G）`
之后插入

```c
  // T029：后台 G uncaught 回调——死亡时、该 G 仍换入（VM 错误槽即其错误态）调用；NULL = msVmPrintUncaught 打印到 stderr
  void (*onUncaught)(MsVM* vm, void* ud);
  void* hostUd;
```

并把该 `MsG* g` 行的行尾注释改为 `// T028：当前 G——活寄存器即本结构 stack/frames/tryStack 等字段（msSchedMain 返回后恒非空 = 主 G）`；
在 `void msVmRun(MsVM* vm, const Chunk* chunk);` 及其上方两行注释之后插入

```c
// T029：uncaught traceback 的 VM 层形态（首行错误文本 + Traceback + 各帧 `  at fn (file:line)`；彩色 / 源码行 ^
// 指示属宿主形态，tools/ms.c 经 vm->onUncaught 自备）。读取当前 G 的错误槽与 curExc 的 trace 字段
void msVmPrintUncaught(MsVM* vm, FILE* out);
```

(b) `src/vm/vm.c` `msVmInit`——在 `  vm->trace = NULL;` 之后插入

```c
  vm->onUncaught = NULL;  // T029：后台 G uncaught 缺省打印到 stderr（宿主可注册钩子）
  vm->hostUd = NULL;
```
(c) `src/vm/errors.c` 文件末尾追加（宿主彩色形态在 `tools/ms.c`，Task 3 接钩子）:

```c
// ---- T029：uncaught traceback 的 VM 层缺省形态 ----

// trace 项 "file:line:fn" 自右解析：末冒号定 fn，其前段末冒号定 line（file 自身可含冒号）
static bool parseTraceEntry(const char* text, int32_t len, const char** fileOut, int32_t* fileLenOut, int32_t* lineOut,
                            const char** fnOut, int32_t* fnLenOut) {
  int32_t fnColon = -1;
  for (int32_t i = 0; i < len; i++) {
    if (text[i] == ':') {
      fnColon = i;
    }
  }
  int32_t lineColon = -1;
  for (int32_t i = 0; i < fnColon; i++) {
    if (text[i] == ':') {
      lineColon = i;
    }
  }
  if (fnColon < 0 || lineColon < 0) {
    return false;
  }
  int32_t line = 0;
  for (int32_t i = lineColon + 1; i < fnColon; i++) {
    if (text[i] < '0' || text[i] > '9') {
      return false;
    }
    line = line * 10 + (text[i] - '0');
  }
  if (lineColon + 1 == fnColon) {
    return false;  // 行号空段
  }
  *fileOut = text;
  *fileLenOut = lineColon;
  *lineOut = line;
  *fnOut = text + fnColon + 1;
  *fnLenOut = len - fnColon - 1;
  return true;
}

void msVmPrintUncaught(MsVM* vm, FILE* out) {
  fprintf(out, "%s\n", vm->errMsg);
  if (!msIsInstance(&vm->curExc)) {
    return;  // trace 缺席（attach OOM / 未物化）：仅错误文本
  }
  MsObjString* tn = msInternBytes(vm, "trace", 5);  // 附挂时已 intern：命中纯哈希零分配
  MsValue tv;
  if (tn == NULL || !msShapeFieldGet((const MsObjInstance*)vm->curExc.as.obj, tn, &tv) || !msIsList(&tv)) {
    return;
  }
  const MsObjList* trace = (const MsObjList*)tv.as.obj;  // 经 curExc（root 槽）可达；下方无分配窗口
  fprintf(out, "Traceback (most recent call last):\n");
  for (int32_t i = 0; i < trace->count; i++) {
    const MsValue* item = &trace->items[i];
    if (!msIsString(item)) {
      continue;
    }
    const MsObjString* es = (const MsObjString*)item->as.obj;
    const char* file;
    const char* fn;
    int32_t fileLen;
    int32_t fnLen;
    int32_t line;
    if (parseTraceEntry(es->bytes, (int32_t)es->byteLen, &file, &fileLen, &line, &fn, &fnLen)) {
      fprintf(out, "  at %.*s (%.*s:%d)\n", fnLen, fn, fileLen, file, line);
    } else if (es->byteLen >= 6 && memcmp(es->bytes, "\xE2\x80\xA6 (+", 6) == 0) {
      fprintf(out, "  %.*s\n", (int)es->byteLen, es->bytes);  // T028 trace 封顶的省略条目
    }
  }
}
```
- [ ] **Step 2.7: 编译器 / 指令表 / 反汇编 / 值形态**

(a) `src/compiler/compiler.c` `compileExpr`——在 `    default:` + `      compErr(fs, n, 1, "expression form is not supported yet");` 之前插入两个 case:

```c
    case AST_AWAIT:  // T029：await 最小形态（join）——操作数 + AWAIT（挂起 / 结果 / 重抛由 VM 分派）
      compileExpr(fs, n->as.unary.operand);
      emitOp(fs, OP_AWAIT, n->line);
      break;
    case AST_GO: {  // T029：go f(args) → [callee, a1..an] → SPAWN → [Future]（03 §8）
      const AstNode* call = n->as.unary.operand;
      if (call->kind != AST_CALL) {  // go 只作用于调用表达式（裸 go f 无 Future 可返回）
        compErr(fs, n, 2, "'go' requires a call expression");
        emitOp(fs, OP_LOAD_NIL, n->line);
        break;
      }
      const int32_t argc = call->as.call.count;
      if (argc > 255) {  // SPAWN argc 为 u8 操作数
        compErr(fs, n, 1, "too many arguments in go call");
        emitOp(fs, OP_LOAD_NIL, n->line);
        break;
      }
      compileExpr(fs, call->as.call.callee);  // 任意可调用表达式（成员调用经 GET_ATTR 物化 bound）
      for (int32_t i = 0; i < argc; i++) {
        compileExpr(fs, call->as.call.args[i]);
      }
      emitOp(fs, OP_SPAWN, n->line);
      emitByte(fs, (ms_u8)argc);
      emitByte(fs, (ms_u8)(argc > 0 && call->as.call.spread[argc - 1] ? 1 : 0));  // flags 同 CALL：末位展开位
      break;
    }
```

(b) `src/compiler/chunk.c`——将 `    OPL_NONE,         // SPAWN` 替换为 `    OPL_U8_U8,        // SPAWN（argc + flags，T029；与 CALL 同形）`

(c) `src/compiler/opcodes.h`——将 `  OP_SPAWN,  // go 语句：新 G` 替换为
`  OP_SPAWN,  // <u8 argc> <u8 flags>：go 表达式——新 G 执行该调用，栈 [callee, a1..an] → [Future]（T029）`

(d) `src/compiler/disasm.c`——将 `    bool callFlags = op == OP_CALL || op == OP_CALL_METHOD;` 替换为
`    bool callFlags = op == OP_CALL || op == OP_CALL_METHOD || op == OP_SPAWN;  // T029：SPAWN 尾字节同为 flags`

(e) `src/vm/value.c`——`msValueTypeName` 中将

```c
        case MS_OBJ_WEAKREF:  // T027
          return "weakref";
```

替换为

```c
        case MS_OBJ_WEAKREF:  // T027
          return "weakref";
        case MS_OBJ_FUTURE:  // T029
          return "future";
```

`msValueToStr` 中将 `        snprintf(buf, cap, "<weakref>");` 所在的 `} else if (v->as.obj->type == MS_OBJ_WEAKREF) {  // T027：弱引用节点（不透出目标形态）`
分支之后（`} else if (v->as.obj->type == MS_OBJ_FUNCTION || …` 之前）插入

```c
      } else if (v->as.obj->type == MS_OBJ_FUTURE) {  // T029：Future（状态不透出；.then/.catch 归 T031）
        snprintf(buf, cap, "<future>");
```

(f) conformance 期望同步——`tests/conformance/05-func-await-toplevel.ms`（`var r = await f()`）的 await 自此受支持，脚本以运行错结束:
将 `tests/conformance/05-func-await-toplevel.code` 的 `3` 改为 `1`；新增 `tests/conformance/05-func-await-toplevel.err`，内容一行
`RuntimeError: undefined name 'f'`。

- [ ] **Step 2.8: 构建跑绿 + 全量 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure`
Expected: 构建零告警；22 用例全过。排查提示: `spawnResult` 若输出 `future` 后挂起——查 `OP_AWAIT` 挂起是否让主 G 入 waiters 且
`msFutureComplete` 唤醒入 runq；`spawnStorm` 若结果 ≠ 328350——查循环变量 `i` 是否被闭包按轮捕获（`emitIterTargetClose`）；
`uncaughtIsolated` 的 traceback 缺 `at go (t.ms:1)`——查 thunk 的 name / file / 行号表；`preemptInterleave` 若输出 `false true` 且让出计数为 0——
查在途计数 `vmWaiting`（Step 2.5 (e)）：子 G 被别的 worker 窃走后处于在途（RUNNING、等 vmLock），持有者必须据此让出。

多 worker 锤打（在途 / 交接是竞态窗口。注意: 用例 1 / 6 / 8 结尾会清空 `MS_SCHED_WORKERS`，整体运行钉不住 worker 数——钉数须单跑用例）:
`build\tests\test_go_future.exe 20`（preemptInterleave）缺省 × 50、`MS_SCHED_WORKERS` = 2 / 4 / 8 各 × 30；`build\tests\test_go_future.exe 12`
（droppedFutureSurvivesGc）缺省 × 20；`build\tests\test_go_future.exe`（整体）缺省 × 20——全部 0 失败。

Run: `ctest --test-dir build --output-on-failure`
Expected: 208/208（含 `conformance_05-func-await-toplevel` 的更新期望）。

提交信息:

```text
✨ feat(vm): add Future object, go expression (SPAWN via entry thunk) and minimal await
```

Run（工程目录）: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`
---

## Task 2b: Task 2 自查跟进——后台 G 留帧而死时先闭合其开放 upvalue

**Files:**
- Modify: `src/sched/worker.c`（`runBytecodeG` 尾部）、`tests/unit/test_go_future.c`（追加 1 用例）

**背景（控制器推演发现，Task 1 与 Task 2 两项修正的组合）:**
1. Task 1 的结束判定把"错误槽已置"也算结束——直写槽错误（`OP_INHERIT_INIT` 的 MRO 冲突 SyntaxError、`OP_IMPORT` 的被导入模块
   语法错等）只置 `hasError`、不 unwind、**留帧**返回（`vm.c` 的 `OP_INHERIT_INIT` 分支 `goto dispatchExit`）。
2. Task 2 的即死即收在 G 结束时释放其栈 / 帧缓冲。

若后台 G 在函数内创建过捕获其本地变量的闭包并让闭包逃逸（存入全局、交给别的 G），随后以直写槽错误留帧而死：其开放 upvalue 的
`location` 仍指向它的栈槽——栈缓冲被释放后，`msObjUpvalueMarkChildren`（GC 标记）或闭包的 `LOAD_UPVAL` 即解引用已释放内存。
正常返回与 uncaught 异常（unwind 逐帧闭合）两条死亡路径不受影响。修法: 回收前、仍在换入态时闭合该 G 的全部开放 upvalue
（值留在 `closed`，与 unwind 逐帧闭合的语义一致）。

- [ ] **Step 2b.1: 写失败测试**（`test_go_future.c` 在 `goRequiresCall` 之后、`int main` 之前追加；表尾（`      goRequiresCall,` 之后）
  追加 `      deadGUpvaluesClosed,`，序号 22）

```c
TEST(deadGUpvaluesClosed) {  // 直写槽错误（MRO 冲突，不 unwind）留帧而死的后台 G：开放 upvalue 先闭合再回收栈——闭包仍读到 7
  GoRun g;
  goRunInit(&g,
            "var save = nil\n"
            "func work() {\n"
            "    var n = 7\n"
            "    save = func() { return n }\n"
            "    class X {\n"
            "    }\n"
            "    class Y {\n"
            "    }\n"
            "    class A : X, Y {\n"
            "    }\n"
            "    class B : Y, X {\n"
            "    }\n"
            "    class C : A, B {\n"
            "    }\n"
            "}\n"
            "var j = go work()\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught\")\n"
            "}\n"
            "print(save())\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught\n7\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "SyntaxError: cannot create a consistent MRO") != NULL);
    free(trace);
  }
  goRunFree(&g);
}
```

Run: `cmake --build build`，然后 `build\tests\test_go_future.exe 22`
Expected: 红——输出缺 `7`（读到已释放栈上的垃圾值 / 崩溃）。把实际输出记入报告。

- [ ] **Step 2b.2: `src/sched/worker.c`——回收前闭合开放 upvalue**

`runBytecodeG` 尾部——将

```c
  msGLeave(vm);
  if (finished && g != s->mainG) {
```

替换为

```c
  if (finished && g != s->mainG && vm->openUpvalues != NULL) {
    msVmCloseUpvalues(vm, vm->stack);  // 直写槽错误不 unwind 而留帧：先闭合其全部开放 upvalue（值留 closed），才可回收栈缓冲
  }
  msGLeave(vm);
  if (finished && g != s->mainG) {
```

- [ ] **Step 2b.3: 验证 + 提交**

Run: `cmake --build build`，然后 `build\tests\test_go_future.exe 22` → 通过；`ctest --test-dir build -R "^go_future$" --output-on-failure` → 23/23；
`ctest --test-dir build --output-on-failure` → 208/208。

提交信息:

```text
🐛 fix(sched): close a dead G's open upvalues before reclaiming its stack
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`

---

## Task 2c: Task 2 质量评审跟进——补强断言、钉住探针行为、不变式注释

**Files:**
- Modify: `tests/unit/test_go_future.c`（`goRequiresCall` 补强 + 追加 3 用例）、`src/sched/future.c`（一处注释）

**背景（Task 2 质量评审，结论"可合并"; 以下为遗留的测试钉子与备忘）:**
1. `goRequiresCall` 的正向分支 `if (compileSrc(…)) {…}` 无断言——若 `go f(1)` 不再可编译，SPAWN 反汇编断言被静默跳过。
2. 评审者用手工探针验证了 4 条计划外行为均正确，但无测试钉住: `go f(*args)` 末位展开、子 G 再 spawn 孙 G、弃置生成器
   （协程在子 G 上创建、子 G 留帧而死、主 G 上 `next()` 继续推进）、模块 init 内 await 守卫（后者即 Task 3 的 fixture
   `modules/go_await_init`，不另加）。
3. `future.c` 的 settle 不发信号、依赖"settle 只发生在 G 死亡路径 ⇒ `msWorkerRun` 随后 broadcast"这一不变式——T031 的 `.then`
   若引入非死亡的 settle 路径必须自带唤醒，须在代码处注明。
4. 版本裁决（无需改码）: `OP_SPAWN` 布局 `OPL_NONE → OPL_U8_U8` 不再 bump `MS_COMPILER_VERSION`——版本 2 是本分支 Task 1 才引入的，
   不存在"版本 2 但不含 SPAWN/AWAIT"的已发布产物。

- [ ] **Step 2c.1: 补强 `goRequiresCall` + 追加 3 用例**（表尾（`      deadGUpvaluesClosed,` 之后）追加 `      spawnSpread,`、
  `      nestedSpawn,`、`      abandonedGeneratorSurvives,`，序号 23–25）

(a) `goRequiresCall`——将

```c
  if (compileSrc("func f(a) {\n    return a\n}\nvar j = go f(1)\n", &c, &arena)) {
```

替换为

```c
  const bool okc = compileSrc("func f(a) {\n    return a\n}\nvar j = go f(1)\n", &c, &arena);
  EXPECT(ctx, okc);  // 正向分支不得静默跳过
  if (okc) {
```

(b) `deadGUpvaluesClosed` 之后、`int main` 之前追加（分两次写入）——第 1 次:

```c
TEST(spawnSpread) {  // go f(*args)：末位 * 展开经 SPAWN 的 flags 位透传给 thunk 的 CALL
  GoRun g;
  goRunInit(&g,
            "func add(a, b) {\n"
            "    return a + b\n"
            "}\n"
            "var args = [3, 4]\n"
            "var j = go add(*args)\n"
            "print(await j)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "7\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}

TEST(nestedSpawn) {  // 子 G 在自己的 dispatch 循环里再 spawn 孙 G（非主 G 中途切 G）；Future 经全局交回主 G
  GoRun g;
  goRunInit(&g,
            "var inner = nil\n"
            "var j = go func() {\n"
            "    inner = go func() { return 41 }()\n"
            "    return 1\n"
            "}()\n"
            "await j\n"
            "print(await inner)\n"
            "print(\"done\")\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "41\ndone\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    EXPECT_EQ(ctx, 2, (int32_t)g.vm.sched->spawnCount);
  }
  goRunFree(&g);
}
```
第 2 次:

```c
TEST(abandonedGeneratorSurvives) {  // 子 G 上创建的生成器在子 G 留帧而死后仍可在主 G 推进（协程挂起栈是独立副本）
  GoRun g;
  goRunInit(&g,
            "var co = nil\n"
            "func work() {\n"
            "    co = nums()\n"
            "    class X {\n"
            "    }\n"
            "    class Y {\n"
            "    }\n"
            "    class A : X, Y {\n"
            "    }\n"
            "    class B : Y, X {\n"
            "    }\n"
            "    class C : A, B {\n"
            "    }\n"
            "}\n"
            "func* nums() {\n"
            "    var n = 5\n"
            "    yield n\n"
            "    yield 6\n"
            "}\n"
            "var j = go work()\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"caught\")\n"
            "}\n"
            "print(next(co), next(co))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "caught\n5 6\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  goRunFree(&g);
}
```

- [ ] **Step 2c.2: `src/sched/future.c`——注明唤醒不变式**（供 T031 接入 `.then` 前阅读）

将

```c
  MS_ASSERT(fut->state == MS_FUT_PENDING);  // 完成方唯一：目标 G 死亡时所在的 worker
```

替换为

```c
  MS_ASSERT(fut->state == MS_FUT_PENDING);  // 完成方唯一：目标 G 死亡时所在的 worker
  // 唤醒不变式（T031 接入 .then / 回调链前必读）：本函数不 signal——settle 只发生在目标 G 的死亡路径，msWorkerRun 随后
  // completedCount++ 并 broadcast；若将来引入非死亡的 settle 路径，必须自带唤醒
```

- [ ] **Step 2c.3: 验证 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure` → 26/26；三个新用例单跑各 × 20 → 0 失败；
`ctest --test-dir build --output-on-failure` → 208/208。

提交信息:

```text
🧪 test(vm): pin go spread, nested spawn and abandoned-generator behaviors
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`

---

## Task 3: 宿主 traceback 钩子与端到端 fixtures

**Files:**
- Create: `tests/fixtures/go/{basic,preempt,spawn_storm,isolation,failed_await}.ms` 及侧文件、
  `tests/fixtures/modules/go_await_init/{main.ms,side.ms,main.out,main.code,main.err}`
- Modify: `tools/ms.c`

- [ ] **Step 3.1: 写 fixtures**（侧文件契约: `.out` = stdout 逐字；`.err` 首行 = stderr 子串针；`.code` = 期望退出码；`.env` = `KEY=VALUE`。
  全部 UTF-8 无 BOM、LF、无行尾空白；`.ms` 遵循 `11-style-ms.md`）

`tests/fixtures/go/basic.ms`:

```ms
// basic.ms —— go 返回 Future；顶层 await 即 join（chan 形态随 T030 升级）
var total = 0
var j = go func() { total = 42 }()
await j
print(total)
```

`tests/fixtures/go/basic.out`: `42`（一行，末尾换行）

`tests/fixtures/go/preempt.ms`:

```ms
// preempt.ms —— 两个热循环 G（各自只写己方计数）在时间片下都推进完成
var a = 0
var j = go func() {
    var b = 0
    for i in range(200000) {
        b += 1
    }
    return b
}()
for i in range(200000) {
    a += 1
}
print(a, await j)
```

`tests/fixtures/go/preempt.out`: `200000 200000`

`tests/fixtures/go/spawn_storm.ms`:

```ms
// spawn_storm.ms —— 100 goroutine 压测：各自算各自的结果再汇总（不依赖共享写）
var jobs = []
for i in range(100) {
    jobs.append(go func() { return i * i }())
}
var total = 0
for j in jobs {
    total += await j
}
print(total)
```

`tests/fixtures/go/spawn_storm.out`: `328350`
`tests/fixtures/go/isolation.ms`:

```ms
// isolation.ms —— goroutine 内 uncaught 仅终止该 G 并打印 traceback；主 G 不受影响（退出码 0）
var j = go func() { throw ValueError("boom") }()
print("main done")
```

`tests/fixtures/go/isolation.out`: `main done`；`tests/fixtures/go/isolation.err`: `throw ValueError("boom")`（宿主 traceback 的源码行——
缺省打印无此行，针据此守护钩子已接）；`tests/fixtures/go/isolation.env`: `MS_BG_WAIT_MS=2000`（主 G 不 await，靠收尾等待跑完子 G）

`tests/fixtures/go/failed_await.ms`:

```ms
// failed_await.ms —— Future FAILED：await 时重抛，可被外层 catch 捕获
var j = go func() { throw ValueError("boom") }()
try {
    await j
    print("not reached")
} catch e {
    print("caught: ${e}")
}
print("still alive")
```

`tests/fixtures/go/failed_await.out`（两行）:

```text
caught: ValueError: boom
still alive
```

`tests/fixtures/go/failed_await.err`: `ValueError: boom`

`tests/fixtures/modules/go_await_init/main.ms`:

```ms
// T029 go_await_init：被导入模块顶层的 PENDING await 无法挂起（模块 init 是嵌套执行层；T031 解除）→ 退出码 1
import "side"
print("main")
```

`tests/fixtures/modules/go_await_init/side.ms`:

```ms
// go_await_init 的被导入模块：顶层 await 一个 PENDING Future
var j = go func() { return 1 }()
var v = await j
print(v)
```

`tests/fixtures/modules/go_await_init/main.out`: 空文件（0 字节）；`main.code`: `1`；
`main.err`: `RuntimeError: cannot await a pending Future in this context`

- [ ] **Step 3.2: 确认红**

Run: `cmake --build build`（`CONFIGURE_DEPENDS` 自动重配置注册 6 个新 ctest 项），然后
`ctest --test-dir build -R "fixture_(go_|modules_go_await)" --output-on-failure`
Expected: 6 项中 `fixture_go_isolation` FAIL（`stderr missing "throw ValueError(\"boom")"`——缺省打印无源码行，宿主钩子未接），
其余 5 项通过。

- [ ] **Step 3.3: `tools/ms.c`——注册宿主钩子**（2 处编辑）

(1) 在 `printUncaught` 函数之后（`// run（T011 接入执行）` 注释之前）插入

```c
// T029：后台 goroutine uncaught（07 §3：仅终止该 G）——宿主形态复用 printUncaught（彩色 + 源码行 ^）。
// 回调时该 G 仍换入 VM（VM 错误槽即其错误态）；path / src 取入口脚本（runScript 落定的文件静态量）
static const char* g_entryPath = NULL;
static const char* g_entrySrc = NULL;

static void onGoroutineUncaught(MsVM* vm, void* ud) {
  (void)ud;
  printUncaught(vm, g_entryPath, g_entrySrc);
}
```

(2) `runScript`——在 `      vm.trace = trace ? stdout : NULL;` 之后插入

```c
      vm.onUncaught = onGoroutineUncaught;  // T029：后台 G uncaught 走宿主 traceback 形态
      g_entryPath = path;
      g_entrySrc = src;
```
- [ ] **Step 3.4: 跑绿 + 全量 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "fixture_(go_|modules_go_await)" --output-on-failure`
Expected: 6/6。

Run: `ctest --test-dir build --output-on-failure`
Expected: 214/214（conformance 80 / fixture 102 / unit 32；第 7 个 fixture `go/cancel` 属 Task 4，之后 215 = 最终）。

提交信息:

```text
✨ feat(tools): route background goroutine tracebacks through the host printer and add go fixtures
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`

---

## Task 3b: Task 3 质量评审跟进——宿主打印的根槽重取与色彩探测缓存的原子化

**Files:**
- Modify: `tools/ms.c`（`printUncaught` 一处）、`src/plat/plat_term.c`（缓存原子化）

**背景（Task 3 质量评审，结论"可合并"; 以下为两处一行级的加固）:**
1. `printUncaught` 持裸 `inst` 跨越 `msInternBytes`（T023 既有写法）: 安全性依赖"异常实例到达打印前 `trace` 已入 intern 表"
   的不变式；病态角落（raise 时值栈溢出致 `trace` 从未入表）下 intern 走分配 miss 路径，minor GC 可移动实例，
   `msShapeFieldGet(inst, …)` 即读旧址。Task 3 让该函数多了一个 worker 线程上的调用点（钩子）。VM 层缺省打印
   （`errors.c` 的 `msVmPrintUncaught`）已是正确写法: intern 之后从 `vm->curExc` 根槽重取——对齐之。
2. `msPlatColorsEnabled` 的静态缓存 `probed` / `cached` 是无同步的惰性初始化；本任务后它首次可从 worker 线程被调用
   （钩子内）。`ms.exe` 里实际不可达并发（钩子互相被 `vmLock` 串行化、宿主调用发生在 worker join 之后），但函数无线程安全契约
   （28 §7: 共享可变状态必须注明保护）。

- [ ] **Step 3b.1: 两处加固**（两处编辑，均为既有行为的等价改写）

(a) `tools/ms.c` `printUncaught`——将

```c
  MsObjInstance* inst = (MsObjInstance*)vm->curExc.as.obj;
  MsObjString* tn = msInternBytes(vm, "trace", 5);  // 附挂时已 intern：命中纯哈希零分配
  MsValue tv;
  MsObjList* trace =
      tn != NULL && msShapeFieldGet(inst, tn, &tv) && msIsList(&tv) ? (MsObjList*)tv.as.obj : NULL;
```

替换为

```c
  MsObjString* tn = msInternBytes(vm, "trace", 5);  // 附挂时已 intern：命中纯哈希零分配。病态角落（"trace" 从未入表）下走
  // 分配 miss 路径——实例经 curExc 根槽在 intern 之后重取（同 errors.c 缺省打印），不持裸指针跨越分配窗口
  MsValue tv;
  MsObjList* trace = tn != NULL && msShapeFieldGet((const MsObjInstance*)vm->curExc.as.obj, tn, &tv) &&
                              msIsList(&tv)
                          ? (MsObjList*)tv.as.obj
                          : NULL;
```

(b) `src/plat/plat_term.c`——include 块（`#include <stdlib.h>` 之后）插入 `#include "plat/plat_atomic.h"`；将整个
`msPlatColorsEnabled` 函数替换为

```c
bool msPlatColorsEnabled(void) {
  // 进程级缓存: 0 = 未探测，1 = 关，2 = 开。首次调用可来自 worker 线程（T029：后台 G 的 traceback 钩子）——
  // 探测结果 release 写入、acquire 读取；并发首调时各线程各探测一次（幂等无害），读者不会见到撕裂的中间态
  static PlatAtomic cached = {0};
  const ms_i64 seen = platAtomicLoad(&cached, memory_order_acquire);
  if (seen != 0) {
    return seen == 2;
  }
  const ms_i64 result = probeColors() ? 2 : 1;
  platAtomicStore(&cached, result, memory_order_release);
  return result == 2;
}
```

并把 `src/plat/plat_term.h` 的声明注释改为 `// 进程级缓存（首次调用探测；线程安全——结果原子发布，并发首调各探测一次）`。

若 `static PlatAtomic cached = {0};` 在 MSVC `/experimental:c11atomics` 下无法编译或告警，停下报告实际诊断，不要自行换方案。

- [ ] **Step 3b.2: 验证 + 提交**

Run: `cmake --build build`（零告警），然后 `ctest --test-dir build --output-on-failure` → 214/214；
`ctest --test-dir build -R "^(fixture_go_|fixture_modules_go_await|exceptions|go_future)" --repeat until-fail:20 --output-on-failure` → 0 失败。

提交信息:

```text
🐛 fix(tools): re-fetch the exception from its root slot in printUncaught and make the color probe cache atomic
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`

---

## Task 4: cancel 与 runtime 调试模块

**Files:**
- Modify: `src/sched/future.h`、`src/sched/future.c`（`msFutureCancel`）、`src/module/builtin_libs.c`（`runtime` 模块，env 门控）、
  `tests/unit/test_go_future.c`（追加 4 用例）；Step 4.2b（实现期新增）另修改 `src/sched/sched.h`、`src/sched/sched.c`、`src/vm/vm.c`
- Create: `tests/fixtures/go/cancel.{ms,out,env}`

- [ ] **Step 4.1: 写失败测试**（`test_go_future.c` 在 `abandonedGeneratorSurvives` 之后追加 4 用例；表尾追加 cancelCaught、cancelUncaught、
cancelAsyncFutureFalse、runtimeGate，序号 26–29；分两次写入）

第 1 次写入:

```c
TEST(cancelCaught) {  // runtime.cancel：目标 G 在 try 内的检查点收到 CancelledError（可捕获）；完成后 cancel 返回 false
  setEnv("MS_RUNTIME_DEBUG", "1");
  GoRun g;
  goRunInit(&g,
            "import \"runtime\"\n"
            "var j = go func() {\n"
            "    try {\n"
            "        var n = 0\n"
            "        while true {\n"
            "            n += 1\n"
            "        }\n"
            "        return \"not reached\"\n"
            "    } catch e {\n"
            "        return \"cancelled: ${e}\"\n"
            "    }\n"
            "}()\n"
            "print(runtime.cancel(j))\n"
            "await j\n"
            "print(await j)\n"
            "print(runtime.cancel(j))\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "true\ncancelled: CancelledError: goroutine cancelled\nfalse\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  setEnv("MS_RUNTIME_DEBUG", "");
  goRunFree(&g);
}

TEST(cancelUncaught) {  // 未捕获的取消：Future FAILED(CancelledError)，主 G await 重抛可捕获
  setEnv("MS_RUNTIME_DEBUG", "1");
  GoRun g;
  goRunInit(&g,
            "import \"runtime\"\n"
            "var j = go func() {\n"
            "    var n = 0\n"
            "    while true {\n"
            "        n += 1\n"
            "    }\n"
            "}()\n"
            "print(runtime.cancel(j))\n"
            "try {\n"
            "    await j\n"
            "    print(\"not reached\")\n"
            "} catch e {\n"
            "    print(\"main caught: ${e}\")\n"
            "}\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "true\nmain caught: CancelledError: goroutine cancelled\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
    char* trace = goTrace(&g);
    EXPECT(ctx, strstr(trace, "CancelledError: goroutine cancelled") != NULL);
    free(trace);
  }
  setEnv("MS_RUNTIME_DEBUG", "");
  goRunFree(&g);
}
```
第 2 次写入:

```c
TEST(cancelAsyncFutureFalse) {  // cancel：async Future → false；已完成的 go-Future → false；非 Future → TypeError 槽
  MsVM vm;
  msVmInit(&vm);
  MsObjFuture* asyncFut = msFutureNew(&vm, MS_FUT_KIND_ASYNC);
  MsValue av = msValueObj(&asyncFut->head);
  EXPECT(ctx, msVmPush(&vm, av));  // GC root（分配 / 完成路径可触发回收）
  EXPECT(ctx, !msFutureCancel(&vm, &av));
  EXPECT(ctx, !vm.hasError);
  MsObjFuture* doneFut = msFutureNew(&vm, MS_FUT_KIND_GO);
  MsValue dv = msValueObj(&doneFut->head);
  EXPECT(ctx, msVmPush(&vm, dv));
  MsValue one = msValueInt(1);
  msFutureComplete(&vm, &vm.sched->workers[0], doneFut, &one);
  EXPECT(ctx, !msFutureCancel(&vm, &dv));
  MsValue notFut = msValueInt(3);
  EXPECT(ctx, !msFutureCancel(&vm, &notFut));
  EXPECT(ctx, vm.hasError && strncmp(vm.errMsg, "TypeError: cancel() expects a Future", 36) == 0);
  vm.hasError = false;
  msVmFree(&vm);
}

TEST(runtimeGate) {  // runtime 模块仅 MS_RUNTIME_DEBUG 非空时可导入（对外模块归 T036）
  setEnv("MS_RUNTIME_DEBUG", "");
  RunResult off = runSrc("print(\"before\")\nimport \"runtime\"\nprint(\"after\")\n");
  EXPECT(ctx, off.compileOk && off.hasError);
  EXPECT(ctx, strstr(off.err, "ImportError: module not found: runtime") != NULL);
  EXPECT_STREQ(ctx, "before\n", off.out);
  free(off.out);
  setEnv("MS_RUNTIME_DEBUG", "1");
  RunResult on = runSrc("print(\"before\")\nimport \"runtime\"\nprint(type(runtime.goroutineStats))\nprint(\"after\")\n");
  EXPECT(ctx, on.compileOk && !on.hasError);
  EXPECT_STREQ(ctx, "before\nfunction\nafter\n", on.out);
  free(on.out);
  setEnv("MS_RUNTIME_DEBUG", "");
}
```

fixture `tests/fixtures/go/cancel.ms`、`cancel.out`（三行）、`cancel.env`（`MS_RUNTIME_DEBUG=1`）:

```ms
// cancel.ms —— runtime.cancel(fut)：目标 G 在 try 内的检查点收到 CancelledError；完成后 cancel 返回 false
import "runtime"
var j = go func() {
    try {
        var n = 0
        while true {
            n += 1
        }
        return "not reached"
    } catch e {
        return "cancelled: ${e}"
    }
}()
print(runtime.cancel(j))
await j
print(await j)
print(runtime.cancel(j))
```

```text
true
cancelled: CancelledError: goroutine cancelled
false
```

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure`
Expected: 编译失败——`msFutureCancel` 未定义（测试先行红）。

- [ ] **Step 4.2: `msFutureCancel` + `runtime` 调试模块**

(a) `src/sched/future.h`——在 `void msFuturePark(MsVM* vm, MsObjFuture* fut);` 之后插入

```c
// 取消（08 §7）：PENDING 的 go-Future → 目标 G 在其下一预算耗尽的检查点抛 CancelledError，返回 true；
// async Future / 已完成 → false；非 Future → 错误槽置 TypeError 并返回 false
bool msFutureCancel(MsVM* vm, const MsValue* v);
```

(b) `src/sched/future.c`——文件头注释改为 `// Future 对象实现（T029）：完成 / 挂起 / 取消 + GC mark / free`；include 块改为

```c
#include "sched/future.h"

#include <stdio.h>
#include <stdlib.h>

#include "gc/gc.h"
#include "vm/errors.h"
```

文件末尾追加

```c
bool msFutureCancel(MsVM* vm, const MsValue* v) {
  if (!msIsFuture(v)) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "TypeError: cancel() expects a Future, got %s", msValueTypeName(v));
    msVmRaiseFromSlot(vm, -1);  // native 无行号语境：调用方有指令偏移者自行覆写
    return false;
  }
  MsObjFuture* fut = (MsObjFuture*)v->as.obj;
  if (fut->state != MS_FUT_PENDING || fut->kind != MS_FUT_KIND_GO) {
    return false;  // async Future 取消无效（08 §7）；已完成的 Future 无可取消
  }
  platAtomicStore(&fut->g->cancel, 1, memory_order_relaxed);  // 投递点：目标 G 下一预算耗尽的 CHECK_SAFEPOINT
  return true;
}
```
(c) `src/module/builtin_libs.c`——5 处编辑。文件头注释改为
`// 内置标准库注册表（T024 占位，09 §9；C 实现模块归 T034+；T029：runtime 调试面经 env MS_RUNTIME_DEBUG 门控）`；include 块改为

```c
#include "module/module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "sched/future.h"
#include "sched/sched.h"
#include "vm/errors.h"
#include "vm/vm.h"
```

`buildMath` 之后插入

```c
// T029：runtime 调试面（任务书"经调试开关 / 环境变量暴露"）：MS_RUNTIME_DEBUG 非空时 import "runtime" 可用，
// 仅 cancel / goroutineStats；对外模块归 T036
static bool runtimeDebugEnabled(void) {
  const char* env = getenv("MS_RUNTIME_DEBUG");
  return env != NULL && env[0] != '\0';
}

static MsValue rtCancel(MsVM* vm, int32_t argc, const MsValue* args) {  // cancel(fut) -> bool（08 §7）
  if (argc != 1) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ArgumentError: cancel expects 1 argument");
    msVmRaiseFromSlot(vm, -1);
    return msValueNil();
  }
  return msValueBool(msFutureCancel(vm, &args[0]));
}

static MsValue rtGoroutineStats(MsVM* vm, int32_t argc, const MsValue* args) {  // goroutineStats() -> string（24 §9）
  (void)args;
  if (argc != 0) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ArgumentError: goroutineStats expects 0 arguments");
    msVmRaiseFromSlot(vm, -1);
    return msValueNil();
  }
  char buf[192];
  msSchedStatsLine(vm->sched, buf, sizeof(buf));
  MsObjString* s = msObjStringNew(vm, buf, (int32_t)strlen(buf));
  return s != NULL ? msValueObj(&s->head) : msValueNil();
}

static bool buildRuntime(MsVM* vm, MsObjModule* mod) {
  const MsValue cancel = {.kind = MS_VAL_NATIVE, .as.native = rtCancel};
  const MsValue stats = {.kind = MS_VAL_NATIVE, .as.native = rtGoroutineStats};
  return putConst(vm, mod, "cancel", cancel) && putConst(vm, mod, "goroutineStats", stats);
}
```

注册表替换为

```c
static const struct {
  const char* name;
  MsBuiltinLibCtor ctor;
  bool debugOnly;  // T029：仅调试开关（env）开启时可导入——runtime 对外模块归 T036
} kBuiltinLibs[] = {
    {"math", buildMath, false},
    {"runtime", buildRuntime, true},
    {NULL, NULL, false},
};
```

`msBuiltinLibLookup` 与 `msBuiltinLibBuild` 的 `for` 行（既有代码为 `for (int i = 0; kBuiltinLibs[i].name != NULL; i++) {`——循环变量类型
保持原样，勿改为 `int32_t`）之后各插入

```c
    if (kBuiltinLibs[i].debugOnly && !runtimeDebugEnabled()) {
      continue;  // 调试面未开启：视同不存在（import 走后续解析级 → ImportError）
    }
```

- [ ] **Step 4.2b: 新 G 以满预算起步**（实现期发现——Step 4.3 的 `cancelCaught` / `fixture_go_cancel` 恒定失败）

**现象**: 计划脚本里 `print(runtime.cancel(j))` 紧跟 `go`，主 G 持 `vmLock` 直到 `await` 挂起——子 G 首次运行时取消标记已置位。
新 G 的 ctx 全零 ⇒ 预算为 0 ⇒ **函数入口的第一条 `OP_CHECK_SAFEPOINT` 即判定**（`--0 <= 0`），而入口检查点先于函数体内的 `try`
建立 ⇒ CancelledError uncaught ⇒ Future FAILED ⇒ 主 G 的 `await j` 重抛死亡。

**裁决**: 这是语义缺陷而非测试问题——spec 裁决 11 明写"≤ ~1000 个 safepoint，故 `try { while … }` 可捕获"，预算为 0 起步使该
承诺对刚创建的 G 恰好不成立。修法: **新 G 以满预算起步**（与主 G 一致——主 G 自 `msVmInit` 起 `safepointBudget =
MS_SAFEPOINT_BUDGET`），首个判定点落在约一个预算周期之后（即函数体进入 `try` 之后的循环检查点）；测试脚本一字不改。
代价: 直线短代码的 G 可能在投递前正常结束——协作式取消的既定语义（"投递有 ≤ 一个预算周期的延迟"），记入任务书。

(a) `src/sched/sched.h`——在 `#define MS_RUNQ_CAP 256          // 本地 runq 容量（满则旧半队溢入全局 runq）` 之后插入

```c
#define MS_SAFEPOINT_BUDGET 1000  // CHECK_SAFEPOINT 预算（Debug MSVC ≈ 1ms 量级；耗尽时求值一次让出 / 取消判定）——新 G 以满预算起步
```

(b) `src/vm/vm.c`——删除 `#define MS_SAFEPOINT_BUDGET 1000  // CHECK_SAFEPOINT 预算（Debug MSVC ≈ 1ms 量级；耗尽时求值一次让出 / 取消判定，T029）`
这一行（常量移至 `sched/sched.h`；`vm.c` 已包含该头）。

(c) `src/sched/sched.c` `msGNew`——在 `  g->ctx.errLine = -1;  // T029：换出态错误槽自创建即"无错误"基线（同 msVmInit）——首次换入得到的才是干净槽`
之后插入

```c
  g->ctx.safepointBudget = MS_SAFEPOINT_BUDGET;  // T029：新 G 以满预算起步（同主 G）——首个判定点在约一个预算周期之后，
                                                 // 刚 spawn 即被取消的 G 其 CancelledError 落在函数体入 try 之后的循环检查点
```

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$|fixture_go_cancel" --output-on-failure`
Expected: `go_future` 30/30、`fixture_go_cancel` 通过。

- [ ] **Step 4.3: 跑绿 + 全量 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$|fixture_go_cancel" --output-on-failure`
Expected: `go_future` 30 用例全过；`fixture_go_cancel` 通过。

Run: `ctest --test-dir build --output-on-failure`
Expected: 215/215。

提交信息:

```text
✨ feat(sched): add runtime.cancel and the env-gated runtime debug module
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`
---

## Task 4b: Task 4 质量评审跟进——不变式断言与两条语义钉子

**Files:**
- Modify: `src/sched/future.c`（一行断言）、`tests/unit/test_go_future.c`（`runtimeGate` 补一次调用 + 追加 1 用例）

**背景（Task 4 质量评审，结论"可合并"; 以下为测试钉子与防御性断言）:**
1. `msFutureCancel` 对 `fut->g` 的解引用依赖"PENDING ∧ GO ⇒ `g != NULL`"，该不变式靠 `msVmSpawn` 在 Future 面世前赋值隐式成立——
   T031 扩展 `future.c` 时最易踩塌（测试里就有手工构造的 `g == NULL` Future）。加一行 `MS_ASSERT`（同 `futureSettle` 对 PENDING 前置的断言）。
2. `runtimeGate` 的"开启"分支只断言 `type(runtime.goroutineStats) == "function"`，从未经模块**调用**它——模块构造路径回归时仍会通过。
3. "直线短代码的子 G 在投递前正常结束"（Step 4.2b 引入的语义，协作式取消）只有文档、没有用例钉住。

- [ ] **Step 4b.1: 三处改动**

(a) `src/sched/future.c` `msFutureCancel`——将

```c
  platAtomicStore(&fut->g->cancel, 1, memory_order_relaxed);  // 投递点：目标 G 下一预算耗尽的 CHECK_SAFEPOINT
```

替换为

```c
  MS_ASSERT(fut->g != NULL);  // PENDING ∧ GO ⇒ 目标 G 已发布（msVmSpawn 在 Future 面世前赋值）
  platAtomicStore(&fut->g->cancel, 1, memory_order_relaxed);  // 投递点：目标 G 下一预算耗尽的 CHECK_SAFEPOINT
```

(b) `tests/unit/test_go_future.c` `runtimeGate` 的"开启"分支——将

```c
  setEnv("MS_RUNTIME_DEBUG", "1");
  RunResult on = runSrc("print(\"before\")\nimport \"runtime\"\nprint(type(runtime.goroutineStats))\nprint(\"after\")\n");
  EXPECT(ctx, on.compileOk && !on.hasError);
  EXPECT_STREQ(ctx, "before\nfunction\nafter\n", on.out);
```

替换为

```c
  setEnv("MS_RUNTIME_DEBUG", "1");
  RunResult on = runSrc("print(\"before\")\nimport \"runtime\"\nprint(type(runtime.goroutineStats))\n"
                        "print(len(runtime.goroutineStats()) > 0)\nprint(\"after\")\n");
  EXPECT(ctx, on.compileOk && !on.hasError);
  EXPECT_STREQ(ctx, "before\nfunction\ntrue\nafter\n", on.out);
```

(c) 在 `runtimeGate` 之后、`int main` 之前追加（表尾（`      runtimeGate,` 之后）追加 `      cancelStraightLineCompletes,`，序号 30）:

```c
TEST(cancelStraightLineCompletes) {  // 协作式取消：直线短代码的子 G 在投递前正常结束（入口检查点只递减预算、不判定）
  setEnv("MS_RUNTIME_DEBUG", "1");
  GoRun g;
  goRunInit(&g,
            "import \"runtime\"\n"
            "var j = go func() { return 42 }()\n"
            "print(runtime.cancel(j))\n"
            "print(await j)\n");
  EXPECT(ctx, g.ok);
  if (g.ok) {
    msVmRun(&g.vm, &g.c);
    char* out = goOut(&g);
    EXPECT_STREQ(ctx, "true\n42\n", out);
    free(out);
    EXPECT(ctx, !g.vm.hasError);
  }
  setEnv("MS_RUNTIME_DEBUG", "");
  goRunFree(&g);
}
```

（确定性依据: 主 G 自满预算起步，本脚本到 `await` 为止只有 3 个 CALL 前检查点，不会让出——`runtime.cancel(j)` 必在子 G 首次运行
之前执行；子 G 函数体只有入口检查点这一处，1000 → 999 不判定，正常返回 42。）

- [ ] **Step 4b.2: 验证 + 提交**

Run: `cmake --build build`，然后 `ctest --test-dir build -R "^go_future$" --output-on-failure` → 31/31；`build\tests\test_go_future.exe 30` × 20 → 0 失败；
`ctest --test-dir build --output-on-failure` → 215/215。

提交信息:

```text
🧪 test(sched): pin cooperative-cancel semantics and assert the cancel target invariant
```

Run: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git log --oneline -1`

---

## Task 5: 门禁、文档同步与任务书

**Files:**
- Modify: `docs/language/24-scheduler.md`、`docs/language/21-bytecode.md`、`docs/tasks/T029-preemption-go-future.md`（及格式门禁要求的源文件行）

- [ ] **Step 5.1: 稳定性锤打**（线程 / 切换相关用例反复跑）

Run: `ctest --test-dir build -R "^(go_future|sched|shape_ic|gc_mark)$" --repeat until-fail:30 --output-on-failure`
Run: `ctest --test-dir build -R "^fixture_(go_|modules_go_await)" --repeat until-fail:20 --output-on-failure`
Expected: 0 失败、0 超时。任何一次失败即停下按根因修（不得放宽断言）。

- [ ] **Step 5.2: 三配置全量**

Run（每条之后清空变量）:
`ctest --test-dir build --output-on-failure`
`$env:MS_SCHED_WORKERS='1'; ctest --test-dir build --output-on-failure; $env:MS_SCHED_WORKERS=''`
`$env:MS_SCHED_WORKERS='2'; $env:MS_GC_YOUNG_KB='4'; ctest --test-dir build --output-on-failure; $env:MS_SCHED_WORKERS=''; $env:MS_GC_YOUNG_KB=''`
Expected: 三次均 215/215；记录各自 `Total Test time`。

- [ ] **Step 5.3: clang 门禁**（computed-goto 分发形态；`-Wall -Wextra -Werror -Wshadow`）

Run: `Remove-Item build\CMakeCache.txt; cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang; cmake --build build`
Expected: 零告警。Run: `ctest --test-dir build --output-on-failure` → 215/215。
Run: `Remove-Item build\CMakeCache.txt; cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=cl; cmake --build build --clean-first`
Expected: 零告警；全量 215/215（树留在 MSVC 构建态）。

- [ ] **Step 5.4: 本机 ASan + UBSan**（仓库 `asan` 预设限非 Windows；按 T028 口径手工配置，跑完恢复）

Run: `Remove-Item build\CMakeCache.txt; cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang -DMS_SANITIZERS=ON; cmake --build build`
Run: `ctest --test-dir build --output-on-failure`
Run: `$env:MS_SCHED_WORKERS='2'; $env:MS_GC_YOUNG_KB='4'; ctest --test-dir build --output-on-failure; $env:MS_SCHED_WORKERS=''; $env:MS_GC_YOUNG_KB=''`
Run: `$env:MS_GC_STRESS='1'; ctest --test-dir build -R "^(go_future|sched|gc_basic|gc_young|gc_mark|gc_weakref|exceptions|shape_ic)$" --output-on-failure; $env:MS_GC_STRESS=''`
Expected: 三项全过、0 份 sanitizer 报告（`-fno-sanitize-recover=all`——任何报告即非零退出）。失败即停下按根因修。
恢复: `Remove-Item build\CMakeCache.txt; cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=cl; cmake --build build --clean-first`
→ 全量 215/215。
- [ ] **Step 5.5: 格式门禁**（CI `format` 作业口径 `clang-format --dry-run --Werror`；基线 = `4d67c4e9a`。T028 记录的三个坑照避:
  基线经 **cmd 管道**直喂 clang-format、诊断经 cmd 重定向落临时文件、按 UTF-8 解码后统计——禁止 PowerShell 管道 / `>` 重定向）

新文件归零（在工程目录）: 对 `src/sched/future.h`、`src/sched/future.c`、`src/vm/spawn.h`、`src/vm/spawn.c`、`tests/unit/test_go_future.c`
逐个执行 `C:\Tools\LLVM\bin\clang-format.exe --dry-run --Werror <文件>`；有违规则 `clang-format -i <文件>` 后复验为零（随后重跑
Step 5.1 的第一条确认格式化未改语义）。

既有文件不高于基线（在 **WorkTree 根** `C:\Workspace\Repositories\study\.worktrees\t029-preemption-go-future` 执行）:

```powershell
$cf = 'C:\Tools\LLVM\bin\clang-format.exe'
$tmp = 'C:\Users\asmlo\AppData\Local\Temp\opencode'
$files = 'src/sched/sched.h','src/sched/sched.c','src/sched/worker.c','src/vm/vm.h','src/vm/vm.c','src/vm/errors.c',
  'src/vm/value.c','src/compiler/compiler.c','src/compiler/chunk.c','src/compiler/opcodes.h','src/compiler/disasm.c',
  'src/compiler/serialize.h','src/module/builtin_libs.c','src/plat/plat_thread.c','src/plat/plat_thread.h',
  'src/plat/plat_term.c','src/plat/plat_term.h','tools/ms.c'
foreach ($f in $files) {
  $rel = "aicode/mslang-cc/$f"
  cmd /c "git show 4d67c4e9a:$rel | $cf --dry-run --Werror --assume-filename=$rel > $tmp\fmt_base.txt 2>&1"
  cmd /c "$cf --dry-run --Werror --assume-filename=$rel $($rel.Replace('/', '\')) > $tmp\fmt_now.txt 2>&1"
  $base = ([System.IO.File]::ReadAllLines("$tmp\fmt_base.txt", [System.Text.Encoding]::UTF8) | Where-Object { $_ -match 'error:' }).Count
  $now = ([System.IO.File]::ReadAllLines("$tmp\fmt_now.txt", [System.Text.Encoding]::UTF8) | Where-Object { $_ -match 'error:' }).Count
  "{0,5} -> {1,5}  {2}" -f $base, $now, $f
}
```

Expected: 每个文件 `now ≤ base`。超出者: 仅对落在 T029 新增 / 改动行上的 hunk 手工应用 clang-format 的建议（不重排无关行），复测。
（`vm.c` 的 `OPCODE` 分发区存在 T027/T028 记录在案的度量伪影——只要不高于基线即可。）

- [ ] **Step 5.6: 文档同步**

(a) `docs/language/24-scheduler.md` §4 末尾追加一条:

```markdown
- 实现注记（T029，实现 spec §1 裁决 1/5/6/17/19/21）：当前为**单 mutator + 时间片**——字节码 G 的执行由调度器 `vmLock` 串行化（同一时刻至多一个 worker 执行字节码）；`CHECK_SAFEPOINT` 发射于函数入口、循环头、脚本层 CALL 之前，预算（`MS_SAFEPOINT_BUDGET`，新 G 以满预算起步）耗尽时求值一次：有取消标记 → 抛 CancelledError；其他 G 就绪、有 worker 已取走 G 正等锁（在途计数）、停机或收尾截止已过 → 让出（让出的 G 入全局 runq 尾；释放者等他人取到锁后再找活，即交接）。让出仅发生在最外层执行层（原生回调 / 模块 init / 生成器恢复内的热循环不可抢占）。多线程真并行（per-worker 活寄存器、多 mutator STW 握手、nursery 分区）另立任务。
```

§7 末尾追加一条:

```markdown
- 实现注记（T029，spec §1 裁决 7–10、18、22、23）：`go` 返回 `MS_OBJ_FUTURE` 堆对象 `{state, kind, result, err, g, waiters}`；子 G 的入口帧为 thunk 微 chunk（`[CALL argc flags][RETURN]`，复用 CALL 全部分支），trace 尾帧为 `at go (file:line)`。await 最小形态 = join：DONE → 结果、FAILED → 重抛、非 Future → 原值、PENDING → 最外层挂起；嵌套层（模块 init / 原生回调）的 PENDING await 报 RuntimeError（T031 解除）。后台 G uncaught 在死亡时即时经钩子打印 traceback 并置 FAILED（主 G 不经此路——其错误报告属宿主）；G 结束即回收其栈 / 帧缓冲（回收前闭合残留的开放 upvalue）。`runtime.cancel(fut)` 的投递点是目标 G 下一预算耗尽的 `CHECK_SAFEPOINT`（协作式：直线短代码的 G 可能在投递前正常结束）。
```

§9 表格 `MS_STACK_MAX` 行之后追加一行 `| \`MS_BG_WAIT_MS\` | 0 | 主 G 结束后等待后台 G 的上限（ms；十进制，非正 / 非法 = 0） |`；
表格之后（`runtime.goroutineStats()` 行之后）追加一行:

```markdown
- 实现注记（T029）：`goroutineStats` = `msSchedStatsLine()` 一行文本（各状态计数 / runq 深度 / 窃取 / spawn / 让出 / 平均时间片），`MS_VM_STATS` 以 `sched:` 行输出；`runtime` 模块在 T036 公开前经 `MS_RUNTIME_DEBUG` 非空门控可 `import "runtime"`（仅 `cancel` / `goroutineStats`）。
```
(b) `docs/language/21-bytecode.md` §3.8——将 `  SPAWN            （go 语句：新 G）` 整行替换为
`  SPAWN <argc> <flags>（go 表达式：新 G 执行该调用，栈 [callee, a1..an] → [Future]；flags 同 CALL——T029）`；
§6 末尾追加一行:

```markdown
- 实现注记（T029）：循环头检查点每轮一次（`continue` 路径必经）；预算耗尽时求值一次让出 / 取消判定（单 mutator 时间片，24 §4）。预算常量 `MS_SAFEPOINT_BUDGET` 居 `sched/sched.h`，新 G 以满预算起步。
```

(c) `docs/tasks/T029-preemption-go-future.md`:

(c1) 状态行——将 `- 状态: 未开始` 替换为

```markdown
- 状态: 已完成（<完成日期 YYYY-MM-DD>）——DoD 六项证据见 §4；实现 spec（含实现期裁决 1–23）: docs/superpowers/specs/2026-12-06-t029-preemption-go-future-design.md；实现计划：docs/superpowers/plans/2026-12-06-t029-preemption-go-future.md
```

(c2) 在 `## 1. 目标与范围` 之前插入:

```markdown
## 实现期关键裁决

覆盖 §2 原始设计字面表述之处；依据与论证见 spec §1（为准绳）。

- **并发模型 = 单 mutator + 时间片**（用户裁决）: 调度器级 `MsSched.vmLock`——同一时刻至多一个 worker 执行字节码；GC 核心零改动。08 §1"多线程真并行"、23 §10 per-worker nursery、T028 spec §6 分区方案与遗留 (j) 的 `vm->out` / stats 并发化，整体移交"多 mutator 真并行"后续任务。
- **寄存器换入换出扩容**: `hasError / errMsg / errLine / curExc / callDepth` 纳入 `MsGCtx` 按 G 换出（调用点零改动；parked G 的 `curExc` 进 root 集）。
- **主 G 不再"永不换出"**: 让出 / 挂起 / 结束均换出；`msSchedMain` 返回前换回（宿主观测面不变）。
- **让出的 G 入全局 runq 尾且不唤醒**（`msSchedDefer`）: `findWork` 本地优先，回本地尾会饿死全局队列的 G（Go 同款）。
- **让出条件**: 预算耗尽 ∧（其他 G RUNNABLE ∨ 有在途 G ∨ 停机 ∨ 收尾截止已过）∧ `runDepth == 1`——嵌套层热循环不可抢占。
- **G 的结束判定 = 入口帧弹出 ∨ 错误槽已置**: 直写槽错误（SyntaxError 等）不 unwind 而留帧返回，若误判为让出会入队 → 取走 → 见错即退 → 再入队而死循环。
- **go 入口 = thunk 帧**（`[CALL argc flags][RETURN]`）: 复用 OP_CALL 全部分支；`OP_SPAWN` 布局 `OPL_NONE → OPL_U8_U8`；`MS_COMPILER_VERSION` 1 → 2（SPAWN 布局变更不再 bump: 版本 2 为本分支引入）。
- **Future = `MS_OBJ_FUTURE` 堆对象**；`g->future` 为 GC root，G 死亡即清；T028 遗留 (c) 即死即收（非主 G，在 `vmLock` 临界区内）。
- **await 最小形态 = join**；嵌套层 PENDING await → RuntimeError（T031 解除）；后台 G uncaught 死亡时即时经钩子打印 traceback（`ms.c` 复用彩色形态）；主 G 不经结束收尾（其错误报告与退出码路由属宿主）。
- **cancel 投递点 = 目标 G 下一预算耗尽的 CHECK_SAFEPOINT**（≤ 一个预算周期；`try` 内可捕获）；新 G 以满预算起步（否则函数入口的首个检查点先于 `try` 即判定）；不唤醒 WAITING 的 G（T030）。
- **`runtime` 经 `MS_RUNTIME_DEBUG` 非空门控**可 `import "runtime"`（仅 `cancel` / `goroutineStats`）；`MS_BG_WAIT_MS` → `backgroundWaitMs`（收尾截止）。
- **goroutineStats 埋点**: `msSchedStatsLine()`；`MS_VM_STATS` 新增 `sched:` 行（含平均时间片 µs = DoD"预算粒度 ~1ms（统计口径）"证据）。
- **最外层 `entry` 恒为 G 基底帧**（评审跟进）: 让出后重入时 `frameCount` 可能 > 1，若以当前 `frameCount` 为 entry，异常 unwind 会在重入深度处截断（外层帧的 catch / defer 被跳过）。
- **收尾截止限时等待 + 感知在途 G**（评审跟进）: 后台 G 被别的 worker 窃取后可能不发任何信号地"截止让出 → 重入队"弹跳；主循环收尾窗口内用 `msSchedWaitChangeMs` 限时等待，退出条件为"已过截止 ∨ 无 RUNNABLE 且无在途后台 G"；死锁报错在 `vmLock` 临界区内写。
- **在途 G 计入让出判定 + 释放后交接等待**（实现期发现）: worker 取走字节码 G 时即置 RUNNING、随后才取 `vmLock`；持有者只看 RUNNABLE 则被窃走的 G 饿死——`MsSched.vmWaiting`（等锁前自增、取锁后自减）> 0 即让出；且 SRWLock 非 FIFO，释放者须等取锁代际变化（他人已取到锁）再去找活，否则会抢在被唤醒的在途者之前。
- **即死即收在 `vmLock` 临界区内并 `memset` 清零 ctx**（实现期发现）: `msSchedMarkRoots` 无锁遍历含 DEAD 的 `allG`，ctx 的写入必须同在锁内且"指针 NULL ⇒ 计数 0"。
- **留帧而死的 G 先闭合开放 upvalue 再回收栈**（实现期发现）: 直写槽错误不 unwind 而留帧——`msVmCloseUpvalues(vm, vm->stack)` 后才回收，否则逃逸闭包经 upvalue 读已释放内存。

与 §2 原始设计的差异: 并发模型（"多线程真并行" → 单 mutator 时间片，真并行另立任务）；主 G 不再恒活于 VM（让出 / 挂起 / 结束均换出，`msSchedMain` 返回前换回）；cancel 注入点细化（"CHECK_SAFEPOINT 检查取消标记" → 预算耗尽的检查点，新 G 满预算起步）；`runtime` 暴露方式（env `MS_RUNTIME_DEBUG` 门控的内置模块）；go 入口采用 thunk 微 chunk 而非独立的 C 入口。
```
(c3) §4 DoD 六行改 `[x]` 并附证据——将六行整体替换为:

```markdown
- [x] 长热循环不阻塞其他 G；预算粒度 ~1ms（统计口径）——`preemptInterleave`（两热循环 G 中点互见对方进度 > 0）、`yieldLetsQueuedGRun`、`singleGNeverYields`、`fixture_go_preempt`；时间片实测见验证口径（`sched:` 行 `slice_us`）
- [x] `go f()` 并发执行完成；await 最小形态先行接通（join）——`spawnResult`、`spawnCalleeKinds`（类 / native / 生成器 callee）、`fixture_go_basic`
- [x] goroutine 内 uncaught 打印 traceback 不影响主 G（退出码 0）——`uncaughtIsolated`、`fixture_go_isolation`（`.err` 针 = 宿主源码行，守护钩子已接）
- [x] Future FAILED：await 时重抛——`failedFutureReraise`（C 层经 globals 轮询 `state == FAILED` + 脚本层 catch）、`childArityErrorFails`、`fixture_go_failed_await`
- [x] cancel：go-Future 收到 CancelledError 可捕获；async-Future 返回 false——`cancelCaught`、`cancelUncaught`、`cancelAsyncFutureFalse`、`fixture_go_cancel`
- [x] 100 goroutine 压测：spawn 风暴 + 汇总计数正确——`spawnStorm`、`fixture_go_spawn_storm`（100 × go，Σi² = 328350）
```

(c4) §5（`## 5. 测试计划` 至 `## 6. 风险与备注` 之前）整体替换为:

```markdown
## 5. 测试计划（实际落地）

### 5.1 C 单测 `tests/unit/test_go_future.c`（ctest `go_future`，31 用例）

| 用例 | 验证 |
|------|------|
| `perGErrorSlots` | 错误槽 / callDepth 随 G 换入换出（异常隔离的根 mechanism） |
| `yieldLetsQueuedGRun` | 单 worker + 预入队假 G：主 G 热循环让出，假 G 先于 "main done"；run 后主 G 已换回 |
| `singleGNeverYields` | 单 G 长循环零让出（既有语义不变） |
| `deadlineForcesYield` | 收尾截止已过：热循环 G 在检查点让出 |
| `bgWaitEnv` | `MS_BG_WAIT_MS` 解析（有效 / 回落）与 `msSchedInit` 读入 |
| `statsLine` | goroutineStats 一行文本字段齐全 |
| `yieldPreservesOuterCatch` | 函数深处让出后重入：异常 unwind 不被重入深度截断（外层 catch 生效） |
| `waitChangeTimesOut` | 限时等待：无状态变化时于时限附近返回（收尾截止不依赖信号） |
| `bytecodeGOnWorkerThread` | worker 线程持 vmLock 运行字节码 G（跨线程 enter / leave / 完成 broadcast） |
| `spawnResult` | go 返回 Future：type / await 取回 / 重复 await 同值 |
| `spawnCalleeKinds` | thunk 复用 OP_CALL：类实例化 / native / 生成器 callee |
| `spawnStorm` | 100 × go 各自累加后汇总 = 328350 |
| `droppedFutureSurvivesGc` | 弃置的 Future 是其 G 的 root（`MS_GC_STRESS` + `MS_GC_YOUNG_KB=4`） |
| `bgWaitDeadline` | `MS_BG_WAIT_MS=200` + 无限循环子 G：截止后返回；未设时立即返回 |
| `bgWaitEarlyReturn` | 后台 G 全部结束后远早于截止返回 |
| `awaitNonFuture` | `await 42` → 42 |
| `uncaughtIsolated` | G 内 throw：钩子打印 traceback、Future FAILED、主 G 无错 |
| `failedFutureReraise` | FAILED Future：await 重抛可捕获 |
| `errorsIsolatedBetweenGs` | 两 G 各自 raise / 捕获互不串扰 |
| `childArityErrorFails` | 实参错误在子 G 内以 ArgumentError 失败 |
| `preemptInterleave` | 两热循环 G 中点互见对方进度 > 0（缺省 worker 数——含子 G 被窃走后"在途"的路径） |
| `goRequiresCall` | `go x` 编译错；SPAWN 进入反汇编 |
| `deadGUpvaluesClosed` | 留帧而死的后台 G（直写槽错误）：开放 upvalue 先闭合再回收栈，逃逸闭包仍读到 7 |
| `spawnSpread` | `go f(*args)` 末位展开经 SPAWN flags 透传 |
| `nestedSpawn` | 子 G 再 spawn 孙 G（非主 G 中途切 G） |
| `abandonedGeneratorSurvives` | 子 G 留帧而死后，其上创建的生成器仍可在主 G 推进 |
| `cancelCaught` | 目标 G 在 try 内捕获 CancelledError；完成后 cancel 返回 false |
| `cancelUncaught` | 未捕获取消 → FAILED(CancelledError)，主 G await 重抛可捕获 |
| `cancelAsyncFutureFalse` | async Future / 已完成 → false；非 Future → TypeError 槽 |
| `runtimeGate` | `runtime` 仅 `MS_RUNTIME_DEBUG` 非空时可导入；开启时 `goroutineStats()` 经模块调用返回非空串 |
| `cancelStraightLineCompletes` | 协作式取消：直线短代码的子 G 在投递前正常结束（新 G 满预算起步的既定语义） |
```
（§5 续，紧接上表）

```markdown
### 5.2 ms fixtures

`tests/fixtures/go/`: `basic`（42）、`preempt`（`200000 200000`）、`spawn_storm`（328350）、`isolation`（`.env MS_BG_WAIT_MS=2000`；
stdout `main done`、`.err` 针 = 宿主 traceback 的源码行、退出码 0）、`failed_await`、`cancel`（`.env MS_RUNTIME_DEBUG=1`）；
`tests/fixtures/modules/go_await_init`（嵌套层 PENDING await → 退出码 1）。

conformance: `05-func-await-toplevel` 期望由编译错 3 改为运行错 1（`undefined name 'f'`）；`21-bc-01..05` 反汇编快照重跑（仅含函数与调用的
`21-bc-05` 变化）；既有 `test_compiler_basic`（精确指令序列断言）与 `fixture_vm-basic_trace_dump`（`--trace` 金样）随 CHECK_SAFEPOINT
插桩同步期望，严格度不变。

合计 ctest 215 = 基线 207 + `go_future` 1 + fixtures 7（conformance 80 / fixture 103 / unit 32）。
```

(c5) 文件末尾追加（`<…>` 处按 Step 5.1–5.5 的实测如实填写；未做的项写"未验证"，不得留空或估数）:

```markdown
**验证口径（<日期>，如实记录）**

- 已通过（本机 Debug / Windows，<CPU 型号>）: `cl` 全新构建（`--clean-first`）零告警；全量 ctest 215/215 三配置——缺省 <秒>、`MS_SCHED_WORKERS=1` <秒>、`=2` + `MS_GC_YOUNG_KB=4` <秒>。
- clang 门禁: 本机 clang <版本>（GNU 前端 + MSVC ABI，无 sanitizer）复用同一 `build/` 全新构建，`-Wall -Wextra -Werror -Wshadow` 零告警，215/215（computed-goto 分发形态）；切回 `cl` 后全新构建零告警、215/215。
- 格式门禁: 5 个新文件归零；18 个既有文件均不高于基线 `4d67c4e9a`（逐文件 base → now 数字附于提交说明或本节）。
- 稳定性: `go_future` / `sched` / `shape_ic` / `gc_mark` 各 30 轮、`go` fixtures 20 轮 `--repeat until-fail` 0 失败。
- 时间片粒度（统计口径）: `fixture_go_preempt` 下 `MS_VM_STATS=1` 的 `sched:` 行 `slice_us=<值>`（Debug MSVC）。
- ASan + UBSan（本机手工配置，T028 口径）: 全量 215/215、`=2` + `MS_GC_YOUNG_KB=4` 215/215、`MS_GC_STRESS=1` 子集 <N>/<N>，0 份报告。
- 未验证: Linux / macOS 构建（含 POSIX 分支的 `platCondTimedWait`）；Release 构建时长；死锁报错路径的端到端（T030）。

## 遗留与须知（<日期>）

- (a) **多 mutator 真并行未做**（本任务裁决）: per-worker 活寄存器、多 mutator STW 握手、nursery 分区、共享结构加锁、`MsValue` 槽原子性——另立任务；届时 `vmLock` 退化为局部锁，时间片让出机制保留。
- (b) **嵌套层不可抢占 / 不可挂起**: 原生回调、模块 init、生成器恢复内的热循环返回最外层前不让出；嵌套层 PENDING await 报 RuntimeError（`fixture_modules_go_await_init`）——T031 解除。
- (c) **取消不唤醒 WAITING 的 G**，投递有 ≤ 一个预算周期的延迟——唤醒式取消随 T030 票据撤销。协作式取消: 直线短代码（无 ≥ 一个预算周期的循环）的 G 可能在投递前正常结束，`runtime.cancel` 返回 `true` 并不保证生效。
- (d) **Future 仅最小形态**: 无 `.then/.catch/all/race`；失败 Future 在 G 死亡时即时打印（无收尾扫描表）——T031。
- (e) **`runtime` 为调试面**（`MS_RUNTIME_DEBUG` 门控）——T036 公开并移除门控。
- (f) **trace 项解析有两份**: `msVmPrintUncaught`（VM 层缺省形态）与 `tools/ms.c` 的彩色形态——后续可统一到 VM 层。
- (g) **POSIX `platCondTimedWait` 以 `CLOCK_REALTIME` 计时**（条件变量缺省 condattr）：系统时钟回拨会让单次等待睡过头、截止迟到
  （前拨无害——循环按单调钟复核）。本机未编译该分支；Linux 门禁前可改 `pthread_condattr_setclock(CLOCK_MONOTONIC)`。
- (h) **收尾截止至多被越过"一轮循环"的时长**（`waitMs` 取自本轮开头的时刻；信息级，不影响"不早于截止退出"）。
- (i) **`failDeadlock` 报错路径无端到端覆盖**: T029 脚本层不可达（主 G 已死且无可运行时循环先于死锁判定退出）——T030 的 `deadlock.ms` 接入。
- (j) **主 G `await` 一个永不结束的子 G = 进程不退出**（与 Go 一致: 对方在跑不算死锁）——`MS_BG_WAIT_MS` 只在主 G 结束后起算；需要超时的脚本归 T032 timers。
- (k) **Future settle 不发信号**，依赖"settle 只发生在目标 G 死亡路径 ⇒ `msWorkerRun` 随后 broadcast"这一不变式（`future.c` 已注明）——T031 的 `.then` / 回调链若引入非死亡的 settle 路径，必须自带唤醒。
- (l) **`OP_SPAWN` 布局变更未再 bump `MS_COMPILER_VERSION`**: 版本 2 为本分支引入，无"版本 2 但不含 SPAWN/AWAIT"的已发布产物；"新编译器产物 + 旧二进制"的前向不兼容不在版本号拦截范围。
- (m) **匿名函数帧在 traceback 里函数名为空**（`at  (file:line)`）: T023 既有行为（匿名 chunk 的 `nameLen == 0`），非 T029 引入；go 入口 thunk 帧则显示为 `at go (file:line)`。可作为后续打磨项（`<anonymous>` 占位）。
- (n) **traceback 的源码行 `^` 指示假定错误发生在入口文件**（T023 遗留的单文件假设）: 被导入模块里的错误会按"入口源码 × 最内层帧行号"打印错位的源码行（如 `modules/go_await_init` 指向入口文件第 3 行）。
- (o) **T031 引入函数级 await 后的 traceback 扇出**: ruling 10 下每一层失败 Future 都打印一份完整 traceback——语义正确，届时复核用户体验（同一底层错误 N 份 trace）。
- (p) **新 G 以满预算起步的副作用**: 所有新建 G（不限于 `go`）的首次让出 / 取消 / 截止判定点在约一个预算周期之后（Debug MSVC ≈ 1ms）——首时间片上限随之变为"一个预算 + 入口前的直线代码"；与主 G 自 `msVmInit` 起的行为一致。
- (q) **`finishBytecodeG` 内两处冗余判空**（顶部已按 `g->future == NULL` 早退）: 无行为影响，留待 T031 改动该函数时顺手清理。
```

- [ ] **Step 5.7: 提交文档**

提交信息:

```text
📝 docs(t029): sync design docs and record DoD evidence and verification scope
```

Run（工程目录）: `git add -A; git commit -q -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt; git status --short`
Expected: 新提交；`git status --short` 无输出（树干净）。

---

## 合并与收尾（finishing-a-development-branch）

1. WorkTree 上确认 `git status --short` 无输出、全量 ctest 215/215（MSVC 全新构建态——Step 5.4 末已恢复）。
2. 回到主检出（`C:\Workspace\Repositories\study`，`main`）。提交信息写入临时文件后执行
   `git merge --no-ff t029-preemption-go-future -F C:\Users\asmlo\AppData\Local\Temp\opencode\t029_commit_msg.txt`，信息为:

   ```text
   ✨ feat(sched): merge T029 preemption, go/Future and single-mutator time-slicing
   ```

   （fast-forward 可行则 `--ff-only`；冲突即停下报告。主检出里 `aigame/tscod/` 的未跟踪 / 已修改文件属用户在途工作——不得触碰、不得 `git add -A`。）
3. `git branch -d t029-preemption-go-future`；`git worktree remove .worktrees/t029-preemption-go-future`。
4. 主检出 `aicode/mslang-cc` 重新配置并全新构建（`cmake --preset debug; cmake --build build --clean-first`），全量 ctest 215/215 确认合并结果。
5. 任务书状态行补"已合并至 main（merge commit `<哈希>`，开发分支已删除）"；`docs/tasks/README.md` 总表 T029 行 `⬜` → `✅`；
   commit `📝 docs(tasks): mark T029 done in the index after merge to main`。

