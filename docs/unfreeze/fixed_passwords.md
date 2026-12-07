# 固定口令：已通过编译开关默认关闭

`apps/bootstrap/AdminHttpRouter.cpp` 的 `/login` 原在管理口打开时接受：

- 用户 `demo`、口令 `demo`，发 `gm_sid` Cookie。
- 用户 `asan`、口令 `asan`，且 `LUNASERVER_ENABLE_ASAN_CRASH=1` 时调用 `CrashUseAfterFree()`。

现已落地：

- 根 `CMakeLists.txt` 增加编译开关 `LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS`，默认 `OFF`。
- 默认（`OFF`）时 `/login` 直接返回 `403 fixed admin login disabled`，不编译固定口令逻辑。
- 仅调试环境需要时在 CMake 显式传 `-DLUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS=ON`。
- `LUNASERVER_ENABLE_ADMIN` 和 `LUNASERVER_ENABLE_ASAN_CRASH` 的名字和默认值不变。
