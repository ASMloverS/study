// cancel.ms —— runtime.cancel(fut)：目标 G 在 try 内的检查点收到 CancelledError；完成后 cancel 返回 false
import "runtime"
var j = go func() {
    try {
        var n = 0
        while true {
            n += 1
        }
        return "not reached"
    } catch e {
        return "cancelled: ${e}"
    }
}()
print(runtime.cancel(j))
await j
print(await j)
print(runtime.cancel(j))
