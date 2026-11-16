// T023 异常基础：多类型 catch 子句与裸绑定兜底（07 §1）
try {
    throw ValueError("bad input: ${-1}")
} catch e {
    print(e.str())
}
func risky() { throw TypeError("r") }
try { risky() } catch ValueError, TypeError { print("vt") } catch e { print("all") }
