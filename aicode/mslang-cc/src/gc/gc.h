// GC 核心（T026）：GcHeap 堆布局（young 双半空间/old-perm 块/slab arena/卡表/灰队/pin）+
// 追踪与触发契约声明（gcMarkSlot 分派、msWriteBarrier、msVmAllocGuard 记账、gcSafepoint 回边回收）；
// minor/full 实装见 gc/gc_young.c，分配器见 gc/gc_old.c
#ifndef INCLUDE_MS_GC_GC_H_
#define INCLUDE_MS_GC_GC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "plat/plat_atomic.h"

#include "obj/obj.h"
#include "vm/vm.h"

// T022 slab 池（22 §9 → T026 arena 化）：固定尺寸池类 free-list；空闲块首字复用作 next
// 池对象居 arena 定长 chunk（old 性质，不挂全堆链表）；死 chunk 仅经 sweep 入池
typedef enum {
  MS_SLAB_UPVALUE,    // sizeof(MsObjUpvalue)
  MS_SLAB_BOUND,      // sizeof(MsObjBoundMethod)
  MS_SLAB_ITER,       // sizeof(MsObjIter)
  MS_SLAB_STR_ITER,   // sizeof(MsObjStrIter)
  MS_SLAB_LIST_ITER,  // sizeof(MsObjListIter)
  MS_SLAB_WEAKREF,    // sizeof(MsObjWeak)
  MS_SLAB_COUNT,
} MsSlabPool;

#define MS_SLAB_ARENA (64u * 1024u)  // arena 目标容量（T026，23-gc §1）；chunk 数 = 容量 / 定长尺寸

#define MS_GC_FULL_FLOOR (16u * 1024u * 1024u)  // 首轮 pacer 基线：防 old 垃圾在首个 full 前无界增长

// slab arena（T026，22 §9 + 23-gc §1）：池类定长 chunk 数组；in-use 位图供 minor 脏卡扫描
// 排除死 chunk 与 full 回收判定；arena 整体视为 old 性质（不复制）
typedef struct GcSlabArena {
  struct GcSlabArena* next;
  ms_u8* inUse;        // 每 chunk 1 位（chunkCount 位）
  int32_t chunkCount;  // arena 容量（定长 chunk）
  int32_t usedCount;   // 在用 chunk 数（bump + 未回收）
  int32_t bumpIdx;     // bump 游标：以下为已发 chunk；回收洞仅经 free-list 复用，不再 bump
  ms_u64 seq;          // 创建序号（本周期清扫范围快照的判据）
  ms_u64 sweptCycle;   // 最近清扫所属周期号（slab 诞生色判据）
  ms_u8 cards[16];     // card 脏位图（T026，23-gc §5）：64KB/512B = 128 卡 = 16B；Task 6 minor 扫描消费
  // 数据区紧随：chunks[chunkCount]，每块 slabChunk[pool] 字节
} GcSlabArena;

struct GcBlock;  // old/perm bump block（T026 定义于 gc/gc_old.h；堆内仅需不完整类型）
struct GcRange;  // 地址区间注册表项（T026 定义于 gc/card_table.h；堆内仅需不完整类型）
typedef enum { GC_MARK, GC_FORWARD } GcMode;  // 追踪模式（T026）：标记清除 / 复制转发

typedef struct GcHeap {
  size_t threshold;  // 触发全量回收阈值（MS_GC_HEAP_MAX 或缺省 4G，23-gc §9）
  MsObj** gray;      // 标记 worklist（容量跨次复用；23-gc §4 灰队列方向；FORWARD 期兼作扫描队列）
  int32_t grayCount, grayCap;
  bool collecting;   // gcCollectAll/gcMinor 进行中：嵌套重入守卫
  void* slabFree[MS_SLAB_COUNT];  // 池头（块首字 = next 指针）
  // 口径注记：slab 三计数无条件累加（非 MS_VM_STATS 门控）——池操作本已廉价，门控徒增分支
  ms_u64 slabHit[MS_SLAB_COUNT];      // 池弹出复用
  ms_u64 slabMalloc[MS_SLAB_COUNT];   // 池空新块
  ms_u64 slabRecycle[MS_SLAB_COUNT];  // sweep 入池
  bool slabOff;  // 调试开关：env MS_SLAB_OFF 非空置位——不入池（chunk 滞留 arena 待 heapFree 兜底）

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
  GcSlabArena* slabArena[MS_SLAB_COUNT];      // arena 链头（pool 维度；池 chunk 所居，old 性质）
  GcSlabArena* slabArenaTail[MS_SLAB_COUNT];  // arena 尾（bump 追加侧）
  size_t slabChunk[MS_SLAB_COUNT];            // 定长 chunk 尺寸（= 池类 sizeof；gcSlabInit 填充）
  size_t slabBytes;                          // slab arena 在用字节（oldActive 组成；回收对称递减）
  int32_t slabCount;                         // slab 在用 chunk 数（gcHeapObjCount 组成）
  GcMode mode;                 // 追踪模式（gcMarkSlot 分派；MARK=标记清除）
  struct GcRange* ranges;      // 地址区间注册表（T026 Task 5：块/arena 创建登记；gc/card_table.h 定义）
  int32_t rangeCount, rangeCap;
  MsObj*** pins;               // pin 修正表（native/测试跨 GC 持引用重定向）
  int32_t pinCount, pinCap;
  ms_u8 *toBase, *toBump, *toLimit;  // Cheney to-space 游标（收集期有效；base=目标半空间基址）
  int32_t toCount;             // 本轮复制入 to-space 的对象数（交换后即 youngCount）
  MsObj* cardScanOwner;        // 当前扫描宿主（粘性卡判定；root 阶段与 young 副本扫描恒 NULL）
  MsObj** sticky;              // 粘性卡宿主向量（minor 收尾清卡后重标；容量跨次复用）
  int32_t stickyCount, stickyCap;
  ms_u64 minorCount, majorCount, promotedBytes;
  ms_u64 minorNs[64];          // minor 耗时样本环（环内样本单位 µs）
  int32_t minorNsCount;
  ms_u64 majorNs;              // full 单次耗时累计：STW#1 + STW#2，打印时 /1000 化 µs（单位 ns）——统计输出归 Task 7 per spec §5
  size_t heapGoal;             // major 触发目标：初值 = fullFloor；每轮 finalize 按 max(存活 × goalRatio, fullFloor) 重算
  double goalRatio;            // MS_GC_GOAL（缺省 2.0）
  bool stress;                 // 诊断开关：env MS_GC_STRESS——安全点强制 minor + 失效 from-space 载荷投毒
  bool gcPending;              // young 溢出待收（分配点不回收：置位后由最近安全点 gcSafepoint 执行 minor）
  bool gcPendingFull;          // HEAP_MAX/heapGoal 待处理（安全点处 full；仍超即 OOM）
  // ---- T027 并发标记-清扫（old 区 major；spec §2 §6 §7 §10）----
  PlatAtomic phase;           // GcPhase；锁外读仅作屏障快路径/触发判定，写者持 GC 锁
  struct GcConcurrent* conc;  // GC 锁/条件变量/线程/灰队列（gc/gc_mark.h；首次 major 惰性分配，NULL = 从未启动）
  size_t oldFree;             // old 块 free-list 空闲字节：oldActive = oldBytes − oldFree + slabBytes
  size_t fullFloor;           // 首轮 pacer 下限（MS_GC_FULL_FLOOR；缺省 MS_GC_FULL_FLOOR）
  bool forceGc;               // 诊断开关：env MS_FORCE_GC——每安全点强制 full
  bool gcThreadOff;           // GC 线程停用：mutator 自行标记（单测确定性 / 线程创建失败降级）
  struct GcBlock *partialBlocks;                              // 有空闲段的已清扫块链（nextPartial）
  // 封口守卫（gcSealTailResidual 的 tail == sweepTail 判定）的依据：游标非空期间 oldTail 只能是 sweepTail 或快照后新块——
  // 尾块回退（sweepLarge）仅发生在处理 sweepTail 的那一步且同时清空游标
  struct GcBlock *sweepTail, *sweepCursor, *sweepPrev, *sweepPermCursor;  // 清扫快照与游标
  struct GcSlabArena* sweepArena;                             // slab 清扫游标（配合 sweepPool）
  ms_u8* sweepEnd;            // 尾块清扫上界（STW#2 时的 bump：之后分配的对象不被扫到）
  struct GcBlock** releasedBlocks;  // 待释放块表（死 large / 整块空闲常规块；finalize 释放——清扫器不改写区间注册表）
  int32_t releasedCount, releasedCap;
  int32_t sweepPool;          // slab 清扫游标（池下标）
  ms_u64 cycleNo;             // 周期号（slab arena sweptCycle 判据）
  ms_u64 slabSeq;             // slab arena 序号发号器（arenaNew）
  ms_u64 sweepArenaEnd[MS_SLAB_COUNT];  // 各池本周期清扫范围快照：seq ≤ 此值的 arena 被清扫
  ms_u64 stw1Ns[64];          // STW#1 耗时样本环（环内样本单位 µs）
  int32_t stw1Count;
  ms_u64 stw2Ns[64];          // STW#2 耗时样本环（环内样本单位 µs）
  int32_t stw2Count;
  ms_u64 assistCount, assistNs, assistBytes;  // mutator assist 次数 / 累计耗时 ns / 累计扫描字节
  ms_u64 sweepNs;             // 清扫累计耗时（ns）
  ms_u64 sweepStartNs;        // 本周期清扫起点（STW#2 末）
  ms_u64 majorLiveBytes;      // 最近周期finalize 时 old 存活（oldBytes − oldFree + slabBytes）
  ms_u64 guardedSeals;        // 测试观测：封口"尚待清扫的快照尾块"的次数（守卫拦下入链）；累计跨周期（不在 gcSweepBegin 重置）
  // ---- T027 handle 注册表（gc/handles.h）：C API 稳定根槽（槽 + 空位栈）----
  // 仅 mutator 读写：gcMarkRoots 的调用者全在 mutator 线程（STW#1/STW#2/assist/minor：持 GC 锁或无并发基础设施），
  // GC 线程从不读 roots——注册/解除无需 GC 锁
  MsValue* handles;           // root 槽数组（稳定索引；FORWARD 模式原地修正为转发址）
  int32_t handleCount, handleCap;
  int32_t* handleFree;        // 空位索引栈（LIFO：解除的槽优先再发）
  int32_t handleFreeCount, handleFreeCap;
} GcHeap;

// T027 major 周期阶段（spec §2）：OFF → STW#1 → MARKING → STW#2 → SWEEPING → SWEEP_DONE → OFF
typedef enum { GC_PHASE_OFF = 0, GC_PHASE_MARKING, GC_PHASE_SWEEPING, GC_PHASE_SWEEP_DONE } GcPhase;

static inline GcPhase gcPhaseLoad(const GcHeap* heap) {
  return (GcPhase)platAtomicLoad(&heap->phase, memory_order_acquire);
}
static inline bool gcIsMarking(const GcHeap* heap) { return gcPhaseLoad(heap) == GC_PHASE_MARKING; }

// old 侧诞生色（spec §5）：MARKING 期诞生即黑且本周期不扫描（构造直填豁免）；其余白
static inline ms_u8 gcBornFlags(const GcHeap* heap) {
  return heap->conc != NULL && gcIsMarking(heap) ? MS_OBJ_MARK : 0;
}

// young 活跃半空间判定（T026，22 §2）：slab/old/large/perm 对象恒 false——天然免复制
static inline bool gcIsYoung(const GcHeap* heap, const MsObj* obj) {
  return (const ms_u8*)obj >= heap->youngFrom && (const ms_u8*)obj < heap->youngLimit;
}

// young 任一侧半空间判定（T026）：收集期 to-space 副本不在 [youngFrom,youngLimit) 内——
// 粘性卡判定须认双侧（槽仍指 young 即需保脏卡），交换后与 gcIsYoung 等价
static inline bool gcYoungSide(const GcHeap* heap, const MsObj* obj) {
  return ((const ms_u8*)obj >= heap->youngA && (const ms_u8*)obj < heap->youngA + heap->youngSize) ||
         ((const ms_u8*)obj >= heap->youngB && (const ms_u8*)obj < heap->youngB + heap->youngSize);
}

// 卡置位（T026，23-gc §5）：host 所在 old/perm 块或 slab arena 的对应脏卡；实现见 gc/card_table.c
void gcCardMark(GcHeap* heap, const MsObj* host);

// T026 标卡规则（值屏障公共面）：newVal 为 young 且宿主非 young → 标宿主卡。
// 区间注册表仅由 mutator 改写（清扫器的除名推迟到 finalize），故锁内锁外皆可调用
static inline void gcCardMarkIfCross(GcHeap* h, MsObj* host, MsValue newVal) {
  if (newVal.kind == MS_VAL_OBJ && host != NULL && h->mode == GC_MARK &&
      gcIsYoung(h, newVal.as.obj) && !gcIsYoung(h, host)) {
    gcCardMark(h, host);
  }
}

// 混合写屏障慢路径（实装见 gc/gc_mark.c）：屏障执行写入——写入与 GC 线程扫描互斥，消除多字 MsValue
//（kind 4B 按位原子 + union 载荷；读方先查 kind 后解引用）的撕裂读
void gcWriteBarrierSlow(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal);
void gcWriteBarrierRemoveSlow(MsVM* vm, MsValue* slot);
// 结构性变更（realloc/memmove/清零等）与 GC 扫描互斥：并发基础设施存在（heap->conc != NULL）即持 GC 锁。
// 加/解锁对同一稳定谓词求值（conc 仅在首次 major 置位、heapFree 清除），故无需回传加锁状态——
// 不存在"丢弃返回值 → 永久持锁"的误用类（MSVC 的 C 模式无法对丢弃返回值做编译期强制）。
// 代价：首次 major 之后阶段 OFF 时也取一次锁——GC 线程此时休眠，为无竞争锁；Push/Set/Put 单槽写不经本锁。
// 纪律：锁区间内只做内存结构变更（无分配/无安全点），conc 在区间内无翻转窗口
void gcWriteBarrierLock(MsVM* vm);
void gcWriteBarrierUnlock(MsVM* vm);

// 混合写屏障（T027，23-gc §4；spec §4）：执行写入 *slot = newVal，调用方不得另行写 *slot。
// MARKING 期：shade(旧值)（Yuasa 删除）+ shade(新值)（Dijkstra 插入）后写入；其余阶段沿用 T026 标卡
static inline void msWriteBarrier(MsVM* vm, MsObj* host, MsValue* slot, MsValue newVal) {
  GcHeap* h = vm->heap;
  if (h->conc != NULL && gcIsMarking(h)) {
    gcWriteBarrierSlow(vm, host, slot, newVal);
    return;
  }
  *slot = newVal;
  gcCardMarkIfCross(h, host, newVal);
}

// 删除屏障（spec §4）：槽即将脱离扫描面（count--/墓碑/clear）时对其旧值调用——MARKING 期 shade(旧值) 防失联。
// 协议：先把旧值拷入局部（或在结构变更前对仍在位的槽调用）→ 结构变更 → 对旧值置色（置色在锁区间外进行：
// 区间内只做结构变更）。置色晚于断链是安全的：清扫须待 mutator 停在回边安全点，而调用点处于 C 直线段中
static inline void gcWriteBarrierRemove(MsVM* vm, MsValue* slot) {
  GcHeap* h = vm->heap;
  if (h->conc != NULL && slot->kind == MS_VAL_OBJ && gcIsMarking(h)) {
    gcWriteBarrierRemoveSlow(vm, slot);
  }
}

typedef void (*MarkChildrenFn)(MsVM* vm, MsObj* obj);
// markChildren 注册扩展点：每个容器任务为自身类型补标记并同步 GC 单测（任务书 T012 §6）
void gcSetMarkFn(MsObjType type, MarkChildrenFn fn);

typedef void (*FreeDataFn)(MsObj* obj);
// freeFn 注册扩展点：对象被 sweep/heapFree 释放前回调（释放对象内独立分配的数据，如 list items）
void gcSetFreeFn(MsObjType type, FreeDataFn fn);
// 模式分派追踪入口（T026）：MARK=标记清除（T027：major 周期 MARKING 期置色入并发灰队列）；FORWARD=槽修正（gcForwardSlot）
// 标记入口：root 扫描与已注册 markFn 共用（仅追踪 MS_VAL_OBJ）；仅限收集周期内调用（无 major 周期时 MARK 模式不置色）
// mutator 纪律：C 局部/held MsValue 不是 root——分配新对象前须先把既有引用落栈/全局，防分配-填充窗口期被回收
// slot 为引用居所（栈槽/字段槽/表槽）——FORWARD 模式下原地改写为转发地址
void gcMarkSlot(MsVM* vm, MsValue* slot);
// 值语义兼容壳（转发 gcMarkSlot）：值语义只读用途（当前 src 内零调用，保留 C 局部值/T028 场景）；FORWARD 模式不可用
void gcMarkValue(MsVM* vm, MsValue v);
// 裸对象指针字段追踪（slot-idiom）：包装为 MsValue 槽追踪后回写（MARK 原值写回；FORWARD 随副本重定向；NULL 直跳）
// 字段为任意类型 T*：经 memcpy 读写，免 (MsObj**) 强转别名 UB
void gcMarkObjField(MsVM* vm, void* field);
// Cheney 槽修正（T026 Task 6 实装；gc_young.c 定义——mode 恒 GC_MARK 时不可达）
void gcForwardSlot(MsVM* vm, MsValue* slot);
// 值数组区段逐槽标记（T027：gcMarkRoots 经此扫描 handle 注册表；T019 协程挂起栈历史面 / T028 G 栈扫描预留；FORWARD 原地改写故去 const）
void gcMarkValueRange(MsVM* vm, MsValue* values, int32_t count);
// root 集扫描（栈[0,stackTop)/globals/开放 upvalue 链/IC/异常/模块注册表/intern 表/handle 注册表（T027））
void gcMarkRoots(MsVM* vm);
// 类型 markFn 分发（未注册 = 无 children；gc_young.c 扫描驱动与 gcCollectAll 共用）
void gcMarkChildren(MsVM* vm, MsObj* obj);
// 类型 freeFn 分发（未注册 = 无独立数据；死对象/heapFree 释放前回调）
void gcFreeData(MsObj* obj);
// pin 修正表（T026，23-gc §2）：跨 GC 持引用的 C 槽位注册，收集尾按转发指针重定向；
// pins 非 root——对象存活性须另行保证（栈/全局/容器可达）
void gcPinRegister(MsVM* vm, MsObj** pin);
void gcPinUnregister(MsVM* vm, MsObj** pin);
// 整堆回收（T027 起：gcMinor + 同步标记-清扫 major 周期；gc/gc_young.c 定义）；runtime.gc() 全量路径归 T036
void gcCollectAll(MsVM* vm);
// 分配点 guard（msObjAlloc/msObjAllocPerm/msSlabAlloc 入口调；2026-11-24 裁决）：总量（空闲段不计）≥ HEAP_MAX
// 或阶段 OFF 且 oldActive（old+slab）≥ heapGoal → 仅置 gcPendingFull——分配点只记账不回收（C 调用方跨窗口
// 持裸指针），由最近回边安全点 gcSafepoint 处置：超 HEAP_MAX 则同步 full，full 后总量仍 ≥ HEAP_MAX 即在该处
// 置 OOM 错误槽；否则启动 major 周期（STW#1）。恒返回 false：guard 非 OOM 置槽点
//（返回值保留给未来分配点即时失败）；未超限时不干预分配（与既有无关错误槽解耦，legacy 语义）
bool msVmAllocGuard(MsVM* vm);
// 安全点（T027 触发裁决，spec §6）：仅 VM 回边（反向 JMP / FOR_ITER 入口）调用——此处无跨操作码裸指针存活。
// 顺序：MS_GC_STRESS 诊断门（仅 minor）→ MS_FORCE_GC 强制 full → SWEEP_DONE finalize → MARKING 握手（STW#2）/ assist
// → gcPendingFull 处置（总量 ≥ HEAP_MAX：同步 full + OOM 判定；否则复核 oldActive ≥ heapGoal 通过才 STW#1）
// → gcPending（young 溢出待收）或 young ≥ 7/8：minor。分配点自身永不回收
void gcSafepoint(MsVM* vm);

void gcHeapInit(GcHeap* heap);  // 阈值解析 MS_GC_HEAP_MAX（十进制字节），缺省 4G（23-gc §9）；MS_GC_YOUNG_KB/MS_GC_GOAL 见 gc.c
void gcHeapFree(GcHeap* heap);  // 释放全部对象（含 permanent）与 worklist
size_t gcHeapBytes(const MsVM* vm);    // 总字节 = young + old + perm + slab 四计数汇总
int32_t gcHeapObjCount(const MsVM* vm);  // 总对象数 = young + old + perm + slab 四计数汇总

#endif  // INCLUDE_MS_GC_GC_H_
