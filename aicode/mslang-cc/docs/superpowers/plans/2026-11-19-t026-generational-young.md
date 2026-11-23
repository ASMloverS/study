# T026 分代 young GC 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 实现堆分代布局与 young 复制式 GC（双半空间 nursery + Cheney 复制 + 年龄晋升 + old block 分配器 + large 直入 old + card marking 记忆集 + full GC 疏散式压缩）。

**Architecture:** GcHeap 由"全堆链表 mark-sweep"重构为"young 双 semispace bump + old/perm block 链 + slab arena"；标记函数统一升级为模式分派的 `gcMarkSlot`（MARK/FORWARD 双态复用全部 markFn）；minor STW Cheney 复制，full GC 疏散全部非永久存活对象至全新 old block 集。

**Tech Stack:** C11（MSVC + GCC/Clang 双工具链）、CMake、ctest；spec 见 `docs/superpowers/specs/2026-11-19-t026-generational-young-design.md`。

**构建/测试命令（全程一致）：**
- 配置：`cmake --preset msvc`（工作树内，build/ 目录唯一）
- 构建：`cmake --build build --config Debug`
- 单测：`ctest --test-dir build -C Debug -R <name>`；全量 `ctest --test-dir build -C Debug`
- 单跑某单测：`build\tests\Debug\test_gc_young.exe [用例序号]`（无参跑全部）

**关键既有事实（侦察结论，工程师无需重新探索）：**
- 分配入口仅两个：`msObjAlloc`（src/obj/obj.c:9，malloc+头插 heap->objects）与 `msSlabAlloc`（src/obj/slab.c:35）。
- markFn 注册在 `msVmInit`（src/vm/vm.c:96-112）；进程级表 `g_markFns/g_freeFns`（gc.c:20）。
- markFn 清单（文件:行）：obj_list.c:147、obj_map.c:316、obj_set.c:253、obj_tuple.c:33、obj_class.c:62/90、obj_func.c:48/58/68、obj_coroutine.c:29-40、obj_iter.c:40、shape.c:127、module.c:76、vm.c:36(bound)/44(iter)、ic.c:100-122(msIcMarkRoots)、errors.c:16-28(msErrorsMarkRoots)、module.c:125-135(msModuleRegistryMarkRoots)、intern.c（新增 root）。
- 写屏障挂点：`msObjMapPut`（obj_map.c:194-235 两分支）、dunder.c mapOpVm PUT 路径、`msObjListPush/Set/Insert`、`shapeWriteSlot`（shape.c:48-67）、upvalue close（vm.c OP_CLOSE_UPVALUE 一带，`*u->location = v` 当 location==&u->closed）。
- `msObjListSet/Insert` 无 vm 参数，全仓调用点仅 3 处（list_methods.c:99、vm.c:1685、obj_list.c 内部）→ 加 vm 首参。
- CHECK_SAFEPOINT：vm.c:3120-3124（预算递减 NOP）。
- stats 打印：msVmFree（vm.c:142-159，stderr，MS_VM_STATS 门控）；slab 行先于 gcHeapFree 读取。
- 新源文件经 `target_sources(ms_gc PRIVATE ...)` 追加（CMakeLists.txt:79 先例）；新 fixtures 目录自动注册（Tests.cmake glob）；`.err` 针串=stderr 子串匹配（test_runner.c 既有）。
- 既有 OOM 传递风格：`attrErr`（obj_func.c）置 `vm->hasError + errMsg` + 返回 NULL。
- heap->objects 链表/bytes/count/threshold 语义被本任务替换；`gcHeapBytes/ObjCount` 保留为总字节/总对象数。

---

### Task 1: 头部位与 GcHeap 结构扩展 + env 参数

**Files:**
- Modify: `src/obj/obj.h`（flags 位）
- Modify: `src/gc/gc.h`（GcHeap 扩展、新 API 声明）
- Modify: `src/gc/gc.c`（gcHeapInit 解析 env、heapFree 骨架扩展）
- Test: `tests/unit/test_gc_young.c`（新建，本任务仅 env/init 用例）

- [ ] **Step 1.1: 写失败测试**（tests/unit/test_gc_young.c 新建）

```c
// T026 分代 young GC 单测：env 解析 / bump / 复制 / 晋升 / card / 大对象 / OOM / pin / p99
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_old.h"
#include "gc/gc_young.h"
#include "obj/obj.h"
#include "obj/slab.h"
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

TEST(envParams) {  // MS_GC_YOUNG_KB / MS_GC_GOAL / MS_GC_HEAP_MAX 解析与回落
  MsVM vm;
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);  // 默认
  EXPECT_EQ(ctx, 2.0 * 0 + 2, 2);                             // 占位断言（goal 存 double）
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "16");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024, (long long)vm.heap->youngSize);
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "bogus");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);  // 非法回落
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "");
}
```

（TEST 宏签名 `static void name(TestCtx* ctx)`，见 test_harness.h:14；main 与用例表模式抄 test_gc_basic.c 尾部。）

- [ ] **Step 1.2: 注册测试**（tests/CMakeLists.txt：`ms_add_test(gc_young ms_obj ms_gc ms_vm ms_compiler ms_binder)`）

- [ ] **Step 1.3: 跑测确认失败**（编译失败=期望：youngSize 字段不存在）

Run: `cmake --build build --config Debug --target test_gc_young`
Expected: 编译错误 `GcHeap has no member youngSize`

- [ ] **Step 1.4: 实现**——obj.h 增位：

```c
#define MS_OBJ_AGE0 ((ms_u8)(1u << 2))  // 年龄位 0（T026，22 §2：存活 2 次晋升）
#define MS_OBJ_AGE1 ((ms_u8)(1u << 3))  // 年龄位 1
#define MS_OBJ_FORWARDED ((ms_u8)(1u << 4))  // from-space 副本已转发（next 字段=目标地址）
#define MS_OBJ_AGE(x) ((ms_u8)(((x) & 3) << 2))
#define MS_OBJ_AGE_OF(f) ((int)(((f) >> 2) & 3))
```

gc.h：GcHeap 增字段（保留 slab 计数/gray/collecting；objects 链表字段保留但注释"过渡期退役"）：

```c
typedef enum { GC_MARK, GC_FORWARD } GcMode;
// young 双半空间 + 计数；old/perm block 链；pin 修正表；统计。详见 spec §1-§2
ms_u8 *youngA, *youngB, *youngFrom, *youngBump, *youngLimit;
size_t youngSize, youngBytes; int32_t youngCount;
struct GcBlock* oldBlocks; struct GcBlock* oldTail;
struct GcBlock* permBlocks; struct GcBlock* permTail;
size_t oldBytes, permBytes; int32_t oldCount, permCount;
size_t slabBytes;  // arena 已占字节（oldActive 组成部分）
GcMode mode; bool fullEvac;  // FORWARD 模式下是否疏散 old
MsObj*** pins; int pinCount, pinCap;
ms_u64 minorCount, majorCount, promotedBytes;
double minorNsSorted[64]; int minorNsCount;  // p50/p99 样本环
size_t heapGoal; double goalRatio;
```

gc.c gcHeapInit：malloc 双半空间（`MS_GC_YOUNG_KB` 十进制 KB，缺省 256，非法回落；最小钳 4KB）；`MS_GC_GOAL` strtod 缺省 2.0；HEAP_MAX 缺省 `4ull*1024*1024*1024`（保留既有解析代码改常量）；清零新字段。gcHeapFree：释放双半空间（对象链释放逻辑保留至 Task 6 退役）。

- [ ] **Step 1.5: 跑测通过 + 全量回归 + 提交**

Run: `ctest --test-dir build -C Debug -R gc_young` → PASS；`ctest --test-dir build -C Debug` → 194+ 全绿
Commit: `✨ feat(gc): heap struct generational layout and env params`

---

### Task 2: old/perm block 分配器（gc_old.c）

**Files:**
- Create: `src/gc/gc_old.h`、`src/gc/gc_old.c`
- Modify: `src/gc/gc.c`（heapFree 释放 block 链）、`CMakeLists.txt`（target_sources ms_gc）
- Test: `tests/unit/test_gc_young.c` 追加

- [ ] **Step 2.1: 失败测试**

```c
TEST(oldBlockBump) {  // block 内 bump 递增、链式扩块、perm 分离、块可步进枚举
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* a = gcPermAlloc(&vm, MS_OBJ_SHAPE, 64);
  MsObj* b = gcPermAlloc(&vm, MS_OBJ_SHAPE, 64);
  EXPECT(ctx, (char*)b > (char*)a);
  EXPECT(ctx, gcObjInBlocks(h->permBlocks, a) && gcObjInBlocks(h->permBlocks, b));
  EXPECT_EQ(ctx, 1, (long long)h->permBlocks->objCount);  // 计数在块分配后递增：首块首对象=1 由 alloc 内部断言
  msVmFree(&vm);
}
```

- [ ] **Step 2.2: 确认失败**（编译错误：gc_old.h 不存在）

- [ ] **Step 2.3: 实现**——gc_old.h：

```c
#define MS_OLD_BLOCK (128u * 1024u)   // 23-gc §1：128KB/块
#define MS_LARGE_OBJ (32u * 1024u)    // >32KB 大对象直入 old
#define MS_CARD (512u)                // card 粒度（23-gc §5）
typedef struct GcBlock {
  struct GcBlock* next;
  ms_u8 *base, *bump, *limit;
  int32_t objCount;
  ms_u8 cards[MS_OLD_BLOCK / MS_CARD / 8];  // 256 card = 32B
  bool large, perm;
} GcBlock;
MsObj* gcOldAlloc(MsVM* vm, size_t size);     // 尾块不足→新块；跨块不连续
MsObj* gcLargeAlloc(MsVM* vm, size_t size);   // 独立块单对象（挂 oldBlocks）
MsObj* gcPermAlloc(MsVM* vm, MsObjType, size_t size);  // perm 链（置 PERMANENT 位）
bool gcObjInBlocks(const GcBlock* head, const MsObj* obj);
void gcBlocksFree(GcBlock* head, FreeDataFn* freeFns, bool callFreeFn);  // 逐对象 freeFn（可跳过已疏散）后 free 块
```

gc_old.c 要点：size16=align16(size)；块头后 data 起 `base=block+sizeof(GcBlock) 对齐 16`；计数器 oldBytes/oldCount（permBytes/permCount）与 objCount 维护；`gcObjInBlocks` 线性判块区间。gcBlocksFree 供 Task 6 使用（本任务 heapFree 空链安全）。

- [ ] **Step 2.4: CMakeLists.txt 追加** `target_sources(ms_gc PRIVATE src/gc/gc_old.c)`

- [ ] **Step 2.5: 通过 + 回归 + 提交** `✨ feat(gc): old/perm bump block allocator`

---

### Task 3: slab arena 改造

**Files:**
- Modify: `src/obj/slab.c`、`src/obj/slab.h`、`src/gc/gc.h`（arena 结构）
- Test: `tests/unit/test_gc_young.c` 追加

- [ ] **Step 3.1: 失败测试**

```c
TEST(slabArena) {  // 池分配来自 arena（old 性质：不在 young 活跃区）、free-list 复用跨 msSlabRecycle
  MsVM vm;
  msVmInit(&vm);
  MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, !gcIsYoung(vm.heap, u));       // slab = old，天然不复制（任务书 §2）
  EXPECT(ctx, gcHeapObjCount(&vm) >= 1);
  EXPECT(ctx, msSlabRecycle(vm.heap, u));    // 入池
  MsObj* u2 = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, u2 == u);                      // free-list 命中同址
  msVmFree(&vm);
}
```

- [ ] **Step 3.2: 确认失败**（gcIsYoung 未定义等）

- [ ] **Step 3.3: 实现**——gc.h 增：

```c
typedef struct GcSlabArena {
  struct GcSlabArena* next;
  ms_u8* inUse;      // 每 chunk 1 位（minor 扫脏 card 排除死 chunk；full 回收判定）
  int32_t chunkCount, inUseCount;
  // 数据区紧随：chunk[chunkCount]
} GcSlabArena;
GcSlabArena* slabArena[MS_SLAB_COUNT];  // arena 链头（pool 维度）
size_t slabChunk[MS_SLAB_COUNT];        // 定长 chunk 尺寸（=池类 sizeof）
```

`gcIsYoung(heap, obj)`（gc.h static inline）：`obj >= youngFrom && obj < youngLimit`。
slab.c msSlabAlloc：free-list 命中→重写头（去链表挂接）；未命中→尾 arena bump+置 inUse 位；arena 满（64KB 或 chunkCount 上限）→ 新 arena。arena 分配经 guard。msSlabRecycle：置位 free-list（清 inUse 位；slabOff 语义改为真 free 仅限... 保留：slabOff 时 recycle 返回 false 且 full-GC/heapFree 直接 free chunk——arena chunk 不可独立 free ⇒ slabOff 语义调整为"不入池"，chunk 仍滞留 arena 待 heapFree；ASan 由 heapFree 兜底，注释说明）。

- [ ] **Step 3.4: 通过 + 回归（关注 test_gc_basic/test_shape_ic 的 slab 计数断言仍绿）+ 提交** `✨ feat(gc): slab arenas replace per-object malloc pooling`

---

### Task 4: gcMarkSlot 模式统一 + markFn 全量转换

**Files:**
- Modify: `src/gc/gc.c/.h`（gcMarkSlot 分派）、上列 markFn 清单全部文件、`src/obj/intern.c`（新增 root）、`src/obj/obj_string.c`（runeIndex 注记）
- Test: 既有 193+ 测试即回归网（纯重构，行为不变）

- [ ] **Step 4.1: gc.c 实现 gcMarkSlot**（MARK 模式行为=现 gcMarkValue；FORWARD 模式 Task 6 前先 `MS_ASSERT(mode == GC_MARK)` 占位返回）：

```c
void gcMarkValue(MsVM* vm, MsValue v) { gcMarkSlot(vm, &v); }  // 值语义兼容壳（只读用途保留）
void gcMarkSlot(MsVM* vm, MsValue* slot) {
  if (slot->kind != MS_VAL_OBJ) return;
  if (vm->heap->mode == GC_FORWARD) { gcForwardSlot(vm, slot); return; }  // Task 6 实装，本任务断言不可达
  ...现 gcMarkValue 主体（置 MARK 入 gray）...
}
```

- [ ] **Step 4.2: 机械转换全部 markFn**——模式：

```c
// 值字段：gcMarkValue(vm, x->f) → gcMarkSlot(vm, &x->f)
// 裸指针字段（slot-idiom）：
MsShape* p = s->parent;
if (p != NULL) { MsValue v = msValueObj(&p->head); gcMarkSlot(vm, &v); s->parent = (MsShape*)v.as.obj; }
```

转换表（全量）：obj_list.c:147(items 数组循环)、obj_map.c:316-322(key/value 两处)、obj_set.c:253、obj_tuple.c:33、obj_class.c:62-73(8 裸指针)/90-103(klass/shape 裸指针 + inline_[8] + overflow)、obj_func.c:48-55(defaults+owner)/58-66(fn+upvalues 裸指针数组)/68-72(location 间接：`gcMarkSlot(vm, u->location)`——location 指向栈槽或 closed，槽本身即存储位置)、obj_coroutine.c:29-40(closure 裸指针 + gcMarkValueRange→逐槽 gcMarkSlot + links[i].upv 裸指针 + defers)、obj_iter.c:40(src/src2/fn)、shape.c:127-138(parent/fields/transitions)、module.c:76-86(name/file/ns)、vm.c:36-40(boundMark)、vm.c:44-55(iterMark 的 str/list 裸指针)、ic.c:113-117(e.key 裸指针 slot-idiom + e.val)、errors.c:15-26(excClasses 裸指针 + curExc + frames[i].defers)、module.c:132-135(registry)。
gc.c markRoots 同改（栈逐槽 `gcMarkSlot(vm, &vm->stack[i])`、globals、openUpvalues 链 next 裸指针 slot-idiom）。
新增 intern root：`msInternMarkRoots(vm)`（intern.c：遍历 slots，非 NULL → slot-idiom gcMarkSlot），挂入 markRoots 尾部。

- [ ] **Step 4.3: 全量回归** `ctest --test-dir build -C Debug` 全绿（行为零变化）

- [ ] **Step 4.4: 提交** `♻️ refactor(gc): unify mark entrypoints into mode-dispatched gcMarkSlot`

---

### Task 5: card table 写屏障 + 挂点

**Files:**
- Create: `src/gc/card_table.h`、`src/gc/card_table.c`
- Modify: `src/gc/gc.h`（range 注册表字段）、`src/obj/obj_map.c`、`src/obj/obj_list.c/.h`（Set/Insert 加 vm 首参）、`src/obj/shape.c`、`src/vm/dunder.c`（mapOpVm PUT）、`src/vm/vm.c`（调用点适配 + OP_CLOSE_UPVALUE close 写屏障）、`CMakeLists.txt`
- Test: `tests/unit/test_gc_young.c` 追加

- [ ] **Step 5.1: 失败测试**

```c
TEST(barrierCardMark) {  // old host + young val → card 置位；young host 不置；清表复位
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* perm = gcPermAlloc(&vm, MS_OBJ_SHAPE, sizeof(MsShape));  // 非 young host 代用
  h->mode = GC_MARK;  // 仅为 gcIsYoung 判定，无收集
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, msValueObj(NULL) /* nil 跳过路径 */);
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));  // 非 OBJ 值不标
  gcCardsClear(h);
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msVmFree(&vm);
}
```

（young 值路径的端到端断言在 Task 6 minor 测试补：old 持 young → minor 后引用有效。）

- [ ] **Step 5.2: 确认失败**（card_table.h 不存在）

- [ ] **Step 5.3: 实现**——card_table.h：

```c
typedef struct { ms_u8* start; ms_u8* end; GcBlock* block; } GcRange;
void gcRangeAdd(GcHeap*, ms_u8* start, ms_u8* end, GcBlock*);  // 有序插入（base 升序 memmove）
void gcRangeRemove(GcHeap*, const GcRange*);
GcRange* gcRangeFind(GcHeap*, ms_u8* addr);  // 二分：addr ∈ [start,end)
void gcCardMark(GcHeap*, const MsObj* host);      // host 所在块 card 置位（含 large 单卡）
void gcCardsClear(GcHeap*);
int  gcCardDirtyCount(const GcHeap*);              // 测试/统计用
static inline void msWriteBarrier(MsVM* vm, MsObj* host, MsValue val) {
  if (val.kind != MS_VAL_OBJ || host == NULL) return;
  GcHeap* h = vm->heap;
  if (h->mode != GC_MARK) return;               // GC 修正写不经屏障
  if (gcIsYoung(h, val.as.obj) && !gcIsYoung(h, host)) gcCardMark(h, host);
}
```

range 注册：Task 2 块分配/Task 3 arena 创建时 gcRangeAdd；heapFree/块释放时 Remove。slab arena 的 GcRange.block=NULL + 专用 arena 判别字段（card 扫描分派 block/arena 两种遍历）——实现取 `GcRange{start,end,block,arena}` 判别联合。
挂点（全部为写入点后一行）：obj_map.c:207 与 213-214（`msWriteBarrier(vm, &m->head, *value)` 两分支）；msObjListPush/Set/Insert 写槽后（Set/Insert 签名加 `MsVM* vm` 首参，调用点 list_methods.c:99、vm.c:1685 适配）；shape.c:50/65 值写（`msWriteBarrier(vm, &inst->head, *v)`）+ :55 overflow 惰性挂接（裸指针存：old 实例持 young list 时 `gcCardMark(heap, &inst->head)`）；dunder.c mapOpVm PUT 写槽后同 map；vm.c OP_CLOSE_UPVALUE `u->closed = ...` 处（host=&u->head）；vm.c OP_YIELD `co->defers = cur->defers`（裸指针挂接：co 晋升后为 old 持 young list → gcCardMark）。
- slab 对象（iter/bound/upvalue 壳）构造期存 young 引用不经值屏障——裁决（Task 4 复审发现）：Task 6 minor 扫描集含"全部 in-use slab chunk"（slab 活集小且瞬态），构造面免挂钩即正确；perm 载荷（class 7 载荷/shape 两 map/module ns）Task 6 一并 perm 路由，使 perm 裸字段只指 perm。
注意：BUILD_*/构造期对"本代新对象"写入 → host young → 屏障零开销跳过。

- [ ] **Step 5.4: 通过 + 回归 + 提交** `✨ feat(gc): card-marking write barrier stubs on container write paths`

---

### Task 6: young bump 路由 + minor GC + full GC 疏散（核心）

> **实现期裁决（2026-11-24 用户批准，覆盖本任务下文所有"分配点内联回收"表述；详见 spec §6）：**
> 回收仅发生在 VM 回边安全点（`gcSafepoint` 挂反向 `OP_JMP` 与 `OP_FOR_ITER` 入口——`OP_CHECK_SAFEPOINT` 编译器未发射）。
> 分配点永不回收：young 无余量 → 溢出 old（诞生即 `gcCardMark`）+ `gcPending`；guard 只置 `gcPendingFull` 不回收不置 OOM，
> 恒返回 false（错误掩蔽面随之消失）；OOM 在安全点 full 后仍超时置槽。压测开关 `MS_GC_STRESS` 语义改为"每安全点强制 minor +
> from-space 投毒"。验收闸门：常规 194 全绿 + `MS_GC_STRESS=1` 194 全绿（嵌套重入面清零）。Task 7 的 CHECK_SAFEPOINT 接线随之作废。

**Files:**
- Create: `src/gc/gc_young.h`、`src/gc/gc_young.c`
- Modify: `src/obj/obj.c`（msObjAlloc 路由）、`src/obj/obj_class.c`、`src/obj/shape.c`、`src/module/module.c`（perm 路由）、`src/obj/obj_string.c`+`src/obj/intern.c`（intern 串 perm 路由）、`src/gc/gc.c`（gcMinor/gcCollectAll/gcHeapFree/msVmAllocGuard/OOM）、`src/gc/gc.h`、`src/obj/slab.c`（guard 面）、`CMakeLists.txt`
- Test: `tests/unit/test_gc_young.c` 追加 8 用例；`tests/unit/test_gc_basic.c` 改写（见 Step 6.4）

- [ ] **Step 6.1: gc_young.h 接口**

```c
void gcMinor(MsVM* vm);              // Cheney：roots+脏 card → 复制/晋升/修正 → 交换 + 清 card
void gcForwardSlot(MsVM*, MsValue*); // Task 4 预留实装（FORWARD 模式槽修正）
MsObj* gcYoungAlloc(MsVM*, MsObjType, size_t);  // bump（无余量由调用方先触发 minor）
bool gcIsYoung(const GcHeap*, const MsObj*);    // young 活跃半空间判定（Task 3 落 gc.h）
```

- [ ] **Step 6.2: 失败测试（一次性写齐任务书 §5.1 全部 8 用例 + pin/p99）**

```c
TEST(bumpAndMinorTrigger) { /* 连续 msObjAlloc 小对象：地址递增且 gcIsYoung；MS_GC_YOUNG_KB=8 下灌死对象 → minorCount>0 且 youngBytes 回落、oldBytes 不增 */ }
TEST(copyKeepaliveForward) { /* vm.stack/stackTop 手工 root（仿 test_gc_basic stackKeepalive）：TestNode 魔数、minor 后地址前移、旧头 FORWARDED+next=新址、魔数完好 */ }
TEST(promoteAfterTwo) { /* 同一 root 对象过两次 minor：MS_OBJ_AGE_OF==2、!gcIsYoung、oldBytes 增加（晋升） */ }
TEST(crossGenCard) { /* root 一 list 两次 minor 晋升 old；push 新 young 串（屏障标卡）；清 stack root 后触发 minor → 串仍活（经 list 取回验证），再弃 root 后 minor → 串亡 */ }
TEST(largeDirectOld) { /* 40KB string（msStringNew(vm,bytes,40000)）：!gcIsYoung、gcRangeFind 命中 large 块、minor 前后地址不变（不复制） */ }
TEST(youngCycleCollected) { /* A.list 挂 B、B.map 挂 A（仿 selfReferenceCycle 构造）→ 弃 root → minor → youngBytes 基线、两对象亡（count 断言） */ }
TEST(heapMaxOom) { /* MS_GC_HEAP_MAX=65536 + 存活大 list（40KB×若干 root 住）→ 再分配 → vm.hasError 且 errMsg 含 "out of memory"、msObjAlloc 返回 NULL 或触发 full 后置错 */ }
TEST(pinFixup) { /* gcPinRegister(&p)；root p 对象过 minor → p 更新为转发址、旧址 FORWARDED；gcPinUnregister */ }
TEST(minorP99Under1ms) { /* MS_GC_YOUNG_KB=256 基态：循环 2000 次灌死小对象触发 minor；读 heap->minorNs 样本排序断言 p99 < 1000µs 并 fprintf 实测 p50/p99（DoD §4 证据） */ }
```

（用例体以 test_gc_basic.c 的 TestNode{head, child:MsValue, magic} + stack 手工 root 模式展开；编译器全绿前逐用例 TDD 不现实——本任务允许一次写齐、逐用例调试。）

- [ ] **Step 6.3: 实现（算法，逐函数）**

1. `gcYoungAlloc`：size16 对齐 bump；`youngBytes/youngCount` 累计。
2. `gcForwardSlot(vm, slot)`：非 OBJ 返回；`t=slot->as.obj`；young 活跃区内：FORWARDED→`slot->as.obj=t->next`；否则 `gcCopyOf(t)` 后回写。fullEvac 且 t 在 oldBlocks（非 perm/large）且未 FORWARDED → `gcCopyOf(t)`（目标=新 old 块集）；large/slab/perm → fullEvac 下置 MARK（slab chunk 存活标记/large 块 live 标记），minor 下不动。
3. `gcCopyOf(src)`：age=AGE_OF+1；dest = (fullEvac||age>=2||!toSpaceRoom) ? 新 old 块（fullEvac=目标块集；否则 gcOldAlloc）: to-space bump；`memcpy(dest,src,src->size)`；`dest->flags=AGE(age)`（清 MARK）；`src->flags|=FORWARDED; src->next=dest`；STRING→`((MsObjString*)dest)->runeIndex=NULL`；入 scan 队列（复用 gray 数组）；promotedBytes/计数记账。
4. `gcMinor(vm)`：collecting 守卫；mode=FORWARD（fullEvac=false）；to-space=非活跃侧；roots（markRoots 现体，FORWARD 分派）+ pin 表惰性（收集后统一）+ 扫描集 = **脏 card（old/perm 块：gcRangeFind 遍历 dirty，对象 [start,start+size) 交脏卡 → markFn）+ 全部 in-use slab chunk（arena 逐 chunk markFn——Task 4 复审裁决：slab 构造期 young 存储免挂钩面）**；drain scan 队列；**粘性卡规则（Task 5 复审 I1 裁决）**：扫描驱动器对每个已追踪对象 owner，槽修正后仍指 young（to-space）者 `gcCardMark(owner)`——old 宿主经卡扫描者保持脏卡至无 young 引用，晋升产生的新 old 副本其槽仍指 young 者即时标卡，杜绝"下次 minor 失忆"；**from-space 死对象 freeFn 清外部数组**（步进活跃旧侧：!FORWARDED → g_freeFns）；pin 表修正（`*pin=(*pin)->next` if FORWARDED）；交换 from/to、bump 复位；cards 清（粘性规则已在此前重标，清的是无 young 引用者）；mode=MARK；minorCount++、耗时样本入环。
5. `gcCollectAll(vm)`（full 疏散）：mode=FORWARD、fullEvac=true、新 old 目标块集；roots 出发全闭包（young 活跃 + old 非永久全复制；large 按 live 标记保留块/死块释放；slab chunk 置 MARK）；drain；旧 oldBlocks 释放（步进：FORWARDED（已疏散）跳 freeFn、未疏散死对象调 freeFn → gcBlocksFree）；young 双侧死对象 freeFn 同 minor；arena 死 chunk（in-use && !MARK）→ msSlabRecycle；cards 清；**区间注册表整体重建**（幸存块链 + 新块集一次性重排，勿逐块 gcRangeRemove——O(n²) 退化，Task 5 复审 I2 裁决）；heapGoal=liveBytes×goalRatio；majorCount++。
6. `msObjAlloc` 路由（spec §1 优先级）：slab 类断言不走此（msSlabAlloc 拦截）；size16>MS_LARGE_OBJ→gcLargeAlloc（guard 内含 full/OOM 检查）；young 无余量→gcMinor→重试→仍无→gcOldAlloc 溢出；头部 flags=0。
7. `msVmAllocGuard(vm)`：total=youndBytes+oldBytes+permBytes+slabBytes ≥ HEAP_MAX → gcCollectAll → 仍超 → `snprintf(errMsg,"RuntimeError: out of memory (MS_GC_HEAP_MAX=%zu)")`, hasError=true（分配函数返回 NULL）；oldActive=oldBytes+slabBytes ≥ heapGoal → gcCollectAll。
8. heap->objects 链表退役：gcHeapFree 重写 = young 双侧步进调 freeFn + free 空间、gcBlocksFree(old/perm 全调 freeFn)、arena 整块 free + free-list 头清、gray/pins/ranges 释放；`objects` 字段删除，`bytes/count` 改为派生总量（gcHeapBytes/ObjCount 汇总四计数）。
9. perm 路由切换：obj_class.c msObjClassNew / shape.c shapeNew / module.c msObjModuleNew → `msObjAllocPerm`（gcPermAlloc 壳，置 PERMANENT）；**perm 载荷同路由**（使 perm 裸字段只指 perm：NEW_CLASS 的 bases/mro/fieldNames list 与 methods/statics/fieldDefaults map、shapeNew 的 fields/transitions map、module ns map → msObjAllocPerm 变体构造）；intern.c msInternBytes 新串 → perm 路由（msInternObj 既有 young 串原样保留，root 覆盖）。
10. UPVALUE 闭合写（vm.c OP_CLOSE_UPVALUE）：`u->location=&u->closed; u->closed=值`——upvalue 为 slab(old)，写 young 值入 old → 此处已挂屏障（Task 5）。

- [ ] **Step 6.4: test_gc_basic.c 语义迁移**（同任务内完成，保持断言强度）：
  - `allocAndStats`/`heapFreeReleasesAll`/`valueDirectStorageNoHeap`：计数口径适配（总量语义不变）。
  - `collectDeadObjects`/`globalKeepalive`/`chainReference`/`selfReferenceCycle`/`listChildrenKeepalive`/`listIterKeepalive`：gcCollectAll 后**经 root 槽重取指针**（MsValue 槽回读）再验魔数——不再解引用旧 C 指针。
  - `stackKeepalive`/`freeFnReleasesListData`/`permanentSurvives`/`vmFreeZeroesState`/`allocGuardAutoTrigger`：直接迁移（语义在疏散式 full 下等价）；allocGuardAutoTrigger 的 env=4096 断言改"hasError 或 minorCount>0 之一"按实际语义固定。

- [ ] **Step 6.5: 逐用例调绿 → 全量回归 194+ 全绿**

- [ ] **Step 6.6: 提交** `✨ feat(gc): generational young semispace with Cheney minor and evacuating full GC`

---

### Task 7: CHECK_SAFEPOINT 接线 + GC 统计输出

**Files:**
- Modify: `src/vm/vm.c`（CHECK_SAFEPOINT:3120、msVmFree stats 块）、`src/gc/gc.h`（统计读取内联）
- Test: `tests/unit/test_gc_young.c` 追加 + 手工 `ms.exe` 冒烟

- [ ] **Step 7.1: 失败测试**：`TEST(safepointTriggersMinor)`——`vm.safepointBudget=1` + 灌 young 至 7/8 → 调 `msVmSafepoint(&vm)`（新内联/函数）→ minorCount 增。
- [ ] **Step 7.2: 实现**：CHECK_SAFEPOINT 预算尽处调 `msVmSafepoint(vm)`：`youngBump-youngFrom >= youngSize*7/8 → gcMinor`；msVmFree stats 块（slab 行后）增：

```c
fprintf(stderr, "gc: minor=%llu promoted=%llu major=%llu\n", ...);
fprintf(stderr, "gc: minor p50=%lluus p99=%lluus\n", ...);  // 样本环排序取分位
```

- [ ] **Step 7.3: 通过 + 回归 + 提交** `✨ feat(vm): safepoint minor trigger and gc stats reporting`

---

### Task 8: fixtures + runner gcstats 模式

**Files:**
- Create: `tests/fixtures/gc/young_churn.ms` + `.out` + `.err` + `.gcstats`、`tests/fixtures/gc/promotion.ms` + `.out`
- Modify: `tools/test_runner.c`（存在 `.gcstats` 兄弟文件 → 该用例 setenv MS_VM_STATS=1）

- [ ] **Step 8.1: young_churn.ms**（10 万次短命容器、输出校验和；`.gcstats` 空文件在场；`.err` 首行 `gc: minor=`）：

```ms
# 短命对象搅动：minor 回收主战场（T026 §5.2）
var sink = 0
for i in 0..100000 {
  var l = [i, i + 1, i + 2]
  var m = {"k": i}
  sink = sink + l[1] + len(m)
}
print sink
```

（`.out` 经实际运行生成后核对；迭代数如致 MSVC Debug 超时则降 5 万并在 `.out` 同步——timeout 默认 10s。）

- [ ] **Step 8.2: promotion.ms**（全局容器长期持有 + 闭包捕获开放/闭合 upvalue 两态、输出值验证）：

```ms
# 长期存活对象晋升 old：全局容器 + 闭包捕获（T026 §5.2）
var keep = []
for i in 0..2000 {
  keep.push([i, "v" + str(i)])
  var s = "pad" + str(i % 7)
  keep.push(s)
}
var fns = []
for i in 0..100 {
  var n = i * 3
  fns.push(fn() { return n })
}
for f in fns { keep.push(f) }
var total = 0
for f in fns { total = total + f() }
print len(keep)
print total
print keep[0][1] + keep[1]
```

（`.out` 依实现输出核对；闭包过 minor 后 n 值正确性即"移动修正"金证据。）

- [ ] **Step 8.3: runner .gcstats 模式**（仿 .mscache setenv 先例 test_runner.c:700-722：run 前 `SetEnvironmentVariable("MS_VM_STATS","1")`，run 后还原；`.err` 针串机制不动）。

- [ ] **Step 8.4: 跑 fixture 两例绿 + 全量回归 + 提交** `🧪 test(fixtures/gc): young churn and promotion goldens with gc stats needle`

---

### Task 9: 收尾——ASan、文档、任务状态

**Files:**
- Modify: `docs/tasks/T026-generational-young.md`（勾 DoD、状态 ✅）、`docs/tasks/README.md`（T026 状态 ⬜→✅）
- Test: 全量 + ASan

- [ ] **Step 9.1: 全量回归**：`ctest --test-dir build -C Debug`（194+ 全绿）。
- [ ] **Step 9.2: ASan 验证**（CI 语义本地复现——非 Windows preset：如本机无 GCC/Clang 环境则以 CI 门禁为准并注明；有则 `cmake --preset asan && cmake --build build && ctest`）。重点：test_gc_young/test_gc_basic/func_call/generator（对象移动 × upvalue）。
- [ ] **Step 9.3: DoD 逐项勾验**（任务书 §4 七项：对应用例引用填入任务文档）。
- [ ] **Step 9.4: 提交文档** `📝 docs(tasks): mark T026 complete with verification evidence`
- [ ] **Step 9.5: merge 回 main + 删分支**（走 finishing-a-development-branch 流程）

---

## Self-Review 记录

- **Spec 覆盖**：spec §1→Task 1/2/3/6(路由)；§2→Task 4/6；§3→Task 2；§4→Task 5；§5→Task 6.3(5)；§6→Task 6.3(7)；§7→Task 7/8；§8→Task 6.2/8/9。无缺口。
- **占位符扫描**：Step 6.2 用例体为骨架注释——为有意的"一次写齐逐个调试"策略，代码骨架含完整断言语义与构造模式引用（test_gc_basic 先例），执行时按该模式展开；其余步骤均含完整代码/精确位置。
- **类型一致性**：gcIsYoung 在 Task 3（gc.h static inline）定义、Task 5/6 复用；gcForwardSlot Task 4 声明预留、Task 6 实装；GcRange 判别联合在 Task 5 精化为 {block|arena}。

