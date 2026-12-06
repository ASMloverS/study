// isolation.ms —— goroutine 内 uncaught 仅终止该 G 并打印 traceback；主 G 不受影响（退出码 0）
var j = go func() { throw ValueError("boom") }()
print("main done")
