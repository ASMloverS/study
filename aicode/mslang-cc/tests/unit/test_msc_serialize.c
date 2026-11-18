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

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      mscHeaderMatchesMacroAndMagic,
      mscRoundtripMinimal,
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
