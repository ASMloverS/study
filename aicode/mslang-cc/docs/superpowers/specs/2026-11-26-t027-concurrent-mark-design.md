# T027 并发标记 major + WeakRef 设计（spec）

- 日期: 2026-11-26
- 任务: T027（docs/tasks/T027-concurrent-mark.md）
- 设计输入: docs/language/23-gc.md §2 §4 §6-§9 §11、22-object-model.md §8 §9、25-capi.md §4
- 状态: 已获用户批准（2026-11-26）——old 区统一为并发标记-清扫，T026 疏散式 full 退役

## 1. 目标与实现期裁决

目标: old 区并发三色标记清除（STW#1 → 并发 mark → STW#2 → 并发 sweep）、混合写屏障、safepoint 握手、
mutator assist、heapGoal pacer；WeakRef；handle 注册表；slab 并入 major 清扫；gcStats 埋点。

实现期裁决（覆盖设计文档字面表述之处；理由见后续各节）:

- T026 疏散式 full GC 退役。old 区唯一回收算法 = 标记-清扫（非移动 + free-list）；
  `gcCollectAll` 保留原名，语义改为 `gcMinor` + 同步完整 major 周期（T036 `runtime.gc()` 直接复用）。
- 弱表 = 走查 WEAKREF slab arena 的在用 chunk，不另建"对象 → weak 节点链"哈希表（效果等价）。
- 栈图沿用 T026"整栈皆 MsValue"的精确扫描（无逐帧 frame map）；栈顶以上的死槽仅产生浮动垃圾。
- 卡表不兼作 old 侧标记根（23 §5）: 混合屏障全覆盖容器写路径后无此需要。
- 屏障规则为"全宿主无条件 插入 + 删除"（23 §4 字面为"old 灰则 shade(new)"，见 §5 存活论证）。
- T026 的 minor 耗时采样环存在下标缺陷（`count` 封顶 64 后 `% 64` 恒 0，满 64 次后仅 slot 0 更新，统计取自陈旧样本）：
  随统计环抽出（§10）统一改走 `gcStatSample`（实现期审查发现）。
- 存活统计与 heapGoal 重算均在 finalize（SWEEP_DONE → OFF，mutator 安全点）执行，STW#2 不做存活统计
  （`gcStw2Locked` 只计 majorCount 与停顿采样，排空残余灰计入 assist 既有记账）：`majorLiveBytes = oldBytes − oldFree + slabBytes`，heapGoal 基数另含 `permBytes`。
  §2 表 STW#2 行的"存活统计"为设计初稿的错位，以本条为准。

明确不做: 标记并行化（多 GC 线程）、old 压缩、`runtime` 模块本身与 gcStats 对外 API（T036）、
handle scope 栈（T033）、逐帧 frame map、old 区读屏障。

## 2. 周期状态机

模型（23 §10）: 1 个 mutator（主线程）+ 每个 VM 至多 1 个 GC 标记线程。

```
OFF ─安全点触发─▶ STW#1 ─▶ MARKING ─GC 线程排空置 idle─▶ 安全点 STW#2 ─▶ SWEEPING
SWEEPING ─GC 线程逐块清扫─▶ SWEEP_DONE ─mutator 下一安全点 finalize─▶ OFF
```

| 阶段 | 执行者 | 内容 | 持锁 |
|------|--------|------|------|
| STW#1 | mutator（回边安全点） | 清标记统计 → 扫 roots 置灰 → perm 块对象头走查全数置灰 → young 区走查（逐对象 markFn，仅给非 young 目标置灰）→ 置 MARKING → 唤醒 GC 线程 | 全程 |
| MARKING | GC 线程 + mutator | GC 线程 drain 灰队列；mutator 正常执行、混合屏障激活、按分配欠账 assist | 每步一批对象 |
| STW#2 | mutator（GC 线程 idle 后的首个安全点） | 重扫 roots + perm 走查 → 排空残余灰 → WeakRef 清理 → 存活统计 → 置 SWEEPING | 全程 |
| SWEEPING | GC 线程（mutator 慢路径惰性 assist） | 逐块清扫入 free-list；死 large 块摘链入待释放表；perm 清标记位；slab arena 按 epoch 回池 | 每步（一块/一个 arena） |
| SWEEP_DONE → OFF | mutator（安全点） | finalize: 释放待释放 large 块 + 压缩区间注册表 + 重算 heapGoal | 短暂 |

roots = 栈 [0, stackTop) + globals map + 开放 upvalue 链上的 upvalue 对象 + IC + 异常（excClasses/curExc/各帧
defers）+ 模块注册表 + intern 表 + handle 注册表（沿用 T026 `gcMarkRoots`，MARK 模式下即置灰）。

终止握手:

- GC 线程发现灰队列空 → 持锁置 `markIdle` → 条件变量休眠。屏障入队时若 `markIdle` 已置则复位并唤醒。
- mutator 安全点见 `MARKING` 且（`markIdle` 或 GC 线程停用）→ 执行 STW#2。
- STW#2 有界性: 重扫 roots 后若灰队列长度 > 4096 且放弃次数 < 4 → 放弃本次（保持 MARKING，唤醒 GC 线程，
  稍后重试）；连续 4 次放弃后强制排空。GC 线程停用时不放弃（必须完成）。
- GC 线程惰性创建（首次 STW#1）；创建失败或 `gcSetGcThreadEnabled(heap, false)` → 停用，
  此时 STW#1 后的首个安全点即由 mutator 经 assist 同步完成整个周期（兼作单测确定性模式）。

同步入口 `gcMajorFinish(vm)`: MARKING → 由 mutator 接管 STW#2；SWEEPING/SWEEP_DONE → 同步清扫全部 + finalize。
GC 线程的每一步全程持锁——标记步: 一批对象（至多 256 个或 16KB，单对象超限则独占一步）；
清扫步: 一个 old 块、perm 块或 slab arena。故 mutator 持锁即获得独占，无需额外握手。
`gcCollectAll` = `gcMajorFinish`（若周期进行中）→ `gcMinor` → `gcMajorStart` → `gcMajorFinish`。

## 3. 并发安全模型

`MsValue` 为 16 字节 tag + union，不可原子读取。GC 线程扫描对象期间 mutator 并发写同一槽会产生
"kind 取新、指针取旧"的撕裂值。

选定方案: **全局 GC 锁 + 整对象粒度扫描**——GC 线程每步（一批对象）持锁一次，单个对象的扫描绝不在持锁中途
释放；mutator 的屏障写与结构性变更持锁完成写入。落选候选: per-object SCANNING 标志——check-then-write 与
扫描启动存在竞态，仍需锁协议；无锁 + 三次读 kind 容忍撕裂——线程被抢占期间的 ABA 窗口（两次写夹在三次读
之间）理论可穿透。

GC 锁（`GcHeap` 持有的 `PlatMutex` + `PlatCond`）保护:

- 灰队列与 MARK 位置色（shade）。
- GC 线程的每一步扫描/清扫；mutator 的 assist。
- MARKING 期 mutator 对**可被并发扫描对象**（old/perm/slab 居留者）的一切槽写与结构性变更:
  经屏障的单槽写、list 的 realloc/memmove 挪位/翻转/归并、map 的 rehash/clear。
- minor GC 全程、STW#1/STW#2 全程。
- SWEEPING 期: slab 分配、free-list 读取/发布、块链增删。
- old 侧分配（晋升/溢出/large）与 slab 分配在基础设施存在时**整体持锁**: 计数（`oldBytes`/`oldCount`/`objCount`/
  slab 计数）只在锁内改动，与清扫器的递减互斥，免丢失更新。

GC 锁对 mutator **可重入**（持锁线程标识 + 重入深度）: minor GC 全程持锁，其晋升经 `gcOldAlloc` 再次取锁；
GC 线程从不嵌套，走同一入口。锁区间内只做内存结构变更（无分配/无安全点），`conc` 在区间内无翻转窗口。

GC 线程**永不触碰**: young 对象（标记期跳过指向 young 的槽）、开放 upvalue 的 `location` 栈槽
（仅扫已闭合的 `closed`）、任何 roots（栈/IC/注册表）。两者只由 mutator 在 STW/assist 中扫描。

构造纪律（T026 既有）: 构造期直填（BUILD_*、FAM、rest/slice/concat 拷贝、协程快照 memcpy）只落在
young 对象或**本周期诞生的黑色 old 对象**上，二者均不被并发扫描，故直填既无撕裂风险也无需屏障
（存活性见 §5）。

裸指针字段复核（不经值屏障，逐项结论）:

| 写入点 | 目标 | 结论 |
|--------|------|------|
| `fn->owner`、`inst->shape`、`inst->klass`、`klass->mro`、`i->klass` | perm | perm 走查覆盖 |
| `inst->overflow`、`co->defers`（YIELD 接管） | young 或已被根扫描置灰 | 无需 shade |
| `co->closure`、`c->fn`、`c->upvalues[]`、`st->map`、`it->list/str/src/src2/fn` | 构造期 | 见构造纪律 |
| 协程 YIELD 对 `co->stack`/`links` 的批量写（RESUME 仅读取） | 已发布对象 | MARKING 期持锁 |
| `OP_STORE_UPVAL` 写已闭合 upvalue | 已发布 slab 对象 | **新增屏障**（T026 仅覆盖闭合瞬间） |

对齐 8 字节计数器（`oldFree`、`phase`）的锁外读为良性单字竞争（x64/ARM64 对齐访问硬件原子），
仅用于触发判定，不参与正确性判定。

## 4. 混合写屏障

```c
// gc/gc.h
void msWriteBarrier(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal);  // 执行写入 *slot = newVal
void gcWriteBarrierRemove(MsVM* vm, MsValue* slot);                        // 槽脱离扫描面前调用
void gcWriteBarrierLock(MsVM* vm);   // 持 GC 锁（并发基础设施存在即加锁，阶段无关）
void gcWriteBarrierUnlock(MsVM* vm);
```

锁区间内只做内存结构变更（直写 realloc/memmove/清零/翻转/归并），置色调用在区间外经屏障进行。
加/解锁对同一稳定谓词求值（`conc != NULL`：堆生命周期内只在首次 major 置位、heapFree 清除），故无需回传加锁状态——
不存在"丢弃返回值 → 永久持锁"的误用类（实现期裁决：原设计的 `bool` 返回值在 MSVC 的 C 模式下无法做编译期强制丢弃检查）。
代价：首次 major 之后，结构性变更在阶段 OFF 时也取一次无竞争锁（GC 线程此时休眠）；Push/Set/Put 单槽写快路径不受影响。

`msWriteBarrier`（T027 混合屏障，23 §4）: 标记激活期持锁执行 `shade(*slot)` + `shade(newVal)` 后写入
（Yuasa 删除 + Dijkstra 插入，对任意宿主代别无条件）；其后沿用 T026 标卡规则（`newVal` 为 young 且宿主
非 young → 标宿主卡）。`shade(v)`: 非 OBJ 或 young → 空操作；已置 MARK → 空操作；否则置 MARK 入灰队列。
`gcWriteBarrierRemove`: 标记激活期持锁 `shade(*slot)`。阶段为 OFF 时两者退化为 T026 行为。

**屏障槽位契约**（2026-11 修订，Task 4 审计确立）: 传入屏障的槽位在调用时刻须持有 nil 或**当前有效**的对象引用——
慢路径的 `shade(*slot)` 会解引用旧值。界内/链上的槽由扫描保活、不可能过期；须置 nil 的是三类"屏障会读、扫描器永不看"的
暗槽: 容器扩容的新槽位与删除/清空后腾空的槽位（list 的 `[count, cap)` 恒为 nil）、map 墓碑的载荷（该槽位会被原位复用）、
重开的 upvalue 的 `closed` 字段（开放期恒为 nil）。暗槽若留存过期指针，并发标记下被读到的后果: 所指对象已成空闲节点 →
入灰后越界读 mark 函数表；已释放块 → use-after-free。Task 5 起以免解引的 Debug 绊线（`gcSlotRefValid`）在屏障入口校验。

挂点清单（T026 桩点逐点复核 + 移除路径）:

| 路径 | 动作 |
|------|------|
| `msObjListPush/Set/Insert` 的槽写 | 改经 `msWriteBarrier` |
| `msObjListRemoveAt/Clear`（加 `vm` 形参） | `gcWriteBarrierRemove` |
| `msObjListInsert` 的 memmove、`Reverse`、`Sort` 归并 | MARKING 期持锁 |
| `msObjMapPut`、dunder `mapOpVm` PUT 的槽写 | 改经 `msWriteBarrier` |
| `msObjMapRemove`、`mapOpVm` REMOVE（墓碑）、`msObjMapClear` | `gcWriteBarrierRemove`（key/value） |
| `msMapRehash` | MARKING 期持锁；`mapOpVm` 的用户回调在锁外（既有快照重启逻辑保留） |
| `shapeWriteSlot` 内联/溢出写、upvalue 闭合 | 迁移到新签名 |
| `OP_STORE_UPVAL`（`location` 指向 `closed` 时） | 新增 `msWriteBarrier` |
| 协程 YIELD 快照 | MARKING 期持锁 |
| `msSlabAlloc`、块链增删、`gcRangeAdd` | 阶段非 OFF 时持锁 |

## 5. 分配色与存活论证

| 诞生时机 / 居所 | 颜色 | 依据 |
|-----------------|------|------|
| young | 白（不参与 major） | minor 回收 |
| MARKING 期晋升/溢出/large → old 块 | **黑，且本周期不扫描** | 构造直填豁免 |
| MARKING 期 slab chunk | 黑 | 同上 |
| SWEEPING 期 old 块（晋升/溢出/large） | 白 | 清扫边界 = STW#2 快照，新对象不被扫到 |
| SWEEPING 期 slab chunk | 所在 arena 已清扫 → 白；未清扫 → 黑 | 黑者由该 arena 的清扫步清位 |
| 任意时期 perm | 白 | 永不清扫；STW#2 perm 走查补扫 |

不变式: STW#1 之后任一时刻，每个周期前诞生且仍被引用的 old/perm/slab 对象要么已置色，
要么经"周期前对象的旧边"从一个已置色对象可达。

- 基例: STW#1 置灰 roots 直接引用者、全部 perm、全部 young 对象的 old 目标，覆盖所有非 young 的周期前存活对象。
- 归纳: 周期后新建的引用边要么经屏障（插入 shade），要么是构造直填（其值来自已覆盖的来源）；
  旧边被覆写/移除时删除 shade 保住目标；黑色诞生对象既不提供也不需要覆盖。
- STW#1 的 young 走查不可省: 否则"young 对象独占引用的 old 白对象"在被构造直填进黑色对象、
  且该 young 对象在下轮 minor 死亡后会失联。

验证: `gcDebugValidateMarks(vm)` 在标记完成、清扫之前自 roots 遍历，断言可达的非 young 对象均已置色。

## 6. 触发、pacer、assist

- `oldActive = oldBytes − oldFree + slabBytes`。`msVmAllocGuard`: 总字节 ≥ `MS_GC_HEAP_MAX` → 置 OOM pending；
  `phase == OFF` 且 `oldActive ≥ heapGoal` → 置 pacer pending（两者共用 `gcPendingFull`，安全点按总量判别）。
- `heapGoal` 初值 = `MS_GC_FULL_FLOOR`（2026-11 修订，用户裁决）：首个 major 在 `oldActive` 达到下限时自然触发——不依赖 minor
  建立基线，也不强制首个安全点跑周期；只分配大对象、从不 minor 的程序同样受 pacer 约束。安全点处置 pacer pending 时按
  **当前值**复核 `oldActive ≥ heapGoal`（标志只是分配点记下的提示；同一安全点的强制 full 或 finalize 可能让条件不再成立）。
- 安全点顺序: `MS_GC_STRESS` 诊断门（不变）→ `MS_FORCE_GC` 强制 full → SWEEP_DONE finalize →
  MARKING assist/终止握手 → pending 处置（超 HEAP_MAX: 同步 full + OOM 判定，不变；否则 STW#1）→
  待收/7-8 线 minor（不变）。
- 周期 finalize: `heapGoal = max(存活字节 × MS_GC_GOAL, MS_GC_FULL_FLOOR)`——每轮均取下限（防"存活≈0 → 目标≈0 →
  每安全点一周期"抖动）。下限缺省 16MB；env `MS_GC_FULL_FLOOR` 十进制字节可覆盖，供 fixture/fuzz 在 Debug 时限内触发 major。
- assist（23 §8，按分配量分摊）: 每次 old 侧分配（晋升/溢出/large/slab）累计欠账字节——old 侧三个入口
  （`gcOldAlloc`/`gcLargeAlloc`/`msSlabAlloc`）在锁内记账，由构造保证无遗漏；
  安全点处欠账 > 0 时先重扫栈（O(栈)），再扫描对象直到 `扫描字节 ≥ 欠账 × 剩余标记量 / (heapGoal − oldActive)`
  （比例随标记进度动态变化；分母 `heapGoal − oldActive` 下限取 1）或达到单次上限（256 对象）。剩余标记量 =
  `oldActive@STW#1 + permBytes@STW#1 + 周期内 old 分配 − 已扫描字节`（perm 对象在 STW#1 全部入灰队列，属本周期标记量）。
  GC 线程停用时 assist 排空全部（配额无上限）。

## 7. Sweep 与 free-list 分配器

- `GcBlock` 增 `freeHead`（地址有序单链，节点 = `MsObj` 头: `size` 为段长、`next` 为后继、`MS_OBJ_FREE` 标记空闲）、
  `freeBytes`、`sweptCycle`；`GcHeap` 增 `partialBlocks`（有空闲的块链）、`oldFree`、清扫游标与快照。
- 清扫一块: 自 `base` 按 `size` 步进至 `min(bump, sweepEnd)`；已置色 → 清 MARK、计入存活；
  未置色且非空闲 → `freeFn` 后并入空闲段；相邻空闲段合并。整块空闲的非尾块整体释放（摘链须持锁）。
- slab arena: 清扫时置 `sweptCycle = 周期号`；分配时 arena 已清 → 白，未清 → 黑。死 chunk 经 `msSlabRecycle` 语义回池。
- 分配顺序: 尾块 bump → `partialBlocks` 首次适应（余量 ≥ 32B 则分裂，否则**整段授予**——授予尺寸可大于请求，调用方以
  `obj->size` 为准；晋升复制 `memcpy` 后须恢复授予尺寸）→ SWEEPING 中 assist 清扫一块再试（至多 8 次）→ 新块。
- 尾块封口（`gcSealTailResidual`，持锁）: 尾块即将被追加的新块超越之前（块容量级请求走慢路径、`gcLargeAlloc`），其余量
  `[bump, limit)` 封成一个正常空闲节点并把 `bump` 推到 `limit`，`oldBytes` 与 `oldFree` 同步加账。空闲节点因此恒在
  `[base, bump)` 内，"按 `size` 步进"的走查协议成立；被超越的尾块不搁置余量，`oldBytes − oldFree` 也不会下溢。
  尚待清扫的快照尾块封口后暂不入 `partialBlocks`（届时清扫重建后自行入链，恰一次——先入链会成环）；其封口节点
  随重建丢弃，余量搁置至下一轮清扫回收（瞬态，无安全问题）。
- `oldBytes` 仍为 Σ(bump − base)；`oldCount` 随清扫递减、随 free-list 命中递增。
- 死 large 块与整块空闲的常规块: 清扫器持锁记账并摘链并入待释放表（`releasedBlocks`）；真正 `free()` 与 `gcRangeRemove`
  推迟到 finalize（mutator 执行）——mutator 的 `gcCardMark` 无锁读取区间注册表，清扫器永不改写它。

## 8. WeakRef

- `MsObjWeak { MsObj head; MsObj* target; }`（32B），经 slab 池 `MS_SLAB_WEAKREF` 分配（不移动）。
- `WeakRef(o)`: `o` 非对象 → TypeError；`w.get()` → 对象或 nil；类型名 `weakref`；不可 hash。
- 清理时机: STW#2 排空后（先于 sweep 释放），存活的 weakref 节点其 target 为非 young 且未置色 → 置 NULL；
  minor GC 中 young target 已转发 → 跟随新址，未转发（死亡）→ 置 NULL。
- 语义澄清（2026-11，实现期审查确立）: `weakClear` 置于"排空后、置 SWEEPING 前"是承重的——此后到任一对象的清扫判定
  之间 MARK 位无清位者，故"清理时未清 ⇒ 本周期必不回收"，`get()` **永不返回已回收的对象**；位置不可移入 SWEEPING 摊销
  （会与 `get()` 复活竞态）。判据把误清风险完全押在 §5 的标记不变式上（可达 ⇒ 已置色），不确定性只体现为**浮动垃圾**:
  MARKING 期诞生或被删除屏障重新置色的对象即便已不可达，也要到下一周期的 STW#2 才清——`get()` 至多延迟一个回收周期。
  `get()` 的返回值是普通强引用: 落栈/全局/容器即保活目标（复活，由 STW#2 的栈重扫覆盖）。STW#2 停顿随在用 weakref
  数线性增长（与 perm 全量走查同型）。
- 弱节点不持有 target 的强引用（无 markFn），故不阻碍回收。

## 9. Handle 注册表（25 §4 前置）

```c
// gc/handles.h
typedef int32_t MsGcHandle;  // 稳定槽索引；< 0 无效
MsGcHandle gcHandleRoot(MsVM* vm, MsValue v);
MsValue gcHandleValue(MsVM* vm, MsGcHandle h);  // 槽现值（对象移动已由 GC 原地修正）
void gcHandleUnroot(MsVM* vm, MsGcHandle h);
int32_t gcHandleCount(const GcHeap* heap);
```

存储: `GcHeap` 内 `MsValue` 槽数组 + 空位索引栈；槽并入 `gcMarkRoots`（`gcMarkValueRange`）。

## 10. 统计埋点（`src/gc/gc_stats.c`）

字段: STW#1/STW#2 耗时样本环（各 64）与分位函数、assist 次数/耗时/扫描字节、清扫耗时、存活字节。
`MS_VM_STATS` 报表新增两行（现有行不动；`gc: major total` 语义 = Σ(STW#1 + STW#2)）:

```
gc: major=N stw1 p50=..us p99=..us stw2 p50=..us p99=..us
gc: major assist=N sweep=..us live=..
```

`majorCount` 在 STW#2 完成时递增。对外快照 API 归 T036。

## 11. 强制 full 与诊断开关

- `gcCollectAll`: 见 §2。同步路径 finalize 立即执行（不等安全点）。
- `MS_FORCE_GC=1`（任务书 §5.2 指定）: 每个回边安全点执行强制 full。与 `MS_GC_STRESS` 同设时 STRESS 优先
  （诊断门提前返回，行为不变）。
- `MS_GC_FULL_FLOOR`: 见 §6。
- `gcSetGcThreadEnabled(heap, false)`: mutator 自行标记（确定性单测 / 线程创建失败降级）。
- 跑器新增通用 `<case>.env` 侧文件（每行 `KEY=VALUE`，`#` 注释）: C 跑器与 `run_tests.py` 逐键注入并在跑后还原。
- `MS_GC_STRESS` / `MS_GC_YOUNG_KB` / `MS_GC_GOAL` / `MS_GC_HEAP_MAX` 语义不变。

## 12. 测试计划

`tests/unit/test_gc_mark.c`:

| 用例 | 期望 |
|------|------|
| 三色不变式 | 标记完成后 `gcDebugValidateMarks` 通过；清扫后存活者魔数完好 |
| 删除屏障 | 灰对象旧值被覆写后仍存活（即使仅被黑色诞生对象直填引用） |
| assist 配额 | GC 线程停用 + 分配风暴 → `assistCount > 0`、周期完成、对象完好 |
| sweep | 混合活死 old: 白回收、黑同址保留、free-list 同址复用（分裂 / 整段授予）、尾块封口、死 large 块与整块空闲常规块延迟释放 |
| STW 时长 | N 个周期样本数 = N；P99 宽裕上限（防退化闸）；打印实测 p50/p99 |
| 真线程并发周期 | 标记期经屏障改图，周期完成后校验和正确；多轮重复 |
| 标记期诞生对象 | 晋升/溢出/large/slab 诞生对象不被误收 |
| young → old 边 | 仅被 young list 引用的 old 对象存活 |
| perm 补扫 | 周期内新建的不可达 perm 类仍保住其 old 子对象 |
| handle root | 仅 handle 引用的对象跨 full GC 可达；解除后回收 |

`tests/unit/test_gc_weakref.c`: 存活期非 nil、回收后 nil、young target 随 minor 迁移、弱表不阻碍回收、
类型名与参数错误、`MS_FORCE_GC` 脚本端到端。

fixtures `tests/fixtures/gc/`: `weakref.ms`（`.env: MS_FORCE_GC=1`）、`major_cycle.ms`
（`.env: MS_GC_FULL_FLOOR` 小值 + `.gcstats` + `.err` 针串 `gc: major=`）。

`tools/fuzz_gc.py`: 种子化随机脚本生成器；同一脚本在 5 种 GC 配置（缺省 / `MS_GC_YOUNG_KB=4` / `MS_GC_STRESS=1` /
`MS_FORCE_GC=1` / 小 `MS_GC_FULL_FLOOR`）下 stdout、stderr、退出码必须一致，且不得出现崩溃或 ASan 报告。
参数 `--count --seed --jobs --hours --ms`；配套 `tests/unit/test_fuzz_gc.py`。
CI: `schedule` 夜跑（ubuntu + asan preset，fuzz 抽样）+ `workflow_dispatch` 可指定时长做 24h 全量。
ASan: worktree 内唯一 `build/` 切 clang + `MS_SANITIZERS`，全量 ctest + fuzz ≥ 1000 脚本。

T026 单测迁移（疏散退役的必然后果）: `fullEvacReclaimsOldGarbage`、`permBitOldChainEvacuates` 改非移动语义；
`heapGoalTriggersPendingFull` 改"启动周期 + 同步完成"；`barrierCardMark`、`fullKeepsCardsConsistent` 适配新屏障签名。

## 13. 风险与已知限制

- 单个超大容器的扫描持锁到扫完: mutator 的屏障写在 MARKING 期最坏等待一次该扫描（分块扫描 + 序变更
  检测留后续）。
- 回边安全点之外的 C 局部若独占持有 old 对象引用（违反 T026 纪律），major 会把它回收。STW#2 的 roots 重扫
  是兜底；主要靠 `MS_FORCE_GC`/fuzz 配置对照在 ASan 下暴露。
- Debug 构建下 STW#1 的 young 走查可达数百微秒: P99 < 500µs 为 Release 口径目标，单测断言取宽裕上限并打印实测值。
- 碎片: 清扫时合并相邻空闲段，每个 major 周期重置一次碎片；极端跨块碎片无压缩兜底（23 §11）。
