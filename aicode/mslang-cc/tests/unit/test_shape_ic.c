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
#include "obj/obj_string.h"
#include "obj/shape.h"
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

TEST(shapeGcStress) {  // 阈值 1B：转移链构造期反复整堆回收，值仍正确（root 纪律）
  MsVM vm;
#if defined(_MSC_VER)
  _putenv("MS_GC_HEAP_MAX=1");
#else
  setenv("MS_GC_HEAP_MAX", "1", 1);
#endif
  msVmInit(&vm);
#if defined(_MSC_VER)
  _putenv("MS_GC_HEAP_MAX=");
#else
  unsetenv("MS_GC_HEAP_MAX");
#endif
  MsObjInstance* inst = msObjInstanceNew(&vm, NULL);
  EXPECT(ctx, inst != NULL);
  msVmPush(&vm, msValueObj(&inst->head));
  for (int i = 0; i < 5; i++) {
    char nm[4];
    snprintf(nm, sizeof(nm), "g%d", i);
    MsObjString* k = msInternBytes(&vm, nm, (int32_t)strlen(nm));
    MsValue v = msValueInt(i);
    EXPECT(ctx, msShapeFieldSet(&vm, inst, k, &v));
  }
  MsValue got;
  MsObjString* k2 = msInternBytes(&vm, "g4", 2);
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

// 编译 + 执行 + 保留 VM 供计数断言（stats 字段 MS_VM_STATS 门控）
static VmRun runSrcKeep(const char* src) {
  VmRun r;
  r.ok = false;
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "t.ms", &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod == NULL) {
    astArenaDestroy(&arena);
    return r;
  }
  Binder b;
  binderInit(&b, &arena, "t.ms", &diags);
  binderBind(&b, mod);
  binderDestroy(&b);
  if (!compilerCompile(mod, &r.c, "t.ms", &diags)) {
    astArenaDestroy(&arena);
    return r;
  }
  r.ok = true;
  msVmInit(&r.vm);
  FILE* f = tmpfile();
  r.vm.out = f;
  msVmRun(&r.vm, &r.c);
  astArenaDestroy(&arena);
  return r;
}

static void vmRunFree(VmRun* r) {
  char* o = slurpTmp(r->vm.out);
  free(o);
  msVmFree(&r->vm);
  chunkFree(&r->c);
}

TEST(statsInstrsCounted) {  // 指令计数 > 0（MS_VM_STATS 默认 ON 编译；range(50) 实测 ~360 条）
  VmRun r = runSrcKeep("var i = 0\nfor i in range(50) { i = i + 1 }\nprint(i)");
  EXPECT(ctx, r.ok);
  EXPECT(ctx, !r.vm.hasError);
#ifdef MS_VM_STATS
  EXPECT(ctx, r.vm.stats.instrs > 100);
#endif
  vmRunFree(&r);
}

int main(void) {
  TestCtx ctx = {0};
  shapeShareSameOrder(&ctx);
  shapeForkDifferentNames(&ctx);
  shapeOverflow12(&ctx);
  shapeGcStress(&ctx);
  shapeOrderForkConverge(&ctx);
  statsInstrsCounted(&ctx);
  if (ctx.failures > 0) {
    fprintf(stderr, "shape_ic: %d failure(s)\n", ctx.failures);
    return 1;
  }
  printf("shape_ic: all tests passed\n");
  return 0;
}
