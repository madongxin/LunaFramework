# 固定口令：只列方案，不改代码

`apps/bootstrap/AdminHttpRouter.cpp` 的 `/login` 在管理口打开时接受：

- 用户 `demo`、口令 `demo`，发 `gm_sid` Cookie。
- 用户 `asan`、口令 `asan`，且 `LUNASERVER_ENABLE_ASAN_CRASH=1` 时调用 `CrashUseAfterFree()`。

这两对口令现在编进所有构建。建议的改法（尚未落地，等确认后再改）：

- 增加编译开关 `LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS`，默认 OFF。
- OFF 时 `/login` 不接受 `demo/demo` 和 `asan/asan`，其余管理口行为不变。
- Debug 想用时在 cmake 里显式打开。Release / 正式包默认不编进去。
- `LUNASERVER_ENABLE_ADMIN` 和 `LUNASERVER_ENABLE_ASAN_CRASH` 的名字和默认值不改。

受影响的位置：

- `apps/bootstrap/AdminHttpRouter.cpp`：唯一的口令比较。
- `REFACTOR_NOTES.md` 里已有「是否保留」的待确认。
- 仓库脚本和 `docs/` 没有把这两对口令写成登录步骤。`scripts/` 搜索不到 `demo/demo`。

确认前不改代码。
