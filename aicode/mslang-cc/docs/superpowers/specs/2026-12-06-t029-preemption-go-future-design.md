# T029 抢占与 go 语句/Future 设计（spec）

- 日期: 2026-12-06
- 任务: T029（docs/tasks/T029-preemption-go-future.md）
- 设计输入: docs/language/24-scheduler.md §4 §7 §9、08-concurrency.md §1 §5 §7 §8 §9、21-bytecode.md §3.8 §6、
  07-errors.md §3、03-expressions.md §8、23-gc.md §6
- 状态: 已获用户批准（2026-12-06）——并发模型采用**单 mutator + 时间片**（方案 A），真并行另立任务
- 前置: T028（调度器骨架与可增长栈；ctest 207/207 基线）

## 1. 目标与实现期裁决

目标: 协作式抢占（CHECK_SAFEPOINT 预算让出）、SPAWN 与 `go` 表达式（返回 Future）、异常跨 goroutine 隔离、
Future 对象基础（state/result/err/waiters；await 最小形态 = join）、`runtime.cancel` 语义、`goroutineStats` 埋点、
`MS_BG_WAIT_MS` 退出策略。本任务内全部 DoD 均可在单 mutator 下验证。

实现期裁决（覆盖设计文档/任务书字面表述之处）:

- **（1）并发模型 = 单 mutator + 时间片**: 调度器级 `MsSched.vmLock`——同一时刻至多一个 worker 执行字节码；
  预算耗尽即让出（RUNNING → RUNNABLE），任一 worker 可接续。GC 核心零改动（young bump / STW minor / major 握手 /
  写屏障 / intern / 全局表 / IC 维持单 mutator 前提）。08 §1"多线程真并行"与 23 §10 的 per-worker nursery、
  T028 spec §6 的分区方案、T028 遗留 (j) 的 `vm->out` / stats 并发化，**整体移交"多 mutator 真并行"后续任务**
  （需 per-worker 活寄存器约 1000+ 处调用点改造、多 mutator STW 握手、nursery 分区、共享结构加锁；Windows 无 TSan）。
- **（2）寄存器换入换出扩容**: `hasError / errMsg / errLine / curExc / callDepth` 纳入 `MsGCtx`，随 `msGEnter` /
  `msGLeave` 按 G 换入换出——141 / 102 / 442 处调用点零改动；parked G 的 `curExc` 进 GC root 集。T028 遗留 (j) 的
  `callDepth` 共享计数由此消除（T028 遗留 (d) 的跨线程读由 (3) 的锁序覆盖）。
- **（3）锁序**: `vmLock` → {GC 锁, `sched.mu`} → runq 锁；无反向路径。字节码 G 的 enter / leave / 执行 / GC 枚举 /
  错误槽读写只在持 `vmLock` 的线程进行；假 G（`fn != NULL`）不取 `vmLock`（T028 测试语义不变）。
- **（4）主 G 不再"永不换出"**: 让出 / 挂起 / 结束均换出；`msSchedMain` 返回前换回主 G（`vm->g == mainG`），
  宿主 run 后读 `vm.hasError / errMsg / stackCap` 的行为不变。主 G 可被其他 worker 经窃取接续（GIL 保证正确）。
- **（5）CHECK_SAFEPOINT 发射点**: 函数入口、循环头（for 三式 / for-in / while / 推导式；每轮一次，`continue`
  路径必经）、脚本层调用表达式的 `CALL` / `CALL_METHOD` 之前（编译器生成的推导式 `append` / `add` 调用紧随循环头检查点，
  不重复发射）。既有 `gcSafepoint`（反向 JMP / FOR_ITER）位置不动。
- **（6）让出条件**: 预算（`MS_SAFEPOINT_BUDGET` = 1000）耗尽 ∧（其他 G RUNNABLE ∨ 停机 ∨ 后台收尾截止已过）∧
  `runDepth == 1`。单 G 时零让出——既有 207 项语义不变。嵌套执行层（原生回调 / 模块 init / 生成器恢复 / `__init__`）
  内的热循环不可抢占，返回最外层后再生效（嵌套 C 栈无法安全回卷）。
- **（7）go 入口 = thunk 帧**: 子 G 的入口帧执行微 chunk `[CALL argc flags][RETURN]`，复用既有 OP_CALL 全部分支
  （脚本函数 / 闭包 / bound / native / 类实例化 / `__call__` / 生成器），调用逻辑零重复；实参错误在子 G 内以
  ArgumentError 失败。thunk 的 trace 帧为 `at go (file:line)`（spawn 点）。
- **（8）Future = `MS_OBJ_FUTURE` 堆对象**（类型 tag 已有）`{state, kind, result, err, g, waiters}`；
  `g->future` 作 GC root——脚本弃置 Future 后子 G 仍可安全完成；G 死亡时置 NULL。`type()` 名 `future`，str `<future>`。
- **（9）await 最小形态**（join）: DONE → 结果；FAILED → 重抛同一异常实例（trace 保留）；非 Future → 原值
  （08 §4 容错）；PENDING → 最外层挂起（RUNNING → WAITING，入 waiters，`frame->ip` 指回 AWAIT，恢复后重执行——幂等）。
  **嵌套层 PENDING → RuntimeError**（T031 解除）：嵌套层若泵调度器，子 G 会在模块 init 半途 import 同一模块。
  `.then/.catch/all/race`、async Future 归 T031。
- **（10）异常隔离**（07 §3）: 后台 G uncaught → 死亡时**立即**经钩子打印 traceback + Future FAILED(err)；退出码不受影响。
  钩子 `vm->onUncaught(vm, ud)`——`ms.c` 复用其既有彩色打印；无钩子时 `msVmPrintUncaught` 打印到 stderr。
  主 G uncaught → 退出码 1（不变）。失败 Future 被 await 时再次重抛（两条 traceback 属预期）。
- **（11）cancel**（08 §7）: PENDING 的 go-Future → 置目标 G 取消标记返回 `true`；async-Future / 已完成 → `false`；
  非 Future → TypeError。**投递点 = 目标 G 下一预算耗尽的 CHECK_SAFEPOINT**（≤ ~1000 个 safepoint，故
  `try { while … }` 可捕获 CancelledError）。**新 G 以满预算起步**（同主 G——实现期发现: ctx 全零 ⇒ 预算 0 ⇒ 函数入口的首个
  检查点即判定，先于函数体内的 `try`，刚 spawn 即被取消的 G 只会 uncaught），首个判定点落在函数体入 try 之后的循环检查点；
  直线短代码的 G 可能在投递前正常结束（协作式取消的既定语义）。不唤醒 WAITING 的 G（唤醒式取消随 T030 票据撤销）。
- **（12）`runtime` 经环境变量暴露**: `MS_RUNTIME_DEBUG` 非空时 `import "runtime"` 可用，仅 `cancel(fut)`、
  `goroutineStats()`（返回一行 string）；对外模块归 T036。
- **（13）`MS_BG_WAIT_MS`**（十进制 ms；≤ 0 / 非法 = 0）→ `sched->backgroundWaitMs`：主 G 结束后至多等 N ms
  （后台 G 全部结束则提前返回）；截止后运行中的 G 在下一检查点让出，由主循环收口。T028 `backgroundWaitPolicy`
  行为不变（在途假 G 仍经 join 跑完）。**边界**（终审补充，已实证）: 让出只发生在最外层执行层（裁决 6）——嵌套层热循环的
  后台 G 不受该上限约束（它持 `vmLock` 直至返回最外层，`msSchedMain` 不返回），须在其进入嵌套层之前 `runtime.cancel`（取消判定先于层级判定）。
- **（14）goroutineStats 埋点**: `msSchedStatsLine()` 生成一行文本；`MS_VM_STATS` 新增 `sched:` 行（各状态计数 /
  runq 深度 / 窃取 / spawn / 让出 / 平均时间片 µs）——即 DoD"预算粒度 ~1ms（统计口径）"的证据。
- **（15）T028 遗留 (c) 即死即收**: 非主 G 结束即释放栈 / 帧 / try 缓冲与 thunk（主 G 保留——宿主读 `stackCap`）；
  DEAD G 结构体仍留 `allG`（T028 计数类单测依赖）。
- **（16）版本与快照**: `MS_COMPILER_VERSION` 1 → 2（SPAWN 操作数变更，T025"改指令编码必须 bump"）；`.bc` 快照重跑
  （实际仅含函数与调用的 `21-bc-05` 变化）；`test_compiler_basic.c` 精确指令序列断言与 `trace_dump.out` 金样随插桩同步（严格度不变）；
  conformance `05-func-await-toplevel` 期望由"编译错 3"改为"运行错 1 + `undefined name 'f'`"。`OP_SPAWN` 布局变更（Task 2）不再 bump:
  版本 2 是本分支 Task 1 才引入的，不存在"版本 2 但不含 SPAWN / AWAIT"的已发布产物。
- **（17）G 的结束判定 = 入口帧弹出 ∨ 错误槽已置**（实现期发现）: 直写槽错误（`OP_INHERIT_INIT` 的 SyntaxError 等）只置
  `hasError`、不 unwind 而留帧返回——若按"帧未弹尽"误判为让出，会入队 → 取走 → PRE_DISPATCH 见错即退 → 再入队而死循环；
  让出 / 挂起路径经 PRE_DISPATCH 把关必无错误，故"带错误返回"恒为结束（T028 `msWorkerRun` 无条件置 DEAD 的语义保持）。
- **（18）结束收尾只管带 Future 的后台 G**: 主 G 的 uncaught 物化与打印属宿主（`msVmRun` 返回后读错误槽；`ms.c` 按 `errMsg`
  前缀 `SyntaxError:` 路由退出码 3）——worker 侧不得改写主 G 的错误槽。
- **（19）最外层 `entry` 恒为 G 基底帧**（实现期发现）: `msVmRunFrames` 在 `runDepth == 1` 时以 1 为 entry——让出后重入时
  `frameCount` 可能 > 1，若以当前 `frameCount` 为 entry，异常 unwind 会在重入深度处截断（外层帧的 catch / defer 被跳过），
  且每弹一帧都多一次调度往返。
- **（20）收尾截止须限时等待并感知在途 G**（实现期发现）: 主 G 结束的 broadcast 唤醒空闲 worker 窃取后台 G；截止过后该 G 在别的
  线程上"让出 → 全局重入队 → 再取走"弹跳而不发任何信号。主循环在收尾窗口内用 `msSchedWaitChangeMs`（`platCondTimedWait`）限时等待，
  退出条件为"已过截止 ∨ 无 RUNNABLE 且无在途（RUNNING）后台 G"；死锁报错在 `vmLock` 临界区内写。
- **（21）在途 G 计入让出判定**（实现期发现）: worker 取走字节码 G 时即置 RUNNING（T028 语义，park 谓词依赖"RUNNABLE = 已入队与在途
  一视同仁"），随后才取 `vmLock`；持有者若只看 RUNNABLE，被窃走到途的 G 永远轮不到（缺省 worker 数下 `preemptInterleave` ≈90% 失败）。
  修法: `MsSched.vmWaiting`——worker 等锁前自增、取锁后自减，持有者在检查点见其 > 0 即让出。落选: "取到锁才置 RUNNING"（在途期间空闲
  worker 的 park 谓词恒真 → 自旋）。
- **（21b）释放后交接等待**（实现期发现，(21) 的另一半）: SRWLock 非 FIFO——让出的持有者释放后若立刻再取锁，会抢在被唤醒的在途者之前
  （实测同一 worker 连续重取 16–192 个时间片、在途 G 首次取到锁晚 103ms）。`runBytecodeG` 在持锁期间读在途数，释放后等取锁代际
  `vmLockEpoch` 变化（已有他人取到锁）再去找活，至多 1000 次 `platThreadYield`（有界，超限按原行为继续）。
- **（22）即死即收在 `vmLock` 临界区内**（实现期发现）: `msSchedMarkRoots` 无锁遍历 `allG`（含 DEAD G），以"ctx 写入同在 vmLock 内"为
  前提；回收须在 `runBytecodeG` 的 `msGLeave` 之后、解锁之前完成，且 `memset` 清零整个 ctx（DEAD G 仍在 `allG`: 指针置 NULL 的同时
  计数须归零，否则 root 枚举解引用 NULL）。
- **（23）留帧而死的 G 先闭合其开放 upvalue**（实现期发现，(17) 与 (22) 的组合）: 直写槽错误不 unwind 而留帧——帧上仍开放的
  upvalue（`location` 指向本 G 栈槽，可能已被逃逸闭包 / 别的 G 共享）在栈缓冲回收后悬垂。回收前、仍在换入态时
  `msVmCloseUpvalues(vm, vm->stack)` 闭合该 G 链上的全部 upvalue（值留 `closed`，与 unwind 逐帧闭合语义一致）。

明确不做: channel / select（T030）、async fn 与 Future 完整消费链（T031）、runtime 公开模块（T036）、唤醒式取消、
timers / netpoller（T032）、多 mutator 真并行（后续任务）。

## 2. 结构与不变式

```
MsGCtx     += hasError · errMsg[240] · errLine · curExc · callDepth     （裁决 2）
MsG        += future: MsObjFuture*（GC root）· thunk: MsSpawnThunk* · runDepth · cancel: PlatAtomic
MsSched    += vmLock: PlatMutex · vmWaiting: PlatAtomic（在途 worker 数）· bgDeadline: PlatAtomic（ms；-1 = 未起算）
            · spawnCount / yieldCount / sliceCount / sliceNs（统计；vmLock 下写）
MsVM       += onUncaught(vm, ud) · hostUd
MsObjFuture { head · state · kind · result · err · g: MsG* · waiters: MsG** + count/cap }
MsSpawnThunk { chunk: Chunk · code[4] · lines[1] }                       （vm/spawn.h）
```

新增文件: `src/sched/future.{c,h}`（Future 对象、complete / fail / park / cancel、stats 行）、`src/vm/spawn.{c,h}`
（thunk 与 `msVmSpawn`）；`runtime` 两个 native 落 `src/module/builtin_libs.c`（与 `math` 同表）。

不变式:

- 字节码 G 的 enter / leave / 执行 / GC 枚举（`gcMarkRoots → msSchedMarkRoots`）/ 错误槽读写，全在持 `vmLock` 的线程；
  `msGNew` 的调用方为 mutator（SPAWN）或调度器未启动时（单测 / 宿主）。
- 让出 / 挂起仅发生在 `runDepth == 1`；嵌套层的 CHECK_SAFEPOINT 只做取消注入（异常沿嵌套层正常 unwind）。
- `MsVM` 错误槽恒属于 `vm->g`；`msSchedMain` 返回前主 G 必已换回。
- RUNNING 期间 `g->ctx` 全零（T028 不变式延续，新增字段同在 memset 面）；`g->future` 对全部 G 标记，G 死亡即置 NULL。
- Future 状态单向 PENDING → DONE | FAILED；完成方（子 G 死亡时所在 worker，持 `vmLock`、G 仍换入）置结果、
  唤醒全部 waiters（WAITING → RUNNABLE，入完成者本地 runq 尾）、释放 waiters 数组。
- T028 契约不变: `MsVM` 不得按值拷贝 / 移动；每 VM 恰一次 `msVmRun`；假 G 不进入 VM。

## 3. 执行模型

### 3.1 worker 运行一个 G（`msWorkerRun`，字节码 G）

```
vmWaiting++ → lock(vmLock) → vmWaiting-- → RUNNING → msGEnter → msVmRunFrames
  frameCount == 0 ∨ 错误槽已置 → 结束: hasError? → 钩子打印 traceback + Future FAILED(curExc) : Future DONE(stack[0])
                    非主 G: 释放 ctx 缓冲与 thunk、memset ctx、future = NULL（即死即收）；主 G 不经收尾（裁决 18）
  state == RUNNING → 让出: RUNNABLE + 入全局 runq 尾（不唤醒）
  state == WAITING → await 挂起: 无事（已在 future->waiters）
  →［结束的非主 G 若仍有开放 upvalue：全部闭合（裁决 23）］→ msGLeave →［结束的非主 G 在此回收，仍在 vmLock 内——裁决 22］
  → unlock →［有在途者则等他人取到锁（裁决 21b）］；结束时 completedCount++ + broadcast
```

- 让出点 = CHECK_SAFEPOINT 处理器：`frame->ip = ip` 后 `goto dispatchExit`（无错误）；恢复即重入 `msVmRunFrames`。
- 挂起点 = OP_AWAIT：`frame->ip = instrOff`（恢复后重执行 AWAIT，对两种终态幂等）。
- 入队: SPAWN 与 waiter 唤醒入 owner / 完成者**本地 runq**（不唤醒其他 worker）；**让出的 G 经 `msSchedDefer` 入全局
  runq 尾且不唤醒**——`findWork` 本地优先，若回本地尾，全局队列里的 G（T032 定时器唤醒等）会被反复让出的热循环
  G 饿死（Go 同款: 被抢占的 G 入全局队列）。其他 worker 经全局队列 / 窃取参与，正确性由 `vmLock` 与 per-G 状态保证。
- 时间片计时: 字节码 G 的 enter → leave 计入 `sliceNs / sliceCount`。

### 3.2 safepoint（`msSchedSafePoint` → `MS_SP_RUN | MS_SP_YIELD | MS_SP_CANCEL`）

```
cancel 标记置位 → 清标记，CANCEL（处理器以 RUNTIME_ERROR 抛 CancelledError 并 unwind；任何 runDepth）
runDepth != 1  → RUN（嵌套层不可让出）
backgroundWaitMs > 0 ∧ bgDeadline ≥ 0 ∧ now ≥ bgDeadline → YIELD（收尾截止）
vmWaiting > 0（有 worker 已取走 G、正等 vmLock）→ YIELD（裁决 21）
stop ∨ 存在 RUNNABLE 的 G → YIELD；否则 RUN
```

每条 CHECK_SAFEPOINT 仅"递减 + 判零"；上表只在预算耗尽时求值一次（`mu` 内一次判定）。GC 握手仍在既有
`gcSafepoint`（反向 JMP / FOR_ITER），位置不变。

### 3.3 主循环与退出策略（`msSchedMain`）

- start → `msWorkerRun(m0, mainG)` → 循环 { 主 G DEAD 且 `bg ≤ 0` → 退出；`bg > 0`: 起算 `bgDeadline`，已过截止 ∨（无 RUNNABLE ∧
  无在途后台 G）→ 退出，否则 findWork → 运行 / 落空则死锁判定否则 `msSchedWaitChange`（收尾窗口内用限时变体）} → stop → **换回主 G**。
- 死锁报错 `failDeadlock`: 持 `vmLock` 换回主 G 后在临界区内写错误槽。
- `MS_BG_WAIT_MS` 在 `msSchedInit` 解析一次；T028 的 in-flight 假 G 仍经 `msSchedStop` 的 join 跑完。

## 4. 编译器与 VM 指令

- `AST_GO`: 操作数必须是 `AST_CALL`（否则编译错 `'go' requires a call expression`，占位 `LOAD_NIL`）；callee 经
  `compileExpr`（成员调用走 `GET_ATTR` 物化 bound，`super.m(...)` 亦然），实参依序，`OP_SPAWN <u8 argc> <u8 flags>`
  （flags 同 CALL: bit0 = 末位 `*` 展开）。`OP_SPAWN` 布局 `OPL_NONE` → `OPL_U8_U8`；disasm 的 flags 呈现同 CALL。
- `AST_AWAIT`: 操作数 + `OP_AWAIT`。binder 既有约束不变（普通函数内 await = MSE1019；模块顶层合法）。
- 三处 `OP_CHECK_SAFEPOINT`（裁决 5）；peephole 只涉 NOP / JMP，无需改。编译器版本 bump（裁决 16）。
- `OP_SPAWN` → `msVmSpawn(vm, argc, flags, frame->chunk, line)`: ① 建 Future（父栈窗口 `[callee, a1..an]` 仍为 root）
  → ② 建子 G（`g->future`、`fut->g` 互指）→ ③ `msGEnter(子)`: 压入窗口值 + thunk 帧 → `msGLeave` → ④ 父栈窗口替换为
  Future（栈槽直写，无屏障）→ ⑤ 入 owner 本地 runq。①② 的 OOM 在**父** G 收口为 RuntimeError（可 catch）；
  ③ 内子 G 栈溢出落在子 G 自己的错误槽（子 G 首次运行即 FAILED）。
- `OP_AWAIT`: 裁决 9；FAILED 重抛走 `msVmRaise(vm, &fut->err)` + unwind-resume（trace 首抛已挂即保留）。
- `OP_CHECK_SAFEPOINT`: `--budget <= 0` → 重置 → `msSchedSafePoint`: YIELD → `frame->ip = ip; goto dispatchExit`；
  CANCEL → `RUNTIME_ERROR("CancelledError: goroutine cancelled")`。
- `OP_RETURN` 的 `frameCount == 0` 分支: 非主 G 把返回值留在 `stack[0]`（`stackTop = 1`，交 Future 前为栈 root）；
  主 G 行为不变（返回值弃置、栈归零）。
- `msVmRunFrames`: 入口 `g->runDepth++`、出口 `--`。thunk chunk: `name = "go"`、`file` 借父 chunk、行号表单条
  `{0, spawnLine}`、`nIcSlots = localCount = 0`。

## 5. Future / await / cancel / runtime

```c
typedef enum MsFutureState { MS_FUT_PENDING = 0, MS_FUT_DONE, MS_FUT_FAILED } MsFutureState;
typedef enum MsFutureKind { MS_FUT_KIND_GO, MS_FUT_KIND_ASYNC } MsFutureKind;  // cancel 仅对 GO 生效
typedef struct MsObjFuture {
  MsObj head;
  ms_u8 state, kind;
  MsValue result;   // DONE: 返回值
  MsValue err;      // FAILED: 异常实例
  MsG* g;           // GO: 目标 G（state 离开 PENDING 后不再解引用）
  MsG** waiters;    // WAITING 的 G（FIFO）；完成即释放
  int32_t waiterCount, waiterCap;
} MsObjFuture;

MsObjFuture* msFutureNew(MsVM* vm, MsFutureKind kind);                     // NULL = OOM（不置槽，调用方收口）
bool msIsFuture(const MsValue* v);
void msFutureComplete(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* result);  // DONE + 唤醒；调用方持 vmLock
void msFutureFail(MsVM* vm, MsM* m, MsObjFuture* fut, const MsValue* err);         // FAILED + 唤醒；同上
void msFuturePark(MsVM* vm, MsObjFuture* fut);            // 当前 G 入 waiters + WAITING（28 §4: 动态数组断言式增长）
void msSchedDefer(MsSched* s, MsG* g);                    // 让出的 G 入全局 runq 尾（不唤醒）
bool msFutureCancel(MsVM* vm, const MsValue* v);          // true = 已标记；false = 不可取消或非 Future（后者置 TypeError 槽）
int32_t msSchedStatsLine(MsSched* s, char* buf, int32_t cap);  // "sched: runnable=… running=… waiting=… sleeping=…
                                                             //   dead=… runq=… steals=… spawned=… yields=… slice_us=…"
```

- GC: `gcSetMarkFn(MS_OBJ_FUTURE, …)` 标 `result / err`；`gcSetFreeFn` 释放 `waiters`（未完成即被回收的 Future）。
  `msSchedMarkRoots` 对全部 G 追加 `gcMarkObjField(&g->future)`、对 parked G 追加 `gcMarkSlot(&ctx.curExc)`。
- 值写入 Future 槽经 `msWriteBarrier`（宿主可晋升 old）。
- 钩子: `vm->onUncaught` 为 NULL 时 `msVmPrintUncaught(vm, stderr)`——首行 errMsg，其后 `Traceback (most recent call
  last):` + 各帧 `  at fn (file:line)`；`ms.c` 注册钩子复用 `printUncaught`（彩色 + 源码行 ^）。
- `runtime`（`MS_RUNTIME_DEBUG` 非空）: `cancel(fut) -> bool`、`goroutineStats() -> string`；未开启时 `import "runtime"`
  走既有路径 → `ImportError: module not found: runtime`。

## 6. 测试计划（计划落地面；实现后以实际用例名回填）

`tests/unit/test_go_future.c`（ctest `go_future`）:

| 用例 | 验证 |
|------|------|
| `yieldLetsQueuedGRun` | 单 worker + 预入队假 G: 主 G 热循环让出，假 G 先于"main done"执行（让出机制） |
| `singleGNeverYields` | 单 G 长循环: `yieldCount == 0`（既有语义不变） |
| `perGErrorSlots` | 两 G 各自 raise / 捕获互不串扰；parked G 的 curExc 跨 GC 保活 |
| `spawnResult` | `go func(){…}()` 返回值经 await 取回；`type()` = future；重复 await 同值 |
| `spawnStorm` | 100 × go 各自累加后汇总 = 328350（确定性） |
| `preemptInterleave` | 两热循环 G（各自写己方计数、中点读对方）: 对方进度 > 0；让出计数 > 0（缺省 worker 数，含在途路径——裁决 21） |
| `awaitNonFuture` | `await 42` → 42 |
| `uncaughtIsolated` | G 内 throw: 钩子捕获 traceback 含 "ValueError: boom" / "Traceback"；主 G 续跑、`hasError == false` |
| `failedFutureReraise` | try { await 失败 Future } catch 得异常文本；C 层经 globals 轮询 `state == FAILED` |
| `cancelCaught` | 目标 G 在 try 内热循环捕获 CancelledError；`cancel` 返回 true / 完成后 false |
| `cancelUncaught` | 未捕获 → Future FAILED(CancelledError)，主 G await 重抛可捕获 |
| `cancelAsyncFutureFalse` | C 建 ASYNC Future → false；DONE → false；非 Future → TypeError 槽 |
| `runtimeGate` | `runtime` 仅 `MS_RUNTIME_DEBUG` 非空时可导入；开启时 `goroutineStats()` 经模块调用返回非空串 |
| `cancelStraightLineCompletes` | 协作式取消：直线短代码的子 G 在投递前正常结束（新 G 满预算起步的既定语义） |
| `bgWaitDeadline` | `MS_BG_WAIT_MS=200` + 无限循环子 G: `msVmRun` ≥ 180ms 返回；未设时 < 100ms 返回 |
| `bgWaitEarlyReturn` | `MS_BG_WAIT_MS=5000` + 短命子 G: 远早于截止返回、子 G 全部 DEAD |
| fixture `modules/go_await_init` | 模块顶层 PENDING await（import 触发）→ RuntimeError 文案，退出码 1 |
| `droppedFutureSurvivesGc` | `MS_GC_STRESS=1` + `MS_GC_YOUNG_KB=4`: 弃置 Future 的子 G 照常完成 |
| `statsLine` | `msSchedStatsLine` 含全部字段；spawn / 让出计数随脚本递增 |
| `yieldPreservesOuterCatch` | 函数深处让出后重入：异常 unwind 不被重入深度截断，外层 catch 生效 |
| `waitChangeTimesOut` | 限时等待：无状态变化时于时限附近返回 |
| `bytecodeGOnWorkerThread` | worker 线程持 vmLock 运行字节码 G（跨线程 enter / leave）的确定性用例 |
| `goRequiresCall` | `go x` 编译错；`OP_SPAWN` 反汇编含 argc |
| `deadGUpvaluesClosed` | 留帧而死的后台 G（直写槽错误）：开放 upvalue 先闭合再回收栈，逃逸闭包仍读到 7 |
| `spawnSpread` | `go f(*args)` 末位展开经 SPAWN flags 透传 |
| `nestedSpawn` | 子 G 再 spawn 孙 G（非主 G 中途切 G） |
| `abandonedGeneratorSurvives` | 子 G 留帧而死后，其上创建的生成器仍可在主 G 推进 |

fixtures `tests/fixtures/go/`: `basic`（42）、`preempt`（两热循环 `200000 200000`）、`spawn_storm`（328350）、
`isolation`（`.env MS_BG_WAIT_MS=2000`；stdout `main done`、`.err` 针 `throw ValueError("boom")`（traceback 回显的抛出源码行）、退出码 0）、
`failed_await`（stdout `caught: ValueError: boom` / `still alive`）、`cancel`（`.env MS_RUNTIME_DEBUG=1`）；
`tests/fixtures/modules/go_await_init/`（嵌套 await → 退出码 1）。

conformance: `05-func-await-toplevel` 期望更新（裁决 16）；`21-bc-01..05` 快照重跑（仅 `21-bc-05` 实际变化）；既有
`test_compiler_basic` 精确序列断言与 `fixture_vm-basic_trace_dump` 金样随插桩同步。预计 ctest 207 → 215
（conformance 80 / fixture 103 / unit 32）。

回归门禁（T028 口径）: 三配置全量（缺省 / `MS_SCHED_WORKERS=1` / `=2` + `MS_GC_YOUNG_KB=4`）、线程相关用例
`--repeat until-fail:50`、本机 clang `-Wall -Wextra -Werror -Wshadow` 全新构建、本机 ASan + UBSan 全量、
格式门禁（新文件归零；既有文件不高于基线）。

## 7. 风险与已知限制

- **dispatch 循环中途切换 G**（SPAWN 的 enter / leave 重入、让出 / 挂起后重入）是本任务最大风险: 以单测 + 多 worker
  配置 + ASan/UBSan 兜底；处理体内不得在切换窗口持有指向 VM 寄存器的裸指针。
- **已知限制**（如实记入任务书"遗留"）: 嵌套层热循环不可抢占；嵌套层 PENDING await 报 RuntimeError；取消不唤醒
  WAITING 的 G；取消投递有 ≤ 一个预算周期的延迟；脚本无 CPU 并行加速（GIL）。
- 计时类用例只设宽松下界（避免负载抖动误报）；T028 记录的 `shape_ic` 类间歇问题以 until-fail 锤打回归。
- `.bc` 快照 / 版本 bump 属编译器输出变更，须在计划内显式重生与复核（非 `--update` 自动面）。

## 8. 交接（移交后续任务）

- **多 mutator 真并行**（新任务，待排期）: per-worker 活寄存器（`vm->stack/stackTop/frames/…` 约 1000+ 处调用点或
  线程局部视图）、多 mutator STW 握手（minor / STW#1 / STW#2）、per-worker nursery 分区（T028 spec §6 方案）、
  intern / 全局表 / IC / shape / slab 等共享结构加锁、`MsValue` 槽原子性、`vm->out` 与 stats 并发化。
  届时 `vmLock` 退化为局部锁；时间片让出机制保留（GC 握手与 T040 debug 检查点仍需）。
- T030: 阻塞点接入 WAITING + 唤醒式取消（票据撤销）；`eventsPending` 计数。
- T031: 解除嵌套层 await 限制、Future 消费链、async Future（`MS_FUT_KIND_ASYNC` 已预留）。
- T036: `runtime` 公开（移除 `MS_RUNTIME_DEBUG` 门控；stats 出口已由 `msSchedStatsLine` 就位）。
- T040: debug hook 复用 CHECK_SAFEPOINT 检查点（单 worker 强制与本任务 GIL 模型一致）。
