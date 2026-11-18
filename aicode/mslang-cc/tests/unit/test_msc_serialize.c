// T025：.msc 序列化单测（21 §7）：header 校验、roundtrip、损坏输入、intern 重挂、模块级缓存行为
// Task 1：header 布局钉死 + 最小往返；Task 2：全载荷；Task 3：加载器集成
#include "run_module_drive.h"  // 须首入：内含 run_src_drive.h（_POSIX_C_SOURCE）与多文件驱动

#include <string.h>

#include "compiler/compiler.h"
#include "compiler/serialize.h"
#include "obj/obj_string.h"
#include "test_harness.h"
#include "vm/vm.h"

// 前端→chunk（malloc 顶层；借用 src 文本——chunk 存活期内 src 须存活；失败 NULL）
static Chunk* compileSrc(const char* src, const char* file) {
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), file, &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  Chunk* c = NULL;
  if (mod != NULL) {
    Binder b;
    binderInit(&b, &arena, file, &diags);
    binderBind(&b, mod);
    binderDestroy(&b);
    c = (Chunk*)malloc(sizeof(Chunk));
    if (c != NULL && !compilerCompile(mod, c, file, &diags)) {
      chunkFree(c);
      free(c);
      c = NULL;
    }
  }
  astArenaDestroy(&arena);
  return c;
}

// chunk → 反汇编文本（malloc；调用方 free）
static char* disasmText(const Chunk* c) {
  FILE* f = tmpfile();
  compilerDisasm(c, f);
  char* t = slurpTmp(f);
  return t != NULL ? t : (char*)calloc(1, 1);
}

TEST(mscHeaderMatchesMacroAndMagic) {  // header 布局钉死：magic + 版本 u32 LE + 指纹 u64（任务 §6 断言）
  Chunk* c = compileSrc("var a = 1\n", "t.ms");
  EXPECT(ctx, c != NULL);
  size_t len = 0;
  char* buf = msSerializeChunk(c, 0x1122334455667788ULL, &len);
  EXPECT(ctx, buf != NULL);
  EXPECT(ctx, len > 4 + 4 + 8 + 2);
  EXPECT(ctx, memcmp(buf, "MSC1", 4) == 0);
  ms_u32 ver = (ms_u8)buf[4] | (ms_u32)(ms_u8)buf[5] << 8 | (ms_u32)(ms_u8)buf[6] << 16 |
               (ms_u32)(ms_u8)buf[7] << 24;
  EXPECT_EQ(ctx, (long long)MS_COMPILER_VERSION, (long long)ver);
  ms_u64 fp = 0;
  for (int i = 0; i < 8; i++) {
    fp |= (ms_u64)(ms_u8)buf[8 + i] << (8 * i);
  }
  EXPECT_EQ(ctx, 0x1122334455667788LL, (long long)fp);
  free(buf);
  chunkFree(c);
  free(c);
}

TEST(mscRoundtripMinimal) {  // 最小 chunk 往返：反汇编逐字节相等 + 二次序列化字节级封闭
  Chunk* c = compileSrc("var a = 1\nprint(a)\n", "t.ms");
  EXPECT(ctx, c != NULL);
  size_t len = 0;
  char* buf = msSerializeChunk(c, 42, &len);
  EXPECT(ctx, buf != NULL);
  MsDeSerialized ds;
  EXPECT(ctx, msDeserializeChunk(buf, len, 42, &ds));
  char* d1 = disasmText(c);
  char* d2 = disasmText(ds.chunk);
  EXPECT_STREQ(ctx, d1, d2);
  free(d1);
  free(d2);
  size_t len2 = 0;
  char* buf2 = msSerializeChunk(ds.chunk, 42, &len2);
  EXPECT(ctx, buf2 != NULL);
  EXPECT_EQ(ctx, (long long)len, (long long)len2);
  EXPECT(ctx, len2 == 0 || memcmp(buf, buf2, len2) == 0);
  free(buf2);
  chunkFree(ds.chunk);
  free(ds.chunk);
  free(ds.textPool);
  free(buf);
  chunkFree(c);
  free(c);
}

// 覆盖面源（三层闭包/bigint/插值/多行 RLE/默认参/rest/类）
static const char* kMeatySrc =
    "var big = 123456789012345678901234567890n\n"
    "var s = \"a\\nb\\tq\"\n"
    "var r = `raw\\n`\n"
    "var t = \"x${big}y${1 + 2}z\"\n"
    "func outer(a, b = 2, *rest) {\n"
    "  var x = a + b\n"
    "  func middle() {\n"
    "    func inner() { return x + a }\n"  // 双 upvalue 链：middle 捕 x，inner 经 middle 捕 x 与 a
    "    return inner\n"
    "  }\n"
    "  return middle\n"
    "}\n"
    "class Point { var x = 0\n  func get() { return x }\n"
    "  static func make(v) { var p = Point()\n  p.x = v\n  return p }\n"
    "}\n"
    "for i := 0; i < 3; i++ {\n"
    "  print(outer(i)()())\n"
    "  print(Point.make(i).get())\n"
    "}\n"
    "var f = 1.5\nvar rn = 'r'\nvar nilv = nil\nvar bv = true\n";

// 递归结构等价断言（code/consts/lines/upvalue/params/flags/槽）
static bool chunkTreeEqual(const Chunk* a, const Chunk* b) {
  if (a->codeLen != b->codeLen ||
      (a->codeLen > 0 && memcmp(a->code, b->code, (size_t)a->codeLen) != 0)) {
    return false;
  }
  if (a->constsLen != b->constsLen || a->linesLen != b->linesLen || a->nUpvalues != b->nUpvalues ||
      a->nIcSlots != b->nIcSlots || a->localCount != b->localCount ||
      a->paramCount != b->paramCount || a->defaultParamCount != b->defaultParamCount ||
      a->hasRest != b->hasRest || a->flags != b->flags || a->nameLen != b->nameLen ||
      a->fileLen != b->fileLen) {
    return false;
  }
  if ((a->name == NULL) != (b->name == NULL)) {
    return false;
  }
  if (a->name != NULL && memcmp(a->name, b->name, (size_t)a->nameLen) != 0) {
    return false;
  }
  if ((a->file == NULL) != (b->file == NULL)) {
    return false;
  }
  if (a->file != NULL && memcmp(a->file, b->file, (size_t)a->fileLen) != 0) {
    return false;
  }
  for (int32_t i = 0; i < a->linesLen; i++) {
    if (a->lines[i].offset != b->lines[i].offset || a->lines[i].line != b->lines[i].line) {
      return false;
    }
  }
  for (int32_t i = 0; i < a->nUpvalues; i++) {
    if (a->upvalDescs[i].isLocal != b->upvalDescs[i].isLocal ||
        a->upvalDescs[i].index != b->upvalDescs[i].index) {
      return false;
    }
  }
  for (int32_t i = 0; i < a->paramCount; i++) {
    if (a->params[i].len != b->params[i].len ||
        memcmp(a->params[i].name, b->params[i].name, (size_t)a->params[i].len) != 0) {
      return false;
    }
  }
  for (int32_t i = 0; i < a->constsLen; i++) {
    const ConstEntry* x = &a->consts[i];
    const ConstEntry* y = &b->consts[i];
    if (x->kind != y->kind) {
      return false;
    }
    switch (x->kind) {
      case CONST_NIL:
        break;
      case CONST_BOOL:
        if (x->as.b != y->as.b) {
          return false;
        }
        break;
      case CONST_INT:
        if (x->as.i != y->as.i) {
          return false;
        }
        break;
      case CONST_FLOAT: {
        ms_u64 xb = 0, yb = 0;
        memcpy(&xb, &x->as.f, 8);
        memcpy(&yb, &y->as.f, 8);
        if (xb != yb) {  // 位模式（NaN 保真）
          return false;
        }
        break;
      }
      case CONST_RUNE:
        if (x->as.cp != y->as.cp) {
          return false;
        }
        break;
      case CONST_BIGINT:
      case CONST_STRING:
      case CONST_RAWSTRING:
        if (x->as.text.len != y->as.text.len ||
            memcmp(x->as.text.start, y->as.text.start, (size_t)x->as.text.len) != 0) {
          return false;
        }
        break;
      case CONST_INTERP: {
        if (x->as.interp.count != y->as.interp.count) {
          return false;
        }
        for (int32_t s = 0; s < x->as.interp.count; s++) {
          const InterpSeg* xs = &x->as.interp.segs[s];
          const InterpSeg* ys = &y->as.interp.segs[s];
          if (xs->isExpr != ys->isExpr || xs->len != ys->len ||
              memcmp(xs->start, ys->start, (size_t)xs->len) != 0) {
            return false;
          }
        }
        break;
      }
      case CONST_PROTO:
        if (!chunkTreeEqual(x->as.proto, y->as.proto)) {
          return false;
        }
        break;
    }
  }
  return true;
}

TEST(mscRoundtripMeaty) {  // 全类型往返：反汇编相等 + 结构逐字段相等 + 字节级封闭
  Chunk* c = compileSrc(kMeatySrc, "t.ms");
  EXPECT(ctx, c != NULL);
  size_t len = 0;
  char* buf = msSerializeChunk(c, 7, &len);
  EXPECT(ctx, buf != NULL);
  MsDeSerialized ds;
  EXPECT(ctx, msDeserializeChunk(buf, len, 7, &ds));
  EXPECT(ctx, chunkTreeEqual(c, ds.chunk));
  char* d1 = disasmText(c);
  char* d2 = disasmText(ds.chunk);
  EXPECT_STREQ(ctx, d1, d2);
  free(d1);
  free(d2);
  size_t len2 = 0;
  char* buf2 = msSerializeChunk(ds.chunk, 7, &len2);
  EXPECT(ctx, buf2 != NULL && len == len2 && memcmp(buf, buf2, len2) == 0);
  free(buf2);
  chunkFree(ds.chunk);
  free(ds.chunk);
  free(ds.textPool);
  free(buf);
  chunkFree(c);
  free(c);
}

TEST(mscBigintPrecisionKept) {  // 30 位 bigint：文本逐字节保真（精度保持）
  Chunk* c = compileSrc("var b = 123456789012345678901234567890n\n", "t.ms");
  EXPECT(ctx, c != NULL);
  size_t len = 0;
  char* buf = msSerializeChunk(c, 1, &len);
  MsDeSerialized ds;
  EXPECT(ctx, msDeserializeChunk(buf, len, 1, &ds));
  bool found = false;
  for (int32_t i = 0; i < ds.chunk->constsLen && !found; i++) {
    const ConstEntry* k = &ds.chunk->consts[i];
    if (k->kind == CONST_BIGINT) {
      found = k->as.text.len == 30 &&
              memcmp(k->as.text.start, "123456789012345678901234567890", 30) == 0;
    }
  }
  EXPECT(ctx, found);
  chunkFree(ds.chunk);
  free(ds.chunk);
  free(ds.textPool);
  free(buf);
  chunkFree(c);
  free(c);
}

TEST(mscRleLinesRoundtrip) {  // 多行 chunk 行号表 RLE 往返一致
  Chunk* c = compileSrc("var a = 1\nvar b = 2\nvar d = 3\nprint(a + b + d)\n", "t.ms");
  EXPECT(ctx, c != NULL);
  size_t len = 0;
  char* buf = msSerializeChunk(c, 1, &len);
  MsDeSerialized ds;
  EXPECT(ctx, msDeserializeChunk(buf, len, 1, &ds));
  EXPECT(ctx, c->linesLen > 2);
  EXPECT(ctx, chunkTreeEqual(c, ds.chunk));
  chunkFree(ds.chunk);
  free(ds.chunk);
  free(ds.textPool);
  free(buf);
  chunkFree(c);
  free(c);
}

TEST(mscCorruptInputsRejected) {  // 截断/坏 magic/坏版本/坏指纹/尾部垃圾 → 一律 false
  Chunk* c = compileSrc("var a = 1\n", "t.ms");
  size_t len = 0;
  char* buf = msSerializeChunk(c, 100, &len);
  EXPECT(ctx, buf != NULL);
  MsDeSerialized ds;
  EXPECT(ctx, !msDeserializeChunk(buf, len / 2, 100, &ds));  // 截断
  buf[0] = 'X';
  EXPECT(ctx, !msDeserializeChunk(buf, len, 100, &ds));  // 坏 magic
  buf[0] = 'M';
  buf[4] ^= 1;  // 版本低位翻转：1→0 ≠ MS_COMPILER_VERSION(1)
  EXPECT(ctx, !msDeserializeChunk(buf, len, 100, &ds));
  free(buf);
  buf = msSerializeChunk(c, 100, &len);
  EXPECT(ctx, !msDeserializeChunk(buf, len, 101, &ds));  // 指纹不符
  char* grown = (char*)malloc(len + 1);
  memcpy(grown, buf, len);
  grown[len] = 0;
  EXPECT(ctx, !msDeserializeChunk(grown, len + 1, 100, &ds));  // 尾部垃圾
  free(grown);
  free(buf);
  chunkFree(c);
  free(c);
}

TEST(mscInternRemountAfterLoad) {  // 21 §7：命中后字符串常量重新 intern——与 intern 表指针相等
  Chunk* c = compileSrc("var s = \"hello\"\n", "t.ms");
  size_t len = 0;
  char* buf = msSerializeChunk(c, 1, &len);
  MsDeSerialized ds;
  EXPECT(ctx, msDeserializeChunk(buf, len, 1, &ds));
  MsVM vm;
  msVmInit(&vm);
  bool found = false;
  for (int32_t i = 0; i < ds.chunk->constsLen && !found; i++) {
    ConstEntry* k = &ds.chunk->consts[i];
    if (k->kind == CONST_STRING && k->as.text.len == 5 &&
        memcmp(k->as.text.start, "hello", 5) == 0) {
      found = true;
      bool ok = false;
      MsValue v = msValueFromConst(&vm, k, &ok);
      EXPECT(ctx, ok && msIsString(&v));
      EXPECT(ctx, (MsObjString*)v.as.obj == msInternBytes(&vm, "hello", 5));  // intern 表指针相等
      EXPECT(ctx, k->strObj == &((MsObjString*)v.as.obj)->head);              // 常量缓存重挂
    }
  }
  EXPECT(ctx, found);
  msVmFree(&vm);
  chunkFree(ds.chunk);
  free(ds.chunk);
  free(ds.textPool);
  free(buf);
  chunkFree(c);
  free(c);
}

// ---- 模块级缓存行为（Task 3：加载器接线后过） ----
// run_module_drive.h 的 Win32 分支已含 windows.h；POSIX 分支补 dirent

#if !defined(_WIN32)
#include <dirent.h>
#endif

// 目录内是否存在 .msc（文件名哈希规则归加载器，测试只看存在性）
static bool anyMscIn(const char* dir) {
#if defined(_WIN32)
  char pat[MS_TEST_DIR_MAX];
  snprintf(pat, sizeof(pat), "%s\\*", dir);
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool found = false;
  do {
    size_t n = strlen(fd.cFileName);
    if (n > 4 && strcmp(fd.cFileName + n - 4, ".msc") == 0) {
      found = true;
    }
  } while (!found && FindNextFileA(h, &fd));
  FindClose(h);
  return found;
#else
  DIR* d = opendir(dir);
  if (d == NULL) {
    return false;
  }
  struct dirent* e;
  bool found = false;
  while ((e = readdir(d)) != NULL) {
    size_t n = strlen(e->d_name);
    if (n > 4 && strcmp(e->d_name + n - 4, ".msc") == 0) {
      found = true;
    }
  }
  closedir(d);
  return found;
#endif
}

// 改写目录内全部 .msc 首字节（'M' → 'X'）：制造坏 magic
static void corruptFirstByteOfMsc(const char* dir) {
#if defined(_WIN32)
  char pat[MS_TEST_DIR_MAX];
  snprintf(pat, sizeof(pat), "%s\\*", dir);
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return;
  }
  do {
    size_t n = strlen(fd.cFileName);
    if (n > 4 && strcmp(fd.cFileName + n - 4, ".msc") == 0) {
      char path[MS_TEST_DIR_MAX];
      snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
      FILE* f = fopen(path, "r+b");
      if (f != NULL) {
        fputc('X', f);
        fclose(f);
      }
    }
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(dir);
  if (d == NULL) {
    return;
  }
  struct dirent* e;
  while ((e = readdir(d)) != NULL) {
    size_t n = strlen(e->d_name);
    if (n > 4 && strcmp(e->d_name + n - 4, ".msc") == 0) {
      char path[MS_TEST_DIR_MAX];
      snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
      FILE* f = fopen(path, "r+b");
      if (f != NULL) {
        fputc('X', f);
        fclose(f);
      }
    }
  }
  closedir(d);
#endif
}

TEST(mscModuleCacheStoreLoadAndCorrupt) {  // 写入→命中执行→损坏→拒绝静默重编译（行为不变）
  char dir[MS_TEST_DIR_MAX], cacheDir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  snprintf(cacheDir, sizeof(cacheDir), "%s/c", dir);
  EXPECT(ctx, testWriteFile(dir, "m.ms", "func f() { return \"v1\" }\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"m\" as m\nprint(m.f())\n"));
  EXPECT(ctx, testSetEnv("MS_CACHE_DIR", cacheDir));
  RunResult r1 = runMainFile(dir, "main.ms");
  EXPECT(ctx, r1.compileOk && !r1.hasError);
  EXPECT_STREQ(ctx, "v1\n", r1.out);
  free(r1.out);
  EXPECT(ctx, anyMscIn(cacheDir));  // 编译成功后写缓存
  RunResult r2 = runMainFile(dir, "main.ms");  // 二跑：命中路径（新 VM/新注册表）
  EXPECT(ctx, r2.compileOk && !r2.hasError);
  EXPECT_STREQ(ctx, "v1\n", r2.out);
  free(r2.out);
  corruptFirstByteOfMsc(cacheDir);  // 坏 magic：解码拒绝 → 静默重编译
  RunResult r3 = runMainFile(dir, "main.ms");
  EXPECT(ctx, r3.compileOk && !r3.hasError);
  EXPECT_STREQ(ctx, "v1\n", r3.out);
  free(r3.out);
  EXPECT(ctx, testUnsetEnv("MS_CACHE_DIR"));
  testRmtree(dir);
}

TEST(mscStaleSourceRecompiles) {  // 改源内容：指纹不符 → 静默重编译，输出新结果（DoD）
  char dir[MS_TEST_DIR_MAX], cacheDir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  snprintf(cacheDir, sizeof(cacheDir), "%s/c", dir);
  EXPECT(ctx, testWriteFile(dir, "m.ms", "func f() { return 1 }\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"m\" as m\nprint(m.f())\n"));
  EXPECT(ctx, testSetEnv("MS_CACHE_DIR", cacheDir));
  RunResult r1 = runMainFile(dir, "main.ms");
  EXPECT_STREQ(ctx, "1\n", r1.out);
  free(r1.out);
  EXPECT(ctx, testWriteFile(dir, "m.ms", "func f() { return 2 }\n"));  // 内容变更
  RunResult r2 = runMainFile(dir, "main.ms");
  EXPECT(ctx, r2.compileOk && !r2.hasError);
  EXPECT_STREQ(ctx, "2\n", r2.out);  // 新结果 + 无诊断噪音
  free(r2.out);
  EXPECT(ctx, testUnsetEnv("MS_CACHE_DIR"));
  testRmtree(dir);
}

TEST(mscReadonlyCacheDirDegrades) {  // 缓存目录不可写（指向普通文件）：静默降级，程序照常
  char dir[MS_TEST_DIR_MAX], blocker[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  snprintf(blocker, sizeof(blocker), "%s%snotadir", dir, MS_TEST_DIR_SEP);
  EXPECT(ctx, testWriteFile(dir, "notadir", "x"));  // 普通文件占位
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var tag = 1\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"m\" as m\nprint(m.tag)\n"));
  EXPECT(ctx, testSetEnv("MS_CACHE_DIR", blocker));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "1\n", r.out);
  free(r.out);
  EXPECT(ctx, testUnsetEnv("MS_CACHE_DIR"));
  testRmtree(dir);
}

TEST(mscCacheOffEnvDisables) {  // MS_CACHE_OFF：全关（跑器默认态），不落盘
  char dir[MS_TEST_DIR_MAX], cacheDir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  snprintf(cacheDir, sizeof(cacheDir), "%s/c", dir);
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var tag = 1\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"m\" as m\nprint(m.tag)\n"));
  EXPECT(ctx, testSetEnv("MS_CACHE_DIR", cacheDir));
  EXPECT(ctx, testSetEnv("MS_CACHE_OFF", "1"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "1\n", r.out);
  free(r.out);
  EXPECT(ctx, !anyMscIn(cacheDir));
  EXPECT(ctx, testUnsetEnv("MS_CACHE_OFF"));
  EXPECT(ctx, testUnsetEnv("MS_CACHE_DIR"));
  testRmtree(dir);
}



int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      mscHeaderMatchesMacroAndMagic,
      mscRoundtripMinimal,
      mscRoundtripMeaty,
      mscBigintPrecisionKept,
      mscRleLinesRoundtrip,
      mscCorruptInputsRejected,
      mscInternRemountAfterLoad,
      mscModuleCacheStoreLoadAndCorrupt,
      mscStaleSourceRecompiles,
      mscReadonlyCacheDirDegrades,
      mscCacheOffEnvDisables,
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
