# run_tests.py MS 用例入口 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 仓库根目录的 `run_tests.py` —— 独立 Python 入口，自动探测 ms.exe，运行 tests/fixtures 与 tests/conformance 全部 .ms 用例并与 golden 比对，支持三档过滤、--update golden 维护与人读/JSON 输出。

**Architecture:** 单文件纯标准库 CLI（发现 → 过滤 → 顺序执行 → 比对 → 报告）；语义逐条对齐 tools/test_runner.c；unittest 自测纯逻辑，真实 161 用例作集成验收。

**Tech Stack:** Python 3.14+（标准库：argparse/subprocess/pathlib/json/fnmatch/dataclasses/time），unittest（自测，零依赖）。

**关键约定（全计划适用）：**

- 语义基准：`tools/test_runner.c`（.ast→注入 `--dump-ast`；.bc→注入 `dump` 子命令；.err 首行子串针于 stderr 任意位置命中；.args 空白分隔插在 ms 与脚本间；比对前 CRLF→LF 归一）。
- 退出码：0 全过；1 存在 fail/timeout；2 环境错误（ms.exe 未找到/目录缺失/-k 语法错/过滤零匹配）。
- ms.exe 探测优先级：`--ms` > 环境变量 `MS_EXE` > `build/Debug/ms.exe` > `build/ms.exe`（`ms.exe` 非 Windows 下为 `ms`）。
- Python 规约（AGENTS.md）：PEP 8、完整类型标注、`X | None`；CLI 输出英文、注释中文；UTF-8 无 BOM、LF、无尾随空白。
- 构建验证命令：`cmake --build build --config Debug`；ctest 全量 `ctest --test-dir build -C Debug`（161 项）。

---

### Task 1: 骨架——发现/侧文件解析/ms.exe 探测/--list

**Files:**
- Create: `run_tests.py`（仓库根）
- Create: `tests/unit/test_run_tests.py`
- Test: `tests/unit/test_run_tests.py`（`python -m unittest tests.unit.test_run_tests -v`）

- [ ] **Step 1: 写失败测试**

创建 `tests/unit/test_run_tests.py`：

```python
"""run_tests.py 纯逻辑单测（标准库 unittest，零依赖）。

运行：python -m unittest tests.unit.test_run_tests -v
被测对象以 import 方式引入（run_tests.py 位于仓库根，unittest 从仓库根运行可直访）。
"""

from __future__ import annotations

import unittest
from pathlib import Path

import run_tests as rt


def make_case_tree(root: Path) -> None:
    """构造最小用例树：fixtures 2 例（1 golden + 1 .code/.err/.args/.timeout 全套）、
    conformance 2 例（1 golden + 1 .ast 快照）。"""
    fx = root / "tests" / "fixtures" / "demo"
    fx.mkdir(parents=True)
    (fx / "plain.ms").write_text("print(1)\n", encoding="utf-8")
    (fx / "plain.out").write_text("1\n", encoding="utf-8")
    (fx / "full.ms").write_text("print(2)\n", encoding="utf-8")
    (fx / "full.out").write_text("2\n", encoding="utf-8")
    (fx / "full.code").write_text("3\n", encoding="utf-8")
    (fx / "full.err").write_text("SyntaxError: boom\nsecond line\n", encoding="utf-8")
    (fx / "full.args").write_text("--trace\n", encoding="utf-8")
    (fx / "full.timeout").write_text("7\n", encoding="utf-8")
    conf = root / "tests" / "conformance" / "lex"
    conf.mkdir(parents=True)
    (conf / "tok.ms").write_text("1\n", encoding="utf-8")
    (conf / "tok.out").write_text("1\n", encoding="utf-8")
    (conf / "snap.ms").write_text("1\n", encoding="utf-8")
    (conf / "snap.ast").write_text("(module)\n", encoding="utf-8")


class TestDiscover(unittest.TestCase):

    def test_discover_real_tree(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            cases = rt.discover_cases(root, timeout_default=10.0)
        rels = [c.rel for c in cases]
        self.assertEqual(
            rels,
            [
                "conformance/lex/snap",
                "conformance/lex/tok",
                "fixtures/demo/full",
                "fixtures/demo/plain",
            ],
        )
        snap = cases[0]
        self.assertEqual(snap.mode, "ast")
        self.assertEqual(snap.expect_out, "(module)\n")  # .ast 内容即期望（.out 可缺省）
        full = cases[2]
        self.assertEqual(full.mode, "golden")
        self.assertEqual(full.args, ["--trace"])
        self.assertEqual(full.timeout, 7.0)
        self.assertEqual(full.expect_code, 3)
        self.assertEqual(full.err_needle, "SyntaxError: boom")


class TestProbe(unittest.TestCase):

    def test_probe_missing(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaises(rt.ToolError) as cm:
                rt.find_ms_exe(None, repo_root=Path(td))
        self.assertIn("ms executable not found", str(cm.exception))

    def test_probe_build_debug(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            exe = root / "build" / "Debug" / ("ms.exe" if rt.IS_WINDOWS else "ms")
            exe.parent.mkdir(parents=True)
            exe.write_bytes(b"")
            self.assertEqual(rt.find_ms_exe(None, repo_root=root), exe)


class TestSidecarParse(unittest.TestCase):

    def test_timeout_invalid_falls_back(self) -> None:
        self.assertEqual(rt.parse_timeout("not-a-number\n", 4.0), 4.0)

    def test_code_invalid_falls_back(self) -> None:
        self.assertEqual(rt.parse_code("", 0), 0)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 跑测试确认失败**

Run: `python -m unittest tests.unit.test_run_tests -v 2>&1 | Select-Object -Last 5`
Expected: FAIL/ERROR（`ModuleNotFoundError: No module named 'run_tests'`）。

- [ ] **Step 3: 实现骨架**

创建仓库根 `run_tests.py`：

```python
#!/usr/bin/env python3
"""run_tests.py — MS 脚本 golden 用例独立入口（不依赖 cmake/ctest）。

用法：
  python run_tests.py                          # 全量跑 tests/fixtures + tests/conformance
  python run_tests.py class mro*               # 名称子串/通配过滤
  python run_tests.py -k "class and not mro"   # pytest 风格布尔表达式
  python run_tests.py --fixtures --list        # 只列 fixtures 用例
  python run_tests.py --update                 # 生成/修复 golden（.ast/.bc 快照除外）
  python run_tests.py --format json            # 机器可读输出

退出码：0 全过；1 有失败/超时；2 环境错误（找不到 ms.exe、-k 语法错、零匹配）。
语义对齐 tools/test_runner.c（.ast→--dump-ast、.bc→dump、.err 首行子串针、CRLF 归一）。
"""

from __future__ import annotations

import argparse
import fnmatch
import os
import sys
from dataclasses import dataclass, field
from pathlib import Path

IS_WINDOWS = os.name == "nt"
MS_EXE_NAME = "ms.exe" if IS_WINDOWS else "ms"
OUTPUT_CAP = 1024 * 1024  # stdout/stderr 各 1MB 截断（对齐 test_runner 防失控约定）


class ToolError(Exception):
    """环境/用法错误（退出码 2）。"""


@dataclass
class Case:
    """单个 .ms 用例：路径、运行模式与期望（侧文件解析结果）。"""

    rel: str  # 相对 tests/ 的稳定标识（如 fixtures/class/animal）
    path: Path
    mode: str = "golden"  # golden | ast | bc
    args: list[str] = field(default_factory=list)  # .args 侧文件
    timeout: float = 10.0  # .timeout 侧文件（秒）
    expect_code: int = 0  # .code 侧文件
    expect_out: str | None = None  # .out（LF 归一）；ast/bc 模式取 .ast/.bc
    err_needle: str | None = None  # .err 首行子串针


def normalize_lf(text: str) -> str:
    """CRLF → LF（孤立 \\r 保留，同 test_runner normalizeLf）。"""
    return text.replace("\r\n", "\n")


def parse_timeout(text: str, default: float) -> float:
    try:
        value = float(text.strip())
    except ValueError:
        return default
    return value if value > 0 else default


def parse_code(text: str, default: int) -> int:
    try:
        return int(text.strip())
    except ValueError:
        return default


def load_sidecars(case: Case, timeout_default: float) -> None:
    """按 test_runner 契约填充期望：.ast/.bc 优先定模式，侧文件全可解析失败回退。"""
    base = case.path.with_suffix("")
    ast = base.with_suffix(".ast")
    bc = base.with_suffix(".bc")
    if ast.exists():
        case.mode = "ast"
        case.expect_out = normalize_lf(ast.read_text(encoding="utf-8"))
    elif bc.exists():
        case.mode = "bc"
        case.expect_out = normalize_lf(bc.read_text(encoding="utf-8"))
    out = base.with_suffix(".out")
    if case.mode == "golden" and out.exists():  # ast/bc 模式忽略 .out（期望即快照内容）
        case.expect_out = normalize_lf(out.read_text(encoding="utf-8"))
    case.timeout = timeout_default
    timeout_file = base.with_suffix(".timeout")
    if timeout_file.exists():
        case.timeout = parse_timeout(timeout_file.read_text(encoding="utf-8"), timeout_default)
    code_file = base.with_suffix(".code")
    if code_file.exists():
        case.expect_code = parse_code(code_file.read_text(encoding="utf-8"), 0)
    args_file = base.with_suffix(".args")
    if args_file.exists():
        case.args = args_file.read_text(encoding="utf-8").split()
    err_file = base.with_suffix(".err")
    if err_file.exists():
        needle = normalize_lf(err_file.read_text(encoding="utf-8")).split("\n", 1)[0]
        case.err_needle = needle if needle else None


def discover_cases(repo_root: Path, timeout_default: float = 10.0) -> list[Case]:
    """rglob 两目录全部 .ms；按相对路径字典序稳定排序。"""
    tests = repo_root / "tests"
    if not tests.is_dir():
        raise ToolError(f"tests directory not found: {tests}")
    cases: list[Case] = []
    for group in ("fixtures", "conformance"):
        base = tests / group
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*.ms")):
            rel = path.relative_to(tests).with_suffix("").as_posix()
            case = Case(rel=rel, path=path)
            load_sidecars(case, timeout_default)
            cases.append(case)
    cases.sort(key=lambda c: c.rel)
    return cases


def find_ms_exe(explicit: Path | None, repo_root: Path) -> Path:
    """探测优先级：--ms > 环境变量 MS_EXE > build/Debug > build。"""
    candidates: list[Path] = []
    if explicit is not None:
        candidates.append(explicit)
    env = os.environ.get("MS_EXE")
    if env:
        candidates.append(Path(env))
    candidates.append(repo_root / "build" / "Debug" / MS_EXE_NAME)
    candidates.append(repo_root / "build" / MS_EXE_NAME)
    for cand in candidates:
        if cand.is_file():
            return cand
    raise ToolError(
        "ms executable not found; build it first "
        "(cmake --preset msvc && cmake --build build --config Debug) or pass --ms PATH"
    )


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="run_tests.py", description="run MS golden test cases (fixtures + conformance)"
    )
    parser.add_argument("patterns", nargs="*", help="substring or glob match on case rel path")
    parser.add_argument("-k", dest="k_expr", metavar="EXPR", help="boolean filter: and/or/not, parens, bare substrings")
    parser.add_argument("--fixtures", action="store_true", help="restrict to tests/fixtures")
    parser.add_argument("--conformance", action="store_true", help="restrict to tests/conformance")
    parser.add_argument("--update", action="store_true", help="write/fix golden files (.ast/.bc skipped)")
    parser.add_argument("--format", choices=("human", "json"), default="human")
    parser.add_argument("--ms", type=Path, default=None, help="explicit path to ms executable")
    parser.add_argument("--list", action="store_true", help="list matching cases and exit")
    parser.add_argument("--timeout-default", type=float, default=10.0, metavar="SEC")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    repo_root = Path(__file__).resolve().parent
    cases = discover_cases(repo_root, args.timeout_default)
    matched = filter_cases(cases, args)  # Task 2 实现；Task 1 先直通
    if args.list:
        for case in matched:
            print(case.rel)
        return 0
    print(f"{len(matched)} cases matched")  # Task 2 起替换为执行
    return 0


def filter_cases(cases: list[Case], args: argparse.Namespace) -> list[Case]:
    return cases  # Task 2 占位直通


if __name__ == "__main__":
    sys.exit(main())
```

（注意：`test_discover_real_tree` 中 snap 用例的 `expect_out` 断言在本任务即成立——.ast 内容 `(module)\n`；将测试中标注"占位，Task 2 前允许失败"的那行改为 `self.assertEqual(snap.expect_out, "(module)\n")` 后再跑。）

- [ ] **Step 4: 跑测试确认通过**

Run: `python -m unittest tests.unit.test_run_tests -v 2>&1 | Select-Object -Last 3`
Expected: `OK`（全部用例过）。
再验 CLI：`python run_tests.py --list | Select-Object -First 3; python run_tests.py --list | Measure-Object -Line`
Expected: 列出真实用例（fixtures/smoke 等），行数 ≈ 164（fixtures 59 + conformance 105，以实际为准）。

- [ ] **Step 5: Commit**

```bash
git add run_tests.py tests/unit/test_run_tests.py
git commit -m "✨ feat(tools): add run_tests.py skeleton with discovery, sidecars and ms probe"
```

---

### Task 2: 执行/比对/人类报告 + 过滤（PATTERN 与类别）

**Files:**
- Modify: `run_tests.py`（filter_cases 真实现 + run/compare/report）
- Modify: `tests/unit/test_run_tests.py`（追加）

- [ ] **Step 1: 写失败测试** — 追加到 test_run_tests.py：

```python
class TestPatternFilter(unittest.TestCase):

    def test_substring_and_glob(self) -> None:
        cases = [rt.Case(rel="fixtures/class/animal", path=Path("a.ms")),
                 rt.Case(rel="fixtures/gen/fib", path=Path("b.ms")),
                 rt.Case(rel="conformance/03-expr/literals", path=Path("c.ms"))]

        class Args:  # 最小 namespace（避免 argparse 耦合）
            patterns = ["class"]
            k_expr = None
            fixtures = False
            conformance = False

        self.assertEqual([c.rel for c in rt.filter_cases(cases, Args())], ["fixtures/class/animal"])
        Args.patterns = ["*expr*"]
        self.assertEqual([c.rel for c in rt.filter_cases(cases, Args())], ["conformance/03-expr/literals"])
        Args.patterns = []
        Args.fixtures = True
        self.assertEqual(len(rt.filter_cases(cases, Args())), 2)


class TestCompare(unittest.TestCase):

    def test_first_diff(self) -> None:
        self.assertEqual(rt.first_diff_line("a\nb\n", "a\nc\n"), (2, "b", "c"))
        self.assertEqual(rt.first_diff_line("a\n", "a\nb\n"), (2, "", "b"))
        self.assertEqual(rt.first_diff_line("x", "x"), (0, "", ""))

    def test_needle_hit(self) -> None:
        self.assertTrue(rt.needle_hit("boom", "file:1: boom happened"))
        self.assertFalse(rt.needle_hit("zap", "boom"))


class TestRunCase(unittest.TestCase):

    def test_run_case_callable(self) -> None:
        # run_case 的真实执行依赖 ms.exe：单测层仅锚定接口存在与纯函数（TestCompare）；
        # 端到端行为由 Task 2 Step 4 集成验收覆盖（真实 161 用例）。
        self.assertTrue(callable(rt.run_case))
```

（`import subprocess` 与 `sys` 若未用则删除，保持整洁；本组测试锚定 compare 纯函数与 filter。）

- [ ] **Step 2: 跑测试确认失败**

Run: `python -m unittest tests.unit.test_run_tests -v 2>&1 | Select-Object -Last 3`
Expected: FAIL（first_diff_line/needle_hit/run_case 不存在）。

- [ ] **Step 3: 实现**

`run_tests.py` 追加/替换：

```python
import json
import subprocess
import time


@dataclass
class DiffInfo:
    line: int  # 首个差异行（1 起；0 = 无差异）
    expected: str
    actual: str


@dataclass
class CaseResult:
    case: Case
    status: str  # pass | fail | timeout | error
    reason: str = ""  # 人类可读失败原因（stdout mismatch / exit code / stderr needle / timeout / ...）
    duration_ms: int = 0
    exit_code: int | None = None
    diff: DiffInfo | None = None
    updates: list[str] = field(default_factory=list)  # --update 产生的文件动作（wrote/removed/unchanged）


def first_diff_line(expected: str, actual: str) -> tuple[int, str, str]:
    """首个差异行（1 起，返回 (line, expectedLine, actualLine)）；相等返回 (0, "", "")。"""
    exp_lines = expected.split("\n")
    act_lines = actual.split("\n")
    for i in range(max(len(exp_lines), len(act_lines))):
        e = exp_lines[i] if i < len(exp_lines) else None
        a = act_lines[i] if i < len(act_lines) else None
        if e != a:
            return i + 1, e if e is not None else "(no such line)", a if a is not None else "(no such line)"
    return 0, "", ""


def needle_hit(needle: str, haystack: str) -> bool:
    return needle in haystack


def match_pattern(rel: str, pattern: str) -> bool:
    """含通配符走 fnmatch，否则子串。"""
    if any(ch in pattern for ch in "*?["):
        return fnmatch.fnmatchcase(rel, pattern)
    return pattern in rel


def filter_cases(cases: list[Case], args: argparse.Namespace) -> list[Case]:
    """PATTERN + 类别过滤（-k 在 Task 3 接入）；条件间 AND。"""
    out = cases
    if args.patterns:
        out = [c for c in out if any(match_pattern(c.rel, p) for p in args.patterns)]
    if getattr(args, "fixtures", False) or getattr(args, "conformance", False):
        keep: set[str] = set()
        if args.fixtures:
            keep.add("fixtures")
        if args.conformance:
            keep.add("conformance")
        out = [c for c in out if c.rel.split("/", 1)[0] in keep]
    if args.k_expr:
        pred = compile_k(args.k_expr)  # Task 3；此处先占位抛 ToolError
        out = [c for c in out if pred(c.rel)]
    return out


def run_case(ms_exe: Path, case: Case) -> CaseResult:
    """顺序执行单用例：构造命令 → subprocess.run（timeout）→ 截断 → 比对。"""
    cmd = [str(ms_exe)]
    if case.mode == "ast":
        cmd.append("--dump-ast")
    elif case.mode == "bc":
        cmd.append("dump")
    cmd.extend(case.args)
    cmd.append(str(case.path))
    start = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, timeout=case.timeout, check=False)
    except subprocess.TimeoutExpired:
        return CaseResult(case=case, status="timeout",
                          reason=f"timed out after {case.timeout:g}s", duration_ms=int((time.monotonic() - start) * 1000))
    duration_ms = int((time.monotonic() - start) * 1000)
    stdout = normalize_lf(proc.stdout[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    stderr = normalize_lf(proc.stderr[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    result = CaseResult(case=case, status="pass", duration_ms=duration_ms, exit_code=proc.returncode)
    if case.expect_out is None:
        result.status = "fail"
        result.reason = "missing golden (.out)"
        return result
    diff = first_diff_line(case.expect_out, stdout)
    if diff[0] != 0:
        result.status = "fail"
        result.reason = "stdout mismatch"
        result.diff = DiffInfo(line=diff[0], expected=diff[1], actual=diff[2])
        return result
    if proc.returncode != case.expect_code:
        result.status = "fail"
        result.reason = f"exit code expected {case.expect_code} got {proc.returncode}"
        return result
    if case.err_needle is not None and not needle_hit(case.err_needle, stderr):
        result.status = "fail"
        result.reason = f'stderr missing "{case.err_needle}"'
        return result
    return result


def human_report(results: list[CaseResult], total_duration: float) -> None:
    for r in results:
        if r.status == "pass":
            print(f"PASS {r.case.rel}")
            continue
        line = f"FAIL {r.case.rel}: {r.reason}"
        if r.diff is not None:
            print(line)
            print(f"  first difference at line {r.diff.line}:")
            print(f"  expected: {r.diff.expected}")
            print(f"  actual  : {r.diff.actual}")
            continue
        print(line)
    passed = sum(1 for r in results if r.status == "pass")
    failed = sum(1 for r in results if r.status == "fail")
    timed_out = sum(1 for r in results if r.status == "timeout")
    print(f"{passed} passed, {failed} failed, {timed_out} timeout in {total_duration:.2f}s")
```

`main` 替换执行段：

```python
def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    repo_root = Path(__file__).resolve().parent
    try:
        ms_exe = find_ms_exe(args.ms, repo_root)
        cases = discover_cases(repo_root, args.timeout_default)
        matched = filter_cases(cases, args)
        if not matched:
            raise ToolError("no cases matched the given filters")
        if args.list:
            for case in matched:
                print(case.rel)
            return 0
        results: list[CaseResult] = []
        start = time.monotonic()
        for case in matched:
            results.append(run_case(ms_exe, case))
        total = time.monotonic() - start
        if args.format == "json":
            print(json_report(results, total, args.update))
        else:
            human_report(results, total)
        return 0 if all(r.status == "pass" for r in results) else 1
    except ToolError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
```

（`json_report` 与 `compile_k` 本任务先以最小占位存在——`json_report` 返回空串会破坏 JSON 模式，故 Task 2 内 `--format json` 直接 `raise ToolError("json format arrives in Task 3")` 防呆；`compile_k` 同理 `raise ToolError("-k arrives in Task 3")`。）

- [ ] **Step 4: 集成验收（真实 161 用例）**

Run: `cmake --build build --config Debug 2>&1 | Select-Object -Last 1; python run_tests.py 2>&1 | Select-Object -Last 2`
Expected: 末行 `164 passed, 0 failed, 0 timeout in ...s`（数量以 `--list` 实测为准，fixtures+conformance 全集）。
再验过滤：`python run_tests.py class` → 仅 class 相关；`python run_tests.py --fixtures | Select-Object -Last 1`。

- [ ] **Step 5: Commit**

```bash
git add run_tests.py tests/unit/test_run_tests.py
git commit -m "✨ feat(tools): run cases with golden compare, diff report and filters"
```

---

### Task 3: -k 表达式 + JSON 输出 + --update + 全量验收

**Files:**
- Modify: `run_tests.py`（compile_k/json_report/update_golden + main 接线）
- Modify: `tests/unit/test_run_tests.py`（追加）

- [ ] **Step 1: 写失败测试** — 追加：

```python
class TestKExpr(unittest.TestCase):

    def test_truth_table(self) -> None:
        pred = rt.compile_k("class and not mro")
        self.assertTrue(pred("fixtures/class/animal"))
        self.assertFalse(pred("fixtures/class/mro_basic"))
        pred = rt.compile_k("class or gen")
        self.assertTrue(pred("fixtures/gen/fib"))
        self.assertFalse(pred("conformance/03-expr"))
        pred = rt.compile_k("(class or gen) and not bc")
        self.assertFalse(pred("fixtures/class/bc_dump"))
        self.assertTrue(pred("fixtures/class/animal"))

    def test_syntax_error(self) -> None:
        with self.assertRaises(rt.ToolError):
            rt.compile_k("class and")
        with self.assertRaises(rt.ToolError):
            rt.compile_k("((class")


class TestUpdate(unittest.TestCase):

    def test_update_decision(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            base = Path(td) / "c"
            base.mkdir()
            (base / "c.ms").write_text("", encoding="utf-8")
            out = base / "c.out"
            code = base / "c.code"
            err = base / "c.err"
            out.write_text("old\n", encoding="utf-8")
            code.write_text("9\n", encoding="utf-8")
            actions = rt.update_golden(case_path=base / "c.ms", stdout="new\n", exit_code=0, stderr="")
            self.assertEqual((base / "c.out").read_text(encoding="utf-8"), "new\n")
            self.assertFalse(code.exists())
            self.assertFalse(err.exists())
            self.assertIn("wrote", " ".join(actions))
            actions = rt.update_golden(case_path=base / "c.ms", stdout="new\n", exit_code=3, stderr="SyntaxError: x\n")
            self.assertEqual((base / "c.code").read_text(encoding="utf-8"), "3\n")
            self.assertEqual((base / "c.err").read_text(encoding="utf-8"), "SyntaxError: x\n")
            self.assertTrue(any("wrote" in a for a in actions))
```

- [ ] **Step 2: 跑测试确认失败**

Run: `python -m unittest tests.unit.test_run_tests -v 2>&1 | Select-Object -Last 3`
Expected: FAIL（compile_k/update_golden 不存在）。

- [ ] **Step 3: 实现**

`run_tests.py` 文件头 import 区追加 `from collections.abc import Callable`（compile_k 及其内部解析函数的返回类型），然后追加：

```python
def compile_k(expr: str) -> Callable[[str], bool]:
    """pytest 风格布尔表达式：and/or/not、括号、裸项=子串。语法错抛 ToolError。"""
    tokens = _tokenize_k(expr)
    if not tokens:
        raise ToolError("empty -k expression")
    pos = 0

    def peek() -> str | None:
        return tokens[pos] if pos < len(tokens) else None

    def take() -> str:
        nonlocal pos
        if pos >= len(tokens):
            raise ToolError(f"unexpected end of -k expression: {expr!r}")
        tok = tokens[pos]
        pos += 1
        return tok

    def parse_or() -> Callable[[str], bool]:
        left = parse_and()
        while peek() == "or":
            take()
            right = parse_and()
            left = (lambda l, r: lambda s: l(s) or r(s))(left, right)
        return left

    def parse_and() -> Callable[[str], bool]:
        left = parse_not()
        while peek() == "and":
            take()
            right = parse_not()
            left = (lambda l, r: lambda s: l(s) and r(s))(left, right)
        return left

    def parse_not() -> Callable[[str], bool]:
        if peek() == "not":
            take()
            inner = parse_not()
            return (lambda f: lambda s: not f(s))(inner)
        return parse_atom()

    def parse_atom() -> Callable[[str], bool]:
        tok = peek()
        if tok is None:
            raise ToolError(f"unexpected end of -k expression: {expr!r}")
        if tok == "(":
            take()
            inner = parse_or()
            if take() != ")":
                raise ToolError(f"missing ')' in -k expression: {expr!r}")
            return inner
        if tok in ("and", "or", "not", ")"):
            raise ToolError(f"unexpected {tok!r} in -k expression: {expr!r}")
        take()
        return (lambda t: lambda s: t in s)(tok)

    pred = parse_or()
    if pos != len(tokens):
        raise ToolError(f"trailing tokens in -k expression: {expr!r}")
    return pred


def _tokenize_k(expr: str) -> list[str]:
    """括号单字符切分 + 空白分隔词元（保留 and/or/not 关键字供语法层判定）。"""
    tokens: list[str] = []
    buf: list[str] = []
    for ch in expr:
        if ch == "(" or ch == ")":
            if buf:
                tokens.append("".join(buf))
                buf = []
            tokens.append(ch)
        elif ch.isspace():
            if buf:
                tokens.append("".join(buf))
                buf = []
        else:
            buf.append(ch)
    if buf:
        tokens.append("".join(buf))
    return tokens


def update_golden(case_path: Path, stdout: str, exit_code: int, stderr: str) -> list[str]:
    """--update 决策：.out 恒同步；.code 非 0 写/为 0 删；.err 非空写/空删。返回动作清单。"""
    actions: list[str] = []
    base = case_path.with_suffix("")
    out = base.with_suffix(".out")
    if not out.exists() or out.read_text(encoding="utf-8") != stdout:
        out.write_text(stdout, encoding="utf-8", newline="\n")
        actions.append(f"wrote {out.name}")
    code = base.with_suffix(".code")
    if exit_code != 0:
        if not code.exists() or code.read_text(encoding="utf-8").strip() != str(exit_code):
            code.write_text(f"{exit_code}\n", encoding="utf-8", newline="\n")
            actions.append(f"wrote {code.name}")
    elif code.exists():
        code.unlink()
        actions.append(f"removed {code.name}")
    err = base.with_suffix(".err")
    if stderr:
        needle = stderr.split("\n", 1)[0]
        if not err.exists() or err.read_text(encoding="utf-8").split("\n", 1)[0] != needle:
            err.write_text(needle + "\n", encoding="utf-8", newline="\n")
            actions.append(f"wrote {err.name}")
    elif err.exists():
        err.unlink()
        actions.append(f"removed {err.name}")
    return actions


def json_report(results: list[CaseResult], total_duration: float, update: bool) -> str:
    payload = {
        "summary": {
            "total": len(results),
            "passed": sum(1 for r in results if r.status == "pass"),
            "failed": sum(1 for r in results if r.status == "fail"),
            "timeout": sum(1 for r in results if r.status == "timeout"),
            "duration_s": round(total_duration, 3),
            "update": update,
        },
        "cases": [
            {
                "name": r.case.rel,
                "status": r.status,
                "reason": r.reason or None,
                "duration_ms": r.duration_ms,
                "exit_code": r.exit_code,
                "diff": {"line": r.diff.line, "expected": r.diff.expected, "actual": r.diff.actual}
                if r.diff
                else None,
                "updates": r.updates or None,
            }
            for r in results
        ],
    }
    return json.dumps(payload, ensure_ascii=False, indent=2)
```

`main` 的 `--update` 接线与 `--format json` / `compile_k` 防呆移除，最终形态如下——`CaseResult` 先加三个字段（`raw_stdout: str = ""`、`raw_stderr: str = ""`、`raw_exit: int | None = None`，run_case 内填充原始输出）；执行循环：

```python
        results: list[CaseResult] = []
        start = time.monotonic()
        for case in matched:
            if args.update and case.mode != "golden":
                results.append(CaseResult(case=case, status="pass", reason="skipped-update"))
                continue
            result = run_case(ms_exe, case)
            if args.update and result.status in ("pass", "fail"):
                # 以实际输出同步 golden；timeout/error 不动 golden（产物不可信）
                result.updates = update_golden(case.path, result.raw_stdout, result.raw_exit or 0,
                                               result.raw_stderr)
            results.append(result)
        total = time.monotonic() - start
```

`human_report` 增参 `update: bool = False`：update 模式逐用例打印 `<rel>: <动作列表或 "unchanged">`（skipped-update 打 `skipped (snapshot)`），末尾统计不变。`--format json` 分支调用真实 `json_report(results, total, args.update)`；`filter_cases` 中 `compile_k` 防呆替换为真实实现调用。

- [ ] **Step 4: 全量验收**

1. 单测：`python -m unittest tests.unit.test_run_tests -v` → OK（全部）。
2. 全量：`python run_tests.py` → 全过（与 ctest 结果一致；数量与 Task 2 相同）。
3. 破坏验证：临时把某 `.out` 改错一字节（如 `tests/fixtures/class/animal.out` 的 `Cat` → `Dog`）→ `python run_tests.py class` 应 FAIL 且 diff 指向该行 → `python run_tests.py class --update` 恢复 → `python run_tests.py class` 全过 → `git status --short tests/` 应干净（update 精确还原）。
4. `-k`：`python run_tests.py -k "class and not mro"` → 子集全过；`python run_tests.py -k "class and"` → 退出码 2 + error 信息。
5. JSON：`python run_tests.py --fixtures --format json | python -c "import json,sys; d=json.load(sys.stdin); print(d['summary'])"` → 合法 summary。
6. 零匹配：`python run_tests.py no_such_case_xyz` → 退出码 2。
7. ctest 无回归：`ctest --test-dir build -C Debug` → 161/161。

- [ ] **Step 5: Commit**

```bash
git add run_tests.py tests/unit/test_run_tests.py
git commit -m "✨ feat(tools): add -k filter, json output and golden update mode"
```

---

## 完成后验证（Definition of Done）

1. `python -m unittest tests.unit.test_run_tests -v` 全绿。
2. `python run_tests.py` 全量通过（数量 = fixtures+conformance 全集，与 ctest 一致）。
3. `python run_tests.py --list`、`PATTERN`、`-k`、`--fixtures/--conformance`、`--format json`、`--update`（破坏→修复往返）、退出码 0/1/2 各验证一次。
4. `ctest --test-dir build -C Debug` 161/161 无回归。
5. `git diff --check` 干净；run_tests.py PEP 8（无尾随空白、LF、UTF-8 无 BOM）、完整类型标注、`X | None` 写法。
6. 提交序列完整（3 个功能提交 + 文档提交）。

## 备注（执行者须知）

- `run_tests.py` 的运行目录恒为仓库根（`Path(__file__).resolve().parent` 定位 tests/ 与 build/），不依赖 CWD。
- 与 test_runner.c 的语义差异仅一处刻意为之：过滤零匹配退出码 2（ctest 侧无此概念）；golden 比对语义（模式判定/侧文件/归一化/needle）零差异。
- `.ast`/`.bc` 快照用例在 `--update` 下标记 `skipped-update`（快照再生成归 gen_ast_snapshots.py / gen_bc_snapshots.py）。
- Python 3.14 目标下避免 3.11+ 之外的新语法依赖；`dataclass`/`field`/`X | None` 均为稳定特性。

