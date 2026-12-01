# T028 调度器骨架与可增长栈设计（spec）

- 日期: 2026-12-01
- 任务: T028（docs/tasks/T028-scheduler-core.md）
- 设计输入: docs/language/24-scheduler.md §1-§4 §8 §9、23-gc.md §6 §10、20-architecture.md §3、08-concurrency.md §9
- 状态: 已获用户批准（2026-12-01）——G 上下文采用寄存器换入换出；per-worker nursery 为结构性槽位 + 复核文档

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
- **原生函数 `args` 别名值栈（既有隐患）**: 5 处原生调用点（`value.c` `msVmCallNative` 1 处 + `vm.c` OP_CALL/方法调用 4 处）把
  `&vm->stack[stackTop-argc]` 交给原生函数，原生内 push 若触发扩容即悬垂。8KB 起步让早期扩容更频繁，故调用前
  `msGStackEnsure(vm, 64)`（实参已在栈上，预留其上 64 槽）；残留（原生内 push > 64 槽）记入 T033 C API 备注。
- `OP_CHECK_SAFEPOINT` 调 `msSchedSafePoint(vm)`——T028 为空钩子（统一入口，抢占决策 T029）。
- `runtime.backgroundWaitMs`: `sched->backgroundWaitMs` 字段先行（缺省 0 = 主 G 结束即退出）；模块与 `goroutineStats()` 归 T036。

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

- G 在 worker 上 RUNNING: `vm->g == g` ∧ `m->current == g`；VM 字段为活寄存器，`g->ctx` 全零（所有权已移出）。
- parked（RUNNABLE/WAITING/SLEEPING）: `g->ctx` 持有缓冲，GC root 扫描据此枚举。
- `msGEnter(vm, g)`: 若 `vm->g != g` 先 `msGLeave` 存回当前 G，再把 `g->ctx` 装入 VM、`vm->g = g`。
- `msGLeave(vm)`: VM 字段写回 `vm->g->ctx`，VM 字段清零，`vm->g = NULL`。仅切换与 `msVmFree` 调用。
- 假 G（`fn != NULL`）不进入 VM: worker 直接调 `fn(g)`；其 `ctx.stack` 可经 `msGStackReserve` 显式分配以持 GC root 槽。

## 3. 调度策略

状态机（24 §2）: RUNNABLE → RUNNING →（yield）RUNNABLE |（return）DEAD |（await/chan/IO）WAITING |（timer）SLEEPING；
WAITING/SLEEPING → RUNNABLE（事件就绪）| DEAD。`msGSetState` 断言合法迁移；WAITING/SLEEPING 在 T028 仅由状态 API 与死锁判定触达。

runq: 每 M 一个环形缓冲（容量 256，满则半数溢入全局 runq），`PlatMutex` 保护。owner 尾进头出（FIFO）；
窃取者持受害者 `runqLock` 从头部取 `n/2`（≥1）。全局 runq 为互斥保护 FIFO。owner 侧无锁化留后续。

取 G 顺序（24 §4）: 本地 runq → 全局 runq → 随机窃取其他 M（各试一次）→ netpoller 非阻塞探询（桩，T032）→ park
（`sleepingCount++`，条件变量等待；入队者 `signal`）。stop 置位时 broadcast，worker 退出循环。

主循环 `msSchedMain(vm, mainG)`: `msSchedStart`（拉起 worker 1..N-1）→ 主线程以 worker 0 身份入循环 →
主 G DEAD 且 `backgroundWaitMs == 0` → `msSchedStop`（broadcast + join）→ 返回。
`backgroundWaitMs > 0` 时继续循环直到无可运行 G（T028 无后台 G 可产生，路径仅结构就位）。
`findWork` 落空而主 G 未 DEAD → `msSchedDeadlocked` 判定。

死锁判定（08 §9 框架）: 无 RUNNABLE/RUNNING 的 G ∧ 全部 G 为 WAITING/SLEEPING ∧ `eventsPending == 0`
（定时器/netpoller/bpool/就绪 channel 的待办计数，T028 恒 0）→ 错误槽 `DeadlockError: all goroutines are asleep` +
`sched->deadlock = true` → `tools/ms.c` 退出码 2。逐 G 栈打印留 T040。

worker 数: `MS_SCHED_WORKERS`（十进制，≥1；非法回落缺省；上限 `MS_SCHED_MAX_WORKERS`=64）否则 min(`platCpuCount()`, 8)。
线程创建失败: 降级为已启动数（≥1，主线程恒在），stderr 一行提示。

统计字段（`runtime.goroutineStats()` 归 T036）: 各状态 G 计数、窃取次数、各 runq 深度。

## 4. 栈管理

- 字节预算: `g->stackMaxBytes`（缺省 1GB；env `MS_STACK_MAX` 十进制字节，< 16KB（两块初始缓冲之和）或非法回落缺省）覆盖值栈与帧数组两块缓冲。
- `msGStackEnsure(vm, needSlots)`: 保证 `stackCap ≥ stackTop + needSlots`。首次分配 8KB（512 槽）；不足则容量 ×2 后 `realloc`
  （复制迁移），随后按槽位下标重定基开放 upvalue 的 `location`（T018 逻辑自 `msVmPush` 抽出）。
  增长后值栈字节 + 帧数组字节超过预算 → 不分配，置 `StackOverflowError: goroutine stack exceeds <N> bytes`
  并经 `msVmRaiseFromSlot` 物化为真实异常（`try/catch` 可捕获，同 `call.c` 的 `callErr` 模式），返回 false。
- `msGFramesEnsure(vm)`: 帧数组同策略（8KB 起步、×2、计入同一预算），取代 `MS_VM_MAX_FRAMES`=2048。
- `msVmPush` 改调 `msGStackEnsure(vm, 1)`（去掉 `MS_STACK_MAX`=64K 槽上限）；`msVmSetupCall` 改调 `msGFramesEnsure`。
- 深度估算: `depth(100000)` 每帧约 3 槽 + 1 帧记录 ≈ 100B，需 ~10MB / 10 次倍增——远在 1GB 内。
- C 栈: 脚本间调用为扁平 dispatch（无 C 递归）；仅原生回调脚本经 `msVmCallValue` 递归（`MS_VM_MAX_CALL_DEPTH`=32 不变）。

## 5. GC 接口

- `gcMarkRoots` 尾部新增 `msSchedMarkRoots(vm)`: 遍历 `allG`，跳过 `vm->g`（活 G 栈已由既有循环扫描），对每个 parked G:
  `gcMarkValueRange(ctx.stack, ctx.stackTop)`（FORWARD 模式原地修正——young 对象迁移后 parked 栈同步有效）、
  逐帧 `gcMarkObjField(&ctx.frames[i].defers)`、开放 upvalue 链逐节点 `gcMarkObjField`。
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

## 7. 测试计划

`tests/unit/test_sched.c`（任务书 §5.1 六项 + 四项补充）:

| 用例 | 验证 |
|------|------|
| `gLifecycle` | `msGNew` RUNNABLE → 入队 → 执行 → DEAD；非法迁移断言 |
| `runqFifo` | 投 3 假 G → 执行序 = 入队序 |
| `stealHalf` | 2 worker 不起线程: m0 投 4 → `msSchedSteal(m1)` 得 2、m0 余 2；空队偷 0 |
| `stackMigration` | 深递归 + 闭包捕获 upvalue 跨多次扩容后全部有效；`stackCap × 16 > 8KB` 证明确已增长 |
| `stackLimitCatchable` | `MS_STACK_MAX=65536` + `depth(100000)` + try/catch → 捕获、`hasError == false` |
| `multiGRoots` | 两假 G 各持 young 串 → `gcMinor` + `gcCollectAll` → 内容完好 |
| `workerCountEnv` | 未设 → min(cpu,8)；"2"→2；"0"/"abc"→缺省；"999"→64 |
| `deadlockDetect` | 全 WAITING → true；一个 RUNNABLE → false；`eventsPending > 0` → false |
| `workersConsistent` | 同一脚本在 1/2/4/8 worker 下输出逐字一致（真线程启停） |
| `startStopIdle` | Start → park → Stop 干净 join，重复 3 次 |

fixtures `tests/fixtures/sched/`: `deep_recursion.ms`（→ `100000`）、`stack_overflow.ms` + `.env`（`MS_STACK_MAX=65536`，捕获行）、
`main_g.ms`（闭包/类/生成器/异常/容器抽样）、`workers_4.ms` + `.env`（`MS_SCHED_WORKERS=4`，端到端 `.env` → 线程路径）。

回归门禁: 既有 201 项 ctest 全绿（语义零回归）；收尾 `--clean-first` 全新构建；本机 clang `-Wall -Wextra -Werror -Wshadow` 零告警；
ASan 由 CI `asan` 预设给出（本机 Windows 不支持，与 T027 口径一致如实记录）。

## 8. 风险与已知限制

- 每次 `msVmRun` 拉起 N-1 个线程再 join: 既有 ~200 fixture 与数百次 `runSrc` 单测各付一次线程创建/销毁（Windows 约 0.1ms/线程），
  可接受；`MS_SCHED_WORKERS=1` 可关。若 ctest 总时长显著上升，考虑仅在第二个 G 入队时惰性拉起（留后续）。
- 假 G 不进入 VM: 多 worker 路径只验证调度器自身（runq/窃取/park/stop），不验证并发执行字节码——后者需 per-worker 活寄存器（T029）。
- 原生 `args` 悬垂残留（裁决 8）: 原生内 push > 64 槽仍可触发；既有 201 项测试为网，彻底修复随 T033 C API 签名评估。
- ASan: 本机 Windows 不支持 sanitizer 构建；由 CI `asan` 预设（ubuntu）给出。
- 死锁退出码 2 的 `ms.c` 接线在 T028 无 .ms 用例可触达（无可等待事件源），仅 C 单测覆盖判定函数。
