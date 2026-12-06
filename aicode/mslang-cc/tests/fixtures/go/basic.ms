// basic.ms —— go 返回 Future；顶层 await 即 join（chan 形态随 T030 升级）
var total = 0
var j = go func() { total = 42 }()
await j
print(total)
