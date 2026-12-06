#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "binder/binder.h"
#include "common/common.h"
#include "compiler/compiler.h"
#include "obj/obj_class.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/shape.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "plat/plat_term.h"
#include "scanner/scanner.h"
#include "sched/sched.h"
#include "vm/vm.h"

static void printUsage(const char* program) {
  fprintf(stderr, "usage: %s <command> [args]\n", program);
  fprintf(stderr, "commands:\n");
  fprintf(stderr, "  version                  print version\n");
  fprintf(stderr, "  run <file.ms> [--trace]  execute script (same as ms <file.ms>)\n");
  fprintf(stderr, "  --trace                  step-execute instruction log (20 §6)\n");
  fprintf(stderr, "  --dump-tokens <file.ms>  dump token stream (debug)\n");
  fprintf(stderr, "  --dump-ast <file.ms>     dump annotated AST (debug)\n");
  fprintf(stderr, "  dump <file.ms>           disassemble bytecode (debug)\n");
}

static bool isMsPath(const char* path) {
  size_t len = strlen(path);
  return len > 3 && strcmp(path + len - 3, ".ms") == 0;
}

// 读取整个文件到 NUL 结尾缓冲；失败返回 NULL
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

// 就地 \r\n / \r → \n（01-lexical.md：读取层归一化，扫描器只见 \n）；返回归一化后长度
static size_t normalizeLf(char* text) {
  char* src = text;
  char* dst = text;
  while (*src != '\0') {
    if (*src == '\r') {
      src++;
      if (*src == '\n') {
        src++;
      }
      *dst++ = '\n';
    } else {
      *dst++ = *src++;
    }
  }
  *dst = '\0';
  return (size_t)(dst - text);
}

static void printToken(const MsToken* tok) {
  printf("%d:%d %s", tok->line, tok->col, msTokenTypeName(tok->type));
  if (tok->len > 0) {
    printf(" %.*s", (int)tok->len, tok->start);
  }
  printf("\n");
}

// --dump-tokens：token 流到 stdout，诊断到 stderr；有错退出码 1
static int dumpTokens(const char* path) {
  size_t len = 0;
  char* src = slurpFile(path, &len);
  if (src == NULL) {
    fprintf(stderr, "ms: cannot read %s\n", path);
    // T028：2 留给调度器死锁（27 §10）；文件不可读属 CLI 参数错
    return 4;
  }
  len = normalizeLf(src);
  MsDiagSink diags = {0};
  Scanner s;
  scannerInit(&s, src, (int32_t)len, path, &diags);
  MsToken tok;
  while (scannerNext(&s, &tok)) {
    printToken(&tok);
  }
  printToken(&tok);  // EOF 行
  for (int32_t i = 0; i < diags.count; i++) {
    char buf[512];
    msDiagFormat(&diags.items[i], src, buf, sizeof(buf));
    fputs(buf, stderr);
  }
  if (diags.overflow > 0) {
    fprintf(stderr, "ms: %d more diagnostics suppressed\n", (int)diags.overflow);
  }
  free(src);
  return diags.count > 0 ? 1 : 0;
}

// 前端：scan → parse → bind（T009）；返回模块树（诊断在 sink；失败为部分树）
static AstNode* frontEnd(const char* src, int32_t len, const char* path, AstArena* arena, MsDiagSink* diags) {
  Parser p;
  parserInit(&p, src, len, path, arena, diags);
  AstNode* mod = parserParseModule(&p);
  if (mod != NULL) {
    Binder binder;
    binderInit(&binder, arena, path, diags);
    binderBind(&binder, mod);
    binderDestroy(&binder);
  }
  return mod;
}

static void printDiags(const MsDiagSink* diags, const char* src) {
  for (int32_t i = 0; i < diags->count; i++) {
    char buf[512];
    msDiagFormat(&diags->items[i], src, buf, sizeof(buf));
    fputs(buf, stderr);
  }
  if (diags->overflow > 0) {
    fprintf(stderr, "ms: %d more diagnostics suppressed\n", (int)diags->overflow);
  }
}

// ---- T023 uncaught traceback（07 §3：彩色 trace + 源码行 ^ 指示） ----

// trace 项 "file:line:fn" 自右解析：末冒号定 fn，其前段末冒号定 line（file 自身可含冒号）
static bool splitTraceEntry(const char* text, int32_t len, const char** fileOut, int32_t* fileLenOut,
                            int32_t* lineOut, const char** fnOut, int32_t* fnLenOut) {
  int32_t fnColon = -1;
  for (int32_t i = 0; i < len; i++) {
    if (text[i] == ':') {
      fnColon = i;
    }
  }
  int32_t lineColon = -1;
  for (int32_t i = 0; i < fnColon; i++) {
    if (text[i] == ':') {
      lineColon = i;
    }
  }
  if (fnColon < 0 || lineColon < 0) {
    return false;
  }
  int32_t line = 0;
  for (int32_t i = lineColon + 1; i < fnColon; i++) {
    if (text[i] < '0' || text[i] > '9') {
      return false;
    }
    line = line * 10 + (text[i] - '0');
  }
  if (lineColon + 1 == fnColon) {
    return false;  // 行号空段
  }
  *fileOut = text;
  *fileLenOut = lineColon;
  *lineOut = line;
  *fnOut = text + fnColon + 1;
  *fnLenOut = len - fnColon - 1;
  return true;
}

// 定位 src 第 line 行（1 起）行首；越界/空源返回 NULL（src 已 LF 归一化）
static const char* srcLineAt(const char* src, int line) {
  if (line <= 0) {
    return NULL;
  }
  int current = 1;
  const char* p = src;
  while (*p != '\0' && current < line) {
    if (*p == '\n') {
      current++;
    }
    p++;
  }
  return current == line && *p != '\0' && *p != '\n' ? p : NULL;
}

// 源码行 + ^ 指示（最内层帧）：4 空格缩进；源码行与指示行 tab 同步展开 4 空格（对齐与终端
// tab 设置无关）；指示行按前导空白对齐，^ 覆盖语句区整行宽度（上限 40）；色彩绿色仅探测启用时
static void printSourceCaret(const char* src, int line, bool color) {
  const char* p = srcLineAt(src, line);
  if (p == NULL) {
    return;
  }
  const char* end = p;
  while (*end != '\0' && *end != '\n') {
    end++;
  }
  const char* stmt = p;
  while (stmt < end && (*stmt == ' ' || *stmt == '\t')) {
    stmt++;
  }
  fputs("    ", stderr);
  for (const char* q = p; q < end; q++) {  // 源码行：tab 展开（与指示行同宽基准）
    if (*q == '\t') {
      fputs("    ", stderr);
    } else {
      fputc(*q, stderr);
    }
  }
  fputc('\n', stderr);
  fputs("    ", stderr);
  for (const char* q = p; q < stmt; q++) {
    if (*q == '\t') {
      fputs("    ", stderr);
    } else {
      fputc(' ', stderr);
    }
  }
  int width = (int)(end - stmt);
  if (width > 40) {
    width = 40;
  }
  if (color) {
    fputs("\033[32m", stderr);
  }
  for (int i = 0; i < width; i++) {
    fputc('^', stderr);
  }
  if (color) {
    fputs("\033[0m", stderr);
  }
  fputc('\n', stderr);
}

// uncaught 处理：首行 `path:line: str形态`（与旧 errMsg 行逐字兼容——raise 时 errMsg 同步 str 形态文本），
// 其后 Traceback 头 + 各帧 `  at fn (file:line)`（trace 内层在前）+ 源码行 ^ 指示；
// 色彩仅 VT+TTY+无 NO_COLOR（plat_term）；trace 缺席（attach OOM）时退化为仅首行
static void printUncaught(MsVM* vm, const char* path, const char* src) {
  const bool color = msPlatColorsEnabled();
  const char* blue = color ? "\033[34m" : "";
  const char* red = color ? "\033[31m" : "";
  const char* bold = color ? "\033[1m" : "";
  const char* reset = color ? "\033[0m" : "";
  MsObjString* s = msValueStrForm(vm, &vm->curExc);  // curExc 为 GC root：分配窗口安全
  const char* msg = s != NULL ? s->bytes : vm->errMsg;  // OOM 兜底退错误槽文本
  int msgLen = s != NULL ? (int)s->byteLen : (int)strlen(vm->errMsg);
  fprintf(stderr, "%s%s:%d:%s %s%.*s%s\n", blue, path, vm->errLine > 0 ? vm->errLine : 0, reset, red,
          msgLen, msg, reset);
  MsObjString* tn = msInternBytes(vm, "trace", 5);  // 附挂时已 intern：命中纯哈希零分配。病态角落（"trace" 从未入表）下走
  // 分配 miss 路径——实例经 curExc 根槽在 intern 之后重取（同 errors.c 缺省打印），不持裸指针跨越分配窗口
  MsValue tv;
  MsObjList* trace = tn != NULL && msShapeFieldGet((const MsObjInstance*)vm->curExc.as.obj, tn, &tv) &&
                              msIsList(&tv)
                          ? (MsObjList*)tv.as.obj
                          : NULL;
  if (trace == NULL) {
    return;
  }
  fprintf(stderr, "%sTraceback (most recent call last):%s\n", bold, reset);
  int32_t throwLine = 0;
  for (int32_t i = 0; i < trace->count; i++) {
    const MsValue* item = &trace->items[i];
    if (!msIsString(item)) {
      continue;
    }
    const MsObjString* es = (const MsObjString*)item->as.obj;
    const char* file;
    const char* fn;
    int32_t fileLen;
    int32_t fnLen;
    int32_t line;
    if (!splitTraceEntry(es->bytes, (int32_t)es->byteLen, &file, &fileLen, &line, &fn, &fnLen)) {
      // T028：trace 封顶的省略条目——非 file:line:fn 形态；按 errors.c msExcAttachTrace 所建标记 "… (+N frames)"
      // 的固定前缀 "… (+" 逐字节精确识别（6 字节；非首字节启发式）
      if (es->byteLen >= 6 && memcmp(es->bytes, "\xE2\x80\xA6 (+", 6) == 0) {
        fprintf(stderr, "  %.*s\n", (int)es->byteLen, es->bytes);
      }
      continue;
    }
    fprintf(stderr, "  at %.*s (%.*s:%d)\n", (int)fnLen, fn, (int)fileLen, file, line);
    if (i == 0) {
      throwLine = line;
    }
  }
  printSourceCaret(src, throwLine > 0 ? throwLine : (vm->errLine > 0 ? vm->errLine : 0), color);
}

// T029：后台 goroutine uncaught（07 §3：仅终止该 G）——宿主形态复用 printUncaught（彩色 + 源码行 ^）。
// 回调时该 G 仍换入 VM（VM 错误槽即其错误态）；path / src 取入口脚本（runScript 落定的文件静态量）
static const char* g_entryPath = NULL;
static const char* g_entrySrc = NULL;

static void onGoroutineUncaught(MsVM* vm, void* ud) {
  (void)ud;
  printUncaught(vm, g_entryPath, g_entrySrc);
}

// run（T011 接入执行）：前端 + 编译 + VM；诊断 stderr；编译错 3、运行时错误 1（27 §10）
static int runScript(const char* path, bool trace) {
  size_t len = 0;
  char* src = slurpFile(path, &len);
  if (src == NULL) {
    fprintf(stderr, "ms: cannot read %s\n", path);
    return 4;
  }
  len = normalizeLf(src);
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  AstNode* mod = frontEnd(src, (int32_t)len, path, &arena, &diags);
  int exitCode = 0;
  if (mod == NULL) {
    exitCode = 3;
  } else {
    Chunk chunk;
    bool ok = compilerCompile(mod, &chunk, path, &diags);
    // 常量文本与 chunk 名借用 src：执行完成前不可释放
    if (ok) {
      MsVM vm;
      msVmInit(&vm);
      vm.trace = trace ? stdout : NULL;
      vm.onUncaught = onGoroutineUncaught;  // T029：后台 G uncaught 走宿主 traceback 形态
      g_entryPath = path;
      g_entrySrc = src;
      msVmRun(&vm, &chunk);
      if (vm.hasError) {
        if (!msIsNil(&vm.curExc) && msIsInstance(&vm.curExc)) {
          printUncaught(&vm, path, src);  // T023：uncaught 彩色 traceback（首行旧格式逐字兼容）
        } else {
          // OOM 兜底路径（curExc 未物化）：沿用直报错误槽文本
          fprintf(stderr, "%s:%d: %s\n", path, vm.errLine > 0 ? vm.errLine : 0, vm.errMsg);
        }
        // T020：模块体执行期的编译期等价错误（MRO 冲突等）按编译错退出码路由（27 §10）
        // T028：调度器判定死锁 → 退出码 2（08 §9）；curExc 为 nil，上方走 errMsg 直报路径
        exitCode = vm.sched->deadlock ? 2 : (strncmp(vm.errMsg, "SyntaxError:", 12) == 0 ? 3 : 1);
      }
      msVmFree(&vm);
    } else {
      exitCode = 3;
    }
    chunkFree(&chunk);
  }
  printDiags(&diags, src);
  astArenaDestroy(&arena);
  free(src);
  return exitCode;
}

// --dump-ast：规范化标注 AST 到 stdout，诊断 stderr；有错退出码 1
static int dumpAst(const char* path) {
  size_t len = 0;
  char* src = slurpFile(path, &len);
  if (src == NULL) {
    fprintf(stderr, "ms: cannot read %s\n", path);
    return 4;
  }
  len = normalizeLf(src);
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  AstNode* mod = frontEnd(src, (int32_t)len, path, &arena, &diags);
  if (mod != NULL) {
    astDumpModule(mod, stdout);
  }
  printDiags(&diags, src);
  astArenaDestroy(&arena);
  free(src);
  return diags.count > 0 ? 1 : 0;
}

// dump（T010）：前端 + 编译 → 反汇编到 stdout；诊断 stderr、退出码同 --dump-ast
static int dumpBytecode(const char* path) {
  size_t len = 0;
  char* src = slurpFile(path, &len);
  if (src == NULL) {
    fprintf(stderr, "ms: cannot read %s\n", path);
    return 4;
  }
  len = normalizeLf(src);
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  AstNode* mod = frontEnd(src, (int32_t)len, path, &arena, &diags);
  if (mod != NULL) {
    Chunk chunk;
    compilerCompile(mod, &chunk, path, &diags);
    // 常量文本与 chunk 名借用 src：disasm 完成前不可释放
    compilerDisasm(&chunk, stdout);
    chunkFree(&chunk);
  }
  printDiags(&diags, src);
  astArenaDestroy(&arena);
  free(src);
  return diags.count > 0 ? 1 : 0;
}

int main(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "version") == 0) {
    printf("mslang %s\n", MS_VERSION);
    return 0;
  }
  if (argc == 3 && strcmp(argv[1], "--dump-tokens") == 0 && isMsPath(argv[2])) {
    return dumpTokens(argv[2]);
  }
  if (argc == 3 && strcmp(argv[1], "--dump-ast") == 0 && isMsPath(argv[2])) {
    return dumpAst(argv[2]);
  }
  if (argc == 3 && strcmp(argv[1], "dump") == 0 && isMsPath(argv[2])) {
    return dumpBytecode(argv[2]);
  }
  // run 子命令与直接执行（27 §1）：run <file.ms> [--trace] / ms <file.ms> [--trace]
  int argStart = 1;
  if (argc >= 2 && strcmp(argv[1], "run") == 0) {
    argStart = 2;
  }
  if (argc > argStart) {
    const char* path = NULL;
    bool trace = false;
    bool usageErr = false;
    for (int i = argStart; i < argc; i++) {
      if (strcmp(argv[i], "--trace") == 0) {
        trace = true;
      } else if (isMsPath(argv[i]) && path == NULL) {
        path = argv[i];
      } else {
        usageErr = true;
      }
    }
    if (path != NULL && !usageErr) {
      return runScript(path, trace);
    }
  }
  printUsage(argv[0]);
  return 1;
}
