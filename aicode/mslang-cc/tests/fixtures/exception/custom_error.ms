// T023 自定义异常类（07 §2）：AppError 双字段构造、类型子句捕获与 instanceof 判定
class AppError : Error {
    func __init__(msg, code) { this.msg = msg; this.code = code }
}
func fail(code) { throw AppError("app-" + str(code), code) }
try {
    fail(7)
} catch AppError e {
    print(e.msg)
    print(e.code)
    print(isinstance(e, Error))
} catch e {
    print("wrong")
}
