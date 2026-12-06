# T028 — 调度器骨架与可增长栈

- 阶段: P8 调度器（roadmap 期 8）
- 依赖: T027
- 规模: L
- 状态: 已完成（2026-12-06）——已合并至 main（merge commit `1f19d5d02`，开发分支已删除）；DoD 六项证据见 §4；收尾门禁捕获的 `shape_ic` 间歇崩溃已在分支修复（测试侧修复 + `MsVM` 契约注，见验证口径与遗留 (i)）
- 设计文档: `docs/language/24-scheduler.md` §1-§4、`23-gc.md` §6 §10（多 worker 分区）；实现 spec（含实现期裁决）：docs/superpowers/specs/2026-12-01-t028-scheduler-core-design.md；实现计划：docs/superpowers/plans/2026-12-01-t028-scheduler-core.md

## 实现期关键裁决

覆盖 §2 原始设计字面表述之处；依据与论证见 spec 对应章节（spec §1 为准绳）。

- **G 上下文 = 寄存器换入换出**（spec §1/§2）: `MsG.ctx` 保存换出态，运行中 `MsVM` 同名字段即活寄存器，`msGEnter`/`msGLeave` 在切换点换入换出——既有 `vm->stack` 等调用点无需改写。落选: 字段整体迁入 G（重构要做两遍）。
- **错误槽留 MsVM**（spec §1）: `hasError/errMsg/errLine/curExc` 不随 G 换出，宿主 run 后读取 traceback；per-G 错误态随 T029 后台 G 到来。
- **栈迁移 = realloc + 开放 upvalue 重定基，不建 frame map**（spec §1 裁决 3）: 帧 `base`、try 记录、`ip` 皆为下标 / chunk 偏移，栈内唯一内指针是开放 upvalue 的 `location`——§6 "迁移正确性依赖 frame map 完备"的风险不成立。
- **任务书 DoD "1MB 默认协程栈" 视为陈旧文字**（spec §1 裁决 4）: 以 24 §3 为准——8KB 起步 / ×2 / 1GB，`MS_STACK_MAX` 注入小上限。
- **per-worker nursery = 槽位字段 + 复核文档**（spec §1 裁决 5、§6）: `MsM.nursery` 就位，T028 全部 worker 共享堆的 young 半空间；分区方案归 T029。
- **`MsObjCoroutine` 不改**（spec §1 裁决 6）: 生成器不用独立栈（生成器 ≠ G），仅更新头注释指向 `MsG`。
- **原生 `args` 别名值栈: 7 处调用点前 `msGStackEnsure(vm, MS_STACK_HEADROOM_SLOTS)`**（spec §1 裁决 8）: `value.c` 1 处 + `vm.c` 6 处；`msVmCallNative` 入口按值快照被调者，ensure 保持在 argv 循环之后。
- **`OP_CHECK_SAFEPOINT` → `msSchedSafePoint` 空钩子**（spec §1 裁决 19）: 编译器尚未发射该指令，T029 前不可达。
- **`sched->backgroundWaitMs` 字段先行**（spec §1）: 缺省 0 = 主 G 结束即退出；模块与 `goroutineStats()` 归 T036。
- **槽几何钉死**（spec §1 裁决 11）: `sizeof(MsValue)` = `sizeof(MsFrame)` = 40 字节，8KB 首块 = 204 槽 / 204 帧；`_Static_assert` 守护。
- **溢出先 root 后 raise + 应急 64 槽余量**（spec §1 裁决 12、§4）: 超预算时 `msGStackMakeRoom` 应急扩至栈顶 + need + headroom，`msVmPush` 先落槽再 raise——栈形平衡，待处理值在 raise 窗口有 root。
- **每个出口皆可捕获**（spec §1 裁决 13、§4）: `dispatchExit` 处单一 unwind-resume 块覆盖 push 失败的 18 处显式出口与忽略返回值的 push。
- **trace 封顶 2048 帧 + 1 条省略条目**（spec §1 裁决 14）: 逐帧建串 / 打印成本不再随帧数线性。
- **生成器恢复先压帧后重联**（spec §1 裁决 15）: 帧预算失败（可 catch）时协程原样留 SUSPENDED，不再与栈失同步。
- **主 G 直接运行于 worker 0、不入 runq，每 VM 恰一次 `msVmRun`**（spec §1 裁决 16、§3）: 自 `msVmInit` 活于 VM 不换出。
- **退出策略循环经 `msSchedWaitChange` 等待，G 完成 broadcast**（spec §1 裁决 17、§3）: cond 与空闲 worker 共用，单个 signal 实测会丢。
- **"cannot read file" 退出码 4、退出码 2 让给死锁**（spec §1 裁决 18、§3）: `ms.c` 按 `sched->deadlock` 路由（`27-toolchain.md` §10）。
- **DEAD G 由 `msSchedFree` 统一回收**（spec §5）: `msSchedMarkRoots` 亦扫 DEAD 字节码 G 遗留的 ctx（T028 无害）；T029 改为即死即收。
- **测试 / 基建**: sched fixtures 遵循 `11-style-ms.md`（无分号、一行一语句；`func sum() -> expr`——块体不隐式返回）；`tools/test_runner.c` 的 Windows 管道缓冲对齐捕获上限（缺省 4KB 管道 + 50ms 轮询把新 fixture 的 stderr 节流到 3.6s → 0.04s）；单测的 `EXPECT`/`EXPECT_EQ` 实参不放带副作用的调用。

与 §2 原始设计的差异: G 的载体（"MsObjCoroutine 完整化" → 调度器持有的 `MsG`，协程对象不改）、栈迁移方式（"frame map + 栈图" → realloc + upvalue 重定基）、nursery（"per-worker young nursery" → 槽位 + 复核，分区归 T029）。

## 1. 目标与范围

实现 G/M 结构与状态机（RUNNING/RUNNABLE/WAITING/SLEEPING/DEAD）、runq 本地双端队列 + work stealing、worker 线程池（默认 CPU 核数）、可增长栈（8KB 起步 ×2 迁移、上限 1GB、StackOverflowError）、主 G 与退出策略、GC 与调度器的 per-worker 分区复核（young nursery/card 表）。本任务先以"单 G 主协程跑通新骨架"为第一步，再开多 worker。

不做：抢占（T029）、channel（T030）、netpoller（T032）。

## 2. 实现要点

- G（24 §1）：MsObjCoroutine 完整化——独立连续栈 + 帧链 + 状态；主模块体即主 G（08 §1）。
- 状态机（24 §2）：RUNNING→RUNNABLE（yield）→runq；WAITING/SLEEPING 由后续任务的事件源驱动，本任务实现状态字段与迁移 API。
- 调度策略（24 §4）：本地 runq 取 → 全局 runq → 随机窃取半队 → 休眠（条件变量）；本任务事件源少，(3) netpoller 探询点留桩。
- 栈管理（24 §3）：8KB 起步；满则 ×2 复制迁移——帧指针重定向（栈图 + 返回地址修正：每帧记录 frame base 与 chunk 上下文，迁移时按 frame map 改写栈内指针槽）；上限 1GB 抛 StackOverflowError（T018 的固定帧深上限切换为真实栈预算）。
- worker：plat 线程池；主线程也是 worker（20 §3）；`MS_SCHED_WORKERS` 可调（24 §9）；per-worker young nursery（23 §10：worker 间无共享 young）+ card 表分区复核。
- 主 G 退出（24 §4）：主 G 结束后默认立即退出；`runtime.backgroundWaitMs`（0）等待策略字段先行（模块归 T036）。
- GC 接口（24 §8）：G 切换点即 safepoint 候选——切换路径统一调 CHECK_SAFEPOINT 语义入口；parked G 栈由调度器持有作 root（GC roots 遍历扩展：全部 G 栈枚举）。
- 死锁检测占位（24 §8）：全员睡眠且无定时器/IO/就绪 channel → 退出码 2——事件源完整化在 T032，本任务实现判定框架。

## 3. 涉及文件

新增: `src/sched/sched.c/.h`（G/M/runq/stealing）、`src/sched/stack.c/.h`（可增长栈）、`src/sched/worker.c`、`tests/unit/test_sched.c`、`tests/fixtures/sched/*.ms`
修改: `src/vm/vm.c`（执行循环移入 G 上下文、帧深上限切换栈预算）、`src/gc/*.c`（roots 遍历多 G 栈、per-worker nursery）、`src/obj/obj_coroutine.c`

## 4. 验收标准（DoD）

- [x] 主 G 在新骨架上全量既有 fixtures 通过（语义零回归）——基线 201 项全部保持通过，最终 ctest 207/207（三配置 + clang 门禁，见下文验证口径；收尾捕获的 `shape_ic` 单测间歇崩溃已修复，同见验证口径）；`fixture_sched_main_g` 抽样闭包 / 类 / 生成器 / 异常 / 容器
- [x] 栈增长：深递归（>8KB 帧）正确迁移，1MB 默认协程栈下 fib 递归 / 万级深调用通过——"1MB" 为陈旧文字（spec 裁决 4：缺省 1GB）；`stackMigration`（开放 upvalue 跨多次 ×2 迁移后仍有效）、`fixture_sched_deep_recursion`（`depth(100000)` → `100000`，栈多次倍增）、`fixture_sched_workers_4`（`fib(15)` → `610`）
- [x] StackOverflowError：构造 1GB 逼近用例（栈上限可注入小值加速）捕获成功——`stackLimitCatchable`、`stackOverflowCaughtAtEveryBudget`（两脚本 × 7 档预算，忽略返回值的 push 与显式出口均可 catch）、`stackOverflowInsideGenerator`、`fixture_sched_stack_overflow`（`MS_STACK_MAX=65536`）
- [x] 多 worker 空转启停、runq 窃取单测（C 层直接投递假 G）——`startStopIdle`、`poolRunsFakeGs`、`runqFifo`、`stealHalf`、`globalFifo`、`runqSpill`、`runqWrap`、`findWorkOrder`；另 `backgroundWaitPolicy`、`waitChangeWakesAmongParked`、`deadlockDetect`
- [x] GC：多 G 栈 roots 扫描 + 全量 GC 单测全绿（spec 裁决 5 改述：per-worker nursery 为槽位 + 复核文档，分区结论见 spec §6；ASan + UBSan 本机实测全绿，见验证口径）——`multiGRoots`、`multiGRootsFrameAndUpvalues`、`nurseryShared`
- [x] `MS_SCHED_WORKERS=1/2/N` 行为一致（输出确定性用例）——`workersConsistent`（1/2/4/8 worker 输出逐字一致）、`workerCountEnv`；全量 ctest 三配置（缺省 / `=1` / `=2` + `MS_GC_YOUNG_KB=4`）各 207/207

**验证口径（2026-12-06，如实记录）**

- 已通过（本机 Debug / Windows，i9-14900HX、32 逻辑处理器）: `cl` 全新构建（`--clean-first`）零告警；全量 ctest 207/207（conformance 80 + fixture 96 + unit 31）三配置——缺省 14.8s、`MS_SCHED_WORKERS=1` 13.3s、`MS_SCHED_WORKERS=2` + `MS_GC_YOUNG_KB=4` 14.5s。
- clang 门禁: 本机 clang 18.1.8（GNU 风格命令行 + MSVC ABI，无 sanitizer）复用同一 `build/` 全新构建，`-Wall -Wextra -Werror -Wshadow` 零告警，207/207（14.3s）——该构建走 computed-goto 分发形态（MSVC 走 switch 形态），两条 dispatch 路径均已覆盖；切回 `cl` 后全新构建零告警、207/207（14.2s），树留在该状态。
- 格式门禁（CI `format` 作业口径，基线 `f0e51cdf0`）: 6 个新文件归零（格式化前 `sched.h` 18 / `sched.c` 5 / `stack.h` 4 / `stack.c` 0 / `worker.c` 3 / `test_sched.c` 43）；18 个既有文件均不高于基线——其中 8 个曾回退（`vm.c` +46、`vm.h` +4、`errors.c` +6、`call.h` / `errors.h` / `plat_thread.h` / `gc.h` / `obj_coroutine.h` 各 +1、`run_src_drive.h` +2；`vm.c` 为严格诊断数，T027 口径 +45），手工应用落在 T028 新增 / 改动行上的 hunk 后回到基线；`vm.c` 保留 +40（2583 → 2623；T027 口径 2722 → 2761，+39）为 `OPCODE` 分发区度量伪影——被判违规的 42 行 T028 新增行与 clang-format 输出 `diff -w` 无差异（仅缩进）。格式化仅动注释与空白（去注释去空白后与前一提交逐字节一致）。度量方法见下条。
- **格式度量三坑**（下次格式门禁照此做）: (1) 基线不得落盘再喂 clang-format——本机会把输出转成 CRLF，每一行都被判违规；(2) 不得经 PowerShell 管道把 `git show` 的输出喂给 clang-format——中文被按 CP936 解码损坏；(3) **不得经 PowerShell 管道逐行统计 `error:`**（T028 收尾新发现）——PowerShell 5.1 按 CP936 解码时，部分 UTF-8 多字节序列后的换行被吞，相邻两行并作一行，计数少计（解析 `git diff` 输出时 hunk 头同样会丢）。正确做法: 基线经 **cmd 管道**直接喂 clang-format（`cmd /c "git show <基线>:<路径> | clang-format --dry-run --Werror --assume-filename=<路径>"`），诊断输出以 cmd 重定向落到临时文件，再按 UTF-8 解码后逐行统计。
- 稳定性: `sched`（含全部线程用例）、`fixture_sched_workers_4`、`fixture_sched_main_g`、`fixture_gc_major_cycle` 各 50 轮（`ctest --repeat until-fail:50`）0 失败 0 挂死；`major_cycle` 压 E-core（亲和性 `0xFFFF0000`，逐次回读确认）缺省 worker 150 轮 `major` 最小 4、单 worker 150 轮最小 3（阈值 2），0 失败。Task 4/5 期间的同类锤打（线程用例各 40–50 轮、E-core `major_cycle` 1200+ 轮）亦 0 失败（控制者会话记录）。
- 缺省预算递归深度: `func f() { return f() }` 在缺省 1GB 预算下 unwind 13,369,344 帧（省略条目 `… (+13367296 frames)`、trace 打印 2048 行），1.7s。
- 套件时长 A/B（8 worker 对 1 worker）: Task 4 实测 +0.96s（≈7%）；收尾复测两批——与其它活动交错时缺省 4 轮中位 14.5s 对单 worker 5 轮中位 13.6s（+0.9s），安静时背靠背各 5 轮中位 12.8s 对 12.6s（+0.2s）——差异在噪声量级内。
- **ASan + UBSan（本机，2026-12-06 合并后补证）**: 仓库 `asan` 预设限非 Windows，但本机 clang 18.1.8（GNU 前端 + MSVC ABI）带静态 ASan/UBSan 运行库，`CMakeLists.txt` 亦已含 Windows sanitizer 处理——以 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang -DMS_SANITIZERS=ON` 手工配置（跑后恢复 `cl` + `MS_SANITIZERS=OFF` 并全新构建复验 207/207）。构建 0 告警；`-fno-sanitize-recover=all`。结果: 全量 ctest **207/207**、0 份 sanitizer 报告（48s）；`MS_SCHED_WORKERS=2` + `MS_GC_YOUNG_KB=4` 全量 207/207；`MS_GC_STRESS=1` 下 sched / gc_basic / gc_young / gc_mark / gc_weakref / exceptions / shape_ic 7/7；`test_sched`、`test_gc_*`、`test_shape_ic`、`test_exceptions` 各 30 轮 0 非零退出。首轮唯一失败为 T027 测试 `test_gc_mark.c::regularBlockReleasedAfterFinalize` 的 use-after-free（`gcSweepFinalize` 释放块后再读 `dead->base`；无 sanitizer 时内存仍可映射，故一直"通过"）——测试侧修复（释放前取地址，`9e2afe7e4`），产品代码零改动。T027 记录中的"ASan 未验证"由此补证。
- **未验证**: Linux / macOS 构建；Release 构建下的时长；死锁退出码 2 的端到端（T028 无 .ms 用例可触达，仅 C 单测 `deadlockDetect` 覆盖判定函数）；`ms.c` "文件不可读" 退出码 2→4 的四处接线（fixture 基建无法对不存在的脚本建用例，仅手工验证 `ms <不存在的.ms>` → 4）。
- **离群值（未定位）**: `MS_SCHED_WORKERS=1` 的一次全量运行耗时 52.0s（常态 ≈13s），207/207 通过；其后 18 轮全量运行（缺省 8、单 worker 10）全部通过、最大 15.6s，未复现。该轮未留存逐用例耗时，无法归因（疑为系统噪声）。
- **已修复——`shape_ic` 间歇崩溃（0xC0000005）**: 收尾最后一次全量 ctest 因此失败 1/207（无任何输出、0.10s）。修复前单跑 `test_shape_ic.exe`: 缺省 8 worker 下 10 / ≤1400 次（约 0.9%），`MS_SCHED_WORKERS=1` 下 0 / 1900、`=2` 下 0 / 1000。调试器捕获的故障线程为 GC 线程（`gcThreadMain` → `gcThreadWait`，`gc_mark.c:254` 读 `vm->heap->conc`；另一次经 Windows 事件日志的故障偏移定位在 `gcUnlock` `gc_mark.c:39`），其 `vm` 实参指向主线程 rsp 之下 0x5b8 字节——`runSrcKeep` 已返回、已被覆盖的帧。成因: 该辅助函数把含活 `MsVM` 的 `VmRun` 按值返回（MSVC C 构建不消除该拷贝，实测调用方与被调方地址不同），`gcThreadStart` 交给 GC 线程的 `vm`（及 `sched->vm`）随帧失效；GC 线程在周期收尾 / 退出路径解引用旧帧，其 `heap` 字段一旦被主线程后续调用覆盖即崩溃——缺陷自 T022 存在（`runSrcKeep` 按值返回已初始化的 `MsVM`）、自 T027 起可达（GC 线程捕获 `vm`），T028 的线程池改变了主线程收尾时的调度时序，使其在缺省 worker 数下以约 0.9% 显形（main 上的发生率未验证: 本分支不允许另建构建目录）。**修复**（控制者裁决，产品代码零改动）: `runSrcKeep` 改为写入调用方持有的 `VmRun*`（VM 居调用方帧直至 `msVmFree`；14 处调用点机械改写，断言与期望值不变），`vm.h` 的 `msVmInit` 注明契约——初始化后的 `MsVM` 不得按值拷贝/移动（GC 线程与调度器持有其地址），释放须对同一地址。证据: 修复后 `test_shape_ic.exe` 缺省 8 worker 3000 次、单 worker 1000 次全部退出码 0（修复前约 0.9%/次，3000 次全属偶然的概率 ≈ 1e-12）；`ctest -R "^shape_ic$"` 通过；全量 ctest ×3 均 207/207（14.8s / 14.1s / 13.9s）。最终树（含修复）复跑门禁: clang 全新构建零告警、207/207（16.7s）；切回 `cl` 全新构建零告警、207/207（15.7s），树留在该状态。格式: `test_shape_ic.c` 违规 7 → 6（改写行零违规，顺带消除一条既有违规），`vm.h` 22 → 22。

## 5. 测试计划

### 5.1 C 单测 `tests/unit/test_sched.c`

| 用例 | 验证 |
|------|------|
| `gLifecycle` | 创建 → RUNNABLE；合法迁移；同态幂等；`msVmFree` 统一回收 |
| `gEnterLeave` | 寄存器换入换出（spec §2 不变式: 活寄存器 ↔ ctx） |
| `workerCountEnv` | `MS_SCHED_WORKERS`: 缺省 min(cpu, 8)；十进制 ≥1；非法回落；上限 64 |
| `nurseryShared` | per-worker nursery 槽位全部 = `heap->youngA`（身份句柄；分区归 T029） |
| `stackMaxEnv` | `MS_STACK_MAX`: 十进制字节；< 16KB 或非法回落 1GB |
| `stackMigration` | 深递归 + 开放 upvalue 跨多次 ×2 迁移后仍有效；容量证明确已增长 |
| `stackLimitCatchable` | 注入 64KB 预算 → 深递归溢出 → 真实异常可 catch，之后续跑 |
| `stackReserveParked` | parked G 显式分配值栈: 8KB 起步、按需倍增、预算外 0、slots 溢出守卫 |
| `stackOverflowInsideGenerator` | 帧预算恰在生成器恢复的帧压入处溢出（可 catch）→ 协程原样留 SUSPENDED，再恢复 upvalue 不失同步 |
| `stackOverflowCaughtAtEveryBudget` | 忽略返回值的 push 与显式出口的溢出均可 catch: 两脚本 × 7 档预算 |
| `traceCappedOnDeepOverflow` | 远超上限的深溢出: trace = 2048 + 1 条省略条目（caught 异常同样封顶） |
| `runqFifo` | 投 3 假 G → 执行序 = 入队序；执行后 DEAD、`owner` = 运行它的 worker |
| `stealHalf` | 不起线程: m0 投 4 → m1 偷得 2；余 2 再偷 1；空队 0；len 1 / 3 各偷 1（≥1、向下取整） |
| `globalFifo` | 全局 runq FIFO；无线程时唤醒为空操作；首块满后压缩 / 倍增仍保序 |
| `runqSpill` | 本地 runq 满（256）再投 1 → 旧半队 128 溢入全局 |
| `runqWrap` | 满 256 逐个弹出触发同步回绕；回绕后再投 2 仍 FIFO |
| `startStopIdle` | Start → N-1 个 worker 全部 park → Stop 干净 join；重复 3 轮 |
| `poolRunsFakeGs` | 线程池真跑: 4 worker（3 线程）从全局 runq 取 16 个假 G 执行至 DEAD |
| `findWorkOrder` | 本地 → 全局 → 窃取；全空 → NULL |
| `deadlockDetect` | spec §3 谓词: 无 RUNNABLE/RUNNING ∧ 有 WAITING/SLEEPING ∧ `eventsPending == 0` |
| `workersConsistent` | 同一脚本在 1/2/4/8 worker 下输出逐字一致（真线程启停，经 `msVmRun → msSchedMain`） |
| `backgroundWaitPolicy` | `backgroundWaitMs > 0`: 主 G 结束后退出策略循环跑完已入队的后台 G，`msVmRun` 方返回 |
| `waitChangeWakesAmongParked` | 主循环在 `msSchedWaitChange` 等待、空闲 worker 先于它 park: G 完成的唤醒必须到达主循环（唤醒丢失即挂死） |
| `multiGRoots` | 两 parked G 各持 young 串 → minor（FORWARD 原地修正）+ full GC 后均保活；`MS_GC_STRESS` 投毒使漏扫必红 |
| `multiGRootsFrameAndUpvalues` | parked G 的帧字段（closure/defers）与开放 upvalue 链作 root: minor 原地修正 + full GC 保活 |

### 5.2 ms fixtures `tests/fixtures/sched/`

- `deep_recursion`（`.out`）：`depth(100000)` → `100000`——8KB 起步多次倍增，缺省 1GB 预算。
- `stack_overflow`（`.env` `MS_STACK_MAX=65536`、`.out`）：无限深递归 + try/catch → 捕获 `StackOverflowError`、续跑，退出码 0。
- `workers_4`（`.env` `MS_SCHED_WORKERS=4`、`.out`）：端到端 `.env` → 线程路径，多 worker 空转下主 G 输出确定（`0 1 4` / `610`）。
- `main_g`（`.out`）：主 G 语义抽样——闭包 / 类 / 生成器 / 异常 / 容器。
- `trace_elision`（`.env` `MS_STACK_MAX=4194304`、`.err` 针串 `… (+`、`.code`=1、`.timeout`）：未捕获栈溢出的 traceback 出现 trace 封顶省略条目。

合计 ctest 207 = 基线 201 + `sched` 1 + fixtures 5（conformance 80 / fixture 96 / unit 31）。

## 6. 风险与备注

- 栈迁移是本任务最大风险：迁移正确性依赖 frame map 完备（每帧哪些槽是 MsValue/指针）——chunk 端 map 生成在 T026 精确栈图基础上扩展"含指针槽标注"。
- Windows 线程数 = CPU 核数在大核机器默认偏高：上限 8 封顶（文档注记，`MS_SCHED_WORKERS` 显式覆盖）。

## 遗留与须知（2026-12-06）

- (a) **GC 终止握手对调度时机敏感**: T027 的 GC 线程在首个 STW#1 才创建，且只有该线程能置 `markIdle`（mutator assist 排空灰队列后不参与终止握手）；Windows 在 E-core 上可把该线程的首次运行推迟数十 ms——`fixture_gc_major_cycle` 因此间歇性变红（原 6000 次规模余量仅 1 轮 major）。当前对策只是加大 fixture 规模（60000 次，秒级余量）。建议修法: 让排空灰队列的 mutator assist 也能完成终止握手，或在首个周期前创建 GC 线程。
- (b) **惰性拉起 worker 是备选项而未做**: 线程池按每次 `msVmRun` 急切拉起 N-1 个线程（本机缺省 7 个）；Task 4 实测套件时长 +≈7%（收尾复测差异在噪声量级内）。仅在第二个 G 入队时建线程可省去这笔开销，但须保留空转启停的可测路径（DoD 第 4 项）。
- (c) **DEAD 字节码 G 的 ctx 不在死亡时释放**: 跑完换出后遗留的栈 / 帧缓冲由 `msSchedFree` 统一回收，其间仍被 `msSchedMarkRoots` 扫描（多扫 root，至多延迟回收）。T029 改为即死即收。
- (d) **`allG` 无锁枚举与 `owner` / `current` 的跨线程读依赖"单 mutator"前提**: T028 的 root 枚举无锁遍历整链，`g->owner` / `m->current` 尚无跨线程读者——皆因链唯一写者与 GC 同在主线程。T029 多 mutator 须引入 safepoint（或等价标志）后再枚举 / 读取。
- (e) **G 完成的唤醒是 broadcast**: `completedCount++` 后对与空闲 worker 共享的 cond broadcast，会唤醒全部空闲 worker（各自重新 park）。后续可改专用条件变量或完成标志。
- (f) **每 VM 恰一次 `msVmRun`**: 调度器随首次 run 启动（`msSchedStart` 断言 `started == 0`），主 G 终态 DEAD 后不可再跑；复用 VM 须重新 `msVmInit`。
- (g) **`usage error` 退出码偏差**: `ms.c` 的用法错误仍退出 1，`27-toolchain.md` §10 表为 4（既有偏差，T028 未动）。
- (h) **会话临时目录曾删除一个草稿文件** `t028_task1_diff.txt`——几乎可以肯定是某复审子代理倾倒的 diff；对仓库无影响，仅如实记录。
- (i) **`test_shape_ic` 间歇崩溃（已修复）**: 根因——`runSrcKeep` 按值返回含活 `MsVM` 的结构体（自 T022），T027 起 GC 线程以 `vm` 为线程实参，T028 的收尾时序下缺省 worker 约 0.9%/次触发 `0xC0000005`（1 / 2 worker 下 0 / 2900 未复现）。已改为写入调用方持有的 `VmRun*`（修复后 3000 + 1000 次运行 0 崩溃），并在 `vm.h` 立 `MsVM` 契约。**遗留约束**: 初始化后的 `MsVM` 不得按值拷贝 / 移动（嵌入宿主结构体同理），释放须对同一地址——无编译期强制，靠契约注与评审。
- (j) **T029 尚需 per-G / per-worker 化的 VM 残留执行态**: `MsGCtx` 未包含 `vm->callDepth`（C 层重入深度——多 worker 经 `msVmCallValue` 并发重入时为共享计数：数据竞争 + 错误的限深判定）、`vm->out`（多 G 的 print 交错）与 `MS_VM_STATS` 计数器（并发自增）；裁决 2 的错误槽已在 spec §1 记录。
