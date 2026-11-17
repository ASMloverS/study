// T024 cycle：模块体只执行一次 + 循环后命名空间完整
import "a" as a

print(a.getb())
print(a.y)
