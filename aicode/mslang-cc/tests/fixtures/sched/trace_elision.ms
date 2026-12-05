// trace_elision.ms —— 未捕获的栈溢出：traceback 末尾须出现 trace 封顶的省略条目（.err 针串）
func f() {
    return f()
}
f()
