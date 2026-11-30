"""tools/fuzz_gc.py 单测（标准库 unittest，零依赖）。

运行：python -m unittest tests.unit.test_fuzz_gc -v
生成器确定性与单次运行判据为纯逻辑用例；端到端一致性用例在找不到 ms 可执行文件时跳过。
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import ModuleType
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def _load() -> ModuleType:  # tools/ 不是包：按文件路径加载模块
    spec = importlib.util.spec_from_file_location("fuzz_gc", ROOT / "tools" / "fuzz_gc.py")
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _config_of(env: dict[str, str], configs: dict[str, dict[str, str]]) -> str:
    """由子进程 env 反推正在运行的配置：覆盖键全部匹配且最多者胜（default 无覆盖键，兜底）。"""
    name = "default"
    for cand, over in configs.items():
        if len(over) > len(configs[name]) and all(env.get(k) == v for k, v in over.items()):
            name = cand
    return name


def _check_seed_with_fake_runs(
    outcome: dict[str, tuple[int, bytes, bytes] | None],
    envs: list[dict[str, str]] | None = None,
    archived: dict[str, str] | None = None,
) -> list[str]:
    """以 env（而非调用序号）区分配置的假 subprocess.run：outcome 把配置名映射到 (code, stdout, stderr)；None = 超时。

    archived 若给出，调用后填入 out 目录下留档的全部文件（相对路径 → 内容；通过时为空）。
    """
    fuzz = _load()

    def fake_run(
        cmd: list[str], capture_output: bool, timeout: float, check: bool, env: dict[str, str]
    ) -> subprocess.CompletedProcess[bytes]:
        if envs is not None:
            envs.append(dict(env))
        result = outcome.get(_config_of(env, fuzz.CONFIGS), (0, b"1\n", b""))
        if result is None:
            raise subprocess.TimeoutExpired(cmd, timeout)
        code, out, err = result
        return subprocess.CompletedProcess(cmd, code, stdout=out, stderr=err)

    with mock.patch.object(fuzz.subprocess, "run", side_effect=fake_run), tempfile.TemporaryDirectory() as td:
        reasons = fuzz.check_seed(Path("ms"), 1, Path(td), fuzz.CONFIGS, 300.0)
        if archived is not None:
            for path in sorted(Path(td).rglob("*")):
                if path.is_file():
                    archived[path.relative_to(td).as_posix()] = path.read_text(encoding="utf-8")
        return reasons


class TestGenerate(unittest.TestCase):

    def test_same_seed_same_text(self) -> None:
        fuzz = _load()
        self.assertEqual(fuzz.generate(42), fuzz.generate(42))

    def test_seed_varies(self) -> None:
        fuzz = _load()
        self.assertNotEqual(fuzz.generate(1), fuzz.generate(2))

    def test_structure(self) -> None:
        fuzz = _load()
        text = fuzz.generate(7)
        self.assertTrue(text.startswith("// fuzz_gc seed=7\n"))
        self.assertEqual(text.count("\nfor i in range("), 1)  # 单层主循环
        self.assertTrue(
            text.endswith(
                "print(len(maps) + len(ints) + len(strs) + len(fns) + len(nodes) + len(weak) + len(parked))\n"
            )
        )

    def test_parked_generator_shape_is_generated(self) -> None:  # 半消费停放 / 恢复两条语句各以权重 1 可达
        texts = [_load().generate(seed) for seed in range(1, 21)]
        self.assertTrue(any("parked.append(" in text for text in texts))
        self.assertTrue(any("parked.pop(0)" in text for text in texts))


class TestClassify(unittest.TestCase):

    def test_accepts_clean_run(self) -> None:
        self.assertIsNone(_load().classify(0, "1\n", ""))

    def test_flags_sanitizer_report(self) -> None:
        reason = _load().classify(0, "", "==1==ERROR: AddressSanitizer: heap-use-after-free")
        self.assertIsNotNone(reason)
        self.assertIn("sanitizer", reason)

    def test_flags_compile_error(self) -> None:
        self.assertIn("compile", _load().classify(3, "", "") or "")

    def test_flags_runtime_error(self) -> None:
        self.assertIn("runtime error", _load().classify(1, "", "IndexError: x") or "")

    def test_flags_crash_exit_code(self) -> None:
        self.assertIn("3221225477", _load().classify(3221225477, "", "") or "")


class TestEndToEnd(unittest.TestCase):

    def test_configs_agree(self) -> None:
        fuzz = _load()
        try:
            ms = fuzz.find_ms(None, ROOT)
        except fuzz.ToolError:
            self.skipTest("ms executable not built")
        with tempfile.TemporaryDirectory() as td:
            for seed in (1, 2, 3):
                # 验证判据管线端到端可用，不压规模：iterations=20 让 forcegc 保持亚秒级
                self.assertEqual(
                    fuzz.check_seed(ms, seed, Path(td), fuzz.CONFIGS, 60.0, iterations=20), [], f"seed {seed}"
                )


class TestCheckSeed(unittest.TestCase):

    def test_flags_stdout_diff_between_configs(self) -> None:  # 判据锚定：跨配置 stdout 不一致必须被报出
        reasons = _check_seed_with_fake_runs({"forcegc": (0, b"2\n", b"")})
        self.assertEqual(reasons, ["[forcegc] stdout/exit differs from [default]"])

    def test_flags_exit_code_diff_between_configs(self) -> None:  # 判据锚定：退出码不一致同样必须被报出
        reasons = _check_seed_with_fake_runs({"forcegc": (1, b"1\n", b"IndexError: x")})
        self.assertEqual(reasons, ["[forcegc] runtime error: IndexError: x", "[forcegc] stdout/exit differs from [default]"])

    def test_equal_code_and_stdout_pass_despite_differing_stderr(self) -> None:  # stderr 不参与比对
        configs = _load().CONFIGS
        reasons = _check_seed_with_fake_runs({name: (1, b"", f"boom {name}\n".encode()) for name in configs})
        self.assertEqual(reasons, [f"[{name}] runtime error: boom {name}" for name in configs])

    def test_timeout_is_not_reported_as_crash(self) -> None:  # 挂起 / 过慢不得混入崩溃码
        reasons = _check_seed_with_fake_runs({"stress": None})
        self.assertEqual(reasons, ["[stress] timeout after 300s (slow or hung — review)"])

    def test_timeout_skips_consistency_comparison(self) -> None:  # 无输出可比：不参与比对，基准顺延
        reasons = _check_seed_with_fake_runs({"default": None})
        self.assertEqual(reasons, ["[default] timeout after 300s (slow or hung — review)"])

    def test_failure_archives_per_config_outputs(self) -> None:  # 差异长什么样须随脚本留档
        fuzz = _load()
        archived: dict[str, str] = {}
        _check_seed_with_fake_runs({"forcegc": (0, b"2\n", b"")}, archived=archived)
        expected = {"failures/fuzz_1.ms": fuzz.generate(1)}
        expected.update({f"failures/fuzz_1.ms.{name}.txt": "exit code: 0\nstdout:\n1\n" for name in fuzz.CONFIGS})
        expected["failures/fuzz_1.ms.forcegc.txt"] = "exit code: 0\nstdout:\n2\n"
        self.assertEqual(archived, expected)

    def test_passing_seed_archives_nothing(self) -> None:
        archived: dict[str, str] = {}
        self.assertEqual(_check_seed_with_fake_runs({}, archived=archived), [])
        self.assertEqual(archived, {})

    def test_archive_records_timeout_as_TIMEOUT(self) -> None:
        archived: dict[str, str] = {}
        _check_seed_with_fake_runs({"stress": None}, archived=archived)
        self.assertEqual(archived["failures/fuzz_1.ms.stress.txt"], "exit code: TIMEOUT\nstdout:\n")
        self.assertEqual(archived["failures/fuzz_1.ms.default.txt"], "exit code: 0\nstdout:\n1\n")

    def test_archive_records_nonzero_exit_code(self) -> None:
        archived: dict[str, str] = {}
        _check_seed_with_fake_runs({"major": (1, b"partial\n", b"IndexError: x")}, archived=archived)
        self.assertEqual(archived["failures/fuzz_1.ms.major.txt"], "exit code: 1\nstdout:\npartial\n")

    def test_archive_stdout_is_capped_at_OUTPUT_CAP(self) -> None:
        fuzz = _load()
        archived: dict[str, str] = {}
        _check_seed_with_fake_runs({"forcegc": (0, b"x" * (fuzz.OUTPUT_CAP + 500), b"")}, archived=archived)
        self.assertEqual(archived["failures/fuzz_1.ms.forcegc.txt"], "exit code: 0\nstdout:\n" + "x" * fuzz.OUTPUT_CAP)

    def test_child_env_is_scrubbed_of_shell_switches(self) -> None:  # shell 残留的 MS_* 不得让矩阵静默坍缩
        fuzz = _load()
        envs: list[dict[str, str]] = []
        with mock.patch.dict(os.environ, {"MS_GC_STRESS": "1", "MS_GC_FULL_FLOOR": "12345"}):
            self.assertEqual(_check_seed_with_fake_runs({}, envs), [])
        for env in envs:  # 子进程 env 里的 MS_* 只剩 MS_CACHE_OFF 与该配置自己的覆盖
            name = _config_of(env, fuzz.CONFIGS)
            self.assertEqual(
                {k: v for k, v in env.items() if k.startswith("MS_")}, {"MS_CACHE_OFF": "1", **fuzz.CONFIGS[name]}, name
            )


class TestRunOnce(unittest.TestCase):

    def test_timeout_returns_none_sentinel(self) -> None:  # 不与 POSIX 的 -1（SIGHUP 的 returncode）重叠
        fuzz = _load()

        def fake_run(cmd: list[str], **kw: object) -> subprocess.CompletedProcess[bytes]:
            raise subprocess.TimeoutExpired(cmd, 1.0)

        with mock.patch.object(fuzz.subprocess, "run", side_effect=fake_run):
            self.assertEqual(fuzz.run_once(Path("ms"), Path("s.ms"), {}, 1.0), (None, "", "TIMEOUT"))


class TestMain(unittest.TestCase):

    def test_summary_prints_seed_range(self) -> None:  # 夜跑出问题时须能从日志拿到种子区间
        fuzz = _load()
        for first, expected in ((1, "fuzz_gc: seeds 1-3, 3 scripts x 5 configs, 0 failed,"), (41, "fuzz_gc: seeds 41-43,")):
            out = io.StringIO()
            with self.subTest(seed=first), tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(out):
                with mock.patch.object(fuzz, "check_seed", return_value=[]):
                    fuzz.main(["--ms", __file__, "--seed", str(first), "--count", "3", "--out", td])
            self.assertIn(expected, out.getvalue())

    def test_progress_line_per_batch(self) -> None:  # 长浸泡期间日志不能为零
        fuzz = _load()
        out = io.StringIO()
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(out):
            with mock.patch.object(fuzz, "check_seed", return_value=[]):
                fuzz.main(["--ms", __file__, "--count", "10", "--jobs", "1", "--out", td])  # 每批 jobs*8 = 8 个
        lines = [line.split(", 0 failed")[0] for line in out.getvalue().splitlines() if "fuzz_gc: batch " in line]
        self.assertEqual(lines, ["fuzz_gc: batch seeds 1-8 done", "fuzz_gc: batch seeds 9-10 done"])

    def test_internal_error_is_reported_not_raised(self) -> None:  # 单个 seed 抛异常不得中断整轮
        fuzz = _load()
        out = io.StringIO()

        def flaky(ms: Path, seed: int, out_dir: Path, configs: dict[str, dict[str, str]], timeout: float) -> list[str]:
            if seed == 2:
                raise RuntimeError("boom")
            return []

        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(out):
            with mock.patch.object(fuzz, "check_seed", side_effect=flaky):
                code = fuzz.main(["--ms", __file__, "--count", "3", "--out", td])
        self.assertEqual(code, 1)
        self.assertIn("fuzz_gc: batch seeds 1-3 done, 1 failed,", out.getvalue())
        self.assertIn("FAIL seed 2: internal error: RuntimeError('boom')", out.getvalue())

    def test_argparse_validation(self) -> None:  # --jobs 夹到 [1, 256]；负数 / 非浸泡下 --count < 1 为用法错误
        fuzz = _load()
        self.assertEqual(fuzz._parse_args(["--jobs", "999"]).jobs, 256)
        self.assertEqual(fuzz._parse_args(["--jobs", "0"]).jobs, 1)
        self.assertEqual(fuzz._parse_args(["--hours", "1", "--count", "0"]).count, 0)  # 浸泡模式忽略 --count
        for argv in (["--count", "-1"], ["--hours", "-1"], ["--timeout", "-1"], ["--count", "0"]):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as cm:
                fuzz._parse_args(argv)
            self.assertEqual(cm.exception.code, 2)

    def test_reports_unencodable_failure_reason(self) -> None:  # GBK 控制台下报告阶段不得 UnicodeEncodeError
        fuzz = _load()
        reason = "[stress] runtime error: boom \ufffd\u03f5"  # run_once 以 replace 解码 stderr 可得的字符
        raw = io.BytesIO()
        with mock.patch.object(fuzz, "check_seed", return_value=[reason]), tempfile.TemporaryDirectory() as td:
            out = io.TextIOWrapper(raw, encoding="gbk")
            with contextlib.redirect_stdout(out):
                code = fuzz.main(["--ms", __file__, "--count", "1", "--out", td])
            out.flush()
        self.assertEqual(code, 1)
        self.assertIn("FAIL seed 1: [stress] runtime error: boom \\ufffd\\u03f5", raw.getvalue().decode("gbk"))


if __name__ == "__main__":
    unittest.main()
