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
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

IS_WINDOWS = os.name == "nt"
MS_EXE_NAME = "ms.exe" if IS_WINDOWS else "ms"
OUTPUT_CAP = 1024 * 1024  # stdout/stderr 比对前截断上限（捕获期仍全量缓冲）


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


@dataclass
class DiffInfo:
    line: int  # 首个差异行（1 起；0 = 无差异）
    expected: str
    actual: str


@dataclass
class CaseResult:
    case: Case
    status: str  # pass | fail | timeout | error
    reason: str = ""  # 人类可读失败原因（stdout mismatch / exit code / stderr needle / timeout）
    duration_ms: int = 0
    exit_code: int | None = None
    diff: DiffInfo | None = None
    updates: list[str] = field(default_factory=list)  # --update 文件动作（Task 3）


def normalize_lf(text: str) -> str:
    """CRLF → LF（孤立 \\r 保留，同 test_runner normalizeLf）。"""
    return text.replace("\r\n", "\n")


def first_diff_line(expected: str, actual: str) -> tuple[int, str, str]:
    """首个差异行（1 起，返回 (行号, 期望行, 实际行)）；相等返回 (0, "", "")。"""
    exp_lines = expected.split("\n")
    act_lines = actual.split("\n")
    for i in range(max(len(exp_lines), len(act_lines))):
        e = exp_lines[i] if i < len(exp_lines) else None
        a = act_lines[i] if i < len(act_lines) else None
        if e != a:
            exp_line = e if e is not None else "(no such line)"
            act_line = a if a is not None else "(no such line)"
            return i + 1, exp_line, act_line
    return 0, "", ""


def needle_hit(needle: str, haystack: str) -> bool:
    return needle in haystack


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
    """按 test_runner 契约填充期望：.ast/.bc 优先定模式，侧文件解析失败一律回退缺省。"""
    # 侧文件一律从 case.path 一步换后缀：链式 with_suffix 会误伤带点词干（a.b.ms → a.ast）
    ast = case.path.with_suffix(".ast")
    bc = case.path.with_suffix(".bc")
    if ast.exists():
        case.mode = "ast"
        case.expect_out = normalize_lf(ast.read_text(encoding="utf-8"))
    elif bc.exists():
        case.mode = "bc"
        case.expect_out = normalize_lf(bc.read_text(encoding="utf-8"))
    out = case.path.with_suffix(".out")
    if case.mode == "golden" and out.exists():  # ast/bc 模式忽略 .out（期望即快照内容）
        case.expect_out = normalize_lf(out.read_text(encoding="utf-8"))
    case.timeout = timeout_default
    timeout_file = case.path.with_suffix(".timeout")
    if timeout_file.exists():
        case.timeout = parse_timeout(timeout_file.read_text(encoding="utf-8"), timeout_default)
    code_file = case.path.with_suffix(".code")
    if code_file.exists():
        case.expect_code = parse_code(code_file.read_text(encoding="utf-8"), 0)
    args_file = case.path.with_suffix(".args")
    if args_file.exists():
        case.args = args_file.read_text(encoding="utf-8").split()
    err_file = case.path.with_suffix(".err")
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


def match_pattern(rel: str, pattern: str) -> bool:
    """含通配符走 fnmatch，否则子串。"""
    if any(ch in pattern for ch in "*?["):
        return fnmatch.fnmatchcase(rel, pattern)
    return pattern in rel


def filter_cases(cases: list[Case], args: argparse.Namespace) -> list[Case]:
    """PATTERN（OR 组合）+ 类别过滤 + -k（Task 3 接入）；条件组间 AND。零匹配由 main 判定。"""
    out = cases
    if args.patterns:
        out = [c for c in out if any(match_pattern(c.rel, p) for p in args.patterns)]
    if args.fixtures or args.conformance:
        keep: set[str] = set()
        if args.fixtures:
            keep.add("fixtures")
        if args.conformance:
            keep.add("conformance")
        out = [c for c in out if c.rel.split("/", 1)[0] in keep]
    if args.k_expr:
        raise ToolError("-k expression support arrives in Task 3")  # Task 3 替换
    return out


def find_ms_exe(explicit: Path | None, repo_root: Path) -> Path:
    """探测优先级：--ms > 环境变量 MS_EXE > build/Debug > build；--ms 显式给出但无效立即失败。"""
    build_debug = repo_root / "build" / "Debug" / MS_EXE_NAME
    build_root = repo_root / "build" / MS_EXE_NAME
    if explicit is not None:
        if not explicit.is_file():
            raise ToolError(f"ms executable not found at {explicit}")
        return explicit
    candidates: list[Path] = []
    env = os.environ.get("MS_EXE")
    if env:
        candidates.append(Path(env))  # 环境变量仅是提示，无效则继续尝试 build 候选
    candidates.append(build_debug)
    candidates.append(build_root)
    for cand in candidates:
        if cand.is_file():
            return cand
    raise ToolError(
        "ms executable not found; tried MS_EXE hint and build paths:\n"
        f"  {build_debug}\n"
        f"  {build_root}\n"
        "build it first (cmake --build build --config Debug) or pass --ms PATH"
    )


def run_case(ms_exe: Path, case: Case) -> CaseResult:
    """顺序执行单用例：构造命令 → subprocess.run（timeout）→ 截断 → 归一 → 比对。"""
    # 参数顺序与 test_runner.c 相异（模式旗标先于 .args，C 版在后）：语料无 .ast/.bc+.args 组合，
    # 且 ms.c 仅识别位于 argv[1] 的模式旗标，现有语料下两种顺序等价。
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
        elapsed = int((time.monotonic() - start) * 1000)
        return CaseResult(case=case, status="timeout", reason=f"timed out after {case.timeout:g}s",
                          duration_ms=elapsed)
    except OSError as exc:
        elapsed = int((time.monotonic() - start) * 1000)
        return CaseResult(case=case, status="error", reason=f"failed to execute: {exc}",
                          duration_ms=elapsed)
    duration_ms = int((time.monotonic() - start) * 1000)
    stdout = normalize_lf(proc.stdout[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    stderr = normalize_lf(proc.stderr[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    result = CaseResult(case=case, status="pass", duration_ms=duration_ms,
                        exit_code=proc.returncode)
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
    errors = sum(1 for r in results if r.status == "error")
    print(f"{passed} passed, {failed} failed, {timed_out} timeout, {errors} error"
          f" in {total_duration:.2f}s")


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="run_tests.py", description="run MS golden test cases (fixtures + conformance)"
    )
    parser.add_argument("patterns", nargs="*", help="substring or glob match on case rel path")
    parser.add_argument(
        "-k", dest="k_expr", metavar="EXPR",
        help="boolean filter: and/or/not, parens, bare substrings"
    )
    parser.add_argument("--fixtures", action="store_true", help="restrict to tests/fixtures")
    parser.add_argument("--conformance", action="store_true", help="restrict to tests/conformance")
    parser.add_argument(
        "--update", action="store_true",
        help="write/fix golden files (.ast/.bc skipped)"
    )
    parser.add_argument("--format", choices=("human", "json"), default="human")
    parser.add_argument("--ms", type=Path, default=None, help="explicit path to ms executable")
    parser.add_argument("--list", action="store_true", help="list matching cases and exit")
    parser.add_argument("--timeout-default", type=float, default=10.0, metavar="SEC")
    return parser


def main(argv: list[str] | None = None) -> int:
    # 非 UTF-8 控制台（如 cp936）下失败 diff 可能含 U+FFFD：替换而非崩溃
    sys.stdout.reconfigure(errors="replace")
    sys.stderr.reconfigure(errors="replace")
    args = build_arg_parser().parse_args(argv)
    repo_root = Path(__file__).resolve().parent
    try:
        cases = discover_cases(repo_root, args.timeout_default)
        matched = filter_cases(cases, args)
        if not matched:
            raise ToolError("no cases matched the given filters")
        if args.list:
            for case in matched:
                print(case.rel)
            return 0
        ms_exe = find_ms_exe(args.ms, repo_root)  # --list 无需 ms.exe（保持 Task 1 不变式）
        if args.format == "json":
            raise ToolError("json format arrives in Task 3")  # Task 3 替换
        results: list[CaseResult] = []
        start = time.monotonic()
        for case in matched:
            results.append(run_case(ms_exe, case))
        total = time.monotonic() - start
        human_report(results, total)
        return 0 if all(r.status == "pass" for r in results) else 1
    except ToolError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
