# T028 调度器骨架与可增长栈 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** G/M 结构与状态机、本地 runq + 窃取、worker 线程池、可增长栈（8KB ×2 / 1GB / 可捕获 StackOverflowError）、主 G 退出策略、GC roots 遍历多 G 栈、死锁判定框架；主 G 在新骨架上全量既有 201 项 ctest 零回归。

**Architecture:** G 上下文 = 寄存器换入换出（`MsG.ctx` 换出态，`MsVM` 字段为活寄存器，`msGEnter/msGLeave` 切换）；`MsSched` 持 workers/全局 runq/allG/互斥与条件变量；
worker 0 = 主线程直接运行主 G，其余 worker 取 G → 运行 → park。栈 = 值栈与帧数组共用字节预算，×2 realloc + 开放 upvalue 重定基。
spec: `docs/superpowers/specs/2026-12-01-t028-scheduler-core-design.md`（§1 实现期裁决为准绳）。

**Tech Stack:** C11（MSVC /W4 /WX + GCC/Clang -Wall -Wextra -Werror -Wshadow）、CMake Ninja、ctest、plat 线程/原子封装。

**构建/测试命令（工作目录 = WorkTree 工程 `C:\Workspace\Repositories\study\.worktrees\t028-scheduler-core\aicode\mslang-cc`，全程一致）：**

- 首次配置（WorkTree 无 `build/`）: `cmake --preset debug`（Ninja Debug + MSVC；Task 1 改 CMakeLists 后再跑一次）
- 构建: `cmake --build build`
- 全量: `ctest --test-dir build --output-on-failure`（基线 201/201；实际序列: Task 1 后 202、Task 2 后 204、Task 3 后 204、Task 4 后 205、Task 5 后 206，Task 5 复审补入 `fixture_sched_trace_elision` 后 207 = 最终；下文各 Task 的 Expected 数字为计划期估值）
- 单测程序: `ctest --test-dir build -R "^sched$" --output-on-failure`；单用例 `build\tests\test_sched.exe <序号>`（无参跑全部；序号 = 用例表中下标，自 0 起）
- clang 门禁（本机 `C:\Tools\LLVM\bin\clang.exe` 18.x，GNU 前端 + MSVC ABI，无 sanitizer；与 T027 口径一致）: 复用同一 `build/`
  （不新建构建目录）——`Remove-Item build\CMakeCache.txt` 后 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang`，
  `cmake --build build` 零告警 + 全量 ctest；门禁后 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=cl` 切回并 `--clean-first`
- **控制台编码纪律（务必遵守）**: `rules.ninja` 以 CP936 控制台下 `cl /showIncludes` 输出探测依赖前缀；构建时**禁止**改动控制台编码
  （`[Console]::OutputEncoding`、`chcp`、`$OutputEncoding`）——否则 Ninja 静默丢失头文件依赖记录。工具里中文显示为乱码属正常。
  每个任务最终验证前执行 `cmake --build build --clean-first` 做全新构建（几分钟）。
- env 注入（手工复现）: `$env:MS_SCHED_WORKERS='2'; ...; $env:MS_SCHED_WORKERS=''`

**关键既有事实（侦察结论；行号为基线 `f0e51cdf0` 的行号，工程师勿重新探索）：**

- `MsVM` 定义 `src/vm/vm.h:74-105`（`safepointBudget` 是末字段）；`msVmInit` `src/vm/vm.c:88-145`；`msVmFree` `:147-201`
  （`free(vm->stack/frames/tryStack)` 在 `:194-196`）；`msVmPush` `:203-233`（含开放 upvalue 重定基循环 `:211-228`）；`msVmRun` `:599-655`
  （模块帧 `MS_ARRAY_PUSH` `:647`，末行 `msVmRunFrames(vm)` `:654`）；`OP_CHECK_SAFEPOINT` `:3206-3210`；`MS_STACK_MAX` `:34`。
- 帧数组压入点 4 处（全部 `MS_ARRAY_PUSH(vm->frames, ...)`）: `vm.c:647`、`call.c:85`、`generator.c:93`、`module.c:461`；
  `MS_VM_MAX_FRAMES` 检查 `call.c:29-32`、宏 `call.h:8`。
- 原生调用点 6 处（`args` 别名值栈）: `vm.c:1974`（bound native，局部 `fn`）、`:2024`（`args` 定义于 `:1835`）、`:2198`、`:2330`、`:2384`、`value.c:1180`。
- `msVmRaiseFromSlot` `errors.c:180`（幂等：`hasError` 已置即返回；自身压栈 inst/msg root——溢出路径须留余量）；`callErr` 模式 `call.c:17-23`。
- `gcMarkRoots` `gc.c:323-340`（开放 upvalue 链遍历 `:330-333`）；`msErrorsMarkRoots` `errors.c:16-25`（帧 closure/defers）；
  `gcMarkValueRange` `gc.c:317`；`gcMinor`/`gcCollectAll` 声明 `gc/gc_young.h`。
- `GcHeap.youngA` 在堆生命周期内不变（`gc.c:119`）；`PlatAtomic` `plat/plat_atomic.h`；线程/互斥/条件变量 `plat/plat_thread.h`（无 CPU 数、无 sleep）。
- 测试框架：`tests/unit/test_harness.h`（`TEST(name)` → `static void name(TestCtx* ctx)`；`EXPECT/EXPECT_EQ/EXPECT_STREQ`）；
  执行驱动 `tests/unit/run_src_drive.h`（`runSrc`/`runSrcCommon`）；`main`/用例表模式抄 `tests/unit/test_gc_young.c:711-747`。
- `tests/unit/test_func_call.c:150-156` `callFrameLimit`（无穷递归 → `strstr(err, "StackOverflowError")`）——缺省 1GB 预算下须注入小预算。
- CMake: `foreach` 建占位库 `CMakeLists.txt:62-66`（`ms_sched` 仅链 `ms_common`）；新源文件经 `target_sources` 追加；新单测经 `tests/CMakeLists.txt`
  的 `ms_add_test` 注册；既有 `ms_gc → ms_vm` 符号互调系"静态库符号在最终链接统一解析"惯例（`gc.c:334-335` 注）。
- 提交信息格式 `<gitmoji> <type>(<scope>): <message>`；文本 UTF-8 无 BOM、LF、无行尾空白；每次写入/编辑 ≤100 行。

---

## Task 1: 基座——类型、生命周期、寄存器换入换出、env、CMake 接线

**Files:**
- Create: `src/sched/sched.h`、`src/sched/sched.c`（覆盖占位）、`src/sched/stack.h`、`src/sched/stack.c`（本任务仅 `msStackMaxBytes`）、`tests/unit/test_sched.c`
- Modify: `src/plat/plat_thread.h/.c`（`platCpuCount`、`platThreadSleepMs`）、`src/vm/vm.h`（前向声明 + `sched`/`g` 字段）、`src/vm/vm.c`（include、`msVmInit` 尾钩、`msVmFree` 改经调度器释放）、`CMakeLists.txt`、`tests/CMakeLists.txt`

- [x] **Step 1.1: 写失败测试**（`tests/unit/test_sched.c` 新建；分两次写入：前 60 行 / 余下）

```c
// T028 调度器骨架与可增长栈单测：G 生命周期/换入换出/env → 可增长栈 → runq/窃取 → 线程池 → GC roots/死锁
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "obj/obj_string.h"
#include "sched/sched.h"
#include "sched/stack.h"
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

// 假 G 记录器：fn 对计数器原子 +1（线程池下并发）；单线程用例另记执行序（g->id）
typedef struct FakeLog {
  PlatAtomic ran, runningSeen;
  int32_t order[16];
  int32_t orderCount;
} FakeLog;

static void fakeLogInit(FakeLog* log) {
  platAtomicInit(&log->ran, 0);
  platAtomicInit(&log->runningSeen, 0);
  log->orderCount = 0;
}

static void fakeFn(MsG* g) {
  FakeLog* log = g->arg;
  if (g->state == MS_G_RUNNING) {
    platAtomicAdd(&log->runningSeen, 1, memory_order_relaxed);
  }
  platAtomicAdd(&log->ran, 1, memory_order_relaxed);
  if (log->orderCount < 16) {
    log->order[log->orderCount++] = g->id;
  }
}

static MsG* newFake(MsVM* vm, FakeLog* log) { return msGNew(vm->sched, fakeFn, log); }

static int32_t ran(const FakeLog* log) { return (int32_t)platAtomicLoad(&log->ran, memory_order_relaxed); }

TEST(gLifecycle) {  // 创建 → RUNNABLE；合法迁移；同态幂等；msVmFree 统一回收
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  EXPECT(ctx, s != NULL);
  EXPECT(ctx, vm.g != NULL && vm.g == s->mainG);
  EXPECT_EQ(ctx, MS_G_RUNNING, s->mainG->state);
  FakeLog log;
  fakeLogInit(&log);
  MsG* g = newFake(&vm, &log);
  EXPECT(ctx, g != NULL && g->fn == fakeFn && g->arg == &log);
  EXPECT_EQ(ctx, MS_G_RUNNABLE, g->state);
  EXPECT(ctx, g->stackMaxBytes == s->stackMaxBytes);
  EXPECT_EQ(ctx, 1, msSchedCountState(s, MS_G_RUNNABLE));
  msGSetState(s, g, MS_G_RUNNING);
  msGSetState(s, g, MS_G_WAITING);
  msGSetState(s, g, MS_G_RUNNABLE);
  msGSetState(s, g, MS_G_RUNNING);
  msGSetState(s, g, MS_G_DEAD);
  msGSetState(s, g, MS_G_DEAD);
  EXPECT_EQ(ctx, MS_G_DEAD, g->state);
  EXPECT_EQ(ctx, 0, msSchedCountState(s, MS_G_RUNNABLE));
  msVmFree(&vm);
}

TEST(gEnterLeave) {  // 寄存器换入换出（spec §2 不变式：活寄存器 ↔ ctx）
  MsVM vm;
  msVmInit(&vm);
  MsG* main = vm.g;
  EXPECT(ctx, msVmPush(&vm, msValueInt(11)));
  MsG* f = msGNew(vm.sched, NULL, NULL);
  f->ctx.safepointBudget = 42;
  msGEnter(&vm, f);  // 主 G 换出（活寄存器 → main->ctx），f 换入
  EXPECT(ctx, vm.g == f);
  EXPECT(ctx, vm.stack == NULL && vm.stackTop == 0);  // f 无缓冲
  EXPECT_EQ(ctx, 42, vm.safepointBudget);
  EXPECT_EQ(ctx, 1, main->ctx.stackTop);
  EXPECT_EQ(ctx, 11, main->ctx.stack[0].as.i);
  msGEnter(&vm, main);  // 换回：f 换出，主 G 活寄存器复原
  EXPECT(ctx, vm.g == main);
  EXPECT_EQ(ctx, 1, vm.stackTop);
  EXPECT_EQ(ctx, 11, vm.stack[0].as.i);
  EXPECT_EQ(ctx, 42, f->ctx.safepointBudget);
  EXPECT(ctx, f->ctx.stack == NULL);
  msGLeave(&vm);
  EXPECT(ctx, vm.g == NULL && vm.stack == NULL && vm.stackTop == 0 && vm.frames == NULL);
  EXPECT_EQ(ctx, 1, main->ctx.stackTop);
  EXPECT_EQ(ctx, 11, main->ctx.stack[0].as.i);
  msVmFree(&vm);  // vm.g == NULL：msSchedFree 直接释放 main->ctx 缓冲
}
```

```c
TEST(workerCountEnv) {  // MS_SCHED_WORKERS：缺省 min(cpu, 8)；十进制 ≥1；非法回落；上限 64
  const int32_t cpu = platCpuCount();
  const int32_t def = cpu < MS_SCHED_DEFAULT_MAX ? cpu : MS_SCHED_DEFAULT_MAX;
  const char* keys[] = {"", "2", "0", "abc", "2x", "-1", "999"};
  const int32_t want[] = {-1, 2, -1, -1, -1, -1, MS_SCHED_MAX_WORKERS};  // -1 = 缺省
  for (int i = 0; i < 7; i++) {
    setEnv("MS_SCHED_WORKERS", keys[i]);
    MsVM vm;
    msVmInit(&vm);
    EXPECT_EQ(ctx, want[i] < 0 ? def : want[i], vm.sched->workerCount);
    msVmFree(&vm);
  }
  setEnv("MS_SCHED_WORKERS", "");
}

TEST(nurseryShared) {  // T028 per-worker nursery 槽位：全部 = heap->youngA（身份句柄；分区归 T029，spec §6）
  setEnv("MS_SCHED_WORKERS", "3");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  EXPECT_EQ(ctx, 3, vm.sched->workerCount);
  for (int i = 0; i < 3; i++) {
    EXPECT(ctx, vm.sched->workers[i].nursery == (void*)vm.heap->youngA);
  }
  msVmFree(&vm);
}

TEST(stackMaxEnv) {  // MS_STACK_MAX：十进制字节；< 16KB（两块初始缓冲之和）或非法回落 1GB
  const char* keys[] = {"", "65536", "16384", "16383", "abc", "-1", "12x"};
  const size_t want[] = {MS_STACK_MAX_BYTES, 65536, 16384, MS_STACK_MAX_BYTES,
                         MS_STACK_MAX_BYTES, MS_STACK_MAX_BYTES, MS_STACK_MAX_BYTES};
  for (int i = 0; i < 7; i++) {
    setEnv("MS_STACK_MAX", keys[i]);
    MsVM vm;
    msVmInit(&vm);
    EXPECT_EQ(ctx, (long long)want[i], (long long)vm.sched->stackMaxBytes);
    msVmFree(&vm);
  }
  setEnv("MS_STACK_MAX", "");
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      gLifecycle, gEnterLeave, workerCountEnv, nurseryShared, stackMaxEnv,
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

- [x] **Step 1.2: 注册测试并确认失败**

`tests/CMakeLists.txt` 末尾追加:

```cmake
ms_add_test(sched ms_sched ms_vm ms_obj ms_gc ms_compiler ms_binder)  # T028：调度器骨架与可增长栈
```

`CMakeLists.txt` 在 `:127`（`target_sources(ms_gc PRIVATE src/gc/handles.c) ...`）之后插入:

```cmake
# T028：调度器骨架（G/M/runq/窃取）与可增长栈；sched ↔ vm/gc 互调系沿用"静态库符号在最终链接统一解析"惯例
target_sources(ms_sched PRIVATE src/sched/stack.c)
target_link_libraries(ms_sched PUBLIC ms_vm ms_gc ms_obj ms_plat)
target_link_libraries(ms_vm PUBLIC ms_sched)
target_link_libraries(ms_gc PUBLIC ms_sched)
```

Run: `cmake --preset debug; cmake --build build`
Expected: 链接失败——`test_sched.exe` 未解析符号 `msSchedInit/msGNew/msGSetState/msGEnter/msGLeave/msSchedCountState/msSchedFree/msStackMaxBytes/platCpuCount`（红）。
（若 configure 报 `ms_sched ↔ ms_vm/ms_gc` 循环依赖：CMake 对静态库循环以重复链接行处理，正常不报；万一报错，把
`target_link_libraries(ms_sched PUBLIC ms_vm ms_gc ms_obj ms_plat)` 改为 `PRIVATE` 并在 `tests/CMakeLists.txt` 的 sched 行保持显式列出——语义不变。）

- [x] **Step 1.3: plat 新增 `platCpuCount` / `platThreadSleepMs`**

`src/plat/plat_thread.h` 在 `platThreadYield` 声明（`:27`）之后追加:

```c
int32_t platCpuCount(void);  // 逻辑处理器数（探测失败返回 1）
void platThreadSleepMs(uint32_t ms);  // 休眠（单测等待线程就位；timers 归 T032）
```

`src/plat/plat_thread.c`: POSIX 包含块 `#include <sched.h>` 改为 `#include <sched.h>` + `#include <time.h>` + `#include <unistd.h>`；
Windows 段 `platThreadYield` 之后追加 `platCpuCount`/`platThreadSleepMs` 两函数（Win 版）；POSIX 段 `platThreadYield` 之后追加 POSIX 版:

```c
// Windows 段
int32_t platCpuCount(void) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return (int32_t)si.dwNumberOfProcessors;
}

void platThreadSleepMs(uint32_t ms) { Sleep(ms); }
```

```c
// POSIX 段
int32_t platCpuCount(void) {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (int32_t)n : 1;
}

void platThreadSleepMs(uint32_t ms) {
  struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
  nanosleep(&ts, NULL);
}
```

- [x] **Step 1.4: `src/sched/stack.h` / `stack.c`（本任务仅常量与 env 解析；Task 2 补齐增长逻辑）**

```c
// src/sched/stack.h
// 可增长栈（T028，24 §3）：G 的值栈与帧数组共用字节预算——8KB 起步、×2 复制迁移、超限 raise StackOverflowError
#ifndef INCLUDE_MS_SCHED_STACK_H_
#define INCLUDE_MS_SCHED_STACK_H_

#include <stddef.h>
#include <stdint.h>

#include "vm/vm.h"

#define MS_STACK_START_BYTES (8u * 1024u)                 // 首次分配（值栈 / 帧数组各自）
#define MS_STACK_MAX_BYTES ((size_t)1024 * 1024 * 1024)   // 缺省预算上限（24 §3）

// env MS_STACK_MAX（十进制字节）：< 2 × 8KB（两块初始缓冲）或非法回落缺省
size_t msStackMaxBytes(void);

#endif  // INCLUDE_MS_SCHED_STACK_H_
```

```c
// src/sched/stack.c
// 可增长栈实现（T028）：字节预算 + ×2 复制迁移（开放 upvalue location 重定基）
#include "sched/stack.h"

#include <stdlib.h>

size_t msStackMaxBytes(void) {
  const char* env = getenv("MS_STACK_MAX");
  if (env != NULL && env[0] != '\0') {
    char* end = NULL;
    unsigned long long v = strtoull(env, &end, 10);
    if (end != env && *end == '\0' && env[0] != '-' && v >= 2 * MS_STACK_START_BYTES) {
      return (size_t)v;
    }
  }
  return MS_STACK_MAX_BYTES;
}
```

- [x] **Step 1.5: `src/sched/sched.h`**（覆盖占位库的头文件——头文件无占位，新建；完整 API 一次写就，Task 3/4/5 依次实装其余声明）

```c
// 调度器骨架（T028，24 §1-§4 §8 §9）：G（执行上下文 + 状态）/ M（worker + 本地 runq）/ 全局 runq / 窃取 / park；
// 寄存器换入换出（spec §2 不变式）。多 worker 并发执行字节码归 T029（per-worker 活寄存器）
#ifndef INCLUDE_MS_SCHED_SCHED_H_
#define INCLUDE_MS_SCHED_SCHED_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/common.h"
#include "plat/plat_atomic.h"
#include "plat/plat_thread.h"
#include "vm/errors.h"
#include "vm/vm.h"

#define MS_SCHED_DEFAULT_MAX 8   // 缺省 worker 封顶（任务书 §6：大核机器默认偏高）
#define MS_SCHED_MAX_WORKERS 64  // MS_SCHED_WORKERS 显式上限（workers 数组维度）
#define MS_RUNQ_CAP 256          // 本地 runq 容量（满则旧半队溢入全局 runq）

typedef enum MsGState { MS_G_DEAD = 0, MS_G_RUNNABLE, MS_G_RUNNING, MS_G_WAITING, MS_G_SLEEPING } MsGState;

typedef struct MsG MsG;
typedef void (*MsGFn)(MsG* g);  // C 入口（假 G；T029 go 入口同形）

// 换出态：运行中这些数据居 MsVM 同名字段（活寄存器），parked 时居此（所有权随之转移）
typedef struct MsGCtx {
  MsValue* stack;
  int32_t stackTop, stackCap;
  MsFrame* frames;
  int32_t frameCount, frameCap;
  struct MsObjUpvalue* openUpvalues;
  MsTryRecord* tryStack;
  int32_t tryCount, tryCap;
  int32_t safepointBudget;
} MsGCtx;

typedef struct MsM MsM;

struct MsG {
  MsGState state;
  MsGFn fn;     // 非 NULL = C 入口 G（不进入 VM）
  void* arg;
  MsGCtx ctx;   // RUNNING 期间全零（活寄存器在 MsVM）
  size_t stackMaxBytes;  // 栈字节预算（sched->stackMaxBytes 快照）
  int32_t id;
  MsM* owner;   // 最近运行的 worker（NULL = 未运行过）
  MsG* nextAll; // allG 链
};

// 本地 runq（owner 尾进头出 FIFO；窃取者持锁从头取半队）
typedef struct MsRunq {
  MsG** items;
  int32_t cap, head, tail;  // [head, tail)；head ≥ cap 时两者同步回绕，保持 [0, 2cap)
  PlatMutex lock;
} MsRunq;

struct MsM {
  struct MsSched* sched;
  int32_t idx;
  PlatThread* thread;  // worker 0 恒 NULL（主线程）
  MsRunq runq;
  MsG* current;        // 正在运行的 G（NULL = 空闲）
  void* nursery;       // 该 worker 的 nursery 身份句柄（T028 全部 = heap->youngA；分区见 spec §6）
  uint32_t rng;        // 窃取受害者随机起点（xorshift32）
};

typedef struct MsSched MsSched;
struct MsSched {
  MsVM* vm;
  int32_t workerCount;  // workers 数组长度（env / 缺省决定）
  int32_t started;      // msSchedStart 实际拉起数 + 1（0 = 未启动）
  MsM* workers;
  MsG* mainG;  // 主 G（msVmInit 创建；活于 VM）
  MsG* allG;   // 全部 G（GC root 枚举面；mu 保护）
  int32_t nextGId;
  PlatMutex mu;   // 保护 allG / 全局 runq / sleepingCount / stop / G 状态迁移
  PlatCond cond;  // 空闲 worker 休眠
  int32_t sleepingCount;
  bool stop;
  int32_t backgroundWaitMs;  // runtime.backgroundWaitMs（24 §4；缺省 0 = 主 G 结束即退出；模块归 T036）
  int32_t eventsPending;     // 死锁判定：定时器 / IO / 就绪 channel 待办计数（T028 恒 0）
  bool deadlock;             // msSchedMain 判定死锁退出（ms.c → 退出码 2）
  size_t stackMaxBytes;      // 新 G 的缺省栈预算（env 解析一次）
  PlatAtomic stealCount;
  MsG** globalRunq;  // 全局 runq（简单 FIFO，mu 保护）
  int32_t globalHead, globalTail, globalCap;
};
```

```c
// ---- sched.h（续）API ----
// 生命周期
int32_t msSchedDefaultWorkers(void);  // MS_SCHED_WORKERS（十进制 ≥1，上限 MS_SCHED_MAX_WORKERS）否则 min(platCpuCount, 8)
void msSchedInit(MsVM* vm);           // vm->heap 就绪后调用：workers / runq / 主 G；不拉线程
void msSchedFree(MsVM* vm);           // msGLeave 同步活寄存器后释放全部 G 与调度器（vm->sched / g 清零）
MsG* msGNew(MsSched* s, MsGFn fn, void* arg);  // RUNNABLE，入 allG；NULL = OOM
int32_t msGStackReserve(MsG* g, int32_t slots);  // stack.c：parked G 显式分配值栈；返回容量槽数，0 = 超预算/OOM
void msGSetState(MsSched* s, MsG* g, MsGState st);  // 24 §2 合法迁移（MS_ASSERT 守卫；同态幂等）
int32_t msSchedCountState(MsSched* s, MsGState st);
// 寄存器换入换出（spec §2）：enter 时若 vm->g != g 先 leave 当前 G；leave 把活寄存器写回 vm->g->ctx
void msGEnter(MsVM* vm, MsG* g);
void msGLeave(MsVM* vm);
// runq / 窃取（Task 3）
void msSchedRunqPush(MsM* m, MsG* g);  // owner 本地尾进（满则旧半队溢入全局 runq + 唤醒）
MsG* msSchedRunqPop(MsM* m);           // owner 本地头出
int32_t msSchedRunqLen(MsM* m);
void msSchedEnqueue(MsSched* s, MsG* g);  // 全局 runq 尾进 + 唤醒一个休眠 worker
MsG* msSchedGlobalPop(MsSched* s);
int32_t msSchedGlobalLen(MsSched* s);
int32_t msSchedSteal(MsM* m);            // 随机受害者偷半队入本地；返回偷得数（0 = 无）
// worker（Task 4）
void msWorkerRun(MsM* m, MsG* g);  // 执行一个 G 至结束（fn 直调 / 换入 runFrames 换出）；终态 DEAD
void msWorkerLoop(MsM* m);         // 取 G → 运行；无活 → park；直到 stop
void msSchedStart(MsSched* s);     // 拉起 worker 1..N-1（失败降级 + stderr 提示）
void msSchedStop(MsSched* s);      // stop + broadcast + join
void msSchedMain(MsVM* vm);        // 主线程入口：start → 主 G 直接运行 → 退出策略循环 → stop
MsG* msSchedFindWork(MsM* m);      // 本地 → 全局 → 窃取 → [netpoll 桩] → NULL
void msSchedPark(MsM* m);          // 条件变量休眠直至 stop 或有 RUNNABLE
// 判定 / 观测
bool msSchedHasRunnable(MsSched* s);
bool msSchedDeadlocked(MsSched* s);  // spec §3：无 RUNNABLE/RUNNING ∧ 全员 WAITING/SLEEPING ∧ eventsPending == 0
bool msSchedStopping(MsSched* s);
int32_t msSchedSleepingCount(MsSched* s);
int32_t msSchedStealCount(MsSched* s);
void msSchedSafePoint(MsVM* vm);   // CHECK_SAFEPOINT 统一入口（T028 空钩子；T029 抢占决策）
void msSchedMarkRoots(MsVM* vm);   // gcMarkRoots 尾接：parked G 的 ctx（Task 5）

#endif  // INCLUDE_MS_SCHED_SCHED_H_
```

- [x] **Step 1.6: `src/sched/sched.c`**（覆盖占位；本任务实装生命周期 / 状态 / 换入换出 / 观测，其余 Task 3-5 追加；分两次写入）

```c
// 调度器骨架实现（T028）：G/M 结构、生命周期、状态机、寄存器换入换出、runq/窃取、判定
#include "sched/sched.h"

#include <stdlib.h>
#include <string.h>

#include "sched/stack.h"

int32_t msSchedDefaultWorkers(void) {
  const char* env = getenv("MS_SCHED_WORKERS");
  if (env != NULL && env[0] != '\0') {
    char* end = NULL;
    long v = strtol(env, &end, 10);
    if (end != env && *end == '\0' && v >= 1) {
      return v > MS_SCHED_MAX_WORKERS ? MS_SCHED_MAX_WORKERS : (int32_t)v;
    }
  }
  const int32_t cpu = platCpuCount();
  return cpu < MS_SCHED_DEFAULT_MAX ? cpu : MS_SCHED_DEFAULT_MAX;
}

void msSchedInit(MsVM* vm) {
  MsSched* s = calloc(1, sizeof(MsSched));
  MS_ASSERT(s != NULL);
  vm->sched = s;
  s->vm = vm;
  s->workerCount = msSchedDefaultWorkers();
  s->stackMaxBytes = msStackMaxBytes();
  platMutexInit(&s->mu);
  platCondInit(&s->cond);
  platAtomicInit(&s->stealCount, 0);
  s->workers = calloc((size_t)s->workerCount, sizeof(MsM));
  MS_ASSERT(s->workers != NULL);
  for (int32_t i = 0; i < s->workerCount; i++) {
    MsM* m = &s->workers[i];
    m->sched = s;
    m->idx = i;
    runqInit(&m->runq, MS_RUNQ_CAP);
    m->nursery = vm->heap->youngA;  // T028：全部 worker 共享堆的 young 半空间对（spec §6）
    m->rng = 0x9E3779B9u ^ (uint32_t)i * 2654435761u;
  }
  s->mainG = msGNew(s, NULL, NULL);
  MS_ASSERT(s->mainG != NULL);
  s->mainG->state = MS_G_RUNNING;  // 自 init 活于 VM（活寄存器在 MsVM 字段；不入 runq）
  vm->g = s->mainG;
}

void msSchedFree(MsVM* vm) {
  MsSched* s = vm->sched;
  if (s == NULL) {
    return;
  }
  MS_ASSERT(s->started == 0 || s->stop);  // 线程须已 join（msSchedMain / msSchedStop 收口）
  msGLeave(vm);  // 活寄存器写回当前 G
  for (MsG* g = s->allG; g != NULL;) {
    MsG* next = g->nextAll;
    free(g->ctx.stack);
    free(g->ctx.frames);
    free(g->ctx.tryStack);
    free(g);
    g = next;
  }
  for (int32_t i = 0; i < s->workerCount; i++) {
    runqFree(&s->workers[i].runq);
  }
  free(s->workers);
  free(s->globalRunq);
  platCondDestroy(&s->cond);
  platMutexDestroy(&s->mu);
  free(s);
  vm->sched = NULL;
  vm->g = NULL;
}
```

`runqInit`/`runqFree` 在 Task 3 实装——本任务先放最小版本（ring 分配与释放），Task 3 在其后追加 push/pop:

```c
// sched.c 顶部（includes 之后）：runq 基座
static void runqInit(MsRunq* q, int32_t cap) {
  q->items = malloc(sizeof(MsG*) * (size_t)cap);
  MS_ASSERT(q->items != NULL);
  q->cap = cap;
  q->head = q->tail = 0;
  platMutexInit(&q->lock);
}

static void runqFree(MsRunq* q) {
  platMutexDestroy(&q->lock);
  free(q->items);
  q->items = NULL;
}
```

```c
// sched.c（续）G 生命周期 / 状态 / 换入换出 / 观测
MsG* msGNew(MsSched* s, MsGFn fn, void* arg) {
  MsG* g = calloc(1, sizeof(MsG));
  if (g == NULL) {
    return NULL;
  }
  g->state = MS_G_RUNNABLE;
  g->fn = fn;
  g->arg = arg;
  g->stackMaxBytes = s->stackMaxBytes;
  platMutexLock(&s->mu);
  g->id = s->nextGId++;
  g->nextAll = s->allG;
  s->allG = g;
  platMutexUnlock(&s->mu);
  return g;
}

void msGSetState(MsSched* s, MsG* g, MsGState st) {
  // 24 §2：DEAD 终态；RUNNABLE → RUNNING；RUNNING → yield/return/await/sleep；WAITING/SLEEPING → 事件就绪 / 取消 / 再等
  static const bool legal[5][5] = {  // [from][to]，序同 MsGState
      {true, false, false, false, false},  // DEAD
      {true, true, true, false, false},    // RUNNABLE
      {true, true, true, true, true},      // RUNNING
      {true, true, false, true, true},     // WAITING
      {true, true, false, true, true},     // SLEEPING
  };
  MS_ASSERT(legal[g->state][st]);
  platMutexLock(&s->mu);
  g->state = st;
  platMutexUnlock(&s->mu);
}

int32_t msSchedCountState(MsSched* s, MsGState st) {
  int32_t n = 0;
  platMutexLock(&s->mu);
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    n += g->state == st ? 1 : 0;
  }
  platMutexUnlock(&s->mu);
  return n;
}

void msGEnter(MsVM* vm, MsG* g) {
  MS_ASSERT(g != NULL);
  if (vm->g == g) {
    return;
  }
  msGLeave(vm);
  MsGCtx* c = &g->ctx;
  vm->stack = c->stack;
  vm->stackTop = c->stackTop;
  vm->stackCap = c->stackCap;
  vm->frames = c->frames;
  vm->frameCount = c->frameCount;
  vm->frameCap = c->frameCap;
  vm->openUpvalues = c->openUpvalues;
  vm->tryStack = c->tryStack;
  vm->tryCount = c->tryCount;
  vm->tryCap = c->tryCap;
  vm->safepointBudget = c->safepointBudget;
  memset(c, 0, sizeof(*c));  // 所有权移出：RUNNING 期间 ctx 全零（不变式）
  vm->g = g;
}

void msGLeave(MsVM* vm) {
  MsG* g = vm->g;
  if (g == NULL) {
    return;
  }
  MsGCtx* c = &g->ctx;
  c->stack = vm->stack;
  c->stackTop = vm->stackTop;
  c->stackCap = vm->stackCap;
  c->frames = vm->frames;
  c->frameCount = vm->frameCount;
  c->frameCap = vm->frameCap;
  c->openUpvalues = vm->openUpvalues;
  c->tryStack = vm->tryStack;
  c->tryCount = vm->tryCount;
  c->tryCap = vm->tryCap;
  c->safepointBudget = vm->safepointBudget;
  vm->stack = NULL;
  vm->stackTop = vm->stackCap = 0;
  vm->frames = NULL;
  vm->frameCount = vm->frameCap = 0;
  vm->openUpvalues = NULL;
  vm->tryStack = NULL;
  vm->tryCount = vm->tryCap = 0;
  vm->safepointBudget = 0;
  vm->g = NULL;
}

bool msSchedStopping(MsSched* s) {
  platMutexLock(&s->mu);
  const bool stop = s->stop;
  platMutexUnlock(&s->mu);
  return stop;
}

int32_t msSchedSleepingCount(MsSched* s) {
  platMutexLock(&s->mu);
  const int32_t n = s->sleepingCount;
  platMutexUnlock(&s->mu);
  return n;
}

int32_t msSchedStealCount(MsSched* s) {
  return (int32_t)platAtomicLoad(&s->stealCount, memory_order_relaxed);
}
```

- [x] **Step 1.7: VM 接线**

`src/vm/vm.h`：`:18`（`typedef struct MsTryRecord MsTryRecord;`）之后追加两行前向声明；`MsVM` 的 `int32_t safepointBudget;`（`:96`）之后追加两字段:

```c
typedef struct MsSched MsSched;  // 调度器（sched/sched.h，T028；按指针避免头环）
typedef struct MsG MsG;          // G 执行上下文（sched/sched.h，T028；按指针避免头环）
```

```c
  MsSched* sched;  // T028：调度器（workers/runq/allG；msVmInit 创建、msVmFree 销毁）
  MsG* g;          // T028：当前 G——活寄存器即本结构 stack/frames/tryStack 等字段（msVmInit 后恒非空 = 主 G）
```

`src/vm/vm.c`：`#include "plat/plat_math.h"`（`:26`）之后追加 `#include "sched/sched.h"` 与 `#include "sched/stack.h"`；
`msVmInit` 的 `#ifdef MS_VM_STATS`（`:135`）之前追加 `msSchedInit(vm);  // T028：调度器 + 主 G（须在 heap/intern/错误槽初始化之后）`；
`msVmFree` 的三行 `free(vm->stack); free(vm->frames); free(vm->tryStack);`（`:194-196`）替换为:

```c
  msSchedFree(vm);  // T028：活寄存器写回主 G 后释放全部 G 的缓冲（值栈/帧/try 栈）与调度器
```

- [x] **Step 1.8: 构建并验证**

Run: `cmake --preset debug; cmake --build build; ctest --test-dir build -R "^sched$" --output-on-failure`
Expected: PASS（5 用例：gLifecycle / gEnterLeave / workerCountEnv / nurseryShared / stackMaxEnv）

Run: `ctest --test-dir build --output-on-failure`
Expected: 202/202（基线 201 + sched；既有测试经 `msVmInit/msVmFree` 钩子零行为变化）

- [x] **Step 1.9: Commit**

```bash
git add src/sched src/plat/plat_thread.h src/plat/plat_thread.c src/vm/vm.h src/vm/vm.c CMakeLists.txt tests/CMakeLists.txt tests/unit/test_sched.c
git commit -m "✨ feat(sched): add G/M scheduler skeleton with register swap and stack budget env"
```

---

## Task 2: 可增长栈——字节预算、×2 迁移、可捕获 StackOverflowError、原生调用点余量

**Files:**
- Modify: `src/sched/stack.h/.c`（增长逻辑）、`src/vm/vm.c`（`msVmPush` 重写、`:34` 宏删除、`:647` 帧压入、6 处原生调用点中的 5 处）、`src/vm/call.h/.c`（帧上限 → `msGFramePush`）、`src/vm/generator.c:93`、`src/vm/value.c:1180`、`src/module/module.c:461`、`tests/unit/run_src_drive.h`（`runSrcStackCap`）、`tests/unit/test_func_call.c:150`、`tests/unit/test_sched.c`
- Create: `tests/fixtures/sched/deep_recursion.{ms,out}`、`tests/fixtures/sched/stack_overflow.{ms,out,env}`

**设计要点（spec §4 + 实现期补充）**: `msVmRaiseFromSlot` 自身要压栈（inst/msg root），而溢出时栈恰好是满的——故超预算时**仍 realloc 到 `stackTop + need + 64` 槽**（应急余量）再 raise；
首个溢出返回 false（调用方 unwind → catch），已在错误中的压栈（raise 路径）放行。64 槽同一常量兼作原生调用点余量（`args` 别名栈）。

- [x] **Step 2.1: 写失败测试 + fixtures**

`tests/unit/run_src_drive.h`: `runSrcCommon` 增第三参 `int32_t* stackCapOut`（NULL = 不关心），`msVmRun` 后、`msVmFree` 前回传 `vm.stackCap`；既有包装补 NULL:

```c
static inline RunResult runSrcCommon(const char* src, const char* heapCap, int32_t* stackCapOut) {
  // ... 函数体不动，仅两处：末尾 msVmRun 后
      msVmRun(&vm, &c);
      if (stackCapOut != NULL) {
        *stackCapOut = vm.stackCap;  // T028：证明确已增长（runSrc 系包装均传 NULL）
      }
      r.hasError = vm.hasError;
  // ...
}
static inline RunResult runSrc(const char* src) { return runSrcCommon(src, NULL, NULL); }
static inline RunResult runSrcHeapCap(const char* src, const char* cap) { return runSrcCommon(src, cap, NULL); }
// T028：额外回传 run 后值栈容量（槽数）
static inline RunResult runSrcStackCap(const char* src, int32_t* stackCapOut) { return runSrcCommon(src, NULL, stackCapOut); }
// runSrcGcStress 内的 runSrcCommon(buf, "131072") → runSrcCommon(buf, "131072", NULL)
```

`tests/unit/test_func_call.c:150-156` `callFrameLimit` 改为注入小预算（缺省 1GB 下无穷递归须填满预算才溢出，且 trace 逐帧建串不可接受）:

```c
TEST(callFrameLimit) {  // 无穷递归 → 栈预算 StackOverflowError（T028：注入 64KB 预算——缺省 1GB 需填满方溢出）
#if defined(_MSC_VER)
  _putenv("MS_STACK_MAX=65536");
#else
  setenv("MS_STACK_MAX", "65536", 1);
#endif
  RunResult r = runSrc("func f() { return f() }\nf()");
#if defined(_MSC_VER)
  _putenv("MS_STACK_MAX=");
#else
  unsetenv("MS_STACK_MAX");
#endif
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "StackOverflowError") != NULL);
  free(r.out);
}
```

`tests/unit/test_sched.c` 追加三个用例（置于 `stackMaxEnv` 之后）并把用例表改为
`gLifecycle, gEnterLeave, workerCountEnv, nurseryShared, stackMaxEnv, stackMigration, stackLimitCatchable, stackReserveParked`:

```c
TEST(stackMigration) {  // 深递归 + 开放 upvalue 跨多次 ×2 迁移后仍有效；容量证明确已增长
  int32_t cap = 0;
  RunResult r = runSrcStackCap(
      "func deep(n) {\n"
      "    if n == 0 { return 0 }\n"
      "    return 1 + deep(n - 1)\n"
      "}\n"
      "func outer() {\n"
      "    var x = 7\n"
      "    var get = func() { return x }\n"  // x 开放捕获：location 指栈槽
      "    var d = deep(3000)\n"              // 多次扩容 → 重定基
      "    print(get() + d)\n"
      "}\n"
      "outer()\n",
      &cap);
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT(ctx, strstr(r.out, "3007") != NULL);
  EXPECT(ctx, (size_t)cap * sizeof(MsValue) > MS_STACK_START_BYTES);
  free(r.out);
}
```

```c
TEST(stackLimitCatchable) {  // 注入 64KB 预算 → 深递归溢出 → 真实异常可 catch，之后续跑
  setEnv("MS_STACK_MAX", "65536");
  RunResult r = runSrc(
      "func deep(n) {\n"
      "    if n == 0 { return 0 }\n"
      "    return 1 + deep(n - 1)\n"
      "}\n"
      "try { deep(100000) } catch e { print(\"caught: \" + e.str()) }\n"
      "print(\"after\")\n");
  setEnv("MS_STACK_MAX", "");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT(ctx, strstr(r.out, "caught: StackOverflowError: goroutine stack exceeds 65536 bytes") != NULL);
  EXPECT(ctx, strstr(r.out, "after") != NULL);
  free(r.out);
}

TEST(stackReserveParked) {  // parked G 显式分配值栈：8KB 起步、按需倍增、预算外 0
  setEnv("MS_STACK_MAX", "16384");  // 两块初始缓冲恰为预算
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_STACK_MAX", "");
  MsG* g = msGNew(vm.sched, NULL, NULL);
  int32_t cap = msGStackReserve(g, 4);
  EXPECT(ctx, cap >= 4 && g->ctx.stack != NULL && g->ctx.stackCap == cap);
  int32_t cap2 = msGStackReserve(g, 600);  // 600 × 16B = 9.6KB > 8KB → 倍增到 1024 槽
  EXPECT_EQ(ctx, 1024, cap2);
  EXPECT(ctx, g->ctx.stackTop == 0);  // 仅分配，不改栈顶
  EXPECT_EQ(ctx, 0, msGStackReserve(g, 1100));  // 1100 槽 ×16B = 17.6KB > 16KB 预算 → 0
  msVmFree(&vm);
}
```

fixtures（`tests/fixtures/sched/`，UTF-8/LF）:

```ms
// deep_recursion.ms —— 8KB 起步多次倍增（24 §3）；缺省 1GB 预算
func depth(n) {
    if n == 0 { return 0 }
    return 1 + depth(n - 1)
}
print(depth(100000))
```

`deep_recursion.out`: `100000`（一行）

```ms
// stack_overflow.ms —— 预算注入（见 .env）：超限 raise 真实异常，可 catch
func depth(n) {
    if n == 0 { return 0 }
    return 1 + depth(n - 1)
}
try {
    depth(100000)
    print("no overflow")
} catch e {
    print("caught: " + e.str())
}
print("done")
```

`stack_overflow.env`: `MS_STACK_MAX=65536`（一行）；`stack_overflow.out`:

```
caught: StackOverflowError: goroutine stack exceeds 65536 bytes
done
```

- [x] **Step 2.2: 构建并确认失败**

Run: `cmake --build build; ctest --test-dir build -R "sched|func_call" --output-on-failure`
Expected: `stackMigration`/`stackLimitCatchable`/`stackReserveParked` FAIL（`deep(3000)` 触发 `frame limit exceeded (2048)`、溢出不可 catch、`msGStackReserve` 链接失败→ 整体为链接红）；
`fixture_sched_*` 新增 2 项 FAIL（frame limit）。

- [x] **Step 2.3: `stack.h` 补齐声明、`stack.c` 实装**

`src/sched/stack.h` 在 `msStackMaxBytes` 声明之前追加常量，之后追加三个声明:

```c
#define MS_STACK_HEADROOM_SLOTS 64  // 栈顶之上预留槽：原生调用点（args 别名栈）/ 溢出 raise 路径压栈

// 值栈容量保证（当前 G 预算内，×2 复制迁移 + 开放 upvalue 重定基）；false = StackOverflowError 已 raise
bool msGStackEnsure(MsVM* vm, int32_t needSlots);
// 帧数组 +1（同一字节预算）；语义同上
bool msGFramePush(MsVM* vm, MsFrame frame);
// parked G 显式分配值栈（假 G 持 GC root 槽 / 单测）：返回容量槽数，0 = 超预算或 OOM（不 raise）
int32_t msGStackReserve(MsG* g, int32_t slots);
```

（`vm.h` 已含 `MsG` 前向声明；`bool` 经 `vm.h` 的 `<stdbool.h>`。）

```c
// src/sched/stack.c —— 完整实装（覆盖 Task 1 版本）
#include "sched/stack.h"

#include <stdio.h>
#include <stdlib.h>

#include "obj/obj_func.h"
#include "sched/sched.h"
#include "vm/errors.h"

size_t msStackMaxBytes(void) {
  const char* env = getenv("MS_STACK_MAX");
  if (env != NULL && env[0] != '\0') {
    char* end = NULL;
    unsigned long long v = strtoull(env, &end, 10);
    if (end != env && *end == '\0' && env[0] != '-' && v >= 2 * MS_STACK_START_BYTES) {
      return (size_t)v;
    }
  }
  return MS_STACK_MAX_BYTES;
}

// 同 call.c callErr 模式：errMsg 先行 → msVmRaiseFromSlot 物化真实异常（try/catch 可捕获）
static void stackOverflow(MsVM* vm) {
  snprintf(vm->errMsg, sizeof(vm->errMsg), "StackOverflowError: goroutine stack exceeds %zu bytes",
           vm->g->stackMaxBytes);
  msVmRaiseFromSlot(vm, -1);
}

// 开放 upvalue 槽位下标快照（复制迁移前记录——跨缓冲指针相减为 UB，T018 注记）
typedef struct UpvIdx {
  int32_t* idx;
} UpvIdx;

static UpvIdx upvIndex(MsObjUpvalue* head, const MsValue* stack) {
  int32_t n = 0;
  for (MsObjUpvalue* u = head; u != NULL; u = u->next) {
    n++;
  }
  UpvIdx r = {malloc(sizeof(int32_t) * (size_t)(n > 0 ? n : 1))};
  MS_ASSERT(r.idx != NULL);
  int32_t i = 0;
  for (MsObjUpvalue* u = head; u != NULL; u = u->next) {
    r.idx[i++] = (int32_t)(u->location - stack);
  }
  return r;
}

static void upvRebase(MsObjUpvalue* head, UpvIdx ix, MsValue* stack) {
  int32_t i = 0;
  for (MsObjUpvalue* u = head; u != NULL; u = u->next) {
    u->location = stack + ix.idx[i++];
  }
  free(ix.idx);
}

// 活跃值栈复制迁移：realloc ×2 后重定基。帧 base / try 记录 / ip 皆为下标或 chunk 偏移——
// 栈内唯一内指针即 upvalue location（spec §1 裁决 3，不建 frame map）
static void stackRealloc(MsVM* vm, int32_t newCap) {
  UpvIdx ix = upvIndex(vm->openUpvalues, vm->stack);
  vm->stack = realloc(vm->stack, sizeof(MsValue) * (size_t)newCap);
  MS_ASSERT(vm->stack != NULL);  // Release 下 OOM 为设计上致命（同 MS_ARRAY_PUSH）
  vm->stackCap = newCap;
  upvRebase(vm->openUpvalues, ix, vm->stack);
}

static size_t ctxBytes(const MsVM* vm, int32_t stackCap, int32_t frameCap) {
  return (size_t)stackCap * sizeof(MsValue) + (size_t)frameCap * sizeof(MsFrame);
}

bool msGStackEnsure(MsVM* vm, int32_t needSlots) {
  MS_ASSERT(vm->g != NULL);
  if (vm->stackTop + needSlots <= vm->stackCap) {
    return true;
  }
  int32_t newCap = vm->stackCap == 0 ? (int32_t)(MS_STACK_START_BYTES / sizeof(MsValue)) : vm->stackCap * 2;
  if (newCap < vm->stackTop + needSlots) {
    newCap = vm->stackTop + needSlots;
  }
  if (ctxBytes(vm, newCap, vm->frameCap) <= vm->g->stackMaxBytes) {
    stackRealloc(vm, newCap);
    return true;
  }
  // 超预算：应急扩至栈顶 + headroom（raise 路径自身要压栈：inst/msg root）→ 首个溢出 raise 后返回 false；
  // 已有错误在身（raise 路径压栈触顶）则放行
  const bool erroring = vm->hasError;
  stackRealloc(vm, vm->stackTop + needSlots + MS_STACK_HEADROOM_SLOTS);
  if (!erroring) {
    stackOverflow(vm);
  }
  return erroring;
}

bool msGFramePush(MsVM* vm, MsFrame frame) {
  MS_ASSERT(vm->g != NULL);
  if (vm->frameCount >= vm->frameCap) {
    int32_t newCap = vm->frameCap == 0 ? (int32_t)(MS_STACK_START_BYTES / sizeof(MsFrame)) : vm->frameCap * 2;
    if (ctxBytes(vm, vm->stackCap, newCap) > vm->g->stackMaxBytes) {
      stackOverflow(vm);  // raise 路径不压帧；值栈侧由 msGStackEnsure 应急余量保障
      return false;
    }
    vm->frames = realloc(vm->frames, sizeof(MsFrame) * (size_t)newCap);
    MS_ASSERT(vm->frames != NULL);
    vm->frameCap = newCap;
  }
  vm->frames[vm->frameCount++] = frame;
  return true;
}

int32_t msGStackReserve(MsG* g, int32_t slots) {
  int32_t cap = (int32_t)(MS_STACK_START_BYTES / sizeof(MsValue));
  while (cap < slots) {
    cap *= 2;
  }
  if ((size_t)cap * sizeof(MsValue) > g->stackMaxBytes) {
    return 0;
  }
  if (g->ctx.stackCap >= cap) {
    return g->ctx.stackCap;
  }
  UpvIdx ix = upvIndex(g->ctx.openUpvalues, g->ctx.stack);
  MsValue* p = realloc(g->ctx.stack, sizeof(MsValue) * (size_t)cap);
  if (p == NULL) {
    free(ix.idx);
    return 0;
  }
  g->ctx.stack = p;
  g->ctx.stackCap = cap;
  upvRebase(g->ctx.openUpvalues, ix, g->ctx.stack);
  return cap;
}
```

- [x] **Step 2.4: VM 接线——`msVmPush` 重写、帧上限 → 预算**

`src/vm/vm.c`:
- 删除 `:34` `#define MS_STACK_MAX ...` 整行。
- `msVmPush`（`:203-233`）整体替换为:

```c
bool msVmPush(MsVM* vm, MsValue v) {
  if (!msGStackEnsure(vm, 1)) {  // T028：字节预算 + ×2 迁移（开放 upvalue 重定基在 stack.c）；超限 raise
    return false;  // StackOverflowError 已 raise（调用方按错误槽处理）
  }
  vm->stack[vm->stackTop++] = v;
  return true;
}
```

- `msVmRun` 的 `MS_ARRAY_PUSH(vm->frames, vm->frameCount, vm->frameCap, initFrame);`（`:647`）替换为:

```c
  if (!msGFramePush(vm, initFrame)) {
    return;  // StackOverflowError 已 raise；栈由 unwind 废弃
  }
```

`src/vm/call.h`: 删除 `#define MS_VM_MAX_FRAMES 2048`，`:7` 注释改为
`// C 层重入上限（T018；Debug MSVC 实测 ~18KB/层、1MB 原生栈约 56 层溢出，留余量）；帧深上限自 T028 改为 G 栈字节预算（sched/stack.h）`。
`src/vm/call.c`: 追加 `#include "sched/stack.h"`；删除 `:29-32` 的 `if (vm->frameCount >= MS_VM_MAX_FRAMES) {...}` 四行；
`:85` `MS_ARRAY_PUSH(vm->frames, vm->frameCount, vm->frameCap, frame); return true;` 改为 `return msGFramePush(vm, frame);`。
`src/vm/generator.c`: 追加 `#include "sched/stack.h"`；`:93` 改为 `if (!msGFramePush(vm, frame)) { return false; }`（`co->defers` 交接在其后，失败即不交接）。
`src/module/module.c`: 追加 `#include "sched/stack.h"`；`:461` 改为 `if (!msGFramePush(vm, initFrame)) { return false; }`。

- [x] **Step 2.5: 原生调用点余量（6 处，`args` 别名值栈）**

统一的守卫块（dispatch 循环内 5 处）:

```c
          if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {  // T028：原生内压栈余量（args 别名栈，扩容即悬垂）
            UNWIND_OR_EXIT();
            NEXT();
          }
```

- `vm.c:1974`（bound native 方法）: 在 `vm->stack[vm->stackTop - argc - 1] = recv;` 之后、`MsValue r = fn(vm, argc + 1, ...)` 之前插入守卫块。
- `vm.c:2024`（OP_CALL native）: 在 `if (callee.kind == MS_VAL_NATIVE) {` 的注释之前插入守卫块，并紧随其后加一行
  `args = &vm->stack[vm->stackTop - argc];  // ensure 可扩容搬移：args 重取`（`args` 定义于 `:1835`）。
- `vm.c:2198`、`:2330`、`:2384`（OP_CALL_METHOD 三分支）: 各在 `vm->stack[vm->stackTop - argc - 1] = mval;` 之后、`MsValue r = mval.as.native(...)` 之前插入守卫块。
- `value.c:1180`（`msVmCallNative`）: 追加 `#include "sched/stack.h"`；在 `MsValue r = f->as.native(...)` 之前插入:

```c
  if (!msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)) {
    return false;  // StackOverflowError 已 raise（错误路径不恢复 stackTop：整场 run 经 unwind 废弃）
  }
```

- [x] **Step 2.6: 构建并验证**

Run: `cmake --build build; ctest --test-dir build -R "sched|func_call" --output-on-failure`
Expected: PASS（sched 8 用例；func_call `callFrameLimit` 经注入预算 PASS）

Run: `ctest --test-dir build --output-on-failure`
Expected: 203/203（含 `fixture_sched_deep_recursion`、`fixture_sched_stack_overflow`）

- [x] **Step 2.7: Commit**

```bash
git add src/sched/stack.h src/sched/stack.c src/vm/vm.c src/vm/call.h src/vm/call.c src/vm/generator.c src/vm/value.c src/module/module.c tests/unit/run_src_drive.h tests/unit/test_func_call.c tests/unit/test_sched.c tests/fixtures/sched
git commit -m "✨ feat(sched): growable goroutine stack with byte budget and catchable StackOverflowError"
```

---

## Task 3: runq、全局队列、窃取、执行一个 G

**Files:**
- Create: `src/sched/worker.c`（本任务仅 `msWorkerRun`）
- Modify: `src/sched/sched.c`（runq push/pop/len、全局 runq、`msSchedEnqueue`、`msSchedSteal`）、`CMakeLists.txt`（`worker.c` 入库）、`tests/unit/test_sched.c`

- [x] **Step 3.1: 写失败测试**（`test_sched.c` 追加四用例；用例表末尾追加 `runqFifo, stealHalf, globalFifo, runqSpill`）

```c
TEST(runqFifo) {  // 投 3 假 G → 执行序 = 入队序；执行后 DEAD、owner = 运行它的 worker
  MsVM vm;
  msVmInit(&vm);
  MsM* m0 = &vm.sched->workers[0];
  FakeLog log;
  fakeLogInit(&log);
  MsG* gs[3];
  for (int i = 0; i < 3; i++) {
    gs[i] = newFake(&vm, &log);
    msSchedRunqPush(m0, gs[i]);
  }
  EXPECT_EQ(ctx, 3, msSchedRunqLen(m0));
  for (int i = 0; i < 3; i++) {
    msWorkerRun(m0, msSchedRunqPop(m0));
  }
  EXPECT_EQ(ctx, 0, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 3, ran(&log));
  for (int i = 0; i < 3; i++) {
    EXPECT(ctx, log.order[i] == gs[i]->id);
    EXPECT_EQ(ctx, MS_G_DEAD, gs[i]->state);
    EXPECT(ctx, gs[i]->owner == m0);
  }
  msVmFree(&vm);
}

TEST(stealHalf) {  // 两 worker 不起线程：m0 投 4 → m1 偷得 2；余 2 再偷得 1；全空偷 0
  setEnv("MS_SCHED_WORKERS", "2");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  MsM* m0 = &s->workers[0];
  MsM* m1 = &s->workers[1];
  FakeLog log;
  fakeLogInit(&log);
  for (int i = 0; i < 4; i++) {
    msSchedRunqPush(m0, newFake(&vm, &log));
  }
  EXPECT_EQ(ctx, 2, msSchedSteal(m1));
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 2, msSchedRunqLen(m1));
  EXPECT_EQ(ctx, 1, msSchedSteal(m1));  // len 2 → 偷 1（≥1）
  EXPECT_EQ(ctx, 1, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, 2, msSchedStealCount(s));
  msSchedRunqPop(m0);
  EXPECT_EQ(ctx, 0, msSchedSteal(m1));  // 全空
  EXPECT_EQ(ctx, 2, msSchedStealCount(s));
  EXPECT_EQ(ctx, 3, msSchedRunqLen(m1));
  for (int i = 0; i < 3; i++) {
    msWorkerRun(m1, msSchedRunqPop(m1));
  }
  EXPECT_EQ(ctx, 3, ran(&log));
  msVmFree(&vm);
}

TEST(globalFifo) {  // 全局 runq FIFO；无线程时唤醒为空操作
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  FakeLog log;
  fakeLogInit(&log);
  MsG* gs[3];
  for (int i = 0; i < 3; i++) {
    gs[i] = newFake(&vm, &log);
    msSchedEnqueue(s, gs[i]);
  }
  EXPECT_EQ(ctx, 3, msSchedGlobalLen(s));
  for (int i = 0; i < 3; i++) {
    EXPECT(ctx, msSchedGlobalPop(s) == gs[i]);
  }
  EXPECT_EQ(ctx, 0, msSchedGlobalLen(s));
  EXPECT(ctx, msSchedGlobalPop(s) == NULL);
  msVmFree(&vm);
}

TEST(runqSpill) {  // 本地 runq 满（256）再投 1 → 旧半队 128 溢入全局
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  MsM* m0 = &s->workers[0];
  FakeLog log;
  fakeLogInit(&log);
  for (int i = 0; i < MS_RUNQ_CAP + 1; i++) {
    msSchedRunqPush(m0, newFake(&vm, &log));
  }
  EXPECT_EQ(ctx, MS_RUNQ_CAP / 2 + 1, msSchedRunqLen(m0));
  EXPECT_EQ(ctx, MS_RUNQ_CAP / 2, msSchedGlobalLen(s));
  msVmFree(&vm);
}
```

- [x] **Step 3.2: 构建并确认失败**

Run: `cmake --build build`
Expected: 链接失败——`msSchedRunqPush/msSchedRunqPop/msSchedRunqLen/msSchedSteal/msSchedStealCount(已存在)/msSchedEnqueue/msSchedGlobalPop/msSchedGlobalLen/msWorkerRun` 未解析。

- [x] **Step 3.3: sched.c 实装 runq / 全局队列 / 窃取**（在 `runqFree` 之后追加 runq 操作；文件末尾追加全局队列与窃取）

```c
// ---- 本地 runq（owner 尾进头出 FIFO；窃取者持锁从头取半队）----
static int32_t runqLen(const MsRunq* q) { return q->tail - q->head; }

static bool runqPushLocked(MsRunq* q, MsG* g) {
  if (runqLen(q) >= q->cap) {
    return false;
  }
  q->items[q->tail % q->cap] = g;
  q->tail++;
  return true;
}

static MsG* runqPopLocked(MsRunq* q) {
  if (runqLen(q) == 0) {
    return NULL;
  }
  MsG* g = q->items[q->head % q->cap];
  q->head++;
  if (q->head >= q->cap) {  // 同步回绕：head/tail 保持 [0, 2cap)，int32 永不溢出
    q->head -= q->cap;
    q->tail -= q->cap;
  }
  return g;
}

void msSchedRunqPush(MsM* m, MsG* g) {
  MsSched* s = m->sched;
  platMutexLock(&m->runq.lock);
  if (runqPushLocked(&m->runq, g)) {
    platMutexUnlock(&m->runq.lock);
    return;
  }
  MsG* spill[MS_RUNQ_CAP / 2];  // 满：旧半队（头侧）溢入全局 runq，再尾进新 G
  int32_t n = 0;
  for (; n < MS_RUNQ_CAP / 2; n++) {
    spill[n] = runqPopLocked(&m->runq);
  }
  (void)runqPushLocked(&m->runq, g);
  platMutexUnlock(&m->runq.lock);
  platMutexLock(&s->mu);
  for (int32_t i = 0; i < n; i++) {
    globalPushLocked(s, spill[i]);
  }
  if (s->sleepingCount > 0) {
    platCondSignal(&s->cond);
  }
  platMutexUnlock(&s->mu);
}

MsG* msSchedRunqPop(MsM* m) {
  platMutexLock(&m->runq.lock);
  MsG* g = runqPopLocked(&m->runq);
  platMutexUnlock(&m->runq.lock);
  return g;
}

int32_t msSchedRunqLen(MsM* m) {
  platMutexLock(&m->runq.lock);
  const int32_t n = runqLen(&m->runq);
  platMutexUnlock(&m->runq.lock);
  return n;
}

// ---- 全局 runq（简单 FIFO；mu 保护）----
static void globalPushLocked(MsSched* s, MsG* g) {
  if (s->globalTail == s->globalCap) {
    if (s->globalHead > 0) {  // 先压缩
      memmove(s->globalRunq, s->globalRunq + s->globalHead, sizeof(MsG*) * (size_t)(s->globalTail - s->globalHead));
      s->globalTail -= s->globalHead;
      s->globalHead = 0;
    } else {
      const int32_t newCap = s->globalCap == 0 ? 64 : s->globalCap * 2;
      MsG** p = realloc(s->globalRunq, sizeof(MsG*) * (size_t)newCap);
      MS_ASSERT(p != NULL);
      s->globalRunq = p;
      s->globalCap = newCap;
    }
  }
  s->globalRunq[s->globalTail++] = g;
}

void msSchedEnqueue(MsSched* s, MsG* g) {
  platMutexLock(&s->mu);
  globalPushLocked(s, g);
  if (s->sleepingCount > 0) {
    platCondSignal(&s->cond);
  }
  platMutexUnlock(&s->mu);
}

MsG* msSchedGlobalPop(MsSched* s) {
  platMutexLock(&s->mu);
  MsG* g = NULL;
  if (s->globalHead < s->globalTail) {
    g = s->globalRunq[s->globalHead++];
    if (s->globalHead == s->globalTail) {
      s->globalHead = s->globalTail = 0;
    }
  }
  platMutexUnlock(&s->mu);
  return g;
}

int32_t msSchedGlobalLen(MsSched* s) {
  platMutexLock(&s->mu);
  const int32_t n = s->globalTail - s->globalHead;
  platMutexUnlock(&s->mu);
  return n;
}

// ---- 窃取：随机起点轮询其他 M，首个非空受害者取 len/2（≥1）；返回偷得数 ----
static int32_t stealHalf(MsM* v, MsM* t) {
  MsG* got[MS_RUNQ_CAP / 2];
  platMutexLock(&v->runq.lock);
  const int32_t len = runqLen(&v->runq);
  const int32_t n = len > 1 ? len / 2 : len;
  for (int32_t i = 0; i < n; i++) {
    got[i] = runqPopLocked(&v->runq);
  }
  platMutexUnlock(&v->runq.lock);
  if (n == 0) {
    return 0;
  }
  platMutexLock(&t->runq.lock);
  int32_t pushed = 0;
  for (; pushed < n; pushed++) {
    if (!runqPushLocked(&t->runq, got[pushed])) {
      break;
    }
  }
  platMutexUnlock(&t->runq.lock);
  if (pushed < n) {  // thief 本地非空且已满：余量入全局
    platMutexLock(&t->sched->mu);
    for (int32_t i = pushed; i < n; i++) {
      globalPushLocked(t->sched, got[i]);
    }
    platMutexUnlock(&t->sched->mu);
  }
  return n;
}

int32_t msSchedSteal(MsM* m) {
  MsSched* s = m->sched;
  const int32_t n = s->workerCount;
  if (n <= 1) {
    return 0;
  }
  m->rng ^= m->rng << 13;  // xorshift32
  m->rng ^= m->rng >> 17;
  m->rng ^= m->rng << 5;
  const int32_t start = (int32_t)(m->rng % (uint32_t)n);
  int32_t total = 0;
  for (int32_t i = 0; i < n && total == 0; i++) {
    MsM* v = &s->workers[(start + i) % n];
    if (v != m) {
      total = stealHalf(v, m);
    }
  }
  if (total > 0) {
    platAtomicAdd(&s->stealCount, 1, memory_order_relaxed);
  }
  return total;
}
```

（`globalPushLocked` 须位于 `msSchedRunqPush` 之前——放在 runq 基座之后、`msSchedRunqPush` 之前。）

- [x] **Step 3.4: `src/sched/worker.c`——执行一个 G**

```c
// worker 循环（T028）：执行 G / 取 G / park / 线程池启停 / 主线程入口（spec §3）
#include "sched/sched.h"

#include <stdio.h>

#include "vm/call.h"

// 执行一个 G 至结束：C 入口直调；字节码 G 换入 → msVmRunFrames → 换出。T028 无 yield → 终态恒 DEAD
//（T029：RUNNABLE 让出时改为重入队）。主 G 自 init 活于 VM：不换入换出（宿主 run 后仍用 VM 栈）
void msWorkerRun(MsM* m, MsG* g) {
  MsVM* vm = m->sched->vm;
  msGSetState(m->sched, g, MS_G_RUNNING);
  m->current = g;
  g->owner = m;
  if (g->fn != NULL) {
    g->fn(g);
  } else {
    const bool live = vm->g == g;
    if (!live) {
      msGEnter(vm, g);
    }
    msVmRunFrames(vm);
    if (!live) {
      msGLeave(vm);
    }
  }
  m->current = NULL;
  msGSetState(m->sched, g, MS_G_DEAD);
}
```

`CMakeLists.txt`: `target_sources(ms_sched PRIVATE src/sched/stack.c)` 改为 `target_sources(ms_sched PRIVATE src/sched/stack.c src/sched/worker.c)`，
Run: `cmake --preset debug`

- [x] **Step 3.5: 构建并验证**

Run: `cmake --build build; ctest --test-dir build -R "^sched$" --output-on-failure`
Expected: PASS（12 用例）

Run: `ctest --test-dir build --output-on-failure`
Expected: 203/203

- [x] **Step 3.6: Commit**

```bash
git add src/sched/sched.c src/sched/worker.c CMakeLists.txt tests/unit/test_sched.c
git commit -m "✨ feat(sched): local runq with FIFO, global queue and half-queue work stealing"
```

---

## Task 4: worker 线程池、主循环接线、CHECK_SAFEPOINT 入口

**Files:**
- Modify: `src/sched/sched.c`（`msSchedPark`、`msSchedHasRunnable`、`hasRunnableLocked`）、`src/sched/worker.c`（`msWorkerLoop`/`msSchedStart`/`msSchedStop`/`msSchedMain`/`msSchedFindWork`）、`src/sched/sched.c`（`msSchedSafePoint`）、`src/vm/vm.c`（`msVmRun` 末尾 → `msSchedMain`；`OP_CHECK_SAFEPOINT`）、`tests/unit/test_sched.c`
- Create: `tests/fixtures/sched/workers_4.{ms,out,env}`

- [x] **Step 4.1: 写失败测试 + fixture**（`test_sched.c` 追加五用例；用例表末尾追加 `startStopIdle, poolRunsFakeGs, findWorkOrder, deadlockDetect, workersConsistent`）

```c
// 等待调度器计数达标（最多 maxMs 毫秒；单测等线程就位）
static bool waitCount(MsSched* s, bool sleeping, int32_t target, int32_t maxMs) {
  for (int32_t t = 0; t < maxMs; t++) {
    const int32_t n = sleeping ? msSchedSleepingCount(s) : msSchedCountState(s, MS_G_DEAD);
    if (n >= target) {
      return true;
    }
    platThreadSleepMs(1);
  }
  return false;
}

TEST(startStopIdle) {  // Start → N-1 个 worker 全部 park → Stop 干净 join；重复 3 轮
  setEnv("MS_SCHED_WORKERS", "4");
  for (int round = 0; round < 3; round++) {
    MsVM vm;
    msVmInit(&vm);
    MsSched* s = vm.sched;
    EXPECT_EQ(ctx, 4, s->workerCount);
    EXPECT_EQ(ctx, 0, s->started);
    msSchedStart(s);
    EXPECT_EQ(ctx, 4, s->started);
    EXPECT(ctx, waitCount(s, true, 3, 5000));  // 3 个线程 worker 全部 park
    EXPECT_EQ(ctx, 3, msSchedSleepingCount(s));
    msSchedStop(s);
    EXPECT(ctx, msSchedStopping(s));
    for (int i = 1; i < 4; i++) {
      EXPECT(ctx, s->workers[i].thread == NULL);
    }
    msVmFree(&vm);
  }
  setEnv("MS_SCHED_WORKERS", "");
}

TEST(poolRunsFakeGs) {  // 线程池真跑：4 worker（3 线程）从全局 runq 取 16 个假 G 执行至 DEAD
  setEnv("MS_SCHED_WORKERS", "4");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  FakeLog log;
  fakeLogInit(&log);
  msSchedStart(s);
  for (int i = 0; i < 16; i++) {
    msSchedEnqueue(s, newFake(&vm, &log));
  }
  EXPECT(ctx, waitCount(s, false, 16, 10000));
  EXPECT_EQ(ctx, 16, msSchedCountState(s, MS_G_DEAD));  // 主 G 仍 RUNNING，不计入
  EXPECT_EQ(ctx, 16, ran(&log));
  EXPECT_EQ(ctx, 16, (int32_t)platAtomicLoad(&log.runningSeen, memory_order_relaxed));
  msSchedStop(s);
  msVmFree(&vm);
}

TEST(findWorkOrder) {  // 本地 → 全局 → 窃取；全空 → NULL
  setEnv("MS_SCHED_WORKERS", "2");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_SCHED_WORKERS", "");
  MsSched* s = vm.sched;
  MsM* m0 = &s->workers[0];
  MsM* m1 = &s->workers[1];
  FakeLog log;
  fakeLogInit(&log);
  MsG* local = newFake(&vm, &log);
  MsG* glob = newFake(&vm, &log);
  msSchedRunqPush(m0, local);
  msSchedEnqueue(s, glob);
  EXPECT(ctx, msSchedFindWork(m0) == local);  // 本地优先
  EXPECT(ctx, msSchedFindWork(m0) == glob);   // 其次全局
  EXPECT(ctx, msSchedFindWork(m0) == NULL);   // 全空
  MsG* victim = newFake(&vm, &log);
  msSchedRunqPush(m0, victim);
  EXPECT(ctx, msSchedFindWork(m1) == victim);  // m1 本地/全局皆空 → 窃取 m0
  EXPECT(ctx, msSchedFindWork(m1) == NULL);
  msVmFree(&vm);
}

TEST(deadlockDetect) {  // spec §3：无 RUNNABLE/RUNNING ∧ 全员 WAITING/SLEEPING ∧ eventsPending == 0
  MsVM vm;
  msVmInit(&vm);
  MsSched* s = vm.sched;
  MsG* g1 = msGNew(s, NULL, NULL);
  MsG* g2 = msGNew(s, NULL, NULL);
  EXPECT(ctx, !msSchedDeadlocked(s));  // 主 G RUNNING + 两 RUNNABLE
  msGSetState(s, g1, MS_G_RUNNING);
  msGSetState(s, g1, MS_G_WAITING);
  msGSetState(s, g2, MS_G_RUNNING);
  msGSetState(s, g2, MS_G_SLEEPING);
  EXPECT(ctx, !msSchedDeadlocked(s));  // 主 G 仍 RUNNING
  msGSetState(s, s->mainG, MS_G_WAITING);
  EXPECT(ctx, msSchedDeadlocked(s));   // 全员等待且无事件源
  s->eventsPending = 1;
  EXPECT(ctx, !msSchedDeadlocked(s));  // 有待办事件（定时器/IO）：非死锁
  s->eventsPending = 0;
  msGSetState(s, g2, MS_G_RUNNABLE);
  EXPECT(ctx, !msSchedDeadlocked(s));  // 有就绪 G
  msVmFree(&vm);
}

TEST(workersConsistent) {  // 同一脚本在 1/2/4/8 worker 下输出逐字一致（真线程启停，经 msVmRun → msSchedMain）
  static const char* kSrc =
      "func counter() {\n"
      "    var n = 0\n"
      "    return func() { n += 1; return n }\n"
      "}\n"
      "var c = counter()\n"
      "var total = 0\n"
      "for i in range(50) { total += c() }\n"
      "print(total, c())\n"
      "var xs = [3, 1, 2]\n"
      "xs.sort()\n"
      "print(xs)\n";
  const char* ks[] = {"1", "2", "4", "8"};
  char* outs[4] = {NULL, NULL, NULL, NULL};
  for (int i = 0; i < 4; i++) {
    setEnv("MS_SCHED_WORKERS", ks[i]);
    RunResult r = runSrc(kSrc);
    outs[i] = r.out;
    EXPECT(ctx, r.compileOk && !r.hasError);
  }
  setEnv("MS_SCHED_WORKERS", "");
  for (int i = 1; i < 4; i++) {
    EXPECT_STREQ(ctx, outs[0], outs[i]);
  }
  for (int i = 0; i < 4; i++) {
    free(outs[i]);
  }
}
```

fixture `tests/fixtures/sched/workers_4.ms` + `.env`（`MS_SCHED_WORKERS=4`）+ `.out`:

```ms
// workers_4.ms —— .env 注入 MS_SCHED_WORKERS=4：多 worker 空转下主 G 输出确定
func fib(n) {
    if n < 2 { return n }
    return fib(n - 1) + fib(n - 2)
}
var fs = []
for i in range(3) { fs.append(func() { return i * i }) }
print(fs[0](), fs[1](), fs[2]())
print(fib(15))
```

`workers_4.out`:

```
0 1 4
610
```

- [x] **Step 4.2: 构建并确认失败**

Run: `cmake --build build`
Expected: 链接失败——`msSchedStart/msSchedStop/msSchedFindWork/msSchedMain/msSchedDeadlocked` 未解析；`fixture_sched_workers_4` 已注册。

- [x] **Step 4.3: sched.c 追加判定 / park / safepoint 入口**（文件末尾）

```c
// ---- 判定 / park / safepoint ----
static bool hasRunnableLocked(const MsSched* s) {
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    if (g->state == MS_G_RUNNABLE) {
      return true;
    }
  }
  return false;
}

bool msSchedHasRunnable(MsSched* s) {
  platMutexLock(&s->mu);
  const bool r = hasRunnableLocked(s);
  platMutexUnlock(&s->mu);
  return r;
}

void msSchedPark(MsM* m) {  // 24 §4 (4)：无活则条件变量休眠；谓词循环（存在虚假唤醒）
  MsSched* s = m->sched;
  platMutexLock(&s->mu);
  s->sleepingCount++;
  while (!s->stop && !hasRunnableLocked(s)) {
    platCondWait(&s->cond, &s->mu);
  }
  s->sleepingCount--;
  platMutexUnlock(&s->mu);
}

void msSchedSafePoint(MsVM* vm) {  // CHECK_SAFEPOINT 统一入口：T028 无抢占——空操作（T029 预算耗尽且 runq 非空 → yield）
  (void)vm;
}

// 死锁判定（08 §9 框架）：无 RUNNABLE/RUNNING ∧ 至少一个 WAITING/SLEEPING ∧ eventsPending == 0。
// 全 DEAD / 无 G 非死锁；eventsPending = 定时器 / netpoller / bpool / 就绪 channel 待办（T028 恒 0）
static bool deadlockedLocked(const MsSched* s) {
  if (s->eventsPending > 0) {
    return false;
  }
  bool waiting = false;
  for (MsG* g = s->allG; g != NULL; g = g->nextAll) {
    if (g->state == MS_G_RUNNABLE || g->state == MS_G_RUNNING) {
      return false;
    }
    waiting = waiting || g->state == MS_G_WAITING || g->state == MS_G_SLEEPING;
  }
  return waiting;
}

bool msSchedDeadlocked(MsSched* s) {
  platMutexLock(&s->mu);
  const bool r = deadlockedLocked(s);
  platMutexUnlock(&s->mu);
  return r;
}
```

- [x] **Step 4.4: worker.c 追加循环 / 线程池 / 主入口**

```c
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

// 主线程入口（worker 0）：start → 主 G 直接运行（不入 runq：其它 worker 无从窃取）→ 退出策略循环 → stop。
// 退出策略（24 §4）：主 G DEAD 且 backgroundWaitMs == 0 → 立即退出；否则等后台 G 跑完 / 死锁 / stop
//（T028 无后台 G 可产生：循环仅结构就位）。主 G 活于 VM 不换出——宿主 run 后仍用 VM 栈（traceback 形态）
void msSchedMain(MsVM* vm) {
  MsSched* s = vm->sched;
  MsM* m = &s->workers[0];
  msSchedStart(s);
  msWorkerRun(m, s->mainG);
  while (!msSchedStopping(s)) {
    if (s->mainG->state == MS_G_DEAD && (s->backgroundWaitMs <= 0 || !msSchedHasRunnable(s))) {
      break;
    }
    MsG* g = msSchedFindWork(m);
    if (g == NULL) {
      if (msSchedDeadlocked(s)) {  // 08 §9：退出码 2 由 ms.c 按 sched->deadlock 路由（Task 5 接线）
        snprintf(vm->errMsg, sizeof(vm->errMsg), "DeadlockError: all goroutines are asleep");
        vm->errLine = -1;
        vm->hasError = true;
        s->deadlock = true;
        break;
      }
      msSchedPark(m);
      continue;
    }
    msWorkerRun(m, g);
  }
  msSchedStop(s);
}
```

（`msSchedMain` 引用 `msSchedDeadlocked`——已随 Step 4.3 落地；`msSchedMarkRoots` 归 Task 5。）

- [x] **Step 4.5: VM 接线**

`src/vm/vm.c`: `msVmRun` 末行 `msVmRunFrames(vm);`（`:654`）改为 `msSchedMain(vm);  // T028：主 G 在调度器骨架上运行（worker 0 = 主线程）`；
`OP_CHECK_SAFEPOINT` 处理体（`:3206-3210`）在 `if` 块之后、`NEXT()` 之前追加 `msSchedSafePoint(vm);  // T028：G 切换点统一入口（抢占决策 T029）`。

- [x] **Step 4.6: 构建并验证**

Run: `cmake --build build; ctest --test-dir build -R "^sched$" --output-on-failure`
Expected: PASS（17 用例；`startStopIdle` ×3 轮、`poolRunsFakeGs` 真 3 线程、`deadlockDetect`）

Run: `ctest --test-dir build --output-on-failure`
Expected: 204/204（含 `fixture_sched_workers_4`；既有用例经 `msSchedMain` 运行——输出零变化）

- [x] **Step 4.7: Commit**

```bash
git add src/sched/sched.c src/sched/worker.c src/vm/vm.c tests/unit/test_sched.c tests/fixtures/sched/workers_4.ms tests/fixtures/sched/workers_4.out tests/fixtures/sched/workers_4.env
git commit -m "✨ feat(sched): worker thread pool, main loop on worker 0 and CHECK_SAFEPOINT entry"
```

---

## Task 5: GC roots 遍历多 G 栈、死锁退出码、主 G 语义 fixture

**Files:**
- Modify: `src/sched/sched.c`（`msSchedMarkRoots`）、`src/gc/gc.c`（`gcMarkRoots` 尾接）、`src/gc/gc.h`（`:229` 注释）、`tools/ms.c`（退出码 2）、`src/obj/obj_coroutine.h:2`（注释）、`tests/unit/test_sched.c`
- Create: `tests/fixtures/sched/main_g.{ms,out}`

- [x] **Step 5.1: 写失败测试 + fixture**（`test_sched.c` 追加 `multiGRoots`；用例表末尾追加）

```c
TEST(multiGRoots) {  // 两 parked G 各持 young 串 → minor（FORWARD 原地修正）+ full GC 后均保活；MS_GC_STRESS 投毒使漏扫必红
  setEnv("MS_GC_STRESS", "1");
  MsVM vm;
  msVmInit(&vm);
  setEnv("MS_GC_STRESS", "");
  MsG* g1 = msGNew(vm.sched, NULL, NULL);
  MsG* g2 = msGNew(vm.sched, NULL, NULL);
  EXPECT(ctx, msGStackReserve(g1, 4) >= 4);
  EXPECT(ctx, msGStackReserve(g2, 4) >= 4);
  MsObjString* a = msObjStringNew(&vm, "alpha", 5);
  MsObjString* b = msObjStringNew(&vm, "beta", 4);
  EXPECT(ctx, a != NULL && b != NULL);
  g1->ctx.stack[0] = msValueObj(&a->head);
  g1->ctx.stackTop = 1;
  g2->ctx.stack[0] = msValueObj(&b->head);
  g2->ctx.stackTop = 1;
  gcMinor(&vm);
  EXPECT(ctx, msIsString(&g1->ctx.stack[0]) && strcmp(((MsObjString*)g1->ctx.stack[0].as.obj)->bytes, "alpha") == 0);
  EXPECT(ctx, msIsString(&g2->ctx.stack[0]) && strcmp(((MsObjString*)g2->ctx.stack[0].as.obj)->bytes, "beta") == 0);
  gcCollectAll(&vm);
  EXPECT(ctx, msIsString(&g1->ctx.stack[0]) && strcmp(((MsObjString*)g1->ctx.stack[0].as.obj)->bytes, "alpha") == 0);
  EXPECT(ctx, msIsString(&g2->ctx.stack[0]) && strcmp(((MsObjString*)g2->ctx.stack[0].as.obj)->bytes, "beta") == 0);
  msVmFree(&vm);
}
```

（需 `#include "gc/gc_young.h"`（`gcMinor`/`gcCollectAll`）——`gcCollectAll` 声明于 `gc/gc.h`。）

fixture `tests/fixtures/sched/main_g.ms`（语法参照 `tests/fixtures/class/*.ms`、`gen/*.ms`；若编译报错按同目录 fixture 校正）:

```ms
// main_g.ms —— 主 G 在调度器骨架上的语义抽样（闭包 / 类 / 生成器 / 异常 / 容器）
func counter() {
    var n = 0
    return func() { n += 1; return n }
}
var c = counter()
print(c(), c())

class Point {
    var x, y

    func __init__(x, y) {
        this.x = x
        this.y = y
    }

    func sum() { this.x + this.y }
}
print(Point(2, 3).sum())

func* nums(n) {
    for i in range(n) { yield i }
}
var g = nums(3)
print(next(g), next(g), next(g))

try { throw ValueError("boom") } catch e { print(e.str()) }

var m = {"a": 1, "b": 2}
print(m["a"] + m["b"])
```

`main_g.out`:

```
1 2
5
0 1 2
ValueError: boom
3
```

- [x] **Step 5.2: 构建并确认失败**

Run: `cmake --build build; ctest --test-dir build -R "^sched$" --output-on-failure`
Expected: `multiGRoots` FAIL（parked G 栈未入 root 集：投毒后串内容不符；full GC 后被清扫）。

- [x] **Step 5.3: `msSchedMarkRoots` + gc.c 尾接**

`src/sched/sched.c` 追加 `#include "gc/gc.h"`、`#include "obj/obj_func.h"`；文件末尾追加:

```c
// gcMarkRoots 尾接（24 §8：parked G 的栈由调度器持有作 root）。活 G（vm->g）的栈已由 gcMarkRoots 既有循环扫描；
// 其余 G 扫 ctx：栈段（FORWARD 模式原地修正）+ 各帧 closure/defers（同 msErrorsMarkRoots）+ 开放 upvalue 链
void msSchedMarkRoots(MsVM* vm) {
  for (MsG* g = vm->sched->allG; g != NULL; g = g->nextAll) {
    if (g == vm->g) {
      continue;
    }
    MsGCtx* c = &g->ctx;
    gcMarkValueRange(vm, c->stack, c->stackTop);
    for (int32_t i = 0; i < c->frameCount; i++) {
      gcMarkObjField(vm, &c->frames[i].closure);
      gcMarkObjField(vm, &c->frames[i].defers);
    }
    for (MsObjUpvalue** link = &c->openUpvalues; *link != NULL;) {
      gcMarkObjField(vm, link);
      link = &(*link)->next;
    }
  }
}
```

`src/gc/gc.c`: 追加 `#include "sched/sched.h"`；`gcMarkRoots` 末行（`:339` handle 注册表）之后追加
`msSchedMarkRoots(vm);  // T028：parked G 的栈 / 帧 defers / 开放 upvalue 链（sched/sched.h 同款跨库）`。
`src/gc/gc.h:229` 注释末尾追加 `+ parked G 栈（T028 msSchedMarkRoots）`。

- [x] **Step 5.4: ms.c 退出码 2 + 协程头注释**

`tools/ms.c`: 追加 `#include "sched/sched.h"`；`exitCode = strncmp(vm.errMsg, "SyntaxError:", 12) == 0 ? 3 : 1;`（`:338`）改为:

```c
        // T028：调度器判定死锁 → 退出码 2（08 §9）；curExc 为 nil，上方走 errMsg 直报路径
        exitCode = vm.sched->deadlock ? 2 : (strncmp(vm.errMsg, "SyntaxError:", 12) == 0 ? 3 : 1);
```

`src/obj/obj_coroutine.h:2` 注释改为:
`// （chunk + ip + 栈快照 + upvalue 重联表）；T028 裁决：G 为调度器持有的 MsG（sched/sched.h），生成器不用独立栈（24 §3）——本结构保持挂起帧快照`

- [x] **Step 5.5: 构建并验证**

Run: `cmake --build build; ctest --test-dir build -R "^sched$" --output-on-failure`
Expected: PASS（18 用例）

Run: `ctest --test-dir build --output-on-failure`
Expected: 205/205（含 `fixture_sched_main_g`）

- [x] **Step 5.6: Commit**

```bash
git add src/sched/sched.c src/gc/gc.c src/gc/gc.h tools/ms.c src/obj/obj_coroutine.h tests/unit/test_sched.c tests/fixtures/sched/main_g.ms tests/fixtures/sched/main_g.out
git commit -m "✨ feat(sched): scan parked G stacks as GC roots and route deadlock to exit code 2"
```

---

## Task 6: 收尾门禁与文档

**Files:**
- Modify: `docs/superpowers/specs/2026-12-01-t028-scheduler-core-design.md`（§1 裁决 8、§3 主循环、§4 应急余量）、`docs/tasks/T028-scheduler-core.md`（状态/裁决/DoD/验证口径）

- [x] **Step 6.1: 全新构建三配置 + clang 门禁**

Run: `cmake --build build --clean-first; ctest --test-dir build --output-on-failure`
Expected: 205/205

Run: `$env:MS_SCHED_WORKERS='1'; ctest --test-dir build --output-on-failure; $env:MS_SCHED_WORKERS=''`
Expected: 205/205（单 worker：无线程路径）

Run: `$env:MS_SCHED_WORKERS='2'; $env:MS_GC_YOUNG_KB='4'; ctest --test-dir build --output-on-failure; $env:MS_SCHED_WORKERS=''; $env:MS_GC_YOUNG_KB=''`
Expected: 205/205（双 worker + 最小 young：迁移路径 × GC 交叉）

Run（clang，复用 `build/`）: `Remove-Item build\CMakeCache.txt; cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang; cmake --build build 2>&1 | Select-String -Pattern "warning|error"`
Expected: 无输出（`-Wall -Wextra -Werror -Wshadow` 零告警；有告警即构建已失败）；`ctest --test-dir build --output-on-failure` 205/205

Run（切回 MSVC）: `Remove-Item build\CMakeCache.txt; cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=cl; cmake --build build --clean-first; ctest --test-dir build --output-on-failure`
Expected: 205/205

- [x] **Step 6.2: spec 同步（实现期修订，三处）**

- §1 裁决 8: `5 处原生调用点（value.c msVmCallNative 1 处 + vm.c OP_CALL/方法调用 4 处）` → `6 处原生调用点（value.c msVmCallNative 1 处 + vm.c 5 处：bound native / OP_CALL / CALL_METHOD 三分支）`；
  `msGStackEnsure(vm, 64)` → `msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)`（64）。
- §3 主循环段: `主循环 msSchedMain(vm, mainG): msSchedStart（拉起 worker 1..N-1）→ 主线程以 worker 0 身份入循环 →` 之后改为
  `主 G 在 worker 0 直接运行（不入 runq——其它 worker 无从窃取；自 msVmInit 活于 VM 不换出，宿主 run 后仍用 VM 栈）→ 退出策略循环（backgroundWaitMs > 0 时等后台 G；T028 恒不进入）→ msSchedStop（broadcast + join）→ 返回。`
- §4 `msGStackEnsure` 条目末尾追加: `超预算时仍 realloc 至 stackTop + need + 64 槽（MS_STACK_HEADROOM_SLOTS）再 raise——raise 路径自身要压栈（inst/msg root）；
  首个溢出返回 false，已在错误中的压栈放行。64 槽同一常量兼作 6 处原生调用点的调用前余量（args 别名栈）。`
- §8 风险追加一条: `- 缺省 1GB 预算下无穷递归须填满预算（~5M 帧）方溢出，且 T023 trace 逐帧建串 + 全帧打印 → 内存 / 时间 / traceback 行数均随帧数线性；
  trace 截断归 T040。既有单测 callFrameLimit 以 MS_STACK_MAX=65536 注入规避。`
- §2 不变式 `msGLeave` 条目: `仅切换与 msVmFree 调用` → `仅切换（msGEnter 内 / msWorkerRun 换出）与 msSchedFree 调用；主 G 不换出`。

- [x] **Step 6.3: 任务文档 T028 更新**（`docs/tasks/T028-scheduler-core.md`）

- 头部: `- 状态: 已完成（<合并日期>）——已合并至 main；DoD 全部满足，见 §4`；`- 设计文档:` 行末追加
  `；实现 spec（含实现期裁决）：docs/superpowers/specs/2026-12-01-t028-scheduler-core-design.md；实现计划：docs/superpowers/plans/2026-12-01-t028-scheduler-core.md`
- 在 `## 1.` 之前插入 `## 实现期关键裁决`，逐条对应 spec §1（G 上下文 = 寄存器换入换出 / 错误槽留 MsVM / 栈迁移不建 frame map / DoD "1MB" 为陈旧文字 /
  per-worker nursery = 槽位 + 复核文档 / MsObjCoroutine 不改 / 原生 args 别名 6 处余量 / CHECK_SAFEPOINT 空钩子 / backgroundWaitMs 字段先行）
  加实现期补充三条: 主 G 在 worker 0 直接运行不入 runq；超预算应急 64 槽余量保证可捕获；DEAD G 由 msSchedFree 统一回收（T029 改即死即收）。
- §4 DoD 六项改 `[x]` 并附证据（用例名 / fixture 名 / 配置），DoD 第 5 项文字改述为 spec 裁决 5 的口径。
- §5 测试计划表替换为实际用例名（18 个 C 用例 + 4 个 fixture）。
- 末尾追加 `**验证口径（<日期>，如实记录）**`: 三配置 ctest 结果、clang 门禁结果、ASan 未在本机验证（CI `asan` 预设给出）、
  死锁退出码 2 的 ms.c 接线无 .ms 用例可触达（仅 C 单测覆盖判定函数）。

- [x] **Step 6.4: Commit**

```bash
git add docs/superpowers/specs/2026-12-01-t028-scheduler-core-design.md docs/tasks/T028-scheduler-core.md
git commit -m "📝 docs(t028): record implementation rulings, DoD evidence and verification scope"
```

---

## 合并与收尾（finishing-a-development-branch）

1. 在 WorkTree 上确认 `git status` 干净、全量 ctest 205/205（MSVC 全新构建）。
2. 回到主检出（`C:\Workspace\Repositories\study`，`main`）: `git merge --no-ff t028-scheduler-core -m "✨ feat(sched): merge T028 scheduler skeleton and growable stack"`
   （fast-forward 可行则 `--ff-only`；冲突即停下报告）。
3. `git branch -d t028-scheduler-core`；`git worktree remove .worktrees/t028-scheduler-core`。
4. 主检出重新配置并全新构建 `aicode/mslang-cc`（`cmake --preset debug; cmake --build build --clean-first`），全量 ctest 205/205 确认合并结果。
5. `docs/tasks/README.md` 总表 T028 行 `⬜` → `✅`；commit `📝 docs(tasks): mark T028 done in the index after merge to main`。

