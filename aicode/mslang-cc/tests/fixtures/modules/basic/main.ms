// T024 basic（09 §2/§7/§8 全示例）：别名 + 具名导入 + 模块对象 + __main__ 守卫
import "strutil" as su
from "strutil" import { join }

print(su.__name__)
print(type(su))
print(join(["a", "b"], "-"))
if __name__ == "__main__" {
    print("main guard")
}
