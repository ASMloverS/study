#!/usr/bin/env python3
"""fuzz_gc.py — GC 随机脚本模糊（T027，roadmap 期 7 出口标准）。

随机生成确定性的 ms 脚本（种子可复现），逐个在多种 GC 配置下运行：同一脚本的 stdout 与退出码在各配置下
必须一致，且不得崩溃或出现 sanitizer 报告——GC 配置只改变回收时机，不得改变程序可观察行为。

用法：
  python tools/fuzz_gc.py --count 1000                 # 1000 个脚本 × 全部配置
  python tools/fuzz_gc.py --seed 7 --count 20 --jobs 4
  python tools/fuzz_gc.py --hours 24                   # 时长模式：到时为止
  python tools/fuzz_gc.py --configs default,forcegc    # 配置子集

退出码：0 全部通过；1 存在崩溃 / 输出不一致 / 生成脚本不可编译；2 环境错误（找不到 ms 可执行文件等）。
失败脚本保留在 --out 目录的 failures/ 子目录（--out 缺省为临时目录，路径打印在摘要里），并逐配置附
<脚本名>.<配置名>.txt（退出码与 stdout）。
"""

from __future__ import annotations

import argparse
import concurrent.futures
import io
import os
import random
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from pathlib import Path

EXE_NAME = "ms.exe" if os.name == "nt" else "ms"
RUN_TIMEOUT_S = 300.0  # 单次运行上限：探测挂起的运行上限而非正确性判据，宁松勿紧——过紧只会把慢尾误报为失败
# 依据：Debug 下 MS_FORCE_GC=1 每安全点一次完整同步周期，慢尾单线程已达 51 s，32 路并发下再翻倍
# 比对用输出的裁剪上限：capture_output=True 已把全部输出读入内存，此上限只截断参与比对的字节，并不限制内存占用
OUTPUT_CAP = 1 << 20
SANITIZER_NEEDLES = ("AddressSanitizer", "LeakSanitizer", "UndefinedBehaviorSanitizer", "runtime error:")
# ms 约定退出码（27 §10）：0 正常 / 1 运行时错误 / 3 编译错误；其余（含负数信号）视为崩溃

# GC 配置矩阵（T027 spec §12）：缺省 / 最小 nursery / 诊断压测 / 每安全点强制 full / 压低 pacer 下限的并发 major
CONFIGS: dict[str, dict[str, str]] = {
    "default": {},
    "young4k": {"MS_GC_YOUNG_KB": "4"},
    "stress": {"MS_GC_STRESS": "1"},
    "forcegc": {"MS_FORCE_GC": "1"},
    "major": {"MS_GC_FULL_FLOOR": "4096", "MS_GC_YOUNG_KB": "16"},
}


class ToolError(Exception):
    """环境/用法错误（退出码 2）。"""


# 脚本前导：类型安全的负载（map / 闭包 / 生成器 / 实例）；{seed} 为占位符
PRELUDE = """// fuzz_gc seed={seed}
class Node {
    var v, next

    func __init__(v) {
        this.v = v
        this.next = nil
    }
}

class Box {
    func noop() -> 0
}

func make(i) {
    return {"id": i, "tag": "t" + str(i % 13), "items": [i, i * 2]}
}

func* gen(n) {
    for j in range(n) {
        yield j
    }
}

func* genHold(n) {
    var items = [n, n * 2, n + 1]
    for j in range(n) {
        yield items[j % 3] + j
    }
}

func mkCounter(n) {
    return func() { n += 1; return n }
}

var maps = []
var ints = []
var strs = []
var fns = []
var nodes = []
var weak = []
var parked = []
var table = {}
var sink = 0
"""


def generate(seed: int, iterations: int = 120) -> str:
    """生成一个确定性脚本：同 (seed, iterations) 恒产生同一文本；每条语句只以确定性方式改写 sink。"""
    rng = random.Random(seed)
    iv = "i"  # 主循环变量
    # 局部变量以语句序号 k 命名：同作用域内不重复 var

    def s_map(k: int) -> list[str]:
        return [f"maps.append(make({iv} % 100000))"]

    def s_map_nil(k: int) -> list[str]:  # 断链：制造 old 垃圾
        return [f"if len(maps) > 3 {{ maps[({iv} * 3) % len(maps)] = nil }}"]

    def s_map_read(k: int) -> list[str]:
        return [
            "if len(maps) > 0 {",
            f"    var v{k} = maps[({iv} * 5) % len(maps)]",
            f"    if v{k} is nil {{",
            "        sink = sink + 1",
            "    } else {",
            f'        sink = sink + v{k}["id"] + len(v{k}["items"])',
            "    }",
            "}",
        ]

    def s_ints(k: int) -> list[str]:
        return [f"ints.append(({iv} * 7) % 1000)"]

    def s_ints_pop(k: int) -> list[str]:
        return ["if len(ints) > 2 {", "    sink = sink + ints.pop()", "}"]

    def s_ints_edit(k: int) -> list[str]:  # 结构性修改：归并 / 翻转 / 挪位（屏障锁区间）
        choice = k % 4
        if choice == 0:
            return ["if len(ints) > 1 {", "    ints.sort()", "}"]
        if choice == 1:
            return ["if len(ints) > 1 {", "    ints.reverse()", "}"]
        if choice == 2:
            return ["if len(ints) > 0 {", f"    ints.insert(0, {iv} % 50)", "}"]
        return ["if len(ints) > 3 {", "    ints.remove(ints[0])", "}"]

    def s_strs(k: int) -> list[str]:
        return [f'strs.append("s" + str({iv} % 97) + "-" + str({iv} % 7))']

    def s_strs_pop(k: int) -> list[str]:
        return ["if len(strs) > 4 {", f"    var v{k} = strs.pop()", f"    sink = sink + len(v{k})", "}"]

    def s_big(k: int) -> list[str]:  # > 32KB：大对象直入 old
        return [f'var big{k} = "y" * (40000 + {iv} % 100)', f"sink = sink + len(big{k})"]

    def s_fn(k: int) -> list[str]:  # 闭包捕获循环变量（每轮新绑定，04 §4）
        return [f"fns.append(func() {{ return {iv} * 7 + {k} }})"]

    def s_fn_call(k: int) -> list[str]:
        return ["if len(fns) > 0 {", f"    sink = sink + fns[({iv} * 11) % len(fns)]()", "}"]

    def s_counter(k: int) -> list[str]:  # 共享闭合 upvalue
        return [f"var c{k} = mkCounter({iv} % 13)", f"sink = sink + c{k}() + c{k}()"]

    def s_node(k: int) -> list[str]:
        return [f"nodes.append(Node({iv} % 100000))"]

    def s_node_link(k: int) -> list[str]:  # 实例字段写（内联 + 溢出数组两路径之一）
        return [
            "if len(nodes) > 3 {",
            f"    nodes[({iv} * 13) % len(nodes)].next = nodes[({iv} * 17) % len(nodes)]",
            "}",
        ]

    def s_node_read(k: int) -> list[str]:
        return [
            "if len(nodes) > 0 {",
            f"    var nd{k} = nodes[({iv} * 19) % len(nodes)]",
            f"    if nd{k}.next is nil {{",
            "        sink = sink + 1",
            "    } else {",
            f"        sink = sink + nd{k}.next.v",
            "    }",
            "}",
        ]

    def s_table_put(k: int) -> list[str]:
        return [f'table["k" + str({iv} % 23)] = {iv} % 1000']

    def s_table_read(k: int) -> list[str]:
        key = f'"k" + str(({iv} * 7) % 23)'
        return [f"if table.has({key}) {{", f"    sink = sink + table[{key}]", "}"]

    def s_table_remove(k: int) -> list[str]:  # 墓碑：删除屏障路径
        key = f'"k" + str({iv} % 23)'
        return [f"if table.has({key}) {{", f"    table.remove({key})", "}"]

    def s_table_iter(k: int) -> list[str]:
        return ["for kv, vv in table.items() {", "    sink = sink + vv", "}"]

    def s_weak(k: int) -> list[str]:  # 目标被 nodes 强持有：get() 恒非 nil（结果与 GC 时机无关）
        return ["if len(nodes) > 1 {", f"    weak.append(WeakRef(nodes[({iv} * 23) % len(nodes)]))", "}"]

    def s_weak_read(k: int) -> list[str]:
        return [
            "if len(weak) > 0 {",
            f"    var wv{k} = weak[({iv} * 29) % len(weak)].get()",
            f"    if wv{k} is nil {{",
            "        sink = sink + 5",
            "    } else {",
            f"        sink = sink + wv{k}.v",
            "    }",
            "}",
        ]

    def s_weak_garbage(k: int) -> list[str]:  # 弱引用垃圾目标：清理路径，不影响输出
        return [
            f"var tmp{k} = Node({iv})",
            f"var wg{k} = WeakRef(tmp{k})",
            f"tmp{k} = nil",
            f"wg{k} = nil",
        ]

    def s_gen(k: int) -> list[str]:  # 生成器：协程 YIELD 快照路径
        return [f"var g{k} = gen({iv} % 5)", f"for y{k} in g{k} {{", f"    sink = sink + y{k}", "}"]

    def s_gen_park(k: int) -> list[str]:  # 半消费后停放进全局列表：挂起帧（局部持有 young 列表）跨多个 GC 周期存活
        return [
            f"var gp{k} = genHold(3 + {iv} % 6)",
            f"sink = sink + next(gp{k})",
            f"parked.append(gp{k})",
        ]

    def s_gen_resume(k: int) -> list[str]:  # 恢复停放最久者（FIFO）：从上次 yield 处续跑
        return [
            "if len(parked) > 0 {",
            f"    var gr{k} = parked.pop(0)",
            f"    for r{k} in gr{k} {{",
            f"        sink = sink + r{k}",
            "    }",
            "}",
        ]

    def s_box(k: int) -> list[str]:  # 实例字段生长：内联 8 槽 + 溢出数组（T022 Shape 转移链）
        lines = [f"var b{k} = Box()"]
        lines += [f"b{k}.f{j} = {iv} % ({j} + 2)" for j in range(12)]
        lines.append(f"sink = sink + b{k}.f11")
        return lines

    def s_slice(k: int) -> list[str]:
        return [
            "if len(ints) > 3 {",
            f"    var part{k} = ints[0:3]",
            f"    var cat{k} = part{k} + [1, 2]",
            f"    sink = sink + len(cat{k})",
            "}",
        ]

    def s_try(k: int) -> list[str]:  # 下标落在 [len, len+2] 时越界 → IndexError 捕获路径
        return [
            "try {",
            f"    sink = sink + ints[({iv} * 7) % (len(ints) + 3)]",
            "} catch e {",
            "    sink = sink + 1000",
            "}",
        ]

    def s_throw(k: int) -> list[str]:
        return ["try {", '    throw ValueError("boom")', "} catch e {", "    sink = sink + 3", "}"]

    def s_inner_loop(k: int) -> list[str]:  # 嵌套回边：安全点嵌套
        return [f"for j{k} in range({iv} % 4) {{", f"    maps.append(make(j{k}))", f"    sink = sink + j{k}", "}"]

    # 权重：分配类语句加倍（制造晋升与 old 垃圾）
    statements: list[Callable[[int], list[str]]] = [
        s_map, s_map, s_map, s_map_nil, s_map_read, s_ints, s_ints, s_ints_pop, s_ints_edit, s_strs, s_strs,
        s_strs_pop, s_big, s_fn, s_fn, s_fn_call, s_counter, s_node, s_node, s_node_link, s_node_read, s_table_put,
        s_table_put, s_table_read, s_table_remove, s_table_iter, s_weak, s_weak_read, s_weak_garbage, s_gen, s_try,
        s_box, s_slice, s_throw, s_inner_loop, s_gen_park, s_gen_resume,
    ]
    body: list[str] = []
    for k in range(iterations):
        body.extend("    " + line for line in rng.choice(statements)(k))
    tail = (
        f"for i in range({iterations}) {{\n" + "\n".join(body) + "\n}\n\nprint(sink)\n"
        "print(len(maps) + len(ints) + len(strs) + len(fns) + len(nodes) + len(weak) + len(parked))\n"
    )
    return PRELUDE.replace("{seed}", str(seed)) + "\n" + tail


def find_ms(explicit: Path | None, root: Path) -> Path:
    """探测优先级：--ms > 环境变量 MS_EXE > build/Debug > build（run_tests.py 同款）。"""
    if explicit is not None:
        if not explicit.is_file():
            raise ToolError(f"ms executable not found at {explicit}")
        return explicit
    candidates: list[Path] = []
    env = os.environ.get("MS_EXE")
    if env:
        candidates.append(Path(env))
    candidates.append(root / "build" / "Debug" / EXE_NAME)
    candidates.append(root / "build" / EXE_NAME)
    for cand in candidates:
        if cand.is_file():
            return cand
    raise ToolError("ms executable not found; build it first or pass --ms PATH")


def run_once(ms: Path, script: Path, env_over: dict[str, str], timeout: float) -> tuple[int | None, str, str]:
    """执行一次：返回 (退出码, stdout, stderr)；超时退出码为 None（stderr 为 TIMEOUT）。

    stderr 原样返回但不参与跨配置比对：GC 统计行按设计随回收时机变化且只写 stderr，纳入比对会天天假阳性。
    """
    # 先剥离 shell 残留的 MS_* 开关再设本配置的覆盖：否则外层的 MS_GC_STRESS=1 会让 "default" 实际跑 stress，矩阵静默坍缩
    env = {k: v for k, v in os.environ.items() if not k.startswith("MS_")}
    env["MS_CACHE_OFF"] = "1"  # 确定性
    env.update(env_over)
    try:
        proc = subprocess.run([str(ms), str(script)], capture_output=True, timeout=timeout, check=False, env=env)
    except subprocess.TimeoutExpired:
        return None, "", "TIMEOUT"
    out = proc.stdout[:OUTPUT_CAP].decode("utf-8", errors="replace").replace("\r\n", "\n")
    err = proc.stderr[:OUTPUT_CAP].decode("utf-8", errors="replace")
    return proc.returncode, out, err


def classify(code: int, out: str, err: str) -> str | None:
    """单次运行判据：None = 可接受（正常退出且无 sanitizer 报告）；否则返回失败原因。"""
    del out  # 输出一致性由 check_seed 跨配置比对
    for needle in SANITIZER_NEEDLES:
        if needle in err:
            return f"sanitizer report ({needle})"
    if code == 3:
        return "generated script does not compile"
    if code == 1:
        return f"runtime error: {err.splitlines()[0] if err else '(no message)'}"
    if code != 0:
        return f"crash/abnormal exit code {code}"
    return None


def check_seed(
    ms: Path, seed: int, out_dir: Path, configs: dict[str, dict[str, str]], timeout: float, *, iterations: int = 120
) -> list[str]:
    """生成并逐配置运行一个脚本；返回失败原因列表（空 = 通过）。失败脚本留档 failures/。

    留档含逐配置的 <脚本名>.<配置名>.txt（退出码与 stdout；超时记 TIMEOUT）：夜跑在 ASan 下发现的不一致
    本机不可复现时，"差异长什么样"须随脚本一起留下。
    """
    script = out_dir / f"fuzz_{seed}.ms"
    script.write_text(generate(seed, iterations), encoding="utf-8", newline="\n")
    reasons: list[str] = []
    runs: dict[str, tuple[int | None, str]] = {}  # 配置名 → (退出码, stdout)，仅用于失败留档
    baseline: tuple[int, str] | None = None
    base_name = ""
    for name, env_over in configs.items():
        code, out, err = run_once(ms, script, env_over, timeout)
        runs[name] = (code, out)
        if code is None:  # 挂起或过慢均算失败；无输出可比，不参与一致性比对
            reasons.append(f"[{name}] timeout after {timeout:.0f}s (slow or hung — review)")
            continue
        bad = classify(code, out, err)
        if bad is not None:
            reasons.append(f"[{name}] {bad}")
        if baseline is None:
            baseline, base_name = (code, out), name
        elif (code, out) != baseline:
            reasons.append(f"[{name}] stdout/exit differs from [{base_name}]")
    if reasons:
        keep = out_dir / "failures"
        keep.mkdir(exist_ok=True)
        (keep / script.name).write_text(script.read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
        for name, (code, out) in runs.items():  # run_once 返回的 stdout 已按 OUTPUT_CAP 截断
            exit_line = f"exit code: {code}" if code is not None else "exit code: TIMEOUT"
            text = f"{exit_line}\nstdout:\n{out}"
            (keep / f"{script.name}.{name}.txt").write_text(text, encoding="utf-8", newline="\n")
    script.unlink(missing_ok=True)
    return reasons


def _parse_args(argv: list[str] | None) -> argparse.Namespace:
    """命令行解析与校验：--jobs 夹到 [1, 256]；负数、或非浸泡模式下 --count < 1 视为用法错误（退出码 2）。"""
    parser = argparse.ArgumentParser(prog="fuzz_gc.py", description="ms GC random-script fuzzing")
    parser.add_argument("--count", type=int, default=100, help="number of scripts (ignored in --hours mode)")
    parser.add_argument("--seed", type=int, default=1, help="first seed (seeds are consecutive)")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1), help="parallel workers")
    parser.add_argument("--hours", type=float, default=0.0, help="soak duration in hours (0 = --count mode)")
    parser.add_argument("--configs", default="", help="comma-separated subset of config names")
    parser.add_argument("--ms", type=Path, default=None, help="explicit path to ms executable")
    parser.add_argument("--out", type=Path, default=None, help="directory for failing scripts")
    parser.add_argument("--timeout", type=float, default=RUN_TIMEOUT_S, help="per-run timeout in seconds")
    args = parser.parse_args(argv)
    args.jobs = min(256, max(1, args.jobs))
    if args.count < 0:
        parser.error("--count must be >= 0")
    if args.hours < 0:
        parser.error("--hours must be >= 0")
    if args.timeout < 0:
        parser.error("--timeout must be >= 0")
    if args.hours <= 0 and args.count < 1:
        parser.error("--count must be >= 1 when not soaking (--hours 0)")
    return args


def main(argv: list[str] | None = None) -> int:
    # Windows 管道/控制台可能是 GBK：失败原因含 stderr 解码出的非 GBK 字符时，报告阶段不得抛 UnicodeEncodeError
    for stream in (sys.stdout, sys.stderr):
        if isinstance(stream, io.TextIOWrapper):
            stream.reconfigure(errors="backslashreplace")
    args = _parse_args(argv)
    root = Path(__file__).resolve().parents[1]
    try:
        ms = find_ms(args.ms, root)
        names = [name for name in args.configs.split(",") if name] or list(CONFIGS)
        unknown = [name for name in names if name not in CONFIGS]
        if unknown:
            raise ToolError(f"unknown config(s): {', '.join(unknown)}; known: {', '.join(CONFIGS)}")
    except ToolError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    configs = {name: CONFIGS[name] for name in names}
    out_dir = args.out if args.out is not None else Path(tempfile.mkdtemp(prefix="ms_fuzz_gc_"))
    out_dir.mkdir(parents=True, exist_ok=True)
    deadline = time.monotonic() + args.hours * 3600.0 if args.hours > 0.0 else None
    started = time.monotonic()
    done = failed = 0
    failures: list[str] = []
    next_seed = args.seed

    def guarded(seed: int) -> list[str]:  # 单个 seed 的内部错误记为该 seed 的失败，不中断整轮
        try:
            return check_seed(ms, seed, out_dir, configs, args.timeout)
        except Exception as exc:
            return [f"internal error: {exc!r}"]

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        while deadline is not None or done < args.count:
            size = max(1, args.jobs * 8) if deadline is not None else min(max(1, args.jobs * 8), args.count - done)
            batch = list(range(next_seed, next_seed + size))
            next_seed += size
            results = pool.map(guarded, batch)
            for seed, reasons in zip(batch, results, strict=True):
                done += 1
                if reasons:
                    failed += 1
                    failures.append(f"seed {seed}: " + "; ".join(reasons))
            print(  # 长浸泡期间日志不能为零；stdout 接管道时为块缓冲，须显式 flush（failed 为累计值）
                f"fuzz_gc: batch seeds {batch[0]}-{batch[-1]} done, {failed} failed, "
                f"{time.monotonic() - started:.1f}s elapsed",
                flush=True,
            )
            if deadline is not None and time.monotonic() >= deadline:
                break
    seeds = f"seeds {args.seed}-{args.seed + done - 1}" if done else "no seeds"  # 夜跑日志须能拿到种子区间
    print(f"fuzz_gc: {seeds}, {done} scripts x {len(configs)} configs, {failed} failed, {time.monotonic() - started:.1f}s")
    print(f"fuzz_gc: failures kept under {out_dir / 'failures'}")
    for line in failures[:50]:
        print(f"FAIL {line}")
    if failed > 50:
        print(f"... {failed - 50} more")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
