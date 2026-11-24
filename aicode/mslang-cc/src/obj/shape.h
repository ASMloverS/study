// Shape 转移链（T022，22 §6）：字段名→槽位 map + 迁移表；实例 = Shape + 8 内联槽 + 溢出 list
// shape.h 公开 API（msShapeFieldGet/Set）自 T020 起签名不变，内部实现本任务升级
#ifndef INCLUDE_MS_OBJ_SHAPE_H_
#define INCLUDE_MS_OBJ_SHAPE_H_

#include <stdbool.h>

#include "obj/obj.h"
#include "obj/obj_class.h"
#include "obj/obj_map.h"

#define MS_SHAPE_INLINE 8  // SBO 内联槽数（22 §6）

typedef struct MsShape {
  MsObj head;
  struct MsShape* parent;   // 转移链父（类种子/私有种子为 NULL）
  MsObjMap* fields;         // intern 名 → 槽位（I64）
  int32_t count;            // 字段数（含溢出）
  MsObjMap* transitions;    // intern 名 → 子 MsShape*（迁移表）
} MsShape;

// 空根 Shape（类种子 / klass==NULL 实例私有种子）；失败 NULL
MsShape* msShapeNewEmpty(MsVM* vm);

// 字段读取：命中写 *out 返回 true；未命中 false（无错误场景）
bool msShapeFieldGet(const struct MsObjInstance* inst, const MsObjString* name, MsValue* out);
// 字段写入（首赋转移 Shape）；OOM 返回 false。
// GC 纪律（T026）：函数内自建 root 组 [inst, value] 跨分配窗口（形状迁移/溢出 list），v 可指向 VM 栈槽；
// 调用方契约：返回后不得再沿用传入的 inst 指针——inst 可已在窗口内移动，须经调用方自身 root 槽重取
bool msShapeFieldSet(struct MsVM* vm, struct MsObjInstance* inst, const MsObjString* name, const MsValue* v);
// 名 → 槽位（fields 命中时写 *slotOut 返回 true；IC 填充路径共用）
bool msShapeSlotOf(const struct MsObjInstance* inst, const MsObjString* name, int32_t* slotOut);
// 槽位现读（IC FIELD 命中路径；slot < inst->shape->count 由调用方保证；溢出未生长返回 nil 防御）
MsValue msShapeSlotRead(const struct MsObjInstance* inst, int32_t slot);

// children 标记（gcSetMarkFn 注册转发）
void msShapeMarkChildren(struct MsVM* vm, MsObj* obj);

#endif  // INCLUDE_MS_OBJ_SHAPE_H_
