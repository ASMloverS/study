// go_await_init 的被导入模块：顶层 await 一个 PENDING Future
var j = go func() { return 1 }()
var v = await j
print(v)
