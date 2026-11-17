// 模块系统（T024，09-modules.md 全文）：模块对象、注册表与加载器
#ifndef INCLUDE_MS_MODULE_MODULE_H_
#define INCLUDE_MS_MODULE_MODULE_H_

#include <stdbool.h>
#include <stdint.h>

#include "common/common.h"
#include "obj/obj.h"

struct MsObjMap;
struct MsObjString;
struct Chunk;
struct MsVM;

#define MS_MODULE_MAX_PATH 1024  // 路径工作缓冲上限（解析候选/绝对化/入口目录；超长按未命中处理）

// 模块对象（09 §7）：只读命名空间 + __name__/__file__；永久代（23 §7 运行期不卸载）
typedef struct MsObjModule {
  MsObj head;
  struct MsObjString* name;  // __name__（导入书写路径，去前导 "./"）
  struct MsObjString* file;  // __file__ 绝对路径；内置标准库模块为 NULL
  struct MsObjMap* ns;       // 命名空间（模块体执行期 = 该模块 chunk->ns）
  bool loading;              // 09 §5 循环导入：加载中 = 未完成命名空间（已执行符号）直接可见
} MsObjModule;

MsObjModule* msObjModuleNew(struct MsVM* vm, struct MsObjString* name, struct MsObjString* file);
void msObjModuleMarkChildren(struct MsVM* vm, MsObj* obj);

static inline bool msIsModule(const MsValue* v) {
  return v->kind == MS_VAL_OBJ && v->as.obj->type == MS_OBJ_MODULE;
}

// ---- 注册表（归一化绝对路径 → 模块；GC root；msVmInit/msVmFree 生命周期） ----
void msModuleRegistryInit(struct MsVM* vm);
void msModuleRegistryFree(struct MsVM* vm);       // msVmFree 末尾：仅释放 C 内存，此后不得再触发 GC
void msModuleRegistryMarkRoots(struct MsVM* vm);  // gc markRoots 增量（模块对象 + 经 markFn 展开 children）
bool msModuleRegistryAdd(struct MsVM* vm, const char* key, MsObjModule* mod, char* source,
                         struct Chunk* chunk);  // 登记并转移 source/chunk 所有权（NULL = 内置模块）
MsObjModule* msModuleRegistryFind(struct MsVM* vm, const char* key);
// 移除条目（模块体失败路径；source/chunk 孤儿化不释放——循环方函数引用 chunk，见 module.c 注释）
bool msModuleRegistryRemove(struct MsVM* vm, const char* key);

// ---- 加载器（09 §1 §4 §5） ----
// import 执行点调用（fromFile = 当前 chunk 源文件，相对路径第 1 级锚点）。
// 命中/加载成功压出模块值；失败置 vm->errMsg（"ImportError: ..." / "SyntaxError: ..."）返回 false。
bool msModuleImport(struct MsVM* vm, const char* path, int32_t pathLen, const char* fromFile,
                    MsValue* out);
// 入口脚本登记（msVmRun 调用）：第 2 级解析根 + ms_packages/ 定位根（内部绝对化）
void msModuleSetEntryFile(struct MsVM* vm, const char* file);

// 09 §3 私有判定：单下划线前缀且非 "__" 开头（dunder 豁免——否则 __name__/__file__ 不可见，与 09 §7 矛盾）
bool msModuleIsPrivate(const char* name, int32_t len);

// ---- 内置标准库注册表（builtin_libs.c；09 §9：非相对名标准库优先 + 遮蔽告警） ----
bool msBuiltinLibLookup(const char* name, int32_t len);  // 名字命中查询
MsObjModule* msBuiltinLibBuild(struct MsVM* vm, const char* name, int32_t len);  // 构造（ns 填充 + __name__）

// ns 成员读取（09 §2）：intern 名直查命名空间；未定义返回 false（IMPORT_FROM / GET_ATTR 共用）
bool msModuleGetExport(struct MsVM* vm, MsObjModule* mod, const char* name, int32_t len, MsValue* out);
// 非 _ 前缀符号并入目标命名空间（09 §2 import *；插入序遍历；OOM 返回 false）
bool msModuleMergeExports(struct MsVM* vm, MsObjModule* mod, struct MsObjMap* dst);

#endif  // INCLUDE_MS_MODULE_MODULE_H_
