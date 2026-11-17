// T024 cycle fixture：回引加载中的 a——已定义符号可读、未定义 AttributeError（不抛 ImportError）
import "a" as a

try { print(a.y) } catch AttributeError { print("early-AttributeError") }
var ok = a.x * 10
