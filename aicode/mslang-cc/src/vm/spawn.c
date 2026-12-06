// go 入口实现（T029）：thunk 构造 + SPAWN 五步序（spec §4）
#include "vm/spawn.h"

#include <stdio.h>
#include <stdlib.h>

#include "sched/future.h"
#include "sched/stack.h"
#include "vm/errors.h"

static MsSpawnThunk* thunkNew(const Chunk* src, int32_t argc, ms_u8 callFlags, int32_t line) {
  MsSpawnThunk* t = calloc(1, sizeof(MsSpawnThunk));
  if (t == NULL) {
    return NULL;
  }
  t->code[0] = OP_CALL;
  t->code[1] = (ms_u8)argc;
  t->code[2] = callFlags;
  t->code[3] = OP_RETURN;
  t->chunk.code = t->code;
  t->chunk.codeLen = t->chunk.codeCap = 4;
  t->lines[0].offset = 0;
  t->lines[0].line = line;
  t->chunk.lines = t->lines;
  t->chunk.linesLen = t->chunk.linesCap = 1;
  t->chunk.name = "go";
  t->chunk.nameLen = 2;
  t->chunk.file = src->file;  // 借父 chunk：同源文件缓冲（入口 chunkFree / 模块注册表释放晚于全部 G）
  t->chunk.fileLen = src->fileLen;
  return t;
}

static void failOom(MsVM* vm) {
  snprintf(vm->errMsg, sizeof(vm->errMsg), "RuntimeError: out of memory");
  msVmRaiseFromSlot(vm, -1);  // 幂等：分配 guard 已置槽时沿既有错误物化
}

bool msVmSpawn(MsVM* vm, int32_t argc, ms_u8 callFlags, const Chunk* src, int32_t line) {
  MsSched* s = vm->sched;
  MsG* parent = vm->g;
  const int32_t base = vm->stackTop - argc - 1;        // 父栈窗口 [callee, a1..an]
  MsObjFuture* fut = msFutureNew(vm, MS_FUT_KIND_GO);  // 分配窗口：窗口值仍在父栈 root
  MsG* child = fut != NULL ? msGNew(s, NULL, NULL) : NULL;
  MsSpawnThunk* thunk = child != NULL ? thunkNew(src, argc, callFlags, line) : NULL;
  if (thunk == NULL) {
    if (child != NULL) {  // 子 G 不完整：标 DEAD（无缓冲，msSchedFree 回收结构体）
      msGSetState(s, child, MS_G_DEAD);
    }
    failOom(vm);
    return false;
  }
  fut->g = child;
  child->future = fut;
  child->thunk = thunk;
  msGEnter(vm, child);  // 父 G 换出（窗口值居 parent->ctx.stack，仍是 root）；子 G 首次分配栈。窗口内无 GC 点
  for (int32_t i = 0; i <= argc; i++) {
    msVmPush(vm, parent->ctx.stack[base + i]);  // 返回值不查：子 G 栈溢出落在子 G 自己的错误槽
  }
  MsFrame frame = {&thunk->chunk, 0, 0, NULL, NULL, NULL};
  (void)msGFramePush(vm, frame);
  msGLeave(vm);
  msGEnter(vm, parent);  // 回到父 G：dispatch 循环缓存的 frame / chunk / code 指针重新有效
  vm->stack[base] = msValueObj(&fut->head);  // 父栈窗口 → Future（栈槽直写无屏障；Future 自此居父栈 root）
  vm->stackTop = base + 1;
  s->spawnCount++;
  msSchedRunqPush(parent->owner, child);
  return true;
}
