// T023：异常系统单测（Task 1）：内置异常类树构建 + builtin/脚本名查找 + GC 压力常驻
#include "run_src_drive.h"  // 须首入：内含 _POSIX_C_SOURCE 与执行驱动（后续任务用例共用）

#include "obj/obj_class.h"
#include "obj/obj_string.h"
#include "test_harness.h"
#include "vm/errors.h"
#include "vm/vm.h"

TEST(excClassTree) {  // 19 类树：根名 Error + MRO 包含（父子链逐级、孙达根、无反向）
  MsVM vm;
  msVmInit(&vm);
  EXPECT(ctx, msExceptionsEnsure(&vm));
  MsObjClass* err = vm.excClasses[MS_EXC_ERROR];
  EXPECT(ctx, err != NULL);
  EXPECT_EQ(ctx, 5, (int)err->name->byteLen);  // bytes 为 FAM 无 NUL 终止：长度 + memcmp 断言
  EXPECT(ctx, memcmp("Error", err->name->bytes, 5) == 0);
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_VALUE_ERROR], err));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_ZERO_DIV], vm.excClasses[MS_EXC_ARITH]));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_ZERO_DIV], err));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_FILE_NOT_FOUND], vm.excClasses[MS_EXC_IO]));
  EXPECT(ctx, !msClassMroContains(err, vm.excClasses[MS_EXC_VALUE_ERROR]));
  EXPECT_EQ(ctx, MS_EXC__COUNT, 19);
  msVmFree(&vm);
}

TEST(excBuiltinLookup) {  // builtin 回查：ValueError 命中类值；未知名不命中
  MsVM vm;
  msVmInit(&vm);
  MsValue v;
  EXPECT(ctx, msBuiltinLookup(&vm, "ValueError", 10, &v));
  EXPECT(ctx, msIsClass(&v));
  MsObjClass* c = (MsObjClass*)v.as.obj;  // bytes 为 FAM 无 NUL 终止：长度 + memcmp 断言
  EXPECT_EQ(ctx, 10, (int)c->name->byteLen);
  EXPECT(ctx, memcmp("ValueError", c->name->bytes, 10) == 0);
  EXPECT(ctx, !msBuiltinLookup(&vm, "NoSuchError", 11, &v));
  msVmFree(&vm);
}

TEST(excGlobalLookupRuns) {  // 端到端：LOAD_GLOBAL builtin 回查命中类值；极低堆压下常驻存活
  RunResult a = runSrc("print(type(ValueError))");
  EXPECT(ctx, a.compileOk);
  EXPECT(ctx, !a.hasError);
  EXPECT_STREQ(ctx, "class\n", a.out);
  free(a.out);
  RunResult b = runSrcHeapCap("print(ValueError)", "1");  // 阈值 1B：每次分配前整堆回收
  EXPECT(ctx, b.compileOk);
  EXPECT(ctx, !b.hasError);
  EXPECT_STREQ(ctx, "<class ValueError>\n", b.out);
  free(b.out);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      excClassTree,
      excBuiltinLookup,
      excGlobalLookupRuns,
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
