// deep_recursion.ms —— 8KB 起步多次倍增（24 §3）；缺省 1GB 预算
func depth(n) {
    if n == 0 {
        return 0
    }
    return 1 + depth(n - 1)
}
print(depth(100000))
