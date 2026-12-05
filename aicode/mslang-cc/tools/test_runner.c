// golden fixture 跑器（T002）：拉起 ms 子进程执行 .ms 用例，捕获 stdout/退出码与期望文件比对
// 契约见 docs/tasks/T002-test-infra.md §2：<case>.ms + 同名 .out（比对前 LF 归一化）；
// 可选 .code（期望退出码，缺省 0）、.err（期望 stderr 子串：取 .err 首行，在 stderr 任意位置命中即通过）、
// .timeout（秒，缺省 10）、.args（空白分隔参数，插在 ms 与脚本之间，如 --dump-tokens）
// T025：<case>.mscache 侧文件 → 双跑缓存模式（临时缓存目录 + 第二跑 MS_VM_STATS 命中数断言，
// 阈值取 .mscache 首行整数；可选 .mscache.stale = 首行目标文件 + 余下新内容，两跑之间改写、跑后恢复）；
// 其余用例默认注入 MS_CACHE_OFF=1（确定性——缓存对 fixture 零语义影响，任务 T025 §6）
// T026：<case>.gcstats 侧文件在场（空文件即仅注入）→ 该用例单跑注入 MS_VM_STATS=1（GC 统计
// stderr 供 .err 针串断言，如 "gc: minor="），跑后还原原值（.mscache 用例自身接管 MS_VM_STATS，不并用）
// T027：<case>.env 侧文件（每行 KEY=VALUE）→ 该用例单跑逐键注入环境，跑后逆序还原（.mscache 用例不并用）
// T027（Step 6.8）：<case>.gcstats 首行 "major>=N" → 另断言 stderr "gc: minor=… major=M" 行 M >= N
// （空/空白/其它形态仅注入；.err 针串 "gc: major=" 在 major=0 的统计行也命中，守护不了"并发 major 已触发"）
// 已知限制：父进程若已导出同名变量（如 MS_VM_STATS），.env/.gcstats 的"注入生效"类 fixture 会假通过
// ——跑器只注入不检测原值（自 T026 .gcstats 起继承；run_tests.py 同患）
// 自测（tests/unit/test_runner_selftest.c）以 MS_TEST_RUNNER_NO_MAIN 屏蔽驱动段后包含本文件
#if !defined(_MSC_VER)
#define _POSIX_C_SOURCE 200809L  // setenv/unsetenv/mkdtemp（严格 c11 下需显式暴露）
#endif
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// stdout/stderr 捕获上限：防失控用例无限输出撑爆内存，超限截断后比对自然 FAIL
#define RUNNER_MAX_OUTPUT (1024 * 1024)

static char* slurpFile(const char* path, size_t* outLen) {
  FILE* file = fopen(path, "rb");
  if (file == NULL) {
    return NULL;
  }
  size_t cap = 4096;
  size_t len = 0;
  char* data = malloc(cap);
  if (data == NULL) {
    fclose(file);
    return NULL;
  }
  for (;;) {
    if (len == cap) {
      cap *= 2;
      char* grown = realloc(data, cap);
      if (grown == NULL) {
        free(data);
        fclose(file);
        return NULL;
      }
      data = grown;
    }
    size_t got = fread(data + len, 1, cap - len, file);
    len += got;
    if (got == 0) {
      break;
    }
  }
  fclose(file);
  char* shrunk = realloc(data, len + 1);
  if (shrunk == NULL) {
    free(data);
    return NULL;
  }
  shrunk[len] = '\0';
  *outLen = len;
  return shrunk;
}

// 就地 CRLF -> LF（孤立 \r 保留）；要求 NUL 结尾
// 局部名用 src/dst：独立构建时本 TU 会引入 <unistd.h>（Task 4），read/write 会与 POSIX 同名符号冲突
static void normalizeLf(char* text) {
  char* src = text;
  char* dst = text;
  while (*src != '\0') {
    if (src[0] == '\r' && src[1] == '\n') {
      src++;
    }
    *dst++ = *src++;
  }
  *dst = '\0';
}

// 首个差异行号（1 起，按 \n 切行：尾随 \n 计一空行）；相等返回 0
static int firstDiffLine(const char* expected, const char* actual) {
  const char* lhs = expected;
  const char* rhs = actual;
  int line = 1;
  for (;;) {
    const char* lhsEnd = strchr(lhs, '\n');
    const char* rhsEnd = strchr(rhs, '\n');
    size_t lhsLen = lhsEnd == NULL ? strlen(lhs) : (size_t)(lhsEnd - lhs);
    size_t rhsLen = rhsEnd == NULL ? strlen(rhs) : (size_t)(rhsEnd - rhs);
    if (lhsLen != rhsLen || memcmp(lhs, rhs, lhsLen) != 0) {
      return line;
    }
    if ((lhsEnd == NULL) != (rhsEnd == NULL)) {
      return line + 1;
    }
    if (lhsEnd == NULL) {
      return 0;
    }
    lhs = lhsEnd + 1;
    rhs = rhsEnd + 1;
    line++;
  }
}

static const char* lineAt(const char* text, int line) {
  if (*text == '\0') {
    return NULL;
  }
  int current = 1;
  for (const char* p = text; *p != '\0'; p++) {
    if (current == line) {
      return p;
    }
    if (*p == '\n') {
      current++;
    }
  }
  return current == line ? text + strlen(text) : NULL;
}

static void printDiffLine(FILE* stream, const char* label, const char* text, int line) {
  const char* p = lineAt(text, line);
  if (p == NULL) {
    fprintf(stream, "  %s: (no such line)\n", label);
    return;
  }
  const char* end = strchr(p, '\n');
  int len = end == NULL ? (int)strlen(p) : (int)(end - p);
  fprintf(stream, "  %s: %.*s\n", label, len, p);
}

// 输出首个差异行（行号 + 双方内容）
static void printDiff(FILE* stream, const char* expected, const char* actual) {
  int line = firstDiffLine(expected, actual);
  if (line == 0) {
    return;
  }
  fprintf(stream, "  first difference at line %d:\n", line);
  printDiffLine(stream, "expected", expected, line);
  printDiffLine(stream, "actual  ", actual, line);
}

// 读单整数文件（.code/.timeout）；文件缺失或无法解析返回 false，调用方保留缺省值
static bool readOptionalInt(const char* path, int* value) {
  size_t len = 0;
  char* text = slurpFile(path, &len);
  if (text == NULL) {
    return false;
  }
  char* end = NULL;
  long parsed = strtol(text, &end, 10);
  bool ok = end != text;
  free(text);
  if (ok) {
    *value = (int)parsed;
  }
  return ok;
}

#define RUNNER_MAX_EXTRA_ARGS 16

// 就地切分空白分隔参数（写入 argvOut，指针指向 text 内部）；返回个数
static int splitArgs(char* text, const char* argvOut[], int maxArgs) {
  int count = 0;
  char* p = text;
  while (*p != '\0' && count < maxArgs) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
      p++;
    }
    if (*p == '\0') {
      break;
    }
    argvOut[count++] = p;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
      p++;
    }
    if (*p != '\0') {
      *p++ = '\0';
    }
  }
  return count;
}

#define RUNNER_MAX_ENV 16
#define RUNNER_ENV_NAME_MAX 32  // EnvSlot.name 容量（含 NUL）；.env 键长达到此值即跳过

// 就地切分 .env 侧文件（T027；每行 KEY=VALUE，# 起始注释与空行跳过，无 '=' 行忽略）；指针指向 text 内部
static int splitEnvLines(char* text, const char* namesOut[], const char* valuesOut[], int maxVars) {
  int count = 0;
  char* line = text;
  while (*line != '\0' && count < maxVars) {
    char* end = strchr(line, '\n');
    char* next = end != NULL ? end + 1 : line + strlen(line);
    if (end != NULL) {
      *end = '\0';
    }
    while (*line == ' ' || *line == '\t') {
      line++;
    }
    // 行尾空白剥除：对齐 run_tests.py 的 line.strip()（否则值 "1 " 与 "1" 分叉）
    char* tail = line + strlen(line);
    while (tail > line && (tail[-1] == ' ' || tail[-1] == '\t' || tail[-1] == '\r')) {
      tail--;
      *tail = '\0';
    }
    char* eq = strchr(line, '=');
    if (*line != '\0' && *line != '#' && eq != NULL && eq != line) {
      char* keyEnd = eq;
      while (keyEnd > line && (keyEnd[-1] == ' ' || keyEnd[-1] == '\t')) {
        keyEnd--;
      }
      *keyEnd = '\0';
      // 超长键跳过：EnvSlot.name 截断存名，envRestore 会按截断名还原——完整名留驻、同前缀的无关变量被误改
      if ((size_t)(keyEnd - line) < RUNNER_ENV_NAME_MAX) {
        namesOut[count] = line;
        valuesOut[count] = eq + 1;
        count++;
      }
    }
    line = next;
  }
  return count;
}

// .gcstats 首行阈值解析（T027 Step 6.8；纯函数，自测见 test_runner_selftest.c）：
// 首行形如 "major>=N"（N 十进制正整数，允许行尾空格/Tab/CR——对齐 run_tests.py）→ true 并写 *minMajor；
// 空文件 / 空白 / 其它形态 → false 且不改写出参（现行为：仅注入 MS_VM_STATS=1）。
// 手工数字循环（sscanf 在 MSVC 下弃用告警视为错误；同 .mscache 命中数断言）
static bool parseGcStatsThreshold(const char* sideText, unsigned long long* minMajor) {
  if (strncmp(sideText, "major>=", 7) != 0) {  // strlen("major>=")
    return false;
  }
  const char* p = sideText + 7;
  unsigned long long value = 0;
  bool hasDigits = false;
  while (*p >= '0' && *p <= '9') {
    hasDigits = true;
    const unsigned long long digit = (unsigned long long)(*p - '0');
    value = value > (ULLONG_MAX - digit) / 10 ? ULLONG_MAX : value * 10 + digit;  // 溢出饱和，不回绕成小阈值
    p++;
  }
  while (*p == ' ' || *p == '\t' || *p == '\r') {
    p++;
  }
  if (!hasDigits || value == 0 || (*p != '\0' && *p != '\n')) {
    return false;
  }
  *minMajor = value;
  return true;
}

// .gcstats 阈值断言（T027 Step 6.8；纯函数）：stderr 须有 "gc: minor=… major=M" 统计行且 M >= minMajor。
// 达标返回 true；否则把含期望与实得的失败信息写入 msgOut 并返回 false
// （"stats threshold: major>=<N> got <M>"；无统计行 / 行内无整数 → got <missing>）。
// .err 针串 "gc: major=" 在 major=0 的统计行同样命中——故只认 "gc: minor=" 所在行内的首个 " major="，跨行不算
static bool gcMajorMeets(const char* stderrText, unsigned long long minMajor, char* msgOut, size_t msgCap) {
  const char* line = strstr(stderrText, "gc: minor=");
  const char* major = line != NULL ? strstr(line, " major=") : NULL;
  if (major != NULL && memchr(line, '\n', (size_t)(major - line)) != NULL) {
    major = NULL;  // " major=" 与 "gc: minor=" 不同行
  }
  const char* q = major != NULL ? major + 7 : NULL;  // strlen(" major=")
  const bool hasStats = q != NULL && *q >= '0' && *q <= '9';
  unsigned long long got = 0;
  while (hasStats && *q >= '0' && *q <= '9') {
    got = got * 10 + (unsigned long long)(*q - '0');
    q++;
  }
  if (hasStats && got >= minMajor) {
    return true;
  }
  if (hasStats) {
    snprintf(msgOut, msgCap, "stats threshold: major>=%llu got %llu", minMajor, got);
  } else {
    snprintf(msgOut, msgCap, "stats threshold: major>=%llu got <missing>", minMajor);
  }
  return false;
}

#ifndef MS_TEST_RUNNER_NO_MAIN

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#define RUNNER_MAX_PATH 4096

// ---- T025 环境助手（子进程继承父环境；注入/移除后由调用方按需恢复） ----

static void setEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
  SetEnvironmentVariableA(name, value);  // value NULL = 移除
#else
  if (value != NULL) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

static void removeEnvVar(const char* name) {
#if defined(_WIN32)
  SetEnvironmentVariableA(name, NULL);
#else
  unsetenv(name);
#endif
}

static char* dupCStr(const char* s) {
  size_t n = strlen(s) + 1;
  char* d = malloc(n);
  if (d != NULL) {
    memcpy(d, s, n);
  }
  return d;
}

// 环境槽保存/还原（prior NULL = 原不存在）
typedef struct EnvSlot {
  char name[RUNNER_ENV_NAME_MAX];
  char* prior;
} EnvSlot;

static void envSaveAndSet(const char* name, const char* value, EnvSlot* slot) {
  snprintf(slot->name, sizeof(slot->name), "%s", name);
  const char* cur = getenv(name);
  slot->prior = cur != NULL ? dupCStr(cur) : NULL;
  setEnvVar(name, value);
}

static void envRestore(EnvSlot* slot) {
  if (slot->prior != NULL) {
    setEnvVar(slot->name, slot->prior);
    free(slot->prior);
    slot->prior = NULL;
  } else {
    removeEnvVar(slot->name);
  }
}

// ---- T025 临时缓存目录（进程唯一；用后递归删除） ----

static bool makeTempCacheDir(char* out, size_t cap) {
#if defined(_WIN32)
  char base[RUNNER_MAX_PATH];
  if (GetTempPathA((DWORD)sizeof(base), base) == 0) {
    return false;
  }
  for (int attempt = 0; attempt < 64; attempt++) {
    char name[32];
    snprintf(name, sizeof(name), "mscache_%lx_%d", (unsigned long)GetCurrentProcessId(), attempt);
    int n = snprintf(out, cap, "%s%s", base, name);
    if (n <= 0 || (size_t)n >= cap) {
      return false;
    }
    if (CreateDirectoryA(out, NULL)) {
      return true;  // ERROR_ALREADY_EXISTS → 换号重试
    }
  }
  return false;
#else
  if (cap < 32) {
    return false;
  }
  snprintf(out, cap, "/tmp/mscache_%lx_XXXXXX", (unsigned long)getpid());
  return mkdtemp(out) != NULL;
#endif
}

static bool rmTreeRecur(const char* dir) {
#if defined(_WIN32)
  char pat[RUNNER_MAX_PATH];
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
    char sub[RUNNER_MAX_PATH];
    snprintf(sub, sizeof(sub), "%s\\%s", dir, fd.cFileName);
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      ok = rmTreeRecur(sub) && ok;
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
    char sub[RUNNER_MAX_PATH];
    snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
    struct stat st;
    if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
      ok = rmTreeRecur(sub) && ok;
    } else {
      ok = unlink(sub) == 0 && ok;
    }
  }
  closedir(d);
  return rmdir(dir) == 0 && ok;
#endif
}

typedef struct Buffer {
  char* data;
  size_t len;
} Buffer;

static void bufAppend(Buffer* buf, const char* bytes, size_t count) {
  if (buf->data == NULL) {
    buf->data = malloc(RUNNER_MAX_OUTPUT + 1);
    if (buf->data == NULL) {
      return;
    }
    buf->data[0] = '\0';
  }
  size_t room = (size_t)RUNNER_MAX_OUTPUT - buf->len;
  size_t take = count < room ? count : room;
  memcpy(buf->data + buf->len, bytes, take);
  buf->len += take;
  buf->data[buf->len] = '\0';
}

static const char* bufText(const Buffer* buf) { return buf->data != NULL ? buf->data : ""; }

static void bufFree(Buffer* buf) {
  free(buf->data);
  buf->data = NULL;
  buf->len = 0;
}

typedef struct SpawnResult {
  bool spawned;
  bool timedOut;
  int exitCode;
  unsigned long spawnError;
  Buffer out;
  Buffer err;
} SpawnResult;

#if defined(_WIN32)

static void drainPipe(HANDLE readEnd, Buffer* buf) {
  char chunk[4096];
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(readEnd, NULL, 0, NULL, &available, NULL) || available == 0) {
      return;
    }
    DWORD toRead = available < sizeof(chunk) ? available : (DWORD)sizeof(chunk);
    DWORD got = 0;
    if (!ReadFile(readEnd, chunk, toRead, &got, NULL) || got == 0) {
      return;
    }
    bufAppend(buf, chunk, got);
  }
}

static SpawnResult spawnCapture(char* const* argv, int timeoutSec) {
  SpawnResult result = {false, false, -1, 0, {NULL, 0}, {NULL, 0}};
  SECURITY_ATTRIBUTES inheritable = {sizeof(SECURITY_ATTRIBUTES), NULL, TRUE};
  HANDLE outRead = NULL;
  HANDLE outWrite = NULL;
  HANDLE errRead = NULL;
  HANDLE errWrite = NULL;
  // T028：管道缓冲对齐捕获上限——默认 4KB 使大 stderr 被 50ms 轮询节流
  if (!CreatePipe(&outRead, &outWrite, &inheritable, RUNNER_MAX_OUTPUT)) {
    return result;
  }
  if (!CreatePipe(&errRead, &errWrite, &inheritable, RUNNER_MAX_OUTPUT)) {
    CloseHandle(outRead);
    CloseHandle(outWrite);
    return result;
  }
  SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOA startup;
  PROCESS_INFORMATION process;
  ZeroMemory(&startup, sizeof(startup));
  ZeroMemory(&process, sizeof(process));
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  startup.hStdOutput = outWrite;
  startup.hStdError = errWrite;
  char command[RUNNER_MAX_PATH * 2];
  size_t pos = 0;
  for (int i = 0; argv[i] != NULL; i++) {
    int written = snprintf(command + pos, sizeof(command) - pos, "%s\"%s\"", i == 0 ? "" : " ", argv[i]);
    if (written < 0 || (size_t)written >= sizeof(command) - pos) {
      break;
    }
    pos += (size_t)written;
  }
  if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process)) {
    DWORD spawnError = GetLastError();
    CloseHandle(outRead);
    CloseHandle(outWrite);
    CloseHandle(errRead);
    CloseHandle(errWrite);
    result.spawnError = spawnError;
    return result;
  }
  result.spawned = true;
  // 父进程关闭写端，子进程退出后读端才能观察到 EOF
  CloseHandle(outWrite);
  CloseHandle(errWrite);

  ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeoutSec * 1000;
  for (;;) {
    drainPipe(outRead, &result.out);
    drainPipe(errRead, &result.err);
    if (WaitForSingleObject(process.hProcess, 50) == WAIT_OBJECT_0) {
      break;
    }
    if (GetTickCount64() >= deadline) {
      TerminateProcess(process.hProcess, 1);
      WaitForSingleObject(process.hProcess, 5000);
      result.timedOut = true;
      break;
    }
  }
  drainPipe(outRead, &result.out);
  drainPipe(errRead, &result.err);
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  result.exitCode = (int)code;
  CloseHandle(process.hProcess);
  CloseHandle(process.hThread);
  CloseHandle(outRead);
  CloseHandle(errRead);
  return result;
}

#else

static void drainFd(int fd, Buffer* buf, bool* isOpen) {
  char chunk[4096];
  for (;;) {
    ssize_t got = read(fd, chunk, sizeof(chunk));
    if (got > 0) {
      bufAppend(buf, chunk, (size_t)got);
      continue;
    }
    if (got == 0 || (got < 0 && errno != EAGAIN && errno != EINTR)) {
      *isOpen = false;
    }
    return;
  }
}

static long long nowMs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static SpawnResult spawnCapture(char* const* argv, int timeoutSec) {
  SpawnResult result = {false, false, -1, 0, {NULL, 0}, {NULL, 0}};
  int outPipe[2];
  int errPipe[2];
  if (pipe(outPipe) != 0) {
    return result;
  }
  if (pipe(errPipe) != 0) {
    close(outPipe[0]);
    close(outPipe[1]);
    return result;
  }
  pid_t pid = fork();
  if (pid == 0) {
    dup2(outPipe[1], STDOUT_FILENO);
    dup2(errPipe[1], STDERR_FILENO);
    close(outPipe[0]);
    close(outPipe[1]);
    close(errPipe[0]);
    close(errPipe[1]);
    execv(argv[0], argv);
    _exit(127);
  }
  if (pid < 0) {
    close(outPipe[0]);
    close(outPipe[1]);
    close(errPipe[0]);
    close(errPipe[1]);
    return result;
  }
  close(outPipe[1]);
  close(errPipe[1]);
  fcntl(outPipe[0], F_SETFL, O_NONBLOCK);
  fcntl(errPipe[0], F_SETFL, O_NONBLOCK);

  result.spawned = true;
  long long deadline = nowMs() + (long long)timeoutSec * 1000LL;
  bool outOpen = true;
  bool errOpen = true;
  int status = 0;
  for (;;) {
    struct pollfd fds[2] = {{outPipe[0], POLLIN, 0}, {errPipe[0], POLLIN, 0}};
    if (poll(fds, 2, 50) > 0) {
      if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        drainFd(fds[0].fd, &result.out, &outOpen);
      }
      if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        drainFd(fds[1].fd, &result.err, &errOpen);
      }
    }
    if (waitpid(pid, &status, WNOHANG) == pid) {
      break;
    }
    if (nowMs() >= deadline) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      result.timedOut = true;
      break;
    }
  }
  if (outOpen) {
    drainFd(outPipe[0], &result.out, &outOpen);
  }
  if (errOpen) {
    drainFd(errPipe[0], &result.err, &errOpen);
  }
  if (WIFEXITED(status)) {
    result.exitCode = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    result.exitCode = 128 + WTERMSIG(status);
  }
  close(outPipe[0]);
  close(errPipe[0]);
  return result;
}

#endif

// 拼接 base + suffix；超长返回 false
static bool joinPath(char* out, size_t outCap, const char* base, const char* suffix) {
  size_t baseLen = strlen(base);
  size_t suffixLen = strlen(suffix);
  if (baseLen + suffixLen + 1 > outCap) {
    return false;
  }
  memcpy(out, base, baseLen);
  memcpy(out + baseLen, suffix, suffixLen + 1);
  return true;
}

// 用例目录（最后 '/' 或 '\\' 前；无分隔符 → "."；截断返回 false）
static bool dirnameOfCase(char* out, size_t cap, const char* path) {
  const char* end = path + strlen(path);
  const char* cut = NULL;
  for (const char* p = end; p > path; p--) {
    if (p[-1] == '/' || p[-1] == '\\') {
      cut = p - 1;
      break;
    }
  }
  if (cut == NULL || cut == path) {
    return snprintf(out, cap, ".") > 0;
  }
  size_t n = (size_t)(cut - path);
  if (n >= cap) {
    return false;
  }
  memcpy(out, path, n);
  out[n] = '\0';
  return true;
}

// .mscache 双跑模式主体（T025）：run1 铺缓存（可选 stale 改写）→ run2 开 MS_VM_STATS 断言命中数
// 非 stale 用例两跑输出均须等于 golden（缓存零语义影响，09 §6）；stale 用例只验 run2（新结果）
static int runCaseMscache(const char* casePath, const char* base, char* const* spawnArgv,
                          int timeoutSec, char* expectedOut, int expectedCode, char* expectedErr,
                          const char* mscSide) {
  long minHits = strtol(mscSide, NULL, 10);  // 首行阈值（缺省 0）
  char cacheDir[RUNNER_MAX_PATH];
  if (!makeTempCacheDir(cacheDir, sizeof(cacheDir))) {
    printf("FAIL %s: cannot create temp cache dir\n", casePath);
    return 1;
  }
  EnvSlot sOff, sDir, sStats;
  envSaveAndSet("MS_CACHE_OFF", NULL, &sOff);  // 解除默认禁用（main 注入）
  envSaveAndSet("MS_CACHE_DIR", cacheDir, &sDir);
  envSaveAndSet("MS_VM_STATS", NULL, &sStats);
  SpawnResult run1 = spawnCapture(spawnArgv, timeoutSec);
  // .mscache.stale：首行 = 改写目标（相对用例目录），余下 = 新内容；原内容备份跑后恢复
  char staleTarget[RUNNER_MAX_PATH] = {0};
  char* staleBackup = NULL;
  {
    char sidePath[RUNNER_MAX_PATH + 16];
    if (joinPath(sidePath, sizeof(sidePath), base, ".mscache.stale")) {
      size_t sideLen = 0;
      char* text = slurpFile(sidePath, &sideLen);
      if (text != NULL) {
        char* nl = strchr(text, '\n');
        if (nl != NULL) {
          *nl = '\0';
          char dir[RUNNER_MAX_PATH];
          if (dirnameOfCase(dir, sizeof(dir), casePath) &&
              snprintf(staleTarget, sizeof(staleTarget), "%s/%s", dir, text) > 0 &&
              strlen(staleTarget) < sizeof(staleTarget)) {
            size_t backupLen = 0;
            staleBackup = slurpFile(staleTarget, &backupLen);
            FILE* f = fopen(staleTarget, "wb");
            if (f != NULL) {
              fputs(nl + 1, f);
              fclose(f);
            }
          }
        }
        free(text);
      }
    }
  }
  setEnvVar("MS_VM_STATS", "1");
  SpawnResult run2 = spawnCapture(spawnArgv, timeoutSec);
  if (staleBackup != NULL) {
    FILE* f = fopen(staleTarget, "wb");
    if (f != NULL) {
      fputs(staleBackup, f);
      fclose(f);
    }
    free(staleBackup);
  }
  envRestore(&sStats);
  envRestore(&sDir);
  envRestore(&sOff);
  rmTreeRecur(cacheDir);
  int failed = 0;
  if (!run2.spawned) {
    printf("FAIL %s: failed to spawn (error %lu)\n", casePath, run2.spawnError);
    failed = 1;
  } else if (run2.timedOut) {
    printf("FAIL %s: timed out after %ds\n", casePath, timeoutSec);
    failed = 1;
  } else {
    normalizeLf(expectedOut);
    if (run1.out.data != NULL) {
      normalizeLf(run1.out.data);
    }
    if (run2.out.data != NULL) {
      normalizeLf(run2.out.data);
    }
    if (run2.err.data != NULL) {
      normalizeLf(run2.err.data);
    }
    if (staleBackup == NULL && strcmp(bufText(&run1.out), expectedOut) != 0) {
      printf("FAIL %s: run1 stdout mismatch (cache must not change semantics)\n", casePath);
      printDiff(stdout, expectedOut, bufText(&run1.out));
      failed = 1;
    }
    if (strcmp(bufText(&run2.out), expectedOut) != 0) {
      printf("FAIL %s: run2 stdout mismatch\n", casePath);
      printDiff(stdout, expectedOut, bufText(&run2.out));
      failed = 1;
    }
    if (run2.exitCode != expectedCode) {
      printf("FAIL %s: exit code expected %d got %d\n", casePath, expectedCode, run2.exitCode);
      failed = 1;
    }
    if (expectedErr != NULL && expectedErr[0] != '\0') {
      normalizeLf(expectedErr);
      char* nl = strchr(expectedErr, '\n');
      if (nl != NULL) {
        *nl = '\0';
      }
      if (strstr(bufText(&run2.err), expectedErr) == NULL) {
        printf("FAIL %s: stderr missing \"%s\"\n", casePath, expectedErr);
        failed = 1;
      }
    }
    if (failed == 0) {
      unsigned long long hits = 0;
      const char* hitLine = strstr(bufText(&run2.err), "vm: cache hit=");
      bool hasStats = hitLine != NULL;  // 手工解析（sscanf 在 MSVC 下弃用告警视为错误）
      if (hasStats) {
        const char* q = hitLine + 14;  // strlen("vm: cache hit=")
        if (*q < '0' || *q > '9') {
          hasStats = false;
        }
        while (hasStats && *q >= '0' && *q <= '9') {
          hits = hits * 10 + (unsigned long long)(*q - '0');
          q++;
        }
      }
      if (!hasStats) {
        printf("FAIL %s: run2 stderr missing cache stats line\n", casePath);
        failed = 1;
      } else if ((long long)hits < minHits) {
        printf("FAIL %s: cache hits %llu < required %ld\n", casePath, hits, minHits);
        failed = 1;
      }
    }
  }
  if (failed == 0) {
    printf("PASS %s\n", casePath);
  }
  bufFree(&run1.out);
  bufFree(&run1.err);
  bufFree(&run2.out);
  bufFree(&run2.err);
  return failed;
}

static int runCase(const char* msExe, const char* casePath) {
  size_t caseLen = strlen(casePath);
  if (caseLen < 4 || strcmp(casePath + caseLen - 3, ".ms") != 0) {
    printf("FAIL %s: case path must end with .ms\n", casePath);
    return 1;
  }
  if (caseLen + 1 > RUNNER_MAX_PATH) {
    printf("FAIL %s: case path too long\n", casePath);
    return 1;
  }
  char base[RUNNER_MAX_PATH];
  memcpy(base, casePath, caseLen - 3);
  base[caseLen - 3] = '\0';

  char path[RUNNER_MAX_PATH + 16];
  size_t expectedLen = 0;
  char* expectedOut = NULL;
  // T009：.ast 快照模式——注入 --dump-ast，stdout 期望为 .ast 内容（.out 可缺省）
  // T010：.bc 快照模式——注入 dump 子命令，stdout 期望为 .bc 内容（.out 可缺省）
  bool astMode = false;
  bool bcMode = false;
  if (joinPath(path, sizeof(path), base, ".ast")) {
    expectedOut = slurpFile(path, &expectedLen);
    astMode = expectedOut != NULL;
  }
  if (!astMode && joinPath(path, sizeof(path), base, ".bc")) {
    expectedOut = slurpFile(path, &expectedLen);
    bcMode = expectedOut != NULL;
  }
  if (!astMode && !bcMode) {
    if (!joinPath(path, sizeof(path), base, ".out")) {
      printf("FAIL %s: case path too long\n", casePath);
      return 1;
    }
    expectedOut = slurpFile(path, &expectedLen);
    if (expectedOut == NULL) {
      printf("FAIL %s: missing expected output file %s\n", casePath, path);
      return 1;
    }
  }
  int expectedCode = 0;
  int timeoutSec = 10;
  char* expectedErr = NULL;
  if (joinPath(path, sizeof(path), base, ".code")) {
    readOptionalInt(path, &expectedCode);
  }
  if (joinPath(path, sizeof(path), base, ".timeout")) {
    readOptionalInt(path, &timeoutSec);
  }
  if (joinPath(path, sizeof(path), base, ".err")) {
    expectedErr = slurpFile(path, &expectedLen);
  }
  // T026：<case>.gcstats 侧文件在场 → 单跑注入 MS_VM_STATS=1（GC 统计针串用例）
  // T027 Step 6.8：首行 "major>=N" → 另断言统计行 major 计数 >= N（0 = 无阈值：空/空白/其它形态仅注入）
  bool gcStatsMode = false;
  unsigned long long gcMajorMin = 0;
  if (joinPath(path, sizeof(path), base, ".gcstats")) {
    char* gcStatsSide = slurpFile(path, &expectedLen);
    gcStatsMode = gcStatsSide != NULL;
    if (gcStatsMode) {
      parseGcStatsThreshold(gcStatsSide, &gcMajorMin);
    }
    free(gcStatsSide);
  }

  char* extraArgsText = NULL;
  const char* extraArgs[RUNNER_MAX_EXTRA_ARGS];
  int extraArgCount = 0;
  if (joinPath(path, sizeof(path), base, ".args")) {
    extraArgsText = slurpFile(path, &expectedLen);
    if (extraArgsText != NULL) {
      extraArgCount = splitArgs(extraArgsText, extraArgs, RUNNER_MAX_EXTRA_ARGS);
    }
  }
  // T027：<case>.env 侧文件逐键注入（GC fixture 确定性触发 MS_FORCE_GC / MS_GC_FULL_FLOOR 等路径）
  char* envText = NULL;
  const char* envNames[RUNNER_MAX_ENV];
  const char* envValues[RUNNER_MAX_ENV];
  int envCount = 0;
  if (joinPath(path, sizeof(path), base, ".env")) {
    envText = slurpFile(path, &expectedLen);
    if (envText != NULL) {
      normalizeLf(envText);
      envCount = splitEnvLines(envText, envNames, envValues, RUNNER_MAX_ENV);
    }
  }
  char* spawnArgv[RUNNER_MAX_EXTRA_ARGS + 4];
  spawnArgv[0] = (char*)msExe;
  int argBase = 1;
  for (int i = 0; i < extraArgCount; i++) {
    spawnArgv[argBase + i] = (char*)extraArgs[i];
  }
  argBase += extraArgCount;
  if (astMode) {
    spawnArgv[argBase++] = (char*)"--dump-ast";
  }
  if (bcMode) {
    spawnArgv[argBase++] = (char*)"dump";
  }
  spawnArgv[argBase] = (char*)casePath;
  spawnArgv[argBase + 1] = NULL;

  // T025：<case>.mscache 双跑缓存模式（独立流程：环境接管/双跑/命中断言/自清理）
  if (joinPath(path, sizeof(path), base, ".mscache")) {
    char* mscSide = slurpFile(path, &expectedLen);
    if (mscSide != NULL) {
      int mscFailed = runCaseMscache(casePath, base, spawnArgv, timeoutSec, expectedOut, expectedCode,
                                     expectedErr, mscSide);
      free(mscSide);
      free(expectedOut);
      free(expectedErr);
      free(extraArgsText);
      free(envText);  // .mscache 自管环境，不并用 .env（对齐 run_tests.py run_case_cache）
      return mscFailed;
    }
  }

  // T026：<case>.gcstats 用例注入 MS_VM_STATS=1（GC 统计 stderr；跑后还原——T025 envSaveAndSet 纪律）
  EnvSlot sGcStats;
  if (gcStatsMode) {
    envSaveAndSet("MS_VM_STATS", "1", &sGcStats);
  }
  // T027：.env 键在 .gcstats 之后注入（同键以 .env 为准，同 run_tests.py 的 env.update）；逆序还原回原值
  EnvSlot envSlots[RUNNER_MAX_ENV];
  for (int i = 0; i < envCount; i++) {
    envSaveAndSet(envNames[i], envValues[i], &envSlots[i]);
  }
  SpawnResult run = spawnCapture(spawnArgv, timeoutSec);
  for (int i = envCount - 1; i >= 0; i--) {
    envRestore(&envSlots[i]);
  }
  if (gcStatsMode) {
    envRestore(&sGcStats);
  }
  int failed = 0;
  if (!run.spawned) {
    printf("FAIL %s: failed to spawn %s (error %lu)\n", casePath, msExe, run.spawnError);
    failed = 1;
  } else if (run.timedOut) {
    printf("FAIL %s: timed out after %ds\n", casePath, timeoutSec);
    failed = 1;
  } else {
    normalizeLf(expectedOut);
    if (run.out.data != NULL) {
      normalizeLf(run.out.data);
    }
    if (run.err.data != NULL) {
      normalizeLf(run.err.data);
    }
    const char* actualOut = bufText(&run.out);
    if (strcmp(actualOut, expectedOut) != 0) {
      printf("FAIL %s: stdout mismatch\n", casePath);
      printDiff(stdout, expectedOut, actualOut);
      failed = 1;
    }
    if (run.exitCode != expectedCode) {
      printf("FAIL %s: exit code expected %d got %d\n", casePath, expectedCode, run.exitCode);
      failed = 1;
    }
    if (expectedErr != NULL && expectedErr[0] != '\0') {
      normalizeLf(expectedErr);
      char* nl = strchr(expectedErr, '\n');
      if (nl != NULL) {
        *nl = '\0';  // .err 首行为子串针：stderr 任意位置命中即通过（路径无关）
      }
      const char* actualErr = bufText(&run.err);
      if (strstr(actualErr, expectedErr) == NULL) {
        printf("FAIL %s: stderr missing \"%s\"\n", casePath, expectedErr);
        printDiffLine(stdout, "actual  ", actualErr, 1);
        failed = 1;
      }
    }
    // T027 Step 6.8：.gcstats 阈值断言——守护"并发 major 已触发"而非"统计行被打印"（.err 针串在 major=0 也命中）
    if (gcMajorMin > 0) {
      char gcMsg[96];
      if (!gcMajorMeets(bufText(&run.err), gcMajorMin, gcMsg, sizeof(gcMsg))) {
        printf("FAIL %s: %s\n", casePath, gcMsg);
        failed = 1;
      }
    }
  }
  if (failed == 0) {
    printf("PASS %s\n", casePath);
  }
  free(expectedOut);
  free(expectedErr);
  free(extraArgsText);
  free(envText);
  bufFree(&run.out);
  bufFree(&run.err);
  return failed;
}

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: test_runner <ms-exe> <case.ms>\n");
    return 2;
  }
  setEnvVar("MS_CACHE_OFF", "1");  // T025：golden 默认禁缓存（确定性；.mscache 用例在 runCase 内解除）
  return runCase(argv[1], argv[2]);
}

#endif  // MS_TEST_RUNNER_NO_MAIN
