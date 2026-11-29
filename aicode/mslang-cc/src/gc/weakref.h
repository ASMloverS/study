// WeakRef（T027，22 §8、23 §7、10 §1）：弱引用节点居 WEAKREF slab 池（不移动）；
// 弱表 = 走查该池全部在用 chunk（无需"对象 → 节点链"哈希表）；target 不被强引用（无 markFn）
#ifndef INCLUDE_MS_GC_WEAKREF_H_
#define INCLUDE_MS_GC_WEAKREF_H_

#include "gc/gc.h"

// target 的写者仅有 mutator：构造（对象尚未发布）、gcWeakFixupMinor / gcWeakClearDead（均持 GC 锁或无并发基础设施）；
// GC 线程不读写该字段——mutator 的 msObjWeakGet 无锁读安全
typedef struct MsObjWeak {
  MsObj head;
  MsObj* target;  // 弱引用目标；NULL = 已清理（对象回收）
} MsObjWeak;

MsObjWeak* msObjWeakNew(MsVM* vm, MsObj* target);  // 失败 NULL
MsValue msObjWeakGet(const MsObjWeak* w);          // 对象或 nil
void gcWeakFixupMinor(MsVM* vm);  // minor 收尾（半空间交换前）：young target 跟随转发址；未转发（死亡）→ NULL
void gcWeakClearDead(MsVM* vm);   // STW#2 排空后（先于 sweep）：存活节点的白 target → NULL

#endif  // INCLUDE_MS_GC_WEAKREF_H_
