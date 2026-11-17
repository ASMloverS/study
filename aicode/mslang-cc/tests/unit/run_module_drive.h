// 多文件模块用例驱动（T024）：临时目录内真实 .ms 文件 → 入口 main 执行（相对 import 锚点 = 文件目录）
// 复用 run_src_drive.h 的 RunResult/管线形态；chunk->file = 入口真实路径（第 1/2 级解析锚点）
// 须作为 .c 的首个 include（本头包含 run_src_drive.h，其 _POSIX_C_SOURCE 契约顺延）
#ifndef INCLUDE_MS_TESTS_UNIT_RUN_MODULE_DRIVE_H_
#define INCLUDE_MS_TESTS_UNIT_RUN_MODULE_DRIVE_H_

#include "run_src_drive.h"

#include "module/module.h"

#define MS_TEST_DIR_SEP "/"
#define MS_TEST_DIR_MAX MS_MODULE_MAX_PATH

// ---- 临时目录助手（Win32 / POSIX 双实现；测试专用，失败即返回 false 由用例断言） ----

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

static bool testRmtreeRecur(const char* dir);

static bool testMkTempDir(char* out, size_t cap) {
  char base[MS_TEST_DIR_MAX];
  if (GetTempPathA((DWORD)sizeof(base), base) == 0) {
    return false;
  }
  for (int attempt = 0; attempt < 64; attempt++) {
    char name[32];
    snprintf(name, sizeof(name), "msmod_%lx_%d", (unsigned long)GetCurrentProcessId(), attempt);
    snprintf(out, cap, "%s%s", base, name);
    if (CreateDirectoryA(out, NULL)) {
      return true;  // ERROR_ALREADY_EXISTS → 换号重试
    }
  }
  return false;
}

static bool testRmtree(const char* dir) {
  return testRmtreeRecur(dir);
}
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

static bool testRmtreeRecur(const char* dir);

static bool testMkTempDir(char* out, size_t cap) {
  snprintf(out, cap, "/tmp/msmod_%lx_XXXXXX", (unsigned long)getpid());
  return mkdtemp(out) != NULL;
}

static bool testRmtree(const char* dir) {
  return testRmtreeRecur(dir);
}
#endif

// 递归删除目录树（双平台共用骨架；目录项逐名拼接）
static bool testRmtreeRecur(const char* dir) {
#if defined(_WIN32)
  char pat[MS_TEST_DIR_MAX];
  snprintf(pat, sizeof(pat), "%s\\*", dir);
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool ok = true;
  do {
    if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) {
      continue;
    }
    char sub[MS_TEST_DIR_MAX];
    snprintf(sub, sizeof(sub), "%s\\%s", dir, fd.cFileName);
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      ok = testRmtreeRecur(sub) && ok;
    } else {
      ok = DeleteFileA(sub) && ok;
    }
  } while (FindNextFileA(h, &fd));
  FindClose(h);
  return RemoveDirectoryA(dir) && ok;
#else
  DIR* d = opendir(dir);
  if (d == NULL) {
    return false;
  }
  bool ok = true;
  struct dirent* e;
  while ((e = readdir(d)) != NULL) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
      continue;
    }
    char sub[MS_TEST_DIR_MAX];
    snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
    struct stat st;
    if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
      ok = testRmtreeRecur(sub) && ok;
    } else {
      ok = unlink(sub) == 0 && ok;
    }
  }
  closedir(d);
  return rmdir(dir) == 0 && ok;
#endif
}

// 递归建目录（已存在视为成功；Win32 无 mkdir -p，逐段创建）
static bool testMkDirPath(const char* path) {
#if defined(_WIN32)
  char cur[MS_TEST_DIR_MAX];
  snprintf(cur, sizeof(cur), "%s", path);
  for (char* p = cur + (cur[0] != '\0' ? 1 : 0); *p != '\0'; p++) {  // 跳过盘符根（"C:\"）
    if (*p == '/' || *p == '\\') {
      char save = *p;
      *p = '\0';
      if (!CreateDirectoryA(cur, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
      }
      *p = save;
    }
  }
  return CreateDirectoryA(cur, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
  char cur[MS_TEST_DIR_MAX];
  snprintf(cur, sizeof(cur), "%s", path);
  for (char* p = cur + 1; *p != '\0'; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(cur, 0755) != 0 && errno != EEXIST) {
        return false;
      }
      *p = '/';
    }
  }
  return mkdir(cur, 0755) == 0 || errno == EEXIST;
#endif
}

// 写文本文件（自动建父目录；内容须 NUL 内不含——按 strlen 落盘）
static bool testWriteFile(const char* dir, const char* name, const char* text) {
  char path[MS_TEST_DIR_MAX];
  snprintf(path, sizeof(path), "%s%s%s", dir, MS_TEST_DIR_SEP, name);
  char* slash = strrchr(path, '/');
  char* bslash = strrchr(path, '\\');
  char* sep = bslash > slash ? bslash : slash;
  if (sep != NULL) {  // 建父目录（name 可含子路径 "net/addr.ms"）
    char save = *sep;
    *sep = '\0';
    bool ok = testMkDirPath(path);
    *sep = save;
    if (!ok) {
      return false;
    }
  }
  FILE* f = fopen(path, "wb");
  if (f == NULL) {
    return false;
  }
  size_t n = strlen(text);
  bool ok = fwrite(text, 1, n, f) == n;
  fclose(f);
  return ok;
}

// env 助手（MS_PATH 注入；用后还原）
static bool testSetEnv(const char* name, const char* value) {
#if defined(_WIN32)
  return _putenv_s(name, value) == 0;
#else
  return setenv(name, value, 1) == 0;
#endif
}

static bool testUnsetEnv(const char* name) {
#if defined(_WIN32)
  return _putenv_s(name, "") == 0;
#else
  return unsetenv(name) == 0;
#endif
}

// 读取整个文件（"rb"；NUL 终止）——ms.c slurpFile 同形态
static char* testSlurpFile(const char* path, size_t* outLen) {
  FILE* f = fopen(path, "rb");
  if (f == NULL) {
    return NULL;
  }
  size_t cap = 4096, len = 0;
  char* buf = (char*)malloc(cap);
  for (;;) {
    if (len + 1 >= cap) {
      cap *= 2;
      char* nb = (char*)realloc(buf, cap);
      if (nb == NULL) {
        free(buf);
        fclose(f);
        return NULL;
      }
      buf = nb;
    }
    size_t got = fread(buf + len, 1, cap - len - 1, f);
    if (got == 0) {
      break;
    }
    len += got;
  }
  fclose(f);
  buf[len] = '\0';
  *outLen = len;
  return buf;
}

// CRLF → LF 就地归一（ms.c normalizeLf 同语义）；返回新长度
static size_t testNormalizeLf(char* s, size_t len) {
  size_t w = 0;
  for (size_t i = 0; i < len; i++) {
    if (s[i] == '\r' && i + 1 < len && s[i + 1] == '\n') {
      continue;
    }
    s[w++] = s[i];
  }
  s[w] = '\0';
  return w;
}

// dir/mainName 入口执行（runSrc 管线换真实路径；chunk->file 借用 src 生命周期纪律同 ms.c:324）
static RunResult runMainFile(const char* dir, const char* mainName) {
  RunResult r = {NULL, false, false, "", -1};
  char path[MS_TEST_DIR_MAX];
  snprintf(path, sizeof(path), "%s%s%s", dir, MS_TEST_DIR_SEP, mainName);
  size_t len = 0;
  char* src = testSlurpFile(path, &len);
  if (src == NULL) {
    snprintf(r.err, sizeof(r.err), "cannot read %s", path);
    return r;
  }
  len = testNormalizeLf(src, len);
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)len, path, &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod != NULL) {
    Binder b;
    binderInit(&b, &arena, path, &diags);
    binderBind(&b, mod);
    binderDestroy(&b);
    Chunk c;
    if (compilerCompile(mod, &c, path, &diags)) {
      r.compileOk = true;
      MsVM vm;
      msVmInit(&vm);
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
  free(src);
  if (r.out == NULL) {
    r.out = (char*)calloc(1, 1);
  }
  return r;
}

#endif  // INCLUDE_MS_TESTS_UNIT_RUN_MODULE_DRIVE_H_
