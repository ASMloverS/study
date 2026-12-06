// 内置标准库注册表（T024 占位，09 §9；C 实现模块归 T034+；T029：runtime 调试面经 env MS_RUNTIME_DEBUG 门控）
// 名字 → 构造钩子：非相对 import 名命中注册表 → 标准库优先（2-4 级同命中药遮蔽告警）
#include "module/module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "sched/future.h"
#include "sched/sched.h"
#include "vm/errors.h"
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

// T029：runtime 调试面（任务书"经调试开关 / 环境变量暴露"）：MS_RUNTIME_DEBUG 非空时 import "runtime" 可用，
// 仅 cancel / goroutineStats；对外模块归 T036
static bool runtimeDebugEnabled(void) {
  const char* env = getenv("MS_RUNTIME_DEBUG");
  return env != NULL && env[0] != '\0';
}

static MsValue rtCancel(MsVM* vm, int32_t argc, const MsValue* args) {  // cancel(fut) -> bool（08 §7）
  if (argc != 1) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ArgumentError: cancel expects 1 argument");
    msVmRaiseFromSlot(vm, -1);
    return msValueNil();
  }
  return msValueBool(msFutureCancel(vm, &args[0]));
}

static MsValue rtGoroutineStats(MsVM* vm, int32_t argc, const MsValue* args) {  // goroutineStats() -> string（24 §9）
  (void)args;
  if (argc != 0) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ArgumentError: goroutineStats expects 0 arguments");
    msVmRaiseFromSlot(vm, -1);
    return msValueNil();
  }
  char buf[192];
  msSchedStatsLine(vm->sched, buf, sizeof(buf));
  MsObjString* s = msObjStringNew(vm, buf, (int32_t)strlen(buf));
  return s != NULL ? msValueObj(&s->head) : msValueNil();
}

static bool buildRuntime(MsVM* vm, MsObjModule* mod) {
  const MsValue cancel = {.kind = MS_VAL_NATIVE, .as.native = rtCancel};
  const MsValue stats = {.kind = MS_VAL_NATIVE, .as.native = rtGoroutineStats};
  return putConst(vm, mod, "cancel", cancel) && putConst(vm, mod, "goroutineStats", stats);
}

static const struct {
  const char* name;
  MsBuiltinLibCtor ctor;
  bool debugOnly;  // T029：仅调试开关（env）开启时可导入——runtime 对外模块归 T036
} kBuiltinLibs[] = {
    {"math", buildMath, false},
    {"runtime", buildRuntime, true},
    {NULL, NULL, false},
};

bool msBuiltinLibLookup(const char* name, int32_t len) {
  for (int i = 0; kBuiltinLibs[i].name != NULL; i++) {
    if (kBuiltinLibs[i].debugOnly && !runtimeDebugEnabled()) {
      continue;  // 调试面未开启：视同不存在（import 走后续解析级 → ImportError）
    }
    if ((int32_t)strlen(kBuiltinLibs[i].name) == len && memcmp(kBuiltinLibs[i].name, name, (size_t)len) == 0) {
      return true;
    }
  }
  return false;
}

MsObjModule* msBuiltinLibBuild(MsVM* vm, const char* name, int32_t len) {
  for (int i = 0; kBuiltinLibs[i].name != NULL; i++) {
    if (kBuiltinLibs[i].debugOnly && !runtimeDebugEnabled()) {
      continue;  // 调试面未开启：视同不存在（import 走后续解析级 → ImportError）
    }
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
