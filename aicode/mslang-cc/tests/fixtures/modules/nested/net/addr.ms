// T024 nested fixture：子目录模块经 ../ 上跳相对导入（09 §4 第 1 级）
from "../base" import { join }

func describe() {
    return join("host", "port")
}
