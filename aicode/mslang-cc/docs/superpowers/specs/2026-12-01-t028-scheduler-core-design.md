# T028 调度器骨架与可增长栈设计（spec）

- 日期: 2026-12-01
- 任务: T028（docs/tasks/T028-scheduler-core.md）
- 设计输入: docs/language/24-scheduler.md §1-§4 §8 §9、23-gc.md §6 §10、20-architecture.md §3、08-concurrency.md §9
- 状态: 已获用户批准（2026-12-01）——G 上下文采用寄存器换入换出；per-worker nursery 为结构性槽位 + 复核文档
- 实现落地: 2026-12-06（分支 t028-scheduler-core，25 C 用例 + 5 fixtures，ctest 207/207）

## 1. 目标与实现期裁决

目标: G/M 结构与状态机、本地 runq + 窃取、worker 线程池（缺省 CPU 核数、封顶 8）、可增长栈（8KB 起步 ×2、
上限 1GB、StackOverflowError 可捕获）、主 G 与退出策略、GC roots 遍历多 G 栈、死锁判定框架。
本任务内只有主 G 执行字节码（无 `go`/抢占/channel），多 worker 以 C 假 G 验证 runq 与窃取。

实现期裁决（覆盖设计文档/任务书字面表述之处）:

- **G 上下文 = 寄存器换入换出**: `MsG.ctx` 保存换出态（值栈/帧数组/开放 upvalue 链/try 栈/预算）；运行中 `MsVM` 的
  同名字段即活寄存器，`msGEnter`/`msGLeave` 在 G 切换点做字段换入换出。src 内 ~600 处 `vm->stack` 等调用点零改动；
  生成器 YIELD/RESUME 已是同一模式。`vm->g` 在 `msVmInit` 后恒非空（= 主 G）。
  落选: 字段整体迁入 G（`vm->g->stack` sed 重构）——`vm->g` 仍是单字段，T029 多 worker 并发时仍需改为线程局部访问，重构要做两遍。
- **错误槽留 MsVM**: `hasError/errMsg/errLine/curExc` 不随 G 换出——宿主在 run 后读取（`tools/ms.c` traceback）；
  per-G 错误态随 T029 后台 G 到来。
- **栈迁移 = realloc + 开放 upvalue 重定基，不建 frame map**: 帧 `base`、try 记录各字段、finally `stateSlot` 皆为下标/帧基偏移，
  `ip` 是 chunk 偏移而非栈地址；栈内唯一的内指针是开放 upvalue 的 `location`（T018 已在扩容时重定基）。
  T026/T027 "整栈皆 MsValue 精确扫描、不建逐帧 frame map" 的裁决延续——任务书 §6 "迁移正确性依赖 frame map 完备"的风险不成立。
- **任务书 DoD "1MB 默认协程栈" 视为陈旧文字**，以 24 §3 为准: 8KB 起步 / ×2 / 1GB；env `MS_STACK_MAX`（十进制字节）注入小上限加速测试。
- **per-worker nursery = 槽位字段 + 复核文档**: `MsM.nursery` 就位，T028 全部 worker 共享堆的单 young 半空间对；
  `gcYoungAlloc` 与 GC 算法零改动。分区方案见 §6，T029 执行。DoD 第 5 项改述为"多 G 栈 roots 扫描 + 全量 GC 单测 ASan 全绿（分区结论见 spec）"。
- **`MsObjCoroutine` 不改**: 24 §3 生成器不用独立栈（生成器 ≠ G）；24 §8 parked G 栈由调度器持有（G 非 GC 对象，生命周期显式）。
  仅更新其头注释指向 `MsG`。
- **原生函数 `args` 别名值栈（既有隐患）**: 7 处原生调用点（`value.c` `msVmCallNative` 1 处 + `vm.c` 6 处：bound native / OP_CALL /
  CALL_METHOD 三分支 / 内置方法槽）把 `&vm->stack[stackTop-argc]` 交给原生函数，原生内 push 若触发扩容即悬垂。8KB 起步让早期扩容更频繁，
  故调用前 `msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)`（64；实参已在栈上，预留其上 64 槽；`vm.c` 各点 ensure 后重取 `args`）。
  `msVmCallNative` 入口先按值快照被调者（`const MsValue fn = *f`——调用方传入的被调者可别名值栈，ensure 扩容搬移栈后再解引用即悬垂），
  且 ensure 保持在 argv 压栈循环**之后**（循环前 ensure 会在入口处 realloc）。残留（原生内 push > 64 槽）记入 T033 C API 备注。
- `OP_CHECK_SAFEPOINT` 调 `msSchedSafePoint(vm)`——T028 为空钩子（统一入口，抢占决策 T029）。
- `runtime.backgroundWaitMs`: `sched->backgroundWaitMs` 字段先行（缺省 0 = 主 G 结束即退出）；模块与 `goroutineStats()` 归 T036。

落地后补充裁决（编号接上文，11–19）:

- **（11）槽几何**: `sizeof(MsValue)` = 40 字节（union 含 32 字节 slice 结构体）→ 8KB 首块 = 204 槽（帧记录 `sizeof(MsFrame)` 同为 40 → 204 帧）；
  `test_sched.c` 以 `_Static_assert` 钉住该几何（`stackOverflowInsideGenerator` 的预算窗口依赖它）。
- **（12）溢出先 root 后 raise**: `msGStackMakeRoom` 超预算时应急扩至栈顶 + need + headroom（64 槽），`msVmPush` 先落槽、再由
  `msGStackRaiseOverflow` raise——栈形保持平衡，待处理值在 raise 的分配窗口（异常实例 / trace 串）居栈 root 面而非仅存 C 局部；
  已有错误在身时其后触顶的 push 放行。
- **（13）每个出口皆可捕获**: `dispatchExit` 处单一 unwind-resume 块（携非 nil `curExc` 的已 raise 异常 → `msVmUnwind`；resume 则恢复
  frame/chunk/code/consts/ip 缓存并 `RESUME_DISPATCH()`），覆盖 push 失败后显式 `goto dispatchExit` 的 18 处出口与忽略返回值的 push
  （经 PRE_DISPATCH 到此）；nil-`curExc` 的直写槽错误（如 OOM 旧路径）仍直接退出。溢出可否捕获不取决于落在哪个 opcode。
- **（14）trace 封顶**: `MS_EXC_TRACE_MAX_FRAMES` = 2048（原帧深上限）——trace 至多 2048 条帧条目 + 1 条省略条目 `… (+N frames)`
  （`tools/ms.c` `printUncaught` 原样打印；caught 异常同样封顶）。
- **（15）生成器恢复先压帧后重联**: `generator.c` 的 `msGFramePush` 先于 `relinkUpvalues`——旧序下帧预算失败（可 catch）发生在重联之后，
  开放 upvalue 指向将被 unwind 废弃的栈区且 linkCount 已清，协程与栈失同步。
- **（16）主 G 直接运行于 worker 0**: 不入 runq（其它 worker 无从窃取），run 后仍活于 VM（`vm->g` 非空，宿主继续使用 VM 栈）；
  每 VM 恰一次 `msVmRun`（`msSchedStart` 断言 `started == 0`）。
- **（17）退出策略循环经 `msSchedWaitChange` 等待**（stop / 有 RUNNABLE / 有 G 完成）；G 完成 `completedCount++` 并 **broadcast**——
  cond 与空闲 worker（`msSchedPark`）共用，单个 signal 实测会被先入睡的空闲 worker 吃掉，主循环永远等不到。
- **（18）"cannot read file" 退出码 4**: 退出码 2 保留给死锁（`27-toolchain.md` §10），`ms.c` 按 `sched->deadlock` 路由。
- **（19）`OP_CHECK_SAFEPOINT` 编译器尚未发射**: `msSchedSafePoint`（空钩子）在 T029 前不可达。

明确不做: 抢占/`go`/Future（T029）、channel/select（T030）、netpoller/timers（T032）、`runtime` 模块（T036）、
owner 侧无锁 deque、真实 nursery 分区与独立 minor、多 mutator STW 握手、逐 G 栈打印（T040）。

## 2. 结构

```
MsVM  宿主可见态: heap / globals / intern / 错误槽 / out·trace / modules（既有）
 ├─ sched: MsSched*   msVmInit 创建、msVmFree 销毁
 │   ├─ workers[N]: MsM      worker 0 = 主线程; 1..N-1 = plat 线程
 │   ├─ globalRunq + mu / cond / sleepingCount / stop
 │   ├─ allG 链              全部存活 G——GC root 枚举面
 │   └─ backgroundWaitMs / eventsPending
 └─ g: MsG*                  当前 G; msVmInit 后恒非空

MsG   state: DEAD | RUNNABLE | RUNNING | WAITING | SLEEPING
      fn: void (*)(MsG*) + arg     C 入口（假 G; T029 go 入口同形）
      ctx: stack/stackTop/stackCap · frames/frameCount/frameCap · openUpvalues
           tryStack/tryCount/tryCap · safepointBudget
      stackMaxBytes · id · owner
MsM   idx · thread · runq（互斥保护环形缓冲）· current · nursery · 窃取 rng
```

不变式:

- 字节码 G 在 worker 上 RUNNING: `vm->g == g` ∧ `m->current == g`；VM 字段为活寄存器，`g->ctx` 全零（所有权已移出）。
  假 G（`fn != NULL`）RUNNING 时仅 `m->current == g`——不进入 VM，`vm->g` 不变。
- parked（RUNNABLE/WAITING/SLEEPING）: `g->ctx` 持有缓冲，GC root 扫描据此枚举。
- `msGEnter(vm, g)`: 若 `vm->g != g` 先 `msGLeave` 存回当前 G，再把 `g->ctx` 装入 VM、`vm->g = g`。
- `msGLeave(vm)`: VM 字段写回 `vm->g->ctx`，VM 字段清零，`vm->g = NULL`。调用方仅三处：切换（`msGEnter` 内）、`msWorkerRun`
  （非主 G 跑完换出）与 `msSchedFree`；主 G 自 `msVmInit` 活于 VM、永不换出。
- 假 G（`fn != NULL`）不进入 VM: worker 直接调 `fn(g)`；其 `ctx.stack` 可经 `msGStackReserve` 显式分配以持 GC root 槽。
- `allG` 契约: 入链（`msGNew`）在 `mu` 内，整链拆解（`msSchedFree`）在全部 worker join 之后；`msSchedMarkRoots` 的 root 枚举**无锁**遍历
  整链——仅因 T028 是单 mutator（链唯一写者与 GC 同在主线程）而成立，T029 多 mutator 须先经 safepoint 停稳再枚举。`g->owner` /
  `m->current` 的写者是正在运行该 G 的 worker，T028 无跨线程读者；T029 起跨线程读须经同一 safepoint（或等价标志）同步。

## 3. 调度策略

状态机（24 §2）: RUNNABLE → RUNNING →（yield）RUNNABLE |（return）DEAD |（await/chan/IO）WAITING |（timer）SLEEPING；
WAITING/SLEEPING → RUNNABLE（事件就绪）| DEAD。`msGSetState` 断言合法迁移；WAITING/SLEEPING 在 T028 仅由状态 API 与死锁判定触达。

runq: 每 M 一个环形缓冲（容量 256，满则半数溢入全局 runq），`PlatMutex` 保护。owner 尾进头出（FIFO）；
窃取者持受害者 `runqLock` 从头部取 `n/2`（≥1）。全局 runq 为互斥保护 FIFO。owner 侧无锁化留后续。

取 G 顺序（24 §4）: 本地 runq → 全局 runq → 随机窃取其他 M（各试一次）→ netpoller 非阻塞探询（桩，T032）→ park
（`sleepingCount++`，条件变量等待；入队者 `signal`）。stop 置位时 broadcast，worker 退出循环。G 完成 → `completedCount++` 并
broadcast（裁决 17: cond 与空闲 worker 共用，单个 signal 会被先入睡的空闲 worker 吃掉）。

主循环 `msSchedMain(vm, mainG)`: `msSchedStart`（拉起 worker 1..N-1）→ 主 G 在 worker 0 **直接运行**（不入 runq——其它 worker 无从窃取；
自 `msVmInit` 活于 VM 不换出，宿主 run 后仍用 VM 栈）→ 退出策略循环 → `msSchedStop`（broadcast + join）→ 返回。
每 VM 恰一次 `msVmRun`（裁决 16）。
退出策略循环: 主 G DEAD 且（`backgroundWaitMs <= 0` 或已无可运行 G）→ 退出；`findWork` 得 G → 运行；落空 → 先 `msSchedDeadlocked`
判定，否则经 `msSchedWaitChange` 等待（睡至 stop / 有 RUNNABLE / 有 G 完成）。`backgroundWaitMs > 0` 的等待分支在 T028 仅结构就位
（无 .ms 脚本可产生后台 G，仅 C 单测以假 G 触达）。不可改用 `msSchedPark`: 其谓词忽略 G 完成，后台 G 结束后主循环将睡死。

死锁判定（08 §9 框架）: 无 RUNNABLE/RUNNING 的 G ∧ 至少一个 G 处于 WAITING/SLEEPING（全 DEAD 不算死锁）∧ `eventsPending == 0`
（定时器/netpoller/bpool/就绪 channel 的待办计数，T028 恒 0）→ 错误槽 `DeadlockError: all goroutines are asleep` +
`sched->deadlock = true` → `tools/ms.c` 按 `sched->deadlock` 路由退出码 2（裁决 18；T028 无 .ms 脚本可触达——无可等待事件源，
判定谓词由 C 单测 `deadlockDetect` 覆盖）。逐 G 栈打印留 T040。

worker 数: `MS_SCHED_WORKERS`（十进制，≥1；非法回落缺省；上限 `MS_SCHED_MAX_WORKERS`=64）否则 min(`platCpuCount()`, 8)。
线程创建失败: 降级为已启动数（≥1，主线程恒在），stderr 一行提示。

统计字段（`runtime.goroutineStats()` 归 T036）: 各状态 G 计数、窃取次数、各 runq 深度。

## 4. 栈管理

- 字节预算: `g->stackMaxBytes`（缺省 1GB；env `MS_STACK_MAX` 十进制字节，< 16KB（两块初始缓冲之和）、超过槽容量上限（`INT32_MAX/4` 槽 × `sizeof(MsValue)`，约 21GB——容量倍增不得溢出 int32）或非法回落缺省）覆盖值栈与帧数组两块缓冲。
- `msGStackEnsure(vm, needSlots)`: 保证 `stackCap ≥ stackTop + needSlots`。首次分配 8KB（`8KB / sizeof(MsValue)` = 204 槽——
  `sizeof(MsValue)` = 40 字节，union 含 32 字节 slice 结构体；裁决 11）；不足则容量 ×2 后 `realloc`（复制迁移），随后按槽位下标
  重定基开放 upvalue 的 `location`（T018 逻辑自 `msVmPush` 抽出）。
- 应急余量 / 先 root 后 raise: 增长后值栈字节 + 帧数组字节超过预算 → 不按 ×2 分配，而是应急扩至栈顶 + need + 64 槽
  （`MS_STACK_HEADROOM_SLOTS`）并返回 false——raise 路径自身要压栈（inst/msg root）。`msGStackEnsure` = `msGStackMakeRoom`
  ∥ `msGStackRaiseOverflow`: 首个溢出置 `StackOverflowError: goroutine stack exceeds <N> bytes` 并经 `msVmRaiseFromSlot` 物化为真实异常
  （`try/catch` 可捕获，同 `call.c` 的 `callErr` 模式）；已有错误在身（raise 路径压栈触顶）的后续 push 放行。
  `msVmPush` 先落槽后 raise（裁决 12）。64 槽同一常量兼作 7 处原生调用点的调用前余量（`args` 别名栈）。
- 溢出在每个出口皆可捕获（裁决 13）: `dispatchExit` 处的 unwind-resume 块统一兜住 push 失败的 18 处显式出口与忽略返回值的 push。
- 帧: `msGFramePush`（`msVmSetupCall` / 模块帧 / 模块 init 帧 / 生成器恢复改调之）同策略（8KB 起步 = 204 帧、×2、计入同一预算），
  取代 `MS_VM_MAX_FRAMES`=2048；超预算直接 raise（raise 路径不压帧，值栈侧由应急余量保障）。
- `msVmPush` 改调 `msGStackEnsure(vm, 1)`（去掉 `MS_STACK_MAX`=64K 槽上限）。
- trace 封顶（裁决 14）: 异常 trace 至多 2048 条帧条目 + 1 条省略条目。缺省 1GB 预算下的无穷递归仍逐帧 unwind（`func f() { return f() }`
  实测 13,369,344 帧），但逐帧建串 / 打印的成本不再随帧数线性增长。
- 深度估算: `depth(100000)` 每帧约 3 槽 + 1 帧记录 ≈ 100B，需 ~10MB / 10 次倍增——远在 1GB 内。
- C 栈: 脚本间调用为扁平 dispatch（无 C 递归）；仅原生回调脚本经 `msVmCallValue` 递归（`MS_VM_MAX_CALL_DEPTH`=32 不变）。

## 5. GC 接口

- `gcMarkRoots` 尾部新增 `msSchedMarkRoots(vm)`: 遍历 `allG`，跳过 `vm->g`（活 G 栈已由既有循环扫描），对每个 parked G:
  `gcMarkValueRange(ctx.stack, ctx.stackTop)`（FORWARD 模式原地修正——young 对象迁移后 parked 栈同步有效）、
  逐帧 `gcMarkObjField(&ctx.frames[i].closure)` 与 `gcMarkObjField(&ctx.frames[i].defers)`（同 `msErrorsMarkRoots`）、
  开放 upvalue 链逐节点 `gcMarkObjField`。
  枚举不区分状态: 已 DEAD 的字节码 G 跑完换出后遗留的 ctx 同样被扫（T028 无害——多扫 root 至多延迟回收，缓冲至 `msSchedFree` 才释放；
  T029 改为即死即收）。
- G 切换点即 safepoint 候选（24 §8）: 切换路径（`msGEnter`/`msGLeave`/`msSchedSafePoint`）为统一语义入口；
  T027 的 `gcSafepoint` 仍在回边（JMP/FOR_ITER）触发，位置不变。
- card 表复核结论: card 是 old→young 记忆集，与 worker 分区正交；多 mutator 下卡置位为单字节写（24 §8 天然原子），无需分区。
- 假 G 的 `ctx.stack` 槽是 root: 单测 `multiGRoots` 以此验证 parked G 持对象跨 minor（FORWARD）与 full GC 保活。

## 6. per-worker nursery 分区复核（T028 结论，T029 执行）

现状: `GcHeap` 持单对 young 半空间（`youngA/youngB`，`gcIsYoung` 为单区间检查）；minor 为整半空间 Cheney 复制，
roots = 活 G 栈 + 全局 + 卡 + slab；T027 major 以单 mutator 安全点握手为前提。

T028 交付: `MsM.nursery` 槽位字段（`void*`，该 worker 的 nursery 身份句柄），T028 全部 worker = `heap->youngA`
（堆级身份——`youngA` 在堆生命周期内不变；仅作身份比较，不参与分配路径）。
单测断言"所有 worker 的 nursery 句柄相同"以固化现状。`gcYoungAlloc` 不改。

T029 分区方案（按 23 §10 字面）:

1. 槽位切分: young 半空间按 N 切成连续 N 槽（每槽 `youngSize`），`gcYoungAlloc` 从当前 worker 的槽 bump；
   `gcIsYoung` 仍为单区间检查（整半空间）；minor 的 from-space 走查按槽 `[base, bump)` 迭代；存活者按归属槽复制到 to-space 对应槽。
   ~150 行 gc_young.c/gc.c 改动；跨槽引用同属一个 from-space，无需额外记忆集。
2. 独立 minor（局部停顿）: 需多 mutator safepoint 握手（全局停止标志 + 每 worker 驻留标志）与跨 nursery 记忆集——随 T029 真并发落地。
3. major 的 STW#1/STW#2 握手同样需扩展为全员 mutator——T029。

落选"T028 即做槽位切分": T028 只有 1 个 mutator，分区无可观察收益；gc_young.c 刚在 T027 以 2000+ 次锤打稳定，
在零并发分配者下改动 GC 核心是风险无回报。

## 7. 测试计划（实际落地）

`tests/unit/test_sched.c`——25 个 C 用例:

| 用例 | 验证 |
|------|------|
| `gLifecycle` | 创建 → RUNNABLE；合法迁移；同态幂等；`msVmFree` 统一回收 |
| `gEnterLeave` | 寄存器换入换出（§2 不变式: 活寄存器 ↔ ctx） |
| `workerCountEnv` | `MS_SCHED_WORKERS`: 缺省 min(cpu, 8)；十进制 ≥1；非法回落；上限 64 |
| `nurseryShared` | per-worker nursery 槽位全部 = `heap->youngA`（身份句柄；分区归 T029，§6） |
| `stackMaxEnv` | `MS_STACK_MAX`: 十进制字节；< 16KB 或非法回落 1GB |
| `stackMigration` | 深递归 + 开放 upvalue 跨多次 ×2 迁移后仍有效；容量证明确已增长 |
| `stackLimitCatchable` | 注入 64KB 预算 → 深递归溢出 → 真实异常可 catch，之后续跑 |
| `stackReserveParked` | parked G 显式分配值栈: 8KB 起步、按需倍增、预算外 0、slots 溢出守卫 |
| `stackOverflowInsideGenerator` | 帧预算恰在生成器恢复的帧压入处溢出（可 catch）→ 协程原样留 SUSPENDED，再恢复 upvalue 不失同步（裁决 15） |
| `stackOverflowCaughtAtEveryBudget` | 忽略返回值的 push 与显式出口的溢出均可 catch: 两脚本 × 7 档预算（裁决 13） |
| `traceCappedOnDeepOverflow` | 远超上限的深溢出: trace = 2048 + 1 条省略条目（caught 异常同样封顶，裁决 14） |
| `runqFifo` | 投 3 假 G → 执行序 = 入队序；执行后 DEAD、`owner` = 运行它的 worker |
| `stealHalf` | 不起线程: m0 投 4 → m1 偷得 2；余 2 再偷 1；空队 0；len 1 / 3 各偷 1（≥1、向下取整） |
| `globalFifo` | 全局 runq FIFO；无线程时唤醒为空操作；首块满后压缩 / 倍增仍保序 |
| `runqSpill` | 本地 runq 满（256）再投 1 → 旧半队 128 溢入全局 |
| `runqWrap` | 满 256 逐个弹出触发同步回绕；回绕后再投 2 仍 FIFO |
| `startStopIdle` | Start → N-1 个 worker 全部 park → Stop 干净 join；重复 3 轮 |
| `poolRunsFakeGs` | 线程池真跑: 4 worker（3 线程）从全局 runq 取 16 个假 G 执行至 DEAD |
| `findWorkOrder` | 本地 → 全局 → 窃取；全空 → NULL |
| `deadlockDetect` | §3 谓词: 无 RUNNABLE/RUNNING ∧ 有 WAITING/SLEEPING ∧ `eventsPending == 0` |
| `workersConsistent` | 同一脚本在 1/2/4/8 worker 下输出逐字一致（真线程启停，经 `msVmRun → msSchedMain`） |
| `backgroundWaitPolicy` | `backgroundWaitMs > 0`: 主 G 结束后退出策略循环跑完已入队的后台 G，`msVmRun` 方返回 |
| `waitChangeWakesAmongParked` | 主循环在 `msSchedWaitChange` 等待、空闲 worker 先于它 park: G 完成的唤醒必须到达主循环（裁决 17；唤醒丢失即挂死） |
| `multiGRoots` | 两 parked G 各持 young 串 → minor（FORWARD 原地修正）+ full GC 后均保活；`MS_GC_STRESS` 投毒使漏扫必红 |
| `multiGRootsFrameAndUpvalues` | parked G 的帧字段（closure/defers）与开放 upvalue 链作 root: minor 原地修正 + full GC 保活 |

fixtures `tests/fixtures/sched/`（跑器侧文件随行）:

- `deep_recursion`（`.out`）: `depth(100000)` → `100000`（8KB 起步多次倍增，缺省 1GB 预算）。
- `stack_overflow`（`.env` `MS_STACK_MAX=65536`、`.out`）: 无限深递归 → 捕获 `StackOverflowError`、续跑，退出码 0。
- `workers_4`（`.env` `MS_SCHED_WORKERS=4`、`.out`）: 端到端 `.env` → 线程路径，多 worker 空转下主 G 输出确定。
- `main_g`（`.out`）: 主 G 语义抽样（闭包 / 类 / 生成器 / 异常 / 容器）。
- `trace_elision`（`.env` `MS_STACK_MAX=4194304`、`.err` 针串 `… (+`、`.code`=1、`.timeout`）: 未捕获栈溢出的 traceback 出现 trace 封顶省略条目。

合计 ctest 207 = 基线 201 + `sched` 1 + fixtures 5（conformance 80 / fixture 96 / unit 31）。

回归门禁: 三配置（缺省、`MS_SCHED_WORKERS=1`、`MS_SCHED_WORKERS=2` + `MS_GC_YOUNG_KB=4`）各 207/207；收尾 `--clean-first` 全新构建；
本机 clang `-Wall -Wextra -Werror -Wshadow` 零告警（computed-goto 分发形态）；格式门禁见 §8；
ASan + UBSan 本机实测全量 207/207（clang 18.1.8 GNU 前端 + MSVC ABI，静态运行库；仓库 `asan` 预设限非 Windows，需手工配置——见任务记录验证口径）。

## 8. 风险与已知限制

- 线程池按 `msVmRun` **急切**拉起: 每次 `msVmRun` 创建 worker 1..N-1 再 join——本机 32 逻辑处理器（i9-14900HX）缺省 8 worker，即每个
  fixture 与每次 `runSrc` 单测各起 7 个线程。套件时长的 A/B（8 worker 对 1 worker）实测 +0.96 s（Task 4，≈7%）；收尾复测两批为 +0.9 s 与
  +0.2 s——差异在噪声量级内，可接受；`MS_SCHED_WORKERS=1` 可关。另有一次 `MS_SCHED_WORKERS=1` 全量运行耗时 52 s 的未复现离群值
  （207/207 通过，未定位，详见任务记录）。
  惰性拉起（仅在第二个 G 入队时建线程）是备选项而**未做**——DoD 要求空转启停可测（无后台 G 时也要走到线程路径）。
- 缺省 1GB 预算下的无穷递归仍逐帧 unwind（`func f() { return f() }` 实测 13,369,344 帧 = 204 槽 × 2^16）: trace 已封顶（裁决 14），但 unwind 本身与
  峰值内存（值栈 + 帧数组各 510 MiB）仍随帧数增长；`stack_overflow` fixture 以 `MS_STACK_MAX=65536` 注入规避。
- **GC 线程首次调度延迟**: T027 的 GC 线程在首个 STW#1 才创建，Windows 在 E-core 上（i9-14900HX 混合架构）可把它的首次运行推迟数十 ms，
  而只有该线程能置 `markIdle`——`fixture_gc_major_cycle` 因此间歇性变红（原规模余量仅 1 轮 major）。该 fixture 循环规模 6000 → 60000
  （秒级余量；压 E-core 实测 `major` 最小值: 缺省 worker 4、单 worker 3，阈值 2——Task 5 期间 1200+ 次运行、收尾复测 300 次，均 0 失败）。
  后续: 让排空灰队列的 mutator assist 也能完成终止握手，或在首个周期前创建该线程。
- 假 G 不进入 VM: 多 worker 路径只验证调度器自身（runq/窃取/park/stop），不验证并发执行字节码——后者需 per-worker 活寄存器（T029）。
- 原生 `args` 悬垂残留（裁决 8）: 原生内 push > 64 槽仍可触发；既有 201 项测试为网，彻底修复随 T033 C API 签名评估。
- `usage error` 仍退出 1（`27-toolchain.md` §10 表为 4）——既有偏差；T028 只把 "cannot read file" 对齐为 4、把 2 让给死锁（裁决 18）。
- ASan: 本机实测通过（见任务记录验证口径）。`asan` 预设限非 Windows；Windows 上以 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang -DMS_SANITIZERS=ON` 手工配置（`CMakeLists.txt` 已含静态 CRT 处理）。首轮暴露并修复 T027 测试 `test_gc_mark.c` 的一处 use-after-free（释放块后再读其地址）。
- 死锁退出码 2 的 `ms.c` 接线在 T028 无 .ms 用例可触达（无可等待事件源），仅 C 单测覆盖判定函数。
- 格式门禁（CI `format` 作业口径 `clang-format --dry-run --Werror`，基线 `f0e51cdf0`）: 6 个新文件零违规；18 个既有文件中 17 个不高于基线；
  `vm.c` 2583 → 2623（+40）为 `OPCODE` 分发区的度量伪影——clang-format 看不穿 `OPCODE(x) {` 宏，要求整个分发区（连带其后的
  `dispatchExit` 块）多缩进 2 格。被判违规的 42 行 T028 新增行与 clang-format 输出 `diff -w` 无差异（仅缩进不同），不为指标而改
  （同 T027 裁决）。基线本身有数千条违规，CI `format` 作业仍必然失败，需仓库级决定（T027 遗留 (a)）。
- **`shape_ic` 间歇崩溃（已修复）**: `tests/unit/test_shape_ic.c` 的 `runSrcKeep` 曾按值返回含活 `MsVM` 的 `VmRun`——缺陷自 T022 存在，T027 起 GC 线程
  捕获 `vm` 后即可达，T028 线程池改变收尾时序后在缺省 8 worker 下约 0.9%/次触发 `0xC0000005`。已改为写入调用方持有的 `VmRun*`，并在
  `vm.h` 立 `MsVM` 契约（初始化后不得按值拷贝/移动，释放须对同一地址）；修复后缺省 worker 3000 次、单 worker 1000 次运行 0 崩溃，
  全量 ctest ×3 均 207/207。遗留约束见任务记录遗留 (i)。
