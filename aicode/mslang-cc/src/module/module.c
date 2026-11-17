// 模块对象 + 注册表（T024，09 §7/§4；加载器归后续任务填入本文件）
#include "module/module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "vm/vm.h"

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
  MsObjModule* m = (MsObjModule*)msObjAlloc(vm, MS_OBJ_MODULE, sizeof(MsObjModule));
  if (m == NULL) {
    return NULL;
  }
  m->name = name;
  m->file = file;
  m->loading = false;
  m->head.flags |= MS_OBJ_PERMANENT;  // 23 §7：运行期不卸载（children 仍需 root——注册表标记）
  m->ns = msObjMapNew(vm);
  if (m->ns == NULL) {
    return NULL;
  }
  return m;
}

void msObjModuleMarkChildren(MsVM* vm, MsObj* obj) {
  MsObjModule* m = (MsObjModule*)obj;
  if (m->name != NULL) {
    gcMarkValue(vm, msValueObj(&m->name->head));
  }
  if (m->file != NULL) {
    gcMarkValue(vm, msValueObj(&m->file->head));
  }
  if (m->ns != NULL) {
    gcMarkValue(vm, msValueObj(&m->ns->head));
  }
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
    if (r->items[i].mod != NULL) {
      gcMarkValue(vm, msValueObj(&r->items[i].mod->head));
    }
  }
}

bool msModuleRegistryAdd(MsVM* vm, const char* key, MsObjModule* mod) {
  MsModuleRegistry* r = (MsModuleRegistry*)vm->modules;
  if (r == NULL || msModuleRegistryFind(vm, key) != NULL) {
    return false;
  }
  MsModuleEntry e = {NULL, NULL, NULL, mod};
  e.key = msStrDup(key);
  MS_ARRAY_PUSH(r->items, r->count, r->cap, e);
  return e.key != NULL;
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

// ---- 以下加载器接口由后续任务实现（当前无调用方） ----
// 入口脚本绝对化登记（第 2 级解析根 + ms_packages/ 定位根）；重复调用保留首次（msVmRun 复跑同 chunk 幂等）
static char* absPathDup(const char* p);

void msModuleSetEntryFile(MsVM* vm, const char* file) {
  if (vm->entryFile != NULL) {
    return;
  }
  vm->entryFile = absPathDup(file);  // NULL（超长/失败）容忍：解析第 2 级降级跳过
}

bool msModuleImport(MsVM* vm, const char* path, int32_t pathLen, const char* fromFile, MsValue* out) {
  (void)fromFile;
  snprintf(vm->errMsg, sizeof(vm->errMsg), "ImportError: module not found: %.*s", (int)pathLen, path);
  (void)out;
  return false;
}

bool msModuleIsPrivate(const char* name, int32_t len) {
  return len > 0 && name[0] == '_' && !(len >= 2 && name[1] == '_');
}
