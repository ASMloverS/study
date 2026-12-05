// 执行驱动公共面（T023 自 test_class.c 原样抽出，后续用例共用）：scan → parse → bind → compile → run
// 须作为 .c 的首个 include：_POSIX_C_SOURCE 须先于任何 libc 头落定（setenv，严格 c11 下需显式暴露）
#ifndef INCLUDE_MS_TESTS_UNIT_RUN_SRC_DRIVE_H_
#define INCLUDE_MS_TESTS_UNIT_RUN_SRC_DRIVE_H_

#if !defined(_MSC_VER)
#define _POSIX_C_SOURCE 200809L  // setenv/unsetenv（MS_GC_HEAP_MAX 注入；严格 c11 下需显式暴露）
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "binder/binder.h"
#include "common/common.h"
#include "compiler/chunk.h"
#include "compiler/compiler.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "vm/vm.h"

typedef struct RunResult {
  char* out;  // stdout 捕获（malloc）
  bool compileOk;
  bool hasError;
  char err[240];
  int32_t errLine;
} RunResult;

// 共享头内 static 助手一律 static inline：跨编译单元部分未用时 -Wunused-function（clang/GCC
// -Werror）不告警——MSVC 无此告警，本地 clang ASan 门禁先行暴露（T026 Task 9）
static inline char* slurpTmp(FILE* f) {
  fflush(f);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* buf = malloc((size_t)len + 1);
  size_t got = fread(buf, 1, (size_t)len, f);
  buf[got] = '\0';
  fclose(f);
  return buf;
}

static inline RunResult runSrcCommon(const char* src, const char* heapCap, int32_t* stackCapOut) {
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
      if (stackCapOut != NULL) {
        *stackCapOut = vm.stackCap;  // T028：证明确已增长（runSrc 系包装均传 NULL）
      }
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

static inline RunResult runSrc(const char* src) { return runSrcCommon(src, NULL, NULL); }

// 分配压力触发多轮 GC：MS_GC_HEAP_MAX 于 msVmInit 前置入环境，init 后即还原（不泄入后续用例）
static inline RunResult runSrcHeapCap(const char* src, const char* cap) { return runSrcCommon(src, cap, NULL); }

// T028：额外回传 run 后值栈容量（槽数）
static inline RunResult runSrcStackCap(const char* src, int32_t* stackCapOut) {
  return runSrcCommon(src, NULL, stackCapOut);
}

// T026 语义迁移：微阈（1B/1KB）→ full 后仍超即 OOM（新 guard 语义）。等价压测 = 大阈（131072，
// 活集约 17KB 主要为 perm 异常树）+ 死串搅动跨阈多次 full + 最小 young（4KB：分配窗口高频触发
// minor）——回收与构建交错的压测语义保持
static inline RunResult runSrcGcStress(const char* src) {
#if defined(_MSC_VER)
  _putenv("MS_GC_YOUNG_KB=4");
#else
  setenv("MS_GC_YOUNG_KB", "4", 1);
#endif
  char* buf = malloc(strlen(src) + 64);
  MS_ASSERT(buf != NULL);
  snprintf(buf, strlen(src) + 64, "var sink = \"\"\nfor i in range(8000) { sink = str(i) }\n%s", src);
  RunResult r = runSrcCommon(buf, "131072", NULL);
  free(buf);
#if defined(_MSC_VER)
  _putenv("MS_GC_YOUNG_KB=");
#else
  unsetenv("MS_GC_YOUNG_KB");
#endif
  return r;
}

#endif  // INCLUDE_MS_TESTS_UNIT_RUN_SRC_DRIVE_H_
