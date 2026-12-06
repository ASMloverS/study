// failed_await.ms —— Future FAILED：await 时重抛，可被外层 catch 捕获
var j = go func() { throw ValueError("boom") }()
try {
    await j
    print("not reached")
} catch e {
    print("caught: ${e}")
}
print("still alive")
