"""run_tests.py 纯逻辑单测（标准库 unittest，零依赖）。

运行：python -m unittest tests.unit.test_run_tests -v
被测对象以 import 方式引入（run_tests.py 位于仓库根，unittest 从仓库根运行可直访）。
"""

from __future__ import annotations

import os
import unittest
from pathlib import Path
from unittest import mock

import run_tests as rt


def make_case_tree(root: Path) -> None:
    """构造最小用例树：fixtures 4 例（plain 黄金、full 侧文件全套、dotted.name 带点词干、
    byte .bc 快照）、conformance 2 例（tok 黄金 + snap .ast 快照附误导 .out）。"""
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
    (fx / "full.env").write_text("MS_GC_X=1\n# c\nMS_GC_Y=a b\n", encoding="utf-8")
    (fx / "dotted.name.ms").write_text("", encoding="utf-8")
    (fx / "dotted.name.out").write_text("D\n", encoding="utf-8")
    (fx / "byte.ms").write_text("1\n", encoding="utf-8")
    (fx / "byte.bc").write_text("dump\n", encoding="utf-8")
    conf = root / "tests" / "conformance" / "lex"
    conf.mkdir(parents=True)
    (conf / "tok.ms").write_text("1\n", encoding="utf-8")
    (conf / "tok.out").write_text("1\n", encoding="utf-8")
    (conf / "snap.ms").write_text("1\n", encoding="utf-8")
    (conf / "snap.ast").write_text("(module)\n", encoding="utf-8")
    (conf / "snap.out").write_text("WRONG\n", encoding="utf-8")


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
                "fixtures/demo/byte",
                "fixtures/demo/dotted.name",
                "fixtures/demo/full",
                "fixtures/demo/plain",
            ],
        )
        by_rel = {c.rel: c for c in cases}
        snap = by_rel["conformance/lex/snap"]
        self.assertEqual(snap.mode, "ast")
        self.assertEqual(snap.expect_out, "(module)\n")  # .ast 内容即期望（.out 误导文件被忽略）
        byte = by_rel["fixtures/demo/byte"]
        self.assertEqual(byte.mode, "bc")
        self.assertEqual(byte.expect_out, "dump\n")
        dotted = by_rel["fixtures/demo/dotted.name"]
        self.assertEqual(dotted.mode, "golden")
        self.assertEqual(dotted.expect_out, "D\n")  # 带点词干：侧文件必须命中 dotted.name.out
        full = by_rel["fixtures/demo/full"]
        self.assertEqual(full.mode, "golden")
        self.assertEqual(full.args, ["--trace"])
        self.assertEqual(full.timeout, 7.0)
        self.assertEqual(full.expect_code, 3)
        self.assertEqual(full.err_needle, "SyntaxError: boom")
        plain = by_rel["fixtures/demo/plain"]
        self.assertEqual(plain.expect_out, "1\n")


class TestProbe(unittest.TestCase):

    def test_probe_missing(self) -> None:
        import tempfile
        no_ms_env = {k: v for k, v in os.environ.items() if k != "MS_EXE"}
        with tempfile.TemporaryDirectory() as td:
            with mock.patch.dict(os.environ, no_ms_env, clear=True):
                with self.assertRaises(rt.ToolError) as cm:
                    rt.find_ms_exe(None, repo_root=Path(td))
            self.assertIn("ms executable not found", str(cm.exception))
            with self.subTest(explicit="explicit invalid fails fast"):
                with mock.patch.dict(os.environ, no_ms_env, clear=True):
                    with self.assertRaises(rt.ToolError) as cm:
                        rt.find_ms_exe(Path(td) / "nope.exe", repo_root=Path(td))
                self.assertIn(str(Path(td) / "nope.exe"), str(cm.exception))

    def test_probe_build_debug(self) -> None:
        import tempfile
        no_ms_env = {k: v for k, v in os.environ.items() if k != "MS_EXE"}
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            exe = root / "build" / "Debug" / ("ms.exe" if rt.IS_WINDOWS else "ms")
            exe.parent.mkdir(parents=True)
            exe.write_bytes(b"")
            with mock.patch.dict(os.environ, no_ms_env, clear=True):
                self.assertEqual(rt.find_ms_exe(None, repo_root=root), exe)


class TestSidecarParse(unittest.TestCase):

    def test_timeout_invalid_falls_back(self) -> None:
        self.assertEqual(rt.parse_timeout("not-a-number\n", 4.0), 4.0)

    def test_code_invalid_falls_back(self) -> None:
        self.assertEqual(rt.parse_code("", 0), 0)


class TestPatternFilter(unittest.TestCase):

    def test_substring_glob_and_category(self) -> None:
        cases = [
            rt.Case(rel="fixtures/class/animal", path=Path("a.ms")),
            rt.Case(rel="fixtures/gen/fib", path=Path("b.ms")),
            rt.Case(rel="conformance/03-expr/literals", path=Path("c.ms")),
        ]

        # 参数桩：过滤条件以类属性承载，断言间直接改写（用例内刻意共享）
        class Args:
            patterns: list[str] = []
            k_expr: str | None = None
            fixtures: bool = False
            conformance: bool = False

        self.assertEqual(
            [c.rel for c in rt.filter_cases(cases, Args())], [c.rel for c in cases]
        )
        Args.patterns = ["class"]
        self.assertEqual([c.rel for c in rt.filter_cases(cases, Args())], ["fixtures/class/animal"])
        Args.patterns = ["*expr*"]
        self.assertEqual(
            [c.rel for c in rt.filter_cases(cases, Args())], ["conformance/03-expr/literals"]
        )
        Args.patterns = []
        Args.fixtures = True
        self.assertEqual(len(rt.filter_cases(cases, Args())), 2)
        Args.conformance = True
        self.assertEqual(len(rt.filter_cases(cases, Args())), 3)


class TestCompare(unittest.TestCase):

    def test_first_diff(self) -> None:
        self.assertEqual(rt.first_diff_line("a\nb\n", "a\nc\n"), (2, "b", "c"))
        self.assertEqual(rt.first_diff_line("a\n", "a\nb\n"), (2, "", "b"))
        self.assertEqual(rt.first_diff_line("x", "x"), (0, "", ""))
        self.assertEqual(rt.first_diff_line("a", "a\n"), (2, "(no such line)", ""))

    def test_needle_hit(self) -> None:
        self.assertTrue(rt.needle_hit("boom", "file:1: boom happened"))
        self.assertFalse(rt.needle_hit("zap", "boom"))

    def test_match_pattern(self) -> None:
        self.assertTrue(rt.match_pattern("fixtures/class/animal", "class"))
        self.assertTrue(rt.match_pattern("fixtures/class/animal", "fixtures/class/*"))
        self.assertFalse(rt.match_pattern("fixtures/gen/fib", "class"))
        self.assertFalse(rt.match_pattern("fixtures/gen/fib", "*nope*"))


class TestHumanReport(unittest.TestCase):

    def test_layout_with_replacement_char(self) -> None:
        # U+FFFD（ms 输出坏 UTF-8 经 errors="replace" 产生）在 FAIL 报告中的版面锚定；
        # CLI 层防崩溃由 main() 开头的 reconfigure(errors="replace") 负责（cp936 人工验收覆盖）。
        import io
        from contextlib import redirect_stdout
        case = rt.Case(rel="x/y", path=Path("y.ms"))
        result = rt.CaseResult(case=case, status="fail", reason="stdout mismatch",
                               diff=rt.DiffInfo(line=1, expected="a", actual="\ufffd"))
        buf = io.BytesIO()
        wrapper = io.TextIOWrapper(buf, encoding="ascii", errors="replace")
        with redirect_stdout(wrapper):
            rt.human_report([result], 0.01)
        wrapper.flush()
        out = buf.getvalue()
        self.assertIn(b"FAIL x/y: stdout mismatch", out)
        self.assertIn(b"first difference at line 1:", out)
        self.assertIn(b"expected: a", out)
        self.assertIn(b"actual  : ?", out)  # U+FFFD 经 replace 编码为 '?'
        self.assertIn(b"0 passed, 1 failed, 0 timeout, 0 error in 0.01s", out)


class TestRunCase(unittest.TestCase):

    def test_run_case_callable(self) -> None:
        # run_case 的真实执行依赖 ms.exe：单测层仅锚定接口；端到端由 Step 4 集成验收覆盖。
        self.assertTrue(callable(rt.run_case))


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
            base = Path(td)
            ms_file = base / "c.ms"
            ms_file.write_text("", encoding="utf-8")
            out = base / "c.out"
            code = base / "c.code"
            err = base / "c.err"
            out.write_text("old\n", encoding="utf-8")
            code.write_text("9\n", encoding="utf-8")
            actions = rt.update_golden(case_path=ms_file, stdout="new\n", exit_code=0, stderr="")
            self.assertEqual(out.read_text(encoding="utf-8"), "new\n")
            self.assertFalse(code.exists())
            self.assertFalse(err.exists())
            self.assertTrue(any(a.startswith("wrote") for a in actions))
            actions = rt.update_golden(case_path=ms_file, stdout="new\n", exit_code=3,
                                       stderr="SyntaxError: x\nmore")
            self.assertEqual(code.read_text(encoding="utf-8"), "3\n")
            self.assertEqual(err.read_text(encoding="utf-8"), "SyntaxError: x\n")
            self.assertTrue(any(a.startswith("wrote") for a in actions))

    def test_update_err_needle_policy(self) -> None:
        # .err 是路径无关子串针（同 test_runner.c）：绿树零改写；针失效才剥路径前缀重建
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            ms_file = base / "c.ms"
            ms_file.write_text("", encoding="utf-8")
            err = base / "c.err"
            stderr = f"{ms_file}:1:1: boom\ntrace"  # ms.exe 实际以 str(case_path) 为前缀
            err.write_text("boom\n", encoding="utf-8")
            rt.update_golden(case_path=ms_file, stdout="", exit_code=0, stderr=stderr,
                             fix_err=False)
            self.assertEqual(err.read_text(encoding="utf-8"), "boom\n")  # 绿树不重建针
            rt.update_golden(case_path=ms_file, stdout="", exit_code=0, stderr=stderr)
            self.assertEqual(err.read_text(encoding="utf-8"), "boom\n")  # 针命中即不重写
            err.write_text("stale\n", encoding="utf-8")
            actions = rt.update_golden(case_path=ms_file, stdout="", exit_code=0, stderr=stderr)
            self.assertEqual(err.read_text(encoding="utf-8"), "boom\n")  # 重建针不含路径前缀
            self.assertIn("wrote c.err", actions)


class TestStripPathPrefix(unittest.TestCase):

    def test_locators_and_bare(self) -> None:
        case = Path("C:/a/b/c.ms")
        self.assertEqual(rt.strip_path_prefix("C:/a/b/c.ms:1:1: boom", case), "boom")
        self.assertEqual(rt.strip_path_prefix("C:/a/b/c.ms:2: SyntaxError: x", case),
                         "SyntaxError: x")
        self.assertEqual(rt.strip_path_prefix("c.ms:3: msg", case), "msg")  # 文件名前缀
        self.assertEqual(rt.strip_path_prefix("boom happened", case), "boom happened")

    def test_separator_variants(self) -> None:
        win = Path("C:/a/b/c.ms")
        self.assertEqual(rt.strip_path_prefix("C:\\a\\b\\c.ms:1:1: boom", win), "boom")
        self.assertEqual(rt.strip_path_prefix("C:/a/b/c.ms: boom", win), "boom")  # 无行号
        posix = Path("/tmp/t/c.ms")
        self.assertEqual(rt.strip_path_prefix("/tmp/t/c.ms:7:9: msg", posix), "msg")


class TestEnvSidecar(unittest.TestCase):

    def test_load_env_sidecar(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            cases = {c.rel: c for c in rt.discover_cases(root, 10.0)}
            self.assertEqual(cases["fixtures/demo/full"].env_vars, {"MS_GC_X": "1", "MS_GC_Y": "a b"})
            self.assertEqual(cases["fixtures/demo/plain"].env_vars, {})

    def test_run_case_injects_env(self) -> None:
        import tempfile
        import sys  # 模块顶部未导入 sys；用例内补（同 tempfile 的既有写法）
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            fx = root / "tests" / "fixtures" / "demo"
            # 用 Python 自身充当假 ms：<case>.ms 即脚本，回显注入的环境变量
            (fx / "full.ms").write_text(
                "import os\n"
                "print(os.environ.get('MS_GC_X', 'unset'), os.environ.get('MS_GC_Y', 'unset'))\n",
                encoding="utf-8",
            )
            for side in ("full.args", "full.err", "full.code"):
                (fx / side).unlink()
            (fx / "full.out").write_text("1 a b\n", encoding="utf-8")
            case = {c.rel: c for c in rt.discover_cases(root, 10.0)}["fixtures/demo/full"]
            self.assertIsNone(os.environ.get("MS_GC_X"))
            result = rt.run_case(Path(sys.executable), case)
            self.assertEqual(result.status, "pass", result.reason)
            self.assertIsNone(os.environ.get("MS_GC_X"))  # 注入只作用于子进程（env 为副本）


class TestGcStatsThreshold(unittest.TestCase):
    """T027 Step 6.8：.gcstats 首行阈值断言（对齐 test_runner.c parseGcStatsThreshold / gcMajorMeets）。"""

    STATS = (
        "vm: instrs=9\n"
        "gc: minor=16 promoted=1217408 major=3\n"
        "gc: major=3 stw1 p50=43us p99=69us stw2 p50=15us p99=15us\n"
    )

    def test_parse_first_line(self) -> None:
        self.assertEqual(rt.parse_gc_major_threshold("major>=2\n"), 2)
        self.assertEqual(rt.parse_gc_major_threshold("major>=12 \t\r\n"), 12)  # 行尾空白：空格/Tab/CR
        self.assertEqual(rt.parse_gc_major_threshold("major>=3"), 3)  # 无尾换行
        # 溢出饱和（对齐 test_runner.c 的 ULLONG_MAX）：20 位数字 → 2**64 - 1，两跑器失败信息一致
        self.assertEqual(rt.parse_gc_major_threshold("major>=99999999999999999999"), 18446744073709551615)
        # 其它形态 → None（现行为：仅注入）：空 / 空白 / 非正整数 / 无数字 / 尾随垃圾 / 首部空白 / 大小写 / 非首行
        rejects = ("", " \t\n", "major>=0\n", "major>=\n", "major>=2x\n", " major>=2", "Major>=2\n",
                   "\nmajor>=2", "major>= 2\n", "major>=2 x\n", "major>=\u0662\n")  # 末项：非 ASCII 数字不算
        for text in rejects:
            with self.subTest(text=text):
                self.assertIsNone(rt.parse_gc_major_threshold(text))

    def test_three_states(self) -> None:
        self.assertIsNone(rt.gc_major_failure(self.STATS, 2))  # 达标
        self.assertIsNone(rt.gc_major_failure(self.STATS, 3))  # 边界：M == N
        self.assertEqual(rt.gc_major_failure(self.STATS, 9), "stats threshold: major>=9 got 3")  # 未达
        # major=0 时 "gc: major=0" 统计行同样命中 .err 针串 "gc: major="——断言须取 minor 行上的计数
        zero = "gc: minor=5 promoted=10 major=0\ngc: major=0 stw1 p50=1us\n"
        self.assertEqual(rt.gc_major_failure(zero, 2), "stats threshold: major>=2 got 0")
        # 缺统计行：无 "gc: minor=" 行（仅 "gc: major=" 行不算）或 stderr 为空
        self.assertEqual(rt.gc_major_failure("gc: major=3 stw1 p50=1us\n", 1),
                         "stats threshold: major>=1 got <missing>")
        self.assertEqual(rt.gc_major_failure("", 1), "stats threshold: major>=1 got <missing>")

    def test_locates_within_line(self) -> None:
        # "gc: minor p50=" 不是统计行（minor 后无 '='）；定位不要求行首
        self.assertIsNone(rt.gc_major_failure("gc: minor p50=1us\ncfg: gc: minor=1 promoted=2 major=4\n", 4))
        # " major=" 落在后续行 → 缺
        self.assertEqual(rt.gc_major_failure("gc: minor=1 promoted=2\ngc: x major=5\n", 1),
                         "stats threshold: major>=1 got <missing>")
        # 行内首个 " major=" 后非数字 → 缺（不跳到下一个）
        self.assertEqual(rt.gc_major_failure("gc: minor=1 promoted=2 major=x major=5\n", 1),
                         "stats threshold: major>=1 got <missing>")
        # 取数止于首个非数字（同 .mscache 命中数的手工解析口径）
        self.assertEqual(rt.gc_major_failure("gc: minor=1 promoted=2 major=12abc\n", 13),
                         "stats threshold: major>=13 got 12")

    def test_load_sidecar_sets_gc_major_min(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            fx = root / "tests" / "fixtures" / "demo"
            side = fx / "plain.gcstats"
            self.assertFalse({c.rel: c for c in rt.discover_cases(root, 10.0)}["fixtures/demo/plain"].gc_stats)
            side.write_text("", encoding="utf-8")  # 空文件：仅注入（现行为不变）
            case = {c.rel: c for c in rt.discover_cases(root, 10.0)}["fixtures/demo/plain"]
            self.assertTrue(case.gc_stats)
            self.assertIsNone(case.gc_major_min)
            side.write_text("major>=2\n", encoding="utf-8")
            case = {c.rel: c for c in rt.discover_cases(root, 10.0)}["fixtures/demo/plain"]
            self.assertTrue(case.gc_stats)
            self.assertEqual(case.gc_major_min, 2)

    def test_run_case_asserts_major_threshold(self) -> None:
        # 用 Python 自身充当假 ms：<case>.ms 即脚本，统计行原样写 stderr。.err 针 "gc: major=" 在 major=0 也命中，
        # 无阈值时 PASS（T026 现行为）；阈值在场才是真守卫——run_case 须在 stderr 上断言并给出期望与实得
        import sys
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_case_tree(root)
            fx = root / "tests" / "fixtures" / "demo"

            def run_fake(stats_line: str, gcstats: str) -> rt.CaseResult:
                (fx / "stat.ms").write_text(
                    "import sys\n"
                    f"sys.stderr.write({stats_line!r})\n"
                    "print('ok')\n",
                    encoding="utf-8",
                )
                (fx / "stat.out").write_text("ok\n", encoding="utf-8")
                (fx / "stat.err").write_text("gc: major=\n", encoding="utf-8")
                (fx / "stat.gcstats").write_text(gcstats, encoding="utf-8")
                case = {c.rel: c for c in rt.discover_cases(root, 10.0)}["fixtures/demo/stat"]
                return rt.run_case(Path(sys.executable), case)

            zero = "gc: minor=5 promoted=10 major=0\ngc: major=0 stw1 p50=1us\n"
            result = run_fake(zero, "")  # 空 .gcstats：仅注入
            self.assertEqual(result.status, "pass", result.reason)
            result = run_fake(zero, "major>=2\n")  # 未达：针串命中但 major=0 → FAIL
            self.assertEqual(result.status, "fail")
            self.assertEqual(result.reason, "stats threshold: major>=2 got 0")
            # 达标：.err 针命中的是第二行，阈值取的是 minor 行上的计数（与真实 VM 统计输出同形）
            both = "gc: minor=1 promoted=2 major=3\ngc: major=3 stw1 p50=1us\n"
            result = run_fake(both, "major>=2\n")
            self.assertEqual(result.status, "pass", result.reason)
            result = run_fake("gc: major=0 stw1 p50=1us\n", "major>=2\n")  # 缺统计行：针串命中但无 minor 行
            self.assertEqual(result.status, "fail")
            self.assertEqual(result.reason, "stats threshold: major>=2 got <missing>")


if __name__ == "__main__":
    unittest.main()
