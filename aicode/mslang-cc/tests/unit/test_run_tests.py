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
