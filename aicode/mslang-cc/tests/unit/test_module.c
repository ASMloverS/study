// T024：模块系统单测（Task 1）：模块对象类型/形态 + 注册表缓存与 GC 常驻
// Task 2：入口 __name__/__file__（chunk 级命名空间）
// Task 3：import 四形式端到端（加载/缓存/循环导入）
// Task 4：五级解析补全（MS_PATH/ms_packages/内置标准库遮蔽）
// Task 5：可见性（_ 私有两形式）与命名空间只读
#include "run_module_drive.h"  // 须首入：内含 run_src_drive.h（_POSIX_C_SOURCE）与多文件驱动

#include <string.h>

#include "module/module.h"
#include "gc/gc.h"
#include "obj/obj_string.h"
#include "test_harness.h"
#include "vm/vm.h"

TEST(moduleObjBasics) {  // 对象基线：ns 就绪、类型名 module、str 形态（file NULL = 内置）
  MsVM vm;
  msVmInit(&vm);
  MsObjString* name = msInternBytes(&vm, "strutil", 7);
  MsObjModule* mod = msObjModuleNew(&vm, name, NULL);
  EXPECT(ctx, mod != NULL);
  EXPECT(ctx, mod->ns != NULL);
  EXPECT(ctx, mod->loading == false);
  MsValue v = msValueObj(&mod->head);
  EXPECT_STREQ(ctx, "module", msValueTypeName(&v));
  MsObjString* form = msValueStrForm(&vm, &v);
  EXPECT(ctx, form != NULL);
  EXPECT(ctx, form->byteLen >= 20);
  EXPECT(ctx, memcmp(form->bytes, "<module 'strutil' (builtin)>", form->byteLen) == 0);
  msVmFree(&vm);
}

TEST(moduleRegistryRoundtrip) {  // 注册表：键查往返 + GC 全量回收后常驻（永久代 + root 双保险）
  MsVM vm;
  msVmInit(&vm);
  MsObjString* name = msInternBytes(&vm, "m", 1);
  MsObjModule* mod = msObjModuleNew(&vm, name, NULL);
  EXPECT(ctx, mod != NULL);
  EXPECT(ctx, msModuleRegistryAdd(&vm, "C:/abs/m.ms", mod, NULL, NULL));
  EXPECT(ctx, msModuleRegistryFind(&vm, "C:/abs/m.ms") == mod);
  EXPECT(ctx, msModuleRegistryFind(&vm, "C:/abs/other.ms") == NULL);
  gcCollectAll(&vm);  // 无 root 引用仅注册表持有：必须存活（23 §7 运行期不卸载）
  EXPECT(ctx, msModuleRegistryFind(&vm, "C:/abs/m.ms") == mod);
  MsValue mv2 = msValueObj(&mod->head);  // GC 后对象头仍可判别（非悬垂）
  EXPECT(ctx, msIsModule(&mv2));
  msVmFree(&vm);
}

TEST(entryDunderNameFile) {  // 09 §8：入口 __name__ = "__main__"；__file__ = 入口书写路径（Task 2 新面）
  RunResult r = runSrc("print(__name__)\nprint(__file__)");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "__main__\nt.ms\n", r.out);
  free(r.out);
}

TEST(importBasicOnceAliasGuard) {  // 09 §1 §2：首次执行一次 + 别名 + 具名导入 + __main__ 守卫（模块侧不执行）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "strutil.ms",
                            "print(\"loading strutil\")\n"
                            "func join(parts, sep) { return \"a\" + sep + \"b\" }\n"
                            "if __name__ == \"__main__\" { print(\"BAD-mod-guard\") }\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "import \"strutil\" as su\n"
                            "import \"strutil\" as su2\n"  // 二次 import：缓存命中不再执行
                            "from \"strutil\" import { join }\n"
                            "print(su.__name__)\n"
                            "print(type(su))\n"
                            "print(join([1], \"-\"))\n"
                            "if __name__ == \"__main__\" { print(\"main guard\") }\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "loading strutil\nstrutil\nmodule\na-b\nmain guard\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(importNotFound) {  // 09 §4：五级未命中 → ImportError（含模块名）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"nope\"\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "ImportError: module not found: nope") != NULL);
  free(r.out);
  testRmtree(dir);
}

TEST(importCyclePartialNs) {  // 09 §5：循环导入返回未完成命名空间；加载完成后完整可见
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "a.ms",
                            "var x = 1\n"
                            "import \"b\" as b\n"  // b 回引 a：此刻仅 x 已定义（y 未及）
                            "var y = 2\n"
                            "func getb() { return b.ok }\n"));
  EXPECT(ctx, testWriteFile(dir, "b.ms",
                            "import \"a\" as a\n"
                            "try { print(a.y) } catch AttributeError { print(\"early-AttributeError\") }\n"
                            "var ok = a.x * 10\n"));  // a.x 在 b 加载点已执行 → 10
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "import \"a\" as a\n"
                            "print(a.getb())\n"
                            "print(a.y)\n"));  // main 加载完成点：a 已完整
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "early-AttributeError\n10\n2\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(importFromMsPath) {  // 09 §4 第 3 级：MS_PATH 环境变量各目录（分隔符平台自适应）
  char libDir[MS_TEST_DIR_MAX], runDir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(libDir, sizeof(libDir)));
  EXPECT(ctx, testMkTempDir(runDir, sizeof(runDir)));
  EXPECT(ctx, testWriteFile(libDir, "pathmod.ms", "var tag = \"from-mspath\"\n"));
  EXPECT(ctx, testWriteFile(runDir, "main.ms", "import \"pathmod\" as pm\nprint(pm.tag)\n"));
  EXPECT(ctx, testSetEnv("MS_PATH", libDir));
  RunResult r = runMainFile(runDir, "main.ms");
  EXPECT(ctx, testUnsetEnv("MS_PATH"));
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "from-mspath\n", r.out);
  free(r.out);
  testRmtree(libDir);
  testRmtree(runDir);
}

TEST(importFromMsPackages) {  // 09 §4 第 4 级：入口目录下 ms_packages/（ms pkg 安装产物占位）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "ms_packages/depmod.ms", "var tag = \"from-pkg\"\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"depmod\" as d\nprint(d.tag)\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "from-pkg\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(stdlibShadowWins) {  // 09 §9：非相对名与标准库同名 → 标准库优先（用户文件被遮蔽；stderr 告警由 fixture 钉）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "math.ms", "var pi = 999\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms", "import \"math\" as m\nprint(m.pi > 3 and m.pi < 4)\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(importRelativeParent) {  // 09 §4 第 1 级：../ 上跳相对（嵌套目录 net/addr.ms → ../base.ms）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "base.ms", "func join(a, b) { return a + \"/\" + b }\n"));
  EXPECT(ctx, testWriteFile(dir, "net/addr.ms",
                            "from \"../base\" import { join }\n"
                            "func describe() { return join(\"h\", \"p\") }\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "import \"net/addr\" as na\n"
                            "print(na.__name__)\n"
                            "print(na.describe())\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "net/addr\nh/p\n", r.out);
  free(r.out);
  testRmtree(dir);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      moduleObjBasics,
      moduleRegistryRoundtrip,
      entryDunderNameFile,
      importBasicOnceAliasGuard,
      importNotFound,
      importCyclePartialNs,
      importFromMsPath,
      importFromMsPackages,
      stdlibShadowWins,
      importRelativeParent,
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
