"""tools/fuzz_gc.py 单测（标准库 unittest，零依赖）。

运行：python -m unittest tests.unit.test_fuzz_gc -v
生成器确定性与单次运行判据为纯逻辑用例；端到端一致性用例在找不到 ms 可执行文件时跳过。
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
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
        self.assertTrue(text.endswith("print(len(maps) + len(ints) + len(strs) + len(fns) + len(nodes) + len(weak))\n"))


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

    @staticmethod
    def _with_hanging_configs(hung: set[int]) -> list[str]:
        """按调用序号识别配置（default=0 … major=4）：命中者抛 TimeoutExpired，其余正常输出 "1\\n"。"""
        fuzz = _load()
        order = iter(range(len(fuzz.CONFIGS)))

        def fake_run(
            cmd: list[str], capture_output: bool, timeout: float, check: bool, env: dict[str, str]
        ) -> subprocess.CompletedProcess[bytes]:
            if next(order) in hung:
                raise subprocess.TimeoutExpired(cmd, timeout)
            return subprocess.CompletedProcess(cmd, 0, stdout=b"1\n", stderr=b"")

        with mock.patch.object(fuzz.subprocess, "run", side_effect=fake_run), tempfile.TemporaryDirectory() as td:
            return fuzz.check_seed(Path("ms"), 1, Path(td), fuzz.CONFIGS, 300.0)

    def test_timeout_is_not_reported_as_crash(self) -> None:  # 挂起 / 过慢不得混入崩溃码
        self.assertEqual(self._with_hanging_configs({2}), ["[stress] timeout after 300s (slow or hung — review)"])

    def test_timeout_skips_consistency_comparison(self) -> None:  # 无输出可比：不参与比对，基准顺延
        self.assertEqual(self._with_hanging_configs({0}), ["[default] timeout after 300s (slow or hung — review)"])


class TestMain(unittest.TestCase):

    def test_summary_prints_seed_range(self) -> None:  # 夜跑出问题时须能从日志拿到种子区间
        fuzz = _load()
        for first, expected in ((1, "fuzz_gc: seeds 1-3, 3 scripts x 5 configs, 0 failed,"), (41, "fuzz_gc: seeds 41-43,")):
            out = io.StringIO()
            with self.subTest(seed=first), tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(out):
                with mock.patch.object(fuzz, "check_seed", return_value=[]):
                    fuzz.main(["--ms", __file__, "--seed", str(first), "--count", "3", "--out", td])
            self.assertIn(expected, out.getvalue())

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
