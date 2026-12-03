// 可增长栈实现（T028）：字节预算 + ×2 复制迁移（开放 upvalue location 重定基）
#include "sched/stack.h"

#include <errno.h>
#include <stdlib.h>

size_t msStackMaxBytes(void) {
  const char* env = getenv("MS_STACK_MAX");
  if (env != NULL && env[0] > ' ') {  // 拒前导空白（strtoull 自行跳过，须前置拦截）；尾随垃圾由 *end 判定
    errno = 0;  // 溢出时 strtoull 饱和至 ULLONG_MAX 并置 ERANGE：须以 errno 识别，否则等同无上限预算
    char* end = NULL;
    unsigned long long v = strtoull(env, &end, 10);
    if (errno == 0 && end != env && *end == '\0' && env[0] != '-' && (size_t)v >= 2 * MS_STACK_START_BYTES) {
      return (size_t)v;
    }
  }
  return MS_STACK_MAX_BYTES;
}
