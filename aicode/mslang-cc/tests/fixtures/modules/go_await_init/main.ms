// T029 go_await_init：被导入模块顶层的 PENDING await 无法挂起（模块 init 是嵌套执行层；T031 解除）→ 退出码 1
import "side"
print("main")
