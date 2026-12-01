# T027 并发标记 major + WeakRef 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** old 区并发三色标记-清扫（STW#1 → 并发 mark → STW#2 → 并发 sweep）+ 混合写屏障 + assist + pacer；WeakRef；handle 注册表；slab 并入 major；gcStats 埋点；随机脚本模糊。

**Architecture:** 1 mutator + 每 VM 至多 1 个 GC 线程；全局 GC 锁 + 整对象粒度扫描消除 MsValue 撕裂读；
old/perm/slab 以 MARK 位三色标记，young 不参与（STW#1 young 走查取其 old 目标）；清扫入 per-block free-list。
T026 疏散式 full 退役，`gcCollectAll` = `gcMinor` + 同步完整周期。

**Tech Stack:** C11（MSVC /W4 /WX + GCC/Clang -Wall -Wextra -Werror -Wshadow）、CMake、ctest、Python 3.14。

**构建/测试命令（工作目录 = WorkTree 工程 `…\.worktrees\t027-concurrent-mark\aicode\mslang-cc`，全程一致）：**

- 构建: `cmake --build build`（已按 `cmake --preset debug` 配置：Ninja Debug + MSVC；新增源文件/测试后无需重新 configure，`target_sources`/`ms_add_test` 在 CMakeLists 中，改动后需 `cmake --preset debug`）
- 全量: `ctest --test-dir build --output-on-failure`（基线 196/196）
- 单测程序: `ctest --test-dir build -R gc_mark --output-on-failure`；单用例 `build\tests\test_gc_mark.exe <序号>`（无参跑全部）
- env 配置: `$env:MS_GC_YOUNG_KB='4'; ctest --test-dir build --output-on-failure`（跑后 `$env:MS_GC_YOUNG_KB=''`；`MS_GC_STRESS=1` 同理）
- **控制台编码纪律（务必遵守）**: 本 worktree 的 `rules.ninja` 以 CP936 控制台下 `cl /showIncludes` 的输出探测依赖前缀
  （GBK 字节）。构建时**禁止**改动控制台编码（`[Console]::OutputEncoding`、`chcp`、`$OutputEncoding`）——否则 Ninja 静默
  丢失头文件依赖记录，之后只改头文件的变更不会触发重编，测试结果不可信。工具里中文输出显示为乱码属正常，不要"修复"。
  每个任务最终验证前执行 `cmake --build build --clean-first` 做全新构建（几分钟）。

**关键既有事实（侦察结论；行号为基线 ebee06715 的行号，工程师勿重新探索）：**

- spec: `docs/superpowers/specs/2026-11-26-t027-concurrent-mark-design.md`（§3 互斥模型、§4 挂点清单、§5 分配色为准绳）。
- `GcHeap` 定义 `src/gc/gc.h:45-94`；`gcHeapInit/gcHeapFree` 在 `src/gc/gc.c:40-205`；`gcMarkSlot` `gc.c:220-235`
  （MARK 分支现为置位入 `heap->gray`，无消费者）；`gcMarkRoots` `gc.c:263-279`；`msVmAllocGuard` `gc.c:319-330`。
- `gcMinor`/`gcCollectAll`/`gcSafepoint` 在 `src/gc/gc_young.c:218-501`；`gcCopyOf` `:40-74`；`gcForwardSlot` `:79-125`；
  `gcScanRemembered` `:161-206`（脏卡走查需跳过空闲节点）。
- old 分配器 `src/gc/gc_old.c`（`chainBump` :39、`gcOldAlloc` :61、`gcLargeAlloc` :67、`blockNew` :14）；`GcBlock` `gc_old.h:15-23`。
- slab `src/obj/slab.c`：注册表 :16-26、`msSlabAlloc` :117-154、`msSlabSweep` :177-196（整体清扫，需改为按 arena）。
- 旧屏障 `msWriteBarrier(vm, host, val)`（写在后、仅标卡）调用点 12 处：obj_list.c:51/90/115、obj_map.c:225/233/234、
  dunder.c:317/359/360、shape.c:54/77、call.c:136。
- `OP_STORE_UPVAL` vm.c:934-942（写已闭合 upvalue 无屏障）；`OP_YIELD` 快照块 vm.c:2883-2917；
  `methodRefLookup` vm.c:59-82；`msVmFree` 统计块 vm.c:143-170；`nativeWeakref` 占位 builtins.c:1149-1154。
- 根扫描增量：`msIcMarkRoots` ic.c:100、`msErrorsMarkRoots` errors.c:16、`msModuleRegistryMarkRoots` module.c:121、
  `msInternMarkRoots` intern.c:124——均已挂在 `gcMarkRoots` 尾部，MARK 模式下经 `gcMarkSlot` 置色，无需改动。
- 测试驱动：`tests/unit/run_src_drive.h`（`runSrc`/`runSrcHeapCap`）；断言 `tests/unit/test_harness.h`
  （`TEST(name)` 签名 `static void name(TestCtx* ctx)`）；`main`/用例表模式抄 `tests/unit/test_gc_young.c:710-746`。
- 新源文件经 `target_sources(ms_gc PRIVATE ...)` 追加（CMakeLists.txt:116-121 先例）；新单测经 `tests/CMakeLists.txt`
  的 `ms_add_test(<name> ms_obj ms_gc ms_vm ms_compiler ms_binder)` 注册。
- `PlatAtomic`（`src/plat/plat_atomic.h`，`<stdatomic.h>` 封装）此前仅 `tests/unit/test_common.c` 使用——本任务起经 `gc.h`
  进入全部主库编译单元；MSVC 侧 `/experimental:c11atomics` 已在 `cmake/CompilerWarnings.cmake` 全局开启。
- 提交信息格式 `<gitmoji> <type>(<scope>): <message>`；文本 UTF-8 无 BOM、LF、无行尾空白；每次写入/编辑 ≤100 行。

---

## Task 1: 基座——周期阶段、统计环、env 开关、线程让出

**Files:**
- Modify: `src/gc/gc.h`、`src/gc/gc.c`（init/free）、`src/gc/gc_young.c`（`gcMinorPercentile` 委托）、`src/plat/plat_thread.h/.c`
- Create: `src/gc/gc_stats.h/.c`、`tests/unit/test_gc_mark.c`
- Modify: `CMakeLists.txt`、`tests/CMakeLists.txt`

- [x] **Step 1.1: 写失败测试**（`tests/unit/test_gc_mark.c` 新建）

```c
// T027 并发标记 major GC 单测：env/统计基座 → 屏障 → free-list → 同步 major → 并发周期
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_stats.h"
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

TEST(fullFloorEnv) {  // MS_GC_FULL_FLOOR：十进制字节覆盖首轮 pacer 下限；空/非法回落 16MB 缺省
  setEnv("MS_GC_FULL_FLOOR", "");
  MsVM vm;
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "65536");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 65536, (long long)vm.heap->fullFloor);
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "bogus");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);
  msVmFree(&vm);
  const char* rejected[] = {"-1", "64abc", "99999999999999999999"};  // 负数 / 尾随垃圾 / 溢出（ERANGE）
  for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
    setEnv("MS_GC_FULL_FLOOR", rejected[i]);
    msVmInit(&vm);
    EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);
    msVmFree(&vm);
  }
  setEnv("MS_GC_FULL_FLOOR", "");
}
```

```c
TEST(forceGcEnv) {  // MS_FORCE_GC：非空置位（每安全点强制 full 的诊断开关）
  setEnv("MS_FORCE_GC", "1");
  MsVM vm;
  msVmInit(&vm);
  EXPECT(ctx, vm.heap->forceGc);
  msVmFree(&vm);
  setEnv("MS_FORCE_GC", "");
  msVmInit(&vm);
  EXPECT(ctx, !vm.heap->forceGc);
  msVmFree(&vm);
}

TEST(statRingPercentile) {  // 样本环分位：µs 换算、环覆盖（>64 样本仅保留最近 64）、端点与单调
  ms_u64 ring[64];
  int32_t count = 0;
  for (ms_u64 i = 1; i <= 100; i++) {
    gcStatSample(ring, &count, i * 1000u);
  }
  EXPECT_EQ(ctx, 64, (long long)count);
  EXPECT_EQ(ctx, 37, (long long)gcRingPercentile(ring, count, 0.0));   // 最旧保留样本
  EXPECT_EQ(ctx, 100, (long long)gcRingPercentile(ring, count, 1.0));  // 最新样本
  EXPECT(ctx, gcRingPercentile(ring, count, 0.5) <= gcRingPercentile(ring, count, 0.99));
}

TEST(idlePhaseBaseline) {  // 无 major 周期：阶段 OFF、诞生色白、无并发基础设施（屏障快路径零原子读）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, !gcIsMarking(h));
  EXPECT_EQ(ctx, 0, (int)gcBornFlags(h));
  EXPECT(ctx, h->conc == NULL);
  EXPECT_EQ(ctx, 0, (long long)gcStwPercentile(h, 1, 0.99));  // 无样本返回 0
  msVmFree(&vm);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      fullFloorEnv,
      forceGcEnv,
      statRingPercentile,
      idlePhaseBaseline,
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

- [x] **Step 1.2: 注册测试**（`tests/CMakeLists.txt` 末尾追加一行）

```cmake
ms_add_test(gc_mark ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T027：并发标记 major GC
```

- [x] **Step 1.3: 跑测确认失败**

Run: `cmake --preset debug; cmake --build build 2>&1 | Select-String -Pattern "error" | Select-Object -First 5`
Expected: 编译错误 `cannot open include file: 'gc/gc_stats.h'`

- [x] **Step 1.4: 实现——`src/gc/gc_stats.h/.c`（新建）**

```c
// gc_stats.h — GC 统计埋点（T027，23-gc §9 / 29 §4）：耗时样本环（µs，各 64）与分位
#ifndef INCLUDE_MS_GC_GC_STATS_H_
#define INCLUDE_MS_GC_GC_STATS_H_

#include "gc/gc.h"

// 样本入环（ns → µs）：count 封顶 64 兼作有效样本数——环满后整体前移淘汰最旧、最新居尾（恒按时间序）
void gcStatSample(ms_u64* ring, int32_t* count, ms_u64 ns);
// 环内样本分位（µs；pct ∈ [0,1]；count ≤ 0 返回 0；count ≤ 64 为内部不变量断言）：拷贝后插入排序 + 线性插值
unsigned long long gcRingPercentile(const ms_u64* ring, int32_t count, double pct);
// major STW 分位：stw = 1 取 STW#1 环，否则 STW#2 环
unsigned long long gcStwPercentile(const GcHeap* heap, int stw, double pct);

#endif  // INCLUDE_MS_GC_GC_STATS_H_
```

```c
// gc_stats.c — GC 统计埋点实现（T027）：分位实现自 T026 gcMinorPercentile 抽出，minor 复用
#include "gc/gc_stats.h"

#include <string.h>

unsigned long long gcRingPercentile(const ms_u64* ring, int32_t count, double pct) {
  MS_ASSERT(count <= 64);  // 环容量 64：count 由 gcStatSample 封顶（内部不变量，防栈缓冲溢出）
  if (count <= 0) {
    return 0;
  }
  ms_u64 buf[64];
  memcpy(buf, ring, sizeof(ms_u64) * (size_t)count);
  for (int i = 1; i < count; i++) {  // 插入排序（样本 ≤ 64，排序代价可忽略）
    ms_u64 key = buf[i];
    int j = i - 1;
    while (j >= 0 && buf[j] > key) {
      buf[j + 1] = buf[j];
      j--;
    }
    buf[j + 1] = key;
  }
  double pos = pct * (double)(count - 1);
  int i0 = (int)pos;
  if (i0 >= count - 1) {
    return buf[count - 1];
  }
  double frac = pos - (double)i0;
  return (unsigned long long)((double)buf[i0] + ((double)buf[i0 + 1] - (double)buf[i0]) * frac);
}

void gcStatSample(ms_u64* ring, int32_t* count, ms_u64 ns) {
  ms_u64 us = ns / 1000u;
  if (*count < 64) {
    ring[(*count)++] = us;  // 未满：尾部追加
    return;
  }
  // 环满：count 封顶兼作有效样本数（无独立回绕游标，count % 64 恒 0），故整体前移淘汰最旧、最新居尾
  //（ring 恒按时间序）；每轮收集仅一笔样本，63 字搬移相对收集成本可忽略
  memmove(ring, ring + 1, sizeof(ms_u64) * 63);
  ring[63] = us;
}

unsigned long long gcStwPercentile(const GcHeap* heap, int stw, double pct) {
  return stw == 1 ? gcRingPercentile(heap->stw1Ns, heap->stw1Count, pct)
                  : gcRingPercentile(heap->stw2Ns, heap->stw2Count, pct);
}
```

`src/gc/gc_young.c`：`gcMinorPercentile`（:300-323）函数体整体替换为委托，并 `#include "gc/gc_stats.h"`：

```c
unsigned long long gcMinorPercentile(GcHeap* heap, double pct) {  // 分位实现见 gc_stats.c（T027 抽出）
  return gcRingPercentile(heap->minorNs, heap->minorNsCount, pct);
}
```

同文件 `gcMinor` 收尾的采样三行（`ms_u64 us = ...;`、`heap->minorNs[heap->minorNsCount % 64] = us;`、
`if (heap->minorNsCount < 64) {...++...}`）替换为——T026 该环在 count 封顶后下标恒 0，满 64 次后只剩 slot 0 在更新，
`gc: minor p50/p99` 取自陈旧样本；随统计环抽出统一修掉（spec §1 实现期裁决）：

```c
  ms_u64 ns = (ms_u64)(tsEnd.tv_sec - tsStart.tv_sec) * 1000000000u +
              (ms_u64)(tsEnd.tv_nsec - tsStart.tv_nsec);
  gcStatSample(heap->minorNs, &heap->minorNsCount, ns);  // 与 STW 环共用采样：保留最近 64 次
```

`src/gc/gc.h`：`int minorNsCount;` 改 `int32_t minorNsCount;`（与 `gcStatSample` 形参类型一致）。

- [x] **Step 1.5: 实现——`src/gc/gc.h`**

(a) include 段（`#include <stdint.h>` 之后）追加 `#include "plat/plat_atomic.h"`。

(b) `GcHeap` 末尾（`bool gcPendingFull; ...` 之后、`} GcHeap;` 之前）追加字段：

```c
  // ---- T027 并发标记-清扫（old 区 major；spec §2 §6 §7 §10）----
  PlatAtomic phase;           // GcPhase；锁外读仅作屏障快路径/触发判定，写者持 GC 锁
  struct GcConcurrent* conc;  // GC 锁/条件变量/线程/灰队列（gc/gc_mark.h；首次 major 惰性分配，NULL = 从未启动）
  size_t oldFree;             // old 块 free-list 空闲字节：oldActive = oldBytes − oldFree + slabBytes
  size_t fullFloor;           // 首轮 pacer 下限（MS_GC_FULL_FLOOR；缺省 MS_GC_FULL_FLOOR）
  bool forceGc;               // 诊断开关：env MS_FORCE_GC——每安全点强制 full
  bool gcThreadOff;           // GC 线程停用：mutator 自行标记（单测确定性 / 线程创建失败降级）
  struct GcBlock *partialBlocks;                              // 有空闲段的已清扫块链（nextPartial）
  struct GcBlock *sweepTail, *sweepCursor, *sweepPrev, *sweepPermCursor;  // 清扫快照与游标
  struct GcSlabArena* sweepArena;                             // slab 清扫游标（配合 sweepPool）
  ms_u8* sweepEnd;            // 尾块清扫上界（STW#2 时的 bump：之后分配的对象不被扫到）
  struct GcBlock** releasedBlocks;  // 已摘链待释放块表（死 large / 整块空闲；finalize 释放——清扫器不改写区间注册表）
  int32_t releasedCount, releasedCap;
  int32_t sweepPool;          // slab 清扫游标（池下标）
  ms_u64 cycleNo;             // 周期号（slab arena sweptCycle 判据）
  ms_u64 stw1Ns[64];          // STW#1 耗时样本环（µs）
  int32_t stw1Count;
  ms_u64 stw2Ns[64];          // STW#2 耗时样本环（µs）
  int32_t stw2Count;
  ms_u64 assistCount, assistNs, assistBytes;  // mutator assist 次数 / 累计耗时 ns / 累计扫描字节
  ms_u64 sweepNs;             // 清扫累计耗时 ns
  ms_u64 majorLiveBytes;      // 最近周期finalize 时 old 存活（oldBytes − oldFree + slabBytes）
```

(c) `} GcHeap;` 之后追加：

```c
// T027 major 周期阶段（spec §2）：OFF → STW#1 → MARKING → STW#2 → SWEEPING → SWEEP_DONE → OFF
typedef enum { GC_PHASE_OFF = 0, GC_PHASE_MARKING, GC_PHASE_SWEEPING, GC_PHASE_SWEEP_DONE } GcPhase;

static inline GcPhase gcPhaseLoad(const GcHeap* heap) {
  return (GcPhase)platAtomicLoad(&heap->phase, memory_order_acquire);
}
static inline bool gcIsMarking(const GcHeap* heap) { return gcPhaseLoad(heap) == GC_PHASE_MARKING; }

// old 侧诞生色（spec §5）：MARKING 期诞生即黑且本周期不扫描（构造直填豁免）；其余白
static inline ms_u8 gcBornFlags(const GcHeap* heap) {
  return heap->conc != NULL && gcIsMarking(heap) ? MS_OBJ_MARK : 0;
}
```

- [x] **Step 1.6: 实现——`src/gc/gc.c` init/free、`src/plat/plat_thread.h/.c`、CMake**

`gcHeapInit`（`heap->gcPendingFull = false;` 之后）追加；`gcHeapFree` 末尾把 `phase/conc/partialBlocks/deadLarge`
复位（`platAtomicInit(&heap->phase, GC_PHASE_OFF)`、三指针置 NULL、`free(heap->releasedBlocks)`、计数值清零）。
`gcMinor` 中 `MS_GC_FULL_FLOOR` 的两处引用（gc_young.c:280）改为 `heap->fullFloor`。

```c
  platAtomicInit(&heap->phase, GC_PHASE_OFF);  // T027：major 周期阶段
  heap->conc = NULL;                           // 首次 major 惰性分配
  heap->oldFree = 0;
  heap->fullFloor = MS_GC_FULL_FLOOR;          // 首轮 pacer 下限；env 十进制字节可覆盖
  const char* floorEnv = getenv("MS_GC_FULL_FLOOR");
  if (floorEnv != NULL && floorEnv[0] != '-') {  // 负数/溢出/尾随垃圾/0 一律回落缺省
    char* end = NULL;
    errno = 0;
    unsigned long long floorBytes = strtoull(floorEnv, &end, 10);
    if (errno == 0 && end != floorEnv && *end == '\0' && floorBytes > 0) {
      heap->fullFloor = (size_t)floorBytes;
    }
  }
  const char* forceEnv = getenv("MS_FORCE_GC");  // 诊断开关：非空置位——每安全点强制 full
  heap->forceGc = forceEnv != NULL && forceEnv[0] != '\0';
  heap->gcThreadOff = false;
  heap->partialBlocks = NULL;
  heap->sweepTail = heap->sweepCursor = heap->sweepPrev = heap->sweepPermCursor = NULL;
  heap->sweepArena = NULL;
  heap->sweepEnd = NULL;
  heap->releasedBlocks = NULL;
  heap->releasedCount = heap->releasedCap = 0;
  heap->sweepPool = 0;
  heap->cycleNo = 0;
  memset(heap->stw1Ns, 0, sizeof(heap->stw1Ns));
  memset(heap->stw2Ns, 0, sizeof(heap->stw2Ns));
  heap->stw1Count = heap->stw2Count = 0;
  heap->assistCount = heap->assistNs = heap->assistBytes = 0;
  heap->sweepNs = 0;
  heap->majorLiveBytes = 0;
```

`plat_thread.h`（`platThreadDestroy` 声明之后）与 `plat_thread.c`（Win32 段 `platThreadDestroy` 之后、POSIX 段同名函数之后）：

```c
void platThreadYield(void);  // 让出处理器一次（GC 线程步间退让；无就绪线程时立即返回）
```
```c
void platThreadYield(void) { SwitchToThread(); }            // Win32 段
void platThreadYield(void) { sched_yield(); }               // POSIX 段（文件顶 #include <sched.h>）
```

`CMakeLists.txt`（`# T026：young 双半空间 Cheney minor GC` 的 `target_sources` 行之后）：

```cmake
target_link_libraries(ms_gc PUBLIC ms_plat)  # T027：GC 线程/互斥/单调时钟（gc_mark.c）
target_sources(ms_gc PRIVATE src/gc/gc_stats.c)  # T027：统计埋点（STW 样本环/分位）
```

- [x] **Step 1.7: 跑测通过**

Run: `cmake --preset debug; cmake --build build; ctest --test-dir build -R "gc_mark|gc_young" --output-on-failure`
Expected: `gc_mark` 4 用例 PASS（`all tests passed`）；`gc_young` PASS（`gcMinorPercentile` 委托后行为不变）。
若 MSVC 报 `<stdatomic.h>` 相关错误：确认 `cmake/CompilerWarnings.cmake` 的 `/experimental:c11atomics` 生效后重试；
仍失败则停下上报（勿改用非原子字段绕过）。

- [x] **Step 1.8: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure`
Expected: `100% tests passed, 0 tests failed out of 197`
Commit: `✨ feat(gc): major cycle phase, stats ring extraction and pacer floor env`

- [x] **Step 1.9: 审查后返工**（Task 1 两段审查通过的后续提交；内容已并入上方 Step 1.1/1.4/1.6 的最终代码）

范围仅三项：(1) `gcRingPercentile` 入口加 `MS_ASSERT(count <= 64)`；(2) `fullFloorEnv` 补负数/尾随垃圾/溢出三个拒绝分支；
(3) `gcMinor` 采样改走 `gcStatSample`（修 T026 环满后恒写 slot 0 的缺陷），`minorNsCount` 改 `int32_t`。
(3) 先写失败测试（`test_gc_mark.c` 头文件追加 `#include "gc/gc_young.h"`；用例表追加 `minorRingKeepsRecent`；
旧实现下 `minorNs[0]` 是最新样本、`minorNs[62]`/`minorNs[63]` 仍是哨兵，三条断言必红）：

```c
TEST(minorRingKeepsRecent) {  // 回归：minor 采样环满后最新样本居尾（T026 缺陷：count 封顶后恒写 slot 0）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  for (int32_t i = 0; i < 64; i++) {  // 白盒预置：环满 + 哨兵（远大于一次空 minor 的耗时）
    h->minorNs[i] = (ms_u64)(100000 + i);
  }
  h->minorNsCount = 64;
  gcMinor(&vm);
  EXPECT_EQ(ctx, 64, (long long)h->minorNsCount);
  EXPECT_EQ(ctx, 100001, (long long)h->minorNs[0]);  // 最旧哨兵被淘汰，其余前移
  EXPECT_EQ(ctx, 100063, (long long)h->minorNs[62]);
  EXPECT(ctx, h->minorNs[63] < 100000);             // 最新样本居尾
  msVmFree(&vm);
}
```

审查中未采纳的建议（记录以免重复提出）：`pct` 越界防御（头文件已声明前置条件）、三份 env 解析样板去重（既有模式的重构，
超出任务范围）、`gcHeapFree` 统计字段复位（堆生命周期终结，零实害）。

Run: `cmake --build build; ctest --test-dir build --output-on-failure`
Expected: `100% tests passed, 0 tests failed out of 197`（`gc: minor p50/p99` 无 golden 数值依赖：`young_churn.err` 仅 `gc: minor=` 针串）
Commit: `🔧 fix(gc): minor pause sampling shares the stats ring; ring bound assert and env guard tests`

---

## Task 2: 混合写屏障 API 重构与挂点迁移（行为等价）

把"写在后、仅标卡"的旧屏障换成"执行写入"的 `msWriteBarrier(vm, host, slot, newVal)`，新增删除屏障
`gcWriteBarrierRemove` 与结构性变更锁桩 `gcWriteBarrierLock/Unlock`；本任务阶段 `phase` 恒 OFF，
对外行为与 T026 完全一致（全量回归即验证网）。慢路径/锁在本任务为桩，Task 4（置色）/Task 5（持锁）填实。

**Files:**
- Modify: `src/gc/gc.h`（屏障）、`src/gc/gc.c`（桩）、`src/obj/obj_list.c/.h`、`obj_map.c/.h`、`obj_set.c/.h`、`shape.c`、
  `src/vm/call.c`、`dunder.c`、`list_methods.c`、`map_methods.c`、`set_methods.c`、`vm.c`（STORE_UPVAL）
- Test: `tests/unit/test_gc_mark.c`（+2 用例）、`tests/unit/test_gc_young.c`（3 处旧签名调用适配）、
  `tests/unit/test_obj_list.c`、`test_obj_map.c`、`test_builtins.c`（签名变更调用点加 `&vm`）

- [x] **Step 2.1: 写失败测试**（`test_gc_mark.c` 追加；头文件追加 `#include "gc/card_table.h"`、`#include "gc/gc_old.h"`、
  `#include "obj/obj_list.h"`、`#include "obj/obj_string.h"`；`main` 用例表追加 `barrierWritesSlotAndCards, lockStubsIdle`）

```c
TEST(barrierWritesSlotAndCards) {  // 新屏障：执行写入；非 young 宿主 + young 值标宿主卡；阶段 OFF 不置色
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsValue slot = msValueNil();
  msWriteBarrier(&vm, NULL, &slot, msValueInt(7));  // 无宿主：仅写入
  EXPECT(ctx, slot.kind == MS_VAL_I64 && slot.as.i == 7);
  MsObjString* s = msObjStringNew(&vm, "v", 1);  // young 串（值）
  EXPECT(ctx, s != NULL);
  size_t listSize16 = (sizeof(MsObjList) + 15) & ~(size_t)15;
  MsObjList* oldList = (MsObjList*)gcOldAlloc(&vm, listSize16);  // 白盒 old 宿主（test_gc_young 同款直构）
  oldList->head.type = MS_OBJ_LIST;
  oldList->items = NULL;
  oldList->count = 0;
  oldList->cap = 0;
  oldList->version = 0;
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  vm.stack[0] = msValueObj(&oldList->head);
  MsValue sv = msValueObj(&s->head);
  EXPECT(ctx, msObjListPush(&vm, oldList, sv));  // push 经屏障写槽
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));  // T026 标卡规则保持
  EXPECT(ctx, oldList->items[0].as.obj == &s->head);
  MsValue removed = msValueNil();
  EXPECT(ctx, msObjListRemoveAt(&vm, oldList, 0, &removed));  // 移除路径经删除屏障（桩）
  EXPECT(ctx, removed.as.obj == &s->head && oldList->count == 0);
  EXPECT_EQ(ctx, 0, (int)(removed.as.obj->flags & MS_OBJ_MARK));  // 阶段 OFF：不置色
  msVmFree(&vm);
}

TEST(lockStubsIdle) {  // 结构性变更锁桩：无并发基础设施（conc == NULL）时为 no-op，成对调用安全
  MsVM vm;
  msVmInit(&vm);
  gcWriteBarrierLock(&vm);
  gcWriteBarrierUnlock(&vm);
  EXPECT(ctx, vm.heap->conc == NULL);
  msVmFree(&vm);
}
```

- [x] **Step 2.2: 确认失败**

Run: `cmake --build build 2>&1 | Select-String -Pattern "error" | Select-Object -First 8`
Expected: 编译错误（`msWriteBarrier` 形参数不符、`gcWriteBarrierLock`/`gcWriteBarrierRemove` 未声明）

- [x] **Step 2.3: 实现——`src/gc/gc.h` 屏障**（原 `msWriteBarrier` 内联，:111-124，整体替换）

```c
// T026 标卡规则（值屏障公共面）：newVal 为 young 且宿主非 young → 标宿主卡。
// 区间注册表仅由 mutator 改写（清扫器的除名推迟到 finalize），故锁内锁外皆可调用
static inline void gcCardMarkIfCross(GcHeap* h, MsObj* host, MsValue newVal) {
  if (newVal.kind == MS_VAL_OBJ && host != NULL && h->mode == GC_MARK &&
      gcIsYoung(h, newVal.as.obj) && !gcIsYoung(h, host)) {
    gcCardMark(h, host);
  }
}

// 混合写屏障慢路径与结构性变更锁：屏障执行写入——写入与 GC 线程扫描互斥，消除 MsValue（16 字节 tag+union）
// 撕裂读。慢路径与锁暂以桩居 gc.c，Task 4/5 迁入 gc/gc_mark.c 填实
void gcWriteBarrierSlow(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal);
void gcWriteBarrierRemoveSlow(MsVM* vm, MsValue* slot);
// 结构性变更（realloc/memmove/清零等）与 GC 扫描互斥：并发基础设施存在（heap->conc != NULL）即持 GC 锁。
// 加/解锁对同一稳定谓词求值（conc 仅在首次 major 置位、heapFree 清除），故无需回传加锁状态——
// 不存在"丢弃返回值 → 永久持锁"的误用类（MSVC 的 C 模式无法对丢弃返回值做编译期强制）
void gcWriteBarrierLock(MsVM* vm);
void gcWriteBarrierUnlock(MsVM* vm);

// 混合写屏障（T027，23-gc §4；spec §4）：执行写入 *slot = newVal，调用方不得另行写 *slot。
// MARKING 期：shade(旧值)（Yuasa 删除）+ shade(新值)（Dijkstra 插入）后写入；其余阶段沿用 T026 标卡
static inline void msWriteBarrier(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal) {
  GcHeap* h = vm->heap;
  if (h->conc != NULL && gcIsMarking(h)) {
    gcWriteBarrierSlow(vm, host, slot, newVal);
    return;
  }
  *slot = newVal;
  gcCardMarkIfCross(h, host, newVal);
}

// 删除屏障（spec §4）：槽即将脱离扫描面（count--/墓碑/clear）时对其旧值调用——MARKING 期 shade(旧值) 防失联。
// 协议：先把旧值拷入局部（或在结构变更前对仍在位的槽调用）→ 结构变更（锁区间内不得调用本函数）→ 对旧值置色。
// 置色晚于断链是安全的：清扫须待 mutator 停在回边安全点，而调用点处于 C 直线段中
static inline void gcWriteBarrierRemove(MsVM* vm, MsValue* slot) {
  GcHeap* h = vm->heap;
  if (h->conc != NULL && slot->kind == MS_VAL_OBJ && gcIsMarking(h)) {
    gcWriteBarrierRemoveSlow(vm, slot);
  }
}
```

- [x] **Step 2.4: 实现——`src/gc/gc.c` 桩**（`gcPinRegister` 之前；Task 4/5 迁入 `gc_mark.c` 填实）

```c
// T027 屏障慢路径/结构性变更锁：本任务阶段为桩（phase 恒 OFF 不可达）——Task 4（置色）/Task 5（持锁）实装
void gcWriteBarrierSlow(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal) {
  *slot = newVal;
  gcCardMarkIfCross(vm->heap, host, newVal);
}

void gcWriteBarrierRemoveSlow(MsVM* vm, MsValue* slot) {
  (void)vm;
  (void)slot;
}

void gcWriteBarrierLock(MsVM* vm) {
  (void)vm;  // 并发基础设施尚不存在（conc == NULL）：no-op
}

void gcWriteBarrierUnlock(MsVM* vm) {
  (void)vm;
}
```

- [x] **Step 2.5: 实现——`src/obj/obj_list.c/.h`**（下列函数整体替换；头文件声明同步签名）

```c
// 容量倍增（Push/Insert 共用；realloc 与 GC 扫描互斥）；失败 false 且列表不变。置于 msObjListPush 之前
static bool listGrow(MsVM* vm, MsObjList* list) {
  int32_t cap = list->cap == 0 ? 8 : list->cap * 2;
  gcWriteBarrierLock(vm);
  MsValue* items = realloc(list->items, sizeof(MsValue) * (size_t)cap);
  bool grown = items != NULL;
  if (grown) {
    list->items = items;
    list->cap = cap;
  }
  gcWriteBarrierUnlock(vm);
  return grown;
}

bool msObjListPush(MsVM* vm, MsObjList* list, MsValue v) {
  if (list->count == list->cap && !listGrow(vm, list)) {
    return false;  // 原块不动：列表保持不变
  }
  msWriteBarrier(vm, &list->head, &list->items[list->count], v);  // T027 混合写屏障（执行写入）
  list->count++;
  list->version++;  // 结构性修改（22 §4）
  return true;
}
```

```c
bool msObjListSet(MsVM* vm, MsObjList* list, ms_i64 i, MsValue v) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0 || i >= list->count) {
    return false;
  }
  // 原位替换非结构性：不 bump（22 §4 仅结构修改失效迭代器）
  msWriteBarrier(vm, &list->head, &list->items[i], v);
  return true;
}

bool msObjListInsert(MsVM* vm, MsObjList* list, ms_i64 i, MsValue v) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0) {
    i = 0;  // 越界钳位（Python insert 语义）
  }
  if (i > list->count) {
    i = list->count;
  }
  if (list->count == list->cap && !listGrow(vm, list)) {
    return false;
  }
  gcWriteBarrierLock(vm);  // T027：memmove 挪位与 GC 扫描互斥
  memmove(&list->items[i + 1], &list->items[i], sizeof(MsValue) * (size_t)(list->count - (int32_t)i));
  gcWriteBarrierUnlock(vm);
  msWriteBarrier(vm, &list->head, &list->items[i], v);
  list->count++;
  list->version++;
  return true;
}

bool msObjListRemoveAt(MsVM* vm, MsObjList* list, ms_i64 i, MsValue* out) {
  if (i < 0) {
    i += list->count;
  }
  if (i < 0 || i >= list->count) {
    return false;
  }
  int32_t at = (int32_t)i;
  *out = list->items[at];
  gcWriteBarrierLock(vm);  // T027：memmove 挪位与 GC 扫描互斥
  memmove(&list->items[at], &list->items[at + 1], sizeof(MsValue) * (size_t)(list->count - at - 1));
  list->count--;
  gcWriteBarrierUnlock(vm);
  gcWriteBarrierRemove(vm, out);  // 被移除值脱离扫描面（锁外置色：置色自身持锁）
  list->version++;
  return true;
}

void msObjListClear(MsVM* vm, MsObjList* list) {
  for (int32_t i = 0; i < list->count; i++) {
    gcWriteBarrierRemove(vm, &list->items[i]);  // T027 删除屏障：全部元素脱离扫描面
  }
  list->count = 0;  // 容量保留（复用免再分配）
  list->version++;
}

void msObjListReverse(MsVM* vm, MsObjList* list) {
  int32_t i = 0;
  int32_t j = list->count - 1;
  gcWriteBarrierLock(vm);  // T027：成对交换与 GC 扫描互斥（纯置换：无需置色）
  while (i < j) {
    MsValue t = list->items[i];
    list->items[i] = list->items[j];
    list->items[j] = t;
    i++;
    j--;
  }
  gcWriteBarrierUnlock(vm);
  list->version++;
}
```

```c
MsListSortResult msObjListSort(MsVM* vm, MsObjList* list) {
  int32_t n = list->count;
  if (n < 2) {
    return MS_LIST_SORT_OK;  // 无结构变化：不 bump
  }
  MsValue* tmp = malloc(sizeof(MsValue) * (size_t)n);  // 非 GC 分配点
  if (tmp == NULL) {
    return MS_LIST_SORT_OOM;
  }
  gcWriteBarrierLock(vm);  // T027：归并写回与 GC 扫描互斥（纯置换：无需置色）
  MsValue* src = list->items;
  MsValue* dst = tmp;
  MsListSortResult result = MS_LIST_SORT_OK;
  for (ms_i64 width = 1; width < n && result == MS_LIST_SORT_OK; width *= 2) {
    for (ms_i64 lo = 0; lo < n && result == MS_LIST_SORT_OK; lo += 2 * width) {  // 失败即停：同趟后续归并会覆写 result
      ms_i64 mid = lo + width < n ? lo + width : n;
      ms_i64 hi = lo + 2 * width < n ? lo + 2 * width : n;
      if (mid == hi) {
        memcpy(&dst[lo], &src[lo], sizeof(MsValue) * (size_t)(hi - lo));  // 尾段直通
        continue;
      }
      result = mergeHalves(dst, src, lo, mid, hi);
    }
    if (result != MS_LIST_SORT_OK) {
      break;  // 元素多重集不变（偶数趟 items 原序未动）；快照恢复归 T021 cmp 协议
    }
    MsValue* swap = src;
    src = dst;
    dst = swap;
  }
  if (result == MS_LIST_SORT_OK && src != list->items) {
    memcpy(list->items, src, sizeof(MsValue) * (size_t)n);
  }
  gcWriteBarrierUnlock(vm);
  free(tmp);
  if (result == MS_LIST_SORT_OK) {
    list->version++;
  }
  return result;
}
```

`obj_list.h` 声明同步（注释保留原意，追加"T027：vm 供删除屏障/扫描互斥"）：

```c
bool msObjListRemoveAt(MsVM* vm, MsObjList* list, ms_i64 i, MsValue* out);
void msObjListClear(MsVM* vm, MsObjList* list);
void msObjListReverse(MsVM* vm, MsObjList* list);
MsListSortResult msObjListSort(MsVM* vm, MsObjList* list);
```

- [x] **Step 2.6: 实现——`src/obj/obj_map.c/.h`、`obj_set.c/.h`**

`msMapRehash` 加 `vm` 首参：`calloc` 成功后 `gcWriteBarrierLock(vm);`（T027：槽数组搬迁与 seq 链走查互斥），
`m->version++` 后 `gcWriteBarrierUnlock(vm);` 再 `return true`。`msMapEnsureRoom`（:206）与 `msObjMapPut`（:251）
的调用改为 `msMapRehash(vm, m, ...)`。`msObjMapPut` 两处写点：

```c
      msWriteBarrier(vm, &m->head, &m->slots[hit].value, *value);  // 改值不动序、不虚增 usedCount（22 §4）
```
```c
      // 载荷先写后入链：扫描仅走 seq 链，不会读到未入链槽的陈旧载荷
      msWriteBarrier(vm, &m->head, &s->key, *key);
      msWriteBarrier(vm, &m->head, &s->value, *value);
```

```c
MsMapOp msObjMapRemove(MsVM* vm, MsObjMap* m, const MsValue* key, MsValue* outOld) {
  ms_i64 hit = 0;
  MsMapOp op = mapFind(m, key, &hit);
  if (op != MS_MAP_OK) {
    return op;
  }
  MsMapSlot* s = &m->slots[hit];
  MsValue oldKey = s->key;  // T027：墓碑载荷留存但脱离扫描面——先拷贝供删除屏障置色
  MsValue oldValue = s->value;
  if (outOld != NULL) {
    *outOld = oldValue;
  }
  s->state = MS_MSS_TOMBSTONE;  // 键值载荷留存（探测跳过；mark 仅走 seq 链不误标）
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
  m->liveCount--;  // usedCount 不减：墓碑仍占位（扩容依据）
  gcWriteBarrierRemove(vm, &oldKey);
  gcWriteBarrierRemove(vm, &oldValue);
  return MS_MAP_OK;
}

void msObjMapClear(MsVM* vm, MsObjMap* m) {
  for (ms_i64 cur = m->seqHead; cur >= 0; cur = m->slots[cur].seqNext) {  // T027 删除屏障：活条目脱离扫描面
    gcWriteBarrierRemove(vm, &m->slots[cur].key);
    gcWriteBarrierRemove(vm, &m->slots[cur].value);
  }
  gcWriteBarrierLock(vm);  // 与 GC 扫描互斥：清零中途被走查会沿零值 seq 链原地自旋
  if (m->slots != NULL) {
    memset(m->slots, 0, sizeof(MsMapSlot) * (size_t)m->cap);
  }
  m->liveCount = 0;
  m->usedCount = 0;
  m->seqHead = -1;
  m->seqTail = -1;
  m->version++;  // T022：清空即失效（防御；globals v1 无清空路径）
  gcWriteBarrierUnlock(vm);
}
```

`obj_map.h` / `obj_set.h` 声明同步；`obj_set.c` 两处委托加 `vm`：

```c
MsMapOp msObjMapRemove(MsVM* vm, MsObjMap* m, const MsValue* key, MsValue* outOld);  // outOld 可 NULL
bool msMapRehash(MsVM* vm, MsObjMap* m, int32_t newCap);
void msObjMapClear(MsVM* vm, MsObjMap* m);
MsMapOp msObjSetRemove(MsVM* vm, MsObjSet* st, const MsValue* v);
void msObjSetClear(MsVM* vm, MsObjSet* st);
```

- [x] **Step 2.7: 实现——其余挂点**（均为机械替换；行号为基线）

| 位置 | 改动 |
|------|------|
| `dunder.c:350` | `msMapRehash(vm, m, m->cap * 2)` |
| `dunder.c:316-317` | `msWriteBarrier(vm, &m->head, &m->slots[hit].value, *value);` |
| `dunder.c:327-343` REMOVE | 进入分支先 `MsValue oldKey = s->key; MsValue oldValue = s->value;`（`s` 已是 `&m->slots[hit]`），`outOld` 写 `oldValue`；墓碑与摘链不变；`m->liveCount--` 后加 `gcWriteBarrierRemove(vm, &oldKey); gcWriteBarrierRemove(vm, &oldValue);` |
| `dunder.c:355-360` | `MsMapSlot* s = &m->slots[insert];` 后改为先 `msWriteBarrier(vm, &m->head, &s->key, *key); msWriteBarrier(vm, &m->head, &s->value, *value);` 再写 hash/state/seq 链 |
| `shape.c:53-54` | `msWriteBarrier(vm, &inst->head, &inst->inline_[slot], vm->stack[base + 1]);` |
| `shape.c:75-77` | `msWriteBarrier(vm, &inst->overflow->head, &inst->overflow->items[oi], vm->stack[base + 1]);` |
| `call.c:134-136` | 见下 |
| `vm.c:940` | 见下 |
| `list_methods.c:89/140/149/158/171` | `msObjListRemoveAt(vm, ...)`、`msObjListClear(vm, ...)`、`msObjListReverse(vm, ...)`、`msObjListSort(vm, ...)` |
| `map_methods.c:111`、`set_methods.c:94` | `msObjMapClear(vm, ...)`、`msObjSetClear(vm, ...)` |

`call.c` upvalue 闭合（先取栈槽值再改 location）：

```c
    MsObjUpvalue* u = vm->openUpvalues;
    MsValue v = *u->location;
    u->location = &u->closed;
    msWriteBarrier(vm, &u->head, &u->closed, v);  // T027 混合写屏障：闭合 = slab 对象槽写入
```

`vm.c` `OP_STORE_UPVAL`（:940 一行 `*cl->upvalues[idx]->location = pop(vm);` 替换）——已闭合 upvalue 的 `closed`
是已发布 slab 对象的槽（T026 仅覆盖闭合瞬间，此写点漏屏障）：

```c
        MsObjUpvalue* u = cl->upvalues[idx];
        MsValue v = pop(vm);
        if (u->location == &u->closed) {
          msWriteBarrier(vm, &u->head, &u->closed, v);  // T027：闭合 upvalue 值写经混合屏障
        } else {
          *u->location = v;  // 开放：VM 栈槽（root 面，无需屏障）
        }
        NEXT();
```

既有测试调用点适配（签名加 `&vm`，各用例 VM 变量名以实际为准）：`test_obj_list.c:133/135/136/139/155/234/241`、
`test_obj_map.c:101/197/261/463/465`、`test_builtins.c:215`。`test_gc_young.c` 两处旧 3 参屏障：

```c
TEST(barrierCardMark) {  // 白盒：young 伪对象 + perm 宿主 → 卡置位/幂等/清表；nil 值跳过；屏障执行写入
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* youngFake = (MsObj*)h->youngBump;  // 手工在 young 活跃区落一个伪对象（仅地址语义参与判定）
  youngFake->type = MS_OBJ_STRING;
  youngFake->flags = 0;
  youngFake->size = 64;
  h->youngBump += 64;
  MsObj* perm = gcPermAlloc(&vm, MS_OBJ_SHAPE, sizeof(MsShape));
  MsValue slot = msValueNil();
  msWriteBarrier(&vm, perm, &slot, msValueNil());  // 非 OBJ 值：跳过
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, youngFake, &slot, msValueObj(youngFake));  // young 宿主：跳过
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, &slot, msValueObj(youngFake));  // perm 宿主 + young 值：标卡
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, &slot, msValueObj(youngFake));  // 幂等：同卡重复标不增
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  gcCardsClear(h);
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  // （以下"区间注册表覆盖"段至函数末尾原样保留）
```

`fullKeepsCardsConsistent` 的 `msWriteBarrier(&vm, &permHost->head, msValueObj(&youngVal->head));` 改为
`MsValue cardSlot = msValueNil(); msWriteBarrier(&vm, &permHost->head, &cardSlot, msValueObj(&youngVal->head));`。

- [x] **Step 2.8: 跑测通过**

Run: `cmake --build build; ctest --test-dir build -R "gc_mark|gc_young|obj_list|obj_map|builtins" --output-on-failure`
Expected: 全部 PASS（`gc_mark` 7 用例 = Task 1 的 5 个 + 本任务 2 个）

（实现期修正：`msObjListSort` 内层循环须"失败即停"——上方代码已含；回归断言落在 `tests/unit/test_obj_list.c`
的 `listSortStableAndTyped`：混型 list 排序须返回 `MS_LIST_SORT_TYPE` 且原序保持。）

- [x] **Step 2.9: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure`
Expected: `100% tests passed, 0 tests failed out of 197`（行为等价重构：无新测试程序）
Commit: `♻️ refactor(gc): barrier performs the write; deletion barrier and structural lock seams`

- [x] **Step 2.10: 审查后返工**（Task 2 两段审查通过的后续提交；`gc.h` 注释的最终措辞已并入 Step 2.3/2.4）

返工 ①（已完成，提交 `🔧 fix(gc): must-check lock acquisition; barrier contract comments and sort regression assertion`）：
注释修正（`shape.c`、`dunder.c`、`obj_list.h` 的"T026 写屏障"标签 → "T027 混合写屏障（执行写入）"；`dunder.c` 新槽路径补
"载荷先写后入链"；`gc.h` 契约注释）；排序回归补"原序保持"断言；`barrierWritesSlotAndCards` 的 `malloc` 后加 `MS_ASSERT`；
并尝试以 `MS_MUST_CHECK` 宏强制 `bool gcWriteBarrierLock` 的返回值被消费。

返工 ②（**锁 API 去状态化**——控制者裁决，spec §4 实现期裁决）：返工 ① 实证 MSVC 在 C 模式 `/W4 /WX` 下**无法**对
"丢弃返回值"做编译期强制（SAL `_Check_return_`、`__declspec(_Check_return_)`、`/w46031`、`/sdl` 均静默，仅 `/analyze` 可）。
与其给全库开 `/analyze`，不如从构造上消除这个误用类：`gcWriteBarrierLock/Unlock` 改为 `void`，对**稳定谓词**
`heap->conc != NULL` 求值（`conc` 仅在首次 major 置位、heapFree 清除，加/解锁之间不可能变化），无需回传加锁状态。

1. `gc.h` 声明与注释按 Step 2.3；`gc.c` 桩按 Step 2.4
2. 全部调用点（`obj_list.c` 的 `listGrow`/`Insert`/`RemoveAt`/`Reverse`/`Sort`、`obj_map.c` 的 `msMapRehash`/`msObjMapClear`）
   去掉 `bool lk =` 与 `Unlock(vm, lk)` 的第二实参；代码见 Step 2.5/2.6（已同步）
3. `lockStubsIdle` 按 Step 2.1 改写（成对调用安全、`conc == NULL`）
4. **删除**返工 ① 加进 `src/common/common.h` 的 `MS_MUST_CHECK` 宏及其标注（已无使用者——本任务引入、本任务移除）

审查中未采纳的建议（记录以免重复提出）：`obj_list.h` 逐函数注释精确化、`msObjListReserve` 构造期纪律注释（均非本任务函数的
可读性打磨）；MSVC `/analyze` + C6031 规则集（UCRT/SDK 头中带 SAL `_Check_return_` 的函数很多，全库误报面未经验证，
且已被第 ② 项取代）；"锁区间内不得调屏障"的可执行检查 → 已由 Task 4 的可重入 GC 锁取代（自死锁面消除）。

Run: `cmake --build build --clean-first; ctest --test-dir build --output-on-failure`
Expected: `100% tests passed, 0 tests failed out of 197`
Commit: `♻️ refactor(gc): phase-independent structural lock removes lock-state plumbing`

---

## Task 3: free-list 分配器与块清扫

old 块获得地址有序 free-list；`gcSweepBegin/Step/Finalize` 骨架（本任务只含 old 块与 large 块，perm 清位与 slab
清理由 Task 4 接入 `gcSweepStep`）；`gcOldAlloc` 慢路径先取 free-list。此时尚无 major 周期，`gcSweepStep` 由单测直接驱动。

**Files:**
- Create: `src/gc/gc_sweep.h/.c`
- Modify: `src/gc/gc_old.c/.h`（`GcBlock` 字段、分配路径、`live` 字段删除）、`src/gc/gc.h`（`MS_OBJ_FREE` 在 obj.h）、
  `src/obj/obj.h`（`MS_OBJ_FREE`）、`src/gc/gc.c`（`blocksFreeData` 跳过空闲节点）、`src/gc/gc_young.c`
  （`gcScanRemembered` 跳过空闲节点）、`CMakeLists.txt`
- Test: `tests/unit/test_gc_mark.c`（+2 用例）

- [x] **Step 3.1: 写失败测试**（头文件追加 `#include "gc/gc_sweep.h"`；用例表追加 `freeListReuseAfterSweep, sweepReleasesDeadLarge`）

```c
// old 块直构 list 载荷（白盒：绕过 young 路由，确定性落在 old 链）
static MsObjList* oldListRaw(MsVM* vm) {
  MsObjList* list = (MsObjList*)gcOldAlloc(vm, (sizeof(MsObjList) + 15) & ~(size_t)15);
  list->head.type = MS_OBJ_LIST;
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
  list->version = 0;
  return list;
}

TEST(freeListReuseAfterSweep) {  // 清扫：白回收（freeFn 释放 items）、黑同址保留、空闲段入 free-list 且可同址复用
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObjList* dead = oldListRaw(&vm);
  MsObjList* live = oldListRaw(&vm);
  MsObjList* tail = oldListRaw(&vm);
  EXPECT(ctx, msObjListPush(&vm, dead, msValueInt(1)));  // 死者持外部数组：清扫须 freeFn 释放（ASan 门禁）
  live->head.flags = MS_OBJ_MARK;  // 白盒置色：清扫只认 MARK 位
  tail->head.flags = MS_OBJ_MARK;
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  gcConcurrentEnsure(&vm);  // 清扫以 GC 锁为前提：先建并发基础设施（本任务无周期、无线程）
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 2, (long long)h->oldCount);            // 白回收出账
  EXPECT(ctx, h->oldFree >= dead->head.size);           // 死者占位成为空闲段
  EXPECT_EQ(ctx, 0, (int)(live->head.flags & MS_OBJ_MARK));  // 黑者清位（下轮可重新置色）
  MsObjList* again = oldListRaw(&vm);                   // 尾块有余量 → 仍走 bump（free-list 留待尾块满后复用）
  EXPECT(ctx, again != NULL);
  MsObj* taken = gcFreeListTake(h, dead->head.size);    // 直接取用：命中死者原址
  EXPECT(ctx, taken == &dead->head);
  msVmFree(&vm);  // gcHeapFree 内部 gcConcurrentFree
}
```

```c
TEST(sweepReleasesDeadLarge) {  // 死 large 块：清扫摘链入待释放表；finalize 释放整块（oldBytes 回落、区间除名）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  MsObj* big = gcLargeAlloc(&vm, 40 * 1024);
  big->type = MS_OBJ_STRING;  // 单块类型（无 freeFn）
  ms_u8* bigAddr = (ms_u8*)big;
  size_t before = h->oldBytes;
  gcSweepBegin(&vm);
  int32_t steps = 0;
  while (gcSweepStep(&vm)) {
    steps++;
  }
  EXPECT(ctx, steps >= 1);
  EXPECT_EQ(ctx, 1, (long long)h->releasedCount);  // 摘链但尚未释放（清扫器不改写区间注册表）
  EXPECT(ctx, gcRangeFind(h, bigAddr) != NULL);
  gcSweepFinalize(&vm);
  EXPECT(ctx, h->oldBytes < before);
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);
  EXPECT(ctx, gcRangeFind(h, bigAddr) == NULL);
  msVmFree(&vm);
}
```

- [x] **Step 3.2: 确认失败**

Run: `cmake --build build 2>&1 | Select-String -Pattern "error" | Select-Object -First 8`
Expected: 编译错误 `cannot open include file: 'gc/gc_sweep.h'`

- [x] **Step 3.3: 实现——并发基础设施 `src/gc/gc_mark.h/.c`（新建；本任务只含锁与分配，Task 4/5 追加）**

`src/obj/obj.h`（`MS_OBJ_FORWARDED` 之后）追加：

```c
#define MS_OBJ_FREE ((ms_u8)(1u << 5))       // old 块 free-list 空闲节点（T027，spec §7）：头即节点，size 为段长、next 为后继
```

`gc_sweep.h`（新建）:

```c
// sweep（T027，23-gc §4 阶段 4；spec §7）：old 块逐块清扫入 free-list、死 large 块摘链待释放、
// perm 清标记位、slab arena 回池；分配慢路径惰性 assist；finalize 释放并重算 heapGoal
#ifndef INCLUDE_MS_GC_GC_SWEEP_H_
#define INCLUDE_MS_GC_GC_SWEEP_H_

#include "gc/gc.h"

#define GC_SWEEP_ASSIST_MAX 8  // 分配慢路径单次至多 assist 的清扫步数（gc_old.c 消费）

void gcSweepBegin(MsVM* vm);     // 持锁调用：清扫快照（尾块/bump 上界）与游标复位；上一周期须已 finalize（断言）
bool gcSweepStep(MsVM* vm);      // 持锁调用：清扫一步（一个 old/perm 块或一个 slab arena）；false = 本周期清扫完
void gcSweepFinalize(MsVM* vm);  // mutator：释放待释放块 + 重算 heapGoal + 阶段 → OFF。内部自取 GC 锁——
                                 // 本任务阶段调用方不得持锁（互斥量不可重入；Task 4 起锁可重入）
MsObj* gcFreeListTake(GcHeap* heap, size_t size16);  // 持锁调用：partialBlocks 首次适应；余量 < 32B 则整段授予
                                                     //（返回对象的 size 可大于请求——调用方须以 obj->size 为准）
void gcSealTailResidual(GcHeap* heap);               // 持锁调用：尾块即将被追加的新块超越之前封口（余量成空闲节点）
size_t gcOldActive(const GcHeap* heap);              // oldBytes − oldFree + slabBytes

#endif  // INCLUDE_MS_GC_GC_SWEEP_H_
```

`gc_mark.h`（新建）:

```c
// 并发标记 major（T027，23-gc §4 §6 §8）：GC 锁/条件变量/GC 线程/灰队列状态与周期控制接口。
// 互斥模型见 docs/superpowers/specs/2026-11-26-t027-concurrent-mark-design.md §3
#ifndef INCLUDE_MS_GC_GC_MARK_H_
#define INCLUDE_MS_GC_GC_MARK_H_

#include <stdbool.h>

#include "plat/plat_thread.h"
#include "gc/gc.h"

// GcHeap::conc：首次 major 惰性分配（gcConcurrentEnsure），gcHeapFree 首步释放（gcConcurrentFree）
typedef struct GcConcurrent {
  PlatMutex lock;     // GC 锁：GC 线程每步（一批对象/一块）全程持有；mutator 屏障写/结构性变更/minor/STW 持有
  PlatCond wake;      // GC 线程休眠/唤醒
  PlatThread* thread; // GC 标记线程（惰性创建；NULL = 未创建）
  bool threadTried;   // 已尝试创建线程（失败 → heap->gcThreadOff 降级，不再重试）
  bool exit;          // 退出请求（gcHeapFree）
  bool markIdle;      // GC 线程已排空灰队列：终止握手请求（mutator 下一安全点执行 STW#2）
  MsObj** gray;       // 标记 worklist（与 minor 的 heap->gray 分离）
  int32_t grayCount, grayCap;
  ms_u64 markScannedBytes;  // 本周期已扫描字节（assist 配额依据）
  ms_u64 markTotalEst;      // 本周期标记量估计（STW#1 时 oldActive + 周期内 old 分配）
  ms_u64 assistDebt;        // 未偿还 assist 欠账字节
  ms_u64 lastStw1Ns;        // 最近 STW#1 耗时（majorNs 累计用）
  int32_t stw2Aborts;       // STW#2 连续放弃次数
  bool validating;          // gcDebugValidateMarks 进行中（gcMarkSlot 改走访问队列）
  MsObj** visit;            // 校验访问队列
  int32_t visitCount, visitCap;
} GcConcurrent;

void gcLock(MsVM* vm);                // 持 GC 锁（conc 须存在）
void gcUnlock(MsVM* vm);
bool gcLockIfActive(MsVM* vm);        // conc 存在即加锁并返回 true（分配慢路径用）
void gcUnlockIfActive(MsVM* vm, bool locked);
void gcConcurrentEnsure(MsVM* vm);    // 惰性分配 conc + 锁/条件变量
void gcConcurrentFree(GcHeap* heap);  // 停线程（Task 5）并释放；幂等

#endif  // INCLUDE_MS_GC_GC_MARK_H_
```

`gc_mark.c`（新建；Task 3 版本——仅锁与基础设施）:

```c
// 并发标记 major（T027）：GC 锁与并发基础设施；三色置色/STW/assist（Task 4）与 GC 线程（Task 5）随后落入。
// 互斥模型（spec §3）：GC 线程每步持锁，单对象扫描中途不释放；mutator 的屏障写、结构性变更、minor、STW 持锁
#include "gc/gc_mark.h"

#include <stdlib.h>

#include "common/common.h"

void gcLock(MsVM* vm) {
  MS_ASSERT(vm->heap->conc != NULL);
  platMutexLock(&vm->heap->conc->lock);
}

void gcUnlock(MsVM* vm) {
  MS_ASSERT(vm->heap->conc != NULL);
  platMutexUnlock(&vm->heap->conc->lock);
}

bool gcLockIfActive(MsVM* vm) {
  if (vm->heap->conc == NULL) {
    return false;
  }
  gcLock(vm);
  return true;
}

void gcUnlockIfActive(MsVM* vm, bool locked) {
  if (locked) {
    gcUnlock(vm);
  }
}

void gcConcurrentEnsure(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->conc != NULL) {
    return;
  }
  GcConcurrent* c = calloc(1, sizeof(GcConcurrent));
  MS_ASSERT(c != NULL);
  platMutexInit(&c->lock);
  platCondInit(&c->wake);
  heap->conc = c;
}

void gcConcurrentFree(GcHeap* heap) {  // gcHeapFree 首步：先停线程再释放堆
  GcConcurrent* c = heap->conc;
  if (c == NULL) {
    return;
  }
  if (c->thread != NULL) {
    platMutexLock(&c->lock);
    c->exit = true;
    platCondSignal(&c->wake);
    platMutexUnlock(&c->lock);
    platThreadJoin(c->thread);
    platThreadDestroy(c->thread);
    c->thread = NULL;
  }
  platCondDestroy(&c->wake);
  platMutexDestroy(&c->lock);
  free(c->gray);
  free(c->visit);
  free(c);
  heap->conc = NULL;
}
```

- [x] **Step 3.4: 实现——`src/gc/gc_sweep.c`（新建；本任务含 old/large 块与 finalize）**

```c
// sweep 实现（T027，23-gc §4 阶段 4；spec §7）
#include "gc/gc_sweep.h"

#include <stdlib.h>

#include "plat/plat_time.h"

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"

#define GC_FREE_MIN ((size_t)32)  // 空闲段可分裂余量下限（不足则整段授予）

size_t gcOldActive(const GcHeap* heap) {
  return heap->oldBytes - heap->oldFree + heap->slabBytes;
}

void gcSweepBegin(MsVM* vm) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(heap->sweepCursor == NULL && heap->releasedCount == 0);  // 上一周期已 finalize（否则待释放块被丢弃）
  heap->cycleNo++;
  heap->sweepTail = heap->oldTail;  // 清扫范围：old 链头至 STW#2 时的尾块（之后新建的块不被扫到）
  heap->sweepEnd = heap->oldTail != NULL ? heap->oldTail->bump : NULL;  // 尾块上界：其后对象为白且不扫
  heap->sweepCursor = heap->oldBlocks;
  heap->sweepPrev = NULL;
  heap->partialBlocks = NULL;  // free-list 随逐块清扫重建
  heap->releasedCount = 0;
  heap->sweepStartNs = platTimeMonotonicNs();
}
```

```c
// 死 large 块：记账后摘链入待释放表（真正 free 与区间除名推迟到 finalize——mutator 的 gcCardMark 无锁读区间注册表，
// 清扫器不得改写它）；返回 false = 已摘链
static bool sweepLarge(GcHeap* heap, GcBlock* blk) {
  MsObj* obj = (MsObj*)blk->base;
  if (obj->flags & MS_OBJ_MARK) {
    obj->flags &= (ms_u8)~MS_OBJ_MARK;
    return true;  // 幸存块仍在链上（调用方须据此推进 sweepPrev，否则其后继摘链会把它一并跳过）
  }
  gcFreeData(obj);
  heap->oldCount--;
  heap->oldBytes -= (size_t)(blk->bump - blk->base);
  if (heap->sweepPrev != NULL) {
    heap->sweepPrev->next = blk->next;
  } else {
    heap->oldBlocks = blk->next;
  }
  if (heap->oldTail == blk) {
    heap->oldTail = heap->sweepPrev;
  }
  blk->next = NULL;
  MS_ARRAY_PUSH(heap->releasedBlocks, heap->releasedCount, heap->releasedCap, blk);
  return false;
}

// 常规块清扫；返回 false = 整块空闲且非当前尾块（已摘链释放）。
// 已置色 → 清 MARK；未置色非空闲 → freeFn 后并入空闲段；相邻空闲段合并（段首 size 累加，中间节点头不再被步进）
static bool sweepRegular(GcHeap* heap, GcBlock* blk) {
  ms_u8* end = blk->bump;
  if (blk == heap->sweepTail && heap->sweepEnd < end) {
    end = heap->sweepEnd;
  }
  heap->oldFree -= blk->freeBytes;  // 上轮 free-list 随重建作废
  blk->freeHead = NULL;
  blk->freeBytes = 0;
  MsObj** link = &blk->freeHead;
  MsObj* run = NULL;
  bool hasLive = false;
  for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < end; obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    if ((obj->flags & MS_OBJ_FREE) == 0) {
      if (obj->flags & MS_OBJ_MARK) {
        obj->flags &= (ms_u8)~MS_OBJ_MARK;
        hasLive = true;
        run = NULL;
        continue;
      }
      gcFreeData(obj);  // 死对象：释放外部数组（list items / map slots / 协程栈）
      heap->oldCount--;
      blk->objCount--;
      obj->flags = MS_OBJ_FREE;
      obj->type = 0xFF;
    }
    if (run == NULL) {
      *link = obj;
      link = &obj->next;
      run = obj;
    } else {
      run->size += obj->size;
    }
  }
  // 仅 [base, end) 内的死对象成段。被超越的尾块余量不在此处理：尾块被追加超越时已"封口"
  //（gcSealTailResidual：余量成正常空闲节点且 bump = limit，节点恒在 [base, bump) 内——走查协议得以成立）
  *link = NULL;
  for (MsObj* node = blk->freeHead; node != NULL; node = node->next) {
    blk->freeBytes += node->size;
  }
  // 整块空闲且无 STW#2 后诞生对象：摘链入待释放表（尾块保留为 bump 区；内存与区间除名归 finalize）
  if (!hasLive && end == blk->bump && blk != heap->oldTail) {
    if (heap->sweepPrev != NULL) {
      heap->sweepPrev->next = blk->next;
    } else {
      heap->oldBlocks = blk->next;
    }
    heap->oldBytes -= (size_t)(blk->bump - blk->base);
    blk->next = NULL;
    MS_ARRAY_PUSH(heap->releasedBlocks, heap->releasedCount, heap->releasedCap, blk);
    return false;
  }
  if (blk->freeBytes > 0) {
    blk->nextPartial = heap->partialBlocks;
    heap->partialBlocks = blk;
    heap->oldFree += blk->freeBytes;
  }
  return true;
}
```

```c
bool gcSweepStep(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->sweepCursor != NULL) {
    GcBlock* blk = heap->sweepCursor;
    bool last = blk == heap->sweepTail;
    heap->sweepCursor = last ? NULL : blk->next;
    // 仍在链上者推进 sweepPrev；已摘链入待释放表者（死 large / 整块空闲）sweepPrev 不变
    bool onChain = blk->large ? sweepLarge(heap, blk) : sweepRegular(heap, blk);
    if (onChain) {
      heap->sweepPrev = blk;
    }
    return true;
  }
  return false;  // （Task 4：perm 清位与 slab arena 清理接入于此）
}

void gcSweepFinalize(MsVM* vm) {
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  for (int32_t i = 0; i < heap->releasedCount; i++) {  // 已摘链的块（死 large / 整块空闲）：此刻才除名区间并释放
    gcRangeRemove(heap, heap->releasedBlocks[i]->base);
    free(heap->releasedBlocks[i]);
  }
  heap->releasedCount = 0;
  if (heap->sweepStartNs != 0) {  // 重复 finalize 不重复累计（起点在此清零）
    heap->sweepNs += (ms_u64)(platTimeMonotonicNs() - heap->sweepStartNs);
    heap->sweepStartNs = 0;
  }
  heap->sweepCursor = heap->sweepPermCursor = NULL;
  heap->sweepTail = NULL;
  heap->sweepArena = NULL;
  // heapGoal = 存活 × MS_GC_GOAL（23-gc §9）；old 存活 = oldBytes − oldFree（空闲段不计）；溢出封顶 SIZE_MAX
  size_t live = heap->oldBytes - heap->oldFree + heap->permBytes + heap->slabBytes;
  double goal = (double)live * heap->goalRatio;
  heap->heapGoal = goal >= (double)SIZE_MAX ? SIZE_MAX : (size_t)goal;
  if (heap->heapGoal < heap->fullFloor) {
    heap->heapGoal = heap->fullFloor;  // 每轮下限：防"存活≈0 → 目标≈0 → 每安全点一周期"抖动
  }
  heap->majorLiveBytes = heap->oldBytes - heap->oldFree + heap->slabBytes;
  platAtomicStore(&heap->phase, GC_PHASE_OFF, memory_order_relaxed);
  gcUnlockIfActive(vm, lk);
}

MsObj* gcFreeListTake(GcHeap* heap, size_t size16) {
  GcBlock* prev = NULL;
  for (GcBlock* blk = heap->partialBlocks; blk != NULL; prev = blk, blk = blk->nextPartial) {
    MsObj* node = blk->freeHead;
    MsObj* prevNode = NULL;
    while (node != NULL && node->size < size16) {  // 地址有序单链上的首次适应
      prevNode = node;
      node = node->next;
    }
    if (node == NULL) {
      continue;
    }
    MsObj* next = node->next;
    size_t granted = node->size;  // 余量不足 GC_FREE_MIN 时整段授予：段长与请求皆 16 的倍数，余量恰 16B——放不下 24B 的
                                  // 节点头；若只授予请求尺寸，尾部 16B 既非对象也非空闲节点，按 size 步进的走查在此读垃圾头
    if (node->size - size16 >= GC_FREE_MIN) {  // 分裂：前段分配，余量成新节点（原址保序）
      MsObj* rest = (MsObj*)((ms_u8*)node + size16);
      rest->type = 0xFF;
      rest->flags = MS_OBJ_FREE;
      rest->size = node->size - size16;
      rest->next = node->next;
      node->size = size16;
      next = rest;
      granted = size16;
    }
    if (prevNode != NULL) {
      prevNode->next = next;
    } else {
      blk->freeHead = next;
    }
    blk->freeBytes -= granted;
    heap->oldFree -= granted;
    if (blk->freeHead == NULL) {  // 块已满：摘出 partial 链
      if (prev != NULL) {
        prev->nextPartial = blk->nextPartial;
      } else {
        heap->partialBlocks = blk->nextPartial;
      }
    }
    blk->objCount++;  // 分配成功：在用对象数 +1（清扫对白者 −1，口径对称）
    return node;
  }
  return NULL;
}

// 尾块封口（调用方持锁；在尾块即将被追加的新块超越之前调用）：余量 [bump, limit) ≥ GC_FREE_MIN 时封成一个
// 正常空闲节点并把 bump 推到 limit。节点恒在 [base, bump) 内——按 size 步进的走查协议得以成立；oldBytes 与
// oldFree 同步加账，oldBytes − oldFree 口径不变。封口块随后可被 free-list 分配、被清扫合并，整块释放时按
// bump − base 出账。不封口的后果：余量若直接计入 oldFree 会令 oldBytes − oldFree 下溢；若回收成 bump 之外的
// 节点，从中分配的对象走查不到（freeFn 不执行、永不被清扫、下轮重建节点时覆写其对象头）
void gcSealTailResidual(GcHeap* heap) {
  GcBlock* tail = heap->oldTail;
  if (tail == NULL || tail->large || (size_t)(tail->limit - tail->bump) < GC_FREE_MIN) {
    return;
  }
  MsObj* node = (MsObj*)tail->bump;
  node->type = 0xFF;
  node->flags = MS_OBJ_FREE;
  node->size = (size_t)(tail->limit - tail->bump);
  node->next = NULL;
  if (tail->freeHead != NULL) {  // 已有 free-list：余量地址最高，接在地址有序单链末尾
    MsObj* last = tail->freeHead;
    while (last->next != NULL) {
      last = last->next;
    }
    last->next = node;
  } else {
    tail->freeHead = node;
    // 入 partial 链——除非它正是本清扫窗口尚未扫到的快照尾块：sweepRegular 重建其 free-list 后会自行入链，
    // 此处先入链即双重入链（nextPartial 成环 → gcFreeListTake 活锁）；其封口节点随重建丢弃，下一轮清扫回收
    if (heap->sweepCursor == NULL || tail != heap->sweepTail) {
      tail->nextPartial = heap->partialBlocks;
      heap->partialBlocks = tail;
    }
  }
  tail->freeBytes += node->size;
  heap->oldBytes += node->size;
  heap->oldFree += node->size;
  tail->bump = tail->limit;
}
```

- [x] **Step 3.5: 实现——`src/gc/gc_old.h/.c`**

`gc_old.h`：`GcBlock` 的 `bool live;` 行删除延至 Task 4（T026 疏散代码仍引用）；在 `bool perm;` 之后追加：

```c
  MsObj* freeHead;              // T027 地址有序空闲段单链（节点 = MsObj 头：size 段长、next 后继、MS_OBJ_FREE）
  size_t freeBytes;             // 空闲段总字节
  struct GcBlock* nextPartial;  // partialBlocks 链（freeBytes > 0 的已清扫/已封口块）
```

`src/gc/gc.h`：`GcHeap` 追加 `ms_u64 sweepStartNs;  // 本周期清扫起点（STW#2 末）`；`gc.c` `gcHeapInit`/`gcHeapFree` 置 0。

`gc_old.c`：删除 `chainBump`；`gcPermAlloc`、`gcOldAlloc`、`gcLargeAlloc` 整体替换为：

```c
// 块内 bump（perm/old 计数分轨）；free-list 复用内存非零基，头字段由 oldObjReady/gcPermAlloc 显式补写
static MsObj* blockBump(GcBlock* blk, size_t size16) {
  MsObj* obj = (MsObj*)blk->bump;
  blk->bump += size16;
  blk->objCount++;
  obj->size = size16;
  return obj;
}

static bool chainHasRoom(const GcBlock* blk, size_t size16) {
  return blk != NULL && !blk->large && (size_t)(blk->limit - blk->bump) >= size16;
}

// old 对象就绪：类型由调用方补写；诞生色见 spec §5
static MsObj* oldObjReady(GcHeap* heap, MsObj* obj, size_t size16) {
  obj->type = 0;
  obj->flags = gcBornFlags(heap);
  obj->next = NULL;
  obj->size = size16;
  return obj;
}

// 慢路径（调用方持 GC 锁）：已清扫块的空闲段优先于扩块；SWEEPING 中惰性 assist 清扫一块再试
static MsObj* gcOldAllocSlow(MsVM* vm, size_t size16) {
  GcHeap* heap = vm->heap;
  if (size16 <= MS_OLD_BLOCK) {
    for (int attempt = 0; attempt < GC_SWEEP_ASSIST_MAX; attempt++) {
      MsObj* obj = gcFreeListTake(heap, size16);
      if (obj != NULL) {
        heap->oldCount++;
        return oldObjReady(heap, obj, obj->size);  // 整段授予时 obj->size > size16：须以段长为准，尾部不留孤儿残隙
      }
      if (gcPhaseLoad(heap) != GC_PHASE_SWEEPING || !gcSweepStep(vm)) {
        break;
      }
    }
  }
  bool oversize = size16 > MS_OLD_BLOCK;  // 超单块容量：独立成块接尾（不参与后续 bump 复用）
  gcSealTailResidual(heap);  // 现尾块即将被超越：其余量先封口（必须在尾指针变更之前）
  GcBlock* blk = blockNew(heap, oversize ? size16 : MS_OLD_BLOCK, oversize, false);
  chainAppend(&heap->oldBlocks, &heap->oldTail, blk);
  heap->oldBytes += size16;
  heap->oldCount++;
  return oldObjReady(heap, blockBump(blk, size16), size16);
}

// old 侧分配入口：并发基础设施存在即整体持锁（Task 4 起 mutator 的 GC 锁可重入——minor GC 晋升期已持锁）。
// 计数（oldBytes/oldCount/objCount）只许在锁内改动：与清扫器的递减互斥，免丢失更新
MsObj* gcOldAlloc(MsVM* vm, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  GcBlock* tail = heap->oldTail;
  MsObj* obj;
  if (size16 <= MS_OLD_BLOCK && chainHasRoom(tail, size16)) {
    heap->oldBytes += size16;
    heap->oldCount++;
    obj = oldObjReady(heap, blockBump(tail, size16), size16);  // 快路径：尾块 bump
  } else {
    obj = gcOldAllocSlow(vm, size16);
  }
  gcUnlockIfActive(vm, lk);
  return obj;
}

MsObj* gcLargeAlloc(MsVM* vm, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcHeap* heap = vm->heap;
  bool lk = gcLockIfActive(vm);
  gcSealTailResidual(heap);  // 常规尾块被 large 块超越：其余量（可达近 128KB）先封口，否则永久搁置
  GcBlock* blk = blockNew(heap, size16, true, false);  // 独立块：数据区恰容纳单对象
  chainAppend(&heap->oldBlocks, &heap->oldTail, blk);
  blk->bump = blk->limit;  // 单对象占满：枚举协议一次步进出块
  blk->objCount = 1;
  heap->oldBytes += size16;
  heap->oldCount++;
  MsObj* obj = oldObjReady(heap, (MsObj*)blk->base, size16);
  gcUnlockIfActive(vm, lk);
  return obj;
}

MsObj* gcPermAlloc(MsVM* vm, MsObjType type, size_t size) {
  size_t size16 = align16(size);
  MS_ASSERT(size16 >= sizeof(MsObj));
  GcHeap* heap = vm->heap;
  bool oversize = size16 > MS_OLD_BLOCK;
  if (oversize || !chainHasRoom(heap->permTail, size16)) {  // 尾块不足 → 新块（perm 链仅 bump：不回收不释放；
                                                            //  Task 4 起清扫步仅清其标记位——届时追加须持锁）
    chainAppend(&heap->permBlocks, &heap->permTail, blockNew(heap, oversize ? size16 : MS_OLD_BLOCK, oversize, true));
  }
  MsObj* obj = blockBump(heap->permTail, size16);
  heap->permBytes += size16;
  heap->permCount++;
  obj->type = (ms_u8)type;
  obj->flags = MS_OBJ_PERMANENT;
  obj->next = NULL;
  return obj;
}
```

`gc_old.c` 追加 `#include "gc/gc_sweep.h"`、`#include "gc/gc_mark.h"`。
（Task 4 返工后 `gcOldAlloc` 与 `gcLargeAlloc` 在 `gcUnlockIfActive` 之前各多一行 `gcBornOldNote(vm, obj->size);`——见 Step 4.10 第 2 项。）

- [x] **Step 3.6: 实现——空闲节点跳过与生命周期**

- `src/gc/gc.c`：`#include "gc/gc_mark.h"`；`blocksFreeData` 的常规块走查循环体首行加
  `if (obj->flags & MS_OBJ_FREE) { continue; }  // T027 空闲节点非对象（段首 size 覆盖整段）`；
  `gcHeapFree` 首行加 `gcConcurrentFree(heap);  // T027：先停 GC 线程`，`gcBlocksFree(heap, heap->oldBlocks)` 之前加
  待释放块回收（同 `gcSweepFinalize` 的循环 + `free(heap->releasedBlocks)`）；`gcHeapInit/gcHeapFree` 置 `sweepStartNs = 0`。
- `src/gc/gc_young.c` `gcScanRemembered`（:179-186）常规块走查循环体首行加同样的 `MS_OBJ_FREE` 跳过
  （脏卡扫描按 size 步进会落到空闲节点：其 `type = 0xFF` 越界 markFn 表）。
- 同文件 `gcCollectAll`（疏散式，Task 4 退役）步骤 (a) 链让位处——`heap->deadBlocks = heap->oldBlocks; heap->oldBlocks = NULL;`
  两行之后——临时追加 `heap->partialBlocks = NULL; heap->oldFree = 0;`。**位置不可后移**：链让位后幸存者经 `gcOldAlloc`
  晋升复制，若 free-list 仍指向旧链（已判死、稍后整链释放）的块，晋升副本会落进即将释放的内存（use-after-free）。
- 同文件 `gcCollectAll`（疏散式，Task 4 退役）步骤 (e) "死面 free" 的常规块走查循环体首行同样加 `MS_OBJ_FREE` 跳过——
  它也经 `gcFreeData` 按 `type` 分发，空闲节点的 `type = 0xFF` 会越界读函数表。
- 同文件 `gcCopyOf`：晋升副本可能来自 free-list 的**整段授予**（`dest->size > size16`），而 `memcpy` 会以 `src->size`
  把它覆写回请求尺寸、复活 16B 残隙——memcpy 前记下授予尺寸，之后恢复：
  `size_t granted = promote ? dest->size : size16;`（memcpy 之前）、`dest->size = granted;`（memcpy 之后）。
- 字段改名（Task 1 按 `deadLarge*` 落地）：`gc.h`/`gc.c` 的 `deadLarge/deadLargeCount/deadLargeCap` →
  `releasedBlocks/releasedCount/releasedCap`（语义扩展：死 large 块与整块空闲的常规块都入此表，finalize 统一释放）。

- [x] **Step 3.7: CMake**（`target_sources(ms_gc PRIVATE src/gc/gc_stats.c)` 行之后）

```cmake
target_sources(ms_gc PRIVATE src/gc/gc_mark.c)   # T027：GC 锁与并发基础设施
target_sources(ms_gc PRIVATE src/gc/gc_sweep.c)  # T027：块清扫 / free-list / finalize
```

- [x] **Step 3.8: 跑测通过**

Run: `cmake --preset debug; cmake --build build; ctest --test-dir build -R "gc_mark|gc_young|gc_basic" --output-on-failure`
Expected: `gc_mark` 9 用例 PASS（Task 1 的 5 + Task 2 的 2 + 本任务 2）；`gc_young`/`gc_basic` PASS（分配器改造后 T026 断言不变）

- [x] **Step 3.9: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure` → `100% tests passed, 0 tests failed out of 197`
Commit: `✨ feat(gc): old block free-list allocator and per-block sweep`

- [x] **Step 3.10: 审查后返工**（Task 3 两段审查后的提交；最终代码已并入上方 Step 3.3-3.6 的代码块，此处只列范围）

质量审查在仓库外做了可执行复现，证实了一个 Critical：free-list 非分裂整取留下 **16B 孤儿残隙**——段长与请求皆 16 的倍数，
余量恰 16B，放不下 24B 的节点头；若只授予请求尺寸，这 16B 既非对象也非空闲节点，按 `obj->size` 步进的走查在此读到
垃圾头（实测读到 `type=0` 被当成 string 分发 freeFn，并以 `size=10` 野步进）。范围八项：

1. **整段授予**（三触点，缺一即残隙复活）：`gcFreeListTake` 非分裂分支保持 `node->size`、按授予尺寸出账；
   `gcOldAllocSlow` 的 free-list 路径 `oldObjReady(heap, obj, obj->size)`；`gcCopyOf` 在 `memcpy` 前记下 `dest->size`、之后恢复
2. **尾块封口** `gcSealTailResidual`（取代"清扫时为非尾块造欠额节点"的原设计——原设计的欠额计入 `oldFree` 却不计入
   `oldBytes`，`oldBytes − oldFree` 会下溢；且从中分配的对象位于 `bump` 之上，走查不到，最坏时块被误判整块空闲而释放）。
   `sweepRegular` 不再造欠额节点
3. `sweepLarge` 返回"是否仍在链上"，`gcSweepStep` 四情形统一推进 `sweepPrev`（实现者先于审查发现：原版对存活 large 前驱
   不推进，后继块摘链时把它一并剪出链）
4. 疏散式 `gcCollectAll` 步骤 (e) 死面走查补 `MS_OBJ_FREE` 跳过（同样经 `gcFreeData` 按 `type` 分发）
5. `gcSweepFinalize` 锁契约写入头注释（内部自取锁：本任务阶段调用方不得持锁）；`gcSweepBegin` 断言上一周期已 finalize；
   `sweepNs` 以 `sweepStartNs` 归零防重复累计
6. 注释：`gc_old.h` 的 `freeBytes` 去掉"含尾部欠额"；`gc_old.c` 的 perm 注释改"不回收不释放"
7. include 顺序：平台头先于项目头（`gc_sweep.c`、`gc_mark.h`）；`gc_sweep.c` 去掉未用的 `<string.h>`
8. 补 5 个测试（下方代码；`gc_mark` 现为 14 用例）

先写测试并确认其中 `slackGrantKeepsWalkProtocol`、`tailSealedOnSupersede`、`sealedResidualNeverUnderflows` 三条在旧代码下为红，
再改实现转绿：

```c
// 走查闭合断言：自块 base 按 size 步进须恰止于 bump（16B 孤儿残隙一类缺陷在此显形）
static void expectWalkCloses(TestCtx* ctx, const GcBlock* blk) {
  ms_u8* p = blk->base;
  while (p < blk->bump) {
    MsObj* obj = (MsObj*)p;
    if (obj->size < sizeof(MsObj) || (obj->size & 15) != 0) {
      EXPECT(ctx, false);  // 走查协议破坏：残隙 / 垃圾头
      return;
    }
    p += obj->size;
  }
  EXPECT(ctx, p == blk->bump);
}

static GcBlock* blockOf(const GcHeap* h, const MsObj* obj) {  // 对象所在 old 块
  for (GcBlock* b = h->oldBlocks; b != NULL; b = b->next) {
    if ((const ms_u8*)obj >= b->base && (const ms_u8*)obj < b->limit) {
      return b;
    }
  }
  return NULL;
}

static MsObj* fillBlock(MsVM* vm, GcBlock* blk) {  // 把尾块 blk 填满（bump == limit）：其后的小分配只能走 free-list
  MS_ASSERT((size_t)(blk->limit - blk->bump) >= MS_OLD_BLOCK / 2);  // 仅用于近乎空的块：请求须远大于对象头
  return gcOldAlloc(vm, MS_OLD_BLOCK - (size_t)(blk->bump - blk->base));
}

TEST(slackGrantKeepsWalkProtocol) {  // 余量 < 32B 的段整段授予：对象 size = 段长，尾部不留残隙
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* keep = gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);  // 相邻死对象 ×2：清扫后合并为 96B 段（type 0 = string，无 freeFn）
  (void)gcOldAlloc(&vm, 48);
  GcBlock* b = blockOf(h, keep);
  MsObj* fill = fillBlock(&vm, b);
  EXPECT(ctx, blockOf(h, fill) == b && b->bump == b->limit);
  keep->flags = MS_OBJ_MARK;
  fill->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 96, (long long)h->oldFree);
  MsObj* p = gcOldAlloc(&vm, 80);  // 96 − 80 = 16 < 32：整段授予
  EXPECT_EQ(ctx, 96, (long long)p->size);
  EXPECT_EQ(ctx, 0, (long long)h->oldFree);  // 按授予尺寸出账
  expectWalkCloses(ctx, b);
  msVmFree(&vm);
}

TEST(tailSealedOnSupersede) {  // 尾块被超越前封口：余量成正常空闲节点且 bump = limit（节点恒在 [base, bump) 内）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* a = gcOldAlloc(&vm, 48);
  GcBlock* b = blockOf(h, a);
  size_t residual = (size_t)(b->limit - b->bump);
  (void)gcOldAlloc(&vm, MS_OLD_BLOCK);  // 整块容量请求放不下尾块：慢路径新块前封口（尚无 free-list → 入 partial 链）
  EXPECT(ctx, b->bump == b->limit);
  EXPECT_EQ(ctx, residual, (long long)b->freeBytes);
  EXPECT_EQ(ctx, residual, (long long)h->oldFree);
  EXPECT(ctx, h->partialBlocks == b && b->freeHead == (MsObj*)(b->limit - residual));
  MsObj* p = gcOldAlloc(&vm, 48);  // 新尾块已满：取封口节点（分裂）
  EXPECT(ctx, p == (MsObj*)(b->limit - residual) && p->size == 48);
  expectWalkCloses(ctx, b);
  msVmFree(&vm);

  msVmInit(&vm);  // 已清扫的尾块（已有 free-list）被 large 超越：余量接在地址有序链末尾
  h = vm.heap;
  MsObj* c0 = gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);  // 白：清扫后成 48B 空闲段
  GcBlock* c = blockOf(h, c0);
  c0->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT(ctx, h->oldTail == c && c->freeBytes == 48);
  (void)gcLargeAlloc(&vm, 40 * 1024);
  EXPECT(ctx, c->bump == c->limit);
  EXPECT(ctx, c->freeHead == (MsObj*)(c->base + 48) && c->freeHead->next == (MsObj*)(c->base + 96));
  EXPECT(ctx, c->freeHead->next->next == NULL);
  EXPECT_EQ(ctx, MS_OLD_BLOCK - 48, (long long)c->freeBytes);  // 48（原有）+ MS_OLD_BLOCK − 96（封口）
  EXPECT_EQ(ctx, MS_OLD_BLOCK - 48, (long long)h->oldFree);
  expectWalkCloses(ctx, c);
  msVmFree(&vm);
}

TEST(splitTakesFrontAndUnlinksFullBlock) {  // 分裂：前段分配、余量成新节点原址保序；连续死对象合并；块取满后摘出 partial 链
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* keep = gcOldAlloc(&vm, 48);
  MsObj* d0 = gcOldAlloc(&vm, 48);  // 相邻死对象 ×3：清扫后合并为 144B 段
  (void)gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);
  GcBlock* b = blockOf(h, keep);
  MsObj* fill = fillBlock(&vm, b);
  EXPECT(ctx, blockOf(h, fill) == b && b->bump == b->limit);
  keep->flags = MS_OBJ_MARK;
  fill->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT(ctx, h->partialBlocks == b && b->freeHead == d0 && d0->size == 144 && d0->next == NULL);
  MsObj* p = gcOldAlloc(&vm, 48);  // 144 − 48 ≥ 32：分裂，余量 96B 成新节点
  MsObj* rest = (MsObj*)((ms_u8*)d0 + 48);
  EXPECT(ctx, p == d0 && p->size == 48);
  EXPECT(ctx, b->freeHead == rest && rest->size == 96);
  EXPECT_EQ(ctx, 96, (long long)b->freeBytes);
  EXPECT(ctx, h->partialBlocks == b);
  MsObj* q = gcOldAlloc(&vm, 80);  // 96 − 80 < 32：整段授予，块取满 → 摘出 partial 链
  EXPECT(ctx, q == rest && q->size == 96);
  EXPECT(ctx, b->freeHead == NULL && b->freeBytes == 0 && h->partialBlocks != b);
  EXPECT_EQ(ctx, 0, (long long)h->oldFree);
  expectWalkCloses(ctx, b);
  msVmFree(&vm);
}

TEST(regularBlockReleasedAfterFinalize) {  // 整块空闲的常规块：清扫摘链入待释放表（区间仍在），finalize 才除名并释放
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  GcBlock* dead = blockOf(h, gcOldAlloc(&vm, 48));  // 块 1：唯一对象为白
  MsObj* tailObj = gcOldAlloc(&vm, MS_OLD_BLOCK);  // 整块容量请求：块 2 成为尾块（尾块不整块释放）
  size_t before = h->oldBytes;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->oldBlocks == h->oldTail && h->oldBlocks->base == (ms_u8*)tailObj);
  EXPECT_EQ(ctx, 1, (long long)h->releasedCount);
  EXPECT(ctx, h->releasedBlocks[0] == dead && gcRangeFind(h, dead->base) != NULL);
  gcSweepFinalize(&vm);
  EXPECT(ctx, gcRangeFind(h, dead->base) == NULL);
  EXPECT_EQ(ctx, 0, (long long)h->releasedCount);
  EXPECT_EQ(ctx, before - MS_OLD_BLOCK, (long long)h->oldBytes);
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);
  msVmFree(&vm);
}

TEST(sealedResidualNeverUnderflows) {  // 回归：被超越尾块的余量先入 oldBytes 再入 oldFree（否则差值回绕成伪堆满）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* live[3];
  for (int i = 0; i < 3; i++) {
    live[i] = gcOldAlloc(&vm, 48);
    (void)gcOldAlloc(&vm, MS_OLD_BLOCK);  // 整块容量请求超越 live[i] 所在尾块：留下近 128KB 余量
  }
  for (int i = 0; i < 3; i++) {
    live[i]->flags = MS_OBJ_MARK;
  }
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  EXPECT_EQ(ctx, 144 + h->slabBytes, (long long)gcOldActive(h));
  EXPECT_EQ(ctx, 144 + h->slabBytes, (long long)h->majorLiveBytes);
  msVmFree(&vm);
}
```

辅助函数 `blockOf`、`fillBlock`、`expectWalkCloses` 置于 `oldListRaw` 之后；`main` 表在 `sweepReleasesDeadLarge` 之后依次追加
`slackGrantKeepsWalkProtocol`、`tailSealedOnSupersede`、`splitTakesFrontAndUnlinksFullBlock`、`regularBlockReleasedAfterFinalize`、
`sealedResidualNeverUnderflows`。

红的最小复现口径（旧代码 = `914768ca1`）：`slackGrant` 断 `p->size == 96`（旧为 80）；`tailSealed` 断 `b->bump == b->limit`（旧不封口）；
`underflows` 断 `gcOldActive == 144 + slabBytes`（旧回绕成 −392928）。`splitTakesFront…` 旧代码同样为红（`q->size`）；
`regularBlockReleased…` 旧代码亦红（旧实现不封口，`before` 不含余量：`before − MS_OLD_BLOCK` 期望 48 实得 131072）。
**红阶段须逐用例带超时运行**：旧实现在 `slackGrant`/`splitTakesFront…` 打印完断言后于 `msVmFree` 挂死——残隙处是全零垃圾头
（`size = 0`），`blocksFreeData` 原地无限循环。

`gcCollectAll` 步骤 (e) 的修复不单测：`forceGc` 尚未接入安全点（Task 4 接入的同一任务里删除该疏散路径），当前不可达——
一行只为 Task 3 提交自身的健全性。

Run: `cmake --build build` → `ctest --test-dir build --output-on-failure` → `100% tests passed, 0 tests failed out of 197`；
`build\tests\test_gc_mark.exe` → `all tests passed`（14 用例）；三种 env 配置（缺省 / `MS_GC_YOUNG_KB=4` / `MS_GC_STRESS=1`）各跑一遍全量。

审查中未采纳的建议（记录以免重复提出）：`gcSweepFinalize` 幂等专项测试（已有断言与归零守卫，行为由其余用例间接覆盖）；
快照尾块（STW#2 后诞生对象不扫）专项测试（Task 3 无并发、无对应交错，延至 Task 4/5 随周期测试覆盖）；清扫中途被打断的游标悬挂
（唯一可打断者是 Task 4 退役的 `gcCollectAll`，不可达）。

返工落地：`f1c3674d1`（clean-first 零警告；197/197 × 缺省 / `MS_GC_YOUNG_KB=4` / `MS_GC_STRESS=1`；`gc_mark` 14 用例逐个通过）。
实现偏离：`GC_FREE_MIN` 注释"整段分配"→"整段授予"（随第 1 项语义，计划代码块原已如此）；4 处纯注释措辞与列位以代码为准
回写本计划（`sweepLarge` 头与 `return true`、整块释放分支、`gcSweepStep` 推进注释、perm 续行注释列位）。
实现者复核 `src/` 全部 10 处按 `obj->size` 步进的走查，对 `MS_OBJ_FREE` 均安全；并确认无类型代码把 `size` 当容量基准
（整段授予后 `size > 请求` 仅影响 GC 步进与 `gcCopyOf` 的复制范围）。

Commit: `🐛 fix(gc): free-list whole-segment grant and tail sealing on supersede`

#### 第二轮返工（质量复审 Important 1）——清扫窗口内封口的**成环活锁**

质量复审在仓库外做了交错实验，推翻了控制者此前"已知且接受的瞬态、无安全问题"的裁决——该结论只对"尾块已有
free-list"的分支成立：清扫窗口开着、游标尚未到达快照尾块 X（`freeHead == NULL`）时，mutator 超越 X，封口把 X 推入
`partialBlocks`；随后 `sweepRegular(X)` 重建出空闲段后**再次**推入 → `X->nextPartial` 指回链上 → 成环 →
`gcFreeListTake` 遇"无段可容"的请求永久循环（实测 5 秒未返回）。Task 3/4 不可达；Task 5 起经 `gcLargeAlloc`
（无条件封口）平凡可达。范围三项：

1. `gcSealTailResidual` 的"尚无 free-list"分支加守卫：X 正是本窗口尚未扫到的快照尾块（`sweepCursor != NULL &&
   tail == sweepTail`）时**不入** `partialBlocks`——节点照造、`bump = limit` 照推、账照记；届时 `sweepRegular` 重建后
   自行入链，恰一次。最终代码见 Step 3.4 代码块。快照之后的新尾块不在本窗口清扫范围内，照常入链。
   代价：窗口内该余量暂不可分配（上一节已接受的瞬态）
2. 补 2 个测试（下方）：单线程确定性交错——`gcSweepBegin` 之后、`gcSweepStep` 之前做一次分配，即模拟 Task 5 的锁让序
3. `fillBlock` 加前置条件断言（Minor 3：块剩余须远大于对象头，防未来复用时请求过小）

两条测试在旧代码（`f1c3674d1`）下均为红：`sealOfPendingTail…` 的 `h->partialBlocks == NULL` 与 `x->nextPartial == NULL`
（实为自环）失败，末尾 `gcOldAlloc(64)` 挂死（**须带超时跑**）；`sealOfPostSnapshot…` 的 `blockOf(h, c) != x` 失败。

```c
TEST(sealOfPendingTailSkipsPartialLink) {  // 窗口内被超越的快照尾块：封口但暂不入 partial 链——尚待清扫，届时自行入链恰一次
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  (void)gcOldAlloc(&vm, 48);  // 白：快照尾块 X 的唯一对象
  GcBlock* x = h->oldBlocks;
  size_t residual = (size_t)(x->limit - x->bump);
  gcSweepBegin(&vm);  // 快照：X = sweepTail；游标尚在链首，未扫到 X
  (void)gcLargeAlloc(&vm, 40 * 1024);  // 交错：窗口内 mutator 超越 X
  EXPECT(ctx, x->bump == x->limit);
  EXPECT_EQ(ctx, residual, (long long)h->oldFree);  // 账照记
  EXPECT(ctx, h->partialBlocks == NULL);            // 待清扫的尾块不入链
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->partialBlocks == x && x->nextPartial == NULL);  // 清扫重建后恰入链一次
  EXPECT_EQ(ctx, 48, (long long)x->freeBytes);                   // 封口节点随重建丢弃（下一轮回收）
  gcSweepFinalize(&vm);
  EXPECT_EQ(ctx, 48, (long long)h->oldFree);
  EXPECT(ctx, blockOf(h, gcOldAlloc(&vm, 64)) != x);  // 无段可容的请求：链表有界，不活锁
  msVmFree(&vm);
}

TEST(sealOfPostSnapshotTailLinks) {  // 窗口内被超越的是快照之后的新尾块：不在本窗口清扫范围内，照常入 partial 链
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  (void)gcOldAlloc(&vm, 48);  // 快照尾块 X（白）
  GcBlock* x = h->oldBlocks;
  gcSweepBegin(&vm);
  (void)gcOldAlloc(&vm, MS_OLD_BLOCK);  // 满块 N 超越 X：X 待清扫 → 封口不入链
  GcBlock* c = blockOf(h, gcOldAlloc(&vm, 48));  // X 的封口余量暂不可用 → 另起新尾块 N2
  EXPECT(ctx, c != x && c != x->next && h->oldTail == c);
  (void)gcLargeAlloc(&vm, 40 * 1024);  // N2 被超越：非快照尾块 → 照常入链
  EXPECT(ctx, h->partialBlocks == c && c->freeBytes == MS_OLD_BLOCK - 48);
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->partialBlocks == x && x->nextPartial == c && c->nextPartial == NULL);
  EXPECT_EQ(ctx, MS_OLD_BLOCK, (long long)h->oldFree);  // X 的 48B 空闲段 + N2 的封口余量
  gcSweepFinalize(&vm);
  expectWalkCloses(ctx, x);
  expectWalkCloses(ctx, c);
  msVmFree(&vm);
}
```

`main` 表在 `sealedResidualNeverUnderflows` 之后依次追加两项（`gc_mark` 现为 **16** 用例）。

复审其余建议的处置：Minor 2（晋升副本 × 整段授予的 `gcCopyOf` 恢复无测试）→ Task 4 Step 4.1 补
`promotedCopyKeepsGrantedSize`（那里的 minor 晋升辅助才具备）；封口接链尾 O(块内节点数)、`gcSweepBegin` 断言在 release
被编译掉——不处理。

Run: 同上一节（clean-first 零警告；全量 197；`gc_mark` 16 用例逐个通过；三种 env 配置）
Commit: `🐛 fix(gc): sealing a tail pending in the sweep window does not double-link partialBlocks`

落地：`a80abb2d2`（clean-first 零警告；197/197 × 3 配置；`gc_mark` 16 用例逐个通过，无挂起）。红：用例 14 打印两条失败后于
`gcOldAlloc(64)` 挂死（15 秒超时——活锁实证）；用例 15 首条失败 `c != x`。代码与计划代码块零差异，无偏离。

**Task 3 关闭**：两轮复审后 spec ✅、质量 **Ready to merge: Yes**（无 Critical / Important）。复审给出了全分支枚举表（封口时尾块 ×
清扫状态 × 有无 free-list，9 种组合均恰入链一次），并提炼出守卫判定所依赖的结构引理：**游标非空期间 `oldTail` 只能是
`sweepTail` 或快照之后的新块**——尾块回退（`sweepLarge` 的 `oldTail = sweepPrev`）仅发生在处理 `sweepTail` 的那一步，而那一步
同时清空游标。两条 Minor 与一条 INFO 不阻塞，转入 Task 4 **Step 4.0**。

---

## Task 4: 同步标记-清扫 major（疏散式 full 退役）

`gcCollectAll` 切换为 `gcMinor` + 同步完整周期；GC 线程停用模式下 mutator 自行标记。含：置色/扫描/perm 走查/young
走查、STW#1/STW#2（同步语义）、屏障慢路径实装、分配色、slab 按 arena 清扫、记账口径（`oldFree`）、pacer 触发、
统计输出、`MS_FORCE_GC`、T026 单测迁移。并发线程与 assist 配额归 Task 5。

**Files:**
- Modify: `src/gc/gc_mark.c/.h`（置色/扫描/STW/同步完成/校验）、`gc_sweep.c`（perm 清位、slab 清理接入）、
  `gc.c`（`gcMarkSlot`/roots/记账/guard）、`gc_young.c`（`gcCollectAll`/`gcSafepoint`/`gcCopyOf`/`gcForwardSlot`/minor 锁）、
  `gc.h`、`gc_old.h`（`live` 删除）、`src/obj/slab.c/.h`、`gc/gc.h` 字段、`src/vm/vm.c`（统计行）、`src/obj/obj.c`、
  `src/plat/plat_thread.h/.c`（`platThreadId`：GC 锁重入判定）
- Test: `tests/unit/test_gc_mark.c`（+11：Step 4.0 的 1 + Step 4.1 的 6 + Step 4.10 的 4）、`tests/unit/test_gc_young.c`（迁移）

- [x] **Step 4.0: Task 3 审查遗留**（三项小改动，随 Step 4.1 的测试一并提交落地）

(a) `src/gc/gc_sweep.c` `gcSealTailResidual` 守卫注释：`sweepRegular 重建其 free-list 后会自行入链` →
    `sweepRegular 重建后（若有空闲段）自行入链`——`freeBytes == 0` 时正确地不入链，无损失
(b) `src/gc/gc.h` `sweepTail` 字段注释补一行（封口守卫 `tail == sweepTail` 判定的依据，分散在三处代码、无一处明说）：
    `游标非空期间 oldTail 只能是 sweepTail 或快照后新块——尾块回退（sweepLarge）仅发生在处理 sweepTail 的那一步且同时清空游标`
(c) 补 1 个白盒用例（置于 `sealOfPostSnapshotTailLinks` 之后，`main` 表追加）：old 链已扫完、尚未 finalize（本任务起
    perm/slab 清扫步延长此态）时封口照常入链恰一次——防守卫被收紧成 `sweepCursor == NULL && sweepTail == NULL` 一类回归：

```c
TEST(sealAfterSweepLinksOnce) {  // old 链已扫完、尚未 finalize：封口照常入链恰一次（游标已空，不会再被重扫）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* keep = gcOldAlloc(&vm, 48);  // 尾块 X 的唯一对象：置色存活 → 扫后无空闲段、不在链上
  GcBlock* x = h->oldBlocks;
  keep->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  EXPECT(ctx, h->sweepCursor == NULL && h->partialBlocks == NULL);
  (void)gcLargeAlloc(&vm, 40 * 1024);  // 窗口已关：X 被超越 → 封口入链
  EXPECT(ctx, h->partialBlocks == x && x->nextPartial == NULL && x->freeBytes == MS_OLD_BLOCK - 48);
  gcSweepFinalize(&vm);
  EXPECT(ctx, blockOf(h, gcOldAlloc(&vm, MS_OLD_BLOCK - 64)) == x);  // 余量当周期即可用
  msVmFree(&vm);
}
```

（复审枚举表中"死 large 尾块摘链后尾指针回退到前驱 P、P 无 free-list → 封口入链"一行经可达性推演**不可达**：L 经
`gcLargeAlloc` 追加之前 P 必已被封口（`bump = limit`），故 P 扫后要么有空闲段（已在链上，封口走接链尾分支）要么无余量
（no-op）。无需用例，结论不变。）

- [x] **Step 4.1: 写失败测试**（`test_gc_mark.c`；所需头文件 `gc/gc_mark.h`、`gc/gc_old.h`、`gc/gc_young.h`、`obj/obj_list.h`
  Task 3 已 include，无需追加；用例表追加 `tricolorInvariant, validateMarksMidCycle, youngToOldEdgeCovered, promotedCopyKeepsGrantedSize,
  bornDuringMarkNotSwept, automaticMajorViaSafepoint`）

```c
// 测试负载（test_gc_young TestNode 同构）：NULL 行为类型 + child + magic
typedef struct TestNode {
  MsObj head;
  MsValue child;
  ms_u64 magic;
} TestNode;

static size_t nodeSize(void) { return (sizeof(TestNode) + 15) & ~(size_t)15; }

static TestNode* youngNode(MsVM* vm, ms_u64 magic) {
  TestNode* n = (TestNode*)gcYoungAlloc(vm, MS_OBJ_ITERATOR, nodeSize());
  n->child = msValueNil();  // MsValue 字段先置 nil（markFn 纪律）
  n->magic = magic;
  return n;
}

static void testMarkNode(MsVM* vm, MsObj* obj) { gcMarkSlot(vm, &((TestNode*)obj)->child); }

// 两轮 minor 存活 → 晋升 old（T026 年龄 2）；期间以 VM 栈槽为 root，返回即 old 居留
static TestNode* oldNode(MsVM* vm, ms_u64 magic) {
  TestNode* n = youngNode(vm, magic);
  msVmPush(vm, msValueObj(&n->head));
  gcMinor(vm);
  gcMinor(vm);
  TestNode* promoted = (TestNode*)vm.stack[vm.stackTop - 1].as.obj;  // root 槽重取（移动式 minor）
  vm.stackTop--;
  return promoted;
}
```

```c
TEST(tricolorInvariant) {  // 同步周期：标记后无白可达；清扫后经 root 可达者同址完好、垃圾出账
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);  // 确定性：mutator 自行标记
  TestNode* a = oldNode(&vm, 0xA);
  TestNode* b = oldNode(&vm, 0xB);
  a->child = msValueObj(&b->head);  // 直填：a、b 均为本测试构造中的未发布对象
  (void)oldNode(&vm, 0xD);          // 垃圾
  (void)oldNode(&vm, 0xE);          // 垃圾
  msVmPush(&vm, msValueObj(&a->head));  // 栈 root 仅持 a
  size_t activeBefore = gcOldActive(h);
  gcCollectAll(&vm);                    // minor + 同步完整周期
  TestNode* aNow = (TestNode*)vm.stack[vm.stackTop - 1].as.obj;
  EXPECT(ctx, aNow == a);               // 非移动
  TestNode* bNow = (TestNode*)aNow->child.as.obj;
  EXPECT(ctx, bNow == b && bNow->magic == 0xB);  // 经 a 可达的 b 存活
  EXPECT_EQ(ctx, 0xA, (long long)aNow->magic);
  EXPECT(ctx, gcOldActive(h) < activeBefore);
  EXPECT_EQ(ctx, 2, (long long)h->oldCount);
  EXPECT_EQ(ctx, 1, (long long)h->majorCount);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  msVmFree(&vm);
}

TEST(validateMarksMidCycle) {  // 标记完成、清扫之前：自 roots 遍历无非白可达（三色不变式内部断言）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  TestNode* a = oldNode(&vm, 1);
  TestNode* b = oldNode(&vm, 2);
  TestNode* c = oldNode(&vm, 3);
  a->child = msValueObj(&b->head);
  b->child = msValueObj(&c->head);
  msVmPush(&vm, msValueObj(&a->head));
  gcMajorStart(&vm);
  EXPECT_EQ(ctx, GC_PHASE_MARKING, (int)gcPhaseLoad(h));
  gcMajorFinishMark(&vm);  // STW#2：排空 → SWEEPING（清扫游标已备，尚未清扫）
  EXPECT_EQ(ctx, GC_PHASE_SWEEPING, (int)gcPhaseLoad(h));
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);      // 同步清扫 + finalize
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT_EQ(ctx, 3, (long long)h->oldCount);
  TestNode* aNow = (TestNode*)vm.stack[vm.stackTop - 1].as.obj;
  TestNode* cNow = (TestNode*)((TestNode*)aNow->child.as.obj)->child.as.obj;  // a → b → c 链完好
  EXPECT_EQ(ctx, 3, (long long)cNow->magic);
  msVmFree(&vm);
}
```

```c
TEST(youngToOldEdgeCovered) {  // STW#1 young 走查：仅被 young list 引用的 old 对象存活（spec §5 基例）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  TestNode* target = oldNode(&vm, 0x77);  // 唯一引用将来自 young list
  MsObjList* holder = msObjListNew(&vm);  // young
  EXPECT(ctx, holder != NULL && gcIsYoung(h, &holder->head));
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&target->head)));
  msVmPush(&vm, msValueObj(&holder->head));  // 栈仅持 young list
  gcMajorStart(&vm);
  gcMajorFinishMark(&vm);
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);
  EXPECT_EQ(ctx, 0x77, (long long)target->magic);  // 未被误收（误收即 ASan UAF）
  EXPECT_EQ(ctx, 1, (long long)h->oldCount);
  msVmFree(&vm);
}

TEST(promotedCopyKeepsGrantedSize) {  // Task 3 返工遗留覆盖：晋升副本落入余量 < 32B 的空闲段——整段授予的 size 不被 gcCopyOf 的 memcpy 压回请求尺寸
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  (void)gcOldAlloc(&vm, 48);  // 相邻白对象 ×3：清扫后合并为 144B 段
  (void)gcOldAlloc(&vm, 48);
  (void)gcOldAlloc(&vm, 48);
  GcBlock* b = h->oldBlocks;
  MsObj* fill = fillBlock(&vm, b);
  fill->flags = MS_OBJ_MARK;
  gcSweepBegin(&vm);
  while (gcSweepStep(&vm)) {
  }
  gcSweepFinalize(&vm);
  MsObj* rest = (MsObj*)(b->base + 96);  // 取走段首 48B 后余 96B 段
  EXPECT(ctx, gcOldAlloc(&vm, 48) == (MsObj*)b->base && b->freeHead == rest && rest->size == 96);
  TestNode* n = (TestNode*)gcYoungAlloc(&vm, MS_OBJ_ITERATOR, 80);  // 80B young 对象
  n->child = msValueNil();
  n->magic = 0x6;
  msVmPush(&vm, msValueObj(&n->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 两轮存活 → 晋升：96 − 80 = 16 < 32 → 整段授予
  MsObj* promoted = vm.stack[vm.stackTop - 1].as.obj;
  vm.stackTop--;
  EXPECT(ctx, promoted == rest && promoted->size == 96);
  EXPECT_EQ(ctx, 0x6, (long long)((TestNode*)promoted)->magic);
  expectWalkCloses(ctx, b);
  msVmFree(&vm);
}

TEST(bornDuringMarkNotSwept) {  // MARKING 期诞生于 old 的对象直接置黑：不被本周期清扫回收；清扫步清位
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  gcMajorStart(&vm);
  EXPECT_EQ(ctx, MS_OBJ_MARK, (int)gcBornFlags(h));
  MsObj* born = gcOldAlloc(&vm, 64);
  EXPECT(ctx, (born->flags & MS_OBJ_MARK) != 0);
  gcMajorFinishMark(&vm);
  gcMajorFinish(&vm);
  EXPECT(ctx, (born->flags & MS_OBJ_FREE) == 0);  // 黑：未并入空闲段
  EXPECT_EQ(ctx, 0, (int)(born->flags & MS_OBJ_MARK));  // 清扫步已清位（下轮可重新置色）
  EXPECT_EQ(ctx, 0, (int)gcBornFlags(h));  // 阶段回到 OFF：诞生色恢复为白
  msVmFree(&vm);
}

TEST(automaticMajorViaSafepoint) {  // pacer：oldActive ≥ heapGoal → 安全点启动周期；线程停用 → 同点完成；heapGoal 重算
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  gcCollectAll(&vm);  // 建立基线（heapGoal 离开 SIZE_MAX）
  ms_u64 majors = h->majorCount;
  h->heapGoal = 1;  // 微阈：下一次经 guard 的分配即触发
  h->gcPendingFull = false;
  (void)oldNode(&vm, 9);
  MsObjList* trig = msObjListNew(&vm);  // msObjAlloc 入口 guard 记账
  EXPECT(ctx, trig != NULL);
  EXPECT(ctx, h->gcPendingFull);  // 分配点只记账不回收
  EXPECT_EQ(ctx, (long long)majors, (long long)h->majorCount);
  gcSafepoint(&vm);  // STW#1 →（线程停用）STW#2 → 清扫 → finalize
  EXPECT_EQ(ctx, (long long)(majors + 1), (long long)h->majorCount);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, !h->gcPendingFull);
  EXPECT(ctx, h->heapGoal >= gcOldActive(h));
  EXPECT(ctx, h->stw1Count >= 1 && h->stw2Count >= 1);
  EXPECT(ctx, h->assistCount >= 1 && h->assistBytes > 0);  // 排空经 assist 计数
  EXPECT(ctx, !vm.hasError);
  msVmFree(&vm);
}
```

- [x] **Step 4.2: 确认失败**

Run: `cmake --build build 2>&1 | Select-String -Pattern "error" | Select-Object -First 8`
Expected: 编译错误（`gcMajorStart`/`gcMajorFinishMark`/`gcDebugValidateMarks`/`gcSetGcThreadEnabled` 未声明）

- [x] **Step 4.3: 实现——`gc_mark.h` 接口与 `src/gc/gc.c`**

`gc_mark.h`（`gcConcurrentFree` 声明之后追加）：

```c
// 屏障 API（msWriteBarrier/gcWriteBarrierRemove 及慢路径、结构性变更锁）的声明与契约见 gc/gc.h
void gcShade(GcHeap* heap, MsValue v);      // 持锁调用：置色入灰队列（非 OBJ / young / 已置色 → 空操作）
void gcBornOldNote(MsVM* vm, size_t bytes);  // old 侧分配记账（MARKING 期：assist 欠账 + 标记量估计）
void gcMajorStart(MsVM* vm);        // STW#1（安全点；OFF → MARKING）
void gcMajorSafepoint(MsVM* vm);    // MARKING 期安全点：终止握手（STW#2）/ assist
void gcMajorFinishMark(MsVM* vm);   // STW#2 不放弃版：MARKING → SWEEPING（清扫游标已备）
void gcMajorFinish(MsVM* vm);       // 同步完成：标记 → 清扫 → finalize（→ OFF）；无周期 no-op
void gcSetGcThreadEnabled(GcHeap* heap, bool enabled);  // false：mutator 自行标记（单测确定性 / 降级）
int32_t gcDebugValidateMarks(MsVM* vm);  // 标记完成后校验：返回"可达但未置色"的非 young 对象数
```

`src/gc/gc.c`：
- 删除 Task 2 的 4 个桩函数（迁入 `gc_mark.c`）；删除 `gcClearBlockMarks` 及 `gc.h` 中其声明（perm 清位归清扫步）。
- `gcMarkSlot`（:220-235）MARK 分支替换为：

```c
  GcConcurrent* c = heap->conc;
  if (c == NULL || (!c->validating && !gcIsMarking(heap))) {
    return;  // 无 major 周期：MARK 模式不置色（minor/full 的 FORWARD 路径已在上方分派）
  }
  MsObj* obj = slot->as.obj;
  if (c->validating) {
    gcVisitPush(vm, obj);  // 校验态：访问队列（MS_OBJ_VISIT 作访问位，不污染 MARK 位）
    return;
  }
  gcShade(heap, *slot);
```
  并在 `gcMarkSlot` 之前加静态函数：

```c
static void gcVisitPush(MsVM* vm, MsObj* obj) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  if (gcIsYoung(heap, obj) || (obj->flags & MS_OBJ_VISIT) != 0) {
    return;
  }
  obj->flags |= MS_OBJ_VISIT;
  MS_ARRAY_PUSH(c->visit, c->visitCount, c->visitCap, obj);
}
```
- `src/obj/obj.h` 追加 `#define MS_OBJ_VISIT ((ms_u8)(1u << 6))  // 校验访问位（gcDebugValidateMarks；仅测试模式置位）`。
- `gcHeapBytes`（:207-210）改为 `youngBytes + (oldBytes - oldFree) + permBytes + slabBytes`（空闲段不计入"在用"）。
- `msVmAllocGuard`（:319-330）替换为：

```c
bool msVmAllocGuard(MsVM* vm) {
  // T027 触发口径：总量（空闲段不计）≥ HEAP_MAX → 安全点同步 full + OOM 判定；
  // 阶段 OFF 且 oldActive ≥ heapGoal → 安全点启动 major 周期（STW#1）。分配点只记账不回收。
  // heapGoal 初值即下限（gcHeapInit），conc == NULL 时照此判定（gcPhaseLoad 读堆字段，无需求助特判）
  GcHeap* heap = vm->heap;
  size_t total = heap->youngBytes + (heap->oldBytes - heap->oldFree) + heap->permBytes + heap->slabBytes;
  if (total >= heap->threshold) {
    heap->gcPendingFull = true;
  } else if (gcPhaseLoad(heap) == GC_PHASE_OFF && gcOldActive(heap) >= heap->heapGoal) {
    heap->gcPendingFull = true;
  }
  return false;
}
```
  文件头 `#include "gc/gc_sweep.h"`。

- [x] **Step 4.4: 实现——`src/gc/gc_mark.c`**（Task 3 版本之上：头文件与下列函数；线程相关 `gcThreadMain` 归 Task 5）

追加 include：`<math.h>`、`"gc/gc_old.h"`、`"gc/gc_sweep.h"`、`"gc/gc_stats.h"`、`"obj/obj_func.h"`、`"plat/plat_time.h"`；
追加宏 `GC_ASSIST_MAX_OBJECTS 256`（单次 assist 对象数上限）、`GC_MARK_BATCH 256`（每步对象数上限）、
`GC_MARK_BATCH_BYTES (16u * 1024u)`（每步字节上限）。

**GC 锁改可重入（mutator）**——minor GC 全程持锁（Step 4.5(c)），其晋升经 `gcOldAlloc` 再次取锁；SRWLOCK / pthread
mutex 不可重入，尾块恰好写满时晋升落入慢路径即自死锁。以 owner + 深度实现重入（GC 线程从不嵌套，走同一入口）：

`src/plat/plat_thread.h` 声明、`.c` 两段实现：

```c
ms_u64 platThreadId(void);  // 调用线程标识，恒非 0（仅作相等比较：GC 锁重入判定）
```
```c
ms_u64 platThreadId(void) { return (ms_u64)GetCurrentThreadId(); }     // Win32 段
ms_u64 platThreadId(void) { return ((ms_u64)pthread_self() << 1) | 1u; }  // POSIX 段（左移保非 0 且单射）
```

`gc_mark.h` `GcConcurrent` 追加 `PlatAtomic lockOwner;  // 持锁线程标识（0 = 无人）`、`int32_t lockDepth;  // 重入深度（仅持锁者读写）`；
`gc_mark.c` 以此**替换** Task 3 版 `gcLock/gcUnlock`：

```c
void gcLock(MsVM* vm) {
  GcConcurrent* c = vm->heap->conc;
  MS_ASSERT(c != NULL);
  ms_u64 self = platThreadId();
  if (platAtomicLoad(&c->lockOwner, memory_order_relaxed) == self) {
    c->lockDepth++;  // 重入：持锁的 mutator 在嵌套路径再次取锁（minor 晋升期分配、锁区间内 STW）
    return;
  }
  platMutexLock(&c->lock);  // 非 owner 读到陈旧值也无害：只会多等一次互斥量
  platAtomicStore(&c->lockOwner, (ms_i64)self, memory_order_relaxed);
  c->lockDepth = 1;
}

void gcUnlock(MsVM* vm) {
  GcConcurrent* c = vm->heap->conc;
  MS_ASSERT(c != NULL && platAtomicLoad(&c->lockOwner, memory_order_relaxed) == platThreadId());
  if (--c->lockDepth > 0) {
    return;
  }
  platAtomicStore(&c->lockOwner, 0, memory_order_relaxed);
  platMutexUnlock(&c->lock);
}
```

`gcConcurrentFree` 之后追加（屏障慢路径与锁的实装），并把 `gc.h` 两处契约注释补全为最终措辞（Task 2 审查的注释
自含性建议；原"锁区间内调用将自死锁"的因由已随可重入锁失效，改述为纪律）：

```c
// 结构性变更（realloc/memmove/清零等）与 GC 扫描互斥：并发基础设施存在（heap->conc != NULL）即持 GC 锁。
// 加/解锁对同一稳定谓词求值（conc 仅在首次 major 置位、heapFree 清除），故无需回传加锁状态——
// 不存在"丢弃返回值 → 永久持锁"的误用类（MSVC 的 C 模式无法对丢弃返回值做编译期强制）。
// 代价：首次 major 之后阶段 OFF 时也取一次锁——GC 线程此时休眠，为无竞争锁；Push/Set/Put 单槽写不经本锁。
// 纪律：锁区间内只做内存结构变更（无分配/无安全点），conc 在区间内无翻转窗口
```

```c
// 删除屏障（spec §4）：槽即将脱离扫描面（count--/墓碑/clear）时对其旧值调用——MARKING 期 shade(旧值) 防失联。
// 协议：先把旧值拷入局部（或在结构变更前对仍在位的槽调用）→ 结构变更 → 对旧值置色（置色在锁区间外进行：
// 区间内只做结构变更）。置色晚于断链是安全的：清扫须待 mutator 停在回边安全点，而调用点处于 C 直线段中
```

```c
void gcWriteBarrierSlow(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal) {
  GcHeap* heap = vm->heap;
  gcLock(vm);
  gcShade(heap, *slot);   // Yuasa 删除：被覆写的旧值不失联
  gcShade(heap, newVal);  // Dijkstra 插入：新值对黑宿主可见
  *slot = newVal;         // 写入与 GC 线程的整对象扫描互斥（消除 16 字节 MsValue 撕裂读）
  gcUnlock(vm);
  gcCardMarkIfCross(heap, host, newVal);  // T026 标卡（区间表仅 mutator 改写：锁外安全）
}

void gcWriteBarrierRemoveSlow(MsVM* vm, MsValue* slot) {
  GcHeap* heap = vm->heap;
  gcLock(vm);
  gcShade(heap, *slot);
  gcUnlock(vm);
}

void gcWriteBarrierLock(MsVM* vm) {
  if (vm->heap->conc != NULL) {  // 基础设施存在即加锁（阶段无关）：谓词在堆生命周期内稳定，加/解锁对称
    gcLock(vm);
  }
}

void gcWriteBarrierUnlock(MsVM* vm) {
  if (vm->heap->conc != NULL) {
    gcUnlock(vm);
  }
}

void gcShade(GcHeap* heap, MsValue v) {
  if (v.kind != MS_VAL_OBJ) {
    return;
  }
  MsObj* obj = v.as.obj;
  if ((obj->flags & MS_OBJ_MARK) != 0 || gcIsYoung(heap, obj)) {
    return;  // 已置色 / young（major 不回收 young；其 old 目标由 STW#1 young 走查覆盖）
  }
  obj->flags |= MS_OBJ_MARK;
  GcConcurrent* c = heap->conc;
  if (c->markIdle) {  // 终止握手撤销：新工作入队即唤醒 GC 线程
    c->markIdle = false;
    platCondSignal(&c->wake);
  }
  MS_ARRAY_PUSH(c->gray, c->grayCount, c->grayCap, obj);
}

void gcBornOldNote(MsVM* vm, size_t bytes) {
  GcHeap* heap = vm->heap;
  if (heap->conc == NULL || !gcIsMarking(heap)) {
    return;
  }
  GcConcurrent* c = heap->conc;
  c->assistDebt += bytes;  // 按分配量分摊标记（23 §8）
  c->markTotalEst += bytes;
}

// 对象扫描（持锁）：开放 upvalue 的 location 是 VM 栈槽——仅由 STW 根扫描覆盖，标记方不读
static void gcScanObject(MsVM* vm, MsObj* obj) {
  if (obj->type == MS_OBJ_UPVALUE) {
    MsObjUpvalue* u = (MsObjUpvalue*)obj;
    if (u->location != &u->closed) {
      return;
    }
  }
  gcMarkChildren(vm, obj);  // MARK 模式：gcMarkSlot → gcShade（young 目标跳过）
}

// 出栈扫描至多 maxObjects 个对象（字节预算 GC_MARK_BATCH_BYTES：单对象超限独占一步）；false = 队列已空
static bool gcMarkStepLocked(MsVM* vm, int32_t maxObjects) {
  GcConcurrent* c = vm->heap->conc;
  if (c->grayCount == 0) {
    return false;
  }
  size_t bytes = 0;
  for (int32_t n = 0; n < maxObjects && c->grayCount > 0; n++) {
    MsObj* obj = c->gray[--c->grayCount];
    gcScanObject(vm, obj);
    bytes += obj->size;
    if (bytes >= GC_MARK_BATCH_BYTES) {
      break;
    }
  }
  c->markScannedBytes += bytes;
  return true;
}
```

```c
// perm 永不清扫：每周期全数置灰（对象头走查，不读字段），其子引用经扫描保活；STW#2 再走一遍补扫周期内新建者
static void gcEnqueuePerm(GcHeap* heap) {
  for (const GcBlock* blk = heap->permBlocks; blk != NULL; blk = blk->next) {
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < blk->bump; obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      gcShade(heap, msValueObj(obj));
    }
  }
}

// young 走查（STW#1，持锁）：逐对象 markFn，仅给非 young 目标置色——覆盖"Young 对象独占引用的 old 对象"
// （spec §5 基例；young 对象本身不置色：major 不回收 young）
static void gcWalkYoung(MsVM* vm) {
  GcHeap* heap = vm->heap;
  for (MsObj* obj = (MsObj*)heap->youngFrom; (ms_u8*)obj < heap->youngBump;
       obj = (MsObj*)((ms_u8*)obj + obj->size)) {
    gcMarkChildren(vm, obj);
  }
}

static void gcThreadStart(MsVM* vm) {
  vm->heap->gcThreadOff = true;  // Task 4：GC 线程尚未接入——周期一律由 mutator 同步完成（Task 5 替换）
}

// assist（持锁，mutator；23 §8）：all = 排空（STW#2）；否则配额 = 欠账 × 剩余标记量 / (heapGoal − oldActive)，
// 单次至多 GC_ASSIST_MAX_OBJECTS 个对象——比例随标记进度动态变化
static void gcAssistLocked(MsVM* vm, bool all) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  ms_i64 t0 = platTimeMonotonicNs();
  size_t active = gcOldActive(heap);
  double headroom = (double)(heap->heapGoal > active ? heap->heapGoal - active : 1);  // 分母下限 1
  ms_u64 remaining = c->markTotalEst > c->markScannedBytes ? c->markTotalEst - c->markScannedBytes : 0;
  double quota = all ? HUGE_VAL : (double)c->assistDebt * (double)remaining / headroom;
  c->assistDebt = 0;
  ms_u64 before = c->markScannedBytes;
  int32_t n = 0;
  while (c->grayCount > 0 && (all || (n < GC_ASSIST_MAX_OBJECTS &&
                                      (double)(c->markScannedBytes - before) < quota))) {
    (void)gcMarkStepLocked(vm, 1);
    n++;
  }
  heap->assistCount++;
  heap->assistBytes += c->markScannedBytes - before;
  heap->assistNs += (ms_u64)(platTimeMonotonicNs() - t0);
}
```

（同文件追加宏 `GC_STW2_MAX_QUEUE 4096`、`GC_STW2_MAX_ABORTS 4`。）

```c
// STW#2（持锁，mutator）：重扫 roots + perm → 排空残余灰 → 统计 → 置 SWEEPING（清扫游标已备）。
// false = 本次放弃（重扫后队列过长且放弃次数未满：保持 MARKING，GC 线程续跑，稍后重试）
static bool gcStw2Locked(MsVM* vm) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  ms_i64 t0 = platTimeMonotonicNs();
  gcMarkRoots(vm);
  gcEnqueuePerm(heap);
  if (!heap->gcThreadOff && c->grayCount > GC_STW2_MAX_QUEUE && c->stw2Aborts < GC_STW2_MAX_ABORTS) {
    c->stw2Aborts++;
    c->markIdle = false;
    platCondSignal(&c->wake);
    return false;
  }
  gcAssistLocked(vm, true);  // 排空残余灰（计入 assist 统计）
  c->markIdle = true;
  heap->majorCount++;  // 标记终止即计一次 major
  ms_u64 stw2Ns = (ms_u64)(platTimeMonotonicNs() - t0);
  gcStatSample(heap->stw2Ns, &heap->stw2Count, stw2Ns);
  heap->majorNs += (c->lastStw1Ns + stw2Ns) / 1000u;  // major STW 总量（29 §4 口径）
  platAtomicStore(&heap->phase, GC_PHASE_SWEEPING, memory_order_relaxed);
  gcSweepBegin(vm);
  platCondSignal(&c->wake);
  return true;
}

void gcMajorStart(MsVM* vm) {  // STW#1（23-gc §4 阶段 1）
  GcHeap* heap = vm->heap;
  MS_ASSERT(gcPhaseLoad(heap) == GC_PHASE_OFF);
  gcConcurrentEnsure(vm);
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  heap->collecting = true;
  ms_i64 t0 = platTimeMonotonicNs();
  c->grayCount = 0;
  c->markIdle = false;
  c->stw2Aborts = 0;
  c->markScannedBytes = 0;
  c->markTotalEst = gcOldActive(heap) + heap->permBytes;  // perm 对象在 STW#1 全部入灰队列，属本周期标记量（spec §6）
  c->assistDebt = 0;
  platAtomicStore(&heap->phase, GC_PHASE_MARKING, memory_order_relaxed);  // 先置位：gcMarkSlot 进入置色态
  gcMarkRoots(vm);      // 固定 roots（栈/globals/upvalue 对象/IC/异常/模块表/intern）
  gcEnqueuePerm(heap);
  gcWalkYoung(vm);
  gcThreadStart(vm);
  platCondSignal(&c->wake);
  c->lastStw1Ns = (ms_u64)(platTimeMonotonicNs() - t0);
  gcStatSample(heap->stw1Ns, &heap->stw1Count, c->lastStw1Ns);
  heap->collecting = false;
  gcUnlock(vm);
}
```

```c
void gcMajorSafepoint(MsVM* vm) {  // MARKING 期安全点（23-gc §6 握手）
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  if (gcPhaseLoad(heap) == GC_PHASE_MARKING) {  // 持锁复核（GC 线程可推进阶段）
    heap->collecting = true;
    if (heap->gcThreadOff) {
      // GC 线程停用：无人推进清扫——本安全点同步完成整个周期（STW#2 → 清扫全部 → finalize）
      (void)gcStw2Locked(vm);
      while (gcSweepStep(vm)) {
      }
      gcSweepFinalize(vm);
    } else if (c->markIdle) {
      (void)gcStw2Locked(vm);  // GC 线程已排空：STW#2（清扫交 GC 线程）
    } else if (c->assistDebt > 0) {
      gcMarkRoots(vm);  // 栈重扫：新入栈对象尽早置色，减小 STW#2
      gcAssistLocked(vm, false);
    }
    heap->collecting = false;
  }
  gcUnlock(vm);
}

void gcMajorFinishMark(MsVM* vm) {  // 同步完成的 STW#2（不放弃）
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  if (gcPhaseLoad(heap) == GC_PHASE_MARKING) {
    heap->collecting = true;
    c->stw2Aborts = GC_STW2_MAX_ABORTS;  // 同步路径必须排空
    (void)gcStw2Locked(vm);
    heap->collecting = false;
  }
  gcUnlock(vm);
}

void gcMajorFinish(MsVM* vm) {  // 同步完成：标记 → 清扫全部 → finalize（→ OFF）；无周期 no-op
  GcHeap* heap = vm->heap;
  if (heap->conc == NULL || gcPhaseLoad(heap) == GC_PHASE_OFF) {
    return;
  }
  gcMajorFinishMark(vm);
  gcLock(vm);
  heap->collecting = true;
  while (gcSweepStep(vm)) {
  }
  gcSweepFinalize(vm);
  heap->collecting = false;
  gcUnlock(vm);
}

void gcSetGcThreadEnabled(GcHeap* heap, bool enabled) {
  heap->gcThreadOff = !enabled;
}

// 测试模式校验（spec §5）：标记完成后自 roots 遍历，返回"可达但未置色"的非 young 对象数（0 = 三色不变式成立）。
// 以 MS_OBJ_VISIT 作访问位（独立访问队列：不污染灰队列与 MARK 位），结束清位
int32_t gcDebugValidateMarks(MsVM* vm) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  MS_ASSERT(gcPhaseLoad(heap) != GC_PHASE_OFF);  // 须在标记完成、清扫开始前调用
  gcLock(vm);
  c->validating = true;
  c->visitCount = 0;
  gcMarkRoots(vm);
  gcWalkYoung(vm);  // young→old 边由 STW#1 的 young 走查覆盖：一并校验（young 对象本身不入访问队列）
  for (int32_t i = 0; i < c->visitCount; i++) {
    gcScanObject(vm, c->visit[i]);  // validating 态：gcMarkSlot → gcVisitPush
  }
  int32_t bad = 0;
  for (int32_t i = 0; i < c->visitCount; i++) {
    MsObj* obj = c->visit[i];
    if ((obj->flags & MS_OBJ_MARK) == 0) {
      bad++;
    }
    obj->flags &= (ms_u8)~MS_OBJ_VISIT;
  }
  c->validating = false;
  gcUnlock(vm);
  return bad;
}
```

- [x] **Step 4.5: 实现——`src/gc/gc_young.c`**（追加 `#include "gc/gc_mark.h"`、`"gc/gc_sweep.h"`）

(a) `gcCopyOf`（:40-74；授予尺寸保留 `dest->size = granted` 已随 Task 3 返工落地，勿删）：`promote` 去掉 `heap->fullEvac ||`；入口断言改 `MS_ASSERT(gcIsYoung(heap, src));`；
`dest->flags` 一行改为（晋升副本的诞生色：MARKING 期即黑——构造直填豁免，spec §5）：

```c
  dest->flags = (ms_u8)(MS_OBJ_AGE(age) | (src->flags & MS_OBJ_PERMANENT) |
                       (promote ? gcBornFlags(heap) : 0));
```

(b) `gcForwardSlot`（:76-125）整体替换：

```c
// FORWARD 模式槽修正（gc.c gcMarkSlot 分派入口——收集期热路径）：young 复制/转发；
// minor 下 old/perm/slab/large 不动（T027：old 回收归标记-清扫，非移动）
void gcForwardSlot(MsVM* vm, MsValue* slot) {
  if (slot->kind != MS_VAL_OBJ) {
    return;
  }
  GcHeap* heap = vm->heap;
  MsObj* t = slot->as.obj;
  if (!gcIsYoung(heap, t)) {
    return;
  }
  slot->as.obj = (t->flags & MS_OBJ_FORWARDED) != 0 ? t->next : gcCopyOf(vm, t);
  if (heap->cardScanOwner != NULL && gcYoungSide(heap, slot->as.obj)) {
    // 粘性卡：old/perm/slab 宿主槽仍指 young（to-space 副本）→ 收尾清卡后重标宿主卡
    MS_ARRAY_PUSH(heap->sticky, heap->stickyCount, heap->stickyCap, heap->cardScanOwner);
  }
}
```

(c) `gcMinor`：两处断言之后加 `bool lk = heap->conc != NULL; if (lk) { gcLock(vm); }`（T027：与 GC 线程步互斥），
函数末尾（最后的 `MS_ASSERT(heap->grayCount == 0);` 之前）`if (lk) { gcUnlock(vm); }`；
`heapGoal` 初始化处 `MS_GC_FULL_FLOOR` 改 `heap->fullFloor`（Task 1 已改）。

(d) 删除 `keepalivePermanent` 与疏散式 `gcCollectAll` 整段（:333-472，含其前注释块 :325-331），替换为：

```c
// 强制 full（23-gc §2 强制路径；T036 runtime.gc() 复用）：gcMinor + 同步完整 major 周期（spec §2）。
// 周期进行中则先同步完成之（gcMajorFinish 幂等）。仅经安全点/显式调用进入——同 minor 的调度面安全契约
void gcCollectAll(MsVM* vm) {
  gcMajorFinish(vm);
  gcMinor(vm);
  vm->heap->gcPending = false;  // young 已空：溢出待收失义（T026 语义）
  gcMajorStart(vm);
  gcMajorFinish(vm);
}
```

(e) `gcSafepoint`（:474-501）整体替换：

```c
void gcSafepoint(MsVM* vm) {
  GcHeap* heap = vm->heap;
  if (heap->collecting) {
    return;  // 防御：收集期内不得重入（markFn 内无分配，正常不可达）
  }
  if (heap->stress) {
    gcMinor(vm);  // 诊断压测（T026 语义不变：诊断门不消费 gcPendingFull；MS_FORCE_GC 同设时 STRESS 优先）
    return;
  }
  if (heap->forceGc) {
    gcCollectAll(vm);  // T027 诊断开关 MS_FORCE_GC：每安全点强制 full
  }
  GcPhase phase = gcPhaseLoad(heap);
  if (phase == GC_PHASE_SWEEP_DONE) {
    gcSweepFinalize(vm);  // 清扫已完：释放待释放块、重算 heapGoal、阶段 → OFF
    phase = GC_PHASE_OFF;
  }
  if (phase == GC_PHASE_MARKING) {
    gcMajorSafepoint(vm);  // 终止握手（STW#2）/ assist
  }
  if (heap->gcPendingFull) {
    heap->gcPendingFull = false;
    size_t total = heap->youngBytes + (heap->oldBytes - heap->oldFree) + heap->permBytes + heap->slabBytes;
    if (total >= heap->threshold) {
      gcCollectAll(vm);  // HEAP_MAX：同步 full（周期进行中亦先完成）
      total = heap->youngBytes + (heap->oldBytes - heap->oldFree) + heap->permBytes + heap->slabBytes;
      if (total >= heap->threshold) {
        snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory (MS_GC_HEAP_MAX=%llu)",
                 (unsigned long long)heap->threshold);
        vm->hasError = true;  // 安全点处置槽：PRE_DISPATCH 即接管，无分配方 NULL 传播面
        return;
      }
    } else if (gcPhaseLoad(heap) == GC_PHASE_OFF && gcOldActive(heap) >= heap->heapGoal) {
      // pacer：按当前值复核（标志是分配点记下的提示——同一安全点的强制 full 或 SWEEP_DONE finalize 可能已让条件
      // 不再成立；不复核会多跑一轮）；oldActive ≥ heapGoal → 启动 major 周期（STW#1）
      gcMajorStart(vm);
      if (heap->gcThreadOff) {
        gcMajorFinish(vm);  // GC 线程停用：同点同步完成
      }
    }
  }
  // 待收（曾溢出）或主动线（young ≥ 7/8：先于溢出回收，短命对象不外溢 old）
  if (heap->gcPending || heap->youngBytes >= heap->youngSize - (heap->youngSize >> 3)) {
    heap->gcPending = false;
    gcMinor(vm);
  }
}
```

- [x] **Step 4.6: 实现——slab 按 arena 清扫、perm/slab 清扫步、统计行、字段清理**

`src/obj/slab.h/.c`：`msSlabSweep` 替换为按 arena（调用方持 GC 锁）：

```c
void msSlabSweepArena(GcHeap* heap, int pool, GcSlabArena* a);  // slab.h：gcSweepStep 每步一个 arena
```
```c
// major 清扫的 arena 面（gc/gc_sweep.c 每步一个 arena，调用方持 GC 锁）：在用未置色且非永久的 chunk 回收入池
// （幸存 chunk 的 MARK 位随清扫清除）；池类均无 freeFn。minor 不得调用（FORWARD 模式不置色，会误判活 chunk）
void msSlabSweepArena(GcHeap* heap, int pool, GcSlabArena* a) {
  size_t chunkSize = heap->slabChunk[pool];
  ms_u8* data = arenaData(a);
  for (int32_t i = 0; i < a->chunkCount; i++) {
    if (!chunkInUse(a, i)) {
      continue;  // free-list 回收洞 / 未发 chunk：无有效对象头可判
    }
    MsObj* obj = (MsObj*)(data + (size_t)i * chunkSize);
    if (obj->flags & (MS_OBJ_MARK | MS_OBJ_PERMANENT)) {
      obj->flags &= (ms_u8)~MS_OBJ_MARK;
    } else {
      chunkRetire(heap, (MsSlabPool)pool, a, i, obj);
    }
  }
}
```
`msSlabAlloc` 的 `obj->flags = 0;` 改 `obj->flags = gcBornFlags(heap);  // T027 分配色（spec §5）`，其后
（`heap->slabCount++;` 之后）加 `gcBornOldNote(vm, chunkSize);`。

`gc_sweep.c`：`gcSweepBegin` 追加 `heap->sweepPermCursor = heap->permBlocks; heap->sweepPool = 0;
heap->sweepArena = heap->slabArena[0];`（include `obj/slab.h`）；`gcSweepStep` 末尾 `return false;` 之前插入：

```c
  if (heap->sweepPermCursor != NULL) {  // perm 永不清扫：仅清标记位（下轮可重新置色）
    GcBlock* blk = heap->sweepPermCursor;
    heap->sweepPermCursor = blk->next;
    for (MsObj* obj = (MsObj*)blk->base; (ms_u8*)obj < blk->bump; obj = (MsObj*)((ms_u8*)obj + obj->size)) {
      obj->flags &= (ms_u8)~MS_OBJ_MARK;
    }
    return true;
  }
  while (heap->sweepPool < MS_SLAB_COUNT &&
         (heap->slabChunk[heap->sweepPool] == 0 || heap->sweepArena == NULL)) {  // 跳过无 chunk 尺寸/已走完的池
    heap->sweepPool++;
    heap->sweepArena = heap->sweepPool < MS_SLAB_COUNT ? heap->slabArena[heap->sweepPool] : NULL;
  }
  if (heap->sweepPool >= MS_SLAB_COUNT) {
    return false;
  }
  GcSlabArena* arena = heap->sweepArena;
  heap->sweepArena = arena->next;
  msSlabSweepArena(heap, heap->sweepPool, arena);
  return true;
```

perm 清位步会走查 perm 链：`gc_old.c` 的 `gcPermAlloc` 追加新块须与它互斥——把函数体纳入
`bool lk = gcLockIfActive(vm); … gcUnlockIfActive(vm, lk);`（函数内无屏障调用，无嵌套取锁）。

字段清理：`gc.h` 删 `fullEvac`、`deadBlocks` 两字段（及 `gc.c` init/free 对应行、Task 3 的临时复位两行与步骤 (e) 的
`MS_OBJ_FREE` 跳过均随疏散函数整体删除）；`gc_old.h` 删 `bool live;`。
`gc_sweep.h` 的 `gcSweepFinalize` 注释改为最终措辞——本任务起 GC 锁对 mutator 可重入，持锁调用（`gcMajorSafepoint` /
`gcMajorFinish` 的同步周期）与未持锁调用（`gcSafepoint` 的 SWEEP_DONE 分支）皆可：
`void gcSweepFinalize(MsVM* vm);  // 释放待释放块 + 重算 heapGoal + 阶段 → OFF（内部自取 GC 锁；对 mutator 可重入）`

`src/vm/vm.c` `msVmFree`（`gc: major total=` 行之后；include `gc/gc_stats.h`）：

```c
      // T027 major 统计（29 §4：STW 两段分位；assist / 清扫 / 存活）
      fprintf(stderr, "gc: major=%llu stw1 p50=%lluus p99=%lluus stw2 p50=%lluus p99=%lluus\n",
              (unsigned long long)vm->heap->majorCount, (unsigned long long)gcStwPercentile(vm->heap, 1, 0.5),
              (unsigned long long)gcStwPercentile(vm->heap, 1, 0.99), (unsigned long long)gcStwPercentile(vm->heap, 2, 0.5),
              (unsigned long long)gcStwPercentile(vm->heap, 2, 0.99));
      fprintf(stderr, "gc: major assist=%llu sweep=%lluus live=%llu\n",
              (unsigned long long)vm->heap->assistCount, (unsigned long long)(vm->heap->sweepNs / 1000u),
              (unsigned long long)vm->heap->majorLiveBytes);
```

- [x] **Step 4.7: T026 单测迁移**（`tests/unit/test_gc_young.c`；头文件追加 `gc/gc_mark.h`、`gc/gc_sweep.h`）

(a) `fullEvacReclaimsOldGarbage`（:369-419）整体替换，`main` 表中同名项改为 `majorSweepReclaimsOldGarbage`：

```c
TEST(majorSweepReclaimsOldGarbage) {  // T027：old 垃圾经标记-清扫出账（非移动）；幸存者同址；heapGoal 重算
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  gcSetGcThreadEnabled(vm.heap, false);  // 确定性：同步完成
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue) * 3);
  vm.stackTop = 3;
  vm.stack[0] = msValueNil();  // 幸存者 root 槽
  vm.stack[1] = msValueNil();  // 垃圾制造槽
  vm.stack[2] = msValueNil();  // young 幸存者槽（full 前）
  TestNode* keep = youngNode(&vm, 0xA1);
  vm.stack[0] = msValueObj(&keep->head);
  gcMinor(&vm);
  gcMinor(&vm);  // 两轮存活 → 晋升 old（age2）
  MsObj* keepOld = vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, keepOld) && gcRangeFind(h, (ms_u8*)keepOld) != NULL);
  for (int i = 0; i < 5; i++) {  // 制造 old 垃圾：逐个 root→晋升→失根
    TestNode* junk = youngNode(&vm, (ms_u64)(0x100 + i));
    vm.stack[1] = msValueObj(&junk->head);
    gcMinor(&vm);
    gcMinor(&vm);
    EXPECT(ctx, !gcIsYoung(h, vm.stack[1].as.obj));
    vm.stack[1] = msValueNil();  // 失根：old 垃圾
  }
  size_t activeBefore = gcOldActive(h);
  TestNode* yng = youngNode(&vm, 0x77);  // young 幸存者（root）：full 的 minor 复制（age1 仍 young）
  vm.stack[2] = msValueObj(&yng->head);
  gcCollectAll(&vm);
  EXPECT(ctx, gcOldActive(h) < activeBefore);   // old 垃圾出账（空闲段不计入 oldActive）
  EXPECT(ctx, h->oldFree > 0 || h->oldBytes < activeBefore);
  EXPECT(ctx, h->heapGoal != SIZE_MAX);         // pacer 已按存活重算
  EXPECT(ctx, h->heapGoal >= gcOldActive(h));
  MsObj* keepNow = vm.stack[0].as.obj;
  EXPECT(ctx, keepNow == keepOld);              // 非移动：幸存者原址
  EXPECT_EQ(ctx, 0xA1, (long long)((TestNode*)keepNow)->magic);  // 误扫/漏扫即失败
  MsObj* yngNow = vm.stack[2].as.obj;
  EXPECT(ctx, yngNow != &yng->head && gcIsYoung(h, yngNow));  // young 幸存者经 minor 复制
  EXPECT_EQ(ctx, 0x77, (long long)((TestNode*)yngNow)->magic);
  EXPECT(ctx, (yng->head.flags & MS_OBJ_FORWARDED) != 0 && yng->head.next == yngNow);  // 转发金丝雀
  EXPECT(ctx, !vm.hasError);
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}
```

(b) `permBitOldChainEvacuates`（:640-670）整体替换，表项改名 `permBitOldChainFollowsReachability`：

```c
TEST(permBitOldChainFollowsReachability) {  // PERMANENT 位而居 old 链（非 perm 链）：随可达性回收（obj.h 居所门控）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  TestNode* node = youngNode(&vm, 0x5EED);
  node->head.flags |= MS_OBJ_PERMANENT;  // 测试直构：PERMANENT 位 + （随后）old 链居所
  vm.stack[0] = msValueObj(&node->head);
  gcMinor(&vm);
  gcMinor(&vm);  // 两轮存活晋升 old：PERMANENT 位经 gcCopyOf 携带（obj.h 契约）
  MsObj* oldAddr = vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, oldAddr) && gcRangeFind(h, (ms_u8*)oldAddr) != NULL);
  EXPECT(ctx, oldAddr->flags & MS_OBJ_PERMANENT);
  gcCollectAll(&vm);  // 有根：存活（非移动——同址）
  MsObj* surv = vm.stack[0].as.obj;
  EXPECT(ctx, surv == oldAddr);
  EXPECT(ctx, surv->flags & MS_OBJ_PERMANENT);
  EXPECT_EQ(ctx, 0x5EED, (long long)((TestNode*)surv)->magic);
  vm.stackTop = 0;    // 失根：保身仅限 from-space（young）——old 链死面无此优待
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);      // 回收（残留即泄漏）
  EXPECT_EQ(ctx, 0, (long long)gcOldActive(h));   // 占位成为空闲段
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}
```

(c) `heapGoalTriggersPendingFull`（:490-515）整体替换（`main` 表项名不变）：

```c
TEST(heapGoalTriggersPendingFull) {  // oldActive ≥ heapGoal：guard 置 gcPendingFull → 安全点启动 major 周期 → 同步完成计数
  setEnv("MS_GC_STRESS", "");  // 受控非 stress（诊断门不消费 gcPendingFull）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcCollectAll(&vm);  // 先行 full：heapGoal 离开 SIZE_MAX
  ms_u64 majors = h->majorCount;
  EXPECT(ctx, majors >= 1);
  h->heapGoal = 1024;  // 手工微阈：slab 在用字节越过即触发
  h->gcPendingFull = false;
  int spins = 0;
  while (!h->gcPendingFull && spins++ < 1000) {
    MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
    EXPECT(ctx, u != NULL);
    if (u == NULL) {
      break;
    }
  }
  EXPECT(ctx, h->gcPendingFull);  // oldActive（old+slab）≥ heapGoal 经 guard 置位
  EXPECT_EQ(ctx, (long long)majors, (long long)h->majorCount);  // 分配点只记账不回收
  gcSafepoint(&vm);      // 安全点：STW#1 启动周期
  gcMajorFinish(&vm);    // 同步完成（单测不依赖 GC 线程时序）
  EXPECT_EQ(ctx, (long long)(majors + 1), (long long)h->majorCount);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, !h->gcPendingFull);
  EXPECT(ctx, !vm.hasError);  // 微阈的是 goal 非 HEAP_MAX：不触 OOM
  msVmFree(&vm);
}
```

(d) 注释适配（不改断言）：文件内 "full 疏散" 相关注释改为"同步 major"；`:367` 分节注释改
`// ---- 整堆回收（T027 起：minor + 同步标记-清扫 major）----`；`test_gc_basic.c:234` 注释中"疏散式 full"改"同步 full"。

- [x] **Step 4.8: 跑测通过**

Run: `cmake --build build; ctest --test-dir build -R "gc_mark|gc_young|gc_basic" --output-on-failure`
Expected: `gc_mark` 23 用例 PASS（Task 3 的 16 + Step 4.0 的 1 + 本任务 6）；`gc_young` 20 用例 PASS；`gc_basic` 14 用例 PASS

- [x] **Step 4.9: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure` → `100% tests passed, 0 tests failed out of 197`
Commit: `✨ feat(gc): synchronous mark-sweep major replacing evacuating full GC`

- [x] **Step 4.10: 审查后返工**（spec ✅ / 质量 With fixes；最终代码已并入上方对应代码块，此处列范围）

1. **`heapGoal` 初值 = `MS_GC_FULL_FLOOR`**（用户裁决）。计划在守卫里写的 `heap->conc == NULL ||` 本意是"无并发基础设施时
   视阶段为 OFF"，却写成了无条件置 pending——每个 VM 的首个安全点必跑一轮 major（空堆微秒级；Task 5 起还会在那里创建
   GC 线程）。`gcPhaseLoad` 直接读堆字段、与 `conc` 无关，该分支本就多余。它还歪打正接地暴露了 T026 的潜在漏洞：只分配
   大对象、从不 minor 的程序，`heapGoal` 永驻 `SIZE_MAX`，死大对象要到 4GB 硬上限才回收。改法三处：
   - `src/gc/gc.c` `gcHeapInit`：`heap->heapGoal = SIZE_MAX;` → `heap->heapGoal = heap->fullFloor;`（`fullFloor` 含 env 覆盖
     已在 :62-69 就位）；`msVmAllocGuard` 删 `heap->conc == NULL ||`（见 Step 4.3 代码块）
   - `src/gc/gc_young.c` `gcMinor`：删除"首轮 full 前 pacer 基线"块（`if (heap->heapGoal == SIZE_MAX) {…}` 及其两行注释）——
     初值不再是 `SIZE_MAX`，该块成为死代码
   - 测试：`fullFloorEnv` 增两条初值断言；新增 `largeOnlyGrowthTriggersPacer`；`automaticMajorViaSafepoint` 与
     `heapGoalTriggersPendingFull` 里"heapGoal 离开 SIZE_MAX"的注释改为"先行 full：清场，得到按存活重算的 heapGoal"
2. **assist 欠账接线**（spec §6"每次 old 侧分配（晋升/溢出/large/slab）"）：`gcBornOldNote` 只接了 `msSlabAlloc`。改进
   `src/gc/gc_old.c` 的 `gcOldAlloc`（快/慢路径汇合处，`gcUnlockIfActive` 之前）与 `gcLargeAlloc`（`gcUnlockIfActive` 之前）：
   `gcBornOldNote(vm, obj->size);  // old 侧分配记账（spec §6）——所有 old 侧入口由构造覆盖`（在锁内）。slab 侧保持
3. **`markTotalEst` 计入 `permBytes`**：`gcMajorStart` 的 `c->markTotalEst = gcOldActive(heap);` →
   `gcOldActive(heap) + heap->permBytes`——全部 perm 对象在 STW#1 入灰队列、属本周期标记量；不含它们会让"剩余标记量"提前归零，
   配额为 0 却清空欠账（见 Step 4.4 代码块）。spec §6 公式同步澄清；`gc_mark.h` 的 `markTotalEst` 字段注释改为
   `本周期标记量估计（STW#1 时 oldActive + permBytes + 周期内 old 分配）`
4. **`gcCollectAll` 清 `gcPending`**（质量审查 I2：T026 语义回归）：`gcMinor(vm);` 之后加
   `vm->heap->gcPending = false;  // young 已空：溢出待收失义（T026 语义）`。否则过期的待收标志让同一/下一安全点多跑一次 minor，
   幸存者白长一岁（`MS_FORCE_GC=1` 下每个安全点长两岁）
5. **屏障慢路径测试**（质量审查 I1，已实证的覆盖空洞）：仓库外实验删掉 Dijkstra 插入置色或 Yuasa 删除置色，全部测试仍绿——
   同步模式下 `MARKING` 只存在于 `gcMajorStart → gcMajorFinish` 窗口内，期间无字节码执行，其余用例的屏障写都发生在阶段 OFF、
   走快路径。补确定性用例 `barrierSlowPathsShadeDuringMarking`（无需线程），并做**变异检查**取证：临时注掉
   `gcWriteBarrierSlow` 的 `gcShade(heap, newVal)` → 用例须红；还原后注掉两处 `gcShade(heap, *slot)` → 须红；还原转绿
6. **文本级**：(a) `gc.h` `gcSafepoint` 契约注释改为六分支顺序（下方）；(b) 删 `gc_mark.h` 中与 `gc.h` 重复的四个屏障原型
   （`gc.h` 是唯一声明处：内联快路径与 `obj_list.c`/`obj_map.c` 依赖它；`gc_mark.h` include `gc.h`，无消费者依赖重复份），
   原位留一行 `// 屏障 API（msWriteBarrier/gcWriteBarrierRemove 及慢路径、结构性变更锁）的声明与契约见 gc/gc.h`；
   (c) `gc_mark.c` include 组内字母序（`gc/gc_stats.h` 先于 `gc/gc_sweep.h`）；(d) `plat_thread.c` POSIX `platThreadId` 的注释
   "左移保非 0 且单射"改为"左移保非 0；近似单射（主流平台成立）"——它是可重入锁判定的承重墙，不宜过claim；
   (e) 两处失实注释：`obj.h:36` 的"随可达性疏散/回收"改"随可达性回收（标记-清扫，非移动）"；`test_obj_string.c:226` 的
   `msSlabSweep` 改 `msSlabSweepArena`。历史叙述类注释（`test_class.c`、`test_obj_map.c`）不动

`gc.h` `gcSafepoint` 注释：
```c
// 安全点（T027 触发裁决，spec §6）：仅 VM 回边（反向 JMP / FOR_ITER 入口）调用——此处无跨操作码裸指针存活。
// 顺序：MS_GC_STRESS 诊断门（仅 minor）→ MS_FORCE_GC 强制 full → SWEEP_DONE finalize → MARKING 握手（STW#2）/ assist
// → gcPendingFull 处置（总量 ≥ HEAP_MAX：同步 full + OOM 判定；否则复核 oldActive ≥ heapGoal 通过才 STW#1）
// → gcPending（young 溢出待收）或 young ≥ 7/8：minor。分配点自身永不回收
void gcSafepoint(MsVM* vm);
```

新增 4 个用例（`test_gc_mark.c`，置于 `automaticMajorViaSafepoint` 之后；`main` 表依次追加；`gc_mark` 现 23 → **27**）。
第 1 项的 `fullFloorEnv` 增量与 `largeOnlyGrowthTriggersPacer`、第 2/3 项的 `oldAllocationFeedsAssistDebt`、第 4 项的
`forcedFullClearsMinorPending` 在旧代码（`aab1dea47`）下均为红；屏障用例在旧代码下为绿（它是覆盖补全，敏感性靠变异检查证明）：

```c
TEST(barrierSlowPathsShadeDuringMarking) {  // MARKING 窗口内的屏障慢路径：插入屏障立即置色新值、删除屏障置色被覆写/被删的旧值
                                            //（删任一 gcShade 即红——同步模式下其余用例的屏障写都发生在阶段 OFF、走快路径）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  gcSetGcThreadEnabled(vm.heap, false);
  MsObjList* holder = oldListRaw(&vm);  // old 宿主：其槽位不在 STW#1 的 young 走查内，子对象留到 STW#2 才被扫到
  msVmPush(&vm, msValueObj(&holder->head));
  TestNode* overwritten = oldNode(&vm, 0xF);  // 仅由 holder[0] 持有的 old 白对象
  TestNode* removed = oldNode(&vm, 0xE);      // 仅由 holder[1] 持有
  TestNode* inserted = oldNode(&vm, 0xD);     // 仅由 C 指针持有（非 root）
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&overwritten->head)));
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&removed->head)));
  gcMajorStart(&vm);  // STW#1：roots 置灰（holder）；三个 old 对象仍白
  EXPECT(ctx, !(overwritten->head.flags & MS_OBJ_MARK) && !(removed->head.flags & MS_OBJ_MARK) &&
              !(inserted->head.flags & MS_OBJ_MARK));
  EXPECT(ctx, msObjListSet(&vm, holder, 0, msValueNil()));  // 覆写慢路径的 Yuasa：旧值置色
  EXPECT(ctx, overwritten->head.flags & MS_OBJ_MARK);
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&inserted->head)));  // 慢路径的 Dijkstra：新值立即置色
  EXPECT(ctx, inserted->head.flags & MS_OBJ_MARK);
  MsValue out = msValueNil();
  EXPECT(ctx, msObjListRemoveAt(&vm, holder, 1, &out));  // 删除屏障：被删旧值置色
  EXPECT(ctx, out.as.obj == &removed->head && (removed->head.flags & MS_OBJ_MARK));
  gcMajorFinishMark(&vm);
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);
  EXPECT(ctx, !(overwritten->head.flags & MS_OBJ_FREE));  // 已失根但本周期存活（下轮才回收）：误收即并入空闲段
  EXPECT(ctx, !(removed->head.flags & MS_OBJ_FREE));
  EXPECT_EQ(ctx, 0xF, (long long)overwritten->magic);
  EXPECT_EQ(ctx, 0xE, (long long)removed->magic);
  EXPECT_EQ(ctx, 0xD, (long long)((TestNode*)holder->items[1].as.obj)->magic);
  msVmFree(&vm);
}

TEST(largeOnlyGrowthTriggersPacer) {  // heapGoal 初值 = 下限：只分配大对象、从不 minor 的程序也能触发 pacer
  setEnv("MS_GC_FULL_FLOOR", "65536");
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);  // 排除"无并发基础设施"的特判：只验证阈值口径
  EXPECT_EQ(ctx, 65536, (long long)h->heapGoal);
  (void)gcLargeAlloc(&vm, 40 * 1024);
  (void)msVmAllocGuard(&vm);
  EXPECT(ctx, !h->gcPendingFull);  // 40K < 64K
  (void)gcLargeAlloc(&vm, 40 * 1024);
  (void)msVmAllocGuard(&vm);
  EXPECT(ctx, h->gcPendingFull);  // 80K ≥ 64K：无需任何 minor
  EXPECT_EQ(ctx, 0, (long long)h->minorCount);
  msVmFree(&vm);
  setEnv("MS_GC_FULL_FLOOR", "");
}
```

`fullFloorEnv`（Task 1 用例）在 `EXPECT_EQ(ctx, 16 * 1024 * 1024, (long long)vm.heap->fullFloor);` 与
`EXPECT_EQ(ctx, 65536, (long long)vm.heap->fullFloor);` 之后各加一行同值的 `heapGoal` 断言（注释：`// 初值 = 下限`）。

```c
TEST(oldAllocationFeedsAssistDebt) {  // spec §6：每次 old 侧分配（晋升/large/slab）都计入 assist 欠账；perm 属本周期标记量
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  gcMajorStart(&vm);
  GcConcurrent* c = h->conc;
  EXPECT_EQ(ctx, (long long)(gcOldActive(h) + h->permBytes), (long long)c->markTotalEst);
  size_t debt = (size_t)c->assistDebt;  // STW#1 清零
  (void)gcOldAlloc(&vm, 48);
  (void)gcLargeAlloc(&vm, 40 * 1024);
  EXPECT_EQ(ctx, (long long)(debt + 48 + 40 * 1024), (long long)c->assistDebt);
  gcMajorFinishMark(&vm);
  gcMajorFinish(&vm);
  msVmFree(&vm);
}

TEST(forcedFullClearsMinorPending) {  // gcCollectAll 内含 minor：过期的 gcPending 不得让下一安全点多跑一次 minor
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcCollectAll(&vm);
  h->gcPending = true;  // 白盒：模拟 young 溢出遗留的待收标志
  gcCollectAll(&vm);
  EXPECT(ctx, !h->gcPending);
  msVmFree(&vm);
}
```

Run: `cmake --build build` → `ctest --test-dir build -R "gc_mark|gc_young|gc_basic" --output-on-failure` → `gc_mark` 27、`gc_young` 20、
`gc_basic` 14；变异检查两轮各须红、还原后绿；`cmake --build build --clean-first` → 全量 197 → 三种 env 配置；另跑
`MS_FORCE_GC=1` 与 `MS_GC_FULL_FLOOR=4096` 各一遍全量（本返工改动了触发口径）。

审查中未采纳的建议（记录以免重复提出）：`MS_FORCE_GC=1` 与 HEAP_MAX 同安全点双 full（仅诊断路径，第二次只剩 OOM 判定之用）；
`gcDebugValidateMarks` 在 release 下无 `conc == NULL` 防护（测试专用 API，Debug 断言已覆盖）；`heapGoalTriggersPendingFull`
里 `gcSafepoint` 后的显式 `gcMajorFinish`（no-op 的防御写法）。

Commit: `🐛 fix(gc): heap goal starts at the floor, assist debt on every old allocation, barrier slow-path coverage`

落地：`e75a223a1`（spec ✅ / 质量 **Ready to merge: Yes**；197/197 × 5 配置；`gc_mark` 27）。变异检查经审查员独立复现。
自报偏离 `obj_list.c` 扩容后新槽位置 nil + 回归用例 `reservedSlotsStartNil`：独立探针实验证实旧代码在整套件里
**恰一次**读到未初始化槽位（就在屏障用例自身），168 个脚本 fixture × 3 配置的生产路径零命中——判"越界但可接受，不应回退"。

- [x] **Step 4.11: 第二轮返工——屏障槽位契约**（质量审查主项：全部 21 处屏障调用点的"过期槽位"审计）

**契约**：混合写屏障慢路径执行 `gcShade(heap, *slot)`（Yuasa），会**解引用**槽位里的旧值。因此传入屏障的槽位在调用时刻
须持有 nil 或当前有效的对象引用。审计结论：暴露面不在界内/链上的槽（它们被扫描保活，不可能过期），而恰在三类
**"屏障会读、扫描器永不看"的暗槽**——若其留存过期指针，并发标记下 Yuasa 读到它：所指对象若是普通 old 对象，已成空闲节点
（`type = 0xFF`），入灰后 `gcMarkChildren` 越界读 mark 函数表；若是死 large 对象，块已 `free()`，是真正的 use-after-free。
所有非屏障的 GC 读点均经核实不触碰暗槽——过期槽位的**唯一解引用入口就是屏障慢路径**。Task 4 同步模式下不可达
（MARKING 窗口内无字节码/容器操作），Task 5 接入 GC 线程后全部成为生产路径，故现在收口。四项修复 + 三项杂项：

1. **L1** `src/obj/obj_list.c` `msObjListRemoveAt`：既有锁区间内（`gcWriteBarrierUnlock` 之前）
   `list->items[list->count] = msValueNil();`——memmove + `count--` 之后恰好置空成为新尾槽的那个槽。由此立起不变式
   **"list 的 `[count, cap)` 恒为 nil"**（`listGrow`/`msObjListReserve` 已立，此处补齐后 `Insert` 尾插与 `shapeWriteSlot`
   的 nil 垫长一并覆盖）
2. **L2** 同文件 `msObjListClear`：删除屏障循环之后，在 `gcWriteBarrierLock/Unlock` 内把 `[0, count)` 置 nil 再 `count = 0`
   （nil 为全零表示，同 `msObjMapClear` 的做法；**必须持锁**——nil 化与"扫描器已读到旧 count"竞态会产生 16B 撕裂读）
3. **M1** `src/obj/obj_map.c` `msObjMapRemove`（`gcWriteBarrierRemove(vm, &oldValue);` 之后）与 `src/vm/dunder.c` 的 map 删除
   路径（同型的两次 `gcWriteBarrierRemove` 之后）：`s->key = msValueNil(); s->value = msValueNil();`。屏障读的是局部拷贝，
   墓碑不在任何扫描面/探测面上（`mapProbe` 等全部按 `state` 门控跳过），清空无需持锁
4. **U1** `src/vm/generator.c` `relinkUpvalues`：整个循环纳入 `gcWriteBarrierLock/Unlock`（`closed` 的写与扫描器
   "读 `location == &closed` 后读 `closed`"必须互斥，否则引入新的撕裂读）；`*slot = u->closed;` 之后
   `u->closed = msValueNil();`。另在 `src/vm/call.c` 的 upvalue 关闭路径（`u->location = &u->closed;` 之前）加
   `MS_ASSERT(u->closed.kind == MS_VAL_NIL);  // 开放期 closed 恒为 nil（创建时置、重开时清）——屏障的 Yuasa 读依赖之`
5. `msObjListReserve` 的 `realloc` + 置 nil 纳入 `gcWriteBarrierLock/Unlock`（与同型的 `listGrow` 一致；今日只因调用方
   都作用于新建 young list 而安全）
6. 杂项：(a) `src/obj/obj.h` 的 `MS_OBJ_PERMANENT` 尾注释（现 206 列，硬限 150）整段移到 `#define` 上方并按 ≤ 150 列折行，
   文字不变；(b) `gc.h` 的 `heapGoal` 字段注释改为
   `// major 触发目标：初值 = fullFloor；每轮 finalize 按 max(存活 × goalRatio, fullFloor) 重算`；(c) `oldAllocationFeedsAssistDebt`
   里恒为 0 的 `debt` 变量改为先 `EXPECT_EQ(ctx, 0, (long long)c->assistDebt)`、分配后直接断 `48 + 40 * 1024`

回归测试（红 → 绿）：
- `tests/unit/test_obj_list.c` 新增 `vacatedSlotsStayNil`：push ×3 → `RemoveAt(2)` 后 `items[2]` 为 nil（删末元素时该槽立即
  成为"仅存引用"）→ `RemoveAt(0)` 后 `count == 1`、`items[1]` 为 nil → `Insert(1, …)` 尾插后 `count == 2` → `Clear` 后
  `[0, cap)` 全为 nil
- `tests/unit/test_obj_map.c` 新增 `tombstonePayloadCleared`：put 后 remove，扫描 `slots` 找到恰一个 `MS_MSS_TOMBSTONE`，
  其 `key`/`value` 均为 nil
- U1 不另写用例：`test_generator` 既有的挂起→恢复→再挂起用例都会走到新断言。红的证据 = 临时还原 `relinkUpvalues` 的
  修正（Debug 构建）→ `test_generator.exe` 在该断言处中止；恢复后全绿
- 两个容器用例的构造方式（VM/list/map 的建立、`MsValue` 构造）遵循各自测试文件的既有写法

绊线（免解引校验 `*slot` 的有效性）与生成器的并发用例**延至 Task 5 Step 5.0**：它是检测器而非修复，Task 4 同步模式下
除自身单测外无处可跑；Task 5 的并发压测才是它发挥作用、也是检验误报的地方。

Run: `cmake --build build` → `ctest --test-dir build --output-on-failure` → 197（`obj_list` 33、`obj_map` +1）；
`cmake --build build --clean-first` → 全量 × 三配置 + `MS_FORCE_GC=1`
Commit: `🐛 fix(gc): barrier slot contract - vacated list slots, map tombstone payload and reopened upvalue cleared to nil`

落地：`356cbd07e`（零偏离；clean-first 零警告；197/197 × 缺省 / `MS_GC_YOUNG_KB=4` / `MS_GC_STRESS=1` / `MS_FORCE_GC=1`；
`obj_list` 33、`obj_map` 34、`generator` 28、`gc_mark` 27）。红：`vacatedSlotsStayNil` 6 处、`tombstonePayloadCleared` 1 处、
U1 断言中止——均经 spec 复审独立复现。复审裁定：L1/L2/U1/Reserve 该持锁的都持了且区间内只含结构变更；M1 免锁成立
（四分支枚举：扫描器横跨摘链 → 载荷本周期有效；扫描器后取锁 → mutex handoff 必见摘链；载荷非 OBJ → `kind` 4B 按位原子，
撕裂组合不可解引用；载荷为 OBJ → 删除屏障阻塞使读取先于置 nil）；`[count, cap) ≡ nil` 全仓闭合，"屏障会读的暗槽"清零。
实现者的疑虑 (a)(b) 均成立，但 (a) 前提①的表述需修正：竞态窗口内 stale 到访可达，封死窗口的是删除屏障的阻塞与
`kind` 的原子性，不是"不在扫描面上"。

**Task 4 关闭**（`aab1dea47` + 返工一 `e75a223a1` + 返工二 `356cbd07e`；三轮 spec ✅、质量最终 **Yes**）。转入 Task 5 Step 5.0 的
承接项：(1) 三处"16 字节 MsValue"注释与实测不符（`sizeof(MsValue) == 40`，SLICE 成员撑大 union；`kind` 4B 按位原子）；
(2) M1 两位点的免锁注释只写了论证的第一层，须补全；(3) M1 隐式依赖"单对象扫描在一次持锁内完成"——须在扫描驱动处钉住；
(4) 质量审查的 Important（既有代码）：OP_YIELD 快照写入面（栈 `realloc`+`memcpy`、`co->links`/`co->parked` 的 push）未持锁——
即 Step 5.6，已跟踪。

- [x] **Step 4.12: 追加修复——Release-only 偶发崩溃（Task 4 引入的崩溃面 + 既存的测试缺陷）**

Task 5 返工的 spec 复审员在 MinSizeRel（NDEBUG）下跑全量时遇到 `gc_basic` SEGFAULT（`permanentSurvives`），归因为"T026 遗留、
不构成合规问题"。控制者未采信——它只回溯到 Task 4 完成，没有验证基线，"Task 5 之前就有"不等于"T027 之前就有"——派独立诊断
（临时 worktree；Release 构建内嵌 VEH 探针 + `/MAP` 符号化）：

- 触发率：基线 `ebee06715` **0/1600**；Task 3 末 `a80abb2d2` 0/500；**Task 4 首个提交 `aab1dea47` 6/500**；HEAD 16/1600
  （p ≈ 1.4e-4）；HEAD + 修复 0/1300。**崩溃面由本分支引入**，首个引入提交 = `aab1dea47`
- **两层根因**：① 既存的测试缺陷——`tests/unit/test_gc_basic.c` 的 `permanentSurvives`（约 :209）用 `MS_OBJ_ITERATOR` 类型
  分配 `TestNode`，却没像同文件其余用例那样 `gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode)`；进程级 mark 表被 `msVmInit` 重注册为
  生产 `iterMark`，后者按 `MsObjIter` 布局扫描 `TestNode`，越界读到对象尾部填充字节——垃圾 `kind` 恰为 `MS_VAL_OBJ`(4) 时
  垃圾指针进入 GC。② T027 的崩溃面——基线只有 FORWARD 模式，`gcForwardSlot` 按地址范围过滤、不解引用，故一直无害；Task 4 的
  `gcWalkYoung` 在 MARK 模式下对 young 空间每个对象过 markFn → `gcMarkSlot` → `gcShade`：`obj->flags & MS_OBJ_MARK` 先于
  `gcIsYoung` 求值，无条件解引用。Debug 不崩：CRT 以 0xCD 填充新内存，永不等于 4
- 崩溃栈：`gcShade` ← `gcMarkSlot` ← `msObjIterMarkChildren` ← `gcMarkChildren` ← `gcWalkYoung` ← `gcMajorStart` ←
  `gcCollectAll` ← `permanentSurvives`；相关性实验：崩溃 ⟺ 垃圾 kind 字节 == 4（4/4/4）
- 审查员归因的修正：dead-walk 自保复制只是缺陷的**入口**，致命的是新增的 MARK 模式扫描。T027 使任何 markFn 注册错误从
  "静默过滤"变为"野指针崩溃"——把潜伏的未定义行为显影，方向正确，但报错位置远离犯错位置

修复在**测试侧**；**不改库侧 `gcShade`**（对垃圾指针加 NULL/范围检查只能挡住一种形态，是在给未定义行为打掩护）：
1. `permanentSurvives` 在 `msVmInit` 之后补 `gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);`（与其余用例同构）
2. **审计全部单测**的同一纪律：凡以 `MS_OBJ_ITERATOR` 类型分配 `TestNode` 载荷的用例，须在 `msVmInit` 之后、任何 GC 之前
   注册测试 markFn（FORWARD 模式下越界读被范围检查掩盖，但仍是未定义行为）。控制者初查另有：`tests/unit/test_gc_young.c`
   的 `statsLinesShape`（约 :688）用了未注册的节点；`test_gc_mark.c` 的 `slotRefValidity` 若以 `youngNode` 分配亦同
3. 验证：Debug 全量；`cmake --preset msvc` → `cmake --build build --config MinSizeRel` → 受影响用例单独锤打 ≥1000 次 +
   `test_gc_basic` 整体 ≥300 次，零崩溃且退出码全 0；完成后恢复 `cmake --preset debug` 并 `--clean-first` 重建、全量回归
Commit: `🐛 fix(tests): register iterator markFn in every gc test using TestNode payloads`

落地：`8b303d76d`（仅测试侧 +8 行）。审计 30 个文件 964 个 `TEST`：以 `MS_OBJ_ITERATOR` 分配 `TestNode` 载荷的 28 例在提交后全部
满足 `msVmInit → gcSetMarkFn → 首次分配`；控制者的两个候选一证一伪——`statsLinesShape` 证实（200 个全死节点，仅纪律违规）、
`slotRefValidity` **不分配 `TestNode`**（证伪）。实测既存违规共 8 例（`permanentSurvives` 为唯一实际暴露面：PERMANENT 死走
复制后留在 young，被 `gcWalkYoung` 过 `iterMark`；其余为全死节点或用例内无 GC 的纪律违规）。MinSizeRel 锤打：`gc_basic 10`
修复前 **27/1000** 崩溃（在改动前以 HEAD 代码构建复现——证明锤打可检出）→ 修复后 **0/2000**；`gc_basic` 整体 0/1000；
其余被改用例各 0/500；MinSizeRel 全量 ×4 均 201。恢复 Debug 后全新重建，三配置各 201。`build\` 已回到 Ninja Debug
（切回后清除了 MSVC 生成器留下的 152 项残留，保持单一 `ms.exe`）。库侧未动。

---

## Task 5: GC 线程、混合屏障激活、assist 与并发清扫

接入 GC 标记线程（每步持锁）、STW#2 终止握手（含放弃重试）、安全点 assist 配额、minor GC 锁、slab arena epoch、
协程 YIELD 锁。此后默认 VM 的 major 周期并发执行。

**Files:**
- Modify: `src/gc/gc_mark.c/.h`、`gc_sweep.c`、`gc.h`（`sweepArenaEnd`/`slabSeq`）、`src/obj/slab.c/.h`（arena `seq`/`sweptCycle`、
  诞生色、绊线 `msSlabChunkInUse`）、`src/vm/vm.c`（OP_YIELD）
- Test: `tests/unit/test_gc_mark.c`（+6：Step 5.0 的 1 + Step 5.1 的 5）

- [x] **Step 5.0: 屏障槽位绊线**（Task 4 审计遗留；先于 GC 线程接入落地——并发压测期的诊断武器）

Task 4 审计确立的**屏障槽位契约**（spec §4）：传入屏障的槽位在调用时刻须持有 nil 或当前有效的对象引用；过期指针的唯一
解引用入口就是屏障慢路径的 Yuasa 读。契约靠纪律维持，需要一个**免解引**的 Debug 绊线把违例钉在出事点——判断过期指针
是否有效不能先解引用，绊线自身不得触发 UAF。

`src/gc/gc_mark.c` 新增（声明入 `gc_mark.h`；非 static，便于 Debug 单测直接调用）：

```c
// 屏障槽位契约的免解引校验（Debug 绊线；返回 false = 槽位持有过期/悬垂引用）。判定只用堆的结构性知识，
// 确认落在存活的常规块内之后才读 flags：young 活跃侧 [youngFrom, youngBump) → 有效，非活跃半空间 → 过期；
// 区间注册表查不到 → 过期（finalize 已除名并释放的块在此显形，无需解引用）；块在待释放表内 → 过期；
// slab arena（注册表项 block == NULL）→ 该 chunk 须在用；常规块内存恒映射 → 读 flags，含 MS_OBJ_FREE → 过期。
// 盲区：指向块内 bump 之上的零基区的垃圾指针
bool gcSlotRefValid(MsVM* vm, const MsValue* v);
```

调用点：`gcWriteBarrierSlow` 与 `gcWriteBarrierRemoveSlow` 入口各加 `MS_ASSERT(gcSlotRefValid(vm, slot));`
（`MS_ASSERT` 在 NDEBUG 下为空，Release 零开销；只校验 `*slot`——`newVal` 是 mutator 当前持有的值）。slab 在用判定需要
`src/obj/slab.c/.h` 暴露 `bool msSlabChunkInUse(const GcHeap* heap, const MsObj* obj);`（遍历 `slabArena[pool]` 链，
命中 arena 后查 `chunkInUse` 位图；arena 已在区间注册表内——`slab.c` 的 `arenaNew`）。

测试（`test_gc_mark.c` 新增 `slotRefValidity`，`main` 表追加）：nil / 活 old（置色） / perm → true；清扫后未 finalize 时：
空闲节点 → false、待释放的 large 块 → false；finalize 后同一 large 指针 → false（区间已除名）；young 对象分配后 → true，
`gcMinor` 后（无根）→ false；在用的 slab chunk → true。
**全量回归零误报**：绊线生效后 clean-first 全量 × 三配置 + `MS_FORCE_GC=1` 须 197——任何断言命中都是一条真实的契约违例，
报告并修复（不得放宽绊线）。本任务后续并发用例若触发断言，同样按违例处理。

Task 4 关闭时转入的三项卫生（随 Step 5.0 的提交落地）：
- (1) 三处注释"16 字节 MsValue"与实测不符——`sizeof(MsValue) == 40`（union 被 25B 的 `MS_VAL_SLICE` 成员撑到 32B）。改为不依赖
  具体字节数的表述（如"多字 `MsValue`：`kind` 4B 按位原子，读方先查 `kind` 后解引用"）。位置：`src/gc/gc.h`
  （`msWriteBarrier` 快路径注释）、`src/gc/gc_mark.c`（`gcWriteBarrierSlow` 的写入注释）、`src/obj/obj_list.c`
  （`msObjListClear` 的锁注释）
- (2) M1 两位点（`src/obj/obj_map.c` `msObjMapRemove`、`src/vm/dunder.c` DU_MAP_REMOVE 的载荷清空处）注释补全为完整论证：
  `// 免锁依据：载荷置 nil 在程序序上后于紧邻的删除屏障——载荷为 OBJ 时屏障取锁，必阻塞到并发扫描该对象结束；
  //  载荷非 OBJ 时 kind（4B）按位原子，撕裂组合拼不出 MS_VAL_OBJ。前提：单对象扫描在一次持锁内完成。勿删/挪屏障`
- (3) 在扫描驱动 `gcMarkStepLocked` 的注释里钉住前提：`// 一次 markFn 调用（单对象完整走查）在一次持锁内完成、中途不释放——
  //  map 的 seq 链摘除与墓碑载荷清空的无锁改动（obj_map.c）依赖此前提`

- [x] **Step 5.1: 写失败测试**（用例表追加 `concurrentCycleKeepsGraph, deletionBarrierKeepsOldValue,
  mutatorAssistQuota, stwDurationsReported, bornDuringSweepNotSwept`；头文件追加 `#include "obj/obj_func.h"`、`#include "obj/slab.h"`）

```c
TEST(deletionBarrierKeepsOldValue) {  // Yuasa 删除：灰宿主旧值被覆写后仍存活——即使仅被黑色诞生对象直填引用
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);  // 确定性：STW#1 后无人扫描，holder 保持灰、a 保持白
  TestNode* a = oldNode(&vm, 0xDE1);
  MsObjList* holder = oldListRaw(&vm);
  EXPECT(ctx, msObjListPush(&vm, holder, msValueObj(&a->head)));
  msVmPush(&vm, msValueObj(&holder->head));  // 栈 root 仅持 holder
  gcMajorStart(&vm);
  EXPECT(ctx, (holder->head.flags & MS_OBJ_MARK) != 0);  // 灰：置色未扫描
  EXPECT_EQ(ctx, 0, (int)(a->head.flags & MS_OBJ_MARK));  // a 仍白
  MsObjList* bornList = oldListRaw(&vm);  // MARKING 期诞生：黑（本周期不扫描）
  EXPECT(ctx, (bornList->head.flags & MS_OBJ_MARK) != 0);
  bornList->items = malloc(sizeof(MsValue));  // 构造直填（不经屏障——模拟 BUILD_*/拷贝路径）
  bornList->items[0] = msValueObj(&a->head);
  bornList->count = 1;
  bornList->cap = 1;
  msVmPush(&vm, msValueObj(&bornList->head));  // 栈同时持黑色诞生对象
  EXPECT(ctx, msObjListSet(&vm, holder, 0, msValueNil()));  // 覆写灰宿主槽：删除屏障 shade(a)
  gcMajorFinishMark(&vm);
  EXPECT(ctx, (a->head.flags & MS_OBJ_MARK) != 0);  // 无删除屏障则仅黑色对象引用 → 白 → 误收
  EXPECT_EQ(ctx, 0, (long long)gcDebugValidateMarks(&vm));
  gcMajorFinish(&vm);
  EXPECT_EQ(ctx, 0xDE1, (long long)a->magic);  // 存活且完好（误收即并入空闲段）
  EXPECT(ctx, (a->head.flags & MS_OBJ_FREE) == 0);
  msVmFree(&vm);
}

TEST(mutatorAssistQuota) {  // assist 配额：GC 线程被按住时，分配欠账驱动 mutator 在安全点有界分摊标记
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  GcConcurrent* c = h->conc;
  c->threadHold = true;  // 测试手段：GC 线程创建后仅休眠（mutator 独自分摊）
  const int32_t kNodes = 600;  // > 单次 assist 上限 256：一次 assist 不可能排空
  MsObjList* graph = msObjListNew(&vm);
  EXPECT(ctx, graph != NULL);
  msVmPush(&vm, msValueObj(&graph->head));
  for (int32_t i = 0; i < kNodes; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;  // minor 可移动 young graph：经 root 槽重取
    EXPECT(ctx, msObjListPush(&vm, graph, msValueObj(&n->head)));
  }
  gcMajorStart(&vm);  // STW#1：graph 置灰入队；GC 线程被按住
  ms_u64 assists = h->assistCount;
  (void)oldNode(&vm, 0x5EED);  // 分配风暴（晋升产生 assist 欠账）
  gcSafepoint(&vm);  // 欠账 > 0 且线程未排空 → 配额 assist
  EXPECT_EQ(ctx, (long long)(assists + 1), (long long)h->assistCount);  // 恰一次 assist
  EXPECT(ctx, h->assistBytes > 0);            // mutator 分摊了标记
  EXPECT(ctx, c->grayCount > 0);              // 配额有界：未排空
  EXPECT_EQ(ctx, GC_PHASE_MARKING, (int)gcPhaseLoad(h));
  c->threadHold = false;
  gcMajorFinish(&vm);
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  msVmFree(&vm);
}
```

```c
TEST(concurrentCycleKeepsGraph) {  // 真线程：标记期间 mutator 经屏障改图（删旧插新）；周期后逐槽校验和正确
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  const int32_t kNodes = 400;
  MsObjList* graph = msObjListNew(&vm);
  EXPECT(ctx, graph != NULL);
  msVmPush(&vm, msValueObj(&graph->head));  // 栈 root 槽
  for (int32_t i = 0; i < kNodes; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);  // 槽 i 恒持 magic = i+1 的节点：校验和恒定
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
    EXPECT(ctx, msObjListPush(&vm, graph, msValueObj(&n->head)));
  }
  ms_u64 sum = ((ms_u64)kNodes * ((ms_u64)kNodes + 1)) / 2;
  for (int round = 0; round < 6; round++) {  // 多轮：交错覆盖"GC 线程先行 / mutator 先行"
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
    gcMajorStart(&vm);  // STW#1
    for (int32_t i = round % 2; i < kNodes; i += 2) {  // 标记期改图：原位换新节点（删旧 + 插新）
      TestNode* fresh = oldNode(&vm, (ms_u64)i + 1);
      graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
      EXPECT(ctx, msObjListSet(&vm, graph, i, msValueObj(&fresh->head)));
      gcSafepoint(&vm);  // 回边安全点：assist / 终止握手
    }
    gcMajorFinish(&vm);  // 同步收尾（GC 线程可能已自行完成）
    EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
    graph = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;
    ms_u64 got = 0;
    for (int32_t i = 0; i < kNodes; i++) {  // 逐槽校验：误收即 ASan UAF 或魔数损坏
      got += ((TestNode*)graph->items[i].as.obj)->magic;
    }
    EXPECT_EQ(ctx, (long long)sum, (long long)got);
  }
  EXPECT(ctx, h->majorCount >= 6);
  msVmFree(&vm);
}

TEST(stwDurationsReported) {  // STW 两段时长统计：样本数 = 周期数；分位单调；P99 宽裕上限（防退化闸）并打印实测
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  for (int round = 0; round < 8; round++) {
    (void)oldNode(&vm, (ms_u64)round + 1);
    gcCollectAll(&vm);
  }
  EXPECT_EQ(ctx, 8, (long long)h->stw1Count);
  EXPECT_EQ(ctx, 8, (long long)h->stw2Count);
  EXPECT(ctx, gcStwPercentile(h, 1, 0.5) <= gcStwPercentile(h, 1, 0.99));
  EXPECT(ctx, gcStwPercentile(h, 2, 0.5) <= gcStwPercentile(h, 2, 0.99));
  unsigned long long p99a = gcStwPercentile(h, 1, 0.99);
  unsigned long long p99b = gcStwPercentile(h, 2, 0.99);
  fprintf(stderr, "gc: stw1 p50=%lluus p99=%lluus stw2 p50=%lluus p99=%lluus\n",
          (unsigned long long)gcStwPercentile(h, 1, 0.5), p99a, (unsigned long long)gcStwPercentile(h, 2, 0.5), p99b);
  // 目标口径 P99 < 500µs（29 §4，Release 基准）：Debug 断言取 100ms 宽裕上限防退化，实测值供佐证
  EXPECT(ctx, p99a < 100000 && p99b < 100000);
  EXPECT(ctx, h->majorNs > 0);  // major STW 总量累计（gc: major total）
  msVmFree(&vm);
}
```

```c
TEST(bornDuringSweepNotSwept) {  // SWEEPING 期诞生：old 对象白（清扫上界快照之后）；slab chunk 所在 arena 未清扫则黑，
  MsVM vm;                       // 二者均不被本周期回收；arena 清扫步为黑 chunk 清位
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  GcConcurrent* c = h->conc;
  c->threadHold = true;  // GC 线程仅休眠：清扫步由 gcMajorFinish 显式驱动
  MsObj* seedChunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));  // 预置 arena（属本周期清扫范围）
  EXPECT(ctx, seedChunk != NULL);
  gcMajorStart(&vm);
  gcMajorFinishMark(&vm);  // → SWEEPING
  MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, chunk != NULL && (chunk->flags & MS_OBJ_MARK) != 0);  // arena 尚未清扫 → 黑
  // 无 old 块 → 空闲不足 → 惰性 assist 清扫（含该 arena：黑 chunk 保活并清位；白 seedChunk 回池）
  MsObj* born = gcOldAlloc(&vm, 64);
  EXPECT_EQ(ctx, 0, (int)born->flags);  // 白：STW#2 快照之后分配，清扫不触及
  gcMajorFinish(&vm);
  EXPECT(ctx, (born->flags & MS_OBJ_FREE) == 0);         // 未并入空闲段
  EXPECT_EQ(ctx, 0, (int)(born->flags & MS_OBJ_MARK));   // 白诞生：清扫不改其色
  EXPECT_EQ(ctx, 0, (int)(chunk->flags & MS_OBJ_MARK));  // 黑 chunk：arena 清扫步清位（下轮可重新置色）
  EXPECT_EQ(ctx, 1, (long long)h->slabCount);            // 在用 chunk 未回池
  c->threadHold = false;
  msVmFree(&vm);
}
```

- [x] **Step 5.2: 确认失败**

Run: `cmake --build build 2>&1 | Select-String -Pattern "error" | Select-Object -First 8`
Expected: 编译错误（`GcConcurrent` 无 `threadHold` 成员）

- [x] **Step 5.3: 实现——GC 线程（`src/gc/gc_mark.c/.h`）**

`gc_mark.h` `GcConcurrent` 追加 `bool threadHold;  // 测试手段：置位则 GC 线程仅休眠（mutator 独自分摊/驱动清扫）`。
`gc_mark.c`：删除 Task 4 的 `gcThreadStart` 桩，替换为：

```c
// GC 标记线程主循环（23-gc §10：1 mutator + 1 GC 线程）：每步持锁（一批对象 / 一块或一个 arena），
// 步间解锁让出；无工作时条件变量休眠。MARKING 排空 → 置 markIdle（终止握手）；SWEEPING 清完 → SWEEP_DONE
static void gcThreadMain(void* arg) {
  MsVM* vm = (MsVM*)arg;
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  gcLock(vm);
  for (;;) {
    if (c->exit) {
      break;
    }
    bool worked = false;
    GcPhase phase = gcPhaseLoad(heap);
    if (!c->threadHold && phase == GC_PHASE_MARKING) {
      worked = gcMarkStepLocked(vm, GC_MARK_BATCH);
      if (!worked) {
        c->markIdle = true;
      }
    } else if (!c->threadHold && phase == GC_PHASE_SWEEPING) {
      worked = gcSweepStep(vm);
      if (!worked) {
        platAtomicStore(&heap->phase, GC_PHASE_SWEEP_DONE, memory_order_relaxed);  // 待 mutator 安全点 finalize
      }
    }
    if (!worked) {
      platCondWait(&c->wake, &c->lock);  // 释放锁休眠；唤醒后重判（含虚假唤醒）
      continue;
    }
    gcUnlock(vm);  // 步间让出：mutator 的屏障写与分配慢路径得以插入
    platThreadYield();
    gcLock(vm);
  }
  gcUnlock(vm);
}

static void gcThreadStart(MsVM* vm) {
  GcHeap* heap = vm->heap;
  GcConcurrent* c = heap->conc;
  if (c->threadTried || heap->gcThreadOff) {
    return;
  }
  c->threadTried = true;
  if (!platThreadCreate(&c->thread, gcThreadMain, vm)) {
    c->thread = NULL;
    heap->gcThreadOff = true;  // 降级：mutator 自行标记（安全点同点同步完成）
  }
}
```

已知且接受的瞬态（勿当缺陷修）：快照尾块在 STW#2 之后、被清扫之前遭封口（mutator 慢路径 / `gcLargeAlloc` 超越）时，
封口节点位于 `[sweepEnd, bump)` 而不在 `sweepRegular` 的走查范围内——空闲链重建后它被丢弃（`freeBytes`/`oldFree` 对称减账），
该块余量搁置至下一轮清扫（届时它已非快照尾块，走查至 `bump` 即回收）。Task 3 第二轮返工已封住它的活性面：这种
"尚待清扫的快照尾块"封口时**不**入 `partialBlocks`（先入链会被 `sweepRegular` 再次入链而成环，`gcFreeListTake` 活锁）——
窗口内该余量暂不可分配，由清扫后的重建入链恰一次。

- [x] **Step 5.4: 实现——slab arena epoch 与分配锁**

`gc.h`：`GcSlabArena` 追加 `ms_u64 seq;  // 创建序号（本周期清扫范围快照的判据）`、
`ms_u64 sweptCycle;  // 最近清扫所属周期号（slab 诞生色判据）`；`GcHeap` 追加 `ms_u64 slabSeq;  // arena 序号发号器`、
`ms_u64 sweepArenaEnd[MS_SLAB_COUNT];  // 各池本周期清扫范围：seq ≤ 此值的 arena 被清扫`（`gc.c` init 置 0）。

`src/obj/slab.c`：`arenaNew` 加 `a->seq = ++heap->slabSeq;`；`msSlabSweepArena` 末尾加 `a->sweptCycle = heap->cycleNo;`；
新增诞生色函数，`msSlabAlloc` 替换：

```c
// slab 诞生色（spec §5）：MARKING → 黑；SWEEPING 且所在 arena 属本周期清扫范围（seq ≤ 快照）且尚未清扫 → 黑
//（由该 arena 的清扫步清位）；其余（已清扫 / 快照后新建）→ 白——不被本周期扫到
static ms_u8 slabBornFlags(const GcHeap* heap, MsSlabPool pool, const GcSlabArena* a) {
  if (heap->conc == NULL) {
    return 0;
  }
  if (gcIsMarking(heap)) {
    return MS_OBJ_MARK;
  }
  bool inSweep = gcPhaseLoad(heap) == GC_PHASE_SWEEPING && a->sweptCycle != heap->cycleNo &&
                 a->seq <= heap->sweepArenaEnd[pool];
  return inSweep ? MS_OBJ_MARK : 0;
}

MsObj* msSlabAlloc(struct MsVM* vm, MsObjType type, size_t size) {
  MsSlabPool pool;
  if (!slabPoolOf(type, size, &pool)) {
    return msObjAlloc(vm, type, size);  // 非池类/异尺寸：通用路径
  }
  GcHeap* heap = vm->heap;
  if (msVmAllocGuard(vm)) {
    return NULL;  // 前瞻（guard 恒 false——返回值保留给未来分配点即时失败）
  }
  size_t chunkSize = heap->slabChunk[pool];
  // T027：并发基础设施存在即持 GC 锁（可重入）——free-list 与清扫器回池互斥，诞生色与计数须在锁内判定/改动
  bool lk = gcLockIfActive(vm);
  MsObj* obj = heap->slabFree[pool];
  GcSlabArena* a;
  if (obj != NULL) {  // free-list 命中：同址复用（回收洞只经池，不回 bump）
    memcpy(&heap->slabFree[pool], obj, sizeof(heap->slabFree[pool]));
    int32_t idx;
    a = arenaOf(heap, pool, obj, &idx);
    MS_ASSERT(a != NULL);
    chunkInUseSet(a, idx, true);
    a->usedCount++;
    heap->slabHit[pool]++;
  } else {  // 池空：尾 arena bump 新 chunk（满 → 新 arena 链尾）
    a = heap->slabArenaTail[pool];
    if (a == NULL || a->bumpIdx >= a->chunkCount) {
      a = arenaNew(heap, pool);
    }
    int32_t idx = a->bumpIdx++;
    obj = (MsObj*)(arenaData(a) + (size_t)idx * chunkSize);
    chunkInUseSet(a, idx, true);
    a->usedCount++;
    heap->slabMalloc[pool]++;
  }
  obj->type = (ms_u8)type;
  obj->flags = slabBornFlags(heap, pool, a);
  obj->size = chunkSize;
  heap->slabBytes += chunkSize;
  heap->slabCount++;
  gcBornOldNote(vm, chunkSize);  // 锁内记账：assistDebt / markTotalEst 与 GC 线程的 assist 读互斥（同 gcOldAlloc）
  gcUnlockIfActive(vm, lk);
  return obj;
}
```

`gcBornOldNote` 的调用由 Task 4 落在 `msSlabAlloc` 内（解锁之后）；本次替换把它移到解锁之前。

- [x] **Step 5.5: 实现——slab 清扫范围快照（`gc_sweep.c`）**

`gcSweepBegin` 追加：`for (int p = 0; p < MS_SLAB_COUNT; p++) { heap->sweepArenaEnd[p] = heap->slabArenaTail[p] != NULL ?
heap->slabArenaTail[p]->seq : 0; }`；`gcSweepStep` 的 slab 跳池条件改为（快照之后新建的 arena 不属本周期）：

```c
  while (heap->sweepPool < MS_SLAB_COUNT &&
         (heap->slabChunk[heap->sweepPool] == 0 || heap->sweepArena == NULL ||
          heap->sweepArena->seq > heap->sweepArenaEnd[heap->sweepPool])) {
```

- [x] **Step 5.6: 实现——协程 YIELD 快照锁（`src/vm/vm.c` OP_YIELD，:2883-2917）**

`MsObjCoroutine* co = ...; int32_t count = ...;` 之后、`if (count > co->stackCap) {` 之前加：

```c
        gcWriteBarrierLock(vm);  // T027：已发布协程的快照批量写与 GC 整对象扫描互斥（spec §3）
```

`cur->defers = NULL;        // 指针防双悬` 之后、`msVmCloseUpvalues(vm, ...)` 之前加：

```c
        gcWriteBarrierUnlock(vm);  // 锁区间内无分配/无用户代码；闭合 upvalue 的屏障在锁外
```

（锁定区间因此覆盖 `co->stack` 的 `realloc`+`memcpy`、`co->links` 与 `co->parked` 的 `MS_ARRAY_PUSH`——Task 4 质量审查确认
这两个 push 与栈快照同样无锁，而协程 markFn 扫描 `co->stack[0, stackTop)` 与 `co->links[0, linkCount)`：扫描器持旧
`stack` 指针期间 realloc 释放旧数组即 UAF，与 memcpy 并发即撕裂读。与恢复侧 `relinkUpvalues` 持锁对称。）

（RESUME 仅读取 `co->stack`，无需锁。锁区间内的 `MS_ARRAY_PUSH`（realloc）与 `gcCardMark` 均不取锁；即使区间内
出现屏障调用，Task 4 的可重入 GC 锁也使其不会自死锁——Task 2 审查建议的"持锁期间调屏障"Debug 断言因此不再需要。）

- [x] **Step 5.7: 跑测通过**

Run: `cmake --build build; build\tests\test_gc_mark.exe`（直接跑 10 遍观察并发用例稳定性）;
`ctest --test-dir build -R "gc_mark|gc_young|gc_basic|generator|exceptions" --output-on-failure`
Expected: `gc_mark` 33 用例全部 PASS，重复 10 遍无偶发失败

- [x] **Step 5.8: 三配置回归 + 提交**

Run: `ctest --test-dir build --output-on-failure` → 197 全绿；
`$env:MS_GC_YOUNG_KB='4'; ctest --test-dir build --output-on-failure; $env:MS_GC_YOUNG_KB=''` → 全绿；
`$env:MS_GC_STRESS='1'; ctest --test-dir build --output-on-failure; $env:MS_GC_STRESS=''` → 全绿
Commit: `✨ feat(gc): concurrent mark thread, hybrid barrier activation and lazy concurrent sweep`

落地：`3e74c4c8e`（spec ✅：五条自述偏离均为必要修正，含计划 `gcThreadMain` 直接调 `platCondWait` 的真缺陷——GC 线程休眠期间
mutator 的加/解锁把 owner 记账改写为 0，醒后 `gcUnlock` 必挂断言；质量 **With fixes**：实现本身无正确性缺陷——三组交错穷举
+ 独立压力实验（三配置、≈25 万检查点）+ 两处 bug 注入（去掉封口守卫 → `gcFreeListTake` 活锁；去掉 slab 快照跳过 → 有根
chunk 被回收，6/6 检出）均通过。唯一 Important 是测试债，即下项。

- [x] **Step 5.9: 审查后返工——核心交错的确定性用例**

质量审查指出："GC 线程自行排空 → 握手 STW#2 → **并发清扫期间 mutator 分配**"没有被已提交用例确定性钉住，而它是本任务
风险最高的交错。控制者的初版设计经审查员实验推翻（小堆上 GC 线程在 mutator 第一批分配内就扫完置 `SWEEP_DONE`，交错退化为
"扫完才分配"；"尾块余量放不下 70KB 必走慢路径"前提不成立；数条断言对目标交错不敏感；漏了 slab 面）。下述用例改编自审查员
经实验验证的压测（8×10 轮 + 两配置 ×4×10 轮零失败），并做一处加强：用 `threadHold` 把最危险的交错变成完全确定性的。

1. **测试钩子**（`src/gc/gc_mark.c/.h`）：新增
   ```c
   // 测试钩子：按住 / 放行 GC 线程（持锁写，消除与线程锁内读的数据竞争；放行即唤醒）
   void gcSetGcThreadHold(MsVM* vm, bool hold) {
     GcConcurrent* c = vm->heap->conc;
     MS_ASSERT(c != NULL);
     gcLock(vm);
     c->threadHold = hold;
     if (!hold) {
       platCondSignal(&c->wake);
     }
     gcUnlock(vm);
   }
   ```
   `GcConcurrent.threadHold` 与既有用例（`mutatorAssistQuota`、`bornDuringSweepNotSwept`）里对它的直接写入一律改经此钩子
2. **观测计数器**：`GcHeap` 追加 `ms_u64 guardedSeals;  // 测试观测：封口"尚待清扫的快照尾块"的次数（守卫拦下入链）`，
   `gcHeapInit` 置 0；`gcSealTailResidual` 守卫**拦下**入链的分支内 `heap->guardedSeals++`
3. **新用例** `lazySweepWithConcurrentAllocation` + 审计辅助 `auditOldHeap`（代码见下；`main` 表追加，`gc_mark` 33 → 34）
4. **注释**：(a) `gc_mark.h` 的 `gcDebugValidateMarks` 声明补"须在 GC 线程被按住或停用时调用——真线程下清扫步会清 MARK
   位而误报"；(b) `gcSetGcThreadEnabled` 声明补"`false` 仅对尚未创建线程的堆生效（`gcMajorStart` 时判定）；线程已存在时
   用 `gcSetGcThreadHold`"；(c) `src/vm/generator.c` `relinkUpvalues` 注释的"16B 撕裂读"改"多字 `MsValue` 撕裂读"
5. **防御断言**：`gcConcurrentFree` 入口加 `MS_ASSERT(platAtomicLoad(&heap->conc->lockOwner) != (ms_i64)platThreadId());`
   ——持 GC 锁调用 `gcHeapFree` 会与停线程的裸锁自死锁（当前无触发路径）
6. **`majorNs` 改 ns 累加**：`gcStw2Locked` 的 `heap->majorNs += (c->lastStw1Ns + stw2Ns) / 1000u;` 去掉截断，
   `src/vm/vm.c` 的统计行改为打印 `majorNs / 1000`；`gc.h` 字段注释与 `gc.c` 两处置零注释的单位改 ns。
   现状每周期按 µs 截断，亚微秒周期贡献 0——`stwDurationsReported` 不得不加一个存活集绕开；根因修掉后该存活集无害，保留

审查中未采纳 / 转出的建议（记录以免重复提出）：GC 线程步间无退避（吞吐与尾延迟问题，非正确性；清扫总量有界排除饿死——
Task 9 浸泡测试观察 STW 分位后再决策，勿盲改）；线程创建失败的降级路径未测（需故障注入；语义与已测的 `gcThreadOff`
模式同构）；绊线盲区四条（Debug 工具的合理折衷，已在注释声明）。

用例代码（`tests/unit/test_gc_mark.c`；复用文件内既有的 `TestNode`/`oldNode`/`testMarkNode`/`oldListRaw`/`expectWalkCloses`）：

```c
// 堆结构审计（阶段 OFF、mutator 静止时）：块走查闭合、记账闭合、partialBlocks 有界无环无重复且节点升序不重叠、slab 记账对称
static void auditOldHeap(TestCtx* ctx, MsVM* vm) {
  GcHeap* h = vm->heap;
  EXPECT_EQ(ctx, GC_PHASE_OFF, (int)gcPhaseLoad(h));
  EXPECT(ctx, h->releasedCount == 0 && h->sweepCursor == NULL && h->sweepPermCursor == NULL);
  size_t objSum = 0;
  for (GcBlock* b = h->oldBlocks; b != NULL; b = b->next) {
    expectWalkCloses(ctx, b);
    objSum += (size_t)b->objCount;
  }
  EXPECT_EQ(ctx, (long long)h->oldCount, (long long)objSum);
  size_t partialSum = 0;
  int32_t nPartial = 0;
  GcBlock* seen[4096];
  for (GcBlock* b = h->partialBlocks; b != NULL; b = b->nextPartial) {
    if (nPartial >= 4096) {
      EXPECT(ctx, false);  // 链表有界：成环在此显形
      return;
    }
    for (int32_t i = 0; i < nPartial; i++) {
      if (seen[i] == b) {
        EXPECT(ctx, false);  // 重复入链 / 成环
        return;
      }
    }
    seen[nPartial++] = b;
    size_t sum = 0;
    const MsObj* prev = NULL;
    int32_t hops = 0;
    for (const MsObj* nd = b->freeHead; nd != NULL; nd = nd->next) {
      EXPECT(ctx, (nd->flags & MS_OBJ_FREE) != 0 && nd->size >= sizeof(MsObj) && (nd->size & 15) == 0);
      EXPECT(ctx, (const ms_u8*)nd >= b->base && (const ms_u8*)nd < b->bump);
      EXPECT(ctx, prev == NULL || (const ms_u8*)prev < (const ms_u8*)nd);  // 升序不重叠
      prev = nd;
      sum += nd->size;
      if (++hops > (int32_t)((b->limit - b->base) / 32)) {
        EXPECT(ctx, false);  // 空闲链有界
        break;
      }
    }
    EXPECT_EQ(ctx, (long long)b->freeBytes, (long long)sum);
    partialSum += b->freeBytes;
  }
  EXPECT_EQ(ctx, (long long)h->oldFree, (long long)partialSum);
  int32_t usedSum = 0;
  size_t bytesSum = 0;
  for (int p = 0; p < MS_SLAB_COUNT; p++) {
    if (h->slabChunk[p] == 0) {
      continue;
    }
    for (GcSlabArena* a = h->slabArena[p]; a != NULL; a = a->next) {
      int32_t inUse = 0;
      for (int32_t i = 0; i < a->chunkCount; i++) {
        if ((a->inUse[i >> 3] & (ms_u8)(1u << (i & 7))) != 0) {
          inUse++;
        }
      }
      EXPECT_EQ(ctx, (long long)a->usedCount, (long long)inUse);
      usedSum += inUse;
      bytesSum += (size_t)inUse * h->slabChunk[p];
    }
  }
  EXPECT_EQ(ctx, (long long)h->slabCount, (long long)usedSum);
  EXPECT_EQ(ctx, (long long)h->slabBytes, (long long)bytesSum);
}
```

```c
TEST(lazySweepWithConcurrentAllocation) {  // 核心交错：STW#2 后 GC 线程并发清扫，mutator 同时经全部 old 侧路径分配
  char saved[64];                         //（慢路径 assist / 封口 / 新块 / large / slab 新 arena / minor 晋升）
  const char* force = getenv("MS_FORCE_GC");  // 受控非 force：强制 full 会在安全点提前完成周期
  snprintf(saved, sizeof(saved), "%s", force != NULL ? force : "");
  setEnv("MS_FORCE_GC", "");
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  const int32_t kLive = 200;
  MsObjList* graph = oldListRaw(&vm);     // 有根存活图（old 不可移动：本地指针即栈槽 root 的稳定视图）
  MsObjList* slabLive = oldListRaw(&vm);  // 有根 slab chunk（跨周期存活）
  msVmPush(&vm, msValueObj(&graph->head));
  msVmPush(&vm, msValueObj(&slabLive->head));
  for (int32_t i = 0; i < kLive; i++) {
    TestNode* n = oldNode(&vm, (ms_u64)i + 1);
    EXPECT(ctx, msObjListPush(&vm, graph, msValueObj(&n->head)));
  }
  ms_u64 sum = (ms_u64)kLive * ((ms_u64)kLive + 1) / 2;
  for (int round = 0; round < 3; round++) {
    gcSetGcThreadHold(&vm, true);  // 每轮重新按住：STW#1/STW#2 与首个慢路径分配期间只有 mutator 推进
    for (int i = 0; i < 300; i++) { (void)oldNode(&vm, 0xAB00); }    // 小垃圾
    for (int i = 0; i < 400; i++) { (void)gcOldAlloc(&vm, 60000); }  // ~200 个纯垃圾块：并发清扫撑过整个风暴
    for (int i = 0; i < 4; i++) { (void)gcLargeAlloc(&vm, 40 * 1024); }
    for (int i = 0; i < 60; i++) { (void)msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue)); }
    for (int i = 0; i < 20; i++) {  // 有根 UPVALUE chunk：出生相位各异
      MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
      EXPECT(ctx, chunk != NULL && msObjListPush(&vm, slabLive, msValueObj(chunk)));
    }
    for (int i = 0; i < 20; i++) {  // 稀释：链表有界，顺带覆盖 chunk 回池与同址复用
      MsValue out = msValueNil();
      EXPECT(ctx, msObjListRemoveAt(&vm, slabLive, 0, &out));
    }
    {  // 确定性尾块预备：当前尾块精确填满，再让 90KB 白垃圾落进新块。STW#2 时快照尾块 freeHead == NULL、余量
       // 131072 − 90000 − 4000（下方恰 50 个 80B 晋升）= 37072：放不下 70KB；块内有黑有白 → 清扫后必重建出空闲段
      GcBlock* t = h->oldTail;
      size_t resid = (size_t)(t->limit - t->bump) & ~(size_t)15;
      if (resid >= 16) {
        (void)gcOldAlloc(&vm, resid);
      }
      (void)gcOldAlloc(&vm, 90000);
    }
    gcMajorStart(&vm);
    for (int32_t i = round % 4; i < kLive; i += 4) {  // 标记期经屏障改图（慢路径）+ 安全点 assist
      TestNode* fresh = oldNode(&vm, (ms_u64)i + 1);
      EXPECT(ctx, msObjListSet(&vm, graph, i, msValueObj(&fresh->head)));
      gcSafepoint(&vm);
    }
    gcMajorFinishMark(&vm);  // 同步 STW#2 → SWEEPING：返回时 GC 线程（被按住）一步未扫
    EXPECT_EQ(ctx, GC_PHASE_SWEEPING, (int)gcPhaseLoad(h));
    for (int i = 0; i < 20; i++) {  // 快照后新建的 BOUND arena（本堆首次使用该池）：白诞生，本周期不得回收
      MsObj* chunk = msSlabAlloc(&vm, MS_OBJ_BOUND_METHOD, sizeof(MsObjBoundMethod));
      EXPECT(ctx, chunk != NULL && msObjListPush(&vm, slabLive, msValueObj(chunk)));
    }
    (void)gcOldAlloc(&vm, 70000);  // 慢路径：free-list 无可容段 → assist 8 块 → 封口尚未被扫的快照尾块（守卫拦下入链）
    EXPECT_EQ(ctx, (long long)(round + 1), (long long)h->guardedSeals);  // 每轮恰一次：线程被按住，交错完全确定
    gcSetGcThreadHold(&vm, false);  // 放行并唤醒：GC 线程开始并发清扫剩余的 ~190 块
    for (int i = 0; i < 29; i++) { (void)gcOldAlloc(&vm, 70000); }  // 慢路径风暴：未命中 → assist → 封口 → 新块
    for (int i = 0; i < 200; i++) { (void)gcOldAlloc(&vm, 80); }   // free-list 命中 / 尾块 bump
    for (int i = 0; i < 5; i++) { (void)gcLargeAlloc(&vm, 150000); }
    for (int i = 0; i < 600; i++) { (void)msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue)); }
    for (int i = 0; i < 10; i++) { (void)oldNode(&vm, 0xCD00); }  // minor 与清扫步并发
    gcMajorFinish(&vm);
    auditOldHeap(ctx, &vm);
    ms_u64 got = 0;
    for (int32_t i = 0; i < kLive; i++) {  // 存活图：校验和、未被并入空闲段、槽位引用有效
      if (graph->items[i].kind != MS_VAL_OBJ) {
        EXPECT(ctx, false);
        break;
      }
      TestNode* n = (TestNode*)graph->items[i].as.obj;
      got += n->magic;
      EXPECT(ctx, (n->head.flags & MS_OBJ_FREE) == 0 && gcSlotRefValid(&vm, &graph->items[i]));
    }
    EXPECT_EQ(ctx, (long long)sum, (long long)got);
    for (int32_t i = 0; i < slabLive->count; i++) {  // 有根 slab chunk（含快照后新 arena 的 BOUND chunk）存活
      EXPECT(ctx, msSlabChunkInUse(h, slabLive->items[i].as.obj) && gcSlotRefValid(&vm, &slabLive->items[i]));
    }
  }
  msVmFree(&vm);
  setEnv("MS_FORCE_GC", saved);
}
```

设计要点（改编时勿走样，均为审查员实验踩过的坑）：垃圾块必须在尾块预备**之前**分配（否则预备块被超越、快照尾漂移）；
90KB 垃圾必须在 `gcMajorStart` **之前**分配（之后分配即黑，尾块无空闲段可重建，守卫缺失时也不成环——用例失明）；
`kLive = 200` / 步长 4（恰 50 个 80B 晋升）/ 90000 三者联动决定余量 37072，勿单独改动；BOUND 的类型与 sizeof 必须精确匹配
（否则 `slabPoolOf` 落空走通用路径）；BOUND chunk 必须有根且位于风暴最前；多轮共用一个 VM（跨周期状态：陈旧记账、arena
`sweptCycle` 结转、上轮搁置尾块的回收）。风暴中后段**不要**断言 phase——中途转 `SWEEP_DONE` 是合法交错。
敏感性：审查员以 bug 注入验证过同类用例——去掉封口守卫 → 活锁/审计失败；去掉 slab 快照跳过 → 有根 BOUND chunk 被回收。

Run: `cmake --build build` → `build\tests\test_gc_mark.exe`（带 120s 超时；预期 3–8 s）→ 34 用例全过，重复 10 遍无偶发；
**变异检查**：临时去掉 `gcSealTailResidual` 的守卫（`|| 1`）→ 用例须挂死或审计失败（带超时）；还原。再临时短路 `gcSweepStep`
的 `seq > sweepArenaEnd` 跳过 → 用例须在 BOUND chunk 断言处失败；还原并在报告中确认 diff 干净。
`cmake --build build --clean-first` → 全量 197 × 四配置（`ctest --timeout 120`）。
Commit: `🧪 test(gc): deterministic concurrent-sweep allocation interleaving with heap audit`

落地：`0f880cf6d`（返工；spec ✅——`auditOldHeap` 与用例代码与任务书字节级一致，四条偏离全部采纳。其中用例首个请求
`70000 → MS_OLD_BLOCK`：任务书前提"被按住期间 free-list 无可容段"被实测证伪——链首块（存活图所在块）每次清扫都是第一步，
其第一个 assist 步就把小垃圾 + 60000 垃圾 + 旧封口余量合并成 114976 的空闲段，70KB 请求第二次尝试即命中、走不到封口；
整块容量请求在构造上永无可容段（整块空闲的块被摘链释放而不入链），确定性反而升级为可证明的不变量。质量 **Yes**：路径同型、
无覆盖损失（丢失的唯一变体由风暴段在真线程并发下补回）、两处变异的失败签名不相交；新用例 110 遍 × 三配置零失败，
330 次计数断言零偏差）+ 卫生 `2cddca48b`（钩子 NULL 安全 + `lockStubsIdle` 覆盖；统计字段单位钉死——样本环存 µs、
累计量存 ns；`guardedSeals` 累计语义）。

**Task 5 关闭**（`3e74c4c8e` + `0f880cf6d` + `2cddca48b`；三轮 spec ✅、质量最终 **Yes**）。`gc_mark` 34 用例；197 × 四配置。
遗留（不在 Task 5 范围，待独立诊断的结论另记）：MinSizeRel（NDEBUG）下 `gc_basic` 的 `permanentSurvives` 偶发 SEGFAULT
（约 1–2%；Debug 0/300 不可复现；`356cbd07e` 亦 1/200——只回溯到 Task 4 完成，T027 基线 `ebee06715` 是否同样崩溃
须经基线对照判定，它决定该缺陷是既存还是本分支引入）。

---

## Task 6: 跑器 `.env` 侧文件

fixture 可声明逐键注入的环境变量（`MS_FORCE_GC`、`MS_GC_FULL_FLOOR`），使 weakref/major 两个 fixture 可在 Debug
时限内确定性触发 GC 路径。C 跑器与 `run_tests.py` 语义对齐，各自补自测。

**Files:**
- Modify: `tools/test_runner.c`、`run_tests.py`、`tests/unit/test_runner_selftest.c`、`tests/unit/test_run_tests.py`
- Create: `tests/fixtures/gc/env_sidecar.ms` + `.out` + `.env`（端到端：注入 `MS_VM_STATS=1` 之类可见变量）

- [x] **Step 6.1: 写失败测试**

`tests/unit/test_run_tests.py` 追加（`make_case_tree` 内 `full` 用例追加 `(fx / "full.env").write_text("MS_GC_X=1\n# c\nMS_GC_Y=a b\n", encoding="utf-8")`）：

```python
class TestEnvSidecar(unittest.TestCase):

    def test_load_env_sidecar(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            cases = {c.rel: c for c in rt.discover_cases(root, 10.0)}
            self.assertEqual(cases["fixtures/demo/full"].env_vars, {"MS_GC_X": "1", "MS_GC_Y": "a b"})
            self.assertEqual(cases["fixtures/demo/plain"].env_vars, {})

    def test_run_case_injects_env(self) -> None:
        import tempfile
        import sys  # 模块顶部未导入 sys；用例内补（同 tempfile 的既有写法）
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            fx = root / "tests" / "fixtures" / "demo"
            # 用 Python 自身充当假 ms：<case>.ms 即脚本，回显注入的环境变量
            (fx / "full.ms").write_text(
                "import os\n"
                "print(os.environ.get('MS_GC_X', 'unset'), os.environ.get('MS_GC_Y', 'unset'))\n",
                encoding="utf-8",
            )
            for side in ("full.args", "full.err", "full.code"):
                (fx / side).unlink()
            (fx / "full.out").write_text("1 a b\n", encoding="utf-8")
            case = {c.rel: c for c in rt.discover_cases(root, 10.0)}["fixtures/demo/full"]
            self.assertIsNone(os.environ.get("MS_GC_X"))
            result = rt.run_case(Path(sys.executable), case)
            self.assertEqual(result.status, "pass", result.reason)
            self.assertIsNone(os.environ.get("MS_GC_X"))  # 注入只作用于子进程（env 为副本）
```

`tests/unit/test_runner_selftest.c`（`main` 用例表追加 `splitEnvLinesParses`）：

```c
TEST(splitEnvLinesParses) {  // T027 .env 侧文件：KEY=VALUE 逐行切分；# 注释/空行跳过；无 '=' 行忽略
  char text[] = "MS_GC_X=1\n# comment\n\nMS_GC_Y=a b\nBADLINE\n";
  const char* names[16];
  const char* values[16];
  int count = splitEnvLines(text, names, values, 16);
  EXPECT_EQ(ctx, 2, (long long)count);
  EXPECT(ctx, strcmp(names[0], "MS_GC_X") == 0 && strcmp(values[0], "1") == 0);
  EXPECT(ctx, strcmp(names[1], "MS_GC_Y") == 0 && strcmp(values[1], "a b") == 0);
}
```

- [x] **Step 6.2: 确认失败**

Run: `cmake --build build 2>&1 | Select-String "error" | Select-Object -First 5; python -m unittest tests.unit.test_run_tests 2>&1 | Select-Object -Last 6`
Expected: C 编译错误（`splitEnvLines` 未定义）；Python `AttributeError: 'Case' object has no attribute 'env_vars'`

- [x] **Step 6.3: 实现——`tools/test_runner.c`**

`splitArgs` 之后追加（纯函数，自测面）：

```c
#define RUNNER_MAX_ENV 16

// 就地切分 .env 侧文件（T027；每行 KEY=VALUE，# 起始注释与空行跳过，无 '=' 行忽略）；指针指向 text 内部
static int splitEnvLines(char* text, const char* namesOut[], const char* valuesOut[], int maxVars) {
  int count = 0;
  char* line = text;
  while (*line != '\0' && count < maxVars) {
    char* end = strchr(line, '\n');
    char* next = end != NULL ? end + 1 : line + strlen(line);
    if (end != NULL) {
      *end = '\0';
    }
    while (*line == ' ' || *line == '\t') {
      line++;
    }
    char* eq = strchr(line, '=');
    if (*line != '\0' && *line != '#' && eq != NULL && eq != line) {
      char* keyEnd = eq;
      while (keyEnd > line && (keyEnd[-1] == ' ' || keyEnd[-1] == '\t')) {
        keyEnd--;
      }
      *keyEnd = '\0';
      namesOut[count] = line;
      valuesOut[count] = eq + 1;
      count++;
    }
    line = next;
  }
  return count;
}
```

`runCase`：`.args` 解析之后读取 `<base>.env`（`slurpFile` + `normalizeLf` + `splitEnvLines`，最多 `RUNNER_MAX_ENV` 键）；
`char* spawnArgv[...]` 装配完成、`spawnCapture` 之前逐键 `envSaveAndSet(envNames[i], envValues[i], &envSlots[i])`
（`EnvSlot envSlots[RUNNER_MAX_ENV];`），`spawnCapture` 返回后逆序 `envRestore`；函数末尾 `free(envText)`。
文件头注释追加一行契约说明（`.env`：每行 `KEY=VALUE`，跑后还原）。

- [x] **Step 6.4: 实现——`run_tests.py`**

```python
@dataclass
class Case:
    ...
    gc_stats: bool = False  # T026：<case>.gcstats 侧文件在场 → 注入 MS_VM_STATS=1（GC 统计针串用例）
    env_vars: dict[str, str] = field(default_factory=dict)  # T027：<case>.env 侧文件（每行 KEY=VALUE，逐键注入）
```

`load_sidecars` 末尾追加：

```python
    env_file = case.path.with_suffix(".env")  # T027：.env 侧文件逐键注入（.mscache 双跑模式不并用）
    if env_file.exists():
        for line in normalize_lf(env_file.read_text(encoding="utf-8")).split("\n"):
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, _, value = line.partition("=")
            if key.strip():
                case.env_vars[key.strip()] = value
```

`run_case` 中 `if case.gc_stats: env["MS_VM_STATS"] = "1"` 之后追加 `env.update(case.env_vars)`。
模块 docstring 用法段追加一行：`<case>.env 侧文件（KEY=VALUE 逐行）→ 子进程环境逐键注入（T027 GC fixture 用）`。

- [x] **Step 6.5: fixture `tests/fixtures/gc/env_sidecar.{ms,out,err,env}`**（端到端：`.env` 注入统计开关 → stderr 出现 vm 统计行）

```
env_sidecar.ms:   // .env 侧文件：注入 MS_VM_STATS → stderr 出现 VM 统计行（T027 跑器契约）
                  print(1)
env_sidecar.out:  1
env_sidecar.err:  vm: instrs=
env_sidecar.env:  MS_VM_STATS=1
```

（四个文件均以换行结尾；`.err` 为子串针。）

- [x] **Step 6.6: 跑测通过**

Run: `cmake --preset debug; cmake --build build; ctest --test-dir build -R "runner_selftest|env_sidecar" --output-on-failure; python -m unittest tests.unit.test_run_tests 2>&1 | Select-Object -Last 4`
Expected: C 自测 PASS（含新用例）；`fixture_gc_env_sidecar` PASS；Python `OK`

- [x] **Step 6.7: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure` → `198` 全绿
Commit: `🧪 test(runner): per-case .env sidecar for GC fixture environment`

落地：`004cfbfbe`（spec ✅——代码与计划逐字节一致、两跑器解析语义逐例对齐、反向健全性独立复现；质量 **Yes**；198/198，
Python 19 测试 OK）+ 卫生 `2f721ef79`（`splitEnvLines` 跳过键长 ≥ 32 的行——`EnvSlot.name` 截断会让 `envRestore` 指向错误的
变量，而 `.env` 首次让环境变量名成为用户输入源；C 自测补边界用例 `splitEnvLinesBoundaries`；文件头记录"父进程已导出同名
变量时注入类 fixture 会假通过"的已知限制）。实现偏离三条均为计划缺陷的必要修正：C 的值末尾修剪（与 Python 的 `strip()`
对齐——计划原文自相矛盾）、`.mscache` 提前返回分支的 `free(envText)`、`.env` 在 `.gcstats` 之后生效。已知残留分歧（与既有
`.args` 的分歧同构，接受）：ASCII vs Unicode 空白；16 键上限；Python 侧无 32 字符键名上限。**Task 6 关闭。**

- [x] **Step 6.8: 审查后追加——`.gcstats` 阈值断言（Task 9 两段审查的 Important）**

Task 9 的 fixture `major_cycle` 的 `.err` 针串 `gc: major=` 在 `major=0` 的统计行里也命中：去掉 `.env` 后 fixture 仍 PASS——ctest
守护的是"统计行被打印"而非"并发 major 已触发"，失败模式是静默降级（`.env` 管路或 pacer 回归时 CI 依然绿）。纯子串无解
（`major=0` 与 `major>0` 的统计行逐字段同构）；正则方案不取（C 跑器无正则）。最小方案——给 `.gcstats` **首行**赋予阈值语义：

1. `.gcstats` 首行形如 `major>=N`（N 为十进制正整数）→ 该用例除注入 `MS_VM_STATS=1` 外，还断言 stderr 存在 `gc: minor=… major=M`
   行且 `M >= N`；空文件 / 空白 / 首行不是该形态 → 现行为不变（仅注入；`young_churn`、`env_sidecar` 零改动）
2. `tools/test_runner.c`：解析首行（`strstr` + 手工数字循环——**禁 `sscanf`**，仓库纪律；同文件的 `.mscache` 命中数断言是
   同构先例，含 MSVC 下的手工解析写法）；`spawnCapture` 之后在 stderr 中定位 `gc: minor=` 行、取 ` major=` 之后的整数并比较。
   解析与比较做成纯函数以便自测；失败信息同时给出期望与实得（如 `stats threshold: major>=2 got 0`；缺行给 `got <missing>`）。
   `tests/unit/test_runner_selftest.c` 补三态用例：达标 / 未达 / 缺统计行
3. `run_tests.py`（仓库根）：`load_sidecars` 解析首行入 `Case` 新字段（如 `gc_major_min: int | None`）；`run_case` 在 stderr 上
   做同样断言。`tests/unit/test_run_tests.py` 补对齐的三态用例
4. `tests/fixtures/gc/major_cycle.gcstats` 写入 `major>=2`（实测恰为 3；阈值留一档余量以容忍无关重构引起的轮数漂移，而 0/1 轮的
   真回归必被捕获）。同 fixture 的 `.env` 追加 `MS_FORCE_GC=` 与 `MS_GC_STRESS=` 两行（空值即关闭：`gcHeapInit` 以
   `env[0] != '\0'` 判定）——把 fixture 对两个诊断开关密封：全局 `MS_FORCE_GC=1` 下本 fixture 约 35–37 s，超过 `.timeout`；
   语义上也正确——它测的是 pacer 路径而非强制路径
5. 反向核对：`.gcstats` 临时改为 `major>=9` → 两跑器下该 fixture 须 FAIL 且信息含 `major>=9 got 3`；临时去掉 `.env`
   （`major>=2` 仍在）→ 须 FAIL（`got 0`）。还原。另在全局 `MS_FORCE_GC=1` 下单跑 `fixture_gc_major_cycle` 须 PASS 且 < 2 s

Run: C 自测 + `python -m unittest tests.unit.test_run_tests` + `ctest -R "runner_selftest|env_sidecar|young_churn|major_cycle" --timeout 120`
+ `cmake --build build --clean-first` 后全量 201。
Commit: `🧪 test(runner): major-cycle threshold in .gcstats sidecar; seal major_cycle fixture from diagnostic switches`

落地：`e7121d724` + 卫生 `184eea5e1`（spec ✅——审查员以 34 个场景驱动两跑器全流程，33 个判定与失败信息逐字一致，仅余
两处不可达的理论性差异；质量 **Yes**——Python 侧变异（删掉 `run_case` 的阈值检查）被端到端用例捕获；反向核对三项经两轮
审查独立复现：`major>=9` → `got 3`、去掉 `.env` → `got 0`、全局 `MS_FORCE_GC=1` 下密封在场 0.16 s PASS / 去掉密封 30 s
超时）。集成层的红证据即原本的静默降级：跑器已带阈值能力而 `.gcstats` 仍为空时，移走 `.env` 两跑器仍 PASS。
设计取舍经审查认可：阈值放 `.gcstats` 首行而非新侧文件；`major>=N` 恰好够用（`>=` 容忍无关重构的轮数漂移）；不同时守护
`assist`/`live`（无消费者）。已知架构局限（未处理，与 `.mscache` 命中断言的暴露面同构）：C 跑器 `runCase` 的接线
（parse 调用与断言块）在 `MS_TEST_RUNNER_NO_MAIN` 段内，不被自测编译包含——删掉断言块 201 个测试依旧全绿；纯函数逻辑被
自测锁死、Python 侧调用点被端到端用例锁死，C 的接线靠人工反向核对。

---

## Task 7: WeakRef

`MsObjWeak`（slab 池 `MS_SLAB_WEAKREF`）、`WeakRef(o)` 内置与 `w.get()` 方法、minor/major 两处清理、类型名。

**Files:**
- Create: `src/gc/weakref.h/.c`、`src/vm/weakref_methods.c`、`tests/unit/test_gc_weakref.c`、`tests/fixtures/gc/weakref.{ms,out,env}`
- Modify: `src/gc/gc_mark.c`（STW#2 调清理）、`src/gc/gc_young.c`（minor 调修正）、`src/obj/slab.c/.h`（池类 + 遍历接口）、
  `src/vm/builtins.c`、`value.c`、`vm.c`（`methodRefLookup`）、`vm/vm.h`、`CMakeLists.txt`、`tests/CMakeLists.txt`

- [x] **Step 7.1: 写失败测试**（`tests/unit/test_gc_weakref.c` 新建；`tests/CMakeLists.txt` 追加
  `ms_add_test(gc_weakref ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T027：WeakRef`）

```c
// T027 WeakRef 单测（docs/tasks/T027-concurrent-mark.md §5.1；22 §8、23 §7）
#include "run_src_drive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_mark.h"
#include "gc/gc_young.h"
#include "gc/weakref.h"
#include "obj/obj_list.h"
#include "test_harness.h"

TEST(weakrefAliveWhileReferenced) {  // 存活期：get() 返回原对象（跨强制 full 仍非 nil）
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  MsObjList* target = msObjListNew(&vm);
  EXPECT(ctx, target != NULL);
  msVmPush(&vm, msValueObj(&target->head));  // 栈 [0]：强引用（root）
  target = (MsObjList*)vm.stack[0].as.obj;
  MsObjWeak* w = msObjWeakNew(&vm, &target->head);
  EXPECT(ctx, w != NULL);
  msVmPush(&vm, msValueObj(&w->head));  // 栈 [1]：weakref
  gcCollectAll(&vm);
  MsValue got = msObjWeakGet(w);
  EXPECT(ctx, got.as.obj == vm.stack[0].as.obj);  // 同一对象（跨 full GC）
  msVmFree(&vm);
}
```

```c
TEST(weakrefClearedAfterMajor) {  // 强引用断除 + 强制 full：target 被回收，get() 为 nil（弱表不阻碍回收）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  MsObjList* target = msObjListNew(&vm);
  EXPECT(ctx, target != NULL);
  msVmPush(&vm, msValueObj(&target->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 晋升 old（major 的回收对象）
  target = (MsObjList*)vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, &target->head));
  MsObjWeak* w = msObjWeakNew(&vm, &target->head);
  EXPECT(ctx, w != NULL);
  msVmPush(&vm, msValueObj(&w->head));  // 栈：[target, weakref]
  vm.stack[0] = msValueNil();           // 断除强引用：target 仅被 weakref 弱引用
  gcCollectAll(&vm);
  EXPECT(ctx, msIsNil(&msObjWeakGet(w)));      // STW#2 清理：白 target → NULL
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);   // 回收实证
  msVmFree(&vm);
}

TEST(weakrefYoungTargetFollowsMinor) {  // young target：minor 复制后跟随新址；target 死亡则置空（不待 major）
  MsVM vm;
  msVmInit(&vm);
  MsObjList* target = msObjListNew(&vm);
  EXPECT(ctx, target != NULL);
  MsObj* oldAddr = &target->head;
  MsObjWeak* w = msObjWeakNew(&vm, oldAddr);
  EXPECT(ctx, w != NULL);
  msVmPush(&vm, msValueObj(oldAddr));    // 栈 [0]：强引用
  msVmPush(&vm, msValueObj(&w->head));   // 栈 [1]：weakref
  gcMinor(&vm);                          // target 存活复制（age1 仍 young）
  MsObj* moved = vm.stack[0].as.obj;
  EXPECT(ctx, moved != oldAddr);
  EXPECT(ctx, w->target == moved && msObjWeakGet(w).as.obj == moved);
  vm.stack[0] = msValueNil();            // 断强引用
  gcMinor(&vm);                          // target 死亡
  EXPECT(ctx, w->target == NULL && msIsNil(&msObjWeakGet(w)));
  msVmFree(&vm);
}

// MS_FORCE_GC=1 下执行脚本（逐 VM 生效：msVmInit 读取；跑后还原环境）
static RunResult runSrcForceGc(const char* src) {
#ifdef _MSC_VER
  _putenv("MS_FORCE_GC=1");
#else
  setenv("MS_FORCE_GC", "1", 1);
#endif
  RunResult r = runSrc(src);
#ifdef _MSC_VER
  _putenv("MS_FORCE_GC=");
#else
  unsetenv("MS_FORCE_GC");
#endif
  return r;
}

TEST(weakrefScript) {  // 任务书 §5.2：存活期 is 原对象；断强引用 + 强制 full 后 get() 为 nil
  RunResult r = runSrcForceGc("var o = {\"k\": 1}\n"
                              "var w = WeakRef(o)\n"
                              "print(w.get() is o)\n"
                              "o = nil\n"
                              "for _ in range(1) { o = nil }\n"  // 回边安全点：MS_FORCE_GC 强制 full
                              "print(w.get())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nnil\n", r.out);
  free(r.out);
}

TEST(weakrefArgErrors) {  // WeakRef(非对象) → TypeError；type(w) 为 "weakref"
  RunResult r = runSrc("var w = WeakRef(1)\n");
  EXPECT(ctx, r.compileOk && r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") != NULL);
  free(r.out);
  r = runSrc("print(type(WeakRef([])))\n");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "weakref\n", r.out);
  free(r.out);
}
```

（`main` 用例表：`weakrefAliveWhileReferenced, weakrefClearedAfterMajor, weakrefYoungTargetFollowsMinor, weakrefScript,
weakrefArgErrors`，模式同 `test_gc_mark.c`。）

- [x] **Step 7.2: 确认失败**

Run: `cmake --preset debug; cmake --build build 2>&1 | Select-String "error" | Select-Object -First 5`
Expected: 编译错误 `cannot open include file: 'gc/weakref.h'`

- [x] **Step 7.3: 实现——`src/gc/weakref.h/.c`（新建）**

```c
// WeakRef（T027，22 §8、23 §7、10 §1）：弱引用节点居 WEAKREF slab 池（不移动）；
// 弱表 = 走查该池全部在用 chunk（无需"对象 → 节点链"哈希表）；target 不被强引用（无 markFn）
#ifndef INCLUDE_MS_GC_WEAKREF_H_
#define INCLUDE_MS_GC_WEAKREF_H_

#include "gc/gc.h"

typedef struct MsObjWeak {
  MsObj head;
  MsObj* target;  // 弱引用目标；NULL = 已清理（对象回收）
} MsObjWeak;

MsObjWeak* msObjWeakNew(MsVM* vm, MsObj* target);  // 失败 NULL
MsValue msObjWeakGet(const MsObjWeak* w);          // 对象或 nil
void gcWeakFixupMinor(MsVM* vm);  // minor 收尾（半空间交换前）：young target 跟随转发址；未转发（死亡）→ NULL
void gcWeakClearDead(MsVM* vm);   // STW#2 排空后（先于 sweep）：存活节点的白 target → NULL

#endif  // INCLUDE_MS_GC_WEAKREF_H_
```

```c
// WeakRef 实现（T027）
#include "gc/weakref.h"

#include "obj/slab.h"

static void weakFixup(MsObj* obj, void* ctx) {  // msSlabForEachInUse 回调
  MsObjWeak* w = (MsObjWeak*)obj;
  MsObj* t = w->target;
  if (t != NULL && gcIsYoung(((MsVM*)ctx)->heap, t)) {
    w->target = (t->flags & MS_OBJ_FORWARDED) != 0 ? t->next : NULL;  // 转发址 / 已死亡
  }
}

static void weakClear(MsObj* obj, void* ctx) {
  MsObjWeak* w = (MsObjWeak*)obj;
  MsObj* t = w->target;
  // 存活节点（已置色；MARKING 期诞生者即黑）的 target 为非 young 且未置色 → 已死，置空
  if ((w->head.flags & MS_OBJ_MARK) != 0 && t != NULL && !gcIsYoung(((MsVM*)ctx)->heap, t) &&
      (t->flags & MS_OBJ_MARK) == 0) {
    w->target = NULL;
  }
}

MsObjWeak* msObjWeakNew(MsVM* vm, MsObj* target) {
  MsObjWeak* w = (MsObjWeak*)msSlabAlloc(vm, MS_OBJ_WEAKREF, sizeof(MsObjWeak));
  if (w == NULL) {
    return NULL;
  }
  w->target = target;
  return w;
}

MsValue msObjWeakGet(const MsObjWeak* w) {
  return w->target != NULL ? msValueObj(w->target) : msValueNil();
}

void gcWeakFixupMinor(MsVM* vm) {
  msSlabForEachInUse(vm->heap, MS_SLAB_WEAKREF, weakFixup, vm);
}

void gcWeakClearDead(MsVM* vm) {
  msSlabForEachInUse(vm->heap, MS_SLAB_WEAKREF, weakClear, vm);
}
```

- [x] **Step 7.4: 实现——接线**

`src/gc/gc.h`：`MsSlabPool` 枚举在 `MS_SLAB_LIST_ITER` 之后追加 `MS_SLAB_WEAKREF,  // sizeof(MsObjWeak)`。
`src/obj/slab.h/.c`：声明并实现遍历接口；注册表追加 `{MS_OBJ_WEAKREF, sizeof(MsObjWeak), MS_SLAB_WEAKREF}`
（`slab.c` include `gc/weakref.h`）：

```c
typedef void (*MsSlabChunkFn)(MsObj* obj, void* ctx);
void msSlabForEachInUse(GcHeap* heap, MsSlabPool pool, MsSlabChunkFn fn, void* ctx);  // 弱表走查（与清扫互斥）
```
```c
void msSlabForEachInUse(GcHeap* heap, MsSlabPool pool, MsSlabChunkFn fn, void* ctx) {
  size_t chunkSize = heap->slabChunk[pool];
  for (GcSlabArena* a = heap->slabArena[pool]; a != NULL; a = a->next) {
    ms_u8* data = arenaData(a);
    for (int32_t idx = 0; idx < a->bumpIdx; idx++) {  // bumpIdx 以下为已发 chunk（含回收洞）
      if (chunkInUse(a, idx)) {
        fn((MsObj*)(data + (size_t)idx * chunkSize), ctx);
      }
    }
  }
}
```

`src/gc/gc_mark.c` `gcStw2Locked`：`gcAssistLocked(vm, true);` 之后加
`gcWeakClearDead(vm);  // 先于 sweep 释放：get() 不会取得悬垂指针`（include `gc/weakref.h`）。
`src/gc/gc_young.c` `gcMinor`：第二个 `gcDrainGray(vm);  // PERMANENT 副本出队` 之后加
`gcWeakFixupMinor(vm);  // T027：young target 跟随转发址 / 死亡置空（半空间交换前）`。

`src/vm/builtins.c`：`nativeWeakref` 占位实现替换（include `gc/weakref.h`）：

```c
// WeakRef(obj)（10 §1；T027）：弱引用节点（不持强引用）；obj 须为对象，否则 TypeError。
// args 在 OP_CALL 栈 root：分配窗口目标存活
static MsValue nativeWeakref(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    bErr(vm, "ArgumentError: WeakRef expects 1 argument");
    return msValueNil();
  }
  if (args[0].kind != MS_VAL_OBJ) {
    bErr(vm, "TypeError: WeakRef expects an object, got '%s'", msValueTypeName(&args[0]));
    return msValueNil();
  }
  MsObjWeak* w = msObjWeakNew(vm, args[0].as.obj);
  if (w == NULL) {
    bErr(vm, "RuntimeError: out of memory");
    return msValueNil();
  }
  return msValueObj(&w->head);
}
```

`src/vm/weakref_methods.c`（新建）:

```c
// WeakRef 方法族（T027，10 §1）：args[0] 恒为接收者（MS_OBJ_WEAKREF；D5 机制复用）
#include <stdio.h>
#include <string.h>

#include "gc/weakref.h"
#include "vm/errors.h"
#include "vm/vm.h"

// get()：目标对象或 nil（对象已被回收）
static MsValue weakGet(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ArgumentError: get expects 0 arguments");
    msVmRaiseFromSlot(vm, -1);  // T023 Task 4：直写槽收口为真实异常
    return msValueNil();
  }
  return msObjWeakGet((const MsObjWeak*)args[0].as.obj);
}

bool msWeakrefMethodLookup(const char* name, int32_t len, MsMethodRef* out) {
  if (len == 3 && memcmp(name, "get", 3) == 0) {
    *out = (MsMethodRef){weakGet, "get", 3};
    return true;
  }
  return false;
}
```

- `src/vm/vm.h`：`msIterMethodLookup` 声明之后加 `bool msWeakrefMethodLookup(const char* name, int32_t len, MsMethodRef* out);`
- `src/vm/vm.c` `methodRefLookup`：iterator 分支之后加

```c
  if (recv->kind == MS_VAL_OBJ && recv->as.obj->type == MS_OBJ_WEAKREF) {  // T027：WeakRef.get()
    return msWeakrefMethodLookup(name, len, out) ? 0 : -1;
  }
```
  `msVmFree` 的 `kSlabNames` 追加 `"weakref"`。
- `src/vm/value.c`：`msValueTypeName` 的 `MS_OBJ_MODULE` 分支后加 `case MS_OBJ_WEAKREF: return "weakref";`；
  `msValueToStr` 追加 `else if (v->as.obj->type == MS_OBJ_WEAKREF) { snprintf(buf, cap, "<weakref>"); }`。
- `CMakeLists.txt`：`target_sources(ms_gc PRIVATE src/gc/weakref.c)  # T027：WeakRef（弱表走查/清理）`；
  `target_sources(ms_vm PRIVATE src/vm/weakref_methods.c)  # T027：WeakRef.get()`。

- [x] **Step 7.5: fixture `tests/fixtures/gc/weakref.{ms,out,env}`**（任务书 §5.2；`.out` 经实跑核对后落盘）

```
weakref.ms:   // WeakRef：存活期 get() 为原对象；断强引用 + 强制 full 后 get() 为 nil（T027 §5.2）
              var o = {"k": 1}
              var w = WeakRef(o)
              print(w.get() is o)
              o = nil
              for _ in range(1) { o = nil }  // 回边安全点：MS_FORCE_GC=1 强制 full（runtime.gc() 归 T036）
              print(w.get())
weakref.out:  true
              nil
weakref.env:  MS_FORCE_GC=1
```

- [x] **Step 7.6: 跑测通过**

Run: `cmake --preset debug; cmake --build build; ctest --test-dir build -R "gc_weakref|weakref|env_sidecar|builtins" --output-on-failure`
Expected: `gc_weakref` 5 用例 PASS；`fixture_gc_weakref` PASS；其余 PASS

- [x] **Step 7.7: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure` → `200` 全绿（196 基线 + gc_mark + env_sidecar + gc_weakref + weakref）
Commit: `✨ feat(gc): WeakRef builtin with minor/major weak table clearing`

落地：`07a3c7137`（spec ✅——三个新文件与计划逐字节一致，四条偏离均为计划缺陷的必要修正或规范义务，变异实验独立复现；
质量 **Yes**——两处清理的放置点与判据方向经全类别穷举 + 真 GC 线程探针实验（MARKING 期建弱引用、born-black 浮动 target、
SWEEPING 期分配、`get()` 复活）验证无误清、无悬垂：`weakClear` 在排空后、置 SWEEPING 前执行，此后到任一对象的清扫判定之间
MARK 位无清位者——"weakClear 时未清 ⇒ 整周期不回收"，`get()` 永不返回已回收对象；位置**不可**移入 SWEEPING 摊销
（会与 `get()` 复活竞态：返回未置色的将死对象 → 无处置色 → 被扫）。200/200）。

- [x] **Step 7.8: 审查后返工——真线程弱表用例 + 注释**

质量审查的唯一 Important：并发交错路径（MARKING 期建的弱引用在 STW#2 清理、浮动垃圾留到下一周期、`get()` 复活、
SWEEPING 期建弱引用）没有回归用例——现有 5 个用例里 4 个关了线程，`weakrefScript` 的 GC 线程只旁观。

1. `tests/unit/test_gc_weakref.c` 新增 `weakrefConcurrentMajor`（`main` 表追加，5 → 6）：

```c
TEST(weakrefConcurrentMajor) {  // 真线程下的弱表清理：MARKING 期建的弱引用在 STW#2 清理；浮动垃圾留到下一周期；
  MsVM vm;                      // get() 的返回值落栈即保活目标（复活）；SWEEPING 期建弱引用无悬垂
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  gcSetGcThreadHold(&vm, true);  // STW#1 起只有 mutator 推进（确定性）；放行后 GC 线程并发标记
  MsObjList* live = msObjListNew(&vm);  // 栈 [0]：old，强引用保持
  MsObjList* dead = msObjListNew(&vm);  // 栈 [1]：old，稍后断强引用
  MsObjList* res = msObjListNew(&vm);   // 栈 [2]：old，断强引用后经 get() 复活
  EXPECT(ctx, live != NULL && dead != NULL && res != NULL);
  msVmPush(&vm, msValueObj(&live->head));
  msVmPush(&vm, msValueObj(&dead->head));
  msVmPush(&vm, msValueObj(&res->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 三者晋升 old：major 的判定对象（young 目标被 weakClear 显式排除，测不到强引用语义）
  live = (MsObjList*)vm.stack[0].as.obj;
  dead = (MsObjList*)vm.stack[1].as.obj;
  res = (MsObjList*)vm.stack[2].as.obj;
  EXPECT(ctx, !gcIsYoung(h, &live->head) && !gcIsYoung(h, &dead->head) && !gcIsYoung(h, &res->head));
  // 断强引用须先于 STW#1：STW#1 已置色的对象本周期即浮动垃圾，造不出"STW#2 时的白色 old target"。此后到 msObjWeakNew 之间
  // dead/res 仅由 C 局部持有——该窗口无回收点（STW#1 不清扫；STW#2 先清弱表后清扫），故安全
  vm.stack[1] = msValueNil();
  vm.stack[2] = msValueNil();
  gcMajorStart(&vm);
  MsObjWeak* wLive = msObjWeakNew(&vm, &live->head);  // MARKING 期诞生：黑
  MsObjWeak* wDead = msObjWeakNew(&vm, &dead->head);
  MsObjWeak* wRes = msObjWeakNew(&vm, &res->head);
  EXPECT(ctx, wLive != NULL && wDead != NULL && wRes != NULL);
  EXPECT(ctx, (wLive->head.flags & MS_OBJ_MARK) != 0);
  msVmPush(&vm, msValueObj(&wLive->head));  // 弱引用节点入栈为 root：下一周期 weakClear 仍会处理它们
  msVmPush(&vm, msValueObj(&wDead->head));  // 栈 [4]
  msVmPush(&vm, msValueObj(&wRes->head));   // 栈 [5]
  msVmPush(&vm, msObjWeakGet(wRes));  // 经 get() 复活：栈 [6] 是此刻唯一的强引用（STW#2 栈重扫置色，不清）
  MsObjList* flt = msObjListNew(&vm);  // 浮动候选：MARKING 期晋升 → 黑 → 建弱引用 → 断强引用
  msVmPush(&vm, msValueObj(&flt->head));  // 栈 [7]
  gcMinor(&vm);
  gcMinor(&vm);
  flt = (MsObjList*)vm.stack[7].as.obj;
  EXPECT(ctx, !gcIsYoung(h, &flt->head) && (flt->head.flags & MS_OBJ_MARK) != 0);  // 晋升副本诞生即黑
  MsObjWeak* wFlt = msObjWeakNew(&vm, &flt->head);
  msVmPush(&vm, msValueObj(&wFlt->head));  // 栈 [8]
  vm.stack[7] = msValueNil();
  MsObjList* yLive = msObjListNew(&vm);  // 存活的 young 目标：minor 跟随新址；major 不触碰
  msVmPush(&vm, msValueObj(&yLive->head));  // 栈 [9]
  MsObjWeak* wYoung = msObjWeakNew(&vm, &yLive->head);
  msVmPush(&vm, msValueObj(&wYoung->head));  // 栈 [10]
  gcMinor(&vm);  // yLive 复制（age1 仍 young）
  EXPECT(ctx, wYoung->target == vm.stack[9].as.obj && wYoung->target != &yLive->head);
  gcSetGcThreadHold(&vm, false);  // 放行：GC 线程并发标记
  for (int i = 0; i < 200; i++) { (void)gcOldAlloc(&vm, 80); }  // 分配风暴制造并发标记窗口
  gcMajorFinishMark(&vm);  // 同步 STW#2 → weakClear
  EXPECT(ctx, wLive->target == &live->head);                                   // 强引用保持：不清
  EXPECT(ctx, wDead->target == NULL);                                          // 白 target：清
  EXPECT(ctx, wRes->target != NULL && wRes->target == vm.stack[6].as.obj);     // 复活：栈重扫置色，不清
  EXPECT(ctx, wFlt->target != NULL);                                           // 浮动垃圾：诞生即黑，本周期不清
  EXPECT(ctx, wYoung->target == vm.stack[9].as.obj);                           // young 目标：major 不触碰
  MsObjWeak* wSweep = msObjWeakNew(&vm, &live->head);  // SWEEPING 期建弱引用（分配窗口）
  gcMajorFinish(&vm);
  EXPECT(ctx, msObjWeakGet(wSweep).as.obj == &live->head);
  EXPECT(ctx, gcSlotRefValid(&vm, &vm.stack[6]) && !(vm.stack[6].as.obj->flags & MS_OBJ_FREE));  // 复活对象未被回收
  gcSetGcThreadHold(&vm, true);
  gcMajorStart(&vm);
  gcMajorFinishMark(&vm);  // 下一周期：浮动垃圾此刻才被判定不可达
  EXPECT(ctx, wFlt->target == NULL);
  EXPECT(ctx, wRes->target != NULL && wDead->target == NULL);  // 复活者仍活；已清者不复活
  gcMajorFinish(&vm);
  gcSetGcThreadHold(&vm, false);
  msVmFree(&vm);
}
```

   头文件追加 `#include "gc/gc_old.h"`（`gcOldAlloc`）。栈布局注释即契约：弱引用节点必须入栈为 root——否则第二周期它们
   已是白节点，`weakClear` 会跳过（第一周期靠"诞生即黑"仍被处理，恰是审查员疑虑 3 的情形，不能依赖）。

   **断强引用必须先于 STW#1**（控制者初稿的第三处错，实现者首跑红后以探针定位、未改断言即上报）：STW#1 已置色的对象
   在本周期即浮动垃圾——初稿把断强引用放在 MARKING 期，`dead` 与 `res` 都被 STW#1 根扫描置色，`wDead->target == NULL`
   在第一周期不可能成立，而"复活"也是 STW#1 兜的底。前移后第一周期的四条断言才各有实义：`wLive` 不清（强引用）、
   `wDead` 清（白 target）、`wRes` 不清（复活）、`wFlt` 不清（浮动）。

   **变异检查**（四项，实测红点：①③④ 各命中预期行，② 仅命中 `wYoung` 行）：临时摘掉 `gcStw2Locked` 的 `gcWeakClearDead`
   调用 → `wDead->target == NULL` 处须红；临时摘掉 `weakClear` 的 `!gcIsYoung(...)` 条件 → `wYoung->target == …` 处须红
   （young 目标未置色，会被误清）；临时摘掉 `gcMinor` 的 `gcWeakFixupMinor` 调用 → 跟随断言处须红；④ 把复活那行
   `msVmPush(&vm, msObjWeakGet(wRes))` 换成压一个无关的存活对象（**不可字面注掉**：后续栈槽会错位、读到栈顶之外——测试自身
   的未定义行为；实现者据实调整了执行方式）→ `wRes->target != NULL && …` 处须红（证明复活断言不是靠 STW#1 兜底）。
   逐项还原并在报告中确认。
2. `src/gc/weakref.c` `gcWeakClearDead` 注释补两点：STW#2 停顿随在用 weakref 数线性增长（与 perm 全量走查同型；
   `stw2Ns` 环可观测）；位置**不可**移入 SWEEPING 摊销（会与 `get()` 复活竞态：返回未置色的将死对象 → 无处置色 → 被扫）。

语言文档（`docs/language/10-builtins.md` 的 `get()` 契约、`22-object-model.md` 仍写的旧设计"全局弱表 `对象→weak 节点链`"、
`23-gc.md` 的清理时机）归 Task 11 的文档同步，措辞见该任务。`gc_weakref` 现 6 用例；ctest 总数不变（200）。

Run: `cmake --build build` → `build\tests\test_gc_weakref.exe`（带超时）6 用例；`cmake --build build --clean-first` → 全量 200。
Commit: `🧪 test(gc): real-thread weakref clearing across marking, floating garbage and resurrection`

落地：`5a77e8eac`（`gc_weakref` 6 用例；真线程用例连跑 50 次全过；四项变异检查全部命中预期行；clean-first 零警告；200/200）。
实现者首跑即红（控制者初稿的第三处错，见上）、以探针定位、未改断言即上报——处理得当。**Task 7 关闭**（`07a3c7137` +
`5a77e8eac`）。语言文档同步归 Task 11。

控制者流程备注：本用例初稿连错三处（目标未晋升、弱引用节点未入栈、断强引用晚于 STW#1），共同点是按意图语义设计测试而
漏掉 GC 阶段的时序细节。Task 5 的用例一次通过，是因为先经质量审查员批判了设计再派发。**此后凡由控制者署名设计的新用例，
先过审查员的设计批判，再派实现者。**

---

## Task 8: Handle 注册表

**Files:**
- Create: `src/gc/handles.h/.c`
- Modify: `src/gc/gc.h`（字段）、`gc.c`（init/free/roots）、`CMakeLists.txt`、`tests/unit/test_gc_mark.c`

- [x] **Step 8.1: 写失败测试**（`test_gc_mark.c` 头文件追加 `gc/handles.h`；用例表追加 `handleRootSurvivesFull, handleUnrootReleases`）

```c
TEST(handleRootSurvivesFull) {  // 仅 handle 引用的对象跨 full GC（含 minor 移动）可达；取值恒为现址
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  MsObjList* obj = msObjListNew(&vm);
  EXPECT(ctx, obj != NULL);
  MsObj* addr = &obj->head;
  MsGcHandle hd = gcHandleRoot(&vm, msValueObj(addr));
  EXPECT(ctx, hd >= 0);
  EXPECT_EQ(ctx, 1, (long long)gcHandleCount(h));
  gcCollectAll(&vm);  // 栈上无强引用：仅 handle 注册表为 root
  MsValue got = gcHandleValue(&vm, hd);
  EXPECT(ctx, got.kind == MS_VAL_OBJ && got.as.obj->type == MS_OBJ_LIST);  // minor 复制后槽已修正
  EXPECT(ctx, ((MsObjList*)got.as.obj)->count == 0);
  msVmFree(&vm);
}

TEST(handleUnrootReleases) {  // 解除后无其他引用 → 回收；空位复用（索引稳定）；陈旧 handle 取值为 nil
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  GcHeap* h = vm.heap;
  MsObjList* obj = msObjListNew(&vm);
  EXPECT(ctx, obj != NULL);
  msVmPush(&vm, msValueObj(&obj->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 晋升 old：回收须经 major
  MsGcHandle spare = gcHandleRoot(&vm, msValueNil());
  gcHandleUnroot(&vm, spare);  // 先占后放：空位栈复用
  MsGcHandle hd = gcHandleRoot(&vm, vm.stack[vm.stackTop - 1]);
  EXPECT_EQ(ctx, 0, (long long)hd);  // 复用空位 0（稳定槽索引）
  vm.stackTop = 0;                   // 弹强引用
  gcCollectAll(&vm);
  MsValue got = gcHandleValue(&vm, hd);
  EXPECT(ctx, got.kind == MS_VAL_OBJ && !gcIsYoung(h, got.as.obj));  // 仅 handle 为 root：存活
  gcHandleUnroot(&vm, hd);
  EXPECT_EQ(ctx, 0, (long long)gcHandleCount(h));
  gcCollectAll(&vm);
  EXPECT(ctx, msIsNil(&gcHandleValue(&vm, hd)));  // 陈旧 handle：槽已置 nil
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);      // 无 root → 回收
  msVmFree(&vm);
}
```

- [x] **Step 8.2: 确认失败**

Run: `cmake --build build 2>&1 | Select-String "error" | Select-Object -First 5`
Expected: 编译错误 `cannot open include file: 'gc/handles.h'`

- [x] **Step 8.3: 实现——`src/gc/handles.h/.c`（新建）**

```c
// Handle 注册表（T027，25 §4 前置）：C API 的稳定根槽——GC 扫描为 root，对象移动由 FORWARD 模式原地修正。
// handle 为稳定槽索引（非指针）；空位经栈复用；scope 栈与 ms.h 包装归 T033
#ifndef INCLUDE_MS_GC_HANDLES_H_
#define INCLUDE_MS_GC_HANDLES_H_

#include "gc/gc.h"

typedef int32_t MsGcHandle;  // 稳定槽索引；对已解除/越界句柄取值得 nil

MsGcHandle gcHandleRoot(MsVM* vm, MsValue v);          // 注册为 root（OOM 为设计上致命：MS_ARRAY_PUSH 断言）
MsValue gcHandleValue(MsVM* vm, MsGcHandle handle);    // 槽现值（对象移动后即新址）
void gcHandleUnroot(MsVM* vm, MsGcHandle handle);      // 解除：槽置 nil，索引入空位栈（重复解除属契约不可达）
int32_t gcHandleCount(const GcHeap* heap);             // 在用句柄数

#endif  // INCLUDE_MS_GC_HANDLES_H_
```

```c
// Handle 注册表实现（T027）
#include "gc/handles.h"

MsGcHandle gcHandleRoot(MsVM* vm, MsValue v) {
  GcHeap* heap = vm->heap;
  if (heap->handleFreeCount > 0) {  // 空位复用：索引稳定
    int32_t idx = heap->handleFree[--heap->handleFreeCount];
    heap->handles[idx] = v;
    return idx;
  }
  MS_ARRAY_PUSH(heap->handles, heap->handleCount, heap->handleCap, v);
  return heap->handleCount - 1;
}

MsValue gcHandleValue(MsVM* vm, MsGcHandle handle) {
  if (handle < 0 || handle >= vm->heap->handleCount) {
    return msValueNil();
  }
  return vm->heap->handles[handle];
}

void gcHandleUnroot(MsVM* vm, MsGcHandle handle) {
  GcHeap* heap = vm->heap;
  if (handle < 0 || handle >= heap->handleCount) {
    return;
  }
#ifndef NDEBUG
  for (int32_t i = 0; i < heap->handleFreeCount; i++) {
    MS_ASSERT(heap->handleFree[i] != handle);  // 重复解除会使同一索引被两次复用（契约不可达）
  }
#endif
  heap->handles[handle] = msValueNil();
  MS_ARRAY_PUSH(heap->handleFree, heap->handleFreeCount, heap->handleFreeCap, handle);
}

int32_t gcHandleCount(const GcHeap* heap) {
  return heap->handleCount - heap->handleFreeCount;
}
```

- [x] **Step 8.4: 实现——接线**

`gc.h` `GcHeap` 追加：`MsValue* handles; int32_t handleCount, handleCap; int32_t* handleFree; int32_t handleFreeCount,
handleFreeCap;  // T027 handle 注册表（槽 + 空位栈）`；`gc.c` `gcHeapInit` 置 NULL/0，`gcHeapFree` 释放两数组；
  `gcMarkRoots` 末尾加 `gcMarkValueRange(vm, heap->handles, heap->handleCount);  // T027：handle 注册表（root）`
  （`gcMarkValueRange` 对 count ≤ 0 安全）；`CMakeLists.txt` `target_sources(ms_gc PRIVATE src/gc/handles.c)`。

- [x] **Step 8.5: 跑测通过 + 全量回归 + 提交**

Run: `cmake --preset debug; cmake --build build; ctest --test-dir build -R gc_mark --output-on-failure; ctest --test-dir build --output-on-failure`
Expected: `gc_mark` 36 用例 PASS；全量 `200` 全绿
Commit: `✨ feat(gc): handle registry as GC root (C API prerequisite)`

落地：`d1f6bf448`（spec ✅ / 质量 **Yes**；200/200，`gc_mark` 36 用例）+ 卫生 `7ce573ceb`（`MsGcHandle` 注释精确化：已解除且槽未复用时
为 nil、槽复用后旧 handle 读到新值、C 局部契约；越界守卫补三行断言）。实现偏离四条均为计划缺陷的必要修正：测试对函数返回值
取址（C2102）、`gcMarkRoots` 内无 `heap` 局部、两处既有注释因接线成为假陈述，以及**任务书的两个用例对 root 扫描空转**——
实现者主动做变异核验（注释掉 handle 扫描后两用例仍全绿：槽里的 from-space 残骸指针在 stress 关闭时照样读得出类型与
`count`；被清扫成空闲节点的对象 `kind == MS_VAL_OBJ && !gcIsYoung` 依然成立），以 `gcSlotRefValid`（先于任何解引用）与
`got.as.obj != addr` 补强，变异下在三行新增断言处转红（经审查员独立复现）。质量审查的穷举结论：注册不置色、解除不设删除
屏障（用户显式宣判死亡——精确回收，与栈弹出语义一致）、无需 GC 锁（`gcMarkRoots` 只由 mutator 调用，GC 线程不读 roots）——
"骑既有不变式而非新造机制"。Release 下重复解除无兜底：属 T033 scope 栈的契约（弹栈即解除、至多一次）。
顺带发现的既有问题（未处理）：测试二进制对不存在的用例号也打印 `all tests passed` / exit 0（30 个测试程序各自的 `main`
只跑匹配序号）——套件级问题，宜另开小任务。**Task 8 关闭。**

---

## Task 9: fixture `gc/major_cycle.ms`（并发 major 端到端）

**Files:** Create `tests/fixtures/gc/major_cycle.{ms,out,err,env,gcstats,timeout}`

- [x] **Step 9.1: 写用例与期望**（期望值由独立 Python 模型算出：遍历同一算法统计非 nil 元素数与校验和；
  实跑输出须逐行相等，不等即实现或模型有误，须查因而非改 golden）

```
major_cycle.ms:  // 分代 + major 混合压力（T027 §5.2）：全局容器长期持有晋升对象，循环中确定性"断链"
                  // 制造 old 垃圾；.env 压低 pacer 下限 → Debug 时限内触发多轮并发 major
                  var keep = []
                  var sink = 0
                  for i in range(6000) {
                      keep.append({"id": i, "tag": "t" + str(i % 13), "items": [i, i * 2]})
                      if i % 3 == 0 {
                          sink = sink + len(keep)
                      }
                      if i % 7 == 5 && len(keep) > 2 {
                          keep[(i * 5) % len(keep)] = nil
                      }
                      if i % 4 == 0 {
                          keep.append("s" + str(i % 5))
                      }
                  }
                  var filled = 0
                  var total = 0
                  for v in keep {
                      if v is nil { continue }
                      filled = filled + 1
                      if type(v) == "string" {
                          total = total + len(v)
                      } else {
                          total = total + v["id"] + len(v["items"])
                      }
                  }
                  print filled
                  print total
                  print sink
major_cycle.out:  （三行，依次如下）
6643
16085784
7499000
major_cycle.err:      gc: major=
major_cycle.env:      MS_GC_FULL_FLOOR=65536
major_cycle.gcstats:  （空文件）
major_cycle.timeout:  30
```

- [x] **Step 9.2: 实跑核对**

Run: `build\ms.exe tests\fixtures\gc\major_cycle.ms`（期望 stdout 三行同上）；`$env:MS_VM_STATS='1'; $env:MS_GC_FULL_FLOOR='65536'; build\ms.exe tests\fixtures\gc\major_cycle.ms 2>&1 | Select-String "gc:"; $env:MS_VM_STATS=''; $env:MS_GC_FULL_FLOOR=''`
Expected: 输出逐行相等；stderr 含 `gc: minor=... major=N`（N ≥ 2）与 `gc: major=N stw1 p50=...`、`gc: major assist=...`
（记录实测 stw1/stw2 的 p50/p99 到任务文档 DoD 证据）

- [x] **Step 9.3: 跑测通过 + 提交**

Run: `ctest --test-dir build -R "major_cycle|gc_" --output-on-failure` → PASS
Commit: `🧪 test(fixtures/gc): major cycle churn fixture with pacer floor env and stats needle`

落地：`3c437fd87`（spec ✅：六个文件与计划一致（唯一偏离——计划脚本的 `print filled` 是语句写法，本语言的 `print` 是内置函数，
计划原文经实证报 `MSE1001` 无法运行）；期望值经实现者与审查员各自独立的 Python 模型 + 实跑三方一致；201/201）。
实测（Debug，`.env` 配置）：major=3、assist=3，stw1 p50 ≈ 40–44µs / p99 ≈ 55–82µs，stw2 p50 ≈ 14–17µs / p99 ≈ 15–26µs，
单跑 70–122 ms——Task 11 的 DoD 证据。五配置（缺省 / floor / forcegc / stress / young4k）stdout 与退出码一致。
如实记录的规格弱点：`.err` 针串 `gc: major=` 在 `major=0` 的统计行里也命中——去掉 `.env` 后 fixture 仍 PASS；缺省下限 16 MiB
从未达到（晋升约 1.2 MB），ctest 守护的是"统计行被打印"而非"并发 major 已触发"（加强方案见 Task 6 的 Step 6.8）。
另：`MS_GC_STRESS=1` 下诊断门在 minor 后直接返回、不消费 pacer 标志——即使下限 64 KiB 也 major=0（既定语义；STRESS 不是能
锻炼并发 major 的配置）；`MS_FORCE_GC=1` 全局环境下本 fixture 约 35–37 s，超过其 `.timeout`（非本用例配置）。
质量 **Yes**：6/6 次 `major=3, assist=3` 完全一致（assist=3 证明 mutator 真实分摊了标记）；`keep.append(新 young 对象)` 走
`msWriteBarrier` 打到混合屏障慢路径、`keep[i] = nil` 打到 Yuasa 删除屏障——young→old 的并发写屏障压力经代码级核实确在并发窗口内
持续触发。两项非阻塞跟进并入 Task 6 的 Step 6.8（`.gcstats` 阈值断言；fixture 对诊断开关密封）。**Task 9 关闭。**

---

## Task 10: 随机脚本模糊 `tools/fuzz_gc.py` + CI 夜跑

判据: GC 配置只改变回收时机，不得改变程序可观察行为——同一脚本在 5 种配置下 stdout 与退出码必须一致，
且不得崩溃或出现 sanitizer 报告。生成器只产出类型安全、下标有守卫、输出确定性的脚本。

**Files:**
- Create: `tools/fuzz_gc.py`、`tests/unit/test_fuzz_gc.py`、`.github/workflows/mslang-cc-gc-nightly.yml`（Step 10.7 起位于 monorepo 根）

- [x] **Step 10.1: 写失败测试**（`tests/unit/test_fuzz_gc.py` 新建）

```python
"""tools/fuzz_gc.py 单测（标准库 unittest，零依赖）。

运行：python -m unittest tests.unit.test_fuzz_gc -v
生成器确定性与单次运行判据为纯逻辑用例；端到端一致性用例在找不到 ms 可执行文件时跳过。
"""

from __future__ import annotations

import importlib.util
import tempfile
import unittest
from pathlib import Path
from types import ModuleType

ROOT = Path(__file__).resolve().parents[2]


def _load() -> ModuleType:  # tools/ 不是包：按文件路径加载模块
    spec = importlib.util.spec_from_file_location("fuzz_gc", ROOT / "tools" / "fuzz_gc.py")
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class TestGenerate(unittest.TestCase):

    def test_same_seed_same_text(self) -> None:
        fuzz = _load()
        self.assertEqual(fuzz.generate(42), fuzz.generate(42))

    def test_seed_varies(self) -> None:
        fuzz = _load()
        self.assertNotEqual(fuzz.generate(1), fuzz.generate(2))

    def test_structure(self) -> None:
        fuzz = _load()
        text = fuzz.generate(7)
        self.assertTrue(text.startswith("// fuzz_gc seed=7\n"))
        self.assertEqual(text.count("\nfor i in range("), 1)  # 单层主循环
        self.assertTrue(text.endswith("print len(maps) + len(ints) + len(strs) + len(fns) + len(nodes) + len(weak)\n"))


class TestClassify(unittest.TestCase):

    def test_accepts_clean_run(self) -> None:
        self.assertIsNone(_load().classify(0, "1\n", ""))

    def test_flags_sanitizer_report(self) -> None:
        reason = _load().classify(0, "", "==1==ERROR: AddressSanitizer: heap-use-after-free")
        self.assertIsNotNone(reason)
        self.assertIn("sanitizer", reason)

    def test_flags_compile_error(self) -> None:
        self.assertIn("compile", _load().classify(3, "", "") or "")

    def test_flags_runtime_error(self) -> None:
        self.assertIn("runtime error", _load().classify(1, "", "IndexError: x") or "")

    def test_flags_crash_exit_code(self) -> None:
        self.assertIn("3221225477", _load().classify(3221225477, "", "") or "")


class TestEndToEnd(unittest.TestCase):

    def test_configs_agree(self) -> None:
        fuzz = _load()
        try:
            ms = fuzz.find_ms(None, ROOT)
        except fuzz.ToolError:
            self.skipTest("ms executable not built")
        with tempfile.TemporaryDirectory() as td:
            for seed in (1, 2, 3):
                self.assertEqual(fuzz.check_seed(ms, seed, Path(td), fuzz.CONFIGS, 60.0), [], f"seed {seed}")


if __name__ == "__main__":
    unittest.main()
```

- [x] **Step 10.2: 确认失败**

Run: `python -m unittest tests.unit.test_fuzz_gc 2>&1 | Select-Object -Last 5`
Expected: 全部用例 ERROR（`FileNotFoundError`/`NoneType`：`tools/fuzz_gc.py` 不存在）

- [x] **Step 10.3: 实现——`tools/fuzz_gc.py`**（新文件，分段给出；Python 3.14、完整类型标注、`X | None`）

```python
#!/usr/bin/env python3
"""fuzz_gc.py — GC 随机脚本模糊（T027，roadmap 期 7 出口标准）。

随机生成确定性的 ms 脚本（种子可复现），逐个在多种 GC 配置下运行：同一脚本的 stdout 与退出码在各配置下
必须一致，且不得崩溃或出现 sanitizer 报告——GC 配置只改变回收时机，不得改变程序可观察行为。

用法：
  python tools/fuzz_gc.py --count 1000                 # 1000 个脚本 × 全部配置
  python tools/fuzz_gc.py --seed 7 --count 20 --jobs 4
  python tools/fuzz_gc.py --hours 24                   # 时长模式：到时为止
  python tools/fuzz_gc.py --configs default,forcegc    # 配置子集

退出码：0 全部通过；1 存在崩溃 / 输出不一致 / 生成脚本不可编译；2 环境错误（找不到 ms 可执行文件等）。
失败脚本保留在 --out 目录的 failures/ 子目录（--out 缺省为临时目录，路径打印在摘要里）。
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import random
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from pathlib import Path

EXE_NAME = "ms.exe" if os.name == "nt" else "ms"
RUN_TIMEOUT_S = 60.0  # 单次运行上限（FORCE_GC / STRESS 配置显著变慢）
OUTPUT_CAP = 1 << 20  # 输出捕获上限（防失控脚本撑爆内存）
SANITIZER_NEEDLES = ("AddressSanitizer", "LeakSanitizer", "UndefinedBehaviorSanitizer", "runtime error:")
# ms 约定退出码（27 §10）：0 正常 / 1 运行时错误 / 3 编译错误；其余（含负数信号）视为崩溃

# GC 配置矩阵（T027 spec §12）：缺省 / 最小 nursery / 诊断压测 / 每安全点强制 full / 压低 pacer 下限的并发 major
CONFIGS: dict[str, dict[str, str]] = {
    "default": {},
    "young4k": {"MS_GC_YOUNG_KB": "4"},
    "stress": {"MS_GC_STRESS": "1"},
    "forcegc": {"MS_FORCE_GC": "1"},
    "major": {"MS_GC_FULL_FLOOR": "4096", "MS_GC_YOUNG_KB": "16"},
}


class ToolError(Exception):
    """环境/用法错误（退出码 2）。"""


# 脚本前导：类型安全的负载（map / 闭包 / 生成器 / 实例）；{seed} 为占位符
PRELUDE = """// fuzz_gc seed={seed}
class Node {
    var v, next

    func __init__(v) {
        this.v = v
        this.next = nil
    }
}

class Box {
    func noop() -> 0
}

func make(i) {
    return {"id": i, "tag": "t" + str(i % 13), "items": [i, i * 2]}
}

func* gen(n) {
    for j in range(n) {
        yield j
    }
}

func mkCounter(n) {
    return func() { n += 1; return n }
}

var maps = []
var ints = []
var strs = []
var fns = []
var nodes = []
var weak = []
var table = {}
var sink = 0
"""
```

```python
def generate(seed: int, iterations: int = 120) -> str:
    """生成一个确定性脚本：同 (seed, iterations) 恒产生同一文本；每条语句只以确定性方式改写 sink。"""
    rng = random.Random(seed)
    iv = "i"  # 主循环变量
    # 局部变量以语句序号 k 命名：同作用域内不重复 var

    def s_map(k: int) -> list[str]:
        return [f"maps.append(make({iv} % 100000))"]

    def s_map_nil(k: int) -> list[str]:  # 断链：制造 old 垃圾
        return [f"if len(maps) > 3 {{ maps[({iv} * 3) % len(maps)] = nil }}"]

    def s_map_read(k: int) -> list[str]:
        return [
            "if len(maps) > 0 {",
            f"    var v{k} = maps[({iv} * 5) % len(maps)]",
            f"    if v{k} is nil {{",
            "        sink = sink + 1",
            "    } else {",
            f'        sink = sink + v{k}["id"] + len(v{k}["items"])',
            "    }",
            "}",
        ]

    def s_ints(k: int) -> list[str]:
        return [f"ints.append(({iv} * 7) % 1000)"]

    def s_ints_pop(k: int) -> list[str]:
        return ["if len(ints) > 2 {", "    sink = sink + ints.pop()", "}"]

    def s_ints_edit(k: int) -> list[str]:  # 结构性修改：归并 / 翻转 / 挪位（屏障锁区间）
        choice = k % 4
        if choice == 0:
            return ["if len(ints) > 1 {", "    ints.sort()", "}"]
        if choice == 1:
            return ["if len(ints) > 1 {", "    ints.reverse()", "}"]
        if choice == 2:
            return ["if len(ints) > 0 {", f"    ints.insert(0, {iv} % 50)", "}"]
        return ["if len(ints) > 3 {", "    ints.remove(ints[0])", "}"]

    def s_strs(k: int) -> list[str]:
        return [f'strs.append("s" + str({iv} % 97) + "-" + str({iv} % 7))']

    def s_strs_pop(k: int) -> list[str]:
        return ["if len(strs) > 4 {", f"    var v{k} = strs.pop()", f"    sink = sink + len(v{k})", "}"]

    def s_big(k: int) -> list[str]:  # > 32KB：大对象直入 old
        return [f'var big{k} = "y" * (40000 + {iv} % 100)', f"sink = sink + len(big{k})"]

    def s_fn(k: int) -> list[str]:  # 闭包捕获循环变量（每轮新绑定，04 §4）
        return [f"fns.append(func() {{ return {iv} * 7 + {k} }})"]

    def s_fn_call(k: int) -> list[str]:
        return ["if len(fns) > 0 {", f"    sink = sink + fns[({iv} * 11) % len(fns)]()", "}"]

    def s_counter(k: int) -> list[str]:  # 共享闭合 upvalue
        return [f"var c{k} = mkCounter({iv} % 13)", f"sink = sink + c{k}() + c{k}()"]

    def s_node(k: int) -> list[str]:
        return [f"nodes.append(Node({iv} % 100000))"]

    def s_node_link(k: int) -> list[str]:  # 实例字段写（内联 + 溢出数组两路径之一）
        return [
            "if len(nodes) > 3 {",
            f"    nodes[({iv} * 13) % len(nodes)].next = nodes[({iv} * 17) % len(nodes)]",
            "}",
        ]

    def s_node_read(k: int) -> list[str]:
        return [
            "if len(nodes) > 0 {",
            f"    var nd{k} = nodes[({iv} * 19) % len(nodes)]",
            f"    if nd{k}.next is nil {{",
            "        sink = sink + 1",
            "    } else {",
            f"        sink = sink + nd{k}.next.v",
            "    }",
            "}",
        ]

    def s_table_put(k: int) -> list[str]:
        return [f'table["k" + str({iv} % 23)] = {iv} % 1000']

    def s_table_read(k: int) -> list[str]:
        key = f'"k" + str(({iv} * 7) % 23)'
        return [f"if table.has({key}) {{", f"    sink = sink + table[{key}]", "}"]

    def s_table_remove(k: int) -> list[str]:  # 墓碑：删除屏障路径
        key = f'"k" + str({iv} % 23)'
        return [f"if table.has({key}) {{", f"    table.remove({key})", "}"]

    def s_table_iter(k: int) -> list[str]:
        return ["for kv, vv in table.items() {", "    sink = sink + vv", "}"]

    def s_weak(k: int) -> list[str]:  # 目标被 nodes 强持有：get() 恒非 nil（结果与 GC 时机无关）
        return ["if len(nodes) > 1 {", f"    weak.append(WeakRef(nodes[({iv} * 23) % len(nodes)]))", "}"]

    def s_weak_read(k: int) -> list[str]:
        return [
            "if len(weak) > 0 {",
            f"    var wv{k} = weak[({iv} * 29) % len(weak)].get()",
            f"    if wv{k} is nil {{",
            "        sink = sink + 5",
            "    } else {",
            f"        sink = sink + wv{k}.v",
            "    }",
            "}",
        ]

    def s_weak_garbage(k: int) -> list[str]:  # 弱引用垃圾目标：清理路径，不影响输出
        return [
            f"var tmp{k} = Node({iv})",
            f"var wg{k} = WeakRef(tmp{k})",
            f"tmp{k} = nil",
            f"wg{k} = nil",
        ]

    def s_gen(k: int) -> list[str]:  # 生成器：协程 YIELD 快照路径
        return [f"var g{k} = gen({iv} % 5)", f"for y{k} in g{k} {{", f"    sink = sink + y{k}", "}"]

    def s_box(k: int) -> list[str]:  # 实例字段生长：内联 8 槽 + 溢出数组（T022 Shape 转移链）
        lines = [f"var b{k} = Box()"]
        lines += [f"b{k}.f{j} = {iv} % ({j} + 2)" for j in range(12)]
        lines.append(f"sink = sink + b{k}.f11")
        return lines

    def s_slice(k: int) -> list[str]:
        return [
            "if len(ints) > 3 {",
            f"    var part{k} = ints[0:3]",
            f"    var cat{k} = part{k} + [1, 2]",
            f"    sink = sink + len(cat{k})",
            "}",
        ]

    def s_try(k: int) -> list[str]:  # 下标落在 [len, len+2] 时越界 → IndexError 捕获路径
        return [
            "try {",
            f"    sink = sink + ints[({iv} * 7) % (len(ints) + 3)]",
            "} catch e {",
            "    sink = sink + 1000",
            "}",
        ]

    def s_throw(k: int) -> list[str]:
        return ["try {", '    throw ValueError("boom")', "} catch e {", "    sink = sink + 3", "}"]

    def s_inner_loop(k: int) -> list[str]:  # 嵌套回边：安全点嵌套
        return [f"for j{k} in range({iv} % 4) {{", f"    maps.append(make(j{k}))", f"    sink = sink + j{k}", "}"]

    # 权重：分配类语句加倍（制造晋升与 old 垃圾）
    statements: list[Callable[[int], list[str]]] = [
        s_map, s_map, s_map, s_map_nil, s_map_read, s_ints, s_ints, s_ints_pop, s_ints_edit, s_strs, s_strs,
        s_strs_pop, s_big, s_fn, s_fn, s_fn_call, s_counter, s_node, s_node, s_node_link, s_node_read, s_table_put,
        s_table_put, s_table_read, s_table_remove, s_table_iter, s_weak, s_weak_read, s_weak_garbage, s_gen, s_try,
        s_box, s_slice, s_throw, s_inner_loop,
    ]
    body: list[str] = []
    for k in range(iterations):
        body.extend("    " + line for line in rng.choice(statements)(k))
    tail = (
        f"for i in range({iterations}) {{\n" + "\n".join(body) + "\n}\n\nprint sink\n"
        "print len(maps) + len(ints) + len(strs) + len(fns) + len(nodes) + len(weak)\n"
    )
    return PRELUDE.replace("{seed}", str(seed)) + "\n" + tail


def find_ms(explicit: Path | None, root: Path) -> Path:
    """探测优先级：--ms > 环境变量 MS_EXE > build/Debug > build（run_tests.py 同款）。"""
    if explicit is not None:
        if not explicit.is_file():
            raise ToolError(f"ms executable not found at {explicit}")
        return explicit
    candidates: list[Path] = []
    env = os.environ.get("MS_EXE")
    if env:
        candidates.append(Path(env))
    candidates.append(root / "build" / "Debug" / EXE_NAME)
    candidates.append(root / "build" / EXE_NAME)
    for cand in candidates:
        if cand.is_file():
            return cand
    raise ToolError("ms executable not found; build it first or pass --ms PATH")


def run_once(ms: Path, script: Path, env_over: dict[str, str], timeout: float) -> tuple[int, str, str]:
    """执行一次：返回 (退出码, stdout, stderr)；超时退出码记 -1（stderr 为 TIMEOUT）。"""
    env = dict(os.environ)
    env["MS_CACHE_OFF"] = "1"  # 确定性
    env.update(env_over)
    try:
        proc = subprocess.run([str(ms), str(script)], capture_output=True, timeout=timeout, check=False, env=env)
    except subprocess.TimeoutExpired:
        return -1, "", "TIMEOUT"
    out = proc.stdout[:OUTPUT_CAP].decode("utf-8", errors="replace").replace("\r\n", "\n")
    err = proc.stderr[:OUTPUT_CAP].decode("utf-8", errors="replace")
    return proc.returncode, out, err


def classify(code: int, out: str, err: str) -> str | None:
    """单次运行判据：None = 可接受（正常退出且无 sanitizer 报告）；否则返回失败原因。"""
    del out  # 输出一致性由 check_seed 跨配置比对
    for needle in SANITIZER_NEEDLES:
        if needle in err:
            return f"sanitizer report ({needle})"
    if code == 3:
        return "generated script does not compile"
    if code == 1:
        return f"runtime error: {err.splitlines()[0] if err else '(no message)'}"
    if code != 0:
        return f"crash/abnormal exit code {code}"
    return None


def check_seed(ms: Path, seed: int, out_dir: Path, configs: dict[str, dict[str, str]], timeout: float) -> list[str]:
    """生成并逐配置运行一个脚本；返回失败原因列表（空 = 通过）。失败脚本留档 failures/。"""
    script = out_dir / f"fuzz_{seed}.ms"
    script.write_text(generate(seed), encoding="utf-8", newline="\n")
    reasons: list[str] = []
    baseline: tuple[int, str] | None = None
    base_name = ""
    for name, env_over in configs.items():
        code, out, err = run_once(ms, script, env_over, timeout)
        bad = classify(code, out, err)
        if bad is not None:
            reasons.append(f"[{name}] {bad}")
        if baseline is None:
            baseline, base_name = (code, out), name
        elif (code, out) != baseline:
            reasons.append(f"[{name}] stdout/exit differs from [{base_name}]")
    if reasons:
        keep = out_dir / "failures"
        keep.mkdir(exist_ok=True)
        (keep / script.name).write_text(script.read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
    script.unlink(missing_ok=True)
    return reasons
```

```python
def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="fuzz_gc.py", description="ms GC random-script fuzzing")
    parser.add_argument("--count", type=int, default=100, help="number of scripts (ignored in --hours mode)")
    parser.add_argument("--seed", type=int, default=1, help="first seed (seeds are consecutive)")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1), help="parallel workers")
    parser.add_argument("--hours", type=float, default=0.0, help="soak duration in hours (0 = --count mode)")
    parser.add_argument("--configs", default="", help="comma-separated subset of config names")
    parser.add_argument("--ms", type=Path, default=None, help="explicit path to ms executable")
    parser.add_argument("--out", type=Path, default=None, help="directory for failing scripts")
    parser.add_argument("--timeout", type=float, default=RUN_TIMEOUT_S, help="per-run timeout in seconds")
    args = parser.parse_args(argv)
    root = Path(__file__).resolve().parents[1]
    try:
        ms = find_ms(args.ms, root)
        names = [name for name in args.configs.split(",") if name] or list(CONFIGS)
        unknown = [name for name in names if name not in CONFIGS]
        if unknown:
            raise ToolError(f"unknown config(s): {', '.join(unknown)}; known: {', '.join(CONFIGS)}")
    except ToolError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    configs = {name: CONFIGS[name] for name in names}
    out_dir = args.out if args.out is not None else Path(tempfile.mkdtemp(prefix="ms_fuzz_gc_"))
    out_dir.mkdir(parents=True, exist_ok=True)
    deadline = time.monotonic() + args.hours * 3600.0 if args.hours > 0.0 else None
    started = time.monotonic()
    done = failed = 0
    failures: list[str] = []
    next_seed = args.seed
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        while deadline is not None or done < args.count:
            size = max(1, args.jobs * 8) if deadline is not None else min(max(1, args.jobs * 8), args.count - done)
            batch = list(range(next_seed, next_seed + size))
            next_seed += size
            results = pool.map(lambda seed: check_seed(ms, seed, out_dir, configs, args.timeout), batch)
            for seed, reasons in zip(batch, results, strict=True):
                done += 1
                if reasons:
                    failed += 1
                    failures.append(f"seed {seed}: " + "; ".join(reasons))
            if deadline is not None and time.monotonic() >= deadline:
                break
    print(f"fuzz_gc: {done} scripts x {len(configs)} configs, {failed} failed, {time.monotonic() - started:.1f}s")
    print(f"fuzz_gc: failures kept under {out_dir / 'failures'}")
    for line in failures[:50]:
        print(f"FAIL {line}")
    if failed > 50:
        print(f"... {failed - 50} more")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
```

- [x] **Step 10.4: CI 夜跑 `.github/workflows/mslang-cc-gc-nightly.yml`**（新文件，Step 10.7 起位于 monorepo 根；24h 压力以 CI 抽样形式落地——任务书 §6）

```yaml
name: mslang-gc-nightly

on:
  schedule:
    - cron: "0 18 * * *"  # UTC 每日：GC 压力抽样夜跑（T027 DoD：24h 随机脚本以抽样形式落地）
  workflow_dispatch:
    inputs:
      hours:
        description: "soak duration in hours (0 = fixed --count only)"
        default: "2"

defaults:
  run:
    working-directory: aicode/mslang-cc

jobs:
  gc-fuzz-asan:
    runs-on: ubuntu-latest
    timeout-minutes: 360
    steps:
      - uses: actions/checkout@v4
      - run: cmake --preset asan
      - run: cmake --build build
      - name: fuzz (sanitizer build)
        run: python tools/fuzz_gc.py --count 2000 --hours "${{ github.event.inputs.hours || '2' }}"
```

本机 ctest 挂起防护（Task 4 实现者报告的环境问题）：单测项经 `cmake/Tests.cmake` 的 `ms_add_test` 注册、**没有 TIMEOUT**
（fixture/conformance 项均有 60s）；Windows Debug 下 `MS_ASSERT` 触发时 `abort()` 经 Windows Error Reporting 挂住而不退出，
ctest 会无限期等待。最小修法：`ms_add_test` 的 `set_tests_properties` 加 `TIMEOUT 60`（一行，与既有逐行风格一致）。
验证：临时在任一单测里放一条恒假的 `MS_ASSERT`，`ctest -R <该测试> -VV` 须在超时后被判失败而非永久挂起
（跑完还原并在报告中说明）。

- [x] **Step 10.5: 跑测通过**

Run: `python -m unittest tests.unit.test_fuzz_gc -v 2>&1 | Select-Object -Last 8; python tools/fuzz_gc.py --count 40 --jobs 8`
Expected: Python `OK`（端到端用例在已构建 ms 上实跑 3 种子 × 5 配置全一致）；fuzz 摘要 `40 scripts x 5 configs, 0 failed`。
若出现 `generated script does not compile` / `runtime error`：属生成器模板缺陷——对照报错修正模板语句（不改判据）后重跑；
若出现 `stdout/exit differs` 或 sanitizer 报告：这是被发现的 GC 缺陷，保留 `failures/` 脚本，按系统化调试定位修复后重跑

- [x] **Step 10.6: 全量回归 + 提交**

Run: `ctest --test-dir build --output-on-failure` → `201` 全绿（196 基线 + gc_mark + gc_weakref 两个单测程序
+ env_sidecar / weakref / major_cycle 三个 fixture；本任务不新增 ctest 项）
Commit: `🧪 test(gc): seeded random-script GC fuzzer with multi-config oracle and nightly soak`

- [x] **Step 10.7: 工作流迁移到 monorepo 根（用户裁决，2026-12-01）**

质量审查核实并经控制者复核：仓库根（`study`，monorepo，42 个顶层条目）**没有 `.github/`**；全仓库的工作流都嵌在子项目
目录下（`aicode/mslang-cc`、`aicode/minicli`、`aicode/minicli4` 各自的 `.github/workflows/ci.yml`），而 GitHub Actions 只发现
**仓库根** `.github/workflows/` 下的工作流——它们从未运行过。本项目的 `ci.yml` 内容本就按根级工作流写（`paths:
["aicode/mslang-cc/**"]` 过滤器 + `working-directory: aicode/mslang-cc`），只是放错了位置。这使"ASan 延后到 CI/夜跑"
的裁决没有渠道，DoD 第 7 项"24h 压力以 CI 抽样形式落地"亦未落地。**先于 T027 存在；处置超出本项目目录边界，由用户裁决：
移到 monorepo 根。**

1. 放宽稀疏检出以纳入根级 `.github/`（`git sparse-checkout add .github`——本 worktree 的稀疏锥只有 `aicode/mslang-cc`）
2. 以 `git mv` 保留历史：`aicode/mslang-cc/.github/workflows/ci.yml` → `.github/workflows/mslang-cc-ci.yml`；
   `aicode/mslang-cc/.github/workflows/gc-nightly.yml` → `.github/workflows/mslang-cc-gc-nightly.yml`。工作流 `name`
   分别改 `mslang-cc-ci` / `mslang-cc-gc-nightly`（根级名称须区分 monorepo 的其它项目）；`paths` 过滤器与
   `defaults.run.working-directory` 保持——它们正是为此而设。子目录下不再保留副本
3. 顺带把 Python 单测接入 CI（质量审查建议；此前两套单测只存在于开发者手跑）：在 `mslang-cc-ci.yml` 增设 `python-unit` 作业
   （ubuntu-latest；`actions/setup-python` 固定 3.14；`cmake --preset debug` + 构建——`test_fuzz_gc` 的端到端用例需要
   `build/ms`；`python -m unittest tests.unit.test_run_tests tests.unit.test_fuzz_gc`；作业级 `timeout-minutes`）
4. 验证：两个 YAML 可解析；`paths` 与 `working-directory` 指向正确；`git ls-tree` 确认根级 `.github/workflows/` 下恰有这两个
   文件、子目录下已无；文档中对工作流路径的引用（本计划 Step 11.4 的"CI `format` job"等）随之更新。**不在本机触发 CI**
   （不推送）——首次实际运行在合并时
Commit: `🔧 ci(mslang-cc): host workflows at the monorepo root so GitHub Actions discovers them`

落地：首次实现 `1189b1c33`（实现者按处置线在 `--jobs 32` 下遇 30 个 `TIMEOUT` 时停手上报——控制者裁定为诊断开关
`MS_FORCE_GC=1` 的固有代价而非 GC 缺陷，并下达五点调整：默认超时 300 s、超时口径 `timeout after Ns (slow or hung — review)`、
`check_seed` 的 `iterations` 参数、摘要打印种子区间、夜跑按日期派生种子）→ 返工 `56f81539e`（质量审查的 Important：判据的
跨配置比较此前**没有任何仓内单测锚定**——spec 审查员删掉比较后 0 个单测变红；补三条按 env 区分假 ms 的锚定用例，变异 M1 删
比较 → 2 红、M2 只比 stdout → 仅"退出码不一致"那条红。另：`run_once` 剥离子进程环境里残留的 `MS_*`（否则 shell 里的
`MS_GC_STRESS=1` 会让 default 配置静默偷跑 stress）、超时哨兵改 `None`（`-1` 与 POSIX SIGHUP 的 `returncode` 重叠）、
线程池单 seed 异常记为失败并继续、argparse 校验、夜跑失败留档 + 每批进度行、生成器新增"停放中的生成器"形态——实现者新写
`genHold` 而非复用 `gen`，因后者帧内只有整数与不可移动的 slab 迭代器，压不到帧槽的修复路径）→ 迁移 `db6d51ad7`。
量级（Debug）：`forcegc` 占单种子耗时 92%，中位 18 s、慢尾 48 s；300 脚本 `--jobs 32` 约 8 分钟；外推 1000 脚本约 26–37 分钟。
340 个脚本 × 5 配置输出全部一致，无崩溃。**未经 sanitizer**（见 Step 11.1）。
复审：返工 + 迁移的 spec ✅（三项变异全部命中；审查员独立手算并实跑"停放 2 个半消费生成器后 FIFO 恢复"的脚本）；
质量确认 **Yes**——提出九条发现的审查员逐条核销，并核实迁移的四个集成点（根树位置、`paths` 语义、`build/ms` 与
`find_ms` 的依赖链——端到端用例在 CI 将真跑而非跳过、`upload-artifact` 的路径相对工作区根而不吃 `working-directory`）。
**Task 10 关闭。** 遗留一条 Minor 转 Task 11-A：`check_seed` 的失败留档只有脚本本体，不含各配置的 `(code, stdout)`——夜跑在
ASan 下发现的不一致恰是本机不可复现的，"差异长什么样"须随脚本一起留档。另一条须知的后果：迁移使**整套** `ci.yml`
（7 项矩阵 + `format`）首次真正上线——首次实跑（合并时）可能暴露 runner 环境的琐碎问题，属预期内。

---

## Task 11: 收尾——ASan 全量、fuzz ≥1000、文档与任务状态

**Files:** Modify `docs/tasks/T027-concurrent-mark.md`、`docs/tasks/README.md`

- [x] **Step 11.1: 第二编译器门禁——本机 clang（GNU 前端 + MSVC ABI，不开 sanitizer）**

**ASan 延后（用户裁决，2026-11-30）**：仓库的 sanitizer 构建（`MS_SANITIZERS`）只支持 GCC/Clang 的非 MSVC 目标，`asan` 预设的条件是
`hostSystemName != Windows`；`clang.exe` 以 MSVC ABI 为目标时 CMake 判其为 `MSVC`，`-DMS_SANITIZERS=ON` 直接
`FATAL_ERROR`。本机无 WSL / Docker，VS 未装 ASan 运行库；LLVM 自带的 Windows ASan 运行库不支持 Debug CRT，自造构建配置
偏离预设且可行性无把握。**不推送任务分支**。因此 DoD 中"ASan+UBSan × 201 全绿"与"fuzz ≥1000 ASan 无崩溃"在交付时**未经验证**：
前者由合并触发的 CI `asan` 作业（ubuntu）给出，后者由合并后的首次夜跑给出——须在任务文档如实标注（见 Step 11.5）。
本机仍能拿到的那部分证据：第二个编译器前端下 `/W4 /WX` 等价的 `-Werror` 全新构建（`-Wall -Wextra -Werror -Wshadow`——
MSVC 不会报的 unused / sign-compare / shadow 类告警在此显形）+ 全量 ctest。

Run（仍只用 `build/` 一个构建目录；须在 VS 开发者环境下配置——`INCLUDE`/`LIB` 已就绪的 shell）：
```
Remove-Item -Recurse -Force build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=C:/Tools/LLVM/bin/clang.exe
cmake --build build
ctest --test-dir build --output-on-failure --timeout 120
```
Expected: 配置成功（`MS_SANITIZERS` 保持缺省 OFF）；`100% tests passed, 0 tests failed out of 201`。`-Werror` 下任何新告警
（unused / sign-compare / shadow 等）均为失败：就地修复（只改 T027 触碰过的代码；基线既有的告警若被 `-Werror` 拦住整个构建，
如实报告并给出清单，由控制者裁定——不要为了让 clang 构建通过而放宽编译选项）。若配置阶段就失败（clang 找不到 MSVC 头/库、
`/experimental:c11atomics` 的等价旗标缺失等）：记录失败原文，以 `NEEDS_CONTEXT` 上报，不要自行改 `CMakeLists.txt`。

- [ ] **Step 11.2: fuzz ≥1000 脚本（Debug MSVC 构建）**（未执行：用户裁决跳过）

先恢复 MSVC 构建（Step 11.3 的前三行），再：
Run: `python tools/fuzz_gc.py --count 1000 --jobs 8 --timeout 300 --out C:\Users\asmlo\AppData\Local\Temp\opencode\ms_fuzz_t027`
Expected: `1000 scripts x 5 configs, 0 failed`（roadmap 期 7 出口；非 ASan 构建——见 Step 11.1 的说明）。量级参考（Task 10 实测，
Debug，8 路）：300 脚本约 12 分钟，`forcegc` 占 91%，单线程慢尾可达 51 s；1000 脚本预计约 40 分钟。任何失败按 Step 10.5 的处置线：
模板缺陷修模板；`stdout/exit differs` / 崩溃 / sanitizer 文本 → GC 缺陷，留档最小化后上报，不改 `src/`。超时项逐个单线程复核
（诊断开关 `MS_FORCE_GC=1` 的慢尾不是缺陷；单线程复核仍超时才算失败）。

- [x] **Step 11.3: 恢复 MSVC 构建并三配置复核**

Run:
```
cmake --preset debug --fresh
cmake --build build --clean-first
ctest --test-dir build --output-on-failure
$env:MS_GC_YOUNG_KB='4'; ctest --test-dir build --output-on-failure; $env:MS_GC_YOUNG_KB=''
$env:MS_GC_STRESS='1'; ctest --test-dir build --output-on-failure; $env:MS_GC_STRESS=''
python -m unittest tests.unit.test_run_tests tests.unit.test_fuzz_gc
```
Expected: 三配置各 `201` 全绿；Python 两套 `OK`

- [x] **Step 11.4: 格式门禁**（`.github/workflows/mslang-cc-ci.yml` 的 CI `format` job 用 `clang-format --dry-run --Werror`；本机 `C:\Tools\LLVM\bin\clang-format.exe` 18.1.8）

**基线本身不满足该门禁**（实测 `ebee06715`：`src/vm/vm.c` 有 2721 条"code should be clang-formatted"，其余多数文件数十条，
多为尾注释对齐）——因此**禁止对既有文件整体 `clang-format -i`**（会重排数千行无关代码，违反外科手术式改动纪律）。口径分两类：

1. **T027 新增文件**须零违规（全新文件可自由格式化）：`src/gc/gc_mark.c/.h`、`gc_sweep.c/.h`、`gc_stats.c/.h`、
   `weakref.c/.h`、`handles.c/.h`、`src/vm/weakref_methods.c`、`tests/unit/test_gc_mark.c`、`tests/unit/test_gc_weakref.c`、
   `tools/fuzz_gc.py` 不在此列（Python）。
   Run: `C:\Tools\LLVM\bin\clang-format.exe --dry-run --Werror <新增文件...>` → 须无输出；有违规则**仅对这些文件**
   执行 `clang-format -i`，然后重跑 Step 11.3 的全新构建与全量 ctest
2. **既有文件**：本任务不得**新增**违规。逐文件比较基线与当前的违规条数，当前 ≤ 基线即通过；基线条数的取法：
   `git show ebee06715:aicode/mslang-cc/<path> > <temp>` 后 `clang-format --dry-run --Werror --assume-filename=<path> <temp>`
   并统计 `error:` 行数。若当前多于基线：只把 T027 新增/改动的那几行手工调成 clang-format 的期望形态，不要整体格式化

Expected: 新增文件零违规；既有文件违规数均不高于基线（在任务文档"验证口径"行记录实测对比）

**控制者预量（2026-11-30；HEAD 代码 `184eea5e1`）**——测量方法本身有两个坑，照此做：基线须经 **cmd 管道把 `git show` 的原始
字节直接喂给 clang-format 标准输入**（`cmd /c "git show ebee06715:aicode/mslang-cc/<p> | clang-format --dry-run --Werror
--assume-filename=<p>"` 后统计 `error:` 行）。**不得落盘**（本机会把输出转成 CRLF，clang-format 把每一行都计为违规），
**不得经 PowerShell 管道**（中文注释被按 CP936 解码损坏，乱码行被计为违规）——两种错法各自给出过一份"全部改善"的假结果。

- **新增文件的违规数**（须归零）：`gc_mark.c` 11、`gc_mark.h` 18、`gc_sweep.c` 7、`gc_sweep.h` 5、`gc_stats.c` 1、`weakref.c` 6、
  `weakref.h` 1、`handles.c` 2、`handles.h` 6、`test_gc_mark.c` 68、`test_gc_weakref.c` 27（`gc_stats.h`、`weakref_methods.c`
  已为 0）→ 对这 11 个文件执行 `clang-format -i`
- **既有文件的回退**（基线 → 当前）：`src/gc/gc.h` 31 → 66、`src/vm/vm.c` 2715 → 2727、`tests/unit/test_runner_selftest.c`
  0 → 10、`src/obj/slab.c` 2 → 6、`src/gc/gc_old.h` 4 → 5、`src/obj/obj.h` 21 → 22、`src/obj/shape.c` 5 → 6、
  `src/vm/dunder.c` 19 → 20、`tests/unit/test_builtins.c` 21 → 22、`tests/unit/test_gc_basic.c` 19 → 20。
  其余 26 个被触碰的既有文件无回退（`gc_young.c`、`obj_list.c`、`obj_map.c`、`test_gc_young.c`、`test_obj_list.c` 还略有改善）
- **回退行的定位**：`clang-format <file> | diff - <file>` 得到 clang-format 想改的 hunk，只应用其中落在 T027 新增/改动行上的
  那几处（`git blame -L` 的提交不在 main 上）；基线既有的违规一律不动。回退行多为尾注释对齐与折行——按 clang-format 的
  期望形态手改，不要整文件格式化
- **度量伪影（控制者裁决，2026-12-01）**：`src/vm/vm.c` 最终为 2715 → 2722（+7），**接受、不改**。7 条全部落在 T027 写下的行上，
  但成因不是注释列位：clang-format 看不穿 `OPCODE(x) {` 宏，要求整个 `OPCODE` 分发区比现状多缩进 2 格——基线在该区**每一行**
  （含无注释的语句行）本就被判违规，这正是 `vm.c` 基线两千余条的主体。该区内任何新增行都天然计入一条，与它是否符合文件局部
  风格无关（T027 新增行与 clang-format 输出 `diff -w` 无差异，诊断列全部在行尾）。把这 7 行单独缩进会在同一块内造成错位，
  不为指标而改。控制者起初误判为"尾注释对齐"并指示应用 hunk，实现者以可核实的证据顶回（诊断列位置 + 基线行逐行违规）——
  经独立核实成立。**格式门禁的最终口径**：13 个新文件零违规；既有文件中 35 个不高于基线，`vm.c` 的 +7 为上述伪影。

**Task 11-A 落地（2026-12-01）**：`18022b697`（fuzz 失败按配置留档输出）+ `96b4428f8`（格式门禁）。本机 clang 门禁**通过**——Clang 18.1.8
（GNU 风格命令行 + MSVC ABI），`-Wall -Wextra -Werror -Wshadow` 下全新构建零告警，201/201；无需修复任何 T027 代码的告警。
恢复 MSVC 后 `--fresh` + `--clean-first`，三配置各 201；Python 两套单测 51 个 OK。格式门禁最终口径见上文（13 个新文件零违规；
34 个既有文件 ≤ 基线；`vm.c` +7 为度量伪影）。**Step 11.2（fuzz ≥1000）未完成**：后台运行至第 384 个种子（6 批，0 failed，
约 19 分钟）时用户要求结束子代理；用户裁决跳过——不补跑，任务文档如实记为"未完成（已跑 384 个种子 × 5 配置，0 失败；
另 Task 10 验证期 340 个种子 × 5 配置，0 失败；均为 Debug MSVC 构建）"。Step 11-A 的最终报告未产出，证据取自控制者的独立复量
与实现者的中途状态。

- [x] **Step 11.5: 文档与任务状态**

**状态口径（控制者裁定，依 README 状态图例）**：`✅` 的定义是"DOD 全部满足、ctest 全绿、已提交"，而 DoD 第 6 项（fuzz ≥1000
ASan）与第 7 项（CI 夜跑）在交付时无法勾选——README 与任务文档的状态**须标 `🚧`**（进行中：已开工未达 DoD），并在任务文档
写明差的是哪两项、由什么渠道补证。不得标 `✅`。

- `docs/tasks/T027-concurrent-mark.md`：状态改 `进行中（2026-12-01）`——实现已合入，DoD 第 6、7 项待 CI/夜跑验证（见"验证口径"）；
  设计文档行追加
  `；实现 spec（含实现期裁决）：docs/superpowers/specs/2026-11-26-t027-concurrent-mark-design.md`；标题下追加
  "实现期关键裁决" 段（疏散式 full 退役、弱表 = WEAKREF arena 走查、整栈精确扫描、全宿主无条件插入+删除屏障、
  `MS_FORCE_GC`/`MS_GC_FULL_FLOOR`/`.env` 侧文件）。**实现期新增的裁决须一并写入**（均记在本计划各任务的落地记录里）：
  `heapGoal` 初值 = `MS_GC_FULL_FLOOR`（用户裁决；同时堵上 T026"只分配大对象、从不 minor 的程序永驻 SIZE_MAX"的漏洞）、
  free-list 整段授予与尾块封口、屏障槽位契约（暗槽恒 nil）、清扫窗口内"尚待清扫的快照尾块"不入 `partialBlocks` 的守卫；
  §4 DoD 七项逐条勾选并附证据（用例名 / 实测数字）：
  1. major 状态机单测 → `tricolorInvariant`/`validateMarksMidCycle`/`automaticMajorViaSafepoint`/`concurrentCycleKeepsGraph`/
     `lazySweepWithConcurrentAllocation`（并发清扫期间分配的确定性交错 + 堆结构审计）
  2. 写屏障无丢失引用 → `deletionBarrierKeepsOldValue`/`barrierSlowPathsShadeDuringMarking`（变异检查）+ fuzz 多配置一致
  3. STW 两段时长统计 → `stwDurationsReported` + `gc: major=... stw1 ... stw2 ...` 行（记录 major_cycle 实测 p50/p99）
  4. WeakRef → `test_gc_weakref` 5 用例 + `gc/weakref.ms`
  5. handle root → `handleRootSurvivesFull`/`handleUnrootReleases`
  6. fuzz ≥1000 ASan 无崩溃 → **不勾选**。交付时未完成：Step 11.2 运行至 384 个种子（0 失败）时被终止，用户裁决跳过；
     ASan 版未验证（本机不支持 sanitizer 构建）——由合并后的首次夜跑给出
  7. 24h 压力抽样 → `tools/fuzz_gc.py --hours` + `.github/workflows/mslang-cc-gc-nightly.yml`
  §4 末尾追加"验证口径"行，**如实写明哪些验证没做**：三配置各 201 全绿；本机 clang（GNU 前端 + MSVC ABI，无 sanitizer）全新构建
  201 全绿；MinSizeRel 下 `gc_basic` 用例 10 锤打 0/2000；fuzz 1000 脚本 × 5 配置的实测数字（Debug MSVC）；
  **"ASan+UBSan 全量与 ASan fuzz 在交付时未验证"**（本机不支持 sanitizer 构建，用户裁决延后——分别由合并触发的 CI `asan`
  作业与合并后的首次夜跑给出）。不得把未做的验证写成已通过。
- `docs/tasks/README.md`：总表 T027 行状态 `⬜` → `🚧`（不是 `✅`——DoD 未全部满足，见图例）。
- **语言文档同步**（T027 改变了既有文档描述的设计或语义，须与实现对齐）：`docs/language/10-builtins.md` 的 `WeakRef.get()`
  契约；`22-object-model.md` 的弱表描述（仍写旧设计"全局弱表 `对象→weak 节点链`"——实现为 WEAKREF 池走查，无反向索引）；
  `23-gc.md` 对照实现核对（major 四阶段、触发与 `heapGoal` 初值 = `MS_GC_FULL_FLOOR`、弱引用清理时机、assist 记账入口）。
  `get()` 契约措辞：(1) 返回目标对象或 nil；nil 化发生在 GC 判定目标不可达之后——young 目标在下次 minor 收尾，
  old/slab 目标在下次 major 周期标记终止（STW#2）后；(2) 可能返回强引用已全部断除但尚未被下一轮判定的对象（至多一个
  回收周期的延迟，即并发回收的浮动垃圾），但绝不会返回已被回收的对象；(3) 返回值是普通强引用：落栈/全局/容器即保活
  目标（复活）——与一切 `MsValue` 同规。
- **`docs/` 内工作流旧路径的失实引用**（Step 10.7 迁移后；实现者已排查，旧路径 `aicode/mslang-cc/.github/workflows/ci.yml` 与
  文件名 `gc-nightly.yml` 均已不存在）：`docs/tasks/T044-benchmark-release.md:33`（"修改：`.github/workflows/ci.yml`"——
  未来任务，须改指 `.github/workflows/mslang-cc-ci.yml`）；本计划 Task 10 的 Files 清单、Step 10.4 标题、Task 11 DoD 第 7 项
  （`gc-nightly.yml` → `.github/workflows/mslang-cc-gc-nightly.yml`）、Step 11.4 的"CI `format` job"注明所在文件。
  历史任务记录（`T001`、`T002` 及其计划）写的是当时的路径——不改写历史，可各加一句"（T027 起工作流迁至 monorepo 根
  `.github/workflows/mslang-cc-ci.yml`）"的注。
- 任务文档"实现期关键裁决"补一条：CI 与夜跑工作流迁至 monorepo 根（子项目目录下的工作流 GitHub Actions 不发现——
  既有 `ci.yml` 从未运行过；用户裁决）。
- 本计划文件：已完成步骤的复选框 `- [ ]` → `- [x]`（Task 1-11 的步骤，**Step 11.2 除外**——标注"未执行（用户裁决跳过）"；
  控制者在各任务关闭时只写了落地记录，复选框未勾）。

- [x] **Step 11.6: 提交**

Commit: `📝 docs(tasks): record T027 implementation, rulings and verification scope; status in progress pending CI and soak`

**Task 11 落地（2026-12-01）**。11-A 见上文；11-B `9b8e9fa9e`（11 个 Markdown）→ 文档审查 **Yes**（如实性 19 项逐条对照仓库与计划
成立，未验证项无一被写成已通过；语言文档逐句核对）。两条 Minor：`23-gc.md` 把"存活统计"写在 STW#2——实现在 finalize，且与
同文档阶段 4 自相矛盾（承袭 spec §2 表的同样错位）；heapGoal 公式的"存活"未定义（含 perm，而同行"old 活跃"不含）→ 返工
`6a8768328`（实现者辨明 `majorLiveBytes` 不含 perm 而 heapGoal 基数含 perm，两者分开表述；spec §1 追加一条勘误，不改写 §2
原文）→ 聚焦复审 **Yes**，新提一条 Minor：勘误里"`gcStw2Locked` 只计 majorCount 与停顿采样"漏了排空残余灰经 `gcAssistLocked`
的 assist 记账——控制者对照 `gc_mark.c:346`（注释自述"计入 assist 统计"）核实后自改一行；顺带澄清 `23-gc.md` gcStats 行的
"存活字节"不含 perm。

**最终整体代码审查**（`ebee06715..9b8e9fa9e` 排除 `docs/**`：71 文件、+4590 −547）：**Yes**。12 项横切关注点全部核销——屏障覆盖
经全库 grep 逐条审计原始槽位写（剩余写点均为构造期直填、nil 初始化或 root 面 C 结构）；安全点与锁（锁区间无分配、无用户代码）、
诞生色三入口、WeakRef 清理位置、整段授予与封口守卫、handle roots、错误路径、原子序、`.env`/`.gcstats` 跑器两端语义（各有
镜像单测）、`src/plat` 与 `src/obj` 完整差异、跨任务接口漂移；spec §1–§12 无 MISSING / PARTIAL。**如实注明**：编排者因嵌套
子代理深度上限无法派发，三个角色由其亲自按同等范围执行——单代理自审，而非三路独立。两条 Minor：assist 统计口径瑕疵（T027
引入，`gc_mark.c:318-329`；正确性无虞——记入任务文档"遗留与须知"(f)，留待后续；不在合并前动代码：修它需要 TDD 与完整
重验证，而用户已选最短路径）；统计样本环满后 memmove（已文档化，无需行动）。

**合并前的控制者复核**：最终 HEAD 上 `ninja: no work to do`；三配置 ctest 各 `100% tests passed, 0 tests failed out of 201`
（14.6 s / 14.5 s / 19.1 s）；Python 单测 51 OK；无残留 `ms.exe`。分支级卫生：提交信息 `<gitmoji> <type>(<scope>): <message>`
全部合规、emoji 字节正确（文档提交经 PowerShell `-m` 的 47 条 `📝` 亦然）；83 个文件全部在 `aicode/mslang-cc/` 与根 `.github/`
之内，无二进制、无构建产物、`.gitignore` 未动；`main` 与 `origin/main` 均在 `ebee06715`（merge-base）——可快进。

**合并后（2026-12-01）**：快进合并至 `main`（`42f7a1500`，76 提交），合并结果上增量构建零告警、三配置各 201、Python 51 OK；
分支与 worktree 已删除。用户裁决：README 与任务文档状态改 `✅`——上文"须标 `🚧`"的控制者裁定由此覆盖；DoD 第 6、7 项仍待
CI/夜跑补证，任务文档 §4 与"验证口径"如实保留。

---

## Self-Review 记录

- **Spec 覆盖**：§2 状态机 → Task 4（同步）/Task 5（线程、握手、放弃重试、finalize）；§3 互斥模型 → Task 5（每步持锁、
  YIELD 锁、minor 锁、slab 锁）+ Task 2（结构性变更锁区间）；§4 屏障与挂点清单 → Task 2（迁移）/Task 4（慢路径置色）；
  §5 分配色 → Task 4（old/perm）/Task 5（SWEEPING 期白、slab epoch）；§6 触发/pacer/assist → Task 4（guard/安全点/
  同步完成）/Task 5（配额 assist）；§7 sweep 与 free-list → Task 3/4/5；§8 WeakRef → Task 7；§9 handle → Task 8；
  §10 统计 → Task 1（环）/Task 4（输出行）；§11 强制 full 与开关 → Task 4（`MS_FORCE_GC`）/Task 6（`.env`）；
  §12 测试 → Task 4/5/7/8（单测）、Task 7/9（fixtures）、Task 10（fuzz + CI 夜跑）、Task 11（ASan、T026 迁移在 Task 4）。
  无缺口。
- **占位符扫描**：无 TBD/TODO；每个改动步骤均给出代码或精确的"位置 → 改动"表。
- **类型一致性**：`gcWriteBarrierLock/Unlock(vm)` 为无状态配对（对稳定谓词 `conc != NULL` 求值），全计划一致；`gcMajorFinishMark`
  （标记终止）/`gcMajorFinish`（标记 + 清扫 + finalize）与 `gc_sweep.h`/`gc_mark.h` 声明一致；`msSlabSweepArena(heap, pool, arena)`、
  `gcFreeListTake(heap, size16)`、`gcOldActive(heap)` 签名在 Task 3 定义、Task 4/5 按同签名调用；测试用例名与
  `main` 表项一一对应。
- **与 spec 的两处细化**（已回写 spec）：heapGoal 每轮取 `MS_GC_FULL_FLOOR` 下限（防零目标抖动）；屏障锁 API 返回是否加锁。




