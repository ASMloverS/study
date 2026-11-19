// IC 注册表与 PIC 逻辑（T022）：{chunk, block} 小数组线性扫（块数 = chunk 数，个位量级）
// 生命周期：注册表属 VM；chunk 须存活至 msVmFree（与常量池 strVm 缓存同款约定）
#include "vm/ic.h"

#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "vm/vm.h"

typedef struct MsIcBlockEntry {
  const Chunk* chunk;
  MsIcSlot* block;
} MsIcBlockEntry;

typedef struct MsIcRegistry {
  MsIcBlockEntry* items;
  int32_t len, cap;
} MsIcRegistry;

static MsIcRegistry* icRegEnsure(struct MsVM* vm) {
  if (vm->icReg == NULL) {
    vm->icReg = calloc(1, sizeof(MsIcRegistry));  // 零初始化：空注册表
  }
  return (MsIcRegistry*)vm->icReg;
}

MsIcSlot* msIcBlockFor(struct MsVM* vm, const Chunk* chunk) {
  if (chunk->nIcSlots == 0) {
    return NULL;  // 无 IC 站点 chunk（GET_SUPER 等恒 0 槽）
  }
  MsIcRegistry* reg = icRegEnsure(vm);
  if (reg == NULL) {
    return NULL;  // OOM：调用方退化慢路径（帧 ic 置 NULL）
  }
  for (int32_t i = 0; i < reg->len; i++) {
    if (reg->items[i].chunk == chunk) {
      return reg->items[i].block;
    }
  }
  MsIcSlot* block = calloc(chunk->nIcSlots, sizeof(MsIcSlot));  // 零初始化 = 全 EMPTY
  if (block == NULL) {
    return NULL;
  }
  MS_ARRAY_PUSH(reg->items, reg->len, reg->cap, ((MsIcBlockEntry){chunk, block}));
  return block;
}

const MsIcEntry* msIcProbe(struct MsVM* vm, MsIcSlot* slot, MsObj* key) {
  (void)vm;  // MS_VM_STATS 关闭时形参未用
  for (int i = 0; i < 4; i++) {
    if (slot->e[i].kind != MS_IC_EMPTY && slot->e[i].key == key) {
#ifdef MS_VM_STATS
      vm->stats.icHit++;
#endif
      return &slot->e[i];
    }
  }
#ifdef MS_VM_STATS
  vm->stats.icMiss++;
#endif
  return NULL;
}

void msIcFill(struct MsVM* vm, MsIcSlot* slot, MsObj* key, MsIcKind kind, uint16_t idx, MsValue val) {
  (void)vm;
  if (slot->mega) {
    return;  // megamorphic：不再污染（21 §5）
  }
  for (int i = 0; i < 4; i++) {  // 同键重填：原位覆盖（调用方先 probe 后 fill 纪律下少走）
    if (slot->e[i].kind != MS_IC_EMPTY && slot->e[i].key == key) {
      slot->e[i].kind = (ms_u8)kind;
      slot->e[i].idx = idx;
      slot->e[i].val = val;
      slot->e[i].gslot = NULL;
      slot->e[i].gver = 0;
      return;
    }
  }
  if (slot->used < 4) {
    MsIcEntry* e = &slot->e[slot->used++];
    e->key = key;
    e->kind = (ms_u8)kind;
    e->idx = idx;
    e->val = val;
    e->gslot = NULL;
    e->gver = 0;
    return;
  }
  // 已占满且异键（probe-then-fill 纪律下不可达，防御）→ 第 5 形态 megamorphic
  slot->mega = true;
  slot->used = 0;
  slot->next = 0;
  memset(slot->e, 0, sizeof(slot->e));  // 清标记面（陈旧 MsValue 不再被 root）
#ifdef MS_VM_STATS
  vm->stats.icMega++;
#endif
}

void msIcMarkRoots(struct MsVM* vm) {
  MsIcRegistry* reg = (MsIcRegistry*)vm->icReg;
  if (reg == NULL) {
    return;
  }
  for (int32_t i = 0; i < reg->len; i++) {
    MsIcSlot* block = reg->items[i].block;
    for (int s = 0; s < reg->items[i].chunk->nIcSlots; s++) {
      for (int k = 0; k < 4; k++) {
        MsIcEntry* e = &block[s].e[k];
        if (e->kind == MS_IC_EMPTY) {
          continue;
        }
        // GLOBAL 条目 gslot 指 globals 槽数组（非对象引用）：槽内值经 globals root 覆盖，此处不追踪
        // 前置条件（T026 Task 6）：globals map 移动/代际路由时须 bump gver 或失效 GLOBAL IC，防 gslot 悬垂写 from-space
        gcMarkObjField(vm, &e->key);  // Shape/Class（GLOBAL: intern 名）
        if (e->kind == MS_IC_METHOD || e->kind == MS_IC_VALUE) {
          gcMarkSlot(vm, &e->val);
        }
      }
    }
  }
}

void msIcRegistryFree(struct MsVM* vm) {
  MsIcRegistry* reg = (MsIcRegistry*)vm->icReg;
  if (reg == NULL) {
    return;
  }
  for (int32_t i = 0; i < reg->len; i++) {
    free(reg->items[i].block);
  }
  free(reg->items);
  free(reg);
  vm->icReg = NULL;
}
