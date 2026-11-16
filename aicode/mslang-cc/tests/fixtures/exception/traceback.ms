// T023 uncaught traceback：深层调用未捕获——stdout 空、退出码 1、stderr 首行 + 帧列表 + 源码行
func deep() {
    throw ValueError("deep boom")
}
func mid() {
    deep()
}
mid()
