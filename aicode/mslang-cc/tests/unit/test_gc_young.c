// T026 分代 young GC 单测：env 解析 / bump / 复制 / 晋升 / card / 大对象 / OOM / pin / p99
#include "run_src_drive.h"  // 须首入：_POSIX_C_SOURCE 与脚本执行驱动（runSrcHeapCap，复审 Fix 3 用例）

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/card_table.h"
#include "gc/gc.h"
#include "gc/gc_old.h"
#include "gc/gc_young.h"
#include "obj/obj_class.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/obj_tuple.h"
#include "obj/shape.h"
#include "obj/slab.h"
#include "test_harness.h"

static void setEnv(const char* k, const char* v) {
#ifdef _MSC_VER
  char buf[64];
  snprintf(buf, sizeof(buf), "%s=%s", k, v);
  _putenv(buf);
#else
  setenv(k, v, 1);
#endif
}

TEST(envParams) {  // MS_GC_YOUNG_KB/MS_GC_GOAL/MS_GC_HEAP_MAX 解析、缺省与回落
  // T026 语义迁移：缺省断言须在受控环境下成立——清外部 MS_GC_YOUNG_KB（套件级配置可注入 4KB 等
  // 非缺省值；空值 = 未设置，回落缺省），下文各分支再显式置值
  setEnv("MS_GC_YOUNG_KB", "");
  MsVM vm;
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);  // 默认 256KB
  EXPECT_EQ(ctx, 0, (long long)vm.heap->minorCount);           // 统计零基
  EXPECT_F64_EQ(ctx, 2.0, vm.heap->goalRatio);                 // MS_GC_GOAL 缺省
  EXPECT_EQ(ctx, 4ll * 1024 * 1024 * 1024, (long long)vm.heap->threshold);  // HEAP_MAX 缺省 4G
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "16");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 16 * 1024, (long long)vm.heap->youngSize);
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "bogus");
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);  // 非法回落
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "18014398509481984");  // 2^54 > SIZE_MAX/1024：防 *1024 回绕回落
  msVmInit(&vm);
  EXPECT_EQ(ctx, 256 * 1024, (long long)vm.heap->youngSize);
  msVmFree(&vm);
  setEnv("MS_GC_YOUNG_KB", "");
  setEnv("MS_GC_GOAL", "1.5");
  msVmInit(&vm);
  EXPECT_F64_EQ(ctx, 1.5, vm.heap->goalRatio);  // MS_GC_GOAL 往返
  msVmFree(&vm);
  setEnv("MS_GC_GOAL", "inf");
  msVmInit(&vm);
  EXPECT_F64_EQ(ctx, 2.0, vm.heap->goalRatio);  // inf 拒收回落
  msVmFree(&vm);
  setEnv("MS_GC_GOAL", "");
}

TEST(oldBlockBump) {  // block 内 bump 递增、链式扩块、perm 分离、块可按 size 步进枚举
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObj* a = gcPermAlloc(&vm, MS_OBJ_SHAPE, 64);
  MsObj* b = gcPermAlloc(&vm, MS_OBJ_SHAPE, 64);
  EXPECT(ctx, (char*)b > (char*)a);  // 同块内指针递增
  EXPECT(ctx, a->type == MS_OBJ_SHAPE && (a->flags & MS_OBJ_PERMANENT) != 0);  // perm 头部位
  EXPECT(ctx, gcObjInBlocks(h->permBlocks, a) && gcObjInBlocks(h->permBlocks, b));
  EXPECT_EQ(ctx, 2, (long long)h->permCount);
  EXPECT_EQ(ctx, 2, (long long)h->permBlocks->objCount);
  EXPECT(ctx, h->oldBlocks == NULL);  // old 链未被 perm 分配扰动
  // 块步进枚举协议：base 起按 size（对齐尺寸）步进至 bump
  int walked = 0;
  for (MsObj* o = (MsObj*)h->permBlocks->base; (ms_u8*)o < h->permBlocks->bump;
       o = (MsObj*)((ms_u8*)o + o->size)) {
    walked++;
  }
  EXPECT_EQ(ctx, 2, (long long)walked);
  // 填满首块（128KB 数据区）触发扩块：4096×32 恰满，下次分配链入第二块
  int guard = 0;
  while (h->permBlocks->next == NULL && guard++ < 10000) {
    gcPermAlloc(&vm, MS_OBJ_SHAPE, 4096);
  }
  EXPECT(ctx, h->permBlocks->next != NULL);         // 链式新块
  EXPECT(ctx, h->permTail == h->permBlocks->next);  // 尾指针随链推进
  // old 链独立 bump：16 对齐尺寸入账，不扰动 perm 链
  MsObj* oldObj = gcOldAlloc(&vm, 100);
  EXPECT(ctx, gcObjInBlocks(h->oldBlocks, oldObj));
  EXPECT_EQ(ctx, 112, (long long)oldObj->size);
  EXPECT_EQ(ctx, 1, (long long)h->oldCount);
  EXPECT_EQ(ctx, 1, (long long)h->oldBlocks->objCount);
  // 超 128KB 单块容量：oversize 分支独立成块接尾（bump==limit 单对象占满）
  GcBlock* prevTail = h->oldTail;
  MsObj* huge = gcOldAlloc(&vm, 200 * 1024);
  EXPECT(ctx, gcObjInBlocks(h->oldBlocks, huge));
  EXPECT(ctx, h->oldTail != prevTail && h->oldTail->large);  // 专属大块
  EXPECT_EQ(ctx, 200 * 1024, (long long)huge->size);
  msVmFree(&vm);
}

TEST(largeBlockAlloc) {  // 大对象独立块：单对象成块、挂 old 链、地址不落 young 半空间
  MsVM vm;
  msVmInit(&vm);
  MsObj* big = gcLargeAlloc(&vm, 40 * 1024);  // 40KB > MS_LARGE_OBJ
  EXPECT(ctx, big != NULL);
  EXPECT(ctx, gcObjInBlocks(vm.heap->oldBlocks, big));
  EXPECT(ctx, vm.heap->oldTail != NULL && vm.heap->oldTail->large);
  EXPECT_EQ(ctx, 40 * 1024, (long long)big->size);  // 40KB 已 16 对齐，无损
  EXPECT_EQ(ctx, 1, (long long)vm.heap->oldCount);
  EXPECT_EQ(ctx, 1, (long long)vm.heap->oldTail->objCount);              // 单对象占块
  EXPECT(ctx, vm.heap->oldTail->bump == vm.heap->oldTail->limit);        // 枚举协议一步出块
  EXPECT(ctx, !((ms_u8*)big >= vm.heap->youngFrom && (ms_u8*)big < vm.heap->youngLimit));
  msVmFree(&vm);
}

TEST(slabArena) {  // 池分配来自 arena（old 性质：不在 young 活跃区）、free-list 同址复用
  MsVM vm;
  msVmInit(&vm);
  MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, u != NULL);
  EXPECT(ctx, !gcIsYoung(vm.heap, u));  // slab = old 性质，天然不复制（任务书 T026 §2）
  EXPECT(ctx, gcHeapObjCount(&vm) >= 1);
  EXPECT(ctx, msSlabRecycle(vm.heap, u));  // 入池
  MsObj* u2 = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, u2 == u);  // free-list 命中同址复用
  msVmFree(&vm);
}

TEST(barrierCardMark) {  // 白盒：young 伪对象 + perm 宿主 → 卡置位/幂等/清表；nil 值跳过；屏障执行写入
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  // 手工在 young 活跃区落一个伪对象（Task 6 前 young 无分配者；仅地址语义参与判定）
  MsObj* youngFake = (MsObj*)h->youngBump;
  youngFake->type = MS_OBJ_STRING;
  youngFake->flags = 0;
  youngFake->size = 64;
  h->youngBump += 64;
  MsObj* perm = gcPermAlloc(&vm, MS_OBJ_SHAPE, sizeof(MsShape));
  MsValue slot = msValueNil();
  msWriteBarrier(&vm, perm, &slot, msValueNil());  // 非 OBJ 值：跳过
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, youngFake, &slot, msValueObj(youngFake));  // young 宿主：跳过
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, &slot, msValueObj(youngFake));  // perm 宿主 + young 值：标卡
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, &slot, msValueObj(youngFake));  // 幂等：同卡重复标不增
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  gcCardsClear(h);
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  // 区间注册表覆盖：块/arena 各注册一段，gcRangeFind 命中/未命中
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)perm) != NULL);
  MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)u) != NULL);
  MsObj* plain = (MsObj*)msObjListNew(&vm);  // 默认路由 young bump（分配点不回收；slab/perm/large 之外）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)plain) == NULL);  // young 半空间不入区间注册表（仅 old/perm/slab 宿主注册）
  msVmFree(&vm);
}

// ---- Cheney 复制白盒（T026：直调 gcMinor 的确定性用例；自动触发经安全点，见 test_gc_basic allocGuardAutoTrigger）----

// 测试负载：NULL 行为类型 + magic/child 载荷（test_gc_basic TestNode 同构）
typedef struct TestNode {
  MsObj head;
  MsValue child;
  ms_u64 magic;
} TestNode;

static size_t nodeSize(void) { return (sizeof(TestNode) + 15) & ~(size_t)15; }

static TestNode* youngNode(MsVM* vm, ms_u64 magic) {
  TestNode* n = (TestNode*)gcYoungAlloc(vm, MS_OBJ_ITERATOR, nodeSize());
  n->child = msValueNil();  // MsValue 字段先置 nil（markFn 纪律）
  n->magic = magic;
  return n;
}

// 手工 young ASCII 串（白盒：gcYoungAlloc 直构——绕过路由的确定性放置）
static MsObjString* youngString(MsVM* vm, const char* z, int32_t len) {
  size_t raw = sizeof(MsObjString) + (size_t)len;  // ASCII 无 rune 保留区
  MsObjString* s = (MsObjString*)gcYoungAlloc(vm, MS_OBJ_STRING, (raw + 15) & ~(size_t)15);
  s->hash = 0;
  s->hash64 = 0;
  s->byteLen = (ms_u32)len;
  s->charLen = (ms_u32)len;
  s->isAscii = true;
  s->runeIndex = NULL;
  memcpy(s->bytes, z, (size_t)len);
  return s;
}

static void testMarkNode(MsVM* vm, MsObj* obj) {
  // 覆盖生产 iterMark（注册纪律同 test_gc_basic：TestNode 布局与 MsObjStrIter 不同）
  gcMarkSlot(vm, &((TestNode*)obj)->child);
}

// 手工栈 root（模块帧值栈即整个栈；test_gc_basic stackKeepalive 模式）
static void stackRoot(MsVM* vm, MsValue v) {
  vm->stack = malloc(sizeof(MsValue));
  vm->stackTop = 1;
  vm->stack[0] = v;
}

static void stackUnroot(MsVM* vm) {
  free(vm->stack);
  vm->stack = NULL;
  vm->stackTop = 0;
}

TEST(copyKeepaliveForward) {  // 复制保活：地址迁移、旧头 FORWARDED+next、魔数完好、age1 仍 young
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  GcHeap* h = vm.heap;
  TestNode* n = youngNode(&vm, 0xC0FFEE);
  stackRoot(&vm, msValueObj(&n->head));
  gcMinor(&vm);
  TestNode* moved = (TestNode*)vm.stack[0].as.obj;  // root 槽重取（旧 C 指针随移动失效）
  EXPECT(ctx, (MsObj*)moved != &n->head);
  EXPECT(ctx, (n->head.flags & MS_OBJ_FORWARDED) != 0 && n->head.next == &moved->head);
  EXPECT_EQ(ctx, 0xC0FFEE, (long long)moved->magic);  // 误拷/漏拷即失败（ASan 门禁兜底）
  EXPECT_EQ(ctx, 1, (long long)MS_OBJ_AGE_OF(moved->head.flags));
  EXPECT(ctx, gcIsYoung(h, &moved->head));  // age1 存活者仍居 young（存活 2 次方晋升）
  EXPECT(ctx, h->youngBytes == nodeSize());
  EXPECT_EQ(ctx, 1, (long long)h->youngCount);
  stackUnroot(&vm);
  msVmFree(&vm);
}

TEST(youngCycleCollected) {  // young 环：可达双活；失根双收（追踪式分水岭）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  TestNode* a = youngNode(&vm, 1);
  TestNode* b = youngNode(&vm, 2);
  a->child = msValueObj(&b->head);
  b->child = msValueObj(&a->head);  // A⇄B 环
  stackRoot(&vm, msValueObj(&a->head));
  gcMinor(&vm);
  EXPECT_EQ(ctx, 2, (long long)h->youngCount);  // 环整体存活（BFS 复制终止不死循环）
  stackUnroot(&vm);
  gcMinor(&vm);
  EXPECT_EQ(ctx, 0, (long long)h->youngBytes);  // 失根环整体回收
  EXPECT_EQ(ctx, 0, (long long)h->youngCount);
  msVmFree(&vm);
}

TEST(promoteAfterTwo) {  // 两轮 minor 存活晋升 old：年龄位 2、区间命中、old 计数增长
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  TestNode* n = youngNode(&vm, 7);
  stackRoot(&vm, msValueObj(&n->head));
  gcMinor(&vm);
  MsObj* age1 = vm.stack[0].as.obj;
  EXPECT(ctx, gcIsYoung(h, age1));  // 首轮 age1 仍 young
  gcMinor(&vm);
  MsObj* age2 = vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, age2));  // 次轮 age2 晋升 old
  EXPECT_EQ(ctx, 2, (long long)MS_OBJ_AGE_OF(age2->flags));
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)age2) != NULL);  // 落 old 块（区间注册表命中）
  EXPECT_EQ(ctx, 1, (long long)h->oldCount);
  EXPECT_EQ(ctx, 7, (long long)((TestNode*)age2)->magic);  // root 槽重取后验证载荷
  EXPECT_EQ(ctx, 0, (long long)h->youngCount);  // 活跃侧已空（唯一对象已晋升）
  stackUnroot(&vm);
  msVmFree(&vm);
}

TEST(barrierCrossGen) {  // 跨代引用：old list 持 young 串（屏障标卡）→ minor 后经 list 取回有效
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  // 白盒 old 宿主：真实 old 块内直构 list（路由翻转前 msObjListNew 为 malloc 异路径，无宿主卡）
  size_t listSize16 = (sizeof(MsObjList) + 15) & ~(size_t)15;
  MsObjList* list = (MsObjList*)gcOldAlloc(&vm, listSize16);
  list->head.type = MS_OBJ_LIST;
  list->head.flags = 0;
  list->items = NULL;
  list->count = 0;
  list->cap = 0;
  list->version = 0;
  vm.stack = malloc(sizeof(MsValue) * 2);
  vm.stackTop = 1;
  vm.stack[0] = msValueObj(&list->head);  // root：list 为 old，槽不因 minor 改写
  MsObjString* s = youngString(&vm, "gen", 3);  // 手工 young 串
  vm.stackTop = 2;
  vm.stack[1] = msValueObj(&s->head);  // 暂根（push 写入窗口纪律）
  EXPECT(ctx, msObjListPush(&vm, list, vm.stack[1]));  // 屏障：old 宿主 + young 值 → 标卡
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  vm.stackTop = 1;  // 弃串根：串仅经 old list（脏卡）可达
  gcMinor(&vm);
  MsValue v = msValueNil();
  EXPECT(ctx, msObjListGet(list, 0, &v));  // old list 不动，直取
  MsObjString* s2 = (MsObjString*)v.as.obj;
  EXPECT(ctx, (MsObj*)&s2->head != &s->head);  // 串被复制（转发址）
  EXPECT(ctx, (s->head.flags & MS_OBJ_FORWARDED) != 0 && s->head.next == &s2->head);
  EXPECT(ctx, s2->byteLen == 3 && memcmp(s2->bytes, "gen", 3) == 0);  // 载荷完好
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));  // 粘性卡（I1）：槽仍指 young → 卡保持脏
  vm.stackTop = 0;  // 弃 list 根
  gcMinor(&vm);
  // 第二次存活即晋升（age2）：串经脏卡扫描复制入 old——old 不移动不回收，槽修正后载荷完好
  MsObjString* s3 = (MsObjString*)list->items[0].as.obj;
  EXPECT(ctx, (MsObj*)s3 != &s2->head && !gcIsYoung(h, &s3->head));  // 晋升 old（非 young）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)&s3->head) != NULL);  // old 块区间命中
  EXPECT(ctx, s3->byteLen == 3 && memcmp(s3->bytes, "gen", 3) == 0);
  EXPECT_EQ(ctx, 2, (long long)MS_OBJ_AGE_OF(s3->head.flags));  // 跨两次 minor 的年龄位
  EXPECT_EQ(ctx, 2, (long long)h->oldCount);  // list + 晋升串
  EXPECT_EQ(ctx, 0, (long long)h->youngBytes);  // 活跃侧空（唯一 young 对象已晋升）
  EXPECT(ctx, list->count == 1);  // old 本体 minor 不收且不动（DoD：minor 不收 old）
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

TEST(largeTupleBornOldTracksYoungRefs) {  // T026 回归：大对象（>32KB）诞生即 old——FAM 直填的 young 元素
  // 须经诞生卡纳入下轮 minor 记忆集（旧实现 large 路由不标卡：元素移动后大 tuple 槽即旧址悬垂）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue) * 2);
  vm.stackTop = 2;
  vm.stack[0] = msValueNil();  // 串 root 槽
  vm.stack[1] = msValueNil();  // 大 tuple root 槽
  MsObjString* s = msObjStringNew(&vm, "y", 1);
  EXPECT(ctx, s != NULL);
  int32_t n = (int32_t)(MS_LARGE_OBJ / sizeof(MsValue)) + 16;  // > 2048 元素：FAM 超过 32KB 线
  MsObjTuple* t = msObjTupleNew(&vm, n);
  EXPECT(ctx, t != NULL);
  if (s == NULL || t == NULL) {
    free(vm.stack);
    vm.stack = NULL;
    vm.stackTop = 0;
    msVmFree(&vm);
    return;
  }
  vm.stack[0] = msValueObj(&s->head);
  vm.stack[1] = msValueObj(&t->head);
  EXPECT(ctx, !gcIsYoung(h, &t->head));  // large：独立块单对象，诞生即 old
  for (int32_t i = 0; i < n; i++) {
    t->items[i] = vm.stack[0];  // 构造期直填（不经值屏障）
  }
  gcMinor(&vm);
  MsObjTuple* tNow = (MsObjTuple*)vm.stack[1].as.obj;  // large 不复制：tNow == t
  MsObj* sNow = (MsObj*)vm.stack[0].as.obj;            // 串经 root 复制迁移（sNow != s）
  EXPECT(ctx, tNow == t);
  EXPECT(ctx, sNow != &s->head);
  EXPECT(ctx, tNow->items[0].as.obj == sNow && tNow->items[n - 1].as.obj == sNow);  // 槽随 minor 修正
  vm.stack[0] = msValueNil();  // 弃串 root：串仅经大 tuple（粘性卡）可达 → 再 minor 仍存活并晋升
  gcMinor(&vm);
  MsObj* s2 = ((MsObjTuple*)vm.stack[1].as.obj)->items[0].as.obj;
  EXPECT(ctx, ((MsObj*)sNow)->flags & MS_OBJ_FORWARDED && ((MsObj*)sNow)->next == s2);  // 未漏扫
  EXPECT(ctx, s2->type == MS_OBJ_STRING && !gcIsYoung(h, s2) && MS_OBJ_AGE_OF(s2->flags) == 2);
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

// ---- full 疏散式整堆回收（T026 里程碑 C）----

TEST(fullEvacReclaimsOldGarbage) {  // old 垃圾整释：oldBytes 回落、幸存者换址、FORWARDED 金丝雀、
  MsVM vm;                          // heapGoal 按存活重算（≠ SIZE_MAX）
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue) * 3);
  vm.stackTop = 3;
  vm.stack[0] = msValueNil();  // 幸存者 root 槽
  vm.stack[1] = msValueNil();  // 垃圾制造槽
  vm.stack[2] = msValueNil();  // young 幸存者槽（full 前）
  TestNode* keep = youngNode(&vm, 0xA1);
  vm.stack[0] = msValueObj(&keep->head);
  gcMinor(&vm);
  gcMinor(&vm);  // 两轮存活 → 晋升 old（age2）
  MsObj* keepOld = vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, keepOld) && gcRangeFind(h, (ms_u8*)keepOld) != NULL);
  size_t oldAfterPromo = h->oldBytes;
  EXPECT(ctx, oldAfterPromo > 0);
  for (int i = 0; i < 5; i++) {  // 制造 old 垃圾：逐个 root→晋升→失根
    TestNode* junk = youngNode(&vm, (ms_u64)(0x100 + i));
    vm.stack[1] = msValueObj(&junk->head);
    gcMinor(&vm);
    gcMinor(&vm);
    EXPECT(ctx, !gcIsYoung(h, vm.stack[1].as.obj));
    vm.stack[1] = msValueNil();  // 失根：old 垃圾（旧实现永不回收）
  }
  size_t oldBefore = h->oldBytes;
  EXPECT(ctx, oldBefore > oldAfterPromo);
  TestNode* yng = youngNode(&vm, 0x77);  // young 幸存者（root）：full 全量晋升（promote-all）
  vm.stack[2] = msValueObj(&yng->head);
  gcCollectAll(&vm);
  EXPECT(ctx, h->oldBytes < oldBefore);               // old 垃圾整释（疏散后仅幸存者入账）
  EXPECT(ctx, h->oldBytes >= nodeSize());             // 幸存者在账
  EXPECT(ctx, h->heapGoal != SIZE_MAX);               // pacer 已按存活激活
  EXPECT(ctx, h->heapGoal >= (size_t)((double)h->oldBytes * h->goalRatio));  // 下限即本轮存活口径
  MsObj* keepNow = vm.stack[0].as.obj;                // root 槽重取（疏散换址）
  EXPECT(ctx, keepNow != keepOld);                    // 常规 old 幸存者地址改变（复制疏散）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)keepNow) != NULL);
  EXPECT_EQ(ctx, 0xA1, (long long)((TestNode*)keepNow)->magic);  // 误拷/漏拷即失败
  // old 原件居 dead 链随块释放（post-return 读即 UAF）：其转发正确性经槽修正链自证（上方
  // root 槽即转发结果）；FORWARDED 金丝雀改验 young 原件（半空间不即弃，头可读）
  MsObj* yngNow = vm.stack[2].as.obj;
  EXPECT(ctx, yngNow != &yng->head && !gcIsYoung(h, yngNow));  // promote-all：换址入 old
  EXPECT_EQ(ctx, 0x77, (long long)((TestNode*)yngNow)->magic);
  EXPECT(ctx, (yng->head.flags & MS_OBJ_FORWARDED) != 0 && yng->head.next == yngNow);  // 转发金丝雀
  EXPECT(ctx, !vm.hasError);
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

TEST(largeBlockSurvivalAndFree) {  // 有根大对象：同址存活（块回挂）；失根大对象：整块释放（oldBytes 回落）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue) * 2);
  vm.stackTop = 2;
  vm.stack[0] = msValueNil();
  vm.stack[1] = msValueNil();
  int32_t n = (int32_t)(MS_LARGE_OBJ / sizeof(MsValue)) + 16;  // FAM > 32KB：诞生即大对象独立块
  MsObjTuple* keep = msObjTupleNew(&vm, n);
  MsObjTuple* drop = msObjTupleNew(&vm, n);
  EXPECT(ctx, keep != NULL && drop != NULL);
  if (keep == NULL || drop == NULL) {
    free(vm.stack);
    vm.stack = NULL;
    vm.stackTop = 0;
    msVmFree(&vm);
    return;
  }
  vm.stack[0] = msValueObj(&keep->head);
  vm.stack[1] = msValueObj(&drop->head);
  for (int32_t i = 0; i < n; i++) {  // 载荷直填（构造期不经值屏障）
    keep->items[i] = msValueInt((ms_i64)i);
    drop->items[i] = msValueInt(0);
  }
  size_t before = h->oldBytes;
  EXPECT(ctx, before >= 2 * (size_t)keep->head.size);
  vm.stackTop = 1;  // drop 失根：大对象死面
  gcCollectAll(&vm);
  MsObjTuple* keepNow = (MsObjTuple*)vm.stack[0].as.obj;
  EXPECT(ctx, keepNow == keep);                    // large 幸存不复制：原址（块 live 回挂）
  EXPECT(ctx, h->oldBytes < before);               // 失根大块整释（> 32KB 出账）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)keepNow) != NULL);  // 回挂块区间重登记命中
  EXPECT(ctx, keepNow->items[0].as.i == 0 && keepNow->items[n - 1].as.i == (ms_i64)(n - 1));  // 载荷完好
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

TEST(icKeysStableAcrossFull) {  // perm 路由稳定面：intern 串/Shape/Class 地址跨 full 不变（IC 键契约）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  MsObjString* s = msInternBytes(&vm, "stable", 6);
  MsShape* shape = msShapeNewEmpty(&vm);
  MsObjString* cn = msInternBytes(&vm, "C", 1);
  MsObjClass* klass = cn != NULL ? msObjClassNew(&vm, cn) : NULL;
  EXPECT(ctx, s != NULL && shape != NULL && klass != NULL);
  if (s == NULL || shape == NULL || klass == NULL) {
    msVmFree(&vm);
    return;
  }
  void* sAddr = s;
  void* shapeAddr = shape;
  void* klassAddr = klass;
  void* seedAddr = klass->seed;
  gcCollectAll(&vm);
  EXPECT(ctx, (void*)msInternBytes(&vm, "stable", 6) == sAddr);  // 再 intern 同址（表 ⊆ perm 不动）
  EXPECT(ctx, (void*)klass == klassAddr && (void*)klass->seed == seedAddr);  // perm 不动：原址原指
  EXPECT(ctx, ((MsObj*)shapeAddr)->type == MS_OBJ_SHAPE);  // shape 原址原物（perm 块头未动）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)sAddr) != NULL);       // perm 块区间重登记命中
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)shapeAddr) != NULL);
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)klassAddr) != NULL);
  EXPECT(ctx, klass->seed != NULL && klass->methods != NULL);  // 块内容可读（误释放即堆损坏）
  EXPECT(ctx, s->byteLen == 6 && memcmp(s->bytes, "stable", 6) == 0);
  msVmFree(&vm);
}

TEST(heapGoalTriggersPendingFull) {  // oldActive ≥ heapGoal：guard 置 gcPendingFull → 安全点 full（majorCount 递增）
  setEnv("MS_GC_STRESS", "");  // 受控非 stress（诊断门跳过 gcPendingFull 消费——安全点 full 分支须可达）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcCollectAll(&vm);  // 先行 full：heapGoal 离开 SIZE_MAX（此后手工微阈构造触发线）
  ms_u64 majors = h->majorCount;
  EXPECT(ctx, majors >= 1);
  h->heapGoal = 1024;  // 手工微阈：slab 在用字节越过即触发（构造：full 后重置 pacing 触发线）
  h->gcPendingFull = false;
  int spins = 0;
  while (!h->gcPendingFull && spins++ < 1000) {  // guard 路径分配 old-active（slab chunk 计入）
    MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
    EXPECT(ctx, u != NULL);
    if (u == NULL) {
      break;
    }
  }
  EXPECT(ctx, h->gcPendingFull);  // oldActive（old+slab）≥ heapGoal 经 guard 置位
  EXPECT_EQ(ctx, (long long)majors, (long long)h->majorCount);  // 分配点只记账不回收
  gcSafepoint(&vm);  // 安全点消费：full 执行
  EXPECT_EQ(ctx, (long long)(majors + 1), (long long)h->majorCount);
  EXPECT(ctx, !h->gcPendingFull);
  EXPECT(ctx, !vm.hasError);  // 微阈的是 goal 非 HEAP_MAX：不触 OOM
  msVmFree(&vm);
}

TEST(heapMaxOom) {  // HEAP_MAX 强制：full 后仍超 → 安全点置 OOM 槽（errMsg 可检；里程碑 C 触发口径）
  setEnv("MS_GC_STRESS", "");  // 受控非 stress（stress 诊断门不经安全点 full/OOM）
  setEnv("MS_GC_HEAP_MAX", "65536");
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  vm.stack[0] = msValueNil();
  MsObjList* list = msObjListNew(&vm);  // root：活数据居所
  EXPECT(ctx, list != NULL);
  if (list == NULL) {
    free(vm.stack);
    vm.stack = NULL;
    vm.stackTop = 0;
    setEnv("MS_GC_HEAP_MAX", "");
    msVmFree(&vm);
    return;
  }
  vm.stack[0] = msValueObj(&list->head);
  char buf[16000];
  memset(buf, 'a', sizeof(buf));
  for (int i = 0; i < 8; i++) {  // 有根活数据 ~128KB > 64KB（分配点只记账不回收——全数落堆）
    MsObjString* s = msObjStringNew(&vm, buf, (int32_t)sizeof(buf));
    EXPECT(ctx, s != NULL);
    if (s == NULL) {
      break;
    }
    MsValue sv = msValueObj(&s->head);
    EXPECT(ctx, msObjListPush(&vm, (MsObjList*)vm.stack[0].as.obj, sv));
  }
  EXPECT(ctx, h->gcPendingFull);  // 总量 ≥ 65536 经 guard 置位（活数据不可收）
  gcSafepoint(&vm);               // 安全点：full 后仍超 → OOM 置槽
  EXPECT(ctx, vm.hasError);
  EXPECT(ctx, strstr(vm.errMsg, "out of memory") != NULL);
  EXPECT(ctx, h->majorCount > 0);
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  setEnv("MS_GC_HEAP_MAX", "");
  msVmFree(&vm);
}

TEST(fullKeepsCardsConsistent) {  // full 收尾一致性：清卡归零 + 注册表重建（perm/幸存 old/slab 区间命中）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue) * 8);  // 手工栈带余量（shapeNew 构造窗口 msVmPush 借道）
  vm.stackCap = 8;
  vm.stackTop = 2;
  vm.stack[0] = msValueNil();  // old 幸存者槽
  vm.stack[1] = msValueNil();  // slab chunk 槽
  TestNode* survivor = youngNode(&vm, 9);
  vm.stack[0] = msValueObj(&survivor->head);
  gcMinor(&vm);
  gcMinor(&vm);  // 晋升 old（full 后疏散换址）
  MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, u != NULL);
  if (u != NULL) {
    ((MsObjUpvalue*)u)->next = NULL;
    ((MsObjUpvalue*)u)->location = NULL;  // 闭合语义外直构：location 空判（markFn 纪律）
    ((MsObjUpvalue*)u)->closed = msValueNil();
    vm.stack[1] = msValueObj(u);
  }
  MsObjString* permKey = msInternBytes(&vm, "card", 4);
  MsShape* permHost = msShapeNewEmpty(&vm);  // perm 宿主（白盒：置脏一张卡验证 full 清卡）
  MsObjString* youngVal = youngString(&vm, "v", 1);
  EXPECT(ctx, permKey != NULL && permHost != NULL);
  MsValue cardSlot = msValueNil();
  msWriteBarrier(&vm, &permHost->head, &cardSlot, msValueObj(&youngVal->head));  // perm 宿主持 young 值 → 标卡
  EXPECT(ctx, gcCardDirtyCount(h) >= 1);
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));                    // 清卡归零
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)permKey) != NULL);                 // perm 重登记
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)vm.stack[0].as.obj) != NULL);      // 疏散幸存 old 重登记
  if (u != NULL) {
    EXPECT(ctx, gcRangeFind(h, (ms_u8*)vm.stack[1].as.obj) != NULL);    // slab arena 重登记（槽不变址）
    EXPECT(ctx, vm.stack[1].as.obj == u);
  }
  EXPECT_EQ(ctx, 9, (long long)((TestNode*)vm.stack[0].as.obj)->magic);  // 幸存者载荷完好
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

// ---- 复审修正回归（里程碑 C review）----

TEST(largeSurvivesOneFullNotTwo) {  // 复审 Fix 1：large 块 live 位跨 full 残留 → 死块被无条件
  MsVM vm;                          // 回挂（≥32KB 永久泄漏 + freeFn 永不执行）；回挂时须复位
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  vm.stack[0] = msValueNil();
  int32_t n = (int32_t)(MS_LARGE_OBJ / sizeof(MsValue)) + 16;  // FAM > 32KB：独立 large 块
  MsObjTuple* big = msObjTupleNew(&vm, n);
  EXPECT(ctx, big != NULL);
  if (big == NULL) {
    free(vm.stack);
    vm.stack = NULL;
    vm.stackTop = 0;
    msVmFree(&vm);
    return;
  }
  vm.stack[0] = msValueObj(&big->head);
  gcCollectAll(&vm);  // full #1：有根 → live 置位 → 原址回挂（回挂点复位 live）
  EXPECT(ctx, vm.stack[0].as.obj == &big->head);  // 原址存活（large 不复制）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)big) != NULL);
  size_t afterFirst = h->oldBytes;
  EXPECT(ctx, afterFirst >= (size_t)big->head.size);
  vm.stackTop = 0;      // 失根：large 死面
  size_t bigSize = big->head.size;  // 先存尺寸（full 后原块释放：旧址读即 UAF）
  gcCollectAll(&vm);    // full #2：残留 live 位即无条件回挂泄漏（复位后正确整释）
  EXPECT_EQ(ctx, 2, (long long)h->majorCount);
  EXPECT(ctx, afterFirst - h->oldBytes >= bigSize);       // 至少让出大块尺寸
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)big) == NULL);  // 注册表重建后旧地址未命中（勿解引用：块已释放）
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

TEST(permBitOldChainEvacuates) {  // 复审 Fix 2：PERMANENT 位而居 old 链（非 perm 链）——full 疏散
  MsVM vm;                       // 复制随槽重定向（旧缺陷：MARK 锁存 + 块整释 → 槽悬垂）；失根即死
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  GcHeap* h = vm.heap;
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  TestNode* node = youngNode(&vm, 0x5EED);
  node->head.flags |= MS_OBJ_PERMANENT;  // 测试直构：PERMANENT 位 + （随后）old 链居所
  vm.stack[0] = msValueObj(&node->head);
  gcMinor(&vm);
  gcMinor(&vm);  // 两轮存活晋升 old：PERMANENT 位经 gcCopyOf 携带（obj.h 契约）
  MsObj* oldAddr = vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, oldAddr));                       // 居 old 链
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)oldAddr) != NULL);
  EXPECT(ctx, oldAddr->flags & MS_OBJ_PERMANENT);            // 位仍在（非 perm 链居所）
  gcCollectAll(&vm);  // 有根：门控分支——疏散复制（非锁存不动）
  MsObj* evac = vm.stack[0].as.obj;  // root 槽重取
  EXPECT(ctx, evac != oldAddr);                             // 换址（疏散，非 MARK 锁存）
  EXPECT(ctx, evac->flags & MS_OBJ_PERMANENT);              // 位跨疏散携带
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)evac) != NULL);        // 新址 old 块（勿读 oldAddr：死链已释放）
  EXPECT_EQ(ctx, 0x5EED, (long long)((TestNode*)evac)->magic);
  vm.stackTop = 0;  // 失根：保身仅限 from-space（young）——old 链死面无此优待
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);  // 回收（残留即泄漏）
  EXPECT_EQ(ctx, 0, (long long)h->oldBytes);
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

TEST(safepointOomSyncsErrLine) {  // 复审 Fix 3：回边安全点 OOM 置槽——errLine/frame->ip 同步块
  //（vm.c OP_JMP 反向 + OP_FOR_ITER 入口）有覆盖：活数据增长越过 MS_GC_HEAP_MAX → full 后
  // 仍超 → 回边处置错误槽；errLine 须为回边行（旧缺口：滞留 -1）
  char saved[64];  // 先拷再改：_putenv 可使既有 getenv 指针失效（MSVC CRT 契约）
  const char* stress = getenv("MS_GC_STRESS");
  snprintf(saved, sizeof(saved), "%s", stress != NULL ? stress : "");
  setEnv("MS_GC_STRESS", "");  // 受控非 stress：安全点 full/OOM 分支须可达（stress 诊断门绕行）
  RunResult r = runSrcHeapCap("var a = []\nfor i in range(100000) {\n    a.append(str(i) * 64)\n}\n", "262144");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "out of memory") != NULL);
  EXPECT(ctx, r.errLine > 0);  // 回边行已同步（缺同步即 -1 / 陈旧值）
  free(r.out);
  setEnv("MS_GC_STRESS", saved);  // env 卫生：还原套件注入
}

TEST(statsLinesShape) {  // Task 7：GC 统计形态——minor 计数/晋升字节口径/分位单调（数据面；打印面归 Task 8）
  // 堆统计字段非 MS_VM_STATS 门控（gc.h 无条件存在），用例不随编译开关消失；
  // MS_VM_STATS 门控的 stderr 报表由 Task 8 fixture young_churn 的 .err 针串端到端覆盖
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  for (int round = 0; round < 4; round++) {  // 分轮搅动：50×48B < 4KB 最小 nursery（4KB 压测套件配置安全）
    for (int i = 0; i < 50; i++) {
      (void)youngNode(&vm, (ms_u64)(0x1000 + i));  // 无 root：死对象，minor 即回收
    }
    gcMinor(&vm);
  }
  EXPECT(ctx, h->minorCount > 0);
  EXPECT(ctx, h->minorCount >= 4);  // 4 轮显式 gcMinor（每轮 <4KB 不触发自动 minor）：计数即语义
  if (h->minorNsCount > 0) {
    EXPECT(ctx, gcMinorPercentile(h, 0.5) <= gcMinorPercentile(h, 0.99));  // 分位单调（排序保证）
    EXPECT(ctx, gcMinorPercentile(h, 0.99) < 100000);  // P99 宽裕量（100ms）：防退化闸——
    // 1ms 目标（任务书 §4，256KB 上限）由 gc: minor p50/p99 统计行实测输出佐证（Debug/ASan 时值非基准）
  }
  msVmFree(&vm);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      envParams,
      oldBlockBump,
      largeBlockAlloc,
      slabArena,
      barrierCardMark,
      copyKeepaliveForward,
      youngCycleCollected,
      promoteAfterTwo,
      barrierCrossGen,
      largeTupleBornOldTracksYoungRefs,
      fullEvacReclaimsOldGarbage,
      largeBlockSurvivalAndFree,
      icKeysStableAcrossFull,
      heapGoalTriggersPendingFull,
      heapMaxOom,
      fullKeepsCardsConsistent,
      largeSurvivesOneFullNotTwo,
      permBitOldChainEvacuates,
      safepointOomSyncsErrLine,
      statsLinesShape,
  };
  int total = (int)(sizeof(tests) / sizeof(tests[0]));
  for (int i = 0; i < total; i++) {
    if (only < 0 || only == i) {
      tests[i](&ctx);
    }
  }
  if (ctx.failures == 0) {
    printf("all tests passed\n");
  }
  return ctx.failures == 0 ? 0 : 1;
}
