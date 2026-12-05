// 模块对象 + 注册表（T024，09 §7/§4；加载器归后续任务填入本文件）
#include "module/module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "binder/binder.h"
#include "compiler/compiler.h"
#include "compiler/serialize.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "parser/parser.h"
#include "scanner/scanner.h"
#include "sched/stack.h"
#include "vm/call.h"
#include "vm/ic.h"
#include "vm/vm.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  // T025 mkDirDeep：CreateDirectoryA
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

// 自写 strdup（MSVC 无 strdup；跨平台一致行为）
static char* msStrDup(const char* s) {
  size_t n = strlen(s) + 1;
  char* d = (char*)malloc(n);
  if (d != NULL) {
    memcpy(d, s, n);
  }
  return d;
}

// 绝对化（Win _fullpath / POSIX realpath）；失败/超长返回 NULL（调用方按未命中/降级处理）
static char* absPathDup(const char* p) {
  char buf[MS_MODULE_MAX_PATH];
#if defined(_WIN32)
  char* r = _fullpath(buf, p, sizeof(buf));
  if (r == NULL) {
    return NULL;
  }
#else
  if (realpath(p, buf) == NULL) {
    return NULL;  // 不存在/超长：解析层已先行 fileExists 探测，此路径罕见
  }
#endif
  return msStrDup(buf);
}

MsObjModule* msObjModuleNew(MsVM* vm, MsObjString* name, MsObjString* file) {
  MsObjModule* m = (MsObjModule*)msObjAllocPerm(vm, MS_OBJ_MODULE, sizeof(MsObjModule));  // T026 perm 路由
  if (m == NULL) {
    return NULL;
  }
  // "perm 裸字段只指 perm"（T026）：name/file 经裸指针挂接、不经值屏障——young 串经 minor 移动后即旧址
  MS_ASSERT(name != NULL && (name->head.flags & MS_OBJ_PERMANENT) != 0);
  MS_ASSERT(file == NULL || (file->head.flags & MS_OBJ_PERMANENT) != 0);
  m->name = name;
  m->file = file;
  m->loading = false;
  m->ns = msObjMapNewPerm(vm);  // T026：perm 载荷（注册表 root 覆盖 + 免屏障面）
  if (m->ns == NULL) {
    return NULL;
  }
  return m;
}

void msObjModuleMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjModule* m = (MsObjModule*)obj;
  gcMarkObjField(vm, &m->name);
  gcMarkObjField(vm, &m->file);
  gcMarkObjField(vm, &m->ns);
}

// ---- 注册表：解析路径 → 模块（首次执行缓存，09 §1；循环导入经 loading 态透出未完成命名空间） ----
typedef struct MsModuleEntry {
  char* key;              // 归一化绝对路径（内置标准库 "builtin:<name>"）
  char* source;           // 模块源缓冲（chunk 借用文本；注册表拥有；内置模块 NULL）
  struct Chunk* chunk;    // 模块体 chunk（注册表拥有；内置模块 NULL）
  MsObjModule* mod;       // GC 对象（root 标记入口）
} MsModuleEntry;

typedef struct MsModuleRegistry {
  MsModuleEntry* items;
  int32_t count, cap;
} MsModuleRegistry;

void msModuleRegistryInit(MsVM* vm) {
  MsModuleRegistry* r = (MsModuleRegistry*)calloc(1, sizeof(*r));
  vm->modules = r;  // OOM 容忍：Add/Find 均判空；msVmFree 直接跳过
}

void msModuleRegistryFree(MsVM* vm) {
  MsModuleRegistry* r = (MsModuleRegistry*)vm->modules;
  if (r == NULL) {
    return;
  }
  for (int32_t i = 0; i < r->count; i++) {  // 仅 C 内存：此后不得再触发 GC（ic.h chunk 生命周期契约）
    free(r->items[i].key);
    free(r->items[i].source);
    if (r->items[i].chunk != NULL) {
      chunkFree(r->items[i].chunk);  // proto 链递归释放（chunk 自身为栈/堆分配由加载器统一 malloc）
      free(r->items[i].chunk);
    }
  }
  free(r->items);
  free(r);
  vm->modules = NULL;
}

void msModuleRegistryMarkRoots(MsVM* vm) {
  MsModuleRegistry* r = (MsModuleRegistry*)vm->modules;
  if (r == NULL) {
    return;
  }
  for (int32_t i = 0; i < r->count; i++) {
    gcMarkObjField(vm, &r->items[i].mod);  // 模块对象 root（slot-idiom；加载中条目可为 NULL）
  }
}

bool msModuleRegistryAdd(MsVM* vm, const char* key, MsObjModule* mod, char* source, Chunk* chunk) {
  MsModuleRegistry* r = (MsModuleRegistry*)vm->modules;
  if (r == NULL || msModuleRegistryFind(vm, key) != NULL) {
    return false;
  }
  MsModuleEntry e = {NULL, source, chunk, mod};
  e.key = msStrDup(key);
  if (e.key == NULL) {
    return false;  // OOM 不入表：NULL 键条目会使 Find strcmp 崩溃 + 所有权双重释放（评审 M5）
  }
  MS_ARRAY_PUSH(r->items, r->count, r->cap, e);
  return true;
}

MsObjModule* msModuleRegistryFind(MsVM* vm, const char* key) {
  MsModuleRegistry* r = (MsModuleRegistry*)vm->modules;
  if (r == NULL) {
    return NULL;
  }
  for (int32_t i = 0; i < r->count; i++) {
    if (strcmp(r->items[i].key, key) == 0) {
      return r->items[i].mod;
    }
  }
  return NULL;
}

// 移除条目（模块体执行失败：下轮 import 全新执行，非静默得部分命名空间——评审 M6）。
// source/chunk 故意不释放仅孤儿化：循环导入方可能持该模块函数（引用 chunk 借用文本），
// 释放即 UAF；孤儿块随进程终局（错误路径罕见，量有界）
bool msModuleRegistryRemove(MsVM* vm, const char* key) {
  MsModuleRegistry* r = (MsModuleRegistry*)vm->modules;
  if (r == NULL) {
    return false;
  }
  for (int32_t i = 0; i < r->count; i++) {
    if (strcmp(r->items[i].key, key) == 0) {
      free(r->items[i].key);
      r->items[i] = r->items[r->count - 1];  // 尾部置换（无序表）
      r->count--;
      return true;
    }
  }
  return false;
}

// ---- 路径助手（static；分隔符统一 '/'，Win32 CRT/API 均接受） ----

// 目录段（最后一个 '/' 或 '\\' 前；无分隔符 → "."）；输出截断返回 false
static bool dirnameOf(char* out, size_t cap, const char* path) {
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

// dir + "/" + rel（rel 可含子路径；不拼后缀——.ms 由调用方随 rel 传入）；输出截断返回 false
static bool joinDirRel(char* out, size_t cap, const char* dir, const char* rel) {
  int n = snprintf(out, cap, "%s/%s", dir, rel);
  return n > 0 && (size_t)n < cap;
}

// 候选 → 绝对化完整路径（含 .ms 后缀补拼；不存在/超长返回 false）
static bool resolveAbsPath(char* out, size_t cap, const char* dir, const char* rel) {
  char joined[MS_MODULE_MAX_PATH];
  if (!joinDirRel(joined, sizeof(joined), dir, rel)) {
    return false;
  }
  size_t n = strlen(joined);
  bool hasExt = n > 3 && strcmp(joined + n - 3, ".ms") == 0;
  const char* exts[2] = {"", ".ms"};
  for (int i = 0; i < 2; i++) {
    if (i == 1 && hasExt) {
      continue;  // 已带 .ms：仅原样一形态
    }
    char withExt[MS_MODULE_MAX_PATH];
    if (snprintf(withExt, sizeof(withExt), "%s%s", joined, exts[i]) <= 0 ||
        strlen(withExt) >= sizeof(withExt)) {
      continue;
    }
    char* abs = absPathDup(withExt);
    if (abs == NULL) {
      continue;
    }
    FILE* f = fopen(withExt, "rb");
    bool hit = f != NULL;
    if (f != NULL) {
      fclose(f);
    }
    bool ok = false;
    if (hit && strlen(abs) < cap) {
      memcpy(out, abs, strlen(abs) + 1);
      ok = true;
    }
    free(abs);
    if (hit) {
      return ok;
    }
  }
  return false;
}

// 借用文本 → NUL（截断钳制）
static void toCStr(char* out, size_t cap, const char* text, int32_t len) {
  size_t n = (size_t)len < cap - 1 ? (size_t)len : cap - 1;
  memcpy(out, text, n);
  out[n] = '\0';
}

// 书写路径去前导 "./"（__name__ 语义裁定 3；"../" 保留）
static const char* stripDotSlash(const char* p, int32_t* len) {
  while (*len >= 2 && p[0] == '.' && p[1] == '/') {
    p += 2;
    *len -= 2;
  }
  return p;
}

// 文件读取（ms.c slurpFile 同形态；模块源为注册表持有的长命缓冲）
static char* slurpModuleSource(const char* path, size_t* outLen) {
  FILE* f = fopen(path, "rb");
  if (f == NULL) {
    return NULL;
  }
  size_t cap = 4096, len = 0;
  char* buf = (char*)malloc(cap);
  if (buf == NULL) {
    fclose(f);
    return NULL;
  }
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

// 前端/编译失败 → 错误槽（09 §4 命中错误文件照常编译错；SyntaxError 前缀由 ms.c 路由退出码 3）
static void setImportSyntaxErr(MsVM* vm, const char* abs, const MsDiagSink* diags) {
  const MsDiagnostic* d = diags->count > 0 ? &diags->items[diags->count - 1] : NULL;
  snprintf(vm->errMsg, sizeof(vm->errMsg), "SyntaxError: %s:%d: %s", abs, d != NULL ? d->line : 0,
           d != NULL ? d->message : "error in imported module");
}

// ---- .msc 缓存（T025，09 §6/21 §7）----

// 环境开关：MS_CACHE_OFF 非空 → 全关（跑器默认注入；ms 真实使用默认开）
static bool mscEnabled(void) {
  const char* off = getenv("MS_CACHE_OFF");
  return off == NULL || off[0] == '\0';
}

// 缓存根目录：MS_CACHE_DIR 覆盖（原样）> 入口脚本目录/__mscache__；不可得返回 false
static bool mscDirFor(const MsVM* vm, char* out, size_t cap) {
  const char* env = getenv("MS_CACHE_DIR");
  if (env != NULL && env[0] != '\0') {
    int n = snprintf(out, cap, "%s", env);
    return n > 0 && (size_t)n < cap;
  }
  if (vm->entryFile == NULL) {
    return false;
  }
  char dir[MS_MODULE_MAX_PATH];
  if (!dirnameOf(dir, sizeof(dir), vm->entryFile)) {
    return false;
  }
  int n = snprintf(out, cap, "%s/__mscache__", dir);
  return n > 0 && (size_t)n < cap;
}

// 缓存文件名：fnv1a64(绝对路径) 十六进制 + .msc（源指纹仅 header 校验——改源同键覆写自清理）
static bool mscPathFor(char* out, size_t cap, const char* cacheDir, const char* abs) {
  char name[32];
  snprintf(name, sizeof(name), "%016llx.msc", (unsigned long long)msFnv1a64(abs, strlen(abs)));
  int n = snprintf(out, cap, "%s/%s", cacheDir, name);
  return n > 0 && (size_t)n < cap;
}

// 逐段建目录（已存在成功；Win32/POSIX；分隔符 '/' 与 '\\' 均切分）
static bool mkDirDeep(const char* path) {
  char cur[MS_MODULE_MAX_PATH];
  if (snprintf(cur, sizeof(cur), "%s", path) <= 0 || strlen(cur) >= sizeof(cur)) {
    return false;
  }
  size_t start = 0;
  if (cur[0] == '/') {
    start = 1;
  } else if (cur[0] != '\0' && cur[1] == ':') {  // Win 盘符根（"C:\"）
    start = cur[2] == '/' || cur[2] == '\\' ? 3 : 2;
  }
  for (char* p = cur + start; *p != '\0'; p++) {
    if (*p != '/' && *p != '\\') {
      continue;
    }
    char save = *p;
    *p = '\0';
#if defined(_WIN32)
    bool ok = CreateDirectoryA(cur, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
    bool ok = mkdir(cur, 0755) == 0 || errno == EEXIST;
#endif
    *p = save;
    if (!ok) {
      return false;
    }
  }
#if defined(_WIN32)
  return CreateDirectoryA(cur, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
  return mkdir(cur, 0755) == 0 || errno == EEXIST;
#endif
}

// 读缓存 → chunk（命中：*outChunk/*outPool 所有权交出返回 true）；任何失败静默 false
static bool mscTryLoad(MsVM* vm, const char* abs, ms_u64 fp, Chunk** outChunk, char** outPool) {
  *outChunk = NULL;
  *outPool = NULL;
  if (!mscEnabled()) {
    return false;
  }
  char dir[MS_MODULE_MAX_PATH];
  if (!mscDirFor(vm, dir, sizeof(dir))) {
    return false;
  }
  char path[MS_MODULE_MAX_PATH];
  if (!mscPathFor(path, sizeof(path), dir, abs)) {
    return false;
  }
  size_t len = 0;
  char* buf = slurpModuleSource(path, &len);
#ifdef MS_VM_STATS
  vm->stats.cacheMiss++;  // 先计 miss：命中路径下方翻正（读不到/校验失败皆 miss）
#endif
  if (buf == NULL) {
    return false;
  }
  MsDeSerialized ds;
  bool ok = msDeserializeChunk(buf, len, fp, &ds);
  free(buf);
  if (!ok) {
    return false;
  }
#ifdef MS_VM_STATS
  vm->stats.cacheMiss--;
  vm->stats.cacheHit++;
#endif
  *outChunk = ds.chunk;
  *outPool = ds.textPool;
  return true;
}

// 编译成功后写缓存；写失败（只读目录等）静默降级（09 §6）
static void mscStore(MsVM* vm, const char* abs, ms_u64 fp, const Chunk* chunk) {
  if (!mscEnabled()) {
    return;
  }
  char dir[MS_MODULE_MAX_PATH];
  if (!mscDirFor(vm, dir, sizeof(dir))) {
    return;
  }
  size_t len = 0;
  char* buf = msSerializeChunk(chunk, fp, &len);
  if (buf == NULL) {
    return;
  }
  char path[MS_MODULE_MAX_PATH];
  if (!mscPathFor(path, sizeof(path), dir, abs)) {
    free(buf);
    return;
  }
  mkDirDeep(dir);  // 失败容忍：fopen 一并失败即静默
  FILE* f = fopen(path, "wb");
  if (f != NULL) {
    if (fwrite(buf, 1, len, f) != len) {  // 短写：下次加载校验失败自动重编译
      // 静默（09 §6 只读目录降级）
    }
    fclose(f);
  }
  free(buf);
}

// ---- 模块体加载与执行 ----

// 模块帧执行（对齐 msVmSetupCall/msVmRun 装配纪律；chunk->ns 已绑模块命名空间）
// 栈形：占位槽（OP_RETURN 写 stack[base-1]）+ base 起帧局部区——base 必须取当前栈顶（嵌套场景
// 外层帧占低区，base=0 会覆写；msVmCallValue 的 callee 槽即同款占位）
// callDepth 计入（评审 M9）：深线性导入链每层一个 msVmRunFrames C 帧须纳入重入预算
static bool runModuleBody(MsVM* vm, Chunk* chunk) {
  if (vm->callDepth >= MS_VM_MAX_CALL_DEPTH) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "StackOverflowError: call nesting limit exceeded (%d)",
             MS_VM_MAX_CALL_DEPTH);
    vm->errLine = -1;
    vm->hasError = true;
    return false;
  }
  if (!msVmPush(vm, msValueNil())) {
    return false;  // StackOverflow 槽已置
  }
  int32_t base = vm->stackTop;
  MsFrame initFrame = {chunk, 0, base, NULL, msIcBlockFor(vm, chunk), NULL};  // 模块帧
  if (!msGFramePush(vm, initFrame)) {
    return false;  // StackOverflowError 已 raise；占位槽随整栈经外层 unwind 废弃
  }
  for (int32_t i = 0; i < chunk->localCount; i++) {  // 帧局部区入帧即 GC root（同 msVmRun 纪律）
    if (!msVmPush(vm, msValueNil())) {
      vm->frameCount--;
      return false;  // StackOverflow 槽已置
    }
  }
  vm->callDepth++;
  msVmRunFrames(vm);  // 嵌套执行：模块帧 RETURN 收口（返回值已落占位槽，stackTop = base）
  vm->callDepth--;
  if (!vm->hasError) {
    vm->stackTop--;  // 弹占位（错误路径整栈经外层 unwind 废弃，不修复）
  }
  return !vm->hasError;
}

// 模块对象装配 + 注册 + 体执行（chunk 就绪后的公共尾段；T025 自 loadModuleFile 抽出）
// owned = 注册表 source 槽持有人候选（编译路径 = 源码缓冲；命中路径 = 解码文本池——chunk 借用文本所在）
// 全责消费 chunk/owned：登记前失败释放；成功与体失败均转移（体失败随 Remove 孤儿化——循环方函数
// 引用 chunk 借用文本，释放即 UAF；module.c Remove 注释同款纪律）
static bool finishModuleLoad(MsVM* vm, const char* abs, const char* modName, int32_t modNameLen,
                             Chunk* chunk, char* owned, MsObjModule** out) {
  bool ok = false;
  bool transferred = false;  // Add 成功后 chunk/owned 责任离开本帧（成功 = 注册表，体失败 = 孤儿）
  MsObjString* nameStr = msInternBytes(vm, modName, modNameLen);  // intern → 永久代，免 root
  if (nameStr == NULL) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
  } else if (!msVmPush(vm, msValueNil())) {  // GC 纪律（评审 C1）：fileStr 为普通新串，分配窗口内
    snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");  // 须在栈 root——
  } else {  // msObjModuleNew 内 msObjAlloc/msObjMapNew、dunder put 再哈希均可触发 GC
    // fileStr 须为 perm 串：模块对象属 perm 且经裸指针字段 m->file 持有（不经值屏障）——"perm 裸字段
    // 只指 perm"不变式（同 obj_class.c）。T026：young 串经 minor 移动后仅 ns 槽被修正，m->file 即旧址
    //（屏障标的是 ns 的卡：模块只因与 ns 同卡/跨入其卡才"碰巧"被复扫，整落前一张卡时永不复扫）
    MsObjString* fileStr = msObjStringNewPerm(vm, abs, (int32_t)strlen(abs));
    MsObjModule* m = NULL;
    if (fileStr != NULL) {
      vm->stack[vm->stackTop - 1] = msValueObj(&fileStr->head);  // 占位槽即刻回填（root 生效）
      m = msObjModuleNew(vm, nameStr, fileStr);
    }
    if (m == NULL) {
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
      vm->stackTop--;  // 弹占位/fileStr root
    } else if (!msModuleRegistryAdd(vm, abs, m, owned, chunk)) {  // 先登记：循环导入窗口自此开始
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
      vm->stackTop--;  // 弹 root
    } else {
      transferred = true;
      vm->stackTop--;  // 弹 root：注册表 markRoots 接管（children 经 markFn 展开）
      chunkBindNs(chunk, m->ns);  // 模块体 chunk 归属模块命名空间（函数 proto 随 MAKE_FUNCTION 传播）
      m->loading = true;
      // 09 §7 §8：__name__/__file__ 预置进 ns（先于体执行——守卫/自引用即取模块名）
      MsObjString* kName = msInternBytes(vm, "__name__", 8);
      MsObjString* kFile = msInternBytes(vm, "__file__", 8);
      bool putOk = kName != NULL && kFile != NULL;
      if (putOk) {
        MsValue kv = msValueObj(&kName->head);
        MsValue vv = msValueObj(&nameStr->head);
        putOk = msObjMapPut(vm, m->ns, &kv, &vv) != MS_MAP_OOM;
        kv = msValueObj(&kFile->head);
        vv = msValueObj(&fileStr->head);
        putOk = putOk && msObjMapPut(vm, m->ns, &kv, &vv) != MS_MAP_OOM;
      }
      if (putOk && runModuleBody(vm, chunk)) {
        ok = true;
        *out = m;
      }
      m->loading = false;
      if (!ok && !msModuleRegistryRemove(vm, abs)) {  // 体执行失败：移除缓存（下轮 import 全新执行，
        MS_ASSERT(false);                             // 非"静默得部分命名空间"；评审 M6）
      }
    }
  }
  if (!transferred) {  // 登记前失败：chunk/owned 无人接管，此处释放
    chunkFree(chunk);
    free(chunk);
    free(owned);
  }
  return ok;
}

// 加载 .ms 文件为模块（09 §1：前端 → 编译 → 对象 → 注册（含 loading 态登记）→ 预置 dunder → 执行）
// T025：编译前查 .msc 缓存（命中跳过前端，09 §6）；编译成功后写缓存（写失败静默降级）
// modName：__name__（书写路径去前导 "./"）；失败置 vm->errMsg 并返回 false
static bool loadModuleFile(MsVM* vm, const char* abs, const char* modName, int32_t modNameLen,
                           MsObjModule** out) {
  *out = NULL;
  size_t len = 0;
  char* src = slurpModuleSource(abs, &len);
  if (src == NULL) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ImportError: module not found: %.*s", (int)modNameLen,
             modName);
    return false;
  }
  {  // CRLF 归一（ms.c normalizeLf 同语义）
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
      if (src[i] == '\r' && i + 1 < len && src[i + 1] == '\n') {
        continue;
      }
      src[w++] = src[i];
    }
    src[w] = '\0';
    len = w;
  }
  ms_u64 fp = msFnv1a64(src, len);  // 源指纹（归一后源——与编译同缓冲，跨平台一致）
  Chunk* chunk = NULL;
  char* pool = NULL;  // 命中路径：解码文本池（chunk 借用文本所在；finishModuleLoad 全责消费）
  if (mscTryLoad(vm, abs, fp, &chunk, &pool)) {
    free(src);  // 指纹已提取；命中路径 chunk 借用文本在 pool（不借 src）
    return finishModuleLoad(vm, abs, modName, modNameLen, chunk, pool, out);
  }
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)len, abs, &arena, &diags);
  AstNode* mod = parserParseModule(&p);
  bool ok = false;
  if (mod != NULL) {
    Binder b;
    binderInit(&b, &arena, abs, &diags);
    binderBind(&b, mod);
    binderDestroy(&b);
    chunk = (Chunk*)malloc(sizeof(Chunk));
    if (chunk == NULL) {
      snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
    } else if (!compilerCompile(mod, chunk, abs, &diags)) {
      setImportSyntaxErr(vm, abs, &diags);
      chunkFree(chunk);
      free(chunk);
      chunk = NULL;
    } else {
      mscStore(vm, abs, fp, chunk);  // 编译成功即写缓存（写失败静默；体失败不回滚——语义无害）
      char* owned = src;
      src = NULL;  // 所有权移交 finishModuleLoad（全责消费：转移/孤儿化/释放）
      ok = finishModuleLoad(vm, abs, modName, modNameLen, chunk, owned, out);
    }
  } else {
    setImportSyntaxErr(vm, abs, &diags);
  }
  astArenaDestroy(&arena);
  free(src);  // NULL 安全：成功/移交路径已置空
  return ok;
}

bool msModuleIsPrivate(const char* name, int32_t len) {
  return len > 0 && name[0] == '_' && !(len >= 2 && name[1] == '_');
}

bool msModuleGetExport(MsVM* vm, MsObjModule* mod, const char* name, int32_t len, MsValue* out) {
  MsObjString* key = msInternBytes(vm, name, len);  // intern 名（09 常量名 intern 纪律；永久代免 root）
  if (key == NULL) {
    return false;
  }
  MsValue kv = msValueObj(&key->head);
  return msObjMapGet(mod->ns, &kv, out) == MS_MAP_OK;
}

bool msModuleMergeExports(MsVM* vm, MsObjModule* mod, MsObjMap* dst) {
  for (ms_i64 s = msObjMapFirst(mod->ns); s >= 0; s = msObjMapNext(mod->ns, s)) {
    const MsValue* k = msObjMapKeyAt(mod->ns, s);
    const MsObjString* ks = (const MsObjString*)k->as.obj;  // ns 键恒 intern string
    if (msModuleIsPrivate(ks->bytes, (int32_t)ks->byteLen)) {
      continue;  // 09 §2：* 不引入 _ 开头符号
    }
    if (msObjMapPut(vm, dst, k, msObjMapValueAt(mod->ns, s)) == MS_MAP_OOM) {
      return false;
    }
  }
  return true;
}

// ---- 加载器入口（09 §4 五级解析 + 09 §9 标准库优先） ----

// 入口脚本绝对化登记（第 2 级解析根 + ms_packages/ 定位根）；重复调用保留首次（msVmRun 复跑同 chunk 幂等）
void msModuleSetEntryFile(MsVM* vm, const char* file) {
  if (vm->entryFile != NULL) {
    return;
  }
  vm->entryFile = absPathDup(file);  // NULL（超长/失败）容忍：解析第 2 级降级跳过
}

static char pathListSep(void) {  // MS_PATH 分隔符平台自适应（09 §4）
#if defined(_WIN32)
  return ';';
#else
  return ':';
#endif
}

// 第 2-4 级顺序探测（非相对、非标准库名）：入口目录 → MS_PATH 各目录 → 入口目录/ms_packages/
static bool resolveUserLevels(MsVM* vm, const char* pbuf, const char* fromFile, char* abs, size_t cap) {
  char dir[MS_MODULE_MAX_PATH];
  const char* anchor = vm->entryFile != NULL ? vm->entryFile : fromFile;  // 第 2 级
  if (dirnameOf(dir, sizeof(dir), anchor) && resolveAbsPath(abs, cap, dir, pbuf)) {
    return true;
  }
  const char* mp = getenv("MS_PATH");  // 第 3 级
  if (mp != NULL && mp[0] != '\0') {
    char env[MS_MODULE_MAX_PATH];
    snprintf(env, sizeof(env), "%s", mp);  // 分割改写需可写副本
    char* cursor = env;
    while (cursor != NULL) {
      char* nxt = strchr(cursor, pathListSep());
      if (nxt != NULL) {
        *nxt = '\0';
        nxt++;
      }
      if (cursor[0] != '\0' && resolveAbsPath(abs, cap, cursor, pbuf)) {
        return true;
      }
      cursor = nxt;
    }
  }
  if (vm->entryFile != NULL && dirnameOf(dir, sizeof(dir), vm->entryFile)) {  // 第 4 级
    char pkg[MS_MODULE_MAX_PATH];
    if (snprintf(pkg, sizeof(pkg), "%s/ms_packages", dir) > 0 && strlen(pkg) < sizeof(pkg) &&
        resolveAbsPath(abs, cap, pkg, pbuf)) {
      return true;
    }
  }
  return false;
}

bool msModuleImport(MsVM* vm, const char* path, int32_t pathLen, const char* fromFile, MsValue* out) {
  char pbuf[MS_MODULE_MAX_PATH];
  toCStr(pbuf, sizeof(pbuf), path, pathLen);
  int32_t nameLen = pathLen;
  const char* modName = stripDotSlash(path, &nameLen);  // __name__（语义裁定 3）
  char modNameBuf[MS_MODULE_MAX_PATH];
  toCStr(modNameBuf, sizeof(modNameBuf), modName, nameLen);

  char abs[MS_MODULE_MAX_PATH];
  bool hit = false;
  if (pbuf[0] == '.' && pbuf[1] == '/') {  // 第 1 级：显式相对仅锚当前文件目录（不走后续级，09 §4）
    char dir[MS_MODULE_MAX_PATH];
    hit = dirnameOf(dir, sizeof(dir), fromFile) && resolveAbsPath(abs, sizeof(abs), dir, pbuf + 2);
  } else if (pbuf[0] == '.' && pbuf[1] == '.' && pbuf[2] == '/') {
    char dir[MS_MODULE_MAX_PATH];
    hit = dirnameOf(dir, sizeof(dir), fromFile) && resolveAbsPath(abs, sizeof(abs), dir, pbuf);
  } else if (msBuiltinLibLookup(pbuf, pathLen)) {  // 第 5 级（09 §9：标准库优先，非相对名先查）
    char bkey[MS_MODULE_MAX_PATH];
    snprintf(bkey, sizeof(bkey), "builtin:%s", modNameBuf);
    MsObjModule* bm = msModuleRegistryFind(vm, bkey);  // 内置模块缓存（键 builtin:<name>）
    if (bm == NULL) {
      char shadow[MS_MODULE_MAX_PATH];  // 告警仅首次构建（评审 M7：缓存命中不重复探测/打印）
      if (resolveUserLevels(vm, pbuf, fromFile, shadow, sizeof(shadow))) {  // 2-4 级同命中 → 遮蔽告警
        fprintf(stderr, "ms: warning: module \"%s\" is shadowed by the standard library\n", modNameBuf);
      }
      bm = msBuiltinLibBuild(vm, modNameBuf, nameLen);
      if (bm == NULL || !msModuleRegistryAdd(vm, bkey, bm, NULL, NULL)) {
        snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
        return false;
      }
    }
    *out = msValueObj(&bm->head);
    return true;
  }
  if (!hit) {
    hit = resolveUserLevels(vm, pbuf, fromFile, abs, sizeof(abs));
  }
  if (!hit) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ImportError: module not found: %s", modNameBuf);
    return false;
  }
  MsObjModule* mod = msModuleRegistryFind(vm, abs);  // 首次执行缓存（09 §1；loading 中 = 循环导入未完成 ns）
  if (mod == NULL && !loadModuleFile(vm, abs, modNameBuf, nameLen, &mod)) {
    return false;  // errMsg 已置（SyntaxError 前缀路由退出码 3）
  }
  *out = msValueObj(&mod->head);
  return true;
}
