// T023 finally 四路径（07 §3）：正常退出 / 捕获 / 再抛传播 / 嵌套；finally 覆盖 return
// 注：末函数命名 f——模块级 catch e 绑定会遮蔽同名全局函数 e，属既有作用域语义
func a() { try { print("a-try") } finally { print("a-fin") } }
func b() { try { throw ValueError("b") } catch e { print("b-catch") } finally { print("b-fin") } }
func c() { try { throw ValueError("c") } catch TypeError { print("never") } finally { print("c-fin") } }
func d() {
    try {
        try { throw ValueError("d") } finally { print("d-in") }
    } catch e { print("d-outer:" + e.msg) } finally { print("d-out") }
}
func f() { try { return 1 } finally { return 2 } }
a()
b()
try { c() } catch e { print("c-prop:" + e.msg) }
d()
print(f())
