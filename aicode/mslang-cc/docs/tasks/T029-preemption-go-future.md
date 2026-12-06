# T029 — 抢占与 go 语句/Future

- 阶段: P8 调度器（roadmap 期 8）
- 依赖: T028
- 规模: M
- 状态: 已完成（2026-12-07）——已合并至 main（merge commit `58cc17813`，开发分支已删除）；DoD 六项证据见 §4；实现 spec（含实现期裁决 1–23）: docs/superpowers/specs/2026-12-06-t029-preemption-go-future-design.md；实现计划：docs/superpowers/plans/2026-12-06-t029-preemption-go-future.md
- 设计文档: `docs/language/24-scheduler.md` §4 §7、`08-concurrency.md` §1 §5 §7 §8、`21-bytecode.md` §3.8 §6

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
- **`runtime` 经 `MS_RUNTIME_DEBUG` 非空门控**可 `import "runtime"`（仅 `cancel` / `goroutineStats`）；`MS_BG_WAIT_MS` → `backgroundWaitMs`（收尾截止；只约束最外层执行层的 G——嵌套层热循环的后台 G 不受其约束，见遗留 (b)）。
- **goroutineStats 埋点**: `msSchedStatsLine()`；`MS_VM_STATS` 新增 `sched:` 行（含平均时间片 µs = DoD"预算粒度 ~1ms（统计口径）"证据）。
- **最外层 `entry` 恒为 G 基底帧**（评审跟进）: 让出后重入时 `frameCount` 可能 > 1，若以当前 `frameCount` 为 entry，异常 unwind 会在重入深度处截断（外层帧的 catch / defer 被跳过）。
- **收尾截止限时等待 + 感知在途 G**（评审跟进）: 后台 G 被别的 worker 窃取后可能不发任何信号地"截止让出 → 重入队"弹跳；主循环收尾窗口内用 `msSchedWaitChangeMs` 限时等待，退出条件为"已过截止 ∨ 无 RUNNABLE 且无在途后台 G"；死锁报错在 `vmLock` 临界区内写。
- **在途 G 计入让出判定 + 释放后交接等待**（实现期发现）: worker 取走字节码 G 时即置 RUNNING、随后才取 `vmLock`；持有者只看 RUNNABLE 则被窃走的 G 饿死——`MsSched.vmWaiting`（等锁前自增、取锁后自减）> 0 即让出；且 SRWLock 非 FIFO，释放者须等取锁代际变化（他人已取到锁）再去找活，否则会抢在被唤醒的在途者之前。
- **即死即收在 `vmLock` 临界区内并 `memset` 清零 ctx**（实现期发现）: `msSchedMarkRoots` 无锁遍历含 DEAD 的 `allG`，ctx 的写入必须同在锁内且"指针 NULL ⇒ 计数 0"。
- **留帧而死的 G 先闭合开放 upvalue 再回收栈**（实现期发现）: 直写槽错误不 unwind 而留帧——`msVmCloseUpvalues(vm, vm->stack)` 后才回收，否则逃逸闭包经 upvalue 读已释放内存。

与 §2 原始设计的差异: 并发模型（"多线程真并行" → 单 mutator 时间片，真并行另立任务）；主 G 不再恒活于 VM（让出 / 挂起 / 结束均换出，`msSchedMain` 返回前换回）；cancel 注入点细化（"CHECK_SAFEPOINT 检查取消标记" → 预算耗尽的检查点，新 G 满预算起步）；`runtime` 暴露方式（env `MS_RUNTIME_DEBUG` 门控的内置模块）；go 入口采用 thunk 微 chunk 而非独立的 C 入口。

## 1. 目标与范围

实现协作式抢占（CHECK_SAFEPOINT 预算让出）、SPAWN 指令与 go 表达式（返回 Future）、异常跨 goroutine 隔离、Future 对象基础（state/result/err/waiters，await 消费归 T031）、`runtime.cancel` 语义与 `runtime.goroutineStats` 埋点。

不做：channel（T030）、async fn（T031）、runtime 模块对外（T036，本任务经调试开关/环境变量暴露）。

## 2. 实现要点

- 抢占（24 §4）：CHECK_SAFEPOINT 编译器插桩完整化（函数入口/回边/CALL 前，21 §6）；预算（~1ms 指令量）耗尽 → G 让出回 runq（RUNNING→RUNNABLE）；与 GC 状态字复用同一检查点（23 §6）。
- go 语句/表达式（08 §5、03 §8）：`go f(args)` / `go func(){...}()` 编译为 SPAWN——新 G（复制闭包环境引用）入调度器；go 是表达式，返回其 Future（await 即 join；弃置即发射后不管）。
- Future（24 §7）：`{state: PENDING/DONE/FAILED, result, err, waiters}`；G 正常结束 → result 填充 + 唤醒 waiters；uncaught 异常 → FAILED 存异常（08 §5：Future 内异常存入，await 时重抛）。
- 异常隔离（07 §5）：goroutine 内 uncaught 仅终止该 G、打印 traceback，不传播主协程；主协程 uncaught 异常终止程序退出码 1。
- 取消（08 §7）：`runtime.cancel(fut)` 对 go-Future 注入 CancelledError 到目标协程（在下一 safepoint 抛出）；对 async Future 无效（返回 false）——实现注入点 = CHECK_SAFEPOINT 检查取消标记。
- 公平性（24 §4）：同优先级 FIFO + 时间片；select 随机性归 T030。
- 主 G 退出策略（24 §4）：默认 0 不等；backgroundWaitMs 字段生效（环境变量 `MS_BG_WAIT_MS` 先行）。
- goroutineStats：各状态计数/runq 深度/窃取次数——`MS_VM_STATS` 输出行。

## 3. 涉及文件

新增: `src/sched/future.c/.h`、`src/vm/spawn.c`、`tests/unit/test_go_future.c`、`tests/fixtures/go/*.ms`
修改: `src/compiler/compiler.c`（CHECK_SAFEPOINT 插桩、go 编译）、`src/vm/vm.c`（预算让出/取消注入）、`src/sched/sched.c`（waiters 唤醒、退出策略）

## 4. 验收标准（DoD）

- [x] 长热循环不阻塞其他 G；预算粒度 ~1ms（统计口径）——`preemptInterleave`（两热循环 G 中点互见对方进度 > 0）、`yieldLetsQueuedGRun`、`singleGNeverYields`、`fixture_go_preempt`；时间片实测见验证口径（`sched:` 行 `slice_us`）
- [x] `go f()` 并发执行完成；await 最小形态先行接通（join）——`spawnResult`、`spawnCalleeKinds`（类 / native / 生成器 callee）、`fixture_go_basic`
- [x] goroutine 内 uncaught 打印 traceback 不影响主 G（退出码 0）——`uncaughtIsolated`、`fixture_go_isolation`（`.err` 针 = 宿主源码行，守护钩子已接）
- [x] Future FAILED：await 时重抛——`failedFutureReraise`（C 层经 globals 轮询 `state == FAILED` + 脚本层 catch）、`childArityErrorFails`、`fixture_go_failed_await`
- [x] cancel：go-Future 收到 CancelledError 可捕获；async-Future 返回 false——`cancelCaught`、`cancelUncaught`、`cancelAsyncFutureFalse`、`fixture_go_cancel`
- [x] 100 goroutine 压测：spawn 风暴 + 汇总计数正确——`spawnStorm`、`fixture_go_spawn_storm`（100 × go，Σi² = 328350）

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

### 5.2 ms fixtures

`tests/fixtures/go/`: `basic`（42）、`preempt`（`200000 200000`）、`spawn_storm`（328350）、`isolation`（`.env MS_BG_WAIT_MS=2000`；
stdout `main done`、`.err` 针 = 宿主 traceback 的源码行、退出码 0）、`failed_await`、`cancel`（`.env MS_RUNTIME_DEBUG=1`）；
`tests/fixtures/modules/go_await_init`（嵌套层 PENDING await → 退出码 1）。

conformance: `05-func-await-toplevel` 期望由编译错 3 改为运行错 1（`undefined name 'f'`）；`21-bc-01..05` 反汇编快照重跑（仅含函数与调用的
`21-bc-05` 变化）；既有 `test_compiler_basic`（精确指令序列断言）与 `fixture_vm-basic_trace_dump`（`--trace` 金样）随 CHECK_SAFEPOINT
插桩同步期望，严格度不变。

合计 ctest 215 = 基线 207 + `go_future` 1 + fixtures 7（conformance 80 / fixture 103 / unit 32）。

## 6. 风险与备注

- await 在 T031 才完整合法化；本任务 go 返回 Future 的消费以"join 等待"最小实现（顶层 await 走同一路径），语法合法性按 08 §5（顶层 await 合法）先行放开顶层一处。
- 数据竞争立场（08 §8）：spawn_storm 用独立 G 累加各自结果再汇总，避免依赖未定义共享写。

**验证口径（2026-12-07，如实记录）**

- 已通过（本机 Debug / Windows，Intel Core i9-14900HX、24 核 / 32 逻辑处理器）: `cl` 全新构建（`--clean-first`）零告警；全量 ctest 215/215 三配置——缺省 12.0s、`MS_SCHED_WORKERS=1` 11.2s、`=2` + `MS_GC_YOUNG_KB=4` 13.2s。
- clang 门禁: 本机 clang 18.1.8（GNU 前端 + MSVC ABI，无 sanitizer）复用同一 `build/` 全新构建，`-Wall -Wextra -Werror -Wshadow` 零告警，215/215（12.0s；computed-goto 分发形态）；切回 `cl` 后全新构建零告警、215/215（13.3s）。格式化提交之后的最终树复跑一遍，结果相同。
- 格式门禁（CI `format` 作业口径，基线 `4d67c4e9a`）: 5 个新文件归零（格式化前 `future.h` 2 / `future.c` 0 / `spawn.h` 0 / `spawn.c` 1 / `test_go_future.c` 6）；18 个既有文件中 **17 个不高于基线**（计划脚本口径 base → now: `sched.h` 0 → 0、`sched.c` 0 → 0、`worker.c` 0 → 0、`vm.h` 22 → 22、`errors.c` 8 → 8、`value.c` 34 → 34、`compiler.c` 47 → 47、`chunk.c` 96 → 96、`opcodes.h` 3 → 3、`plat_term.c` 2 → 2、`ms.c` 6 → 5，其余 6 个 0 → 0）。其中 6 个曾回退（`sched.h` 0 → 19、`sched.c` 0 → 5、`worker.c` 0 → 5、`vm.c` 2761 → 2819、`compiler.c` 47 → 48、`ms.c` 6 → 9），手工应用落在 T029 新增 / 改动行上的 hunk 后回到（`ms.c` 低于）基线；`sched.h` 另有 3 个未改动行（`eventsPending` / `deadlock` / `stackMaxBytes`）的尾注释随 T029 新增计数字段所在的对齐块左移 3 列（clang-format 只接受该块的自然列）。格式化仅动注释与空白: 9 个文件去注释、去空白（含 `\` 续行拼接）后与前一提交逐字节一致（`c2544f1de`）。
- **`vm.c` 高于基线 +54**（2761 → 2815；严格诊断数 2623 → 2674，+51）: 全部落在 `OPCODE` 分发区与 `dispatchExit` 块——clang-format 的整文件输出会把该区整体去缩进，区内每一行均被判违规（T027 的 "+7 已裁决接受"、T028 的 "+40" 为同一伪影）。T029 新增 / 改动行里与 clang-format 输出 `diff -w` 有差异的仅 3 处（`msFutureInit` 尾注释对齐、`msVmRunFrames` 入口注释折行、`SET_HANDLER(OP_SPAWN / OP_AWAIT)` 尾注释对齐），已修；修后 T029 行与 clang-format 输出 `diff -w` 零差异，基线行未重排。
- **格式度量补充**（T028 三坑之外）: 计划脚本按 `error:` 行计数，而 `clang-format --dry-run` 的每条诊断还会回显违规源码行，源码里的 `RuntimeError:` 同样命中（PowerShell `-match` 不区分大小写）——`vm.c` 的绝对值因此多计 138（基线）/ 141（现在）行。base 与 now 同口径、差值可比；引用绝对数时宜用严格诊断数（仅计 `文件:行:列: error:` 行，18 文件合计 2840 → 2890）。
- 稳定性: `go_future` / `sched` / `shape_ic` / `gc_mark` 各 30 轮（6 轮 × 30）、`go` fixtures 20 轮（3 轮 × 20）`--repeat until-fail` 0 失败 0 超时（格式化前的树与最终树均含）。
- 时间片粒度（统计口径）: `fixture_go_preempt` 下 `MS_VM_STATS=1` 的 `sched:` 行 `slice_us=231–247`（最终 `cl` Debug 构建，11 次，均值 ≈238；`yields` 393–400）。即一个预算周期（1000 次 `CHECK_SAFEPOINT`，`MS_SAFEPOINT_BUDGET`）在本机 Debug MSVC 下实测 ≈ 0.24ms——比 §4 DoD 的"~1ms"目标细约 4 倍（粒度更细，对"不阻塞其他 G"只会更有利；预算常量保留 1000，`sched.h` 的注释已按实测改写）。
- ASan + UBSan（本机手工配置，T028 口径）: 全量 215/215（53.5s）、`=2` + `MS_GC_YOUNG_KB=4` 215/215（59.1s）、`MS_GC_STRESS=1` 子集 8/8（21.8s），0 份报告（三份 `LastTest.log` 中 `AddressSanitizer` / `UndefinedBehaviorSanitizer` / `runtime error:` 标记均为 0）；格式化前的树与最终树各跑一遍，结果相同。
- 整体终审（合并前，范围 `4d67c4e9a..983342aad`）独立复验: `--clean-first` 全新构建零告警；全量 215/215（缺省 12.3–13.7s、`MS_SCHED_WORKERS=1`、`=2` + `MS_GC_YOUNG_KB=4`）；`preemptInterleave` × 30 与 `go` fixtures 7 × 20 零失败；56/56 改动文件文本卫生合格、31/31 提交信息合规、`src` / `tools` 无调试残留。结论: 无代码缺陷；1 项 Important 为遗留 (b) 的收尾边界（已实证并补记），Minor 为 spec §6 两处笔误（已订正）与遗留 (r)。
- 未验证: Linux / macOS 构建（含 POSIX 分支的 `platCondTimedWait`）；Release 构建时长；死锁报错路径的端到端（T030）。

## 遗留与须知（2026-12-07）

- (a) **多 mutator 真并行未做**（本任务裁决）: per-worker 活寄存器、多 mutator STW 握手、nursery 分区、共享结构加锁、`MsValue` 槽原子性——另立任务；届时 `vmLock` 退化为局部锁，时间片让出机制保留。
- (b) **嵌套层不可抢占 / 不可挂起**: 原生回调、模块 init、生成器恢复内的热循环返回最外层前不让出；嵌套层 PENDING await 报 RuntimeError（`fixture_modules_go_await_init`）——T031 解除。**`MS_BG_WAIT_MS` 对这类后台 G 不构成上限**（终审发现，已实证）: 该 G 持 `vmLock` 直至返回最外层——被主循环自己取到时在 `msWorkerRun` 内不返回，在别的 worker 上时过截止后的收尾卡在 `msSchedStop` 的 join（`restoreMainG` 亦需该锁）；两种情况 `msSchedMain` 都不返回。`MS_BG_WAIT_MS=200` 下 `go func() { [1].map(func(x) { while true { } return x }) }()` 8 秒仍未退出（同一循环置于函数体最外层时 ≈280ms 退出）。需要上限的脚本须在目标 G 进入嵌套层**之前** `runtime.cancel`（取消判定先于层级判定，嵌套层同样投递——同脚本加 `runtime.cancel(j)` 后 ≈120ms 退出；进入之后再发已不可能，没有 G 能取得 `vmLock`）。
- (c) **取消不唤醒 WAITING 的 G**，投递有 ≤ 一个预算周期的延迟——唤醒式取消随 T030 票据撤销。协作式取消: 直线短代码（无 ≥ 一个预算周期的循环）的 G 可能在投递前正常结束，`runtime.cancel` 返回 `true` 并不保证生效。
- (d) **Future 仅最小形态**: 无 `.then/.catch/all/race`；失败 Future 在 G 死亡时即时打印（无收尾扫描表）——T031。
- (e) **`runtime` 为调试面**（`MS_RUNTIME_DEBUG` 门控）——T036 公开并移除门控。
- (f) **trace 项解析有两份**: `msVmPrintUncaught`（VM 层缺省形态）与 `tools/ms.c` 的彩色形态——后续可统一到 VM 层。
- (g) **POSIX `platCondTimedWait` 以 `CLOCK_REALTIME` 计时**（条件变量缺省 condattr）：系统时钟回拨会让单次等待睡过头、截止迟到
  （前拨无害——循环按单调钟复核）。本机未编译该分支；Linux 门禁前可改 `pthread_condattr_setclock(CLOCK_MONOTONIC)`。
- (h) **收尾截止至多被越过"一轮循环"的时长**（`waitMs` 取自本轮开头的时刻；信息级，不影响"不早于截止退出"）。
- (i) **`failDeadlock` 报错路径无端到端覆盖**: T029 脚本层不可达（主 G 已死且无可运行时循环先于死锁判定退出）——T030 的 `deadlock.ms` 接入。
- (j) **主 G `await` 一个永不结束的子 G = 进程不退出**（与 Go 一致: 对方在跑不算死锁）——`MS_BG_WAIT_MS` 只在主 G 结束后起算；需要超时的脚本归 T032 timers。子 G 若卡在嵌套层热循环，主 G 结束后 `MS_BG_WAIT_MS` 同样不构成上限（见 (b)）。
- (k) **Future settle 不发信号**，依赖"settle 只发生在目标 G 死亡路径 ⇒ `msWorkerRun` 随后 broadcast"这一不变式（`future.c` 已注明）——T031 的 `.then` / 回调链若引入非死亡的 settle 路径，必须自带唤醒。
- (l) **`OP_SPAWN` 布局变更未再 bump `MS_COMPILER_VERSION`**: 版本 2 为本分支引入，无"版本 2 但不含 SPAWN/AWAIT"的已发布产物；"新编译器产物 + 旧二进制"的前向不兼容不在版本号拦截范围。
- (m) **匿名函数帧在 traceback 里函数名为空**（`at  (file:line)`）: T023 既有行为（匿名 chunk 的 `nameLen == 0`），非 T029 引入；go 入口 thunk 帧则显示为 `at go (file:line)`。可作为后续打磨项（`<anonymous>` 占位）。
- (n) **traceback 的源码行 `^` 指示假定错误发生在入口文件**（T023 遗留的单文件假设）: 被导入模块里的错误会按"入口源码 × 最内层帧行号"打印错位的源码行（如 `modules/go_await_init` 指向入口文件第 3 行）。
- (o) **T031 引入函数级 await 后的 traceback 扇出**: ruling 10 下每一层失败 Future 都打印一份完整 traceback——语义正确，届时复核用户体验（同一底层错误 N 份 trace）。
- (p) **新 G 以满预算起步的副作用**: 所有新建 G（不限于 `go`）的首次让出 / 取消 / 截止判定点在约一个预算周期之后（设计目标 ~1ms；本机 Debug MSVC 实测 ≈ 0.24ms，见验证口径）——首时间片上限随之变为"一个预算 + 入口前的直线代码"；与主 G 自 `msVmInit` 起的行为一致。
- (q) **`finishBytecodeG` 内两处冗余判空**（顶部已按 `g->future == NULL` 早退）: 无行为影响，留待 T031 改动该函数时顺手清理。
- (r) **`OP_SPAWN` 分配失败路径未同步 `frame->ip`**（终审发现）: `failOom` 物化异常时 `msExcAttachTrace` 按顶帧的旧 `ip` 定行，`trace[0]` 的行号可能是函数入口或最近一次调用处而非 `go` 所在行；`errLine`、错误类型与 catch / unwind 均正确（`errLine` 由处理器显式赋值）。仅堆分配失败时可达；修法一行（同 `OP_AWAIT` FAILED 分支的 `frame->ip = ip`），但仓库无 OOM 注入钩子、补测须先建设施——并入 T031（与 (q) 一并清理）。
