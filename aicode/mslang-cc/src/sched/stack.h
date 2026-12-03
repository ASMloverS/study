// 可增长栈（T028，24 §3）：G 的值栈与帧数组共用字节预算——8KB 起步、×2 复制迁移、超限 raise StackOverflowError
#ifndef INCLUDE_MS_SCHED_STACK_H_
#define INCLUDE_MS_SCHED_STACK_H_

#include <stddef.h>
#include <stdint.h>

#include "vm/vm.h"

#define MS_STACK_START_BYTES (8u * 1024u)                 // 首次分配（值栈 / 帧数组各自）
#define MS_STACK_MAX_BYTES ((size_t)1024 * 1024 * 1024)   // 缺省预算上限（24 §3）
#define MS_STACK_HEADROOM_SLOTS 64  // 栈顶之上预留槽：原生调用点（args 别名栈）/ 溢出 raise 路径压栈

// env MS_STACK_MAX（十进制字节）：< 2 × 8KB（两块初始缓冲）、溢出、首尾空白/尾随垃圾均回落缺省
size_t msStackMaxBytes(void);

// 值栈容量保证（当前 G 预算内，×2 复制迁移 + 开放 upvalue 重定基）；false = StackOverflowError 已 raise
bool msGStackEnsure(MsVM* vm, int32_t needSlots);
// 帧数组 +1（同一字节预算）；语义同上
bool msGFramePush(MsVM* vm, MsFrame frame);
// parked G 显式分配值栈（假 G 持 GC root 槽 / 单测）：返回容量槽数，0 = 超预算或 OOM（不 raise）
int32_t msGStackReserve(MsG* g, int32_t slots);

#endif  // INCLUDE_MS_SCHED_STACK_H_
