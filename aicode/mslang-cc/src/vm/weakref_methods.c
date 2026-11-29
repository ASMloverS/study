// WeakRef 方法族（T027，10 §1）：args[0] 恒为接收者（MS_OBJ_WEAKREF；D5 机制复用）
#include <stdio.h>
#include <string.h>

#include "gc/weakref.h"
#include "vm/errors.h"
#include "vm/vm.h"

// get()：目标对象或 nil（对象已被回收）
static MsValue weakGet(MsVM* vm, int32_t argc, const MsValue* args) {
  if (argc != 1) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "ArgumentError: get expects 0 arguments");
    msVmRaiseFromSlot(vm, -1);  // T023 Task 4：直写槽收口为真实异常
    return msValueNil();
  }
  return msObjWeakGet((const MsObjWeak*)args[0].as.obj);
}

bool msWeakrefMethodLookup(const char* name, int32_t len, MsMethodRef* out) {
  if (len == 3 && memcmp(name, "get", 3) == 0) {
    *out = (MsMethodRef){weakGet, "get", 3};
    return true;
  }
  return false;
}
