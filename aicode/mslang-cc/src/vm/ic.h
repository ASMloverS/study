// 内联缓存（T022，21 §5/22 §6）：chunk 级 IC 块 + 4 路 PIC + megamorphic 回退
// 语义透明：只缓存"查什么"（Shape→槽位、Class→方法/静态、名→globals 槽），不缓存"值"
#ifndef INCLUDE_MS_VM_IC_H_
#define INCLUDE_MS_VM_IC_H_

#include <stdbool.h>
#include <stdint.h>

#include "compiler/chunk.h"
#include "obj/obj.h"

#define MS_ICSentinel 0xFF  // icSlot u8 耗尽哨兵：恒慢路径（nIcSlots ≤ 255 保证块内下标安全）

typedef enum MsIcKind {
  MS_IC_EMPTY = 0,
  MS_IC_FIELD,   // idx = 实例槽位（现读）
  MS_IC_METHOD,  // val = 方法函数值（GET_ATTR 物化 bound / CALL_METHOD this 注入）
  MS_IC_VALUE,   // val = 静态值/类属性（原样）
  MS_IC_GLOBAL,  // key = intern 名；gslot = globals 槽指针；gver = 填充时 map 版本
} MsIcKind;

typedef struct MsIcEntry {
  MsObj* key;    // Shape*/Class*（GLOBAL: MsObjString*）
  ms_u8 kind;    // MsIcKind（u8 存储）
  uint16_t idx;  // FIELD: 槽位
  MsValue val;   // METHOD/VALUE 载荷
  void* gslot;   // GLOBAL: MsMapSlot*
  ms_u64 gver;   // GLOBAL: 填充时 globals->version
} MsIcEntry;

typedef struct MsIcSlot {
  MsIcEntry e[4];  // 4 路 PIC
  ms_u8 used, next;  // 已用路数 / 预留（v1 第 5 键即 mega，未启用环形替换）
  bool mega;        // 满 4 路后第 5 键置位：恒慢路径不再污染
} MsIcSlot;

// chunk → IC 块（nIcSlots 惰性分配零初始化；同 chunk 恒同块；0 槽 chunk 返回 NULL）
// 帧装配调用（每帧一次，非每指令）；块值随注册表作 GC root（markRoots 遍历标记）
MsIcSlot* msIcBlockFor(struct MsVM* vm, const Chunk* chunk);

// 探测：命中返回条目指针；miss/mega 返回 NULL（mega 以 slot->mega 区分；计数入 stats）
const MsIcEntry* msIcProbe(struct MsVM* vm, MsIcSlot* slot, MsObj* key);
// 慢路径解析后填充：mega 槽忽略；满 4 路且异键 → 置 mega 清条目
// GLOBAL 条目由 LOAD_GLOBAL_IC 手工直写（Task 4），禁入 fill
void msIcFill(struct MsVM* vm, MsIcSlot* slot, MsObj* key, MsIcKind kind, uint16_t idx, MsValue val);

// GC/生命周期（vm.c 接线）
void msIcMarkRoots(struct MsVM* vm);   // markRoots 增量：遍历注册表标记全部条目 key+val
                                       // 契约：chunk 释放后不得再触发 GC（块扫描解引用 chunk->nIcSlots）
void msIcRegistryFree(struct MsVM* vm);  // msVmFree 调用：释放全部块与注册表

#endif  // INCLUDE_MS_VM_IC_H_
