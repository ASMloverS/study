// go 入口（T029，08 §5 / 03 §8）：SPAWN——子 G 的入口帧执行 thunk 微 chunk [CALL argc flags][RETURN]，
// 复用 OP_CALL 全部分支（脚本函数 / 闭包 / bound / native / 类实例化 / __call__ / 生成器）
#ifndef INCLUDE_MS_VM_SPAWN_H_
#define INCLUDE_MS_VM_SPAWN_H_

#include <stdbool.h>
#include <stdint.h>

#include "compiler/chunk.h"
#include "vm/vm.h"

// go 入口 thunk：子 G 入口帧的 chunk。name = "go"、file / 行号借 spawn 点（trace 尾帧 = at go (file:line)）。
// 单块 calloc：chunk.code / lines 自指体内——释放用 free，不可 chunkFree
typedef struct MsSpawnThunk {
  Chunk chunk;
  ms_u8 code[4];
  SourceRun lines[1];
} MsSpawnThunk;

// SPAWN 执行（栈 [callee, a1..an] → [Future]）：建 Future 与子 G（入口 = thunk），子 G 入 owner 本地 runq。
// false = 父 G 错误槽已置（OOM：调用方补 errLine 后 unwind 收口）。src / line = spawn 点 chunk 与行号
bool msVmSpawn(MsVM* vm, int32_t argc, ms_u8 callFlags, const Chunk* src, int32_t line);

#endif  // INCLUDE_MS_VM_SPAWN_H_
