// T026 分代 young GC 单测：env 解析 / bump / 复制 / 晋升 / card / 大对象 / OOM / pin / p99
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/card_table.h"
#include "gc/gc.h"
#include "gc/gc_old.h"
#include "obj/obj_func.h"
#include "obj/obj_list.h"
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

TEST(barrierCardMark) {  // 白盒：young 伪对象 + perm 宿主 → 卡置位/幂等/清表；nil 值跳过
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
  msWriteBarrier(&vm, perm, msValueNil());  // 非 OBJ 值：跳过
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, youngFake, msValueObj(youngFake));  // young 宿主：跳过
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, msValueObj(youngFake));  // perm 宿主 + young 值：标卡
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  msWriteBarrier(&vm, perm, msValueObj(youngFake));  // 幂等：同卡重复标不增
  EXPECT_EQ(ctx, 1, (long long)gcCardDirtyCount(h));
  gcCardsClear(h);
  EXPECT_EQ(ctx, 0, (long long)gcCardDirtyCount(h));
  // 区间注册表覆盖：块/arena 各注册一段，gcRangeFind 命中/未命中
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)perm) != NULL);
  MsObj* u = msSlabAlloc(&vm, MS_OBJ_UPVALUE, sizeof(MsObjUpvalue));
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)u) != NULL);
  MsObj* plain = (MsObj*)msObjListNew(&vm);  // 内部仍走 msObjAlloc malloc 路径（Task 6 改路由）
  EXPECT(ctx, gcRangeFind(h, (ms_u8*)plain) == NULL);  // Task 6 路由翻转后此断言反转（young 半空间内）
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
