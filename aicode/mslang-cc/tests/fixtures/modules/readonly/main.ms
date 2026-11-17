// T024 readonly：外部写命名空间 AttributeError（值不变）
import "m" as m

try { m.x = 2 } catch AttributeError { print("AttributeError") }
print(m.x)
