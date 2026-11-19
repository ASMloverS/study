// 过渡版整堆 STW 标记清除（T012，23-gc.md §1 过渡形态）
// freeFn 机制（T013）：sweep/gcHeapFree 释放对象前回调 g_freeFns，释放对象内独立分配的数据
// （如 list items）；T015 map/set 等同型容器复用。单块分配类型（string FAM）不注册即无开销
#include "gc/gc.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "gc/card_table.h"
#include "gc/gc_old.h"
#include "module/module.h"
#include "obj/obj_func.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "obj/slab.h"
#include "vm/errors.h"
#include "vm/ic.h"

#define MS_GC_HEAP_MAX_DEFAULT (4ull * 1024ull * 1024ull * 1024ull)  // 23-gc §9 缺省 4G（T026 §2）

static MarkChildrenFn g_markFns[MS_OBJ_COUNT];  // 未注册 = 无 children
static FreeDataFn g_freeFns[MS_OBJ_COUNT];      // 未注册 = 无独立分配数据

void gcSetMarkFn(MsObjType type, MarkChildrenFn fn) {
  MS_ASSERT((unsigned)type < (unsigned)MS_OBJ_COUNT);  // 无符号单侧比较：规避 GCC -Wtype-limits 恒真告警
  g_markFns[type] = fn;
}

void gcSetFreeFn(MsObjType type, FreeDataFn fn) {
  MS_ASSERT((unsigned)type < (unsigned)MS_OBJ_COUNT);
  g_freeFns[type] = fn;
}

void gcHeapInit(GcHeap* heap) {
  heap->objects = NULL;
  heap->bytes = 0;
  heap->count = 0;
  heap->threshold = MS_GC_HEAP_MAX_DEFAULT;
  const char* env = getenv("MS_GC_HEAP_MAX");  // 先行尊重（T012 §2）：十进制字节数
  if (env != NULL && env[0] != '-') {  // 负数/溢出/尾随垃圾/0 一律回落默认
    char* end = NULL;
    errno = 0;
    unsigned long long v = strtoull(env, &end, 10);
    if (errno == 0 && end != env && *end == '\0' && v > 0) {
      heap->threshold = (size_t)v;
    }
  }
  const char* slabEnv = getenv("MS_SLAB_OFF");  // T022 调试开关：非空置位（缺省 false）
  heap->slabOff = slabEnv != NULL && slabEnv[0] != '\0';
  heap->gray = NULL;
  heap->grayCount = heap->grayCap = 0;
  heap->collecting = false;
  for (int p = 0; p < MS_SLAB_COUNT; p++) {  // T022：slab 池头/计数清零（22 §9）
    heap->slabFree[p] = NULL;
    heap->slabHit[p] = 0;
    heap->slabMalloc[p] = 0;
    heap->slabRecycle[p] = 0;
  }
  gcSlabInit(heap);  // T026：chunk 定长尺寸注册 + arena 链头清零（池类 sizeof 编译期来源）
  // ---- T026 分代布局：young 双半空间 + old/perm 记账 + 统计 ----
  size_t youngKb = 256;  // 缺省 256KB（23-gc §1 起步值）
  const char* youngEnv = getenv("MS_GC_YOUNG_KB");  // 十进制 KB；非法/0/溢出一律回落缺省
  if (youngEnv != NULL && youngEnv[0] != '-') {
    char* end = NULL;
    errno = 0;
    unsigned long long kb = strtoull(youngEnv, &end, 10);
    if (errno == 0 && end != youngEnv && *end == '\0' && kb > 0 && kb <= SIZE_MAX / 1024) {
      youngKb = kb < 4 ? 4 : kb;  // 下限 4KB；kb 上限防 *1024 回绕（超限回落缺省）
    }
  }
  heap->youngSize = youngKb * 1024;
  heap->youngA = malloc(heap->youngSize);
  heap->youngB = malloc(heap->youngSize);
  MS_ASSERT(heap->youngA != NULL && heap->youngB != NULL);
  heap->youngFrom = heap->youngA;  // 起步活跃侧 = A
  heap->youngBump = heap->youngA;
  heap->youngLimit = heap->youngA + heap->youngSize;
  heap->youngBytes = 0;
  heap->youngCount = 0;
  heap->oldBlocks = heap->oldTail = NULL;
  heap->permBlocks = heap->permTail = NULL;
  heap->oldBytes = heap->permBytes = heap->slabBytes = 0;
  heap->oldCount = heap->permCount = 0;
  heap->mode = GC_MARK;  // 分代机制接管前维持标记清除（T026 后续任务切换）
  heap->fullEvac = false;
  heap->ranges = NULL;  // T026：区间注册表空基（块/arena 创建时登记）
  heap->rangeCount = heap->rangeCap = 0;
  heap->pins = NULL;
  heap->pinCount = heap->pinCap = 0;
  heap->toBase = heap->toBump = heap->toLimit = NULL;  // Cheney to-space 游标（收集期有效）
  heap->toCount = 0;
  heap->cardScanOwner = NULL;  // 扫描宿主（收集期外恒 NULL）
  heap->sticky = NULL;         // 粘性卡宿主向量（容量跨次复用）
  heap->stickyCount = heap->stickyCap = 0;
  heap->deadBlocks = NULL;     // full 疏散期旧 old 链暂存
  heap->minorCount = heap->majorCount = heap->promotedBytes = 0;
  memset(heap->minorNs, 0, sizeof(heap->minorNs));  // 统计零基
  heap->minorNsCount = 0;
  heap->heapGoal = SIZE_MAX;  // 首轮 full 前无存活基线
  heap->goalRatio = 2.0;      // MS_GC_GOAL 缺省（23-gc §9）
  const char* goalEnv = getenv("MS_GC_GOAL");
  if (goalEnv != NULL) {
    char* end = NULL;
    errno = 0;
    double goal = strtod(goalEnv, &end);
    if (errno == 0 && end != goalEnv && *end == '\0' && goal > 0.0 && goal < HUGE_VAL) {
      // 非法/负/零/inf 回落缺省（"1e999" 溢出置 ERANGE 亦拒收）
      heap->goalRatio = goal;
    }
  }
}

void gcHeapFree(GcHeap* heap) {
  MsObj* obj = heap->objects;
  while (obj != NULL) {
    MsObj* next = obj->next;
    FreeDataFn freeFn = g_freeFns[obj->type];
    if (freeFn != NULL) {
      freeFn(obj);  // 先释放对象内独立数据（如 list items）
    }
    free(obj);
    obj = next;
  }
  free(heap->gray);
  for (int p = 0; p < MS_SLAB_COUNT; p++) {  // T026：arena 整体释放（chunk 不可独立 free；free-list 头随之失效清空）
    heap->slabFree[p] = NULL;
    for (GcSlabArena* a = heap->slabArena[p]; a != NULL;) {
      GcSlabArena* next = a->next;
      gcRangeRemove(heap, (ms_u8*)(a + 1));  // T026：arena 数据区除名（start = 首 chunk 地址）
      free(a->inUse);
      free(a);
      a = next;
    }
    heap->slabArena[p] = heap->slabArenaTail[p] = NULL;
  }
  heap->objects = NULL;
  heap->bytes = 0;
  heap->count = 0;
  heap->gray = NULL;
  heap->grayCount = heap->grayCap = 0;
  heap->collecting = false;
  // ---- T026：young 缓冲释放与分代字段复位 ----
  free(heap->youngA);
  free(heap->youngB);
  heap->youngA = heap->youngB = NULL;
  heap->youngFrom = heap->youngBump = heap->youngLimit = NULL;
  heap->youngSize = heap->youngBytes = 0;
  heap->youngCount = 0;
  gcBlocksFree(heap, heap->oldBlocks);  // old/perm 块链整链释放（块内对象暂无外部数据；freeFn 遍历归 Task 6）
  gcBlocksFree(heap, heap->permBlocks);
  MS_ASSERT(heap->rangeCount == 0);  // 块/arena 全数除名后注册表必空（防悬挂区间）
  free(heap->ranges);
  heap->ranges = NULL;
  heap->rangeCount = heap->rangeCap = 0;
  heap->oldBlocks = heap->oldTail = heap->permBlocks = heap->permTail = NULL;
  heap->oldBytes = heap->permBytes = heap->slabBytes = 0;
  heap->oldCount = heap->permCount = 0;
  heap->mode = GC_MARK;
  heap->fullEvac = false;
  free(heap->pins);  // pin 修正表（槽位属调用方，仅释放数组）
  heap->pins = NULL;
  heap->pinCount = heap->pinCap = 0;
  free(heap->sticky);  // 粘性卡宿主向量
  heap->sticky = NULL;
  heap->stickyCount = heap->stickyCap = 0;
  heap->cardScanOwner = NULL;
  heap->toBase = heap->toBump = heap->toLimit = NULL;
  heap->toCount = 0;
  heap->deadBlocks = NULL;
  heap->minorCount = heap->majorCount = heap->promotedBytes = 0;
  heap->minorNsCount = 0;
}

size_t gcHeapBytes(const MsVM* vm) { return vm->heap->bytes; }

int32_t gcHeapObjCount(const MsVM* vm) { return vm->heap->count; }

// ---- 标记清除（root = 栈 + 全局表；模块帧值栈即整个栈，无 native 帧）----

// 模式分派追踪入口（T026）：MARK=标记清除；FORWARD=槽修正（gcForwardSlot，Task 6 实装）
void gcMarkSlot(MsVM* vm, MsValue* slot) {
  if (slot->kind != MS_VAL_OBJ) {
    return;  // NIL/BOOL/I64/F64 直存；过渡 kind 借用非堆存储
  }
  GcHeap* heap = vm->heap;
  if (heap->mode == GC_FORWARD) {
    gcForwardSlot(vm, slot);  // Task 6 实装；本任务不可达（mode 恒 GC_MARK）
    return;
  }
  MsObj* obj = slot->as.obj;
  if (obj->flags & MS_OBJ_MARK) {
    return;
  }
  obj->flags |= MS_OBJ_MARK;
  MS_ARRAY_PUSH(heap->gray, heap->grayCount, heap->grayCap, obj);
}

// 值语义兼容壳：局部值只读标记用途（无槽地址，FORWARD 模式不可用）
void gcMarkValue(MsVM* vm, MsValue v) {
  gcMarkSlot(vm, &v);
}

// 裸对象指针字段追踪（slot-idiom）：包装为 MsValue 槽追踪后回写（memcpy 读写免别名 UB）
void gcMarkObjField(MsVM* vm, void* field) {
  MsObj* cur;
  memcpy(&cur, field, sizeof(cur));
  if (cur == NULL) {
    return;
  }
  MsValue v = msValueObj(cur);
  gcMarkSlot(vm, &v);
  MsObj* out = v.as.obj;  // MARK 模式恒等回写；FORWARD 模式已重定向
  memcpy(field, &out, sizeof(out));
}

// Cheney 槽修正（T026 Task 6）：实装移驻 gc/gc_young.c（gc.h 声明保留；MARK 模式不可达）

void gcMarkValueRange(MsVM* vm, MsValue* values, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    gcMarkSlot(vm, &values[i]);
  }
}

void gcMarkRoots(MsVM* vm) {
  for (int32_t i = 0; i < vm->stackTop; i++) {
    gcMarkSlot(vm, &vm->stack[i]);
  }
  // 全局表 map 对象（T015 承载；children 由 markFn 展开键值；msVmRun 前未落堆）
  gcMarkObjField(vm, &vm->globals);
  // T018：开放链 root——link 恒指存储槽（链首字段/前驱 next）：FORWARD 模式经其逐节点重定向（栈槽地址降序不变）
  for (MsObjUpvalue** link = &vm->openUpvalues; *link != NULL;) {
    gcMarkObjField(vm, link);
    link = &(*link)->next;
  }
  msIcMarkRoots(vm);  // T022：IC 缓存值（Shape/Class/方法值）；ms_gc→ms_vm 符号依赖系有意——
  // 静态库符号在最终链接统一解析（上方 msValueObj 同款跨库调用），无需库间接线
  msErrorsMarkRoots(vm);  // T023：异常类缓存 + curExc + 各帧 defers 表（vm/errors.h 同款跨库）
  msModuleRegistryMarkRoots(vm);  // T024：模块注册表（module/module.h 同款跨库；ns 经 markFn 展开）
  msInternMarkRoots(vm);  // T026：intern 表（动态 intern 的 young 串经 root 覆盖；perm 串天然不移动）
}

// 类型 markFn 分发（gc_young.c 扫描驱动与 gcCollectAll drain 共用）：未注册 = 无 children
void gcMarkChildren(MsVM* vm, MsObj* obj) {
  MarkChildrenFn fn = g_markFns[obj->type];
  if (fn != NULL) {
    fn(vm, obj);
  }
}

// 类型 freeFn 分发：死对象（sweep/疏散 from-space 死走）/heapFree 释放前回调
void gcFreeData(MsObj* obj) {
  FreeDataFn freeFn = g_freeFns[obj->type];
  if (freeFn != NULL) {
    freeFn(obj);
  }
}

void gcPinRegister(MsVM* vm, MsObj** pin) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(pin != NULL && *pin != NULL);
  MS_ARRAY_PUSH(heap->pins, heap->pinCount, heap->pinCap, pin);
}

void gcPinUnregister(MsVM* vm, MsObj** pin) {
  GcHeap* heap = vm->heap;
  for (int32_t i = 0; i < heap->pinCount; i++) {
    if (heap->pins[i] == pin) {
      heap->pins[i] = heap->pins[--heap->pinCount];  // swap-pop（表无序）
      return;
    }
  }
  MS_ASSERT(false);  // 未注册指针不可除名（契约）
}

void gcCollectAll(MsVM* vm) {
  GcHeap* heap = vm->heap;
  MS_ASSERT(!heap->collecting);  // markFn 内再分配触发嵌套回收会在 drain/sweep 中途破坏链表（T013+ 扩展点纪律）
  heap->collecting = true;
  gcMarkRoots(vm);
  while (heap->grayCount > 0) {  // 迭代 worklist（灰队列方向；防爆栈）
    MsObj* obj = heap->gray[--heap->grayCount];
    gcMarkChildren(vm, obj);
  }
  MsObj** link = &heap->objects;
  while (*link != NULL) {  // sweep：摘白释放，黑/永久保留
    MsObj* obj = *link;
    if (obj->flags & (MS_OBJ_MARK | MS_OBJ_PERMANENT)) {
      obj->flags &= (ms_u8)~MS_OBJ_MARK;
      link = &obj->next;
      continue;
    }
    *link = obj->next;
    heap->bytes -= obj->size;
    heap->count--;
    FreeDataFn freeFn = g_freeFns[obj->type];
    if (freeFn != NULL) {
      freeFn(obj);  // 白对象释放前先释放对象内独立数据（如 list items）
    }
    if (!msSlabRecycle(heap, obj)) {  // 链表对象兜底判定（arena chunk 不入链表，此分支恒非池类 → 真 free）
      free(obj);
    }
  }
  msSlabSweep(heap);  // T026：arena 死 chunk 回收（slab 对象不挂链表，in-use 位图为枚举面）
  heap->collecting = false;
}

void msVmAllocGuard(MsVM* vm) {
  // 固定阈值无退避：活集贴近阈值时每次分配都触发整堆回收（平方退化）；heapGoal 增长策略归 T026/T027
  if (vm->heap->bytes >= vm->heap->threshold) {
    gcCollectAll(vm);
  }
}
