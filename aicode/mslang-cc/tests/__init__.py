# 常规包标记：site-packages 可能存在同名第三方 tests 包，命名空间包会被其遮蔽，
# 显式 __init__ 使仓库根 tests 优先，保证 python -m unittest tests.unit.* 可用。
