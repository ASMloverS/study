// stack_overflow.ms —— 预算注入（见 .env）：超限 raise 真实异常，可 catch
func depth(n) {
    if n == 0 {
        return 0
    }
    return 1 + depth(n - 1)
}
try {
    depth(100000)
    print("no overflow")
} catch e {
    print("caught: " + e.str())
}
print("done")
