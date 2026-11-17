// T024 stdlib-shadow：math 永远命中标准库（3.14... 而非 999）
import "math" as m

print(m.pi > 3 and m.pi < 4)
