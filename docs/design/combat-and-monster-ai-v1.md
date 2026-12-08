# 权威战斗、技能结算与怪物 AI 策划与双端实施文档（v1）

- **适用仓库**：
  - 服务端：`LunaFramework`（C++17 / `GameLogic` + `MapRuntime` + `ConfigTableCenter` + `GameDbAssetStore`）
  - 客户端：`C:\Users\dongx\FirstFPS`（Unity URP / `Assets/Luna/Runtime/`）
- **设计目标**：在现有分布式 MMO 底座之上，补齐**服务端权威战斗结算、Buff 系统、怪物 AI 状态机与刷怪器、以及 Unity 客户端解耦表现层**，形成可双人同屏联机验收的完整战斗闭环。
- **核心工程原则**：
  1. **服务端唯一权威**：伤害、冷却、蓝耗、命中范围、仇恨、死亡、复活、掉落全部由 `GameLogic` 计算与判定；客户端只上报输入并播放表现。
  2. **逻辑与美术彻底解耦（灰盒先行）**：客户端通过 `CombatVisualCatalog`（ScriptableObject）将 `monster_template_id` / `skill_id` 映射到 Prefab、动画与特效。先用工程现有资源跑通联机闭环，导入正式免费美术包后仅替换配置，不改业务代码。
  3. **复用现有底座，不重复造轮子**：
     - 怪物直接复用 `MapRuntime` 的网格碰撞与 AOI 广播；
     - 技能/怪物/刷怪/Buff 表全部纳入 `ConfigTableCenter` 实现 `SIGHUP` / 管理口无停服热更新；
     - 怪物击杀掉落直接走 `GameDbAssetStore` + `EconomyLedger` 同事务入包记账；
     - 协议扩展严格遵守 `scripts/check_public_protocol.sh` 向后兼容规则。

---

## 一、战斗核心规则与数值设计（策划案）

### 1.1 玩家基准属性（对齐现有 `config/player_profile_defaults.conf`）

| 属性 | 默认值 | 说明 |
|---|---|---|
| `hp / max_hp` | `100 / 100` | 生命值；降至 `0` 进入 `DEAD` 状态 |
| `mp / max_mp` | `100 / 100` | 法力值；技能施放消耗 |
| `attack` | `10` | 物理攻击力 |
| `spell_power` | `10` | 法术强度 |
| `defense` | `5` | 物理防御 |
| `magic_resistance` | `5` | 魔法抗性 |
| `crit_chance` | `0.05` | 暴击率（`0.0 ~ 1.0`） |
| `crit_damage` | `1.5` | 暴击伤害倍率 |
| `move_speed` | `10.0` | 移动速度（m/s） |
| `attack_speed` | `1.0` | 攻击速度倍率 |

**自然恢复规则（由服务端 1s 周期结算）**：
- 存活玩家每秒恢复 `3 MP`（不超过 `max_mp`）；
- 脱战（最近 `5000ms` 未造成且未受到伤害）的存活玩家每秒恢复 `5% max_hp`（向下取整，至少 `1`）。

### 1.2 统一伤害与减伤公式

对任意一次命中判定（物理 `PHYSICAL` / 法术 `MAGICAL`）：

```text
power      = (damage_type == PHYSICAL) ? caster.attack : caster.spell_power
resist     = (damage_type == PHYSICAL) ? target.defense : target.magic_resistance
raw        = skill.base_damage + power * skill.power_scale
mitigation = resist / (resist + 50.0)          // 平滑递减，防负数与 100% 免疫漏洞
is_crit    = (rng(0..1) < caster.crit_chance)
crit_mult  = is_crit ? caster.crit_damage : 1.0
damage     = max(1, round(raw * (1.0 - mitigation) * crit_mult))
```

- **护盾吸收**：若目标持有 `SHIELD` 类 Buff，优先扣除护盾吸收量，剩余伤害扣减 `hp`。
- **死亡与复活**：
  - 当玩家 `hp == 0`：置 `life_state = "DEAD"`，清空 Buff 与仇恨，服务端禁止移动（返回 `ERR_PLAYER_DEAD`）与施法；
  - 客户端弹出复活面板，玩家点击后发送现有 `RespawnReq`，服务端将其传送至地图安全点、恢复满血满蓝并切回 `life_state = "ALIVE"`。

### 1.3 玩家 MVP 技能表（3 个代表性技能，覆盖全形态）

| `skill_id` | 名称 | 形态与目标 | 伤害类型 | 射程 / 范围 | CD | 蓝耗 | 基础伤害 + 倍率 | 附加效果 | 预估对普通小怪伤害 |
|---|---|---|---|---|---|---|---|---|---|
| `101` | **顺劈斩 (Slash)** | 近战前方 `120°` 扇形瞬发 | `PHYSICAL` | 半径 `3.5m` | `800ms` | `0` | `8 + 1.2 * attack` | 无（普攻主力，直接复用现有双手剑动画） | ~18~20（暴击 ~28） |
| `102` | **火球术 (Fireball)** | 远程指向/目标点弹道溅射 | `MAGICAL` | 射程 `16m`，爆炸半径 `1.8m` | `2500ms` | `15` | `18 + 1.8 * spell_power` | 飞行时间按距离估算 `dist / 24m/s` 后结算 | ~33~35（暴击 ~50） |
| `103` | **旋风震击 (Whirlwind)** | 自身周围 `360°` 圆形 AOE | `PHYSICAL` | 半径 `4.5m` | `8000ms` | `20` | `15 + 1.5 * attack` | 命中目标附加 `Buff 1001`（减速 30%，持续 3s） | ~28（群攻控场） |

### 1.4 怪物与副本 Boss 数值表（3 个模板）

| `template_id` | 名称 | 分布地图 | 定位 | HP | 攻击 / 法强 | 双抗 | 移速 | 警戒 / 脱战半径 | 攻击距离 / CD | 特殊技能 | 刷新间隔 | 掉落 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `1001` | **森林史莱姆 / 兽人步兵** | `1002` 野外 | 近战小怪 | `100` | `12 / 0` | `4 / 2` | `5.5` | `8m / 22m` | `2.4m / 1600ms` | 普攻 | `15s` | 金币 `1001` × 5~12，30% 掉红药 `2001` × 1 |
| `1002` | **幽暗法师 / 哥布林射手** | `1002` 野外 | 远程小怪 | `75` | `0 / 14` | `2 / 6` | `5.0` | `12m / 24m` | `10m / 2200ms` | 远程法球 | `20s` | 金币 `1001` × 8~15，30% 掉蓝药 `2002` × 1 |
| `2001` | **遗迹守卫 Boss** | `2102` 副本 | 副本 Boss | `600` | `18 / 22` | `15 / 15` | `6.0` | `12m / 30m` | `3.2m / 1800ms` | 每 `10s` 放 `2001 烈焰震击`（脚下 `4.5m` 红圈预警 `1.5s`，结算 `42` 法伤） | 副本不重生 | 必掉金币 `1001` × 50 + 铁剑 `3001` × 1（仇恨前 3 名存活玩家均分/各发） |

### 1.5 Buff 模板表（MVP 3 类）

| `buff_id` | 名称 | 类型 | 持续时间 | 周期 | 数值效果 |
|---|---|---|---|---|---|
| `1001` | 冰霜减速 | `MOVE_SPEED_MOD` | `3000ms` | — | 移动速度 `-30%`（叠加刷新时长，不叠层） |
| `1002` | 灼烧 | `DOT` | `4000ms` | `1000ms` | 每秒造成 `6` 点法术伤害 |
| `1003` | 圣光护盾 | `SHIELD` | `6000ms` | — | 吸收 `35` 点伤害 |

### 1.6 怪物 AI 状态机与仇恨规则

```mermaid
stateDiagram-v2
    [*] --> IDLE_PATROL
    IDLE_PATROL --> CHASE: 视野/警戒圈内发现存活玩家 或 受到伤害
    CHASE --> ATTACK: 进入技能射程且冷却就绪
    CHASE --> CAST_TELEGRAPH: Boss 预警技能就绪
    ATTACK --> CHASE: 攻击完成且目标仍在脱战半径内
    CAST_TELEGRAPH --> CHASE: 预警倒计时结束并完成范围结算
    CHASE --> RETURN: 目标死亡/离图 且 仇恨表为空，或 距出生点 > leash_radius
    ATTACK --> RETURN: 距出生点 > leash_radius 或 无有效仇恨目标
    RETURN --> IDLE_PATROL: 回到出生点附近（满血、清仇恨、回血无敌）
    IDLE_PATROL --> DEAD: hp == 0
    CHASE --> DEAD: hp == 0
    ATTACK --> DEAD: hp == 0
    CAST_TELEGRAPH --> DEAD: hp == 0
    DEAD --> IDLE_PATROL: respawn_sec 倒计时结束（野外地图）
```

- **仇恨表（Threat Table）**：每个怪物维护 `player_id -> threat`；首次发现目标加基础仇恨 `10`，玩家造成 `1` 点伤害加 `1` 点仇恨；始终锁定仇恨最高且存活同图的玩家。
- **脱战重置（Leash）**：怪物离出生点超过 `leash_radius` 进入 `RETURN` 状态，移速提升至 `1.4x` 直线回点、期间免疫伤害并清空仇恨，到达出生点后满血切回 `IDLE_PATROL`。
- **移动防穿墙**：怪物追击与巡逻复用 `MapStaticData` 网格行走校验，不穿障碍物。

---

## 二、Unity 免费美术资源采购清单（客户端准备）

> **渲染管线注意**：`C:\Users\dongx\FirstFPS` 使用 **URP**（`TerrainDemoScene_URP`）。从 Unity Asset Store 导入免费包后，若材质呈洋红色，在 Unity 顶部菜单执行 `Window → Rendering → Render Pipeline Converter → Built-in to URP` 一键转换材质即可。

### 2.1 工程内已有、可直接复用做灰盒联调的资源
- **玩家近战动作**：`Assets/ExplosiveLLC/RPG Character Mecanim Animation Pack FREE/Animations/2Hand-Sword/`（已含 `Attack1~11`、`GetHit`、`Knockdown`、`DiveRoll`、`Idle`、`Run`）
- **灰盒怪物模型**：`Assets/FPS/Prefabs/Enemies/Enemy_HoverBot.prefab`、`Enemy_Turret.prefab`
- **基础场景**：`MainScene`（1001）、`TerrainDemoScene`（1002）

### 2.2 建议从 Unity Asset Store 免费区下载的资源包（按需 2~3 个即可）

| 用途 | 推荐免费包名（Asset Store 搜索关键词） | 对应模板 | 必备动画 / 规格 |
|---|---|---|---|
| **近战小怪（史莱姆/龟壳）** | `RPG Monster Duo PBR Polyart`（Dungeon Mason，免费） | `M1001` | Idle、Walk/Run、Attack01、GetHit、Die |
| **兽人近战 / 巫妖远程 / Boss** | `Mini Legion Grunt PBR HP Polyart` + `Mini Legion Lich PBR HP Polyart`（Dungeon Mason，免费） | `M1001` / `M1002` / `M2001` | Idle、Walk、Attack01/02、GetHit、Die（风格完全统一） |
| **技能与命中特效（VFX）** | `Cartoon FX Remaster Free`（Jean Moreno，免费，原生支持 URP） | `101` 斩击、`102` 火球/爆炸、`103` 震击波、`2001` Boss 火焰 | 粒子 Prefab（自动销毁或池化） |
| **可选：玩家人形模型与武器** | `RPG Tiny Hero Duo PBR Polyart`（Dungeon Mason，免费，含剑盾与完整动画） | 玩家角色替换 | Humanoid 骨骼，可直接套用 `ExplosiveLLC` 动画 |

### 2.3 美术资产导入规范（确保零代码替换）
1. 统一定位到 `Assets/Luna/Content/Combat/` 下按 `Monsters/`、`Vfx/`、`Audio/` 归档；
2. 每个怪物 Prefab 统一挂载标准 Animator Controller 参数：
   - `Float Speed`（`0` 待机，`>0.1` 移动）
   - `Trigger Attack`、`Trigger Cast`、`Trigger Hit`、`Bool Dead`
3. 挂点约定：头顶血条挂点命名为 `HpBarAnchor`，施法/受击点命名为 `HitAnchor`（未建则由代码按 Collider 高度自动回退计算）。

---

## 三、双端协议与配置表规格（Phase 1 契约）

### 3.1 `proto/game.proto` 增量扩展（严守向后兼容）

仅追加新字段/新消息，不修改、不删除、不复用既有字段编号（每次修改后跑 `./scripts/check_public_protocol.sh` 校验）：

1. **实体快照与 AOI 实体扩展**（区分玩家与怪物，携带血蓝与存活态）：
   - `EntitySnapshot` / `AoiEntity` 增量字段：
     - `uint32 entity_type = ...`（`0 = PLAYER`，`1 = MONSTER`）
     - `uint32 template_id = ...`（怪物模板 ID，玩家为 `0`）
     - `int32 hp = ...`、`int32 max_hp = ...`、`int32 mp = ...`、`int32 max_mp = ...`
     - `string life_state = ...`（`"ALIVE"` / `"DEAD"`）
     - `string display_name = ...`（怪物或角色显示名）
2. **施法请求扩展（`ReleaseSkillReq` / `ReleaseSkillRsp`）**：
   - `ReleaseSkillReq` 增量字段：`uint64 target_entity_id = 5;`、`float target_z = 6;`、`float cast_yaw = 7;`、`uint64 map_instance_id = 8;`
   - `ReleaseSkillRsp` 增量字段：`string error_code = 4;`、`int32 remain_mp = 5;`
3. **新增战斗广播消息（复用现有 `ServerPushEnvelope` / `AoiDelta` 投递）**：
   - `CombatSkillCastPush`：`caster_id`、`caster_type`、`skill_id`、`target_entity_id`、`origin_x/z`、`target_x/z`、`yaw`、`server_time_ms`
   - `CombatDamagePush`：`attacker_id`、`attacker_type`、`target_id`、`target_type`、`skill_id`、`damage`、`is_crit`、`shield_absorbed`、`target_hp`、`target_max_hp`、`target_killed`
   - `CombatTelegraphPush`：`telegraph_id`、`caster_id`、`skill_id`、`center_x`、`center_z`、`radius`、`trigger_at_ms`
   - `CombatBuffPush`：`target_id`、`target_type`、`buff_id`、`active`、`expire_at_ms`
   - `CombatLootPush`：`monster_id`、`template_id`、`grants`（复用道具摘要，提示客户端飘掉落提示并刷新背包）

### 3.2 服务端热更新配置表（接入 `ConfigTableCenter`）

目录：`config/tables/`（支持 `SIGHUP` 与 `POST /api/admin/config/reload` 原子热更）：
- `config/tables/skills.json`：扩充 `damage_type`、`target_type`（`SECTOR`/`CIRCLE`/`PROJECTILE`/`SELF_AOE`）、`range`、`radius`、`angle_deg`、`base_damage`、`power_scale`、`cooldown_ms`、`mp_cost`、`telegraph_ms`、`buff_id`
- `config/tables/monsters.json`：怪物属性、AI 半径、技能列表、复活秒数、掉落表
- `config/tables/spawns.json`：按 `map_template_id` 配置刷怪点坐标 `(x, z)`、刷怪数量、巡逻半径
- `config/tables/buffs.json`：Buff 类型、持续时间、周期与数值

---

## 四、模块架构与目录规划

### 4.1 服务端新增模块（`LunaFramework`）

遵循 `scripts/check_include_direction.py` 分层规则，新增独立子域 `runtime/combat/`（`game` 与 `apps` 可引用，`runtime/combat` 不反向引用 `game`）：

| 文件 | 职责 |
|---|---|
| `runtime/combat/CombatTypes.h` | `EntityKind`、`CombatStats`、`BuffInstance`、`DamageResult`、`CombatEvent` 等纯数据结构 |
| `runtime/combat/CombatCalculator.{h,cpp}` | 伤害/减伤/暴击公式、扇形/圆形/距离几何命中判定（纯函数，无状态） |
| `runtime/combat/BuffRuntime.{h,cpp}` | Buff 添加/刷新/护盾吸收/周期 DOT 结算/到期清理 |
| `runtime/combat/MonsterAiFsm.{h,cpp}` | 怪物实体、仇恨表、状态机（`IDLE/PATROL/CHASE/ATTACK/CAST_TELEGRAPH/RETURN/DEAD`）、脱战回血、刷新器 |
| `runtime/combat/CombatWorld.{h,cpp}` | 按 `map_instance_id` 管理怪物、预警圈（Telegraph）与玩家战斗态；200ms Tick 驱动，输出结构化 `CombatEvent` 列表交给 `GameLogic` 广播与掉落发奖 |

### 4.2 客户端新增模块（`C:\Users\dongx\FirstFPS\Assets\Luna\Runtime\Combat\`）

避免继续膨胀 `LunaClient.cs`，战斗表现独立模块化：

| 文件 | 职责 |
|---|---|
| `CombatVisualCatalog.cs` | ScriptableObject 视觉映射表（怪物 Prefab、技能动画 Trigger、施法/命中/弹道 VFX、音效） |
| `CombatStateStore.cs` | 客户端只读战斗状态缓存（自身血蓝/存活/CD/Buff、当前选中目标、怪物实体状态） |
| `MonsterEntityView.cs` | 怪物实例渲染、复用 `AoiInterpFollow` 平滑位移、Animator 状态驱动、头顶血条 |
| `PlayerCombatController.cs` | 输入监听（左键 / `1`/`2`/`3` 快捷键 / Tab 切目标）、发 `ReleaseSkillReq`、起手动作与预测反馈 |
| `CombatVfxPresenter.cs` | 消费 `CombatSkillCastPush` / `CombatDamagePush` / `CombatTelegraphPush`，播放弹道、爆炸、伤害飘字、红圈预警 |
| `CombatHud.cs` | 血蓝条、3 格技能栏与实时 CD 遮罩、目标血条、死亡复活弹窗（调用 `RespawnReq`） |

---

## 五、分阶段实施路线与验收标准（Checklist）

> **推进原则**：每个 Phase 结束都必须达成**可独立编译、可自动化测试、可提交推送**的闭环状态，绝不留半成品。

### Phase 0：策划案与美术清单（本阶段）
- [x] 输出本设计文档 `docs/design/combat-and-monster-ai-v1.md`
- [ ] 你确认技能/怪物数值方向，并在 Unity Asset Store 挑选/收藏免费资源包（可与 Phase 1~3 并行）

### Phase 1：协议与配置表定稿（已完成 `28a725c`）
- [x] 增量更新 `proto/game.proto`，通过 `./scripts/check_public_protocol.sh` 兼容性校验（415 字段全兼容）
- [x] 扩展 `ConfigTableCenter` 支持加载、跨表引用校验与原子热更 `skills.json`、`monsters.json`、`spawns.json`、`buffs.json`
- [x] 新增 `config/tables/{monsters,spawns,buffs}.json` 并完善 `skills.json`
- [x] 通过 `Tools/Luna/import_server_contract.ps1` 同步协议到 `C:\Users\dongx\FirstFPS`，通过 `check_protocol_contract.ps1`
- **验收结果**：`config_table_center_test`、`protocol_compat_test`、`check_public_protocol.sh` 全绿。

### Phase 2：服务端权威战斗与结算（已完成 `c8eb7fd`）
- [x] 实现 `CombatCalculator`、`BuffRuntime`、`CombatWorld` 核心玩家施法与结算链路
- [x] 将 `GameLogic::HandleReleaseSkill` 升级为完整权威施法（校验存活/MP/CD/射程 → 扇形/圆形/弹道命中 → 伤害/护盾/暴击/Buff → 定向广播 `CombatSkillCastPush` & `CombatDamagePush`）
- [x] 补齐玩家死亡状态拦截（`DEAD` 禁移动/禁施法）与 `RespawnReq` 满血复活联动
- [x] 新增单元测试 `test/combat_calculator_test.cpp`、`test/combat_skill_flow_test.cpp`
- **验收结果**：远端 Linux `-Werror` 0 告警，86/86 单元单测 100% PASS。

### Phase 3：服务端怪物 AI、刷怪器与掉落闭环（已完成 `9b8881d`）
- [x] 实现 `MonsterAiFsm`（巡逻、警戒追击、动态切仇恨、近战/远程攻击、Boss 红圈 Telegraph 1.5s 延迟结算与灼烧 DOT、脱战免疫加速回血、死亡尸体清理与野外定时重生）
- [x] 怪物实体经 `CombatWorld` 注入 `EnterMapRsp` / `FullStateSnapshotRsp` / `AoiDelta`，移动复用 `MapStaticData::IsWalkable` 防穿墙并贴墙滑动
- [x] 击杀掉落接入 `BrpcGameDbRepository::ApplyAssetMutation` + `EconomyLedger` 并推送 `CombatLootPush`
- [x] 新增单元测试 `test/monster_ai_fsm_test.cpp`（覆盖追击、切仇恨、脱战免疫回血、红圈躲避/命中+灼烧、防穿墙、玩家死亡复活）
- **验收结果**：远端 Linux `-Werror` 0 告警，`ctest -L unit` 87/87 PASS，`test_unit.sh` PASS。

### Phase 4：Unity 客户端战斗模块与美术资产管线（已完成）
- [x] 在 `C:\Users\dongx\FirstFPS\Assets\Luna\Runtime\Combat\` 实现 `CombatVisualCatalog`、`CombatStateStore`、`CombatClient`、`MonsterEntityView`、`CombatWorldPresenter`、`PlayerCombatController`、`CombatHud`
- [x] 对接 `LunaClient` 收包分发与 `AoiModels` / `ProtocolMapper` / `LunaWorldBinder`（与远程玩家视图完全隔离）
- [x] 新增 `Assets/Luna/Editor/Combat/CombatVisualCatalogEditor.cs`（菜单 `Tools/Luna/Combat/Create or Refresh Combat Visual Catalog`），已自动生成 `Assets/Resources/CombatVisualCatalog.asset` 并绑定内置 3D 模型、粒子 VFX 与音效；`MonsterEntityView` 拓扑剥离单机 FPS AI 组件，0 Console 报错
- [x] 新增 `Assets/Luna/Tests/EditMode/CombatClientTests.cs`（3/3 PASS，exit=0）

### Phase 5：远端实机联机部署与终验（自动化联机闭环已完成 ✅，可选免费美术替换与 Unity 手动试玩就绪）
- [x] 修复 `scripts/start_formal.sh` 正式模式健康检查等待逻辑（`/health/live` + TCP 端口就绪）与 `GameLogicMap.cpp` 地图 `1002` 真人玩家出生点分散范围（真人仅在出生点 `4m` 内随机，距刷怪点约 `20m`；250 格全域分散仅用于压测 `load_bot`）
- [x] 在远端 Linux 主机（`124.222.244.169`）完成编译、MySQL 迁移（`0001..0006`）并拉起 9 进程正式集群（`2×session + 2×gamedb + 1×globalservice + 2×gamelogic + 2×gateway`，全部 `/health/ready` 返回 `ready:true`；公网游戏口 `8081 / 8083`，公网监控 `http://124.222.244.169:8094/monitor`）
- [x] 远端实机双网关 E2E 联机验证通过：
  - Player A（`gw-0:8081`）与 Player B（`gw-1:8083`）同入 `1002` 实例并看见 5 只活怪，跨网关同步施法、伤害、`FrostSlow` Buff、怪物反击与击杀；
  - 击杀掉落（`1001` 金币 ×12、`2001` 血瓶 ×1）实时推送 `CombatLootPush`，并已在 MySQL `player_asset_bag` 与 `economy_ledger` 核对到幂等键与 `trace_id`（`combat:loot:1000000001:1:114833:*`）；
  - 无停服 `SIGHUP` 热更新验证通过：`skills.json` 技能 `101` 冷却 `800ms -> 950ms` 后双 `gamelogic` 原子切换版本，实机 `ReleaseSkill(101)` 即时返回 `cooldown_ms=950`，随后恢复 `800ms` 并 `SIGHUP` 校验 `bundle_sha256` 还原一致。
- [x] 核对 Unity 客户端 `C:\Users\dongx\FirstFPS` 配置：`LunaClientConfig.asset` 已指向 `124.222.244.169:8081 / 8083`（`mapTemplateId=1002`），`protocol_manifest.json` 协议哈希与远端一致，`CombatVisualCatalog.asset` 与 EditMode 单测 `3/3 PASS`
- [ ] （可选 / 人工）打开 Unity 编辑器进入 `TerrainDemoScene` 点击 Play 亲自试玩（`1/2/3/Q`、点击选怪、Boss `2102` 红圈躲避）；如需正式免费美术包，从 Unity Asset Store 导入并 URP 转换后点击 `Tools/Luna/Combat/Create or Refresh Combat Visual Catalog` 一键自动替换 Prefab/VFX
