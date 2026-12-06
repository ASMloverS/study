// .msc chunk 序列化（T025，21 §7）：小端字节流；版本/指纹/结构不符即弃用重编译
#ifndef INCLUDE_MS_COMPILER_SERIALIZE_H_
#define INCLUDE_MS_COMPILER_SERIALIZE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/common.h"
#include "compiler/chunk.h"

// 序列化格式版本 = 编译器版本（29 §7）：改动指令编码或本布局必须 bump
// 2 = T029：CHECK_SAFEPOINT 插桩 + SPAWN 操作数（argc / flags）——旧缓存的代码缺检查点，整体作废重编译
#define MS_COMPILER_VERSION 2u

#define MS_MSC_MAGIC "MSC1"
#define MS_MSC_MAGIC_LEN 4

// 编码：chunk 树 → 缓冲（malloc 交调用方 free）；srcFingerprint = 源内容 FNV-1a-64；OOM 返回 NULL
char* msSerializeChunk(const Chunk* c, ms_u64 srcFingerprint, size_t* outLen);

// 解码产物：chunk 借用文本（BIGINT/STRING/RAWSTRING/name/file/params）集中持有于 textPool
typedef struct MsDeSerialized {
  Chunk* chunk;    // malloc 顶层 chunk（chunkFree + free 释放）
  char* textPool;  // chunk 全部借用文本（malloc；模块路径交注册表 source 槽持有）
} MsDeSerialized;

// 解码：校验 magic/版本/指纹/结构/尾部齐平；任何不符返回 false（调用方静默重编译）
bool msDeserializeChunk(const char* buf, size_t len, ms_u64 srcFingerprint, MsDeSerialized* out);

#endif  // INCLUDE_MS_COMPILER_SERIALIZE_H_
