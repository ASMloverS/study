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
    args = build_arg_parser().parse_args(argv)
    repo_root = Path(__file__).resolve().parent
    cases = discover_cases(repo_root, args.timeout_default)
    matched = filter_cases(cases, args)  # Task 2 真实现；本任务直通
    if args.list:
        for case in matched:
            print(case.rel)
        return 0
    ms_exe = find_ms_exe(args.ms, repo_root)  # --list 先于探测返回；Task 2 移入 try 块
    print(f"{len(matched)} cases matched")  # Task 2 起替换为执行（ms_exe 即执行目标）
    return 0


def filter_cases(cases: list[Case], args: argparse.Namespace) -> list[Case]:
    return cases  # Task 2 占位直通


if __name__ == "__main__":
    sys.exit(main())
