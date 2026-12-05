// workers_4.ms —— .env 注入 MS_SCHED_WORKERS=4：多 worker 空转下主 G 输出确定
func fib(n) {
    if n < 2 {
        return n
    }
    return fib(n - 1) + fib(n - 2)
}
var fs = []
for i in range(3) {
    fs.append(func() { return i * i })
}
print(fs[0](), fs[1](), fs[2]())
print(fib(15))
