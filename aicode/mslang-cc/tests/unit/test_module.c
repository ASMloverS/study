// T024：模块系统单测（Task 1）：模块对象类型/形态 + 注册表缓存与 GC 常驻
// Task 2：入口 __name__/__file__（chunk 级命名空间）
// Task 3：import 四形式端到端（加载/缓存/循环导入）
// Task 4：五级解析补全（MS_PATH/ms_packages/内置标准库遮蔽）
// Task 5：可见性（_ 私有两形式）与命名空间只读
#include "run_module_drive.h"  // 须首入：内含 run_src_drive.h（_POSIX_C_SOURCE）与多文件驱动

#include <string.h>

#include "module/module.h"
#include "gc/gc.h"
#include "gc/gc_young.h"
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

TEST(privacyNamedImportRejected) {  // 09 §3：from-import 具名取 _ 名 → ImportError
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var _hidden = 1\nvar shown = 2\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "try { from \"m\" import { _hidden } } catch ImportError { print(\"ImportError\") }\n"
                            "from \"m\" import { shown }\n"
                            "print(shown)\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ImportError\n2\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(privacyWholeAccessAttrError) {  // 09 §3：整体访问 m._hidden → AttributeError（dunder 豁免）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var _hidden = 1\nvar shown = 2\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "import \"m\" as m\n"
                            "try { print(m._hidden) } catch AttributeError { print(\"AttributeError\") }\n"
                            "print(m.shown)\n"
                            "print(m.__name__)\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "AttributeError\n2\nm\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(moduleNamespaceReadonly) {  // 09 §7：外部写命名空间 → AttributeError（模块体内写自身走 STORE_GLOBAL 合法）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var x = 1\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "import \"m\" as m\n"
                            "try { m.x = 2 } catch AttributeError { print(\"AttributeError\") }\n"
                            "print(m.x)\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "AttributeError\n1\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(moduleFuncSeesOwnGlobals) {  // chunk-ns 设计关键不变量：模块函数晚调用仍解析自身命名空间（同名不串味）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "m.ms",
                            "var secret = 42\n"
                            "var shown = 1\n"
                            "func reveal() { return secret }\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "import \"m\" as m\n"
                            "var secret = \"main-secret\"\n"  // 入口同名全局：不得遮蔽模块内解析
                            "print(m.reveal())\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "42\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(importStarRuntimeAllowed) {  // 09 §2：import * 运行时放行（脚本侧限制归 fmt/linter T038）；_ 前缀跳过
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var a = 1\nvar _b = 2\nvar c = 3\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "from \"m\" import *\n"
                            "print(a + c)\n"
                            "try { print(_b) } catch Error { print(\"no-_b\") }\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "4\nno-_b\n", r.out);
  free(r.out);
  testRmtree(dir);
}

TEST(moduleLoadUnderHeapPressure) {  // 评审 C1 回归：模块加载分配窗口 GC 纪律（fileStr 须落栈 root）
  char dir[MS_TEST_DIR_MAX];        // 40 模块顺序导入 + 成员读取，低堆压逼出标记窗口
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  char mainSrc[8192];
  int off = snprintf(mainSrc, sizeof(mainSrc), "var total = 0\n");
  for (int i = 0; i < 40; i++) {
    char name[16];
    char body[64];
    snprintf(name, sizeof(name), "m%d.ms", i);
    snprintf(body, sizeof(body), "var v = %d\nfunc get() { return v }\n", i + 1);
    EXPECT(ctx, testWriteFile(dir, name, body));
    // 每导入一行掺死串搅动：模块加载分配窗口与回收交错（T026 压测语义迁移）
    off += snprintf(mainSrc + off, sizeof(mainSrc) - (size_t)off,
                    "import \"m%d\" as mi%d\ntotal = total + mi%d.get()\n"
                    "var sink%d = \"\"\nfor j in range(240) { sink%d = str(j) }\n",
                    i, i, i, i, i);
  }
  off += snprintf(mainSrc + off, sizeof(mainSrc) - (size_t)off, "print(total)\n");
  EXPECT(ctx, off > 0 && (size_t)off < sizeof(mainSrc));
  EXPECT(ctx, testWriteFile(dir, "main.ms", mainSrc));
  // T026 语义迁移：阈 8192 < perm 活集（模块 ns + 异常树）→ OOM-by-design；大阈 + 导入行间
  // 死串搅动（加载窗口高频触发 minor/full），fileStr 落栈 root 的压测语义保持
  EXPECT(ctx, testSetEnv("MS_GC_HEAP_MAX", "131072"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, testUnsetEnv("MS_GC_HEAP_MAX"));
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "820\n", r.out);  // 1+2+...+40
  free(r.out);
  testRmtree(dir);
}

TEST(moduleFileStringIsPerm) {  // T026：模块 file 串走 perm 路由——模块对象 perm 且经裸指针字段 m->file
  // 持有（不经值屏障，"perm 裸字段只指 perm"不变式）：旧实现 file 串 young，minor 移动后仅 ns 槽
  // 被修正、m->file 即旧址（屏障标的是 ns 的卡：模块只因与 ns 同卡才被顺带复扫，整落前一张卡时悬垂）
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "m.ms", "var tag = 1\n"));
  char fromFile[MS_TEST_DIR_MAX + 16];
  snprintf(fromFile, sizeof(fromFile), "%s/main.ms", dir);
  MsVM vm;
  msVmInit(&vm);
  MsValue mv = msValueNil();
  EXPECT(ctx, msModuleImport(&vm, "m", 1, fromFile, &mv));
  MsObjModule* mod = msIsModule(&mv) ? (MsObjModule*)mv.as.obj : NULL;  // 模块 perm：跨 minor 不动
  EXPECT(ctx, mod != NULL && mod->file != NULL);
  if (mod == NULL || mod->file == NULL) {
    msVmFree(&vm);
    testRmtree(dir);
    return;
  }
  gcMinor(&vm);
  EXPECT(ctx, (mod->file->head.flags & MS_OBJ_PERMANENT) != 0);  // file 串居永久块：minor 不动
  // 内容 = 模块绝对路径（fileStr 以 abs 构建）：以 ".ms" 尾名验证载荷完好
  EXPECT(ctx, mod->file->byteLen > 4 && memcmp(mod->file->bytes + mod->file->byteLen - 4, "m.ms", 4) == 0);
  msVmFree(&vm);
  testRmtree(dir);
}

TEST(failedModuleRetriedOnNextImport) {  // 评审 M6：体执行失败不滞留缓存——下轮 import 全新执行
  char dir[MS_TEST_DIR_MAX];
  EXPECT(ctx, testMkTempDir(dir, sizeof(dir)));
  EXPECT(ctx, testWriteFile(dir, "bad.ms", "print(\"m-load\")\nthrow ValueError(\"boom\")\n"));
  EXPECT(ctx, testWriteFile(dir, "main.ms",
                            "try { import \"bad\" } catch Error { print(\"caught\") }\n"
                            "try { import \"bad\" } catch Error { print(\"caught2\") }\n"));
  RunResult r = runMainFile(dir, "main.ms");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "m-load\ncaught\nm-load\ncaught2\n", r.out);  // 两次加载（非缓存部分命名空间）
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
      privacyNamedImportRejected,
      privacyWholeAccessAttrError,
      moduleNamespaceReadonly,
      moduleFuncSeesOwnGlobals,
      importStarRuntimeAllowed,
      moduleLoadUnderHeapPressure,
      moduleFileStringIsPerm,
      failedModuleRetriedOnNextImport,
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
