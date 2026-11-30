# LunaServer (LunaFramework) Agent Notes

## Topology (MVP)

- Client ↔ public **VIP:8081** (L4 LB) → Gateway ×2 (game TCP). HTTP admin and Push brpc ports are **internal only**.
- bRPC and the HTTP admin port default to **127.0.0.1**. `LUNASERVER_FORMAL=1` refuses `0.0.0.0` and public addresses unless `allow_public_bind=true` or `LUNASERVER_ALLOW_PUBLIC_BIND=1`. The public monitor on gamedb-0 is that explicit exception.
- Gateway orchestrates login: **AuthService.Login** → **SessionService.AcquireSession** → **GameLogic.BindPlayer**.
- AuthService and SessionService share the `session` binary but keep separate protos; Auth does **not** create Sessions.
- Auth: Redis (access tokens) + GameDB/MySQL (accounts). Session: Redis (fence / ONLINE / DISCONNECTED).
- GameLogic PushBatch targets **one** Gateway by `gateway_instance_id` (not broadcast).
- Binary `globalservice` is **GlobalService**. etcd optional; static `*_addrs` fallback via `IServiceRegistry`.

Details: `docs/mmo-migration/topology-auth-session.md`

Scene construction (LINE / DUNGEON): `docs/mmo-migration/scene-management-construction.md`. Do P0 first. Do not treat 100k hardware as this sprint.

## Do not

- Do not introduce gRPC or a separate login process.
- Do not rewrite Reactor.
- Do not let GameLogic accept passwords/credentials.
- MarkDisconnected ≠ Logout.

## Build / test

```bash
./scripts/check_deps.sh
./scripts/build.sh Debug          # C++17；支持 clean；并行度按 MemAvailable 自动限制
./scripts/test_reactor.sh         # 阶段 0 Reactor / ProtoFraming
./scripts/test_unit.sh
./scripts/test_all.sh
./scripts/run_version.sh
./scripts/test.sh unit            # 兼容旧入口
./scripts/test.sh integration
```

本机约 4GiB/无 swap：勿对 `make`/`cmake --build` 直接 `-j$(nproc)`（易 OOM）。优先 `./scripts/build.sh`；手编用 `-j1`/`-j2`，或 `LUNASERVER_JOBS=2`。

全阶段路线图：`docs/archive/LunaServer_Cursor_All_Phases.md`（阶段 0–3 见 `docs/mmo-migration/PHASE*_STATUS.md`）。
Session Redis：连接池 + Lua；正式业务 `Dispatch`；Register/Login 经 Auth→GameDB；`LUNASERVER_FORMAL=1` fail-closed。