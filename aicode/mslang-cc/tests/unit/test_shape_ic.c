// T022：Shape 转移链 + 内联缓存单测——Task 1 起步：Shape 共享/分叉/溢出/GC 压力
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
#include "obj/obj_class.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/shape.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "test_harness.h"
#include "vm/ic.h"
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

// 供 IC 计数断言复用的执行入口（Task 3+ 扩展）：本任务先立结构体
typedef struct VmRun {
  MsVM vm;
  Chunk c;
  bool ok;  // compile+run 就绪
} VmRun;

TEST(shapeShareSameOrder) {  // 同类同序同名字段 → Shape 指针相同（转移链共享；klass==NULL 为私有种子不共享）
  MsVM vm;
  msVmInit(&vm);
  MsObjString* cn = msInternBytes(&vm, "C", 1);
  MsObjClass* klass = msObjClassNew(&vm, cn);
  EXPECT(ctx, klass != NULL);
  MsObjInstance* a = msObjInstanceNew(&vm, klass);
  MsObjInstance* b = msObjInstanceNew(&vm, klass);
  EXPECT(ctx, a != NULL && b != NULL);
  msVmPush(&vm, msValueObj(&a->head));
  msVmPush(&vm, msValueObj(&b->head));
  MsObjString* k = msInternBytes(&vm, "x", 1);
  MsValue v = msValueInt(1);
  EXPECT(ctx, msShapeFieldSet(&vm, a, k, &v));
  EXPECT(ctx, msShapeFieldSet(&vm, b, k, &v));
  EXPECT(ctx, a->shape == b->shape);
  vm.stackTop -= 2;
  msVmFree(&vm);
}

TEST(shapeForkDifferentNames) {  // 同类同序不同名字段 → 两个子 Shape（类种子分叉）
  MsVM vm;
  msVmInit(&vm);
  MsObjString* cn = msInternBytes(&vm, "C", 1);
  MsObjClass* klass = msObjClassNew(&vm, cn);
  EXPECT(ctx, klass != NULL);
  MsObjInstance* a = msObjInstanceNew(&vm, klass);
  MsObjInstance* b = msObjInstanceNew(&vm, klass);
  EXPECT(ctx, a != NULL && b != NULL);
  msVmPush(&vm, msValueObj(&a->head));
  msVmPush(&vm, msValueObj(&b->head));
  MsValue v = msValueInt(2);
  MsObjString* ka = msInternBytes(&vm, "a", 1);
  MsObjString* kb = msInternBytes(&vm, "b", 1);
  EXPECT(ctx, msShapeFieldSet(&vm, a, ka, &v));
  EXPECT(ctx, msShapeFieldSet(&vm, b, kb, &v));
  EXPECT(ctx, a->shape != b->shape);
  EXPECT(ctx, a->shape->parent == b->shape->parent);  // 同一类种子分叉
  vm.stackTop -= 2;
  msVmFree(&vm);
}

TEST(shapeOverflow12) {  // 12 字段：8 内联 + 4 溢出，读写全验证
  MsVM vm;
  msVmInit(&vm);
  MsObjInstance* inst = msObjInstanceNew(&vm, NULL);
  EXPECT(ctx, inst != NULL);
  msVmPush(&vm, msValueObj(&inst->head));
  char nm[4] = "f00";
  for (int i = 0; i < 12; i++) {
    snprintf(nm, sizeof(nm), "f%d", i);
    MsObjString* k = msInternBytes(&vm, nm, (int32_t)strlen(nm));
    MsValue v = msValueInt(100 + i);
    EXPECT(ctx, msShapeFieldSet(&vm, inst, k, &v));
  }
  EXPECT_EQ(ctx, 12, inst->shape->count);
  for (int i = 0; i < 12; i++) {
    snprintf(nm, sizeof(nm), "f%d", i);
    MsObjString* k = msInternBytes(&vm, nm, (int32_t)strlen(nm));
    MsValue got;
    EXPECT(ctx, msShapeFieldGet(inst, k, &got));
    EXPECT_EQ(ctx, 100 + i, got.as.i);
  }
  EXPECT(ctx, inst->overflow != NULL);
  EXPECT_EQ(ctx, 4, inst->overflow->count);
  vm.stackTop--;
  msVmFree(&vm);
}

TEST(shapeGcStress) {  // 每分配点强制 minor + 投毒：转移链构造期对象持续移动，值仍正确（root 纪律）
  // T026 语义迁移：微阈 1B 在新 guard 下即 OOM（full 后仍超），改以 MS_GC_STRESS 施压——
  // 比"分配触发回收"更强：任何分配窗口后旧 C 指针即毒值，越窗沿用当场显形
  MsVM vm;
#if defined(_MSC_VER)
  _putenv("MS_GC_STRESS=1");
#else
  setenv("MS_GC_STRESS", "1", 1);
#endif
  msVmInit(&vm);
#if defined(_MSC_VER)
  _putenv("MS_GC_STRESS=");
#else
  unsetenv("MS_GC_STRESS");
#endif
  MsObjInstance* inst = msObjInstanceNew(&vm, NULL);
  EXPECT(ctx, inst != NULL);
  if (inst == NULL) {  // 防御：EXPECT 不中断，NULL 下解引用即崩
    msVmFree(&vm);
    return;
  }
  msVmPush(&vm, msValueObj(&inst->head));
  const int32_t root = vm.stackTop - 1;  // inst root 槽下标（分配窗口后经槽重取现址）
  for (int i = 0; i < 5; i++) {
    char nm[4];
    snprintf(nm, sizeof(nm), "g%d", i);
    MsObjString* k = msInternBytes(&vm, nm, (int32_t)strlen(nm));  // 分配窗口：inst 可移动
    inst = (MsObjInstance*)vm.stack[root].as.obj;
    MsValue v = msValueInt(i);
    EXPECT(ctx, msShapeFieldSet(&vm, inst, k, &v));  // 窗口后现址写入（旧址即毒值）
  }
  MsValue got;
  MsObjString* k2 = msInternBytes(&vm, "g4", 2);
  inst = (MsObjInstance*)vm.stack[root].as.obj;
  EXPECT(ctx, msShapeFieldGet(inst, k2, &got));
  EXPECT_EQ(ctx, 4, got.as.i);
  vm.stackTop--;
  msVmFree(&vm);
}

TEST(shapeOrderForkConverge) {  // 同字段不同顺序 → 中途分叉；同序段仍共享（hidden class 经典坑）
  MsVM vm;
  msVmInit(&vm);
  MsObjString* cn = msInternBytes(&vm, "C", 1);
  MsObjClass* klass = msObjClassNew(&vm, cn);
  EXPECT(ctx, klass != NULL);
  MsObjInstance* a = msObjInstanceNew(&vm, klass);
  MsObjInstance* b = msObjInstanceNew(&vm, klass);
  EXPECT(ctx, a != NULL && b != NULL);
  msVmPush(&vm, msValueObj(&a->head));
  msVmPush(&vm, msValueObj(&b->head));
  MsValue v = msValueInt(3);
  MsObjString* kx = msInternBytes(&vm, "x", 1);
  MsObjString* ky = msInternBytes(&vm, "y", 1);
  EXPECT(ctx, msShapeFieldSet(&vm, a, kx, &v));  // a: x
  EXPECT(ctx, msShapeFieldSet(&vm, b, ky, &v));  // b: y（同位不同名 → 分叉）
  EXPECT(ctx, a->shape != b->shape);
  EXPECT(ctx, msShapeFieldSet(&vm, a, ky, &v));  // a: x,y
  EXPECT(ctx, msShapeFieldSet(&vm, b, kx, &v));  // b: y,x（顺序异 → 仍两链不合并）
  EXPECT(ctx, a->shape != b->shape);
  MsObjInstance* c = msObjInstanceNew(&vm, klass);
  EXPECT(ctx, c != NULL);
  msVmPush(&vm, msValueObj(&c->head));
  EXPECT(ctx, msShapeFieldSet(&vm, c, kx, &v));  // c: x（与 a 首步同序同名 → 共享）
  EXPECT(ctx, c->shape == a->shape->parent);
  vm.stackTop -= 3;
  msVmFree(&vm);
}

// 编译 + 执行 + 保留 VM 供计数断言（stats 字段 MS_VM_STATS 门控）。VM 写入调用方持有的 *r（居调用方帧直至 msVmFree）——
// 契约：初始化后的 MsVM 不得按值拷贝/移动（GC 线程 / 调度器持有其地址，见 vm.h msVmInit 注），故不按值返回；返回 r->ok
static bool runSrcKeep(const char* src, VmRun* r) {
  r->ok = false;
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "t.ms", &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod == NULL) {
    astArenaDestroy(&arena);
    return false;
  }
  Binder b;
  binderInit(&b, &arena, "t.ms", &diags);
  binderBind(&b, mod);
  binderDestroy(&b);
  if (!compilerCompile(mod, &r->c, "t.ms", &diags)) {
    astArenaDestroy(&arena);
    return false;
  }
  r->ok = true;
  msVmInit(&r->vm);
  FILE* f = tmpfile();
  r->vm.out = f;
  msVmRun(&r->vm, &r->c);
  astArenaDestroy(&arena);
  return true;
}

static void vmRunFree(VmRun* r) {
  char* o = slurpTmp(r->vm.out);
  free(o);
  msVmFree(&r->vm);
  chunkFree(&r->c);
}

TEST(statsInstrsCounted) {  // 指令计数 > 0（MS_VM_STATS 默认 ON 编译；range(50) 实测 ~360 条）
  VmRun r;
  runSrcKeep("var i = 0\nfor i in range(50) { i = i + 1 }\nprint(i)", &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;  // 编译失败：VM 未初始化，后续断言无意义（fail-fast）
  }
  EXPECT(ctx, !r.vm.hasError);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.instrs > 100);
#endif
  vmRunFree(&r);
}

TEST(chunkIcSlotAlloc) {  // chunkAddIcSlot 递增与 0xFF 哨兵
  Chunk c;
  chunkInit(&c, "t", 1);
  EXPECT_EQ(ctx, 0, chunkAddIcSlot(&c));
  EXPECT_EQ(ctx, 1, chunkAddIcSlot(&c));
  EXPECT_EQ(ctx, 2, (int)c.nIcSlots);
  for (int i = 2; i < 255; i++) {
    EXPECT_EQ(ctx, i, chunkAddIcSlot(&c));
  }
  EXPECT_EQ(ctx, 255, (int)c.nIcSlots);  // 0..254 已发
  EXPECT_EQ(ctx, 0xFF, chunkAddIcSlot(&c));  // 耗尽：哨兵，不再增长
  EXPECT_EQ(ctx, 0xFF, chunkAddIcSlot(&c));
  EXPECT_EQ(ctx, 255, (int)c.nIcSlots);
  chunkFree(&c);
}

TEST(icRegistryBlockFor) {  // 同 chunk 复用块；不同 chunk 各得块；块零初始化
  MsVM vm;
  msVmInit(&vm);
  Chunk a, b;
  chunkInit(&a, "a", 1);
  chunkInit(&b, "b", 1);
  (void)chunkAddIcSlot(&a);
  (void)chunkAddIcSlot(&a);
  (void)chunkAddIcSlot(&b);
  MsIcSlot* ba = msIcBlockFor(&vm, &a);
  MsIcSlot* ba2 = msIcBlockFor(&vm, &a);
  MsIcSlot* bb = msIcBlockFor(&vm, &b);
  EXPECT(ctx, ba != NULL && ba2 == ba);
  EXPECT(ctx, bb != NULL && bb != ba);
  EXPECT(ctx, ba[0].e[0].kind == MS_IC_EMPTY && ba[1].used == 0 && !ba[0].mega);
  EXPECT(ctx, bb[0].e[3].kind == MS_IC_EMPTY);
  chunkFree(&a);
  chunkFree(&b);
  msVmFree(&vm);  // 注册表随 VM 释放（chunk 先于 VM free：注册表仅存键，无 chunk 反向解引用）
}

TEST(icProbeFillMega) {  // probe/fill 环形 + 第 5 键 megamorphic（键用 intern 串对象冒充）
  MsVM vm;
  msVmInit(&vm);
  MsIcSlot s;
  memset(&s, 0, sizeof(s));
  MsObj* keys[5];
  for (int i = 0; i < 5; i++) {
    char nm[3] = {0};
    snprintf(nm, sizeof(nm), "k%d", i);
    keys[i] = (MsObj*)msInternBytes(&vm, nm, 2);
    EXPECT(ctx, keys[i] != NULL);
  }
  EXPECT(ctx, msIcProbe(&vm, &s, keys[0]) == NULL);  // 空 miss
  msIcFill(&vm, &s, keys[0], MS_IC_VALUE, 0, msValueInt(10));
  const MsIcEntry* e = msIcProbe(&vm, &s, keys[0]);
  EXPECT(ctx, e != NULL && e->kind == MS_IC_VALUE && e->val.as.i == 10);
  EXPECT(ctx, msIcProbe(&vm, &s, keys[1]) == NULL);  // 异键 miss
  msIcFill(&vm, &s, keys[1], MS_IC_VALUE, 0, msValueInt(11));
  msIcFill(&vm, &s, keys[2], MS_IC_VALUE, 0, msValueInt(12));
  msIcFill(&vm, &s, keys[3], MS_IC_VALUE, 0, msValueInt(13));
  EXPECT(ctx, msIcProbe(&vm, &s, keys[2]) != NULL);  // 4 路全命中
  msIcFill(&vm, &s, keys[4], MS_IC_VALUE, 0, msValueInt(14));  // 第 5 键 → mega
  EXPECT(ctx, s.mega);
  EXPECT(ctx, s.used == 0);  // 条目已清（标记面归零）
  EXPECT(ctx, msIcProbe(&vm, &s, keys[0]) == NULL);  // mega 后恒 miss
  msIcFill(&vm, &s, keys[0], MS_IC_VALUE, 0, msValueInt(1));  // 不再填充
  EXPECT(ctx, s.used == 0 && s.mega);
#ifdef MS_VM_STATS
  EXPECT(ctx, vm.stats.icHit == 2 && vm.stats.icMiss == 3 && vm.stats.icMega == 1);
#endif
  msVmFree(&vm);
}

TEST(icEntriesAreGcRoots) {  // 注册表条目持堆对象强制回收后仍存活（markRoots 契约）
  MsVM vm;
  msVmInit(&vm);
  Chunk c;
  chunkInit(&c, "t", 1);
  (void)chunkAddIcSlot(&c);
  MsIcSlot* block = msIcBlockFor(&vm, &c);
  EXPECT(ctx, block != NULL);
  // val 用可回收 list 对象（intern 串属永久代（intern.c s->head.flags |= PERMANENT），令测试空转）
  // key 沿用 intern 串冒充 Shape/Class：条目完整性 + val 存活为本测焦点
  MsObjString* keyStr = msInternBytes(&vm, "kk", 2);
  MsObjList* val1 = msObjListNew(&vm);
  EXPECT(ctx, keyStr != NULL && val1 != NULL);
  msIcFill(&vm, &block[0], (MsObj*)keyStr, MS_IC_VALUE, 0, msValueObj((MsObj*)val1));
  // 同键原位覆盖分支（probe-then-fill 纪律防御路径）：重填后旧 val 无 root 可被回收
  MsObjList* val2 = msObjListNew(&vm);
  EXPECT(ctx, val2 != NULL);
  msIcFill(&vm, &block[0], (MsObj*)keyStr, MS_IC_VALUE, 0, msValueObj((MsObj*)val2));
  gcCollectAll(&vm);  // 注册表外无 root：条目本身须保 key/val 活
  gcCollectAll(&vm);
  const MsIcEntry* e = msIcProbe(&vm, &block[0], (MsObj*)keyStr);
  EXPECT(ctx, e != NULL && e->kind == MS_IC_VALUE);
  // T026 语义迁移：移动式 GC——IC 条目经 root 标记就地修正（key 为 intern 串 perm 不动，
  // val young 副本已迁移）；旧 C 指针失效，改验类型/计数 + 副本可达（断言强度保持）
  EXPECT(ctx, e->val.as.obj != (MsObj*)val2 && e->val.as.obj->type == MS_OBJ_LIST);
  EXPECT(ctx, ((MsObjList*)e->val.as.obj)->count == 0);  // 解引用安全 = 回收期未被收割
  chunkFree(&c);
  msVmFree(&vm);
}

// ---------- Task 4：LOAD_GLOBAL_IC——map 版本号、槽直查与编译器切换 ----------

TEST(icGlobalHit) {  // 循环读全局：ic 命中计数增长 + STORE_GLOBAL 覆盖可见（值不缓存）
  VmRun r;
  runSrcKeep(
      "var g = 1\n"
      "func rd() -> g\n"
      "var acc = 0\n"
      "for i in range(50) {\n"
      "    acc = acc + rd()\n"
      "}\n"
      "g = 2\n"
      "acc = acc + rd()\n"
      "print(acc)",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);  // slurp 内 fclose：以下手工释放（vmRunFree 会二次 slurp 同一 FILE*）
  EXPECT_STREQ(ctx, "52\n", out);
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icHit >= 50);  // rd 内 LOAD_GLOBAL_IC 站点：50 轮 + 1 次
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGlobalRehashInvalidates) {  // 缓存后 globals 再哈希：版本失效 → 重填后值正确
  char src[2048];
  int pos = snprintf(src, sizeof(src), "var a0 = 100\nfunc rd() -> a0\nvar v1 = rd()\n");
  for (int i = 0; i < 40; i++) {
    pos += snprintf(src + pos, sizeof(src) - (size_t)pos, "var g%d = %d\n", i, i);
  }
  snprintf(src + pos, sizeof(src) - (size_t)pos, "var v2 = rd()\nprint(v1 + v2)");
  VmRun r;
  runSrcKeep(src, &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);  // 同上：slurp 后手工释放
  EXPECT_STREQ(ctx, "200\n", out);
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icMiss >= 2);  // 版本失效后重填（fill 前 miss + 重填后不再 miss）
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGlobalBuiltinFallback) {  // 内置名（print 等）不经 globals：语义不变、恒可取
  VmRun r;
  runSrcKeep("var p = print\np(7)", &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);  // 同上：slurp 后手工释放
  EXPECT_STREQ(ctx, "7\n", out);
  free(out);
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGlobalUndefinedErrUnchanged) {  // 未定义名错误措辞/行为与慢路径一致（负结果不缓存）
  RunResult r = runSrc("func f() -> nosuch\nf()");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "RuntimeError: undefined name 'nosuch'", r.err);
  free(r.out);
}

// ---------- Task 5：GET_ATTR 内联缓存——Shape 键（实例）/Class 键（类）----------

TEST(icGetAttrFieldHit) {  // 同型实例循环字段读：命中计数增长 + 值正确（热循环仅局部/参——IC 命中独占归因 GET_ATTR）
  VmRun r;
  runSrcKeep(
      "class P {\n"
      "    var x, y\n"
      "    func __init__(a, b) {\n"
      "        this.x = a\n"
      "        this.y = b\n"
      "    }\n"
      "}\n"
      "func main(p, n) {\n"
      "    var acc = 0\n"
      "    for i in range(n) {\n"
      "        acc = acc + p.x + p.y\n"
      "    }\n"
      "    print(acc)\n"
      "}\n"
      "main(P(3, 4), 30)",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "210\n", out);
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icHit >= 50);  // p.x/p.y 各 30 次执行：29 命中×2（首执行 miss 填充；背景 ≤3）
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGetAttrTransitionRefill) {  // Shape 迁移后：旧条目不再误命中，新形态重填后值正确（DoD 核心）
  VmRun r;
  runSrcKeep(
      "class P {\n"
      "    var x\n"
      "    func __init__(a) {\n"
      "        this.x = a\n"
      "    }\n"
      "}\n"
      "func rd(p) -> p.x\n"
      "var p = P(1)\n"
      "var v1 = rd(p)\n"  // 填充 {shape(x), FIELD 0}
      "p.y = 100\n"       // Shape 迁移（新增字段；shape(x,y)）
      "p.x = 2\n"
      "var v2 = rd(p)\n"  // 新 shape miss → 重填 → x 仍在槽 0
      "var v3 = p.y\n"    // 新站点新 shape 填充
      "print(v1 + v2 + v3)",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "103\n", out);
  free(out);
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGetAttrMethodAndStatic) {  // 方法 GET_ATTR 物化 bound（命中）+ 类静态读（Class 键）
  VmRun r;
  runSrcKeep(
      "class C {\n"
      "    static var SV = 5\n"
      "    func m() -> 7\n"
      "}\n"
      "func main(c, cls, n, k) {\n"
      "    var acc = 0\n"
      "    for i in range(n) {\n"
      "        var bm = c.m\n"  // GET_ATTR c.m → bound（成员调用特型走 CALL_METHOD 不经此，须中转）
      "        acc = acc + bm()\n"
      "    }\n"
      "    for i in range(k) {\n"
      "        acc = acc + cls.SV\n"
      "    }\n"
      "    print(acc)\n"
      "}\n"
      "main(C(), C, 20, 10)",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "190\n", out);
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icHit >= 15);  // 方法站点 19（首执行 miss 填充）；类静态可变不缓存（见 icGetAttrStaticFresh）
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGetAttrErrNotCached) {  // AttributeError 负结果不缓存：错误措辞不变
  RunResult r = runSrc(
      "class C {\n"
      "    func m() -> 1\n"
      "}\n"
      "var c = C()\n"
      "func boom() {\n"
      "    return c.nope\n"
      "}\n"
      "boom()");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "AttributeError: 'C' has no attribute 'nope'", r.err);
  free(r.out);
}

TEST(icGetAttrStaticFresh) {  // 可变静态（类键/实例 MRO 键）不缓存：热站点跨写恒读新值
  VmRun r;
  runSrcKeep(
      "class B {\n"
      "    static var n = 0\n"
      "    func bump() { B.n = B.n + 1 }\n"  // 站内 GET_ATTR B.n 执行两次：须恒现读
      "}\n"
      "func rd(cls) {\n"
      "    var acc = 0\n"
      "    for i in range(3) {\n"
      "        acc = acc + cls.n\n"  // 类键热站点 ×3
      "    }\n"
      "    return acc\n"
      "}\n"
      "func rdi(c) {\n"
      "    var acc = 0\n"
      "    for i in range(3) {\n"
      "        acc = acc + c.n\n"  // 实例经 MRO 读静态热站点 ×3（无同名字段）
      "    }\n"
      "    return acc\n"
      "}\n"
      "var b = B()\n"
      "b.bump()\n"
      "print(rd(B))\n"  // n=1 → 3（误缓存旧值则 0）
      "b.bump()\n"
      "print(rd(B))\n"  // n=2 → 6
      "print(rdi(b))\n",
      &r);  // n=2 → 6
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "3\n6\n6\n", out);
  free(out);
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icGetAttrClassMethodHit) {  // 类接收者方法读：Class 键命中（Task 5 遗留覆盖缺口）
  VmRun r;
  runSrcKeep(
      "class C {\n"
      "    func m(a) -> this.v + a\n"
      "    var v\n"
      "    func __init__() {\n"
      "        this.v = 100\n"
      "    }\n"
      "}\n"
      "var c = C()\n"
      "func run(cls, o) {\n"  // 参数隔离：全局装载命中不入账
      "    var acc = 0\n"
      "    for i in range(10) {\n"
      "        var bm = cls.m\n"  // GET_ATTR 类接收者（06 §3 显式 this 形态）
      "        acc = acc + bm(o, i)\n"
      "    }\n"
      "    return acc\n"
      "}\n"
      "print(run(C, c))",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "1045\n", out);  // 10 × (100 + Σi=0..9) = 10×100 + 45
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icHit >= 9);  // cls.m 站点：10 轮 9 命中
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icCallMethodHit) {  // 同型循环方法直调：命中增长 + 输出正确（this 注入语义不变）
  VmRun r;
  runSrcKeep(
      "class C {\n"
      "    var v\n"
      "    func __init__(a) {\n"
      "        this.v = a\n"
      "    }\n"
      "    func add(n) -> this.v + n\n"
      "}\n"
      "func run(c) -> c.add(1)\n"
      "var c = C(10)\n"
      "var acc = 0\n"
      "for i in range(30) {\n"
      "    acc = acc + run(c)\n"
      "}\n"
      "print(acc)",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "330\n", out);
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icHit >= 130);  // c.add 站点 +29（共 5 热站点 ×29=145；背景装载 116 < 130 → IC 失效即红）
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(icCallMethodFieldCallableSwap) {  // 字段持函数 → IC 命中直调；字段换非可调用 → 同措辞 TypeError
  RunResult r = runSrc(
      "class C {\n"
      "    var f\n"
      "    func __init__(g) {\n"
      "        this.f = g\n"
      "    }\n"
      "}\n"
      "func twice(n) -> n * 2\n"
      "var c = C(twice)\n"
      "print(c.f(21))\n"
      "c.f = 3\n"
      "print(c.f(1))\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "42\n", r.out);
  EXPECT(ctx, strstr(r.err, "TypeError") != NULL);
  free(r.out);
}

TEST(icCallMethodEquivalence) {  // CALL_METHOD vs GET_ATTR+CALL 同源对照（任务表 6 行）
  const char* a =  // CALL_METHOD 形态（obj.m(args)）
      "class C {\n"
      "    var v\n"
      "    func __init__(a) {\n"
      "        this.v = a\n"
      "    }\n"
      "    func scale(n) -> this.v * n\n"
      "}\n"
      "var c = C(6)\n"
      "var acc = 0\n"
      "for i in range(10) {\n"
      "    acc = acc + c.scale(i)\n"
      "}\n"
      "print(acc)\n";
  const char* b =  // GET_ATTR+CALL 形态（先取绑定再调用——this 经 bound 保持）
      "class C {\n"
      "    var v\n"
      "    func __init__(a) {\n"
      "        this.v = a\n"
      "    }\n"
      "    func scale(n) -> this.v * n\n"
      "}\n"
      "var c = C(6)\n"
      "var acc = 0\n"
      "for i in range(10) {\n"
      "    var m = c.scale\n"
      "    acc = acc + m(i)\n"
      "}\n"
      "print(acc)\n";
  RunResult ra = runSrc(a);
  RunResult rb = runSrc(b);
  EXPECT(ctx, ra.compileOk && !ra.hasError);
  EXPECT(ctx, rb.compileOk && !rb.hasError);
  EXPECT_STREQ(ctx, ra.out, rb.out);
  EXPECT_STREQ(ctx, "270\n", ra.out);
  free(ra.out);
  free(rb.out);
}

TEST(icPicMegamorphic) {  // 单站点 5 形态轮询：第 5 形态后 megamorphic（DoD）
  char src[1024];
  int pos = 0;
  for (int i = 0; i < 5; i++) {
    pos += snprintf(src + pos, sizeof(src) - (size_t)pos,
                    "class K%d {\n    var v\n    func __init__(a) {\n        this.v = a\n    }\n"
                    "    func get() -> this.v + %d\n}\n",
                    i, i);
  }
  pos += snprintf(src + pos, sizeof(src) - (size_t)pos,
                  "var xs = [K0(0), K1(0), K2(0), K3(0), K4(0)]\n"
                  "func call(o) -> o.get()\n"
                  "var acc = 0\n"
                  "for i in range(25) {\n"
                  "    acc = acc + call(xs[i %% 5])\n"
                  "}\n"
                  "print(acc)\n");
  VmRun r;
  runSrcKeep(src, &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "50\n", out);  // 25 轮 × (0+1+2+3+4)/5 = 50
  free(out);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.icMega >= 1);  // o.get() 单站点：第 5 形态 → mega
#endif
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

// ---------- Task 7：slab 对象池——bound 物化/回收 + upvalue/迭代器计数 ----------

TEST(slabPoolBoundRecycled) {  // 低堆压下 bound 物化/回收：池命中与回收计数增长（22 §9）
  char src[512];
  snprintf(src, sizeof(src),
           "class C {\n"
           "    func m() -> 1\n"
           "}\n"
           "var c = C()\n"
           "var acc = 0\n"
           "var i = 0\n"
           "while i < 300 {\n"
           "    var b = c.m\n"  // GET_ATTR 物化 bound（短命；跨轮回收）
           "    acc = acc + b()\n"
           "    i = i + 1\n"
           "}\n"
           "print(acc)");
#if defined(_MSC_VER)
  _putenv("MS_GC_HEAP_MAX=32768");
#else
  setenv("MS_GC_HEAP_MAX", "32768", 1);
#endif
  VmRun r;
  runSrcKeep(src, &r);
#if defined(_MSC_VER)
  _putenv("MS_GC_HEAP_MAX=");
#else
  unsetenv("MS_GC_HEAP_MAX");
#endif
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "300\n", out);
  free(out);
  EXPECT(ctx, r.vm.heap->slabMalloc[MS_SLAB_BOUND] > 0);   // 首批新块
  const char* slabEnv = getenv("MS_SLAB_OFF");  // ASan 对照跑（池关）时回收/命中计数结构性为零，断言空转
  if (slabEnv == NULL || slabEnv[0] == '\0') {
    EXPECT(ctx, r.vm.heap->slabRecycle[MS_SLAB_BOUND] > 0);  // 回收入池
    EXPECT(ctx, r.vm.heap->slabHit[MS_SLAB_BOUND] > 0);      // 复用命中
  }
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

TEST(slabPoolUpvalueAndIter) {  // 闭包捕获 + 循环迭代器：对应池计数非零
  VmRun r;
  runSrcKeep(
      "func run() {\n"  // j 须为帧局部（模块层 var 是全局，无 upvalue 捕获）
      "    var total = 0\n"
      "    var i = 0\n"
      "    while i < 100 {\n"
      "        var j = i\n"
      "        var f = func() -> j\n"  // 每轮闭包捕获（upvalue 短命）
      "        total = total + f()\n"
      "        i = i + 1\n"
      "    }\n"
      "    return total\n"
      "}\n"
      "var t = run()\n"
      "for k in range(50) {\n"
      "    t = t + k\n"
      "}\n"
      "print(t)",
      &r);
  EXPECT(ctx, r.ok);
  if (!r.ok) {
    return;
  }
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "6175\n", out);  // Σ0..99 = 4950 + Σ0..49 = 1225
  free(out);
  EXPECT(ctx, r.vm.heap->slabMalloc[MS_SLAB_UPVALUE] > 0);
  EXPECT(ctx, r.vm.heap->slabMalloc[MS_SLAB_ITER] > 0);
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

// MS_SLAB_OFF：低堆压下回收计数为零 + 行为不变
// T026 起语义=不入池（死 chunk 滞留 arena 至 heapFree；分配仍 arena bump，非真 free）
TEST(slabOffRestoresFree) {
  char src[512];
  snprintf(src, sizeof(src),
           "class C {\n"
           "    func m() -> 1\n"
           "}\n"
           "var c = C()\n"
           "var acc = 0\n"
           "var i = 0\n"
           "while i < 300 {\n"
           "    var b = c.m\n"
           "    acc = acc + b()\n"
           "    i = i + 1\n"
           "}\n"
           "print(acc)");
#if defined(_MSC_VER)
  _putenv("MS_GC_HEAP_MAX=32768");
  _putenv("MS_SLAB_OFF=1");
#else
  setenv("MS_GC_HEAP_MAX", "32768", 1);
  setenv("MS_SLAB_OFF", "1", 1);
#endif
  VmRun r;
  runSrcKeep(src, &r);
#if defined(_MSC_VER)
  _putenv("MS_GC_HEAP_MAX=");
  _putenv("MS_SLAB_OFF=");
#else
  unsetenv("MS_GC_HEAP_MAX");
  unsetenv("MS_SLAB_OFF");
#endif
  EXPECT(ctx, r.ok);
  if (!r.ok) return;
  EXPECT(ctx, !r.vm.hasError);
  char* out = slurpTmp(r.vm.out);
  EXPECT_STREQ(ctx, "300\n", out);
  free(out);
  EXPECT(ctx, r.vm.heap->slabRecycle[MS_SLAB_BOUND] == 0);  // 不入池
  EXPECT(ctx, r.vm.heap->slabHit[MS_SLAB_BOUND] == 0);      // 无复用
  EXPECT(ctx, r.vm.heap->slabMalloc[MS_SLAB_BOUND] > 0);    // 全新 chunk（arena bump，无复用）
  msVmFree(&r.vm);
  chunkFree(&r.c);
}

int main(void) {
  TestCtx ctx = {0};
  shapeShareSameOrder(&ctx);
  shapeForkDifferentNames(&ctx);
  shapeOverflow12(&ctx);
  shapeGcStress(&ctx);
  shapeOrderForkConverge(&ctx);
  statsInstrsCounted(&ctx);
  chunkIcSlotAlloc(&ctx);
  icRegistryBlockFor(&ctx);
  icProbeFillMega(&ctx);
  icEntriesAreGcRoots(&ctx);
  icGlobalHit(&ctx);
  icGlobalRehashInvalidates(&ctx);
  icGlobalBuiltinFallback(&ctx);
  icGlobalUndefinedErrUnchanged(&ctx);
  icGetAttrFieldHit(&ctx);
  icGetAttrTransitionRefill(&ctx);
  icGetAttrMethodAndStatic(&ctx);
  icGetAttrErrNotCached(&ctx);
  icGetAttrStaticFresh(&ctx);
  icGetAttrClassMethodHit(&ctx);
  icCallMethodHit(&ctx);
  icCallMethodFieldCallableSwap(&ctx);
  icCallMethodEquivalence(&ctx);
  icPicMegamorphic(&ctx);
  slabPoolBoundRecycled(&ctx);
  slabPoolUpvalueAndIter(&ctx);
  slabOffRestoresFree(&ctx);
  if (ctx.failures > 0) {
    fprintf(stderr, "shape_ic: %d failure(s)\n", ctx.failures);
    return 1;
  }
  printf("shape_ic: all tests passed\n");
  return 0;
}
