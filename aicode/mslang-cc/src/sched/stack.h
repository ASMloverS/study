// 可增长栈（T028，24 §3）：G 的值栈与帧数组共用字节预算——8KB 起步、×2 复制迁移、超限 raise StackOverflowError
#ifndef INCLUDE_MS_SCHED_STACK_H_
#define INCLUDE_MS_SCHED_STACK_H_

#include <stddef.h>
#include <stdint.h>

#include "vm/vm.h"

#define MS_STACK_START_BYTES (8u * 1024u)                 // 首次分配（值栈 / 帧数组各自）
#define MS_STACK_MAX_BYTES ((size_t)1024 * 1024 * 1024)   // 缺省预算上限（24 §3）

// env MS_STACK_MAX（十进制字节）：< 2 × 8KB（两块初始缓冲）、溢出、首尾空白/尾随垃圾均回落缺省
size_t msStackMaxBytes(void);

#endif  // INCLUDE_MS_SCHED_STACK_H_
