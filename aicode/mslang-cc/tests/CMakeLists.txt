ms_add_test(common)
ms_add_test(smoke)
ms_add_test(runner_selftest)
ms_add_test(token_diag ms_scanner)
ms_add_test(scanner_core ms_scanner)
ms_add_test(scanner_string ms_scanner)
ms_add_test(parser_basic ms_parser)
ms_add_test(parser_expr ms_parser)
ms_add_test(parser_complex ms_parser)
ms_add_test(binder ms_binder)
ms_add_test(compiler_basic ms_compiler ms_binder)
ms_add_test(vm_basic ms_vm ms_compiler ms_binder)
ms_add_test(func_call ms_vm ms_compiler ms_binder)  # T018：函数对象值层
ms_add_test(gc_basic ms_obj ms_gc ms_vm ms_compiler ms_binder)
ms_add_test(gc_young ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T026：分代 young GC
ms_add_test(obj_string ms_obj ms_gc ms_vm ms_compiler ms_binder)
ms_add_test(obj_list ms_obj ms_gc ms_vm ms_compiler ms_binder)
ms_add_test(obj_tuple ms_obj ms_gc ms_vm ms_compiler ms_binder)
ms_add_test(obj_map ms_obj ms_gc ms_vm ms_compiler ms_binder)
ms_add_test(obj_bigint ms_obj ms_gc ms_vm ms_compiler ms_binder)
ms_add_test(builtins ms_vm ms_compiler ms_binder)
ms_add_test(generator ms_vm ms_compiler ms_binder)  # T019：生成器
ms_add_test(class ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T020 类与继承
ms_add_test(dunder ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T021 dunder 协议
ms_add_test(shape_ic ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T022：Shape 转移链 + IC
ms_add_test(exceptions ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T023：异常与 defer
ms_add_test(module ms_module ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T024：模块系统
ms_add_test(msc_serialize ms_module ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T025：.msc 缓存
ms_add_test(gc_mark ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T027：并发标记 major GC
ms_add_test(gc_weakref ms_obj ms_gc ms_vm ms_compiler ms_binder)  # T027：WeakRef
ms_add_test(sched ms_sched ms_vm ms_obj ms_gc ms_compiler ms_binder)  # T028：调度器骨架与可增长栈
ms_add_test(go_future ms_sched ms_vm ms_obj ms_gc ms_compiler ms_binder)  # T029：抢占 / go / Future
