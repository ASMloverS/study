// T023 defer 与 unwind（07 §4）：异常展开仍执行 defer；资源句柄惯用法（伪句柄）
// 注：07 §4 原例以 repr(e) 呈现 `ValueError("boom")`——此处用 str() 形态 `ValueError: boom`
// （repr 逐字形态由单测 excReprForm 钉；顺序断言 always → 异常两者一致）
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
