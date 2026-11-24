# T026 分代 young GC 设计（spec）

- 日期: 2026-11-19
- 任务: T026（docs/tasks/T026-generational-young.md）
- 设计输入: docs/language/23-gc.md §1 §3 §5 §9、22-object-model.md §2
- 状态: 已获用户批准（full GC = 疏散式压缩方案）

## 1. 堆布局与分配路由

```
GcHeap
├─ young: 双 semispace（MS_GC_YOUNG_KB，默认 256KB/侧，env 十进制 KB）
├─ oldBlocks: 128KB bump block 链（晋升/large 目的地，非永久）
├─ permBlocks: 专用 block 链（Shape/Class/Module/intern 串，MS_OBJ_PERMANENT）
└─ slabArenas: 池 arena 链（Upvalue/Bound/Iter 壳，old 性质，不移动）
```

- `msObjAlloc(vm, type, size)` 路由规则（优先级自上而下）：
  1. slab 池类（MS_SLAB_* 五类）→ slab arena chunk（沿用 free-list 复用；arena 为定长 chunk 数组）
  2. `type ∈ {CLASS, SHAPE, MODULE}` → perm block bump + `MS_OBJ_PERMANENT`
  3. intern 串（`msInternBytes` 创建路径）→ perm block + `MS_OBJ_PERMANENT`
  4. `size > 32KB`（MS_LARGE_OBJ）→ 独立 large block（整块单对象，挂 oldBlocks）
  5. 其余 → young 当前半空间 bump（仅顶点越界检查，越界先触发 minor 再重试）
- IC 键（Shape*/Class*/interned String*）、`ConstEntry.strObj`、`fn->owner`（→Class）因此永不变址。IC 字符串键仅来自编译期常量（msInternBytes → perm 路径）；动态 `strings.intern` 的既有 young 串经 `msInternObj` 落 **perm 副本**入表（实现期裁决：统一 perm 表不变式，保护 ConstEntry.strObj 裸指针；原串弃为垃圾，值相等语义不变；msInternMarkRoots 保留为纵深防御）。
- `heap->objects` 全堆链表退役；old/perm block 按 `obj->size` 步进枚举，slab arena 按定长 chunk 枚举，young 按半空间活跃区枚举。`gcHeapBytes/gcHeapObjCount` 改计数器（youngBytes/oldBytes/permBytes/slabBytes + 对象数）。
- 对象头 flags 新位：`MS_OBJ_AGE0|MS_OBJ_AGE1`（年龄 0-3，位 2-3）、`MS_OBJ_FORWARDED`（位 4；`next` 字段复用为转发目标地址）。`size` 字段语义改为"本对象占位字节数"（含头，block 步进用）。

## 2. minor GC（Cheney 复制，STW）

- 统一追踪：GcHeap 增 `mode ∈ {GC_MARK, GC_FORWARD}`。`gcMarkSlot(vm, MsValue* slot)` 按 mode 分派：
  - MARK：现 `gcMarkValue` 行为（置 MARK 位入灰队列）。
  - FORWARD：slot 为 young 对象 → 已转发则改写槽为转发地址；未转发则复制（年龄+1；≥2 → old bump 晋升，否则 to-space bump，空间不足溢出晋升）+ 写转发指针 + 入扫描队列；old/perm/slab → 不动。
- 所有 markFn 与 root 扫描改用 `gcMarkSlot(vm, &field)`；裸指针字段用 slot-idiom（临时 MsValue 包装 → gcMarkSlot → 回写裸指针），覆盖 `co->closure`、`klass->{name,bases,mro,methods,statics,fieldNames,fieldDefaults,seed}`、`inst->{klass,shape,overflow}`、`closure->fn`、`set->map`、`iterShell->{str,list}` 等。
- roots = 栈[0,stackTop) + globals + 开放 upvalue 链 + `msIcMarkRoots` + `msErrorsMarkRoots` + `msModuleRegistryMarkRoots` + intern 表槽 + pin 注册表（"修正表"`gcPinRegister(MsObj**)/gcPinUnregister`，本任务供 native/测试使用，C API handle 归 T033）。
- 脏 card 扫描：对每个置位 card，步进其所属 block/arena 的对象，落在脏 card 区间者调 markFn（FORWARD 模式）重追踪。slab arena 死 chunk 用 per-arena in-use 位图排除（防陈旧槽复活死对象）。
- String 复制后 `runeIndex=NULL`（惰性重建，消除自引用重定位）；外部数组（list items/map slots/overflow items）不移动，槽位就地修正；tuple FAM/函数 defaults FAM 随对象 memcpy 整体复制。
- 收尾：交换半空间、active 指针对调、清全 card 位图、统计 `minorCount/minorTotalNs/promotedBytes`。

## 3. old/perm block 分配器（src/gc/gc_old.c/.h）

```c
typedef struct GcBlock {
  struct GcBlock* next;   // 链
  ms_u8* base; ms_u8* bump; ms_u8* limit;  // bump 区间
  int32_t objCount;
  ms_u8 cardBits[MS_BLOCK_CARDS / 8];      // 128KB/512B=256 card=32B
  bool large; bool perm;
} GcBlock;
```

- `gcOldAlloc(heap, size)`：尾部 block 余量不足 → 新 128KB block；`gcLargeAlloc`：整块按 size 申请挂 oldBlocks；`gcPermAlloc` 同构挂 permBlocks。
- block 遍历协议：`for (obj = base; obj < bump; obj = (char*)obj + obj->size)`。
- heapFree：young 双侧 free；old/perm block 逐对象调 freeFn（释放外部数组）后 free 块；slab arena 整块 free。

## 4. card marking 写屏障（src/gc/card_table.c/.h）

- card = 512B；全局有序区间注册表（block/arena 的 [base,limit)）+ 二分查找 `cardMark(heap, MsObj*)`。
- `msWriteBarrier(vm, MsObj* host, MsValue val)`：`val 为 young MS_VAL_OBJ && host 非 young` → 标 host 起始 card。屏障桩语义（仅标脏；并发标记消费归 T027）。
- 挂点：`msObjMapPut`（两分支）+ dunder `mapOpVm` PUT 路径、`msObjListPush/Set/Insert`、`shapeWriteSlot`（inline/overflow 写 + overflow 惰性挂接）、upvalue close（`*u->location = v` 且 location==&closed）。VM 栈/GC 内部修正写不经屏障。

## 5. full GC（疏散式压缩，gcCollectAll 改造）

1. 复制阶段（FORWARD 模式，promoteAll）：roots + 脏 card 出发，存活 young 与非永久 old 全部复制到全新 old block 集（旧对象同样置 FORWARDED 修正）；perm block、slab arena 不动。
2. 释放旧 oldBlocks/large block（freeFn 先行）、双侧 young 重置；slab arena 死 chunk 回收入池。
3. 清 card；统计 `majorCount`（`majorTotalNs` 归 Task 7 统计输出实装）；heapGoal = 存活字节 × MS_GC_GOAL。
- 语义：`runtime.gc()`（T036 前 gcCollectAll 即路径）与 OOM 兜底共用；现存 gcCollectAll 测试语义保持（对象数下降、永久存活、freeFn 释放）。

## 6. 触发与参数

- **触发（实现期裁决，2026-11-24 用户批准）：回收仅发生在 VM 回边安全点**——分配点自身永不回收。young bump 无余量 → 溢出直入 old（不移动，诞生即标卡）并置 `gcPending`；`gcSafepoint` 在反向 `OP_JMP` 与 `OP_FOR_ITER` 入口执行（处理器入口无跨操作码裸指针存活；`OP_CHECK_SAFEPOINT` 编译器未发射，故挂现成回边操作码，零编译器改动）：`gcPending` 或 young 占用 ≥ 7/8 → minor；`gcPendingFull` → full，仍超 → OOMError。
  - 裁决依据：VM/标准库 C 代码为不移动 GC 而写，C 局部变量跨分配窗口持裸指针（压测下 32/194 测试程序失败）；安全点方案把该隐患类从构造上消除（同压测降至 6，余为有限可审计的嵌套重入点）。
  - 语义代价（已接受）：纯 C 循环（内置/标准库/测试）内无回边不自动回收，young 满即溢出 old 待下轮 minor/full；HEAP_MAX 判定延至最近安全点（有界过冲）；C 层需主动回收时显式调 `gcMinor`/`gcCollectAll`（调用方自负其处为安全点）。
  - 嵌套重入（生成器恢复、`__init__` 嵌套执行、带回调的内置/方法、dunder 分派、模块导入、defer 回调）使外层 C 帧悬挂于嵌套运行之下：其跨调用存活的裸指针须经 pin 修正表或调用后自 root 槽重取（压测开关 `MS_GC_STRESS`=每安全点强制 minor + from-space 投毒，为该类隐患的验证闸门）。
- 判定口径：oldActive = oldBytes + slabBytes（可疏散部分，perm 不计）；full 触发 = oldActive ≥ heapGoal（上轮 full 存活字节 × MS_GC_GOAL，默认 2.0）或总字节（young+old+perm+slab）≥ `MS_GC_HEAP_MAX`（默认 8MB→**4GB**）；full 后总字节仍 ≥ 上限 → OOMError（安全点处置错误槽）。
- env：`MS_GC_YOUNG_KB`（256）、`MS_GC_GOAL`（2.0）、`MS_GC_HEAP_MAX`（4294967296）。
- 首轮 pacer 下限 `MS_GC_FULL_FLOOR`（16MB）：首个 full 建立存活基线前，heapGoal 以 minor 收尾存活 × MS_GC_GOAL
  与 16MB 取大初始化——full 不得推迟到 4GB 硬顶才首次发生（old 垃圾无界增长）。

## 7. 统计输出（MS_VM_STATS=1，stderr，msVmFree）

```
gc: minor=N promoted=B major=M
gc: minor p50=…us p99=…us
```

- fixture golden 用 `.err` 针串断言（先例：T025 `vm: cache hit=`）；确定性数值断言在 C 单测。

## 8. 测试计划

- `tests/unit/test_gc_young.c`（新增）：bump 递增/越界触发、复制保活+转发、两轮晋升（年龄位+old 归属）、跨代引用脏 card、40KB 大对象直入 old、闭包捕获过 minor 值正确（开放/闭合 upvalue 两态）、young 环回收、小 HEAP_MAX → full 后仍超 → OOMError、pin 修正表、minor p99 < 1ms 基准输出。
- `tests/unit/test_gc_basic.c`（改写）：GC 后解引用旧指针的用例改 pin/根槽重取；对象数断言适配分代计数。
- fixtures `tests/fixtures/gc/young_churn.ms`（10 万次短命容器 + `.err` 针串 `gc: minor=`）、`tests/fixtures/gc/promotion.ms`（全局容器长期持有，输出值验证）。
- 回归：全部 193 现存测试 + CI ASan preset 全绿。

## 9. 明确不做（边界）

- 并发标记/混合屏障激活、old free-list sweep、多 worker nursery 拆分、WeakRef/Channel/Future 特判（无结构）、`runtime.gcStats()` API、C API handle 注册表（仅 pin 占位）。

## 10. 风险

- markFn 全量改造面广（约 15 处文件）→ 以编译器类型检查 + 既有 27 个 GC 相关测试兜底。
- MSVC/CI 时序差异 → p99 断言留裕量并打印实测值。
- 现有测试语义迁移 → 逐用例改写并保持断言强度不降。
