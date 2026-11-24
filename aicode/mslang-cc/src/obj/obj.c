// 分配路由（T026，23-gc §1 优先级）：large 直入 old 独立块；其余 young bump（越界先
// 触发 minor 复制后重试，存活挤满则溢出直入 old）；perm 路由（CLASS/SHAPE/MODULE/
// intern 串）不经此——各构造器直调 msObjAllocPerm/gcPermAlloc
#include "obj/obj.h"

#include "gc/gc.h"
#include "gc/gc_old.h"
#include "gc/gc_young.h"
#include "obj/slab.h"

MsObj* msObjAlloc(MsVM* vm, MsObjType type, size_t size) {
  size_t size16 = (size + 15) & ~(size_t)15;
  // 入口统一 guard：HEAP_MAX/heapGoal 记账对全路由生效（young 路径即四计数加比较，
  // 便宜于逐路由重复挂点）。前瞻（里程碑 C 后 OOM 在安全点置槽；guard 恒 false——
  // 返回值保留给未来分配点即时失败）：仅 guard 本次置 OOM 槽时沿 NULL 返回（构造器既有契约）——
  // 不读 hasError：既有无关错误槽下分配照常（legacy 语义），防构造器 OOM 译文掩蔽原始错误
  if (msVmAllocGuard(vm)) {
    return NULL;
  }
  if (size16 > MS_LARGE_OBJ) {  // 大对象：独立块单对象（挂 old 链，永不复制）
    MsObj* obj = gcLargeAlloc(vm, size16);
    obj->type = (ms_u8)type;
    // T026：大对象诞生即 old——FAM 载荷（tuple 元素等）由调用方构造期直填、不经值屏障，可持 young
    // 引用：同下方溢出路径即标其卡（large 块 cards[0] 约定），纳入下轮 minor 记忆集
    gcCardMark(vm->heap, obj);
    return obj;  // flags/size 已零基/对齐（blockNew calloc + gcLargeAlloc）
  }
  GcHeap* heap = vm->heap;
  if ((size_t)(heap->youngLimit - heap->youngBump) < size16) {
    // young 满：分配点不回收（C 调用方跨窗口持裸指针——内联 minor 即旧址）——溢出直入 old
    //（不移动）并置 gcPending，由最近回边安全点 gcSafepoint 完成 minor。溢出对象以 old 身份
    // 诞生却可经直接 memcpy 持 young 引用（FAM 构造不经值屏障）：即标其卡，纳入下轮记忆集
    MsObj* obj = gcOldAlloc(vm, size16);
    obj->type = (ms_u8)type;
    gcCardMark(heap, obj);
    heap->gcPending = true;
    return obj;
  }
  return gcYoungAlloc(vm, type, size16);
}

// perm 路由壳（T026 §1 规则 2/3）：Shape/Class/Module/intern 串直入永久块 + PERMANENT 位；
// 同过 guard——永久分配须计入 HEAP_MAX 硬上限（full 后仍超即 OOM，安全点置槽）。
// guard 返回值前瞻保留（未来分配点即时失败），当前恒 false
MsObj* msObjAllocPerm(MsVM* vm, MsObjType type, size_t size) {
  if (msVmAllocGuard(vm)) {
    return NULL;  // 前瞻（同 msObjAlloc 注记）
  }
  return gcPermAlloc(vm, type, size);
}

MsObjNative* msObjNativeNew(MsVM* vm, MsNativeFn fn, const char* name, int32_t nameLen) {
  MsObjNative* n = (MsObjNative*)msObjAlloc(vm, MS_OBJ_NATIVE, sizeof(MsObjNative));
  if (n == NULL) {
    return NULL;
  }
  n->fn = fn;
  n->name = name;
  n->nameLen = nameLen;
  return n;
}

MsObjBoundMethod* msObjBoundNew(MsVM* vm, MsValue receiver, MsValue method) {
  MsObjBoundMethod* b = (MsObjBoundMethod*)msSlabAlloc(vm, MS_OBJ_BOUND_METHOD, sizeof(MsObjBoundMethod));  // T022 slab 池
  if (b == NULL) {
    return NULL;
  }
  b->receiver = msValueNil();  // MsValue 字段先置 nil（markFn 纪律，同 test_gc_basic allocNode）
  b->method = msValueNil();
  b->receiver = receiver;
  b->method = method;
  return b;
}
