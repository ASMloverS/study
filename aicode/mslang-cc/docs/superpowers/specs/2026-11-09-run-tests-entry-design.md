# run_tests.py MS 用例入口 — 设计规格

- 日期: 2026-11-09
- 任务: 独立小工具（非 roadmap 任务；为 MS 脚本用例提供 Python 入口）
- 分支: t020-run-tests-entry（worktree .worktrees/run-tests-entry）
- 状态: 已评审通过（用户确认：根目录入口、ms.exe 全自动探测、--update、三档过滤、人读+JSON、纯标准库）

## 1. 决策记录

| 决策点 | 选择 | 备选（否决原因） |
|--------|------|------------------|
| 核心定位 | 独立运行器：直接拉 ms.exe 子进程跑 .ms 用例并比对 golden，不依赖 cmake/ctest，新用例落盘即被发现 | pytest 适配层（引入依赖，CI 需加步骤）；纯脚手架（用户核心诉求是"单独执行所有 MS 脚本"） |
| 落盘位置 | 仓库根目录 `run_tests.py` 单文件 | tools/（用户明确要根目录入口）；包目录（单文件足够，YAGNI） |
| ms.exe 提供 | 全自动探测：--ms 参数 > MS_EXE 环境变量 > build/Debug/ms.exe（MSVC）> build/ms.exe（Ninja）> 报错附构建指引 | 显式传参（gen_*.py 惯例，但用户要自动） |
| golden 管理 | 比对 + --update（.out 缺失生成/不一致覆写；.code 非 0 写、为 0 删；.err 非空写、空删） | 仅比对（golden 维持手写太苦）；交互式 approve（过度设计） |
| 快照用例 | .ast/.bc 用例仅运行比对，--update 跳过（快照归 gen_ast_snapshots.py/gen_bc_snapshots.py） | 一并 --update（破坏"快照 never hand-edit、专用工具再生成"纪律） |
| 过滤 | PATTERN（子串/fnmatch）+ --fixtures/--conformance + -k 布尔表达式，三者 AND | 仅名称过滤（用户要求三档全要） |
| 依赖 | 纯标准库（argparse/subprocess/pathlib/json/fnmatch/time + 自写 -k 求值器） | pytest（违背零依赖） |
| 执行模式 | 顺序 + per-case timeout（.timeout 侧文件，缺省 10s；输出捕获上限 1MB 同 test_runner） | 并行（对齐 ctest 顺序语义，YAGNI） |
| 语言 | CLI 输出英文（对齐 gen_*.py/test_runner.c），代码注释中文（仓库惯例） | 全英文/输出中文 |
| 与 C 基建 | 增量共存：test_runner.c/ctest 不动，仍为 CI 门禁 | 替代（不在本工具范围） |

## 2. CLI 契约

```
python run_tests.py [PATTERN ...] [-k EXPR] [--fixtures] [--conformance]
                    [--update] [--format human|json] [--ms PATH]
                    [--list] [--timeout-default N]
```

- PATTERN：0 个 = 全部；对用例相对路径（如 `fixtures/class/animal`）匹配——含 `*?[` 通配符走 fnmatch，否则子串。
- -k EXPR：pytest 风格（`and`/`or`/`not`、括号、裸项=相对路径子串）；语法错退出码 2。
- --fixtures/--conformance：类别过滤（可同传）。
- --list：列匹配用例（相对路径逐行）不执行。
- --timeout-default：.timeout 侧文件缺省时的底值（默认 10 秒）。
- 退出码：0 全过；1 存在失败/超时；2 环境错误（ms.exe 未找到、tests/ 目录缺失、-k 语法错、PATTERN 无匹配……无匹配归 2 还是 0？→ 定为 2：显式过滤无结果是用户输入错误的信号）。

## 3. 用例模型（严格对齐 tools/test_runner.c 语义）

- 发现：`tests/fixtures/**/*.ms` + `tests/conformance/**/*.ms`（rglob；按相对路径字典序稳定排序）。
- 模式判定：同名 `.ast` 存在 → 注入 `--dump-ast`，stdout 期望为 .ast 内容（.out 可缺省）；`.bc` 存在 → 注入 `dump` 子命令，期望 .bc；否则 golden 运行。
- golden 侧文件：
  - `.out`：期望 stdout（缺 .out 的 golden 用例 = FAIL missing golden）。
  - `.code`：期望退出码（缺省 0）。
  - `.err`：首行为子串针，stderr 任意位置命中即通过；针为空行时跳过。
  - `.args`：空白分隔参数，插在 ms 与脚本路径之间。
  - `.timeout`：秒（int，解析失败回退缺省）。
- 比对前 CRLF→LF 归一化（stdout/stderr 与 golden 文本全部）。
- 首个差异行报告（1 起行号 + expected/actual 行内容，同 test_runner diff 风格）。

## 4. 执行

- `subprocess.run([ms, *extra, str(case)], capture_output=True, timeout=t)` 顺序执行。
- 超时：`TimeoutExpired` 捕获（kill 由 run 内部处理）→ FAIL(status=timeout)。
- 输出上限：stdout/stderr 各 1MB 截断（防失控用例撑内存）。

## 5. 结果呈现

- human（默认）：逐行 `PASS <rel>` / `FAIL <rel>: <原因>`（stdout mismatch/exit code/stderr missing needle/timeout/missing golden）；失败附首个差异行两栏对照；末尾 `N passed, M failed, K timeout in X.XXs`。
- `--format json`：`{"summary": {...}, "cases": [{"name", "status", "duration_ms", "exit_code", "diff": {...}?}]}` 单对象。
- --update 人类输出：逐行 `wrote <file>` / `removed <file>` / `unchanged <rel>`，末尾统计；JSON 同构。

## 6. --update 语义

对 golden 运行用例（.ast/.bc 跳过并记 `skipped`）：

1. 执行用例（超时/环境错误不更新，记原样）。
2. `.out`：缺失或与实际 stdout（LF 归一）不一致 → 写实际输出（LF 行尾）；一致 → 不动。
3. `.code`：实际退出码 ≠0 → 写该码（缺失或不同均写）；=0 → 删除既有 .code（若有）。
4. `.err`：stderr 非空 → 写首行（LF 行尾）；空 → 删除既有 .err（若有）。

## 7. 自测（仓库规约：每变更带测试）

- `tests/unit/test_run_tests.py`：标准库 unittest，纯逻辑单测（-k 求值器真值表与语法错、模式匹配、CRLF 归一、侧文件解析、发现排序/过滤、update 决策表）；`python -m unittest tests.unit.test_run_tests` 零依赖可跑。
- 集成验收：全量 161 用例经 run_tests.py 跑绿（与 ctest 结果一致）；人为破坏一个 .out 验证 FAIL 与 diff 输出；--update 恢复；-k/PATTERN/--list/JSON 各验证一次。
- 注册：ctest 侧不动（增量共存）；unittest 以文档说明运行方式（README 或脚本 docstring）。

## 8. 规约遵循

- Python 3.14+ 语法层兼容（不使用 3.14 专属特性以外的约束；实际目标与 gen_*.py 一致：标准库、可移植）。
- PEP 8；完整类型标注；`X | None` 联合写法。
- 文件 UTF-8 无 BOM、LF、无尾随空白。
- gitmoji 提交。
