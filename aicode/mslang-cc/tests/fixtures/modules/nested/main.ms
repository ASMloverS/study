// T024 nested：目录路径模块名 net/addr + 相对引用链
import "net/addr" as na

print(na.__name__)
print(na.describe())
