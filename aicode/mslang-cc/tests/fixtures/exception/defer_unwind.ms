// T023 defer 与 unwind（07 §4）：异常展开仍执行 defer；资源句柄惯用法（伪句柄）
func work() {
    defer print("always")
    throw ValueError("boom")
}
try { work() } catch e { print(e.str()) }

class Handle {
    var closed = false
    func close() { this.closed = true; print("closed") }
}
func use() {
    var h = Handle()
    defer h.close()
    print("using")
    return h
}
var h2 = use()
print(h2.closed)
