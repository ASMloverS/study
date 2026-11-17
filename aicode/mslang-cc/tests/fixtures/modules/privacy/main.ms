// T024 privacy：具名导入拒绝 + 整体访问 AttributeError（dunder 豁免可见）
import "m" as m

try { from "m" import { _hidden } } catch ImportError { print("ImportError") }
try { print(m._hidden) } catch AttributeError { print("AttributeError") }
print(m.shown)
print(m.__name__)
