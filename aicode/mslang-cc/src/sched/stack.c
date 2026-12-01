// 可增长栈实现（T028）：字节预算 + ×2 复制迁移（开放 upvalue location 重定基）
#include "sched/stack.h"

#include <stdlib.h>

size_t msStackMaxBytes(void) {
  const char* env = getenv("MS_STACK_MAX");
  if (env != NULL && env[0] != '\0') {
    char* end = NULL;
    unsigned long long v = strtoull(env, &end, 10);
    if (end != env && *end == '\0' && env[0] != '-' && v >= 2 * MS_STACK_START_BYTES) {
      return (size_t)v;
    }
  }
  return MS_STACK_MAX_BYTES;
}
