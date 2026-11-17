// T024 basic fixture 被导入模块：导出 join；__main__ 守卫空跑（被导入不执行）
func join(parts, sep) {
    var out = ""
    var first = true
    for p in parts {
        if first {
            first = false
        } else {
            out = out + sep
        }
        out = out + p
    }
    return out
}

if __name__ == "__main__" {
    print("BAD-strutil-main")
}
