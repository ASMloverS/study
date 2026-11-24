// T019：生成器单测——编译层标志、协程对象、执行语义、genexp 惰性、GC 压力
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
#include "gc/gc.h"
#include "obj/obj_coroutine.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "test_harness.h"
#include "vm/vm.h"

// ---------- 执行驱动：scan → parse → bind → compile → run（stdout 捕获 tmpfile） ----------

typedef struct RunResult {
  char* out;  // stdout 捕获（malloc）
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
      msVmInit(&vm);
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

// ---------- 编译层（Task 1） ----------

TEST(genStarFuncCompiles) {  // func* 声明：AST_YIELD 可编译（今日 default 分支报"不支持"→ compileOk false）
  RunResult r = runSrc("func* g() {\n    yield 1\n}");
  EXPECT(ctx, r.compileOk);
  free(r.out);
}

TEST(implicitYieldFuncCompiles) {  // 体内直层 yield 隐式判定为生成器（05 §4 二选一）
  RunResult r = runSrc("func f() {\n    yield 1\n}");
  EXPECT(ctx, r.compileOk);
  free(r.out);
}

// ---------- 协程对象（Task 2） ----------

TEST(coroObjectBasics) {  // 分配 + 状态初值 + typeName/ToStr + 不可达回收不崩溃
  MsVM vm;
  msVmInit(&vm);
  MsObjCoroutine* co = msObjCoroutineNew(&vm, NULL, NULL);
  EXPECT(ctx, co != NULL);
  EXPECT(ctx, co->state == MS_CORO_START);
  MsValue v = msValueObj(&co->head);
  EXPECT_STREQ(ctx, "generator", msValueTypeName(&v));
  char buf[64];
  msValueToStr(&v, buf, sizeof(buf));
  EXPECT_STREQ(ctx, "<generator>", buf);
  gcCollectAll(&vm);  // 协程不可达 → 连同 stack/links 数组一并清扫（freeData 路径）
  msVmFree(&vm);
}

// ---------- 执行语义（Task 3） ----------

TEST(genCallIsLazy) {  // 调用不执行体（副作用计数 0；DoD）
  RunResult r = runSrc("func* g() {\n    print(\"ran\")\n}\nvar it = g()\nprint(\"created\")");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "created\n", r.out);
  free(r.out);
}

TEST(genFibSixNexts) {  // 05 §4 fib 生成器：next ×6 → 0 1 1 2 3 5
  RunResult r = runSrc(
      "func* fib() {\n"
      "    var a = 0\n"
      "    var b = 1\n"
      "    for {\n"
      "        yield a\n"
      "        var t = a + b\n"
      "        a = b\n"
      "        b = t\n"
      "    }\n"
      "}\n"
      "var g = fib()\n"
      "print(next(g), next(g), next(g), next(g), next(g), next(g))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "0 1 1 2 3 5\n", r.out);
  free(r.out);
}

TEST(genExhaustedNilForever) {  // 有限生成器：先值后 nil nil（DoD）
  RunResult r = runSrc(
      "func* two() {\n    yield 1\n    yield 2\n}\nvar g = two()\nprint(next(g), next(g), next(g), next(g))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "1 2 nil nil\n", r.out);
  free(r.out);
}

TEST(genForInDirect) {  // for v in gen() 直迭代（GET_ITER 返回自身 + FOR_ITER 推进）
  RunResult r = runSrc(
      "func* three() {\n    yield 10\n    yield 20\n    yield 30\n}\n"
      "var total = 0\nfor v in three() {\n    total = total + v\n}\nprint(total)");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "60\n", r.out);
  free(r.out);
}

TEST(genCallbackPathLazy) {  // C 回调路径（map）传入生成器：入口即挂起（体不执行），结果为协程
  RunResult r = runSrc(
      "func* g(x) {\n    print(\"body\")\n    yield x\n}\n"
      "var r = [1, 2].map(g)\n"
      "print(\"mapped\")\n"
      "print(next(r[0]), next(r[1]))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "mapped\nbody\nbody\n1 2\n", r.out);
  free(r.out);
}

// ---------- 行为锁定（Task 4） ----------

TEST(genClosureAliasingAcrossYield) {  // 别名语义：挂起期间闭包写 closed → 恢复回拷帧槽（relink）
  RunResult r = runSrc(
      "func* g() {\n"
      "    var i = 0\n"
      "    var set = func(v) { i = v }\n"
      "    yield set\n"
      "    yield i\n"
      "}\n"
      "var it = g()\n"
      "var setter = next(it)\n"
      "setter(42)\n"
      "print(next(it))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "42\n", r.out);
  free(r.out);
}

TEST(genTwoInstancesIndependent) {  // 双生成器交错 next：各自序列（快照互不干扰）
  RunResult r = runSrc(
      "func* seq(start) {\n    yield start\n    yield start + 1\n}\n"
      "var a = seq(1)\nvar b = seq(100)\n"
      "print(next(a), next(b), next(a), next(b), next(a), next(b))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "1 100 2 101 nil nil\n", r.out);
  free(r.out);
}

TEST(genYieldInNestedFuncBelongsToNested) {  // 闭包内 yield 属闭包自身判定：外层非生成器、内层是
  RunResult r = runSrc(
      "func outer() {\n    var inner = func*() {\n        yield 7\n    }\n    return inner()\n}\n"
      "var it = outer()\nprint(next(it))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "7\n", r.out);
  free(r.out);
}

TEST(genImplicitYieldRuntime) {  // 无 func* 的隐式生成器运行时等价（05 §4 二选一）
  RunResult r = runSrc("func f() {\n    yield 5\n}\nvar it = f()\nprint(next(it), next(it))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "5 nil\n", r.out);
  free(r.out);
}

TEST(genStatePreservedAcrossResume) {  // 状态跨恢复保持（yield 表达式 + 多次恢复）
  RunResult r = runSrc(
      "func* counter() {\n"
      "    var n = 0\n"
      "    for i in range(3) {\n"
      "        n = n + i\n"
      "        yield n\n"
      "    }\n"
      "}\n"
      "var it = counter()\nprint(next(it), next(it), next(it), next(it))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "0 1 3 nil\n", r.out);
  free(r.out);
}

TEST(genForInWithBreak) {  // for-in + break：55 截断（05 §4 样例形态）
  RunResult r = runSrc(
      "func* fib() {\n"
      "    var a = 0\n"
      "    var b = 1\n"
      "    for {\n"
      "        yield a\n"
      "        var t = a + b\n"
      "        a = b\n"
      "        b = t\n"
      "    }\n"
      "}\n"
      "var last = 0\nfor v in fib() {\n    if v > 50 {\n        break\n    }\n    last = v\n}\nprint(last)");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "34\n", r.out);
  free(r.out);
}

TEST(genDefaultAndRestParams) {  // 默认参/rest 生成器：setupCall 装配路径入快照（spec §4 边界）
  RunResult r = runSrc(
      "func* g(a, b = 10, *rest) {\n    yield a + b\n    yield rest\n}\n"
      "var it = g(1)\n"
      "var jt = g(1, 2, 3, 4)\n"
      "print(it.next(), jt.next())\n"
      "print(it.next(), jt.next())");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "11 3\n[] [3, 4]\n", r.out);
  free(r.out);
}

TEST(genMethodNextForm) {  // g.next() 方法形态（iter 方法表经 msIsIterator 泛化到生成器）
  RunResult r = runSrc(
      "func* two() {\n    yield 1\n    yield 2\n}\n"
      "var g = two()\nprint(g.next(), g.next(), g.next())");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "1 2 nil\n", r.out);
  free(r.out);
}

TEST(genReentrantResumeRejected) {  // next 自身重入 → 精确 RuntimeError（CPython "already executing" 对齐）
  RunResult r = runSrc(
      "var it = nil\n"
      "func* g() {\n    yield 1\n    yield next(it)\n}\n"
      "it = g()\n"
      "print(next(it))\n"
      "print(next(it))");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "generator already executing") != NULL);
  EXPECT_EQ(ctx, -1, r.errLine);
  EXPECT_STREQ(ctx, "1\n", r.out);
  free(r.out);
}

// ---------- genexp 惰性（Task 5） ----------

TEST(genexpLazyTakeOnlyThree) {  // DoD：大源 take(3) 仅计算 3 次（计数器断言）
  RunResult r = runSrc(
      "var n = 0\n"
      "func bump(x) {\n    n = n + 1\n    return x\n}\n"
      "var it = (bump(x) for x in range(1000000))\n"
      "print(n)\n"
      "var picked = it.take(3)\n"
      "print(picked.toList())\n"
      "print(n)");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "0\n[0, 1, 2]\n3\n", r.out);
  free(r.out);
}

TEST(genexpFirstIterableEager) {  // 首子句 iterable 创建时急求值（05 §4 脱糖形参语义）
  RunResult r = runSrc(
      "func mk() {\n    print(\"mk\")\n    return [1, 2, 3]\n}\n"
      "var it = (x for x in mk())\n"
      "print(\"created\")\n"
      "print(it.toList())");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "mk\ncreated\n[1, 2, 3]\n", r.out);
  free(r.out);
}

TEST(genexpEquivalenceWithComprehension) {  // DoD：genexp 与推导式同输出对照（生成器单用，取两实例排干）
  RunResult r = runSrc(
      "var xs = range(10).toList()\n"
      "var a = [x * x for x in xs if x % 2 == 1]\n"
      "var b = (x * x for x in xs if x % 2 == 1)\n"
      "var c = (x * x for x in xs if x % 2 == 1)\n"
      "print(a == b.toList(), c.toList())");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "true [1, 9, 25, 49, 81]\n", r.out);
  free(r.out);
}

TEST(genexpSoleCallArgStillWorks) {  // 唯一调用实参形态：sum 排干（既有 genexp_pre 语义）
  RunResult r = runSrc("print(sum(x * x for x in range(5)))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "30\n", r.out);
  free(r.out);
}

TEST(genexpMultiFor) {  // 多 for 子句 genexp：嵌套 for 体块包裹（bindBlock 不变量）+ 推导式对照
  RunResult r = runSrc(
      "var xs = [1, 2]\nvar ys = [10, 20]\n"
      "var a = (x + y for x in xs for y in ys)\n"
      "var b = [x + y for x in xs for y in ys]\n"
      "var got = a.toList()\n"
      "print(got == b, got)");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "true [11, 21, 12, 22]\n", r.out);
  free(r.out);
}

TEST(genexpCapturesOuterLocal) {  // genexp 于函数体内捕获外层局部（upvalue 回填路径）
  RunResult r = runSrc(
      "func make() {\n    var base = 10\n    var g = (x + base for x in [1, 2, 3])\n    return g\n}\n"
      "var g = make()\nprint(g.toList())");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "[11, 12, 13]\n", r.out);
  free(r.out);
}

TEST(genexpMultiForDependent) {  // 依赖型第二 iterable：fors[i≥1] 逐轮求值锁定
  RunResult r = runSrc(
      "var xss = [[1, 2], [3]]\n"
      "var g = (y for x in xss for y in x)\n"
      "var got = g.toList()\n"
      "print(got)");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "[1, 2, 3]\n", r.out);
  free(r.out);
}

// ---------- 嵌套运行窗口回归（T026：嵌套运行窗口可移动对象） ----------

TEST(nestedGcGeneratorMaterialization) {
  // churn 每次调用分配越 young 7/8 线（缺省 256KB 下亦真实触发 minor）：生成器恢复/谓词调用等嵌套
  // 运行窗口内 GC 移动 young 对象——窗口后沿用 C 副本（迭代器/回调/元素）即旧址
  //（旧实现：toList 排干生成器时次轮推进读旧址即崩；each 同理）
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
      "func* gen(n) {\n"
      "    for i in range(n) {\n"
      "        churn()\n"
      "        yield [i, i * 10]\n"
      "    }\n"
      "}\n"
      "var xs = [1, 2, 3, 4, 5, 6]\n"
      "print(gen(4).toList())\n"
      "var evens = (x for x in xs if x % 2 == 0)\n"
      "print(evens.drop(1).take(2).toList())\n"
      "gen(3).each(func(x) { churn(); return nil })\n"
      "print(\"each-ok\")\n"
      "var total = 0\n"
      "for v in gen(3) {\n"
      "    churn()\n"
      "    total = total + v[1]\n"
      "}\n"
      "print(total)\n"
      "print(sum(x for x in xs if x < 5), min(x * 10 for x in xs), "
      "max(x * 10 for x in xs), len(set(x % 3 for x in xs)))");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "[[0, 0], [1, 10], [2, 20], [3, 30]]\n[4, 6]\neach-ok\n30\n10 10 60 3\n", r.out);
  free(r.out);
}

TEST(filterPredicateFalseWithGcChurn) {  // T026 回归：FILTER 谓词假返回 + 谓词内 GC 搅动——slab 壳不可动
  // 不变量（壳居 arena 恒 old；谓词嵌套运行的回边安全点 GC 移动 young 后，壳内 src/fn 槽经
  // markFn 修正、元素 C 副本经栈槽重取——旧实现沿用副本即旧址悬垂）。假两次后真：输出恰 [30, 40]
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
      "var n = 0\n"
      "func pred(x) {\n"
      "    churn()\n"
      "    n = n + 1\n"
      "    return n > 2\n"
      "}\n"
      "print(iter([10, 20, 30, 40]).filter(pred).toList())");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "[30, 40]\n", r.out);
  free(r.out);
}

// ---------- GC 压力（Task 7） ----------

TEST(gcSuspendedReachableSurvives) {  // DoD：挂起生成器可达 → 快照/闭包跨多轮回收存活
  RunResult r = runSrcGcStress(
      "func* nums() {\n    yield 1\n    yield 2\n    yield 3\n}\n"
      "var g = nums()\nprint(next(g))\n"
      "for i in range(100) {\n    var junk = range(50).toList()\n}\n"
      "print(next(g), next(g), next(g))");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "1\n2 3 nil\n", r.out);
  free(r.out);
}

TEST(gcUnreachableCoroutinesSwept) {  // DoD：不可达挂起协程连同快照清扫（freeData 路径）
  RunResult r = runSrcGcStress(
      "func* nums() {\n    var big = range(20).toList()\n    yield len(big)\n    yield 99\n}\n"
      "var total = 0\nfor i in range(200) {\n    var junk = nums()\n    next(junk)\n    total = total + 1\n}\n"
      "print(total)");
  EXPECT(ctx, r.compileOk);
  EXPECT_STREQ(ctx, "200\n", r.out);
  free(r.out);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      genStarFuncCompiles,
      implicitYieldFuncCompiles,
      coroObjectBasics,
      genCallIsLazy,
      genFibSixNexts,
      genExhaustedNilForever,
      genForInDirect,
      genCallbackPathLazy,
      genClosureAliasingAcrossYield,
      genTwoInstancesIndependent,
      genYieldInNestedFuncBelongsToNested,
      genImplicitYieldRuntime,
      genStatePreservedAcrossResume,
      genForInWithBreak,
      genDefaultAndRestParams,
      genMethodNextForm,
      genReentrantResumeRejected,
      genexpLazyTakeOnlyThree,
      genexpFirstIterableEager,
      genexpEquivalenceWithComprehension,
      genexpSoleCallArgStillWorks,
      genexpMultiFor,
      genexpCapturesOuterLocal,
      genexpMultiForDependent,
      nestedGcGeneratorMaterialization,
      filterPredicateFalseWithGcChurn,
      gcSuspendedReachableSurvives,
      gcUnreachableCoroutinesSwept,
  };
  int total = (int)(sizeof(tests) / sizeof(tests[0]));
  for (int i = 0; i < total; i++) {
    if (only < 0 || only == i) {
      tests[i](&ctx);
    }
  }
  if (ctx.failures == 0) {
    printf("all tests passed\n");
  }
  return ctx.failures == 0 ? 0 : 1;
}
