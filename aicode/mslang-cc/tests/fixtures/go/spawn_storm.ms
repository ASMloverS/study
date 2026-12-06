// spawn_storm.ms —— 100 goroutine 压测：各自算各自的结果再汇总（不依赖共享写）
var jobs = []
for i in range(100) {
    jobs.append(go func() { return i * i }())
}
var total = 0
for j in jobs {
    total += await j
}
print(total)
