#!/usr/bin/env python3
"""run_tests.py — MS 脚本 golden 用例独立入口（不依赖 cmake/ctest）。

用法：
  python run_tests.py                          # 全量跑 tests/fixtures + tests/conformance
  python run_tests.py class *mro*               # 名称子串/通配过滤
  python run_tests.py -k "class and not mro"   # pytest 风格布尔表达式
  python run_tests.py --fixtures --list        # 只列 fixtures 用例
  python run_tests.py --update                 # 生成/修复 golden（.ast/.bc 快照除外）
  python run_tests.py --format json            # 机器可读输出
  <case>.env 侧文件（KEY=VALUE 逐行）→ 子进程环境逐键注入（T027 GC fixture 用）

退出码：0 全过；1 有失败/超时；2 环境错误（找不到 ms.exe、-k 语法错、零匹配）。
  --update 修复过失败后仍退出 1，重跑确认转绿。
语义对齐 tools/test_runner.c（.ast→--dump-ast、.bc→dump、.err 首行子串针、CRLF 归一）。
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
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
    msc_mode: bool = False  # T025：<case>.mscache 双跑缓存模式
    msc_min_hits: int = 0  # .mscache 首行：run2 最少命中数
    gc_stats: bool = False  # T026：<case>.gcstats 侧文件在场 → 注入 MS_VM_STATS=1（GC 统计针串用例）
    gc_major_min: int | None = None  # T027 Step 6.8：.gcstats 首行 "major>=N" → 统计行 major 计数须 >= N
    env_vars: dict[str, str] = field(default_factory=dict)  # T027：<case>.env 侧文件（每行 KEY=VALUE，逐键注入）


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
    raw_stdout: str = ""  # 实际输出（截断+LF 归一）：--update 同步 golden 的数据源
    raw_stderr: str = ""
    raw_exit: int | None = None
    updates: list[str] = field(default_factory=list)  # --update 文件动作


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


def parse_gc_major_threshold(side_text: str) -> int | None:
    """T027 Step 6.8：.gcstats 首行 "major>=N"（N 十进制正整数，允许行尾空白）→ N；其它形态 → None（仅注入）。

    对齐 test_runner.c parseGcStatsThreshold：只看首行；行尾空白只认空格/Tab/CR，首部空白不算该形态；
    N 超出 64 位即饱和（同 C 的 ULLONG_MAX）——≥20 位阈值下两跑器失败信息一致。
    """
    first = side_text.split("\n", 1)[0]
    digits = first[len("major>="):].rstrip(" \t\r") if first.startswith("major>=") else ""
    if not (digits.isascii() and digits.isdigit()):  # 只认 ASCII 数字（str.isdigit 收阿拉伯-印度数字等）
        return None
    value = min(int(digits), 2**64 - 1)  # 溢出饱和：镜像 C 的 ULLONG_MAX
    return value if value > 0 else None  # "major>=0" 非正整数


def gc_major_failure(stderr: str, min_major: int) -> str | None:
    """T027 Step 6.8：stderr 须有 "gc: minor=… major=M" 统计行且 M >= min_major（对齐 test_runner.c gcMajorMeets）。

    达标返回 None；否则返回含期望与实得的失败原因（"stats threshold: major>=<N> got <M>"，缺统计行 got <missing>）。
    .err 针串 "gc: major=" 在 major=0 的统计行也命中——故只认 "gc: minor=" 所在行内的首个 " major="，跨行不算。
    """
    got: int | None = None
    line_at = stderr.find("gc: minor=")
    major_at = stderr.find(" major=", line_at) if line_at >= 0 else -1
    if major_at >= 0 and "\n" not in stderr[line_at:major_at]:
        digits_at = major_at + len(" major=")
        stop = digits_at
        while stop < len(stderr) and "0" <= stderr[stop] <= "9":
            stop += 1
        if stop > digits_at:
            got = int(stderr[digits_at:stop])
    if got is None:
        return f"stats threshold: major>={min_major} got <missing>"
    return None if got >= min_major else f"stats threshold: major>={min_major} got {got}"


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
    msc_file = case.path.with_suffix(".mscache")
    if msc_file.exists():  # T025：双跑缓存模式（阈值取首行整数，缺省 0）
        case.msc_mode = True
        first = msc_file.read_text(encoding="utf-8").split("\n", 1)[0].strip()
        try:
            case.msc_min_hits = int(first)
        except ValueError:
            case.msc_min_hits = 0
    gcstats_file = case.path.with_suffix(".gcstats")
    if gcstats_file.exists():  # T026：在场即注入（对齐 test_runner.c）；T027 Step 6.8：首行 "major>=N" 为阈值
        case.gc_stats = True
        case.gc_major_min = parse_gc_major_threshold(gcstats_file.read_text(encoding="utf-8"))
    env_file = case.path.with_suffix(".env")  # T027：.env 侧文件逐键注入（.mscache 双跑模式不并用）
    if env_file.exists():
        for line in normalize_lf(env_file.read_text(encoding="utf-8")).split("\n"):
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, _, value = line.partition("=")
            if key.strip():
                case.env_vars[key.strip()] = value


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
            rel_path = path.relative_to(tests)
            # T024/T025 目录型用例：与 cmake/Tests.cmake 同规则——仅 fixtures/modules|cache/<case>/main.ms
            # 注册，其余（含更深嵌套与 helper）为被导入文件
            if group == "fixtures" and len(rel_path.parts) > 1 and rel_path.parts[1] in ("modules", "cache"):
                if len(rel_path.parts) != 4 or rel_path.parts[3] != "main.ms":
                    continue
            rel = rel_path.with_suffix("").as_posix()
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


def compile_k(expr: str) -> Callable[[str], bool]:
    """pytest 风格布尔表达式：and/or/not、括号、裸项=子串。语法错抛 ToolError。"""
    tokens = _tokenize_k(expr)
    if not tokens:
        raise ToolError(f"empty -k expression: {expr!r}")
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
    """括号单字符切分 + 空白分隔词元（and/or/not 关键字由语法层判定）。"""
    tokens: list[str] = []
    buf: list[str] = []
    for ch in expr:
        if ch in "()":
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


def filter_cases(cases: list[Case], args: argparse.Namespace) -> list[Case]:
    """PATTERN（OR 组合）+ 类别过滤 + -k 布尔表达式；条件组间 AND。零匹配由 main 判定。"""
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
        pred = compile_k(args.k_expr)
        out = [c for c in out if pred(c.rel)]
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
    if case.msc_mode:  # T025：双跑缓存模式独立流程（对齐 test_runner.c runCaseMscache）
        return run_case_cache(ms_exe, case)
    cmd = [str(ms_exe)]
    if case.mode == "ast":
        cmd.append("--dump-ast")
    elif case.mode == "bc":
        cmd.append("dump")
    cmd.extend(case.args)
    cmd.append(str(case.path))
    env = dict(os.environ)
    env["MS_CACHE_OFF"] = "1"  # T025：golden 默认禁缓存（确定性；.mscache 用例走独立流程）
    if case.gc_stats:  # T026：GC 统计 stderr 针串用例（env 为副本，天然免还原——C 版为进程级需还原）
        env["MS_VM_STATS"] = "1"
    env.update(case.env_vars)  # T027：.env 逐键注入（同键以 .env 为准）
    start = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, timeout=case.timeout, check=False, env=env)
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
                        exit_code=proc.returncode, raw_stdout=stdout, raw_stderr=stderr,
                        raw_exit=proc.returncode)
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
    if case.gc_major_min is not None:  # T027 Step 6.8：守护"并发 major 已触发"而非"统计行被打印"
        reason = gc_major_failure(stderr, case.gc_major_min)
        if reason is not None:
            result.status = "fail"
            result.reason = reason
            return result
    return result


def run_case_cache(ms_exe: Path, case: Case) -> CaseResult:
    """T025 .mscache 模式：临时缓存目录双跑，第二跑开 MS_VM_STATS 断言命中数。

    非 stale 用例两跑输出均须等于 golden（缓存零语义影响，09 §6）；
    .mscache.stale = 首行目标文件 + 余下新内容：两跑之间改写、跑后恢复（工作树零污染）。
    """
    cmd = [str(ms_exe)]
    cmd.extend(case.args)
    cmd.append(str(case.path))
    env = dict(os.environ)
    env.pop("MS_CACHE_OFF", None)
    cache_tmp = tempfile.mkdtemp(prefix="mscache_")
    env["MS_CACHE_DIR"] = cache_tmp
    start = time.monotonic()
    backup: bytes | None = None
    stale_target: Path | None = None
    try:
        try:
            proc1 = subprocess.run(cmd, capture_output=True, timeout=case.timeout, check=False, env=env)
        except subprocess.TimeoutExpired:
            elapsed = int((time.monotonic() - start) * 1000)
            return CaseResult(case=case, status="timeout", reason=f"timed out after {case.timeout:g}s",
                              duration_ms=elapsed)
        stale_spec = case.path.with_suffix(".mscache.stale")
        if stale_spec.exists():
            text = stale_spec.read_text(encoding="utf-8")
            head, _, rest = text.partition("\n")
            stale_target = case.path.parent / head
            backup = stale_target.read_bytes()
            stale_target.write_text(rest, encoding="utf-8", newline="\n")
        env["MS_VM_STATS"] = "1"
        try:
            proc2 = subprocess.run(cmd, capture_output=True, timeout=case.timeout, check=False, env=env)
        finally:
            if backup is not None and stale_target is not None:
                stale_target.write_bytes(backup)
        duration_ms = int((time.monotonic() - start) * 1000)
    except subprocess.TimeoutExpired:
        elapsed = int((time.monotonic() - start) * 1000)
        return CaseResult(case=case, status="timeout", reason=f"timed out after {case.timeout:g}s",
                          duration_ms=elapsed)
    finally:
        shutil.rmtree(cache_tmp, ignore_errors=True)
    stdout1 = normalize_lf(proc1.stdout[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    stdout2 = normalize_lf(proc2.stdout[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    stderr2 = normalize_lf(proc2.stderr[:OUTPUT_CAP].decode("utf-8", errors="replace"))
    result = CaseResult(case=case, status="pass", duration_ms=duration_ms,
                        exit_code=proc2.returncode, raw_stdout=stdout2, raw_stderr=stderr2,
                        raw_exit=proc2.returncode)
    if case.expect_out is None:
        result.status = "fail"
        result.reason = "missing golden (.out)"
        return result
    if backup is None and stdout1 != case.expect_out:  # 非 stale：两跑同 golden
        result.status = "fail"
        result.reason = "run1 stdout mismatch (cache must not change semantics)"
        result.diff = DiffInfo(line=first_diff_line(case.expect_out, stdout1)[0],
                               expected=first_diff_line(case.expect_out, stdout1)[1],
                               actual=first_diff_line(case.expect_out, stdout1)[2])
        return result
    if stdout2 != case.expect_out:
        result.status = "fail"
        result.reason = "run2 stdout mismatch"
        diff = first_diff_line(case.expect_out, stdout2)
        result.diff = DiffInfo(line=diff[0], expected=diff[1], actual=diff[2])
        return result
    if proc2.returncode != case.expect_code:
        result.status = "fail"
        result.reason = f"exit code expected {case.expect_code} got {proc2.returncode}"
        return result
    if case.err_needle is not None and not needle_hit(case.err_needle, stderr2):
        result.status = "fail"
        result.reason = f'stderr missing "{case.err_needle}"'
        return result
    hits: int | None = None
    for line in stderr2.split("\n"):
        if line.startswith("vm: cache hit="):
            digits = line.partition("=")[2].split()[0] if line.partition("=")[2].split() else ""
            if digits.isdigit():
                hits = int(digits)
            break
    if hits is None:
        result.status = "fail"
        result.reason = "run2 stderr missing cache stats line"
        return result
    if hits < case.msc_min_hits:
        result.status = "fail"
        result.reason = f"cache hits {hits} < required {case.msc_min_hits}"
        return result
    return result


def strip_path_prefix(line: str, case_path: Path) -> str:
    """剥离 stderr 首行的脚本路径前缀与 行:列 定位符（针须路径无关，语料既定约定）。

    形如 "<abs或相对路径>:<行>:<列>: <消息>" / "<路径>:<行>: <消息>" / "<路径>: <消息>"；
    无匹配前缀则原样返回。
    """
    for prefix in (
        str(case_path),
        case_path.as_posix(),
        case_path.name,
    ):
        if line.startswith(prefix):
            rest = line[len(prefix):]
            if rest.startswith(":"):
                rest = rest[1:]
                # 依序吃掉至多两个 "<数字>:" 定位段（行:列 / 行）
                for _ in range(2):
                    head, sep, tail = rest.partition(":")
                    if head.isdigit() and sep:
                        rest = tail.lstrip(" ")
                    else:
                        break
                return rest.lstrip(" ")
    return line


def update_golden(case_path: Path, stdout: str, exit_code: int, stderr: str,
                  fix_err: bool = True) -> list[str]:
    """--update 决策：.out 恒同步；.code 非 0 写/为 0 删；.err 为路径无关子串针（剥前缀），
    仅 fix_err（用例失败需修复）且针缺失/失效时重建，绿树零改写。"""
    actions: list[str] = []
    out = case_path.with_suffix(".out")
    if not out.exists() or out.read_text(encoding="utf-8") != stdout:
        out.write_text(stdout, encoding="utf-8", newline="\n")
        actions.append(f"wrote {out.name}")
    code = case_path.with_suffix(".code")
    if exit_code != 0:
        if not code.exists() or code.read_text(encoding="utf-8").strip() != str(exit_code):
            code.write_text(f"{exit_code}\n", encoding="utf-8", newline="\n")
            actions.append(f"wrote {code.name}")
    elif code.exists():
        code.unlink()
        actions.append(f"removed {code.name}")
    err = case_path.with_suffix(".err")
    if fix_err:
        if stderr:
            needle = strip_path_prefix(stderr.split("\n", 1)[0], case_path)
            current = err.read_text(encoding="utf-8").split("\n", 1)[0] if err.exists() else None
            if current is None or not needle_hit(current, stderr):
                err.write_text(needle + "\n", encoding="utf-8", newline="\n")
                actions.append(f"wrote {err.name}")
        elif err.exists():
            err.unlink()
            actions.append(f"removed {err.name}")
    return actions


def human_report(results: list[CaseResult], total_duration: float, update: bool = False) -> None:
    for r in results:
        if update:
            # --update 模式以文件动作行代替 PASS/FAIL；未被更新的失败仍走 FAIL 块
            if r.reason == "skipped-update":
                print(f"skipped (snapshot) {r.case.rel}")
                continue
            if r.updates:
                print(f"{r.case.rel}: {'; '.join(r.updates)}")
                continue
            if r.status == "pass":
                print(f"unchanged {r.case.rel}")
                continue
        elif r.status == "pass":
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


def json_report(results: list[CaseResult], total_duration: float, update: bool) -> str:
    payload = {
        "summary": {
            "total": len(results),
            "passed": sum(1 for r in results if r.status == "pass"),
            "failed": sum(1 for r in results if r.status == "fail"),
            "timeout": sum(1 for r in results if r.status == "timeout"),
            "error": sum(1 for r in results if r.status == "error"),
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
                "diff": (
                    {"line": r.diff.line, "expected": r.diff.expected, "actual": r.diff.actual}
                    if r.diff
                    else None
                ),
                "updates": r.updates or None,
            }
            for r in results
        ],
    }
    return json.dumps(payload, ensure_ascii=False, indent=2)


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
        ms_exe = find_ms_exe(args.ms, repo_root)  # --list 无需 ms.exe（先于探测返回）
        results: list[CaseResult] = []
        start = time.monotonic()
        for case in matched:
            if args.update and case.mode != "golden":
                results.append(CaseResult(case=case, status="pass", reason="skipped-update"))
                continue
            result = run_case(ms_exe, case)
            if args.update and result.status in ("pass", "fail"):
                # 以实际输出同步 golden；timeout/error 的产物不可信，不更新。
                # .err 为子串针：仅在用例失败需修复时重建（fix_err），绿树零改写
                result.updates = update_golden(case.path, result.raw_stdout, result.raw_exit or 0,
                                               result.raw_stderr, fix_err=result.status == "fail")
            results.append(result)
        total = time.monotonic() - start
        if args.format == "json":
            print(json_report(results, total, args.update))
        else:
            human_report(results, total, update=args.update)
        return 0 if all(r.status == "pass" for r in results) else 1
    except ToolError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
