// 跑器纯逻辑自测（T002 §5.1）：以 MS_TEST_RUNNER_NO_MAIN 屏蔽驱动段后包含被测源码
#define MS_TEST_RUNNER_NO_MAIN
#include "../../tools/test_runner.c"

#include "test_harness.h"

#define SELFTEST_TMP "test_runner_selftest.tmp"

TEST(normalizeLfStripsCr) {
  char crlf[] = "a\r\nb\r\n";
  normalizeLf(crlf);
  EXPECT_STREQ(ctx, "a\nb\n", crlf);
  char lone[] = "a\rb";
  normalizeLf(lone);
  EXPECT_STREQ(ctx, "a\rb", lone);
}

TEST(firstDiffLineFinds) {
  EXPECT_EQ(ctx, 0, firstDiffLine("a\nb", "a\nb"));
  EXPECT_EQ(ctx, 2, firstDiffLine("a\nb\nc", "a\nx\nc"));
  EXPECT_EQ(ctx, 1, firstDiffLine("", "x"));
  EXPECT_EQ(ctx, 3, firstDiffLine("a\nb\n", "a\nb"));
  EXPECT_EQ(ctx, 2, firstDiffLine("a\nb", "a\nbb"));
}

TEST(printDiffMarksFirstLine) {
  FILE* file = tmpfile();
  EXPECT(ctx, file != NULL);
  if (file == NULL) {
    return;
  }
  printDiff(file, "alpha\nbeta\ngamma", "alpha\nBETA\ngamma");
  rewind(file);
  char log[512];
  size_t got = fread(log, 1, sizeof(log) - 1, file);
  log[got] = '\0';
  fclose(file);
  EXPECT(ctx, strstr(log, "line 2") != NULL);
  EXPECT(ctx, strstr(log, "beta") != NULL);
  EXPECT(ctx, strstr(log, "BETA") != NULL);
  // 精确字节比对：两空格缩进 + 行号行 + expected/actual 各一行（label "actual  " 自带补位空格）
  const char* want = "  first difference at line 2:\n  expected: beta\n  actual  : BETA\n";
  EXPECT(ctx, got == strlen(want) && memcmp(log, want, strlen(want)) == 0);
}

TEST(lineAtEmptyTextHasNoLines) {
  EXPECT(ctx, lineAt("", 1) == NULL);
  FILE* file = tmpfile();
  EXPECT(ctx, file != NULL);
  if (file == NULL) {
    return;
  }
  printDiff(file, "expected line 1\n", "");
  rewind(file);
  char log[512];
  size_t got = fread(log, 1, sizeof(log) - 1, file);
  log[got] = '\0';
  fclose(file);
  EXPECT(ctx, strstr(log, "first difference at line 1") != NULL);
  EXPECT(ctx, strstr(log, "(no such line)") != NULL);
}

TEST(slurpReadsBinaryExact) {
  FILE* file = fopen(SELFTEST_TMP, "wb");
  EXPECT(ctx, file != NULL);
  if (file == NULL) {
    return;
  }
  EXPECT(ctx, fwrite("x\r\ny\0z", 1, 7, file) == 7);
  fclose(file);
  size_t len = 0;
  char* text = slurpFile(SELFTEST_TMP, &len);
  remove(SELFTEST_TMP);
  EXPECT(ctx, text != NULL);
  if (text == NULL) {
    return;
  }
  EXPECT(ctx, len == 7 && memcmp(text, "x\r\ny\0z", 7) == 0);
  free(text);
  EXPECT(ctx, slurpFile("definitely_missing_file.abc", &len) == NULL);
}

TEST(slurpGrowsBeyondInitialCap) {
  char big[10000];
  for (size_t i = 0; i < sizeof(big); i++) {
    big[i] = (char)('0' + i % 10);
  }
  FILE* file = fopen(SELFTEST_TMP, "wb");
  EXPECT(ctx, file != NULL);
  if (file == NULL) {
    return;
  }
  EXPECT(ctx, fwrite(big, 1, sizeof(big), file) == sizeof(big));
  fclose(file);
  size_t len = 0;
  char* text = slurpFile(SELFTEST_TMP, &len);
  remove(SELFTEST_TMP);
  EXPECT(ctx, text != NULL);
  if (text == NULL) {
    return;
  }
  EXPECT_EQ(ctx, 10000, len);
  EXPECT_EQ(ctx, '0', text[0]);
  EXPECT_EQ(ctx, '9', text[4999]);
  EXPECT_EQ(ctx, '9', text[9999]);
  free(text);
}

TEST(readOptionalIntParses) {
  FILE* file = fopen(SELFTEST_TMP, "wb");
  EXPECT(ctx, file != NULL);
  if (file == NULL) {
    return;
  }
  fprintf(file, "42\n");
  fclose(file);
  int value = 0;
  EXPECT(ctx, readOptionalInt(SELFTEST_TMP, &value));
  EXPECT_EQ(ctx, 42, value);
  // MSVC 适配：赋值形 fopen 触发 C4996，改声明即初始化形（同上两处）保持告警干净
  FILE* again = fopen(SELFTEST_TMP, "wb");
  EXPECT(ctx, again != NULL);
  if (again == NULL) {
    return;
  }
  fprintf(again, "bad");
  fclose(again);
  EXPECT(ctx, !readOptionalInt(SELFTEST_TMP, &value));
  EXPECT_EQ(ctx, 42, value);
  remove(SELFTEST_TMP);
  EXPECT(ctx, !readOptionalInt(SELFTEST_TMP, &value));
}

TEST(splitArgsSplitsWhitespace) {
  char text[] = " --dump-tokens \t foo\r\n";
  const char* args[RUNNER_MAX_EXTRA_ARGS];
  EXPECT_EQ(ctx, 2, splitArgs(text, args, RUNNER_MAX_EXTRA_ARGS));
  EXPECT_STREQ(ctx, "--dump-tokens", args[0]);
  EXPECT_STREQ(ctx, "foo", args[1]);
}

TEST(splitArgsEmptyYieldsNone) {
  char text[] = " \r\n\t ";
  const char* args[RUNNER_MAX_EXTRA_ARGS];
  EXPECT_EQ(ctx, 0, splitArgs(text, args, RUNNER_MAX_EXTRA_ARGS));
}

TEST(splitEnvLinesParses) {  // T027 .env 侧文件：KEY=VALUE 逐行切分；# 注释/空行跳过；无 '=' 行忽略
  char text[] = "MS_GC_X=1\n# comment\n\nMS_GC_Y=a b\nBADLINE\n";
  const char* names[16];
  const char* values[16];
  int count = splitEnvLines(text, names, values, 16);
  EXPECT_EQ(ctx, 2, (long long)count);
  EXPECT(ctx, strcmp(names[0], "MS_GC_X") == 0 && strcmp(values[0], "1") == 0);
  EXPECT(ctx, strcmp(names[1], "MS_GC_Y") == 0 && strcmp(values[1], "a b") == 0);
  // 行尾空白须剥除：对齐 run_tests.py 的 line.strip()（否则 "1 " 与 "1" 分叉）
  char padded[] = "MS_GC_Z=2 \t\r\n";
  count = splitEnvLines(padded, names, values, 16);
  EXPECT_EQ(ctx, 1, (long long)count);
  EXPECT(ctx, strcmp(names[0], "MS_GC_Z") == 0 && strcmp(values[0], "2") == 0);
}

TEST(splitEnvLinesBoundaries) {  // T027 复审：.env 切分边界——空键/纯空白键忽略、无尾换行、键数封顶、超长键跳过
  const char* names[RUNNER_MAX_ENV + 1];
  const char* values[RUNNER_MAX_ENV + 1];
  char text[] = "=v\n \t= w\nMS_A=1\nMS_B=2";  // 行首 '=' 与纯空白键忽略；末行无换行照常解析
  int count = splitEnvLines(text, names, values, RUNNER_MAX_ENV);
  EXPECT_EQ(ctx, 2, (long long)count);
  EXPECT(ctx, strcmp(names[0], "MS_A") == 0 && strcmp(values[0], "1") == 0);
  EXPECT(ctx, strcmp(names[1], "MS_B") == 0 && strcmp(values[1], "2") == 0);
  // 键数封顶：第 RUNNER_MAX_ENV + 1 个键不写入（哨兵保持 NULL）
  char many[] = "K0=0\nK1=1\nK2=2\nK3=3\nK4=4\nK5=5\nK6=6\nK7=7\nK8=8\nK9=9\n"
                "K10=10\nK11=11\nK12=12\nK13=13\nK14=14\nK15=15\nK16=16\n";
  names[RUNNER_MAX_ENV] = NULL;
  values[RUNNER_MAX_ENV] = NULL;
  count = splitEnvLines(many, names, values, RUNNER_MAX_ENV);
  EXPECT_EQ(ctx, RUNNER_MAX_ENV, (long long)count);
  EXPECT(ctx, strcmp(names[RUNNER_MAX_ENV - 1], "K15") == 0);
  EXPECT(ctx, names[RUNNER_MAX_ENV] == NULL && values[RUNNER_MAX_ENV] == NULL);
  // 超长键跳过（EnvSlot.name 截断存名会让 envRestore 还原到截断名）；容量 - 1 恰为上限内
  char oversized[64] = {0};
  memset(oversized, 'K', RUNNER_ENV_NAME_MAX);
  memcpy(oversized + RUNNER_ENV_NAME_MAX, "=7\nMS_A=1", 10);
  count = splitEnvLines(oversized, names, values, RUNNER_MAX_ENV);
  EXPECT_EQ(ctx, 1, (long long)count);
  EXPECT(ctx, strcmp(names[0], "MS_A") == 0 && strcmp(values[0], "1") == 0);
  memset(oversized, 'K', RUNNER_ENV_NAME_MAX - 1);
  memcpy(oversized + RUNNER_ENV_NAME_MAX - 1, "=7\n", 4);
  count = splitEnvLines(oversized, names, values, RUNNER_MAX_ENV);
  EXPECT_EQ(ctx, 1, (long long)count);
  EXPECT_EQ(ctx, RUNNER_ENV_NAME_MAX - 1, (long long)strlen(names[0]));
  EXPECT(ctx, strcmp(values[0], "7") == 0);
}

int main(void) {
  TestCtx ctx = {0};
  normalizeLfStripsCr(&ctx);
  firstDiffLineFinds(&ctx);
  printDiffMarksFirstLine(&ctx);
  lineAtEmptyTextHasNoLines(&ctx);
  slurpReadsBinaryExact(&ctx);
  slurpGrowsBeyondInitialCap(&ctx);
  readOptionalIntParses(&ctx);
  splitArgsSplitsWhitespace(&ctx);
  splitArgsEmptyYieldsNone(&ctx);
  splitEnvLinesParses(&ctx);
  splitEnvLinesBoundaries(&ctx);
  if (ctx.failures == 0) {
    printf("all tests passed\n");
    return 0;
  }
  fprintf(stderr, "%d check(s) failed\n", ctx.failures);
  return 1;
}
