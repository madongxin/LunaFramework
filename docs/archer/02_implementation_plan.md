# 弓箭手（Archer）职业完整开发 — 第一阶段：详细技术设计与分阶段实施计划

> **前置门禁**：本文档为第一阶段交付物。**在获得你的明确确认之前，不修改任何业务代码、Proto、数据库表结构或线上集群配置。**

---

## 一、角色身份与职业架构设计（P0-01）

### 1.1 轻量、可扩展身份模型
废除用 `Gender` 混指职业的做法，统一采用 4 个正交轻量字段：

| `hero_id` | 角色名称 | `profession_id` | 职业枚举 | `gender` | `skill_set_id` | 兼容说明 |
|---:|---|---:|---|---:|---:|---|
| `0` | 男勇者 | `1` | `WARRIOR` | `0` (Male) | `1` (`101~107`) | **所有历史账号 & 老客户端默认值** |
| `1` | 女勇者 | `1` | `WARRIOR` | `1` (Female) | `1` (`101~107`) | 保留原有女勇者体验与模型 |
| `2` | 森林游侠（弓箭手） | `2` | `ARCHER` | `1` (Female) | `2` (`301~307`) | 本次核心交付的独立远程物理职业 |
| *(预留 3+)* | *(后续法师/牧师等)* | `3` / `4` | `MAGE` / `PRIEST` | `0` / `1` | `3` / `4` (`401~`, `501~`) | 仅增配置表行与资源目录项即可扩展 |

- **前后端唯一真值**：服务端通过配置表 `config/tables/heroes.json`（由 `ConfigTableCenter` 加载并支持热更校验，含编译兜底目录防止单测无文件失败）校验 `hero_id -> (profession_id, gender, skill_set_id)` 映射；客户端通过 `HeroCatalog`（`HeroDefinition` 列表）驱动选角、预览、局内模型、远端模型、输入按键与技能栏，**零散落 `if (heroId == 2)`**。
- **PlayerPrefs 平滑迁移**：`LocalIdentityStore` 新增 `Luna.HeroId`（int，默认 -1 表示未设置）；读取时若为 -1 则自动迁移旧键 `Luna.CharacterGender`（`0/1/2`）。

### 1.2 选角与局内切职权限规则（需确认）
- **登录选角确认**：玩家在登录界面选定 `hero_id` 并登录后：
  - 服务器返回 `LoginRsp.profile`（含服务端已持久化的 `hero_id` / `profession_id`）。
  - 若是**首次建号**（或玩家在选角界面显式选择了与服务端不同的角色），客户端在 `EnterMap` 前发送 `SelectHeroReq(hero_id)`，经服务端校验并落库后，以服务端返回的最新 `PlayerAttributes` 为准再进图。
  - 若玩家未修改选角（如断线重连/自动登录），直接采信服务端 `LoginRsp.profile.hero_id`。
- **局内切职按钮治理**：原 `CharacterSelectLoginFlow.cs:502-510` 的本地切换按钮改为**调用服务端 `SelectHeroReq`**（受服务端状态约束：存活、脱战 5 秒、切职冷却 10 秒），成功后再切换本地模型与技能栏，并由服务端向 AOI 广播最新外观；**彻底禁止纯客户端绕过服务端改外观或职业**。

---

## 二、数据库变更设计（P0-08，需确认后方可后续执行）

### 2.1 新增独立迁移（不修改任何历史迁移）
- 新增 `config/migrations/0007_player_hero_profession_up.sql`：
```sql
-- 0007: player_profile 增加角色外观/职业/性别字段（历史账号自动默认男勇者/战士）
ALTER TABLE player_profile
  ADD COLUMN hero_id TINYINT UNSIGNED NOT NULL DEFAULT 0 AFTER player_name,
  ADD COLUMN profession_id TINYINT UNSIGNED NOT NULL DEFAULT 1 AFTER hero_id,
  ADD COLUMN gender TINYINT UNSIGNED NOT NULL DEFAULT 0 AFTER profession_id;
```
- 新增 `config/migrations/0007_player_hero_profession_down.sql`：
```sql
-- 0007 回滚：移除角色外观/职业/性别字段
ALTER TABLE player_profile
  DROP COLUMN gender,
  DROP COLUMN profession_id,
  DROP COLUMN hero_id;
```
- **兼容性与安全约束**：
  - 所有历史账号自动获得 `(hero_id=0, profession_id=1, gender=0)`，零停服、零数据修补。
  - 同步更新 `scripts/migrate_db.sh` 的 `required_profile_cols`、`db/stores/PlayerProfileStore.cpp`（DDL、列检查、SELECT/INSERT/UPDATE/Validate）与 `test/schema_migration_test.cpp`。
  - **严格遵循纪律**：在第一阶段及未获明确授权前，**绝不对生产 MySQL 执行 DDL**。

---

## 三、Protobuf 兼容扩展设计（P0-08，需确认）

严格遵循「仅新增字段/消息、不改已有编号、不破坏 `docs/protocol/published/v1/game.desc` 兼容性、不增 `op=2 MOVE` 字节数」原则。

### 3.1 `proto/game.proto` 增量变更
```protobuf
// 1) PlayerAttributes 新增字段（旧字段 1..16 不动）
message PlayerAttributes {
  // ... 1..16 保持不变 ...
  uint32 hero_id = 17;        // 角色外观编号：0=男勇者, 1=女勇者, 2=弓箭手
  uint32 profession_id = 18;  // 职业编号：0/1=Warrior, 2=Archer
  uint32 gender = 19;         // 性别：0=Male, 1=Female
}

// 2) EntitySnapshot 新增字段（旧字段 1..15 不动）
// 注意：仅在 ENTER / EnterMap / SwitchLine / InteractPortal / FullStateSnapshot 填充；
// op=2 MOVE（FillMoveSnapshot）保持为 0（proto3 不编码默认值），零带宽开销！
message EntitySnapshot {
  // ... 1..15 保持不变 ...
  uint32 hero_id = 16;
  uint32 profession_id = 17;
}

// 3) 新增权威选角/切职协议
message SelectHeroReq {
  uint64 player_id = 1;
  uint32 hero_id = 2;
  string operation_id = 3;
}

message SelectHeroRsp {
  bool ok = 1;
  string message = 2;
  string error_code = 3;
  PlayerAttributes profile = 4;
  uint32 cooldown_ms = 5;
}

// GameRequest oneof body 新增：
//   SelectHeroReq select_hero = 90;
// GameResponse oneof body 新增：
//   SelectHeroRsp select_hero = 100;
```

### 3.2 `proto/gamedb.proto` 增量变更
```protobuf
// gdb::PlayerProfile 新增字段（旧字段 1..15 不动）
message PlayerProfile {
  // ... 1..15 保持不变 ...
  uint32 hero_id = 16;
  uint32 profession_id = 17;
  uint32 gender = 18;
}
```
> 复用 `GameDbService.LoadPlayerProfile` 与 `GameDbService.SavePlayerProfile`，无需新增 GameDB RPC；`BrpcGameDbRepository` 仅补齐 `SavePlayerProfile` 客户端封装方法。

### 3.3 协议生成与门禁同步
- 服务端：`./scripts/gen_proto.sh` 生成 C++ pb，通过 `protocol_compat_test` 与 `docs/protocol/published/v1/game.desc` 兼容性检查，通过 `./scripts/export_unity_protocol.sh` 导出 `game.proto` + `game.desc` + `protocol_manifest.json`。
- 客户端：使用 `C:\Users\dongx\FirstFPS\Tools\Luna\import_server_contract.ps1` + `generate_csharp_proto.ps1` 自动生成 `Assets/Luna/Protocol/Generated/Game.cs`，**严禁手改生成代码**。

---

## 四、弓箭手专属技能配置与数值平衡方案（P0-04，需确认）

核实 `config/tables/skills.json`（已占 `101~107`, `2001`, `2101`, `2102`）与 `config/tables/buffs.json`（已占 `1001`, `1002`, `1003`）：**`301~307` 与 `1004` 无任何 ID 冲突**。

### 4.1 技能配置表建议（`config/tables/skills.json`）
参照当前默认玩家属性（`hp=500, mp=200, attack=26, spell_power=30, crit_chance=0.12, crit_damage=1.6`）及已有战士技能（`101~107` 的 `base_damage 8~18, power_scale 0.85~1.10`），制定兼顾远程定位、手感与不破坏怪物击杀节奏的平衡方案：

| `skill_id` | 中文名 / 英文名 | 按键 | `profession_id` | `target_type` | `damage_type` | 冷却(ms) | MP消耗 | 射程(m) | 范围/宽(m) | 角度(°) | 目标上限 | 基础伤害 | 攻强倍率 | 弹道速度(m/s) | 关联Buff | 说明 |
|---:|---|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **301** | 普通射击 / Quick Shot | `Q` / `1` | `2` | `SINGLE` | `PHYSICAL` | `650` | `0` | `22.0` | `1.2` | `60` | `1` | `7` | `0.80` | `42.0` | `0` | 单体远程普攻，交替播 `attack1`/`attack2` |
| **302** | 穿透箭 / Piercing Arrow | `2` | `2` | `LINE` | `PHYSICAL` | `3000` | `14` | `26.0` | `1.8` | `0` | `5` | `13` | `0.95` | `46.0` | `0` | 直线穿透多名怪物，高亮箭矢拖尾 |
| **303** | 多重箭 / Multi-Shot | `3` | `2` | `SECTOR` | `PHYSICAL` | `4000` | `18` | `20.0` | `20.0` | `55` | `5` | `12` | `0.85` | `40.0` | `0` | 扇形 5 箭表现，服务端按扇形对每目标仅结算 1 次 |
| **304** | 箭雨 / Arrow Volley | `4` / `R` | `2` | `CIRCLE` | `PHYSICAL` | `5000` | `22` | `24.0` | `6.0` | `360` | `8` | `16` | `1.00` | `36.0` | `0` | 指定地面圆圈，客户端预瞄圈 + 空中箭雨坠落 |
| **305** | 冰霜箭 / Frost Arrow | `5` / `E` | `2` | `SINGLE` | `PHYSICAL` | `3500` | `15` | `24.0` | `1.4` | `60` | `1` | `11` | `0.85` | `40.0` | `1001` | 远程单体 + 复用 `1001 FrostSlow`（-30% 移速 3s） |
| **306** | 蓄力重箭 / Power Shot | `6` / `F` | `2` | `LINE` | `PHYSICAL` | `5500` | `20` | `28.0` | `1.6` | `0` | `3` | `22` | `1.25` | `52.0` | `0` | 固定前摇蓄力高伤穿透，播放 `powershot start→loop→end` |
| **307** | 鹰眼 / Eagle Eye | `7` / `G` | `2` | `SELF_BUFF` | `PHYSICAL` | `12000` | `18` | `0.0` | `0.0` | `360` | `0` | `0` | `0.00` | `0.0` | `1004` | 自身增益 8s：暴击率 +20%、物理攻击 +20% |

> 原有 `101~107` 仅补充 `"profession_id": 1`，**所有伤害、冷却、蓝耗、范围数值一字不改**；怪物技能 `2001/2101/2102` 保持 `"profession_id": 0` 不变。

### 4.2 Buff 扩展（`config/tables/buffs.json`）
新增 1 条自身属性增益 Buff（不改 `1001~1003`）：
```json
{
  "buff_id": 1004,
  "name": "EagleEye",
  "kind": "STAT_BUFF",
  "duration_ms": 8000,
  "tick_interval_ms": 0,
  "value": 0.20,
  "crit_chance_add": 0.20,
  "attack_pct": 0.20,
  "damage_type": "PHYSICAL"
}
```
> 同时在 `BuffRuntime` 预留 `STUN` 类型判断接口 `HasStun(buffs)`，为后续控制技能与眩晕状态校验提供统一入口。

---

## 五、动画状态机、特效对象池与资源复用方案（P0-02 / P0-03 / P0-05）

### 5.1 动作状态机映射（全部使用已核实的 BossRoom 21 段动画，零编造）
| 逻辑状态 | `Archer.controller` 真实状态名 | 触发规则与优先级 |
|---|---|---|
| 死亡（最高优先） | `fall` | `IsDead` 时立即中止攻击/蓄力/受击并锁定 `fall` |
| 复活 | `revive` | 从 `DEAD -> ALIVE` 播放一次后过渡回 `idle` |
| 眩晕 | `stunned` | 存在 `STUN` Buff 时持续循环，禁止施法动作覆盖 |
| 蓄力重箭（306） | `powershot start` → `powershot loop` → `powershot end` | 固定前摇三段连播（约 0.20s + 0.35s + 0.35s），遇死亡/眩晕立即中止 |
| 箭雨（304） | `volley` | 施放 304 时播放 |
| 冰霜箭（305） | `slowing shot` | 施放 305 时播放 |
| 穿透箭（302）/ 多重箭（303） | `powershot end` / `attack2` | 302 播重弓穿透释放 `powershot end`，303 播连射 `attack2` |
| 普通射击（301） | `attack1` / `attack2` | 交替播放，配合真实攻速节拍 |
| 鹰眼（307） | `buff` | 施放 307 时播放 |
| 轻受击 / 暴击受击 | `hitreact minor` / `hitreact critical` | 仅在非重要施法/非死亡时触发，绝不打断蓄力与大招 |
| 移动（平滑滤波） | `idle` / `walk` / `run` | 指数平滑水平速度 `speedSmooth`（`<0.25 -> idle`, `0.25..4.2 -> walk`, `>4.2 -> run`），加滞回防止阈值抖动；`applyRootMotion = false` |
| 选角展示动作 | 切换至弓箭手播 `volley` 或 `powershot end` 后回归 `idle` | 预览相机防穿地/防悬空，支持鼠标 360° 拖动 |

### 5.2 从本地 `C:\Users\dongx\BossRoom` 增量提取的官方资源清单（保留许可，不引入 NGO）
存入独立目录 `Assets/Luna/Content/BossRoomArcher/` 下对应子目录：
1. **VFX 预制体**（放入 `Resources/LunaArcher/`，确保缺失依赖材质/贴图一并校验）：
   - `fx_ChargingUpArrowFX.prefab`（306 蓄力聚能）
   - `fx_ChargedArrow2Graphics.prefab` / `fx_ChargedArrow3Graphics.prefab`（302 穿透箭 / 306 蓄力重箭弹道）
   - `FX_Archer_skill1_cast_2.prefab` / `FX_Archer_skill1_hit_2.prefab` / `FX_Archer_skill1_hit_3.prefab`
   - `FX_Archer_skill3_idle.prefab`（304 箭雨区域持续表现）
2. **弓箭手官方音效**（放入 `Resources/LunaArcher/Audio/`）：
   - `archer_attk_a.wav`、`archer_attk_b.wav`、`archer_powershot_start.wav`、`archer_powershot_end.wav`、`archer_slowing_shot.wav`、`archer_volley.wav`
3. **弓箭手官方 UI 图标**（放入 `Resources/LunaArcher/UI/`）：
   - `ui_archer_atk.png`、`ui_archer_skill1.png`、`ui_archer_skill2.png`、`ui_archer_skill3.png`、`ui_archer_symbol_active.png`、`ui_portrait_archerF_active.png`

### 5.3 发射挂点与对象池设计（零热路径 GC）
- **武器发射挂点**：优先定位骨骼 `Archer_weapon_Girl`（弓身中心偏前 `0.35m`），若找不到则回落 `Bone_RightHand`，绝不从脚下或世界原点出箭。
- **独立对象池 `ArcherVfxPool`**：
  - 启动/首次使用预热箭矢与常用 VFX，支持按 prefab key 回收复用（禁用 `ParticleSystem` 并 `Clear()` 后放回池），场景切换 `OnDisable` 统一清理。
  - **并发箭矢管理**：用固定容量列表 + `Update()` 统一推进飞行箭矢（不再用单字段 `_arrow` 与 `StopAllCoroutines()`），彻底消除连射覆写与受击断箭 Bug。
  - **远端特效限流**：全局活跃箭矢上限 32、远端粒子上限 16，防止多人同屏掉帧；保留本地与 Boss 预警全量表现。
  - **防爆光**：所有新特效实例化时复用 `CombatVfxFactory.InstantiateTamedVfx` 同款 HDR 亮度限制与内嵌点光关闭规则，确保日间场景清晰不刺眼。

---

## 六、客户端与服务端完整修改清单

### 6.1 服务端修改清单（`LunaFramework`）
| 分类 | 文件路径 | 修改内容 |
|---|---|---|
| 协议 | `proto/game.proto`、`proto/gamedb.proto` | `PlayerAttributes`/`EntitySnapshot`/`gdb::PlayerProfile` 增量字段 + `SelectHeroReq/Rsp` |
| 迁移 | `config/migrations/0007_player_hero_profession_up.sql` & `_down.sql`、`scripts/migrate_db.sh` | 新增 `hero_id / profession_id / gender` 列与校验 |
| 配置表 | `config/tables/heroes.json`（新增）、`config/tables/skills.json`、`config/tables/buffs.json` | 角色职业目录 + `301~307` 弓箭手技能 + `1004` 鹰眼 Buff + 战士 `profession_id=1` |
| 配置中心 | `runtime/config/ConfigTableCenter.h/.cpp` | 解析校验 `heroes.json`、`SkillTableRow.{profession_id, target_limit}`、`BuffTableRow.{crit_chance_add, attack_pct}`、`LINE` / `SELF_BUFF` / `STAT_BUFF` / `STUN` |
| DB 持久化 | `db/stores/PlayerProfileStore.h/.cpp`、`db/repo/BrpcGameDbRepository.h`、`db/repo/BrpcGameDbProfiles.cpp`、`game/gamedb/rpc/GameDbServiceProfiles.cpp` | `hero_id / profession_id / gender` 读写校验 + `BrpcGameDbRepository::SavePlayerProfile` |
| 命令路由 | `game/command/CommandSpec.cpp`、`runtime/dispatch/GameRequestPlayerId.cpp` | 注册 `kSelectHero`（需登录 token、走 `PlayerSerialQueue`） |
| 战斗内核 | `runtime/combat/CombatCalculator.h/.cpp`、`runtime/combat/BuffRuntime.h/.cpp`、`runtime/combat/CombatWorldSkills.cpp` | `LINE` 直线穿透判定、`target_limit` 上限、`STAT_BUFF` 伤害前叠加、`SELF_BUFF` 支持、`STUN` 拦截 |
| 逻辑业务 | `game/logic/GameLogic.h/.cpp`、`GameLogicAuth.cpp`、`GameLogicCombat.cpp`、`GameLogicSpawn.cpp`、`EntitySnapshotWriter.cpp` | `HandleSelectHero`（校验/冷却/落库/AOI 刷新）、`HandleReleaseSkill` 职业与眩晕校验、`MapEntity` 持有 `hero_id / profession_id`、`FillEntitySnapshot` 填充而 `FillMoveSnapshot` 不填 |
| AOI 实体 | `runtime/map/MapRuntime.h`、`MapRuntime.cpp`（或新增 `UpdateEntityIdentity`） | `MapEntity` 新增 `hero_id / profession_id`（2 个 `uint32_t`）及在线切职刷新 `ENTER` |
| 测试 | `test/archer_profession_test.cpp`（新增）、`test/CMakeLists.txt`、`scripts/test_unit.sh`、更新既有单测（`config_table_center_test` / `combat_calculator_test` / `schema_migration_test` / `entity_snapshot_writer_test`） | 覆盖职业校验、选角落库/冷却、301~307 判定、1004 鹰眼、MOVE 零增量、旧协议兼容 |

### 6.2 客户端修改清单（`FirstFPS`）
| 分类 | 文件路径 | 修改内容 |
|---|---|---|
| 协议 | `Assets/Luna/Protocol/Schema/game.proto`、`protocol_manifest.json`、`Generated/Game.cs`、`Runtime/Protocol/ProtocolMapper.cs` | 同步服务端导出契约，`ToAttributes` / `ToEntityDto` 映射 `HeroId / ProfessionId / Gender` |
| 身份与目录 | `Assets/Luna/Runtime/Player/HeroCatalog.cs`（新增）、`PlayerAttributeSnapshot.cs`、`LocalIdentityStore.cs`、`Auth/GameSession.cs` | 统一 `HeroDefinition` 配置驱动、`Luna.HeroId` 迁移旧 `CharacterGender`、区分本地偏好与服务端确认态 |
| 登录与选角 | `Assets/Luna/Runtime/Bootstrap/LunaClient.cs`、`Runtime/UI/CharacterSelectLoginFlow.cs` | `SelectHeroAsync` RPC、登录后按需同步选角、三卡片完整职业文案/3D 预览/360° 拖动/展示动作/局内按钮改走权威切职 |
| 模型与动画 | `Assets/Luna/Runtime/Player/PlayableScenePlayer.cs`、`Runtime/Combat/ArcherPresentation.cs`、`HeroCombatAnimator.cs`、`ArcherVfxPool.cs`（新增） | 消除剑士 VFX 泄漏、16+ 状态机平滑过渡、武器发射挂点、对象池箭矢/多重箭/箭雨/冰霜/蓄力/鹰眼与专属音效 |
| 多人同步 | `Assets/Luna/Runtime/Aoi/AoiModels.cs`、`Runtime/Player/LunaWorldBinder.cs`、`Runtime/Combat/CombatWorldPresenter.cs` | `RemoteEntityState` 持有 `HeroId/ProfessionId`、`RemotePlayerView` 按 `HeroDefinition` 生成/复用模型（不强染弓箭手原材质）、远端弓箭手技能与受击/死亡/复活表现 |
| 战斗与 UI | `Assets/Luna/Runtime/Combat/PlayerCombatController.cs`、`CombatVisualCatalog.cs`、`CombatClient.cs`、`CombatHud.cs` | 按 `HeroDefinition.SkillSlots` 动态绑定 `Q/1~7`、技能栏动态切换弓箭手技能名/图标/CD/蓝耗/不可用态/地面范围预览圈/1004 鹰眼 Buff 显示 |
| 测试 | `Assets/Luna/Tests/EditMode/ArcherProfessionTests.cs`（新增） | HeroCatalog、旧 PlayerPrefs 迁移、技能栏映射、AOI 远端模型切换与复用单元测试 |

---

## 七、分阶段实施顺序（严格串行验证，每步独立 Commit）

- **第二阶段（客户端资源、选角与模型状态机）**：
  1. 先完整备份本次涉及的 FirstFPS 文件至独立备份目录。
  2. 从 `C:\Users\dongx\BossRoom` 增量提取弓箭手 VFX / SFX / UI 图标（含 `.meta` 校验、无 Missing Script/Shader）。
  3. 落地 `HeroCatalog` + 完善 `CharacterSelectLoginFlow`（三卡片、360° 旋转、防穿地/悬空、展示动作）+ 升级 `ArcherPresentation`（16+ 状态机、发射点、平滑速度）+ 修复 `HeroCombatAnimator` 剑士 VFX 泄漏。
- **第三阶段（服务端角色身份、DB 迁移与协议兼容）**：
  1. 提交 `0007_player_hero_profession` 迁移脚本 + `PlayerProfileStore` / `GameDbServiceProfiles` / `BrpcGameDbProfiles`。
  2. 更新 `proto/game.proto` & `proto/gamedb.proto`，跑 `gen_proto.sh`、`protocol_compat_test`、`export_unity_protocol.sh`，再同步 FirstFPS 生成 `Game.cs`。
  3. 落地 `config/tables/heroes.json`、`SelectHeroReq/Rsp`（`GameLogic` 校验/冷却/落库/AOI 通知）与 `MapEntity`/`EntitySnapshotWriter`（确保 `op=2 MOVE` 0 字节增加）。
  4. 执行服务端完整门禁：`check_include_direction.py` → `LUNASERVER_JOBS=1 ./scripts/build.sh Debug` → `./scripts/test_unit.sh`。
- **第四阶段（服务端弓箭手技能 `301~307` 与权威战斗）**：
  1. `ConfigTableCenter` + `CombatCalculator`（`LINE` + `target_limit`）+ `BuffRuntime`（`STAT_BUFF` + `STUN`）+ `CombatWorldSkills` + `GameLogicCombat`（职业校验）。
  2. 写入 `skills.json`（`301~307`）与 `buffs.json`（`1004`），新增 `archer_profession_test` 覆盖所有服务端战斗与权限用例并全绿通过。
- **第五阶段（客户端技能系统、对象池特效与动态技能栏）**：
  1. 落地 `ArcherVfxPool`（箭矢/穿透/多重/箭雨/冰霜/蓄力/鹰眼对象池 + 官方音效 + 防爆光）与箭雨地面范围指示器。
  2. `PlayerCombatController` + `CombatHud` + `CombatClient` 接入 `HeroDefinition` 动态驱动 `Q/1~7` 技能栏、官方图标、MP 灰显与 `1004` 鹰眼倒计时。
- **第六阶段（多人 AOI 职业与技能同步）**：
  1. `AoiModels` + `LunaWorldBinder`（`RemotePlayerView` 按 `hero_id` 选模型、保留真实材质、休眠复用检测 `hero_id` 变更重建模型、无幽灵/双模型）。
  2. `CombatWorldPresenter` 接入远端弓箭手施法、箭矢、箭雨、受击、死亡倒地与复活表现。
- **第七阶段（完整编译、测试与真实客户端联调）**：
  1. 服务端全套门禁通过 + 确认后按授权部署/验证（不擅自重启正式集群或直接改线上库）。
  2. Unity 独立编译/EditMode 测试 + 真实 Unity 渲染截图验收（选角/待机/跑步/普攻/蓄力/箭雨/死亡复活）。
- **第八阶段（性能审查与最终交付）**：
  - 核查对象池零 GC、`op=2 MOVE` 帧长零增长、远端特效限流与完整交付文档。

---

## 八、测试与回滚方案

### 8.1 专项测试矩阵（完整覆盖任务书 17.3 全部 26 项）
- **身份/兼容（7 项）**：历史男角色登录、历史女角色登录、弓箭手选角登录、保存重登恢复、非法 `hero_id` 拒绝、跨职业技能拒绝（战士放 301 / 弓箭手放 101）、旧协议客户端兼容（`protocol_compat_test` + 缺省字段测试）。
- **战斗结算（13 项）**：301 普攻命中、攻击距离边界、302 穿透箭多目标直线判定、303 多重箭扇形判定（单目标不重复扣血）、304 箭雨圆形范围伤害、305 冰霜减速（1001 生效与过期）、306 蓄力重箭高伤、死亡取消蓄力与拒绝施法、307 鹰眼暴击/攻强提升与到期失效、冷却检查、MP 不足拒绝、重复 `client_seq` 幂等、击杀怪物与掉落幂等（`EconomyLedger`）。
- **多人同步与会话（6 项）**：AOI ENTER/LEAVE 模型创建回收、休眠对象池换职业复用不串模、断线重连保持弓箭手与技能栏、切线/跨图迁移保持弓箭手、旧连接/旧 `generation`/`fence_token` 回写保护、不可见玩家不产生幽灵特效。

### 8.2 回滚方案
1. **代码回滚**：服务端与客户端每个子阶段均独立 Commit，可用 `git revert <commit>` 单步安全回滚（禁用 `git reset --hard`）。
2. **数据库回滚**：执行 `0007_player_hero_profession_down.sql`（仅删 3 个新增列，不影响任何历史表与玩家资产）。
3. **协议回滚**：所有新增字段为 `proto3` 尾部可选字段，服务端回滚旧二进制后老/新客户端仍可正常解码通信。
4. **客户端资产回滚**：新增 BossRoom 资源隔离在 `Assets/Luna/Content/BossRoomArcher/`，且修改前已做完整独立备份目录，随时可无损还原。

---

## 九、待你确认的关键决策（确认后立即启动第二阶段）

1. **数据库迁移**：同意采用 `0007_player_hero_profession_up.sql` 在 `player_profile` 新增 `hero_id / profession_id / gender` 三列（历史账号默认 `0/1/0` 男勇者战士）？（注：仅编写并单测迁移，正式库 DDL 执行前仍会单独请示你）
2. **Protobuf 扩展**：同意在 `PlayerAttributes`（17~19）、`EntitySnapshot`（16~17，仅 `ENTER`/快照填、`MOVE` 不填）、`gdb::PlayerProfile`（16~18）新增字段，并新增 `SelectHeroReq(90) / SelectHeroRsp(100)`？
3. **301~307 技能与 1004 鹰眼数值**：第四节表格中的伤害、冷却、蓝耗、射程、目标上限和 `1004 鹰眼（+20% 暴击 / +20% 攻强 8s）` 数值是否认可，还是需要微调？
4. **局内切换角色按钮策略**：建议改为走服务端 `SelectHeroReq`（要求存活、脱战 5 秒、冷却 10 秒），成功后再切换模型与技能栏并广播 AOI；是否同意？
5. **从本地 `C:\Users\dongx\BossRoom` 增量提取**：同意补充提取上述弓箭手蓄力/箭雨 VFX、9 个官方 WAV 音效和 UI 技能图标到 `Assets/Luna/Content/BossRoomArcher/`？
