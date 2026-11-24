// T021：dunder 全协议单测——str/repr 形态、运算符慢路径、等价序、hash/容器/迭代/调用协议
#if !defined(_MSC_VER)
#define _POSIX_C_SOURCE 200809L  // setenv/unsetenv（MS_GC_HEAP_MAX 注入；严格 c11 下需显式暴露）
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "binder/binder.h"
#include "compiler/chunk.h"
#include "compiler/compiler.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "test_harness.h"
#include "vm/dunder.h"
#include "vm/vm.h"

// 执行驱动（同 test_class.c）：scan → parse → bind → compile → run（stdout 捕获 tmpfile）
typedef struct RunResult {
  char* out;
  bool compileOk;
  bool hasError;
  char err[240];
  int32_t errLine;
} RunResult;

static char* slurpTmp(FILE* f) {
  fflush(f);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* buf = malloc((size_t)len + 1);
  size_t got = fread(buf, 1, (size_t)len, f);
  buf[got] = '\0';
  fclose(f);
  return buf;
}

static RunResult runSrcCommon(const char* src, const char* heapCap) {
  RunResult r = {NULL, false, false, "", -1};
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "t.ms", &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod != NULL) {
    Binder b;
    binderInit(&b, &arena, "t.ms", &diags);
    binderBind(&b, mod);
    binderDestroy(&b);
    Chunk c;
    if (compilerCompile(mod, &c, "t.ms", &diags)) {
      r.compileOk = true;
      if (heapCap != NULL) {
        char env[64];
        snprintf(env, sizeof(env), "MS_GC_HEAP_MAX=%s", heapCap);
#if defined(_MSC_VER)
        _putenv(env);
#else
        setenv("MS_GC_HEAP_MAX", heapCap, 1);
#endif
      }
      MsVM vm;
      msVmInit(&vm);  // gcHeapInit 在此读取 MS_GC_HEAP_MAX（逐 VM 生效）
      if (heapCap != NULL) {
#if defined(_MSC_VER)
        _putenv("MS_GC_HEAP_MAX=");
#else
        unsetenv("MS_GC_HEAP_MAX");
#endif
      }
      FILE* f = tmpfile();
      vm.out = f;
      msVmRun(&vm, &c);
      r.hasError = vm.hasError;
      snprintf(r.err, sizeof(r.err), "%s", vm.errMsg);
      r.errLine = vm.errLine;
      r.out = slurpTmp(f);
      msVmFree(&vm);
      chunkFree(&c);
    }
  }
  astArenaDestroy(&arena);
  if (r.out == NULL) {
    r.out = calloc(1, 1);
  }
  return r;
}

static RunResult runSrc(const char* src) { return runSrcCommon(src, NULL); }

// 分配压力触发多轮 GC：MS_GC_HEAP_MAX 于 msVmInit 前置入环境，init 后即还原（不泄入后续用例）
static RunResult runSrcHeapCap(const char* src, const char* cap) { return runSrcCommon(src, cap); }

// T026 语义迁移：微阈（1B/1KB）→ full 后仍超即 OOM（新 guard 语义）。等价压测 = 大阈（131072，
// 活集约 17KB 主要为 perm 异常树）+ 死串搅动跨阈多次 full + 最小 young（4KB：分配窗口高频触发
// minor）——回收与构建交错的压测语义保持
static RunResult runSrcGcStress(const char* src) {
#if defined(_MSC_VER)
  _putenv("MS_GC_YOUNG_KB=4");
#else
  setenv("MS_GC_YOUNG_KB", "4", 1);
#endif
  char* buf = malloc(strlen(src) + 64);
  MS_ASSERT(buf != NULL);
  snprintf(buf, strlen(src) + 64, "var sink = \"\"\nfor i in range(8000) { sink = str(i) }\n%s", src);
  RunResult r = runSrcCommon(buf, "131072");
  free(buf);
#if defined(_MSC_VER)
  _putenv("MS_GC_YOUNG_KB=");
#else
  unsetenv("MS_GC_YOUNG_KB");
#endif
  return r;
}

TEST(strReprFallback) {  // __str__ 未定义回落 __repr__（06 §5）；都未定义默认形态带地址
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __repr__() -> \"P(${this.x})\"\n"
      "}\n"
      "print(str(P(7)))\n"
      "print(repr(P(7)))\n"
      "print(\"interp ${P(8)}\")\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "P(7)\nP(7)\ninterp P(8)\n", r.out);
  free(r.out);
}

TEST(strDefaultForm) {  // 无 __str__/__repr__ → <Name instance at 0x...>（06 §5）
  RunResult r = runSrc(
      "class Q {\n"
      "    func __init__(x) { this.x = x }\n"
      "}\n"
      "print(str(Q(1)))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strncmp("<Q instance at 0x", r.out, 17) == 0);
  free(r.out);
}

TEST(reprNotUsedByStrWhenBoth) {  // 两者齐备：str 走 __str__、repr 走 __repr__
  RunResult r = runSrc(
      "class R {\n"
      "    func __str__() -> \"S\"\n"
      "    func __repr__() -> \"RP\"\n"
      "}\n"
      "print(str(R()))\n"
      "print(repr(R()))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "S\nRP\n", r.out);
  free(r.out);
}

TEST(strMustReturnString) {  // __str__ 返回非 string → TypeError
  RunResult r = runSrc(
      "class T {\n"
      "    func __str__() -> 1\n"
      "}\n"
      "print(str(T()))\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  EXPECT(ctx, strstr(r.err, "__str__") != NULL);
  free(r.out);
}

TEST(reprReentrantMapChange) {  // __repr__ 内变更被渲染 map → RuntimeError（游标失守显式化）
  RunResult r = runSrc(
      "class Evil {\n"
      "    func __repr__() {\n"
      "        m.clear()\n"
      "        return \"E\"\n"
      "    }\n"
      "}\n"
      "var m = {1: Evil()}\n"
      "print(m)\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "RuntimeError") == r.err);
  free(r.out);
}

TEST(reprReentrantRehash) {  // __repr__ 内插入跨负载门触发 rehash → RuntimeError（快照检测，布局无关）
  // 12 前置键恰好压在 cap16 负载门下（(11+1)*4=48 ≯ 48）：再入插入第 13 键必触发再哈希（slots 指针变）
  RunResult r = runSrc(
      "class A {\n"
      "    func __repr__() -> \"A\"\n"
      "}\n"
      "var m = {}\n"
      "m[\"a\"] = A()\n"
      "m[\"b\"] = 2\n"
      "m[\"c\"] = 3\n"
      "m[\"d\"] = 4\n"
      "m[\"e\"] = 5\n"
      "m[\"f\"] = 6\n"
      "m[\"g\"] = 7\n"
      "m[\"h\"] = 8\n"
      "m[\"i\"] = 9\n"
      "m[\"j\"] = 10\n"
      "m[\"k\"] = 11\n"
      "class Late {\n"
      "    func __repr__() {\n"
      "        m[\"x\"] = 99\n"
      "        return \"L\"\n"
      "    }\n"
      "}\n"
      "m[\"l\"] = Late()\n"
      "print(m)\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "RuntimeError") == r.err);
  free(r.out);
}

TEST(binaryAddSub) {  // Vector 标准样例（任务表 1 行）；03 §6 映射
  RunResult r = runSrc(
      "class Vector {\n"
      "    func __init__(x, y) { this.x = x; this.y = y }\n"
      "    func __repr__() -> \"Vector(${this.x}, ${this.y})\"\n"
      "    func __add__(o) -> Vector(this.x + o.x, this.y + o.y)\n"
      "    func __sub__(o) -> Vector(this.x - o.x, this.y - o.y)\n"
      "    func __mul__(k) -> Vector(this.x * k, this.y * k)\n"
      "}\n"
      "print(Vector(1, 2) + Vector(3, 4))\n"
      "print(Vector(5, 5) - Vector(1, 2))\n"
      "print(Vector(2, 3) * 3)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "Vector(4, 6)\nVector(4, 3)\nVector(6, 9)\n", r.out);
  free(r.out);
}

TEST(binaryDivModPow) {  // / % ** 慢路径（03 §6 全运算符 DoD 补缺）
  RunResult r = runSrc(
      "class Rat {\n"
      "    func __init__(a, b) { this.a = a; this.b = b }\n"
      "    func __truediv__(o) -> Rat(this.a * o.b, this.b * o.a)\n"
      "    func __mod__(o) -> Rat(this.a % o.a, this.b)\n"
      "    func __pow__(o) -> Rat(this.a ** o, this.b ** o)\n"
      "    func __repr__() -> \"Rat(${this.a}, ${this.b})\"\n"
      "}\n"
      "print(Rat(1, 2) / Rat(3, 4))\n"
      "print(Rat(7, 9) % Rat(3, 9))\n"
      "print(Rat(2, 3) ** 2)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "Rat(4, 6)\nRat(1, 9)\nRat(4, 9)\n", r.out);
  free(r.out);
}

TEST(noReflectNumericLeft) {  // 1 + v：数值侧永不调实例 dunder → TypeError（03 §6）
  RunResult r = runSrc(
      "class V {\n"
      "    func __add__(o) -> 99\n"
      "}\n"
      "var x = 1 + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(noReflectStringLeft) {  // "a" + v：左 string 无 dunder、右实例 → TypeError（无反射）
  RunResult r = runSrc(
      "class V {\n"
      "    func __add__(o) -> 99\n"
      "}\n"
      "var x = \"a\" + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(instanceNoDunder) {  // 左实例无 __add__ → TypeError（非静默）
  RunResult r = runSrc(
      "class V {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var x = V() + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  EXPECT(ctx, strstr(r.err, "'instance' and 'instance'") != NULL);
  free(r.out);
}

TEST(unaryNegInvert) {  // __neg__ / __invert__（03 §6 一元）
  RunResult r = runSrc(
      "class Num {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __neg__() -> Num(-this.v)\n"
      "    func __invert__() -> Num(~this.v)\n"
      "    func __repr__() -> \"Num(${this.v})\"\n"
      "}\n"
      "print(-Num(5))\n"
      "print(~Num(5))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "Num(-5)\nNum(-6)\n", r.out);
  free(r.out);
}

TEST(bitwiseDunders) {  // & | ^ << >>（03 §6 位族）
  RunResult r = runSrc(
      "class B {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __and__(o) -> B(this.v & o.v)\n"
      "    func __or__(o) -> B(this.v | o.v)\n"
      "    func __xor__(o) -> B(this.v ^ o.v)\n"
      "    func __shl__(o) -> B(this.v << o.v)\n"
      "    func __shr__(o) -> B(this.v >> o.v)\n"
      "    func __repr__() -> \"B(${this.v})\"\n"
      "}\n"
      "print(B(6) & B(3))\nprint(B(6) | B(3))\nprint(B(6) ^ B(3))\n"
      "print(B(1) << B(3))\nprint(B(-8) >> B(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "B(2)\nB(7)\nB(5)\nB(8)\nB(-4)\n", r.out);
  free(r.out);
}

TEST(binarySlowPathGcStress) {  // intern miss 分配窗口内 argv 保持 root（T021 review UAF 回归）
  RunResult r = runSrcGcStress(
      "class V {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var x = V() + V()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError: unsupported operand types for '+'") == r.err);
  EXPECT(ctx, strstr(r.err, "'instance' and 'instance'") != NULL);  // b 未被清扫（否则 'object'）
  free(r.out);
}

TEST(eqDunderOverride) {  // __eq__ 覆盖 + != 取反（02 §6）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "}\n"
      "print(P(1) == P(1))\nprint(P(1) == P(2))\n"
      "print(P(1) != P(2))\nprint(P(1) != P(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\nfalse\n", r.out);
  free(r.out);
}

TEST(eqDefaultRefCompare) {  // 无 __eq__：引用比较（02 §6）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "}\n"
      "var a = P(1)\nprint(a == a)\nprint(P(1) == P(1))\nprint(P(1) == 1)\nprint(1 == P(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\nfalse\nfalse\n", r.out);
  free(r.out);
}

TEST(eqDeepInContainers) {  // 容器递归（02 §6 全量 vm 化）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> not (o is nil) && this.x == o.x\n"
      "}\n"
      "print([P(1)] == [P(1)])\nprint([P(1)] == [P(2)])\n"
      "print((P(1),) == (P(1),))\nprint({1: P(1)} == {1: P(1)})\n"
      "print([P(1)] == [1])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\ntrue\nfalse\n", r.out);
  free(r.out);
}

TEST(eqInListAndTuple) {  // v in [w] / list.indexOf 走 __eq__
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "}\n"
      "var xs = [P(1), P(2)]\n"
      "print(P(2) in xs)\nprint(P(9) in xs)\n"
      "print(xs.indexOf(P(1)))\n"
      "print(P(1) in (P(3), P(1)))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\n0\ntrue\n", r.out);
  free(r.out);
}

TEST(eqErrInContainerPropagates) {  // 容器递归内 __eq__ 抛错 → 传播中止（不得静默判不等续跑）
  RunResult r = runSrc(
      "class E {\n"
      "    func __eq__(o) -> o.x\n"
      "}\n"
      "print([E()] == [E()])\n"
      "print(\"unreachable\")\n");
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "", r.out);  // 传播中止：print 未写即 unwind（吞错则已写 "false\n"）
  EXPECT(ctx, strstr(r.err, "has no attribute") != NULL);  // 原生用户错误保留（I1 回归）
  free(r.out);
}

TEST(removeUsesDunderEq) {  // xs.remove 走 __eq__（与 indexOf 同族语义）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> not (o is nil) && this.x == o.x\n"
      "}\n"
      "var xs = [P(1), P(2)]\n"
      "xs.remove(P(1))\n"
      "print(len(xs))\n"
      "print(xs[0] == P(2))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\ntrue\n", r.out);
  free(r.out);
}

TEST(eqMixedPureLeaves) {  // 容器混纯域叶子（C1 回归：递归内纯值须经纯相等判定）
  RunResult r = runSrc(
      "class P {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> not (o is nil) && this.x == o.x\n"
      "}\n"
      "print([P(1), 1] == [P(1), 1])\n"
      "print([P(1), \"a\"] == [P(1), \"a\"])\n"
      "print([P(1), [1]] == [P(1), [1]])\n"
      "print({1: P(1), 2: \"a\"} == {1: P(1), 2: \"a\"})\n"
      "print((P(1), nil) == (P(1), nil))\n"
      "print([P(1), 2] == [P(1), 3])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\ntrue\ntrue\ntrue\ntrue\nfalse\n", r.out);
  free(r.out);
}

TEST(eqMapMutatedDuringCompare) {  // __eq__ 内变更被比较 map → 保守 false + 存活（M1 回归）
  RunResult r = runSrc(
      "var first = true\n"
      "class Evil {\n"
      "    func __eq__(o) {\n"
      "        if first {\n"
      "            first = false\n"
      "            c.clear()\n"
      "        }\n"
      "        return true\n"
      "    }\n"
      "}\n"
      "var c = {1: Evil()}\n"
      "var d = {1: Evil()}\n"
      "print(c == d)\n"
      "print(len(c))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "false\n0\n", r.out);
  free(r.out);
}

TEST(hashBothUsableAsKey) {  // __eq__+__hash__ 齐备 → 可作 map 键/set 元素/hash()（任务表 3 行）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() -> this.x\n"
      "}\n"
      "var m = {}\n"
      "m[K(1)] = \"a\"\n"
      "print(m[K(1)])\n"
      "print(K(1) in m)\n"
      "print(hash(K(5)) == hash(5))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "a\ntrue\ntrue\n", r.out);
  free(r.out);
}

TEST(hashEqOnlyRejected) {  // 只 __eq__ → TypeError（02 §7 防坑：齐备才可哈希）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> true\n"
      "}\n"
      "var m = {}\n"
      "m[K(1)] = 1\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  EXPECT(ctx, strstr(r.err, "unhashable") != NULL);
  free(r.out);
}

TEST(hashDefaultInstanceRejected) {  // 无 dunder 默认不可哈希（06 §7）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var s = set()\n"
      "s.add(K())\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(hashMustReturnNumber) {  // __hash__ 返回 string → TypeError
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> true\n"
      "    func __hash__() -> \"x\"\n"
      "}\n"
      "var v = hash(K(1))\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "__hash__") != NULL);
  free(r.out);
}

TEST(mapEqualInstanceKeys) {  // 实例键 map 相等（键查找 vm-ful）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() -> this.x\n"
      "}\n"
      "var a = {}\nvar b = {}\n"
      "a[K(1)] = 1\nb[K(1)] = 1\n"
      "print(a == b)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\n", r.out);
  free(r.out);
}

TEST(setWithInstanceKeys) {  // set.add/in/相等/remove（元素为实例键）
  RunResult r = runSrc(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() -> this.x\n"
      "}\n"
      "var s = set()\n"
      "s.add(K(1))\n"
      "s.add(K(1))\n"
      "print(len(s))\n"
      "print(K(1) in s)\n"
      "var t = set()\n"
      "t.add(K(1))\n"
      "print(s == t)\n"
      "s.remove(K(1))\n"
      "print(len(s))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\ntrue\ntrue\n0\n", r.out);
  free(r.out);
}

TEST(hashKeyGcStress) {  // __hash__ 调用窗口内键值保活（GC 压强回归；T026 语义迁移见 runSrcGcStress）
  RunResult r = runSrcGcStress(
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() -> len(\"${this.x}\") * 31 + this.x\n"
      "}\n"
      "var m = {}\n"
      "m[K(7)] = \"val\"\n"
      "print(m[K(7)])\n"
      "print(len(m))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "val\n1\n", r.out);
  free(r.out);
}

TEST(mapTombRefillDuringEq) {  // 探测期墓穴被 __eq__ 窗口内复用 → 提交前复验（Bug 1 回归）：
  // 全键 hash=1 强制单链（槽位确定）：删 K(2) 留墓穴@2；PUT K(4) 探测经 K(3) 时 __eq__ 插入
  // K(99) 恰好复用墓穴@2（净 usedCount/cap 不变）——提交若不复验即覆盖活槽 → seq 自环/计数虚增
  RunResult r = runSrc(
      "var armed = false\n"
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) {\n"
      "        if armed && this.x == 3 {\n"
      "            armed = false\n"
      "            m[K(99)] = \"z\"\n"
      "        }\n"
      "        return this.x == o.x\n"
      "    }\n"
      "    func __hash__() -> 1\n"
      "}\n"
      "var m = {}\n"
      "m[K(1)] = \"a\"\n"
      "m[K(2)] = \"b\"\n"
      "m[K(3)] = \"c\"\n"
      "m.remove(K(2))\n"
      "armed = true\n"
      "m[K(4)] = \"d\"\n"
      "print(len(m))\n"
      "print(m.has(K(99)))\n"
      "var n = 0\n"
      "for k in m {\n"
      "    n = n + 1\n"
      "    if n > 10 { break }\n"
      "}\n"
      "print(n)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "4\ntrue\n4\n", r.out);  // 键集 K(1),K(3),K(99),K(4)；seq 链无自环
  free(r.out);
}

TEST(mapOccupantSwapDuringEq) {  // 候选槽占据者被 __eq__ 窗口内同位调包 → 身份复验（Bug 2 回归）：
  // PUT 新 K(2) 探测至槽 2（旧 K(2) 占据）时 __eq__ 先删 K(2) 再插 hash=1 的 K(9)（墓穴复用，
  // 净计数零、state/hash 复原）——旧守卫全过但占据者已换；eq 结果系对旧占据者计算 → 命中转写错条目
  RunResult r = runSrc(
      "var armed = false\n"
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) {\n"
      "        if armed && this.x == 2 {\n"
      "            armed = false\n"
      "            m.remove(K(2))\n"
      "            m[K(9)] = \"z\"\n"
      "        }\n"
      "        return this.x == o.x\n"
      "    }\n"
      "    func __hash__() -> 1\n"
      "}\n"
      "var m = {}\n"
      "m[K(1)] = \"a\"\n"
      "m[K(2)] = \"b\"\n"
      "m[K(3)] = \"c\"\n"
      "armed = true\n"
      "m[K(2)] = \"b2\"\n"
      "print(m[K(2)])\n"
      "print(m[K(3)])\n"
      "print(m[K(9)])\n"
      "print(len(m))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "b2\nc\nz\n4\n", r.out);  // 新 K(2) 落位、K(3)/K(9) 值完好
  free(r.out);
}

TEST(mapUpdateValueGcStress) {  // C1 回归：update/copy 源值跨 put 窗口 root——武装 __hash__ 删当次条目
  // + 净计数再平衡（绕过快照守卫）+ 垃圾分配触发 GC；墓碑载荷不标记 → 未 root 的值被回收
  // （修前 dst[K(1)] 类型混淆；修后原样列表）。T026 语义迁移：微阈 8192 < perm 活集 →
  // runSrcGcStress（update/copy 两相全覆盖）
  RunResult r = runSrcGcStress(
      "var armed = false\n"
      "var armAt = 0\n"
      "var victim = nil\n"
      "class K {\n"
      "    func __init__(x) { this.x = x }\n"
      "    func __eq__(o) -> this.x == o.x\n"
      "    func __hash__() {\n"
      "        if armed && this.x == armAt {\n"
      "            armed = false\n"
      "            victim.remove(this)\n"
      "            victim[K(2)] = \"rebalance\"\n"
      "            var junk = \"\"\n"
      "            var i = 0\n"
      "            while i < 40 {\n"
      "                junk = junk + \"xxxxxxxxxxxxxxxx\"\n"
      "                i += 1\n"
      "            }\n"
      "        }\n"
      "        return this.x\n"
      "    }\n"
      "}\n"
      "var src = {}\n"
      "src[K(1)] = [11, 22, 33]\n"
      "src[K(3)] = \"keep\"\n"
      "var dst = {}\n"
      "victim = src\n"
      "armAt = 1\n"
      "armed = true\n"
      "dst.update(src)\n"
      "print(dst[K(1)])\n"
      "print(len(dst[K(1)]))\n"
      "var src2 = {}\n"
      "src2[K(4)] = [44, 55]\n"
      "src2[K(6)] = \"keep2\"\n"
      "victim = src2\n"
      "armAt = 4\n"
      "armed = true\n"
      "var cp = src2.copy()\n"
      "print(cp[K(4)])\n"
      "print(len(cp[K(4)]))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "[11, 22, 33]\n3\n[44, 55]\n2\n", r.out);
  free(r.out);
}

TEST(orderExplicitLtLe) {  // __lt__/__le__ 显式（03 §6）
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "    func __le__(o) -> this.v <= o.v\n"
      "}\n"
      "print(N(1) < N(2))\nprint(N(2) < N(1))\n"
      "print(N(1) <= N(1))\nprint(N(2) <= N(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\nfalse\n", r.out);
  free(r.out);
}

TEST(orderDerivedFromLtOnly) {  // 仅 __lt__：> >= <= 推导（06 §5 公式）
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "}\n"
      "print(N(2) > N(1))\nprint(N(1) > N(2))\n"
      "print(N(1) >= N(1))\nprint(N(2) >= N(1))\n"
      "print(N(1) <= N(1))\nprint(N(1) <= N(2))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\ntrue\ntrue\ntrue\n", r.out);
  free(r.out);
}

TEST(orderMixedNumericRight) {  // 左实例×右数值：>= 经 !(a<b) 可用；> 需右实例 __lt__ → TypeError
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o\n"
      "}\n"
      "print(N(5) >= 5)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\n", r.out);
  free(r.out);

  RunResult e = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o\n"
      "}\n"
      "var x = N(5) > 4\n");
  EXPECT(ctx, e.hasError);
  EXPECT(ctx, strstr(e.err, "TypeError") == e.err);
  free(e.out);

  RunResult le = runSrc(  // LE 推导需右实例：右数值 → TypeError（对称防线）
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o\n"
      "}\n"
      "var x = N(1) <= 5\n");
  EXPECT(ctx, le.hasError);
  EXPECT(ctx, strstr(le.err, "TypeError") == le.err);
  free(le.out);
}

TEST(orderNumericLeftRejected) {  // 5 < v：数值侧永不调实例 dunder → TypeError
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> true\n"
      "}\n"
      "var x = 5 < N(1)\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(orderExplicitBeatsDerivation) {  // 显式 __gt__/__ge__ 优先于推导（防线：表错位会静默）
  RunResult r = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> this.v < o.v\n"
      "    func __gt__(o) -> false\n"
      "    func __ge__(o) -> false\n"
      "}\n"
      "print(N(2) > N(1))\n"
      "print(N(2) >= N(1))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "false\nfalse\n", r.out);  // 推导会给 true——显式唱反调必须胜出
  free(r.out);
}

TEST(orderLtErrorPropagates) {  // __lt__ 体内用户错误（除零）→ ArithmeticError 传播
  RunResult err = runSrc(
      "class N {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __lt__(o) -> 1 / 0 < 2\n"
      "}\n"
      "var x = N(1) < N(2)\n");
  EXPECT(ctx, err.hasError);
  EXPECT(ctx, strstr(err.err, "ArithmeticError") == err.err);
  free(err.out);
}

TEST(containerLenContains) {  // __len__ / __contains__（任务表 6/5 行）
  RunResult r = runSrc(
      "class Bag {\n"
      "    func __init__() { this.n = 0 }\n"
      "    func __len__() -> this.n\n"
      "    func __contains__(x) -> x == 42\n"
      "}\n"
      "var b = Bag()\n"
      "print(len(b))\n"
      "print(42 in b)\nprint(1 in b)\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "0\ntrue\nfalse\n", r.out);
  free(r.out);
}

TEST(containerGetSetIndex) {  // __getitem__/__setitem__（负索引用户自理）
  RunResult r = runSrc(
      "class Grid {\n"
      "    func __init__(n) { this.xs = []\n"
      "        for i in range(n) { this.xs.append(i * i) } }\n"
      "    func __getitem__(i) -> this.xs[i]\n"
      "    func __setitem__(i, v) { this.xs[i] = v }\n"
      "}\n"
      "var g = Grid(3)\n"
      "print(g[2])\n"
      "g[0] = 9\n"
      "print(g[0])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "4\n9\n", r.out);
  free(r.out);
}

TEST(containerGetitemSliceTuple) {  // obj[1:3] 收 tuple(1,3,1)；省略位 nil、step 缺省 1（06 §5）
  RunResult r = runSrc(
      "class S {\n"
      "    func __getitem__(k) -> k\n"
      "}\n"
      "var s = S()\n"
      "var k = s[1:3]\n"
      "print(type(k))\nprint(len(k))\n"
      "print(k[0])\nprint(k[1])\nprint(k[2])\n"
      "var k2 = s[1:]\n"
      "print(k2[0])\nprint(k2[1])\nprint(k2[2])\n"
      "var k3 = s[1:9:2]\n"
      "print(k3[2])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "tuple\n3\n1\n3\n1\n1\nnil\n1\n2\n", r.out);
  free(r.out);
}

TEST(lenMustReturnInt) {  // __len__ 返回非 int → TypeError
  RunResult r = runSrc(
      "class B {\n"
      "    func __len__() -> \"x\"\n"
      "}\n"
      "var n = len(B())\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "__len__") != NULL);
  free(r.out);
}

TEST(containerMissTypeErrors) {  // 无对应 dunder 的实例协议 MISS → TypeError（防静默回归）
  RunResult a = runSrc(
      "class P {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var x = P()[0]\n");
  EXPECT(ctx, a.hasError);
  EXPECT(ctx, strstr(a.err, "not indexable") != NULL);
  free(a.out);

  RunResult b = runSrc(
      "class P {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "P()[0] = 1\n");
  EXPECT(ctx, b.hasError);
  EXPECT(ctx, strstr(b.err, "does not support item assignment") != NULL);
  free(b.out);

  RunResult c = runSrc(
      "class P {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var x = 1 in P()\n");
  EXPECT(ctx, c.hasError);
  EXPECT(ctx, strstr(c.err, "'in' not supported") != NULL);
  free(c.out);

  RunResult d = runSrc(
      "class P {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "var x = len(P())\n");
  EXPECT(ctx, d.hasError);
  EXPECT(ctx, strstr(d.err, "__len__") != NULL);
  free(d.out);
}

TEST(iterForLoop) {  // Countdown for + 推导式（任务表 8 行 / DoD 4）
  RunResult r = runSrc(
      "class Countdown {\n"
      "    func __init__(n) { this.n = n }\n"
      "    func __iter__() -> this\n"
      "    func __next__() {\n"
      "        if this.n <= 0 { return nil }\n"
      "        this.n = this.n - 1\n"
      "        return this.n + 1\n"
      "    }\n"
      "}\n"
      "for x in Countdown(3) { print(x) }\n"
      "print([x * x for x in Countdown(3)])\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "3\n2\n1\n[9, 4, 1]\n", r.out);
  free(r.out);
}

TEST(iterNextBuiltins) {  // iter()/next()：nil 表耗尽（06 §5）
  RunResult r = runSrc(
      "class C {\n"
      "    func __iter__() -> this\n"
      "    func __next__() -> nil\n"
      "}\n"
      "var i = iter(C())\n"
      "print(next(i))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "nil\n", r.out);
  free(r.out);
}

TEST(iterNotIterable) {  // 无 __iter__ → TypeError
  RunResult r = runSrc(
      "class C {\n"
      "    func __init() -> nil\n"
      "}\n"
      "for x in C() { print(x) }\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(iterAdaptersOverCustom) {  // enumerate/zip/sum/set 适配器源为自定义可迭代（设计 §2.4）
  RunResult r = runSrc(
      "class Countdown {\n"
      "    func __init__(n) { this.n = n }\n"
      "    func __iter__() -> this\n"
      "    func __next__() {\n"
      "        if this.n <= 0 { return nil }\n"
      "        this.n = this.n - 1\n"
      "        return this.n + 1\n"
      "    }\n"
      "}\n"
      "for p in enumerate(Countdown(3)) { print(p) }\n"
      "var s = sum(Countdown(4))\n"
      "print(s)\n"
      "print(set(Countdown(2)))\n"
      "for q in zip(Countdown(2), [10, 20, 30]) { print(q) }\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "(0, 3)\n(1, 2)\n(2, 1)\n10\n{2, 1}\n(2, 10)\n(1, 20)\n", r.out);
  free(r.out);
}

TEST(iterAdapterNextMissing) {  // 适配器推进无 __next__ 实例 → TypeError（非 RuntimeError 误报）
  RunResult r = runSrc(
      "class OnlyIter {\n"
      "    func __iter__() -> this\n"
      "}\n"
      "var s = sum(OnlyIter())\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(callDunder) {  // instance(...) 触发 __call__（任务表 9 行）
  RunResult r = runSrc(
      "class Adder {\n"
      "    func __init__(k) { this.k = k }\n"
      "    func __call__(x) -> x + this.k\n"
      "}\n"
      "var f = Adder(10)\n"
      "print(f(5))\nprint(f(32))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "15\n42\n", r.out);
  free(r.out);
}

TEST(callableBuiltin) {  // callable()：__call__ 实例 true / 普通实例 false / 类 true（10 §1）
  RunResult r = runSrc(
      "class F {\n"
      "    func __call__() -> 1\n"
      "}\n"
      "class P {\n"
      "    func __init_() -> nil\n"
      "}\n"
      "print(callable(F()))\n"
      "print(callable(P()))\n"
      "print(callable(F))\n"
      "print(callable(print))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nfalse\ntrue\ntrue\n", r.out);
  free(r.out);
}

TEST(callNotCallable) {  // 无 __call__ 实例被调 → TypeError
  RunResult r = runSrc(
      "class P {\n"
      "    func hi() -> 1\n"
      "}\n"
      "var p = P()\n"
      "p()\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(callInheritedFromBase) {  // __call__ 沿 MRO 查找（T8 review 补缺）
  RunResult r = runSrc(
      "class Base {\n"
      "    func __call__(x) -> x + 100\n"
      "}\n"
      "class Sub : Base {\n"
      "    func marker() -> \"m\"\n"
      "}\n"
      "var s = Sub()\n"
      "print(s(1))\n"
      "print(callable(s))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "101\ntrue\n", r.out);
  free(r.out);
}

TEST(nextOnInstanceWithoutNext) {  // T7 遗留：nativeNext 实例 MISS 分支
  RunResult r = runSrc(
      "class OnlyIter {\n"
      "    func __iter__() -> this\n"
      "}\n"
      "var x = next(OnlyIter())\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") == r.err);
  free(r.out);
}

TEST(dunderWindowsUnderNestedGc) {
  // T026：嵌套运行窗口可移动对象——dunder 用户窗口内 GC（churn 每次分配越 young 7/8 线）移动
  // 操作数/容器/接收者：indexOf/contains/in/remove、tuple 方法、容器深相等、map/set 字面量、
  // set 运算、str/repr 形态均须跨窗有效（旧实现：容器裸指针与键 C 副本轮即旧址——堆损坏/
  // 探测结果错/set 运算无界重启挂起）。L 的 dunder 以 heavy 门控：构造期不触发 GC，使运算时
  // 元素仍居 young（否则键在自身 hash 窗口内即晋升 old，掩盖运算族的旧址键路径）
  RunResult r = runSrc(
      "func churn() {\n"
      "    var junk = \"\"\n"
      "    for k in range(600) {\n"
      "        junk = \"junk-\" + str(k)\n"
      "        junk = junk + \"-suffix-\" + str(k)\n"
      "        junk = junk + junk\n"
      "        junk = junk + junk\n"
      "    }\n"
      "    return len(junk)\n"
      "}\n"
      "class K {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __eq__(o) { churn(); return o.v == this.v }\n"
      "    func __hash__() { churn(); return this.v }\n"
      "}\n"
      "class R {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __repr__() { churn(); return \"R\" + str(this.v) }\n"
      "    func __str__() { churn(); return \"s\" + str(this.v) }\n"
      "    func __eq__(o) { churn(); return o.v == this.v }\n"
      "    func __hash__() { churn(); return this.v }\n"
      "}\n"
      "var ks = [K(1), K(2), K(3)]\n"
      "print(ks.indexOf(K(2)), ks.contains(K(3)), K(1) in ks, K(9) in ks)\n"
      "var kt = (K(1), K(2), K(3))\n"
      "print(kt.indexOf(K(3)), kt.contains(K(1)), kt.count(K(1)))\n"
      "print([[K(1)], [K(2)]] == [[K(1)], [K(2)]], ([K(1)], K(2)) == ([K(1)], K(2)), "
      "{1: K(1)} == {1: K(1)})\n"
      "var m = {K(1): \"a\", K(2): \"b\", K(3): \"c\"}\n"
      "print(len(m), m[K(2)], m.get(K(3)))\n"
      "var s1 = {K(1), K(2), K(3)}\n"
      "var s2 = {K(2), K(3), K(4)}\n"
      "print(len(s1), len(s1 & s2), len(s1 - s2), len(s1 ^ s2), s1.has(K(3)), s2.has(K(1)))\n"
      "var rs = [R(1), R(2), R(3)]\n"
      "print(str(rs), repr(rs), \"${rs}\")\n"
      "print({1: R(1), 2: R(2)})\n"
      "print({R(1), R(2)})\n"
      "ks.remove(K(2))\n"
      "print(len(ks))\n"
      "var heavy = false\n"
      "class L {\n"
      "    func __init__(v) { this.v = v }\n"
      "    func __eq__(o) { if heavy { churn() }; return o.v == this.v }\n"
      "    func __hash__() { if heavy { churn() }; return this.v }\n"
      "}\n"
      "var t1 = {L(1), L(2), L(3)}\n"
      "var t2 = {L(2), L(3), L(4)}\n"
      "heavy = true\n"
      "var dd = t1 - t2\n"
      "var ii = t1 & t2\n"
      "var xx = t1 ^ t2\n"
      "print(len(dd), len(ii), len(xx), dd.has(L(1)), ii.has(L(2)), xx.has(L(4)))");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx,
               "1 true true false\n2 true 1\ntrue true true\n3 b c\n3 2 1 2 true false\n"
               "[R1, R2, R3] [R1, R2, R3] [R1, R2, R3]\n{1: R1, 2: R2}\n{R1, R2}\n2\n"
               "1 2 2 true true true\n",
               r.out);
  free(r.out);
}

int main(void) {
  TestCtx ctx = {0};
  strReprFallback(&ctx);
  strDefaultForm(&ctx);
  reprNotUsedByStrWhenBoth(&ctx);
  strMustReturnString(&ctx);
  reprReentrantMapChange(&ctx);
  reprReentrantRehash(&ctx);
  binaryAddSub(&ctx);
  noReflectNumericLeft(&ctx);
  noReflectStringLeft(&ctx);
  instanceNoDunder(&ctx);
  unaryNegInvert(&ctx);
  bitwiseDunders(&ctx);
  binaryDivModPow(&ctx);
  binarySlowPathGcStress(&ctx);
  eqDunderOverride(&ctx);
  eqDefaultRefCompare(&ctx);
  eqDeepInContainers(&ctx);
  eqInListAndTuple(&ctx);
  eqErrInContainerPropagates(&ctx);
  removeUsesDunderEq(&ctx);
  eqMixedPureLeaves(&ctx);
  eqMapMutatedDuringCompare(&ctx);
  hashBothUsableAsKey(&ctx);
  hashEqOnlyRejected(&ctx);
  hashDefaultInstanceRejected(&ctx);
  hashMustReturnNumber(&ctx);
  mapEqualInstanceKeys(&ctx);
  setWithInstanceKeys(&ctx);
  hashKeyGcStress(&ctx);
  mapTombRefillDuringEq(&ctx);
  mapOccupantSwapDuringEq(&ctx);
  mapUpdateValueGcStress(&ctx);
  orderExplicitLtLe(&ctx);
  orderDerivedFromLtOnly(&ctx);
  orderMixedNumericRight(&ctx);
  orderNumericLeftRejected(&ctx);
  orderExplicitBeatsDerivation(&ctx);
  orderLtErrorPropagates(&ctx);
  containerLenContains(&ctx);
  containerGetSetIndex(&ctx);
  containerGetitemSliceTuple(&ctx);
  lenMustReturnInt(&ctx);
  containerMissTypeErrors(&ctx);
  iterForLoop(&ctx);
  iterNextBuiltins(&ctx);
  iterNotIterable(&ctx);
  iterAdaptersOverCustom(&ctx);
  iterAdapterNextMissing(&ctx);
  callDunder(&ctx);
  callableBuiltin(&ctx);
  callNotCallable(&ctx);
  callInheritedFromBase(&ctx);
  nextOnInstanceWithoutNext(&ctx);
  dunderWindowsUnderNestedGc(&ctx);
  if (ctx.failures > 0) {
    fprintf(stderr, "dunder: %d failure(s)\n", ctx.failures);
    return 1;
  }
  return 0;
}
