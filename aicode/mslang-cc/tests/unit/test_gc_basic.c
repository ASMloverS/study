// T012：堆/GC 单测（docs/tasks/T012 §5.1）
// T026 语义迁移：分配路由 young 半空间、gcCollectAll 移动对象——回收后经 root 槽/pin 重取
// 指针再解引用（spec §8：不再持旧 C 指针跨回收）；断言强度保持（对象数/字节/金丝雀同构）
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "obj/obj.h"
#include "obj/obj_list.h"
#include "obj/obj_map.h"
#include "obj/obj_string.h"
#include "test_harness.h"
#include "vm/vm.h"

// 测试负载：NULL 行为类型 + magic 载荷（链式引用用 child；MS_OBJ_ITERATOR 行为归 T017）
typedef struct TestNode {
  MsObj head;
  MsValue child;
  ms_u64 magic;
} TestNode;

static TestNode* allocNode(MsVM* vm, ms_u64 magic) {
  TestNode* n = (TestNode*)msObjAlloc(vm, MS_OBJ_ITERATOR, sizeof(TestNode));
  n->child = msValueNil();
  n->magic = magic;
  return n;
}

static void testMarkNode(MsVM* vm, MsObj* obj) {
  // 标记 TestNode.child（容器任务 markFn 同构）
  // 注册纪律：g_markFns 为进程级表，msVmInit 已注册生产 string 迭代器 mark（MS_OBJ_ITERATOR）——
  // 分配该类型的用例须在 msVmInit 之后自行覆盖注册（TestNode 布局与 MsObjStrIter 不同，误用生产 mark 即类型混淆）；
  // 负载分配时必须初始化全部 MsValue 字段（allocNode 置 nil）
  gcMarkSlot(vm, &((TestNode*)obj)->child);
}

TEST(allocAndStats) {
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  EXPECT_EQ(ctx, 0, gcHeapObjCount(&vm));
  EXPECT_EQ(ctx, 0, gcHeapBytes(&vm));
  TestNode* a = allocNode(&vm, 1);
  TestNode* b = allocNode(&vm, 2);
  EXPECT(ctx, a != NULL && b != NULL);
  EXPECT_EQ(ctx, 2, gcHeapObjCount(&vm));
  EXPECT_EQ(ctx, 2 * (long long)((sizeof(TestNode) + 15) & ~(size_t)15), (long long)gcHeapBytes(&vm));  // T026：16 对齐占位口径
  EXPECT_EQ(ctx, MS_OBJ_ITERATOR, (MsObjType)a->head.type);
  EXPECT_EQ(ctx, 0, a->head.flags);
  EXPECT(ctx, gcIsYoung(vm.heap, &a->head) && gcIsYoung(vm.heap, &b->head));  // T026：默认路由 young bump
  EXPECT(ctx, (char*)b > (char*)a);  // 同半空间内地址递增
  msVmFree(&vm);
}

TEST(heapFreeReleasesAll) {  // vmFree 全释放（泄漏由 ASan 门禁验证）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  for (int i = 0; i < 100; i++) {
    EXPECT(ctx, allocNode(&vm, (ms_u64)i) != NULL);
  }
  EXPECT_EQ(ctx, 100, gcHeapObjCount(&vm));
  msVmFree(&vm);
}

TEST(vmFreeZeroesState) {  // msVmFree 后零态（不暗置新堆）；重新 init 可复用（泄漏由 ASan 门禁验证）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  (void)allocNode(&vm, 1);
  msVmFree(&vm);
  EXPECT(ctx, vm.heap == NULL && vm.stack == NULL && vm.frames == NULL && vm.globals == NULL);
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  EXPECT(ctx, allocNode(&vm, 2) != NULL);
  EXPECT_EQ(ctx, 1, gcHeapObjCount(&vm));
  msVmFree(&vm);
}

TEST(valueDirectStorageNoHeap) {  // 值直存：nil/bool/i64/f64 无堆分配（DoD）
  MsVM vm;
  msVmInit(&vm);
  (void)msValueNil();
  (void)msValueBool(true);
  (void)msValueInt(9);
  (void)msValueFloat(1.5);
  EXPECT_EQ(ctx, 0, gcHeapObjCount(&vm));
  EXPECT_EQ(ctx, 0, gcHeapBytes(&vm));
  msVmFree(&vm);
}

TEST(collectDeadObjects) {  // 分配回收：死对象全收、字节回落（DoD）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  for (int i = 0; i < 50; i++) {
    (void)allocNode(&vm, (ms_u64)i);  // 无任何引用 → 全死
  }
  EXPECT_EQ(ctx, 50, gcHeapObjCount(&vm));
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 0, gcHeapObjCount(&vm));
  EXPECT_EQ(ctx, 0, (long long)gcHeapBytes(&vm));
  msVmFree(&vm);
}

TEST(stackKeepalive) {  // 栈保活：模块帧值栈即整个栈（23-gc §1 过渡）；T026：回收移动对象经 root 槽重取
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  TestNode* live = allocNode(&vm, 0xC0FFEE);
  for (int i = 0; i < 10; i++) {
    (void)allocNode(&vm, (ms_u64)i);  // 噪声死对象
  }
  vm.stack = malloc(sizeof(MsValue));  // 直接构造值栈槽
  vm.stackTop = 1;
  vm.stack[0] = msValueObj(&live->head);
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 1, gcHeapObjCount(&vm));
  TestNode* survivor = (TestNode*)vm.stack[0].as.obj;  // root 槽重取（移动式 GC 后旧 C 指针失效）
  EXPECT(ctx, survivor != live);  // Cheney 复制：幸存者迁移新址
  EXPECT_EQ(ctx, 0xC0FFEE, (long long)survivor->magic);  // 误收/漏拷则失败（ASan 门禁兜底）
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  msVmFree(&vm);
}

TEST(globalKeepalive) {  // 全局表保活（T015 map 承载：map 自身为 root，值经 markFn 展开标记）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  vm.globals = msObjMapNew(&vm);  // 手动落全局表（生产路径 msVmRun 首入分配；先于负载——分配窗口零未根对象）
  TestNode* live = allocNode(&vm, 0xABCD);
  msVmPush(&vm, msValueObj(&live->head));  // 暂根：intern/put 分配窗口纪律
  MsObjString* k = msInternBytes(&vm, "keep", 4);
  EXPECT(ctx, k != NULL);
  MsValue kv = msValueObj(&k->head);
  MsValue lv = msValueObj(&live->head);
  EXPECT(ctx, msObjMapPut(&vm, vm.globals, &kv, &lv) == MS_MAP_OK);
  vm.stackTop = 0;  // 清栈：live 仅经 globals map 可达
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 3, gcHeapObjCount(&vm));  // globals map + TestNode + PERMANENT intern 键
  MsValue got = msValueNil();  // T026：回收移动对象——经 globals map（root 槽已修正）重取
  MsValue kq = msValueObj(&k->head);
  EXPECT(ctx, msObjMapGet(vm.globals, &kq, &got) == MS_MAP_OK);
  EXPECT_EQ(ctx, 0xABCD, (long long)((TestNode*)got.as.obj)->magic);  // 误收则 ASan UAF
  msVmFree(&vm);  // globals map 归堆释放
}

TEST(chainReference) {  // A→B→C：A 可达全活；不可达则同收；T026：链上指针经槽修正后重取
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  TestNode* a = allocNode(&vm, 1);
  TestNode* b = allocNode(&vm, 2);
  TestNode* c = allocNode(&vm, 3);
  a->child = msValueObj(&b->head);
  b->child = msValueObj(&c->head);
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  vm.stack[0] = msValueObj(&a->head);
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 3, gcHeapObjCount(&vm));  // A 活则 B C 活
  TestNode* a2 = (TestNode*)vm.stack[0].as.obj;   // root 槽重取
  TestNode* b2 = (TestNode*)a2->child.as.obj;     // 子槽已被 FORWARD 修正
  TestNode* c2 = (TestNode*)b2->child.as.obj;
  EXPECT_EQ(ctx, 2, (long long)b2->magic);  // 幸存者金丝雀（误收/漏修则 ASan UAF/失败）
  EXPECT_EQ(ctx, 3, (long long)c2->magic);
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 0, gcHeapObjCount(&vm));  // A 失根后 B C 同收
  msVmFree(&vm);
}

TEST(selfReferenceCycle) {  // 自引用：可达环存活且标记终止；失根后追踪式天然回收
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  TestNode* a = allocNode(&vm, 7);
  a->child = msValueObj(&a->head);
  vm.stack = malloc(sizeof(MsValue));
  vm.stackTop = 1;
  vm.stack[0] = msValueObj(&a->head);
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 1, gcHeapObjCount(&vm));  // 可达环：已标记早退保证标记终止不死循环
  free(vm.stack);
  vm.stack = NULL;
  vm.stackTop = 0;
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 0, gcHeapObjCount(&vm));  // 失根环：正确回收（追踪式 vs 引用计数式分水岭）
  EXPECT_EQ(ctx, 0, (long long)gcHeapBytes(&vm));
  msVmFree(&vm);
}

TEST(freeFnReleasesListData) {  // T013：sweep/heapFree 经 freeFn 释放 list items（泄漏由 ASan 门禁验证）
  MsVM vm;
  msVmInit(&vm);
  MsObjList* xs = msObjListNew(&vm);
  EXPECT(ctx, xs != NULL);
  EXPECT(ctx, msObjListPush(&vm, xs, msValueInt(1)));
  EXPECT(ctx, msObjListPush(&vm, xs, msValueInt(2)));
  gcCollectAll(&vm);  // 无 root：list 连同 items 经 freeFn 释放（误路径崩溃/UAF 即失败）
  EXPECT_EQ(ctx, 0, gcHeapObjCount(&vm));
  xs = msObjListNew(&vm);  // heapFree 路径同样覆盖
  (void)msObjListPush(&vm, xs, msValueInt(3));
  msVmFree(&vm);
}

TEST(permanentSurvives) {  // permanent：无 root 引用也不回收（T026：dead-walk 自保复制 + pin 修正表重定向）
  MsVM vm;
  msVmInit(&vm);
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);  // 覆盖生产 mark（注册纪律见 testMarkNode）
  MsObj* perm = &allocNode(&vm, 0x1234)->head;
  perm->flags |= MS_OBJ_PERMANENT;  // intern/常量池雏形（intern 表归 T013）
  gcPinRegister(&vm, &perm);  // 不可达永久对象经 pin 槽持引用（pins 非 root：存活性由 PERMANENT 语义保）
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 1, gcHeapObjCount(&vm));
  EXPECT_EQ(ctx, 0x1234, (long long)((TestNode*)perm)->magic);  // 金丝雀：pin 已重定向至保身副本
  gcPinUnregister(&vm, &perm);
  msVmFree(&vm);  // 含 permanent 全释放（ASan 无泄漏）
}

TEST(allocGuardAutoTrigger) {  // MS_GC_HEAP_MAX 小阈值：循环分配堆稳定（DoD）；T026：guard=full(OOM 语义)后回
#ifdef _MSC_VER
  _putenv("MS_GC_HEAP_MAX=4096");
#else
  setenv("MS_GC_HEAP_MAX", "4096", 1);
#endif
  MsVM vm;
  msVmInit(&vm);  // gcHeapInit 读 env
  // 覆盖生产 mark（注册纪律见 testMarkNode）
  gcSetMarkFn(MS_OBJ_ITERATOR, testMarkNode);
  size_t maxSeen = 0;
  for (int i = 0; i < 10000; i++) {
    (void)allocNode(&vm, (ms_u64)i);  // 死对象
    // T026 语义迁移：回收仅发生在 VM 回边安全点（分配点永不回收）——纯 C 循环无回边即无回收；
    // 每轮显式过安全点建模回边：guard 置 gcPendingFull → 此处同步 full（T027：minor + 标记-清扫 major）
    gcSafepoint(&vm);
    size_t now = gcHeapBytes(&vm);
    if (now > maxSeen) {
      maxSeen = now;
    }
  }
  EXPECT(ctx, !vm.hasError);  // 死对象可收：full 后总量回落，不触 OOM
  // 自动触发实证（配置相关路径）：缺省 young（256KB）下总量先越 HEAP_MAX → guard 置
  // gcPendingFull → 安全点 full（majorCount）；微 young（MS_GC_YOUNG_KB=4 套件配置）下
  // 7/8 主动线（3.5KB）先行于 4KB 阈值 → 安全点 minor 清空 young，guard 恒不越限（minorCount）
  EXPECT(ctx, vm.heap->majorCount + vm.heap->minorCount > 0);
  EXPECT(ctx, maxSeen < 4096 + 2 * sizeof(TestNode));  // 阈值 + 单次分配余量
  EXPECT(ctx, gcHeapObjCount(&vm) < 200);
  msVmFree(&vm);
#ifdef _MSC_VER
  _putenv("MS_GC_HEAP_MAX=");
#else
  unsetenv("MS_GC_HEAP_MAX");
#endif
}

TEST(listChildrenKeepalive) {  // T014：list 子引用标记（markChildren 递归链）
  MsVM vm;
  msVmInit(&vm);
  MsObjList* inner = msObjListNew(&vm);
  msVmPush(&vm, msValueInt(42));
  EXPECT(ctx, msObjListPush(&vm, inner, vm.stack[vm.stackTop - 1]));  // inner 持 int（无堆子）
  vm.stackTop--;
  MsObjList* outer = msObjListNew(&vm);
  msVmPush(&vm, msValueObj(&outer->head));  // 仅 outer 为根：inner 只能经 outer 存活
  EXPECT(ctx, msObjListPush(&vm, outer, msValueObj(&inner->head)));
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 2, gcHeapObjCount(&vm));
  outer = (MsObjList*)vm.stack[vm.stackTop - 1].as.obj;  // T026：root 槽重取（移动式 GC）
  EXPECT_EQ(ctx, 1, outer->count);
  EXPECT(ctx, outer->items[0].as.obj != NULL && outer->items[0].as.obj->type == MS_OBJ_LIST);  // inner 存活且未被误收
  msVmFree(&vm);
}

TEST(listIterKeepalive) {  // T014：迭代器持 list——iter 栈 root → list 经 iterMark 存活
  MsVM vm;
  msVmInit(&vm);
  MsObjList* list = msObjListNew(&vm);
  EXPECT(ctx, msObjListPush(&vm, list, msValueInt(7)));
  MsObjListIter* it = msObjListIterNew(&vm, list);
  msVmPush(&vm, msValueObj(&it->head));  // 仅迭代器为根
  gcCollectAll(&vm);
  EXPECT_EQ(ctx, 2, gcHeapObjCount(&vm));  // iter + list
  EXPECT_EQ(ctx, 1, it->list->count);
  MsValue v = msValueNil();
  bool modified = false;
  EXPECT(ctx, msListIterNext(it, &v, &modified) && v.as.i == 7 && !modified);
  msVmFree(&vm);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      allocAndStats,
      heapFreeReleasesAll,
      vmFreeZeroesState,
      valueDirectStorageNoHeap,
      collectDeadObjects,
      stackKeepalive,
      globalKeepalive,
      chainReference,
      selfReferenceCycle,
      freeFnReleasesListData,
      permanentSurvives,
      allocGuardAutoTrigger,
      listChildrenKeepalive,
      listIterKeepalive,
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
