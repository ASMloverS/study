// 内置标准库注册表（T024 占位，09 §9；C 实现模块归 T034+）
// 名字 → 构造钩子：非相对 import 名命中注册表 → 标准库优先（2-4 级同命中药遮蔽告警）
#include "module/module.h"

#include <string.h>

#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "vm/vm.h"

// 构造钩子：填充模块 ns（__name__ 已由加载侧置入；返回 false = OOM）
typedef bool (*MsBuiltinLibCtor)(MsVM* vm, MsObjModule* mod);

static bool putConst(MsVM* vm, MsObjModule* mod, const char* name, MsValue v) {
  MsObjString* k = msInternBytes(vm, name, (int32_t)strlen(name));
  if (k == NULL) {
    return false;
  }
  MsValue kv = msValueObj(&k->head);
  return msObjMapPut(vm, mod->ns, &kv, &v) != MS_MAP_OOM;
}

static bool buildMath(MsVM* vm, MsObjModule* mod) {  // 占位成员：pi/e/tau 常量（T034 扩充为完整实现）
  return putConst(vm, mod, "pi", msValueFloat(3.141592653589793)) &&
         putConst(vm, mod, "e", msValueFloat(2.718281828459045)) &&
         putConst(vm, mod, "tau", msValueFloat(6.283185307179586));
}

static const struct {
  const char* name;
  MsBuiltinLibCtor ctor;
} kBuiltinLibs[] = {
    {"math", buildMath},
    {NULL, NULL},
};

bool msBuiltinLibLookup(const char* name, int32_t len) {
  for (int i = 0; kBuiltinLibs[i].name != NULL; i++) {
    if ((int32_t)strlen(kBuiltinLibs[i].name) == len && memcmp(kBuiltinLibs[i].name, name, (size_t)len) == 0) {
      return true;
    }
  }
  return false;
}

MsObjModule* msBuiltinLibBuild(MsVM* vm, const char* name, int32_t len) {
  for (int i = 0; kBuiltinLibs[i].name != NULL; i++) {
    if ((int32_t)strlen(kBuiltinLibs[i].name) == len && memcmp(kBuiltinLibs[i].name, name, (size_t)len) == 0) {
      char nbuf[64];
      size_t n = (size_t)len < sizeof(nbuf) - 1 ? (size_t)len : sizeof(nbuf) - 1;
      memcpy(nbuf, name, n);
      nbuf[n] = '\0';
      MsObjString* nameStr = msInternBytes(vm, nbuf, (int32_t)n);
      MsObjModule* mod = nameStr != NULL ? msObjModuleNew(vm, nameStr, NULL) : NULL;  // file NULL = 内置
      if (mod == NULL) {
        return NULL;
      }
      // GC 纪律（评审 I2）：mod 虽永久代但 children（ns）不随免扫——ctor 的 put 再哈希窗口内
      // 须栈 root（登记在调用方返回后，此间注册表不持 mod）
      if (!msVmPush(vm, msValueObj(&mod->head))) {
        return NULL;  // StackOverflow 槽已置
      }
      MsObjString* kName = msInternBytes(vm, "__name__", 8);
      bool ok = kName != NULL && kBuiltinLibs[i].ctor(vm, mod);
      if (ok) {
        MsValue kv = msValueObj(&kName->head);
        MsValue vv = msValueObj(&nameStr->head);
        ok = msObjMapPut(vm, mod->ns, &kv, &vv) != MS_MAP_OOM;
      }
      vm->stackTop--;  // 弹 root（成功路径调用方即刻登记注册表）
      return ok ? mod : NULL;
    }
  }
  return NULL;
}
