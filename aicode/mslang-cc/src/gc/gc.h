// 过渡版整堆 STW 标记清除 GC（T012，23-gc.md 过渡形态；分代/并发归 T026/T027）
#ifndef INCLUDE_MS_GC_GC_H_
#define INCLUDE_MS_GC_GC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "obj/obj.h"
#include "vm/vm.h"

// T022 slab 池（22 §9）：固定尺寸池类 free-list；空闲块首字复用作 next
// 池对象存活期入全堆链表（分配/回收双向记账）；仅 sweep 白对象入池
typedef enum {
  MS_SLAB_UPVALUE,    // sizeof(MsObjUpvalue)
  MS_SLAB_BOUND,      // sizeof(MsObjBoundMethod)
  MS_SLAB_ITER,       // sizeof(MsObjIter)
  MS_SLAB_STR_ITER,   // sizeof(MsObjStrIter)
  MS_SLAB_LIST_ITER,  // sizeof(MsObjListIter)
  MS_SLAB_COUNT,
} MsSlabPool;

struct GcBlock;  // old/perm bump block（T026 定义于 gc/gc_old.h；堆内仅需不完整类型）
typedef enum { GC_MARK, GC_FORWARD } GcMode;  // 追踪模式（T026）：标记清除 / 复制转发

typedef struct GcHeap {
  MsObj* objects;    // 全堆链表头（头插）
  size_t bytes;      // 在堆字节数（分配量 - 回收量）
  int32_t count;     // 在堆对象数
  size_t threshold;  // 触发全量回收阈值（MS_GC_HEAP_MAX 或缺省 4G，23-gc §9）
  MsObj** gray;      // 标记 worklist（容量跨次复用；23-gc §4 灰队列方向）
  int32_t grayCount, grayCap;
  bool collecting;   // gcCollectAll 进行中：嵌套重入守卫
  void* slabFree[MS_SLAB_COUNT];  // 池头（块首字 = next 指针）
  // 口径注记：slab 三计数无条件累加（非 MS_VM_STATS 门控）——池操作本已廉价，门控徒增分支
  ms_u64 slabHit[MS_SLAB_COUNT];      // 池弹出复用
  ms_u64 slabMalloc[MS_SLAB_COUNT];   // 池空新块
  ms_u64 slabRecycle[MS_SLAB_COUNT];  // sweep 入池
  bool slabOff;  // T022 调试开关：env MS_SLAB_OFF 非空置位——sweep 不入池（真 free 语义，ASan 跑批用）

  // ---- T026 分代布局 ----
  // young 双半空间（23-gc §1：per-worker 起步 256KB；当前 per-VM）
  ms_u8 *youngA, *youngB;      // 两侧缓冲
  ms_u8 *youngFrom, *youngBump, *youngLimit;  // 活跃侧指针（From=当前分配侧）
  size_t youngSize;            // 单侧字节
  size_t youngBytes;           // 活跃侧已分配字节
  int32_t youngCount;          // 活跃侧对象数
  struct GcBlock *oldBlocks, *oldTail;    // old bump block 链（晋升/large）
  struct GcBlock *permBlocks, *permTail;  // 永久 block 链（Shape/Class/Module/intern 串）
  size_t oldBytes, permBytes;
  int32_t oldCount, permCount;
  size_t slabBytes;            // slab arena 已占字节（oldActive 组成）
  GcMode mode;                 // 追踪模式（gcMarkSlot 分派；MARK=标记清除）
  bool fullEvac;               // FORWARD 模式下是否疏散 old（full GC）
  MsObj*** pins;               // pin 修正表（native/测试跨 GC 持引用重定向）
  int32_t pinCount, pinCap;
  ms_u64 minorCount, majorCount, promotedBytes;
  ms_u64 minorNs[64];          // minor 耗时样本环（µs）
  int minorNsCount;
  size_t heapGoal;             // full 触发目标（上轮存活 × goalRatio）
  double goalRatio;            // MS_GC_GOAL（缺省 2.0）
} GcHeap;

typedef void (*MarkChildrenFn)(MsVM* vm, MsObj* obj);
// markChildren 注册扩展点：每个容器任务为自身类型补标记并同步 GC 单测（任务书 T012 §6）
void gcSetMarkFn(MsObjType type, MarkChildrenFn fn);

typedef void (*FreeDataFn)(MsObj* obj);
// freeFn 注册扩展点：对象被 sweep/heapFree 释放前回调（释放对象内独立分配的数据，如 list items）
void gcSetFreeFn(MsObjType type, FreeDataFn fn);
// 标记入口：root 扫描与已注册 markFn 共用（仅追踪 MS_VAL_OBJ）；仅限收集周期内调用（收集期外置 MARK 不入队会漏扫 children）
// mutator 纪律：C 局部/held MsValue 不是 root——分配新对象前须先把既有引用落栈/全局，防分配-填充窗口期被回收
void gcMarkValue(MsVM* vm, MsValue v);
// 值数组区段标记（T019 协程挂起栈；T028 G 栈扫描复用；仅收集周期内调用）
void gcMarkValueRange(MsVM* vm, const MsValue* values, int32_t count);
// 整堆 STW 标记清除（root = 栈 + 全局表）；保留为 runtime.gc() 全量路径（归 T036）
void gcCollectAll(MsVM* vm);
// 分配点 guard：bytes >= threshold → gcCollectAll（msObjAlloc 调用）
void msVmAllocGuard(MsVM* vm);

void gcHeapInit(GcHeap* heap);  // 阈值解析 MS_GC_HEAP_MAX（十进制字节），缺省 4G（23-gc §9）；MS_GC_YOUNG_KB/MS_GC_GOAL 见 gc.c
void gcHeapFree(GcHeap* heap);  // 释放全部对象（含 permanent）与 worklist
size_t gcHeapBytes(const MsVM* vm);
int32_t gcHeapObjCount(const MsVM* vm);

#endif  // INCLUDE_MS_GC_GC_H_
