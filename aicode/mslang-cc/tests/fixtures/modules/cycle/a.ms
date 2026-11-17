// T024 cycle fixture（09 §5）：b 加载点只见 a.x（y 未及）——未完成命名空间
var x = 1
import "b" as b
var y = 2

func getb() {
    return b.ok
}
