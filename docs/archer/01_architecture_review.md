# 弓箭手（Archer）职业完整开发 — 第一阶段：源码审查与架构评估

> **阶段状态**：第一阶段（只读源码审查与技术设计），尚未修改任何业务代码、协议、数据库或 Unity 资源。  
> **核实时间**：2026-12-19  
> **服务端基线（实际 HEAD）**：`93e26ed0df651cca8a409aff339f7b9782b282cf`（本地 Windows `C:\Users\dongx\Desktop\LunaFramework` 与远程 Linux `/root/project/projects/LunaFramework` 一致；注：任务书基线为 `a31add5`，当前最新提交已包含 200-bot 性能优化完整交付，按要求以最新源码为准，不回退）。  
> **客户端基线（实际 HEAD）**：`53d5418`（`C:\Users\dongx\FirstFPS`，Unity `2022.3.62f3c1`，URP `14.0.12`；工作区存在大量既有未提交修改与未跟踪资源目录，包括 `Assets/Luna/Content/BossRoomArcher`、`Assets/Luna/Runtime/Combat/`、`Assets/Luna/Runtime/UI/` 等）。  
> **Boss Room 参考工程**：`C:\Users\dongx\BossRoom`（v2.4.0，commit `e48babbbf2e903d65e08a114aac3f3eba824a94a`）。

---

## 一、核心 9 问直答（对应任务书第二十二节）

### 1. 当前弓箭手是否真正具备独立职业能力？
**否【源码确认】**。当前实现仅属于**客户端本地外观切换**：
- 身份存储：`LocalIdentityStore.cs:61-75` 仍以 `PlayerPrefs["Luna.CharacterGender"]` 保存 `0/1/2`（男/女/弓箭手），从未随登录或业务请求上报给服务端。
- 登录链路：`CharacterSelectLoginFlow.cs:368` 调用 `LunaClient.LoginFromCharacterSelectAsync(cleanName, _selectedPort)` 时未传递角色/职业标识；`LoginReq` / `RegisterReq` / `PlayerAttributes` / `player_profile` 均无 `hero_id` 与 `profession_id` 字段。
- 局内切换：`CharacterSelectLoginFlow.cs:502-510` 的局内按钮 `角色: 弓箭手 (切换)` 直接在本地循环 `(id + 1) % 3` 并调用 `PlayableScenePlayer.SpawnOrSwitchHero()`，完全绕过服务端授权与冷却校验。
- 战斗技能：`PlayerCombatController.cs:52-69` 与 `CombatHud.cs:403-415` 硬编码剑士技能 `101~107`；服务端 `GameLogicCombat.cpp:207-366` 与 `CombatWorldSkills.cpp:97-276` 没有任何职业归属校验，所有角色均可释放任意已配置技能 ID。

### 2. 当前模型和动画接入是否存在问题？
**存在 7 处明确工程缺陷【源码确认】**：
1. **剑士 VFX 泄漏叠加**：`HeroCombatAnimator.cs:140-156` 在检测到 `ArcherPresentation` 后，**仅对 `skillId == 101` 提前 `return`**；释放 `102~107` 时仍继续执行 `StartCoroutine(RunFrameSyncedVfx(...))`，导致弓箭手放技能时身上同时炸出剑士的寒冰枪/旋风斩/陨星/雷环/圣光特效。
2. **挂点包装与缩放叠乘**：`PlayableScenePlayer.cs:270-278` 实例化 `PlayerTinyHero.prefab`（男剑士）并缩放 `2.0x`，随后 `ArcherPresentation.Attach()` 遍历原有所有 `Renderer` 置 `forceRenderingOff = true`，再把 `Archer.prefab` 作为子节点按 `BodyScale = 0.75f` 挂载（世界实际缩放 `1.5x`）。旧角色骨架、武器节点与 Animator 仍在树中常驻。
3. **热路径无对象池、每帧/每箭 GC 分配**：`ArcherPresentation.cs:120-152` 每次射箭/放特效均调用 `Resources.Load<GameObject>` + `Object.Instantiate` + `Destroy(fx, 2.5f)`；且 `_arrow` 为单一字段，快速连射会覆盖前一支箭的引用；受击或禁用调用 `StopAllCoroutines()` 会把在飞箭矢协程直接中断导致浮空滞留。
4. **动画状态机覆盖不全且速度判定易抖动**：`Archer.controller` 实际已包含 **21 个状态**（`idle`, `walk start`, `walk`, `run start`, `run`, `attack1`, `attack2`, `powershot start`, `powershot loop`, `powershot end`, `slowing shot`, `volley`, `buff`, `hitreact minor`, `hitreact critical`, `stunned`, `fall`, `revive`, `revive someone`, `pickup`, `interact`），但 `ArcherPresentation.cs` 仅接入其中 11 个，缺失 `powershot start/loop/end`、`hitreact critical`、`stunned`，且 `LateUpdate` 直接用裸 `(pos - lastPos).magnitude / Time.deltaTime` 切换 `idle/walk/run`，无阻尼平滑，帧时间波动或权威微调会引起动作闪烁。
5. **模型朝向硬编码补丁**：`CharacterSelectLoginFlow.cs:157` 写死 `(_selectedGender == 2 ? 165f : 0f)`，`ArcherPresentation.Preview()` 又减 `165f`，说明预览与局内未通过统一 `HeroDefinition` 封装朝向偏移与缩放。
6. **受击与远端动画缺失**：`CombatWorldPresenter.cs:530-535` 仅对本地玩家触发 `PlayHitReaction()`，未区分轻/重受击（暴击），也不处理远端玩家受击、死亡倒地与复活。
7. **技能映射简陋**：`ArcherPresentation.Cast()` 仅 `switch` 了 `101/102/104/107`，其余全部回落 `"buff"`，尚无 `301~307` 独立动作、发射点骨骼绑定与专属音效。

### 3. 为什么其他玩家可能看不到弓箭手？
**三条链路同时断裂【源码确认】**：
1. **协议与持久化无职业字段**：`proto/game.proto` 的 `PlayerAttributes`（848-865 行）和 `EntitySnapshot`（867-889 行）均无 `hero_id` / `profession_id`；`MapEntity`（`MapRuntime.h:39-70`）未持有角色外观与职业。
2. **远端实体模型写死男剑士**：`LunaWorldBinder.cs:951-989` 与 `1028-1032` 的 `RemotePlayerView.TryAttachModel()` 永远调用 `VisualPrefab()` 返回 `catalog.thirdPersonArmature`（即男剑士 `PlayerTinyHero`），并调用 `TintRenderers(visual, _color)` 强行全模型 HSV 染色，既不读取任何职业字段，也从未挂载 `ArcherPresentation` 或切换女剑士/弓箭手模型。
3. **远端复用与战斗表现脱节**：`LunaWorldBinder.cs:535-566` 复用休眠视图（`_dormantViews`）时不会检查 `hero_id` 是否变化；`CombatWorldPresenter.cs:310-328` 收到远端 `CombatSkillCastPush` 时仅找 `HeroCombatAnimator`，远端节点没有弓箭手控制器与发射器。

### 4. 需要如何最小化修改现有协议？
采用**纯向后兼容的增量字段 + 1 对低频业务命令**方案（不改旧字段编号、不删旧字段、不改变 `op=2 MOVE` 字节数）：
- **`proto/game.proto`**：
  - `PlayerAttributes` 新增：`uint32 hero_id = 17;`、`uint32 profession_id = 18;`、`uint32 gender = 19;`（`proto3` 缺省 `0`，老客户端/老数据按规则归一化为 `hero_id=0, profession_id=1(Warrior), gender=0`）。
  - `EntitySnapshot` 新增：`uint32 hero_id = 16;`、`uint32 profession_id = 17;`（**仅在 `FillEntitySnapshot` 即 `ENTER / EnterMap / SwitchLine / InteractPortal / FullStateSnapshot` 填充；`FillMoveSnapshot` 即 `op=2 MOVE` 明确留空不填，0 字节增加！**）。
  - 新增 `SelectHeroReq` / `SelectHeroRsp`（挂载 `GameRequest` oneof `select_hero = 90`、`GameResponse` oneof `select_hero = 100`），用于在登录完成/选角确认或局内合法切职时由服务端权威校验、持久化到 GameDB、更新 `MapEntity` 并广播 AOI 刷新。
  - 可选补充 `PlayerBrief` 新增 `hero_id = 5; profession_id = 6;`、`FriendBrief` 已有 `profession = 4;` 可顺带真实填充。
- **`proto/gamedb.proto`**：
  - `gdb::PlayerProfile` 新增：`uint32 hero_id = 16;`、`uint32 profession_id = 17;`、`uint32 gender = 18;`（已有 `SavePlayerProfile` / `LoadPlayerProfile` RPC，无需新增 GameDB RPC 方法！）。
- **保持零变动的链路**：`LoginReq`、`AuthService`、`SessionService`、`BindPlayerRequest`、`ReleaseSkillReq`、`CombatSkillCastPush`、`MoveReq`、`MoveRsp` 均无需破坏性改动（`BindPlayerResponse.profile_pb` 直接透传序列化后的 `game::PlayerAttributes`，自动携带新字段！）。

### 5. 需要如何实现服务器权威职业校验？
在服务端建立**单源配置驱动**的职业/角色校验模块（建议放 `runtime/config/` 供 `ConfigTableCenter`、`GameLogic`、`CombatWorld` 复用，严格遵守模块依赖方向）：
- **角色目录（`HeroCatalog` / `heroes.json` 或配置表）**：定义合法 `hero_id`（`0=男勇者, 1=女勇者, 2=弓箭手`）→ 对应 `profession_id`（`1=Warrior, 2=Archer`）、`gender`（`0=Male, 1=Female`）、`skill_set_id` 及允许的基础属性偏移/约束。
- **技能表增加职业归属字段**：`config/tables/skills.json` 每个技能增加可选字段 `"profession_id": 0`（`0`=通用/怪物技能，`1`=Warrior 专属 `101~107`，`2`=Archer 专属 `301~307`）。缺省 `0` 兼容现有单测与怪物技能 `2001/2101/2102`。
- **`GameLogic::HandleReleaseSkill` 前置强校验**：
  1. 校验玩家存活且未被眩晕（`STUN` Buff 检查）。
  2. 校验技能存在（正式路径禁止未定义 `skill_id` 回退到默认 `fallback` 技能）。
  3. 校验 `skill->profession_id == 0 || skill->profession_id == player_profession_id`；跨职业施法一律拒绝并返回 `ERR_SKILL_PROFESSION_MISMATCH`（不扣蓝、不进 CD、不广播）。
  4. 继续复用现有冷却、MP、地图归属、`client_seq` 幂等、怪物存活与距离几何判定。
- **`SelectHeroReq` 权威切换规则**：
  - 校验 `hero_id` 在合法目录中，非法返回 `ERR_INVALID_HERO`。
  - 校验玩家非死亡状态、不在战斗保护期内（如 `now - last_combat_ms_ < 5000ms` 返回 `ERR_IN_COMBAT`）、切换冷却（如 10 秒，首次选角或同 `hero_id` 幂等不进冷却）。
  - 经 `GameDB::SavePlayerProfile`（带 `expected_stats_version` 乐观锁）原子持久化成功后，更新 `GameLogic::profiles_`、清空跨职业技能 CD/自身职业 Buff、更新 `MapEntity` 并向当前 AOI 观察者发送一次低频 `ENTER` 同步新外观。

### 6. 如何复用已有战斗内核实现 301～307 技能？
现有 `CombatWorld` + `CombatCalculator` + `BuffRuntime` + `ConfigTableCenter` 已具备 **85% 以上的底层能力【源码确认】**：
- **已有原生能力**：
  - 几何判定（`CombatCalculator.cpp:134-187`）：`SINGLE`、`SECTOR`、`CIRCLE`、`PROJECTILE`（起点到终点的胶囊线段判定）、`SELF_AOE`。
  - Buff 系统（`BuffRuntime.cpp:13-131`）：`MOVE_SPEED_MOD`（1001 减速已存在！）、`DOT`、`SHIELD`；支持 `ApplyOrRefresh`、Tick 到期通知与怪物范围广播过滤（`LUNASERVER_MONSTER_BUFF_SCOPE=1`）。
  - 伤害/暴击/减伤/仇恨/击杀/掉落幂等全套闭环。
- **仅需 4 处轻量、通用、可扩展的内核增强**（绝不复制第二套弓箭手战斗引擎）：
  1. **`LINE`（直线穿透）几何形状 + `target_limit`（命中上限）**：`CombatCalculator` 新增 `LINE`（沿施法者朝向/目标方向固定延伸 `range` 米、半宽 `radius` 米的线段胶囊，解决 `PROJECTILE` 锁定近怪时线段提前截断的问题），并在 `CombatWorld::CastPlayerSkill` 中支持 `target_limit > 0` 按距离升序截断命中目标（如 `301/305/306` 设为 `1`，彻底杜绝 `SINGLE` 无锁定目标时群伤的隐蔽边界问题；`302` 穿透箭可设 `5`，`303` 多重箭设 `5`，`304` 箭雨设 `8`）。
  2. **`STAT_BUFF`（属性增益 Buff，如 1004 鹰眼）+ `SELF_BUFF` 目标类型**：`BuffTableRow` 扩展 `kind = "STAT_BUFF"`（携带 `crit_chance_add` / `attack_pct` 或复用 `value` + `stat_mod` 字段），`CombatWorld::CastPlayerSkill` 在计算伤害前把施法者身上的生效 `STAT_BUFF` 叠加到局部 `CombatStats` 副本（不污染持久库属性），并支持 `target_type = "SELF_BUFF"`（0 伤害纯增益，走既有 `CombatBuffPush` 下发与过期通知）。
  3. **`STUN`（控制状态）Buff 扩展钩子**：`BuffRuntime::HasStun(buffs)` 检查，在 `CastPlayerSkill` 入口拦截眩晕期间施法返回 `ERR_PLAYER_CONTROLLED`，同时支持客户端播放 `stunned` 动画。
  4. **固定前摇/蓄力（306 蓄力重箭）**：遵循任务书要求“若现有协议不支持按住蓄力，优先采用固定前摇版本，不引入复杂多阶段协议”——利用现有 `ReleaseSkillReq` 触发，客户端播放 `powershot start → loop → end` 紧凑蓄力连段（或结合 `cast_time_ms` 表现），服务端完成权威结算与事件推送；若期间死亡或受控则客户端立即中止表现、服务端通过死亡/眩晕校验拦截。

### 7. 如何在不增加大量网络流量的情况下同步箭矢和箭雨？
**零新增高频弹道包，100% 复用现有低频 `CombatSkillCastPush` 事件驱动本地表现**：
- 当前线上公网出口限速 2.6 Mbps、预算 2.4 Mbps，**严禁**为每支箭矢发送位置同步包或新增弹道 RPC。
- **事件驱动链路**（已有 `GameLogicCombat.cpp:491-509`）：
  1. 施法成功时，服务端已按 `MapRuntime::ListEntityWatchers(map, caster, true)` **仅向自身及 AOI 内可见该施法者的玩家**定向推送一条 `CombatSkillCastPush`（~40 字节，含 `caster_id, skill_id, target_entity_id, origin_x/z, target_x/z, yaw, server_time_ms`）。
  2. 客户端（含本机与所有远端可见玩家）收到 `CombatSkillCastPush` 后，查询 `HeroVisualCatalog` + `CombatVisualCatalog`：
     - 根据 `skill_id`（`301~307`）驱动对应动作（`attack1/2`, `powershot`, `slowing shot`, `volley`, `buff`）。
     - 从弓箭模型真实武器发射挂点（`Archer_weapon_Girl` / `ArrowMuzzle`）从**对象池**取出箭矢/多支扇形箭/箭雨落点圈，沿 `origin → target`（或 `yaw` 扇形）在本地按 `projectile_speed`（如 36~45 m/s）独立插值飞行。
  3. **命中结算对齐策略**：
     - 服务端保持**即时权威结算**（与现有 `101~107` 一致，避免为远程技能引入易出竞态的服务端飞行定时器与复杂取消逻辑），伤害飘字/血条更新由既有 `CombatDamagePush` 驱动；客户端对远程技能可在表现层做轻量冲击对齐（箭矢高速 `38~48 m/s`，15m 飞行仅 ~0.3s；若目标已死亡或离开 AOI，箭矢飞向最后已知坐标后安全回收到对象池，绝不报错或残留幽灵特效）。
     - 远端玩家低价值特效受全局池上限约束（例如最多同时活跃 24 支箭矢、8 组箭雨粒子），保留关键预警与伤害反馈。

### 8. 如何兼容现有角色、历史数据及旧客户端？
**四层无缝向后兼容保证**：
1. **历史 MySQL 账号**：迁移 `0007_player_hero_profession_up.sql` 为 `player_profile` 新增 3 列 `hero_id TINYINT UNSIGNED NOT NULL DEFAULT 0`、`profession_id TINYINT UNSIGNED NOT NULL DEFAULT 1`、`gender TINYINT UNSIGNED NOT NULL DEFAULT 0`。所有历史账号自动归类为「男勇者 / 战士」，继续合法使用 `101~107` 技能，零人工修数。
2. **老版本客户端（不认识新字段/不发 `SelectHeroReq`）**：Protobuf3 自动忽略未知 tag；服务端默认给予 `hero_id=0, profession_id=1`，老客户端登录、移动、释放 `101~107`、接收 `EnterMapRsp / AoiDelta / FullStateSnapshotRsp` 行为与今天 100% 一致；`protocol_compat_test` 对 `docs/protocol/published/v1/game.desc` 门禁全绿。
3. **本地 `PlayerPrefs` 历史记录**：`LocalIdentityStore` 读取新版键 `Luna.HeroId` 时，若不存在则自动从旧键 `Luna.CharacterGender`（`0/1/2`）平滑迁移，旧玩家升级客户端不丢偏好。
4. **200-bot 压测脚本**：机器人账号未发 `SelectHeroReq` 时默认 `profession_id=1`（战士），其调用的 `101~107` 技能完全合法不受影响；后续亦可轻松配置部分机器人选用 `hero_id=2` 压测混合职业战斗。

### 9. 如何保证后续能够继续增加法师、牧师等职业？
采用**数据驱动（配置表 + 目录对象）而非硬编码分支**的轻量架构：
- **服务端**：新增职业只需在 `config/tables/heroes.json`（或静态配置表）增加一行 `hero_id / profession_id / default_stats`、在 `skills.json` 增加对应 `profession_id` 的技能行（如法师 `401~407`、牧师 `501~507`），`GameLogic` 与 `CombatWorld` 零 `if (profession == ARCHER)` 分支。
- **客户端**：新增统一 `HeroCatalog`（`HeroDefinition` 列表，映射 `HeroId -> ProfessionId, Gender, DisplayName, Title, WeaponLabel, RoleSummary, GameplayPrefab, PreviewPrefab, PreviewYawOffset, Scale, SkillSlotIds[8], PresentationKind`）与 `IHeroPresentation` 接口；`CharacterSelectLoginFlow`、`PlayableScenePlayer`、`RemotePlayerView`、`PlayerCombatController`、`CombatHud`、`CombatWorldPresenter` 全部按 `HeroDefinition` 与 `CombatVisualCatalog` 查表驱动，**彻底消除散落全项目的 `if (heroId == 2)` 与硬编码技能数组**。

---

## 二、现状盘点：已完成 vs 未完成

### 2.1 已完成部分（经实查确认存在）
| 模块 | 已有资产/文件 | 现状评估 |
|---|---|---|
| Boss Room 基础资源提取 | `Assets/Luna/Content/BossRoomArcher/`（含 `LICENSE.md`、`Source.md`、`Third Party Notices.md`、`Archer.prefab`、`Archer.controller`、Toon 材质/贴图/ShaderGraph、5 个基础 VFX 预制体） | 合法合规，模型网格、骨骼（含 `Archer_weapon_Girl`、`Gear_LS_Archer_Quiver_Girl`）、21 段动画及 URP 材质完整可用 |
| 选角界面三卡片雏形 | `Assets/Luna/Runtime/UI/CharacterSelectLoginFlow.cs` | 已支持 3 张卡片与 3D 预览，但信息简陋、朝向偏移硬编码、登录未上报职业、局内直接本地切换 |
| 本地角色生成雏形 | `Assets/Luna/Runtime/Player/PlayableScenePlayer.cs`、`PlayablePlayerCatalog.cs` | 已可本地挂接 `ArcherPresentation`，但把弓箭手包在男剑士 Prefab 内部，提示文案仍写死剑士技能 |
| 弓箭手初步表现 | `Assets/Luna/Runtime/Combat/ArcherPresentation.cs`、`HeroCombatAnimator.cs` | 已能播部分动画和射单箭，但无对象池、存在剑士 VFX 叠加 Bug、动作状态不全 |
| 本地偏好保存 | `Assets/Luna/Runtime/Auth/LocalIdentityStore.cs` | 仅本地 `PlayerPrefs["Luna.CharacterGender"]`，与服务端权威数据脱节 |
| 服务端战斗/配置/迁移基础设施 | `ConfigTableCenter`、`CombatWorld`、`CombatCalculator`、`BuffRuntime`、`PlayerProfileStore`、`BrpcGameDbRepository`、`scripts/migrate_db.sh`、`Tools/Luna/generate_csharp_proto.ps1` | 架构清晰、测试门禁完善，非常适合小步扩展 |

### 2.2 尚未完成部分（缺口清单）
1. **Boss Room 缺失高质量资源二次提取**（本地 `C:\Users\dongx\BossRoom\Assets` 已有，尚未提取至 `FirstFPS`）：
   - 蓄力与进阶技能 VFX：`fx_ChargingUpArrowFX.prefab`、`fx_ChargedArrow1/2/3Graphics.prefab`、`FX_Archer_skill1_cast_2/3.prefab`、`FX_Archer_skill1_hit_2/3.prefab`、`FX_Archer_skill3_idle.prefab`。
   - 弓箭手专属音效（9 个官方 WAV）：`archer_attk_a.wav`、`archer_attk_b.wav`、`archer_powershot*.wav`（4 个）、`archer_slowing_shot.wav`、`archer_volley*.wav`（2 个）。
   - 弓箭手官方 UI 图标：`ui_archer_atk.png`、`ui_archer_skill1/2/3.png`、`ui_archer_symbol_active.png`、`ui_portrait_archerF_active.png`。
2. **统一角色身份与配置目录**：`HeroId / ProfessionId / Gender / SkillSetId` 前后端数据模型与 `HeroCatalog`。
3. **角色选择界面打磨**：职业标签（定位/武器/攻击类型/简介）、选中高亮、预览防穿地/防悬空/360° 拖动、切角展示动画（拉弓/箭雨）、三分辨率适配（720p/1080p/1440p）、本地选角与服务器确认态区分。
4. **弓箭手完整动作状态机**：16+ 动作状态平滑切换、移动速度平滑滤波、死亡最高优先级、受击轻/重区分、眩晕态、非 RootMotion 权威对齐、发射点精确绑定弓箭骨骼。
5. **独立弓箭手技能 `301~307` 与 Buff `1004`**：服务端配置表、几何判定（`LINE` + `target_limit`）、`STAT_BUFF`、权威职业校验、客户端技能输入与专属对象池特效/弹道/音效。
6. **多人在线同步**：`EntitySnapshot`（`ENTER / FullStateSnapshot`）下发 `hero_id / profession_id`、`RemotePlayerView` 按 `HeroDefinition` 加载对应模型（保留原材质不乱染色、复用对象池时按 `hero_id` 切换模型）、远端弓箭手施法/箭矢/死亡/复活完整表现。
7. **数据库持久化与协议兼容**：`0007_player_hero_profession` 迁移、`PlayerProfileStore` / `GameDbServiceProfiles` / `BrpcGameDbProfiles` 读写、`SelectHeroReq/Rsp` RPC、断线重连/切线/跨 GameLogic 迁移保持职业一致。
8. **职业驱动的游戏内技能栏 UI**：动态按当前职业展示 `Q / 1~7` 弓箭手技能图标、名称、蓝耗、CD 遮罩、MP 不足灰显、范围指示器与技能说明。
9. **完整测试覆盖**：服务端单元测试 + Unity EditMode/PlayMode 测试 + 真实 Unity 渲染截图验证。

---

## 三、完整调用链追踪（源码级）

### 3.1 当前登录与进图调用链（含职业数据断点）
```text
[Unity] CharacterSelectLoginFlow.TryStartLogin() (CharacterSelectLoginFlow.cs:356)
  ├── LocalIdentityStore.SaveGender(_selectedGender)          // ❌ 仅写本地 PlayerPrefs
  └── LunaClient.LoginFromCharacterSelectAsync(name, port)    // ❌ 未传 hero_id
        ├── RegisterReq -> Gateway -> Auth -> GameDB (player_account + player_profile 默认行)
        └── LoginReq -> Gateway (GatewayLogin.cpp)
              ├── AuthService.Login (账号/密码校验)
              ├── SessionService.AcquireSession (生成 session_id/fence_token/generation)
              └── GameLogicService.BindPlayer (GameLogicPlayerBinding.cpp:119)
                    └── GameLogic::BindAuthenticatedPlayer -> GameDB::LoadPlayerProfile
                          └── 返回 BindPlayerResponse.profile_pb (序列化 game::PlayerAttributes)
                                └── Gateway 写入 LoginRsp.profile (GatewayLogin.cpp:244)
        └── LunaClient.ApplyProfile(login.Profile) -> Session.Attributes (LunaClient.cs:2322)
        └── [新设计插入点] 若本地选角与服务器已确认 hero_id 不同 -> 发 SelectHeroReq -> 落库并刷新 profile
        └── EnterMapReq -> GameLogic::HandleEnterMap -> EnterMapApplySpawn (GameLogicSpawn.cpp:202)
              ├── 构造 MapEntity（❌ 当前无 hero_id/profession_id）
              ├── MapRuntime::Enter() -> 产出 EnterMapRsp.self / aoi_snapshot & AoiPushBatch(op=1 ENTER)
              └── FillEntitySnapshot() -> 客户端 ProtocolMapper.ToEntityDto() -> AoiWorld -> LunaWorldBinder
                    └── RemotePlayerView.Spawn() -> TryAttachModel() (LunaWorldBinder.cs:951)
                          └── ❌ 写死 VisualPrefab() = 男剑士 PlayerTinyHero + TintRenderers()
```

### 3.2 当前战斗施法与广播调用链（含职业校验与特效断点）
```text
[Unity] PlayerCombatController.Update() (PlayerCombatController.cs:52-69)
  ├── ❌ 硬编码 Q/1..7 -> skillId 101..107
  └── CombatClient.CastSkillAsync(skillId, targetId, targetPos, yaw) -> ReleaseSkillReq
        └── Gateway -> GameLogicDispatch (PlayerSerialQueue + client_seq) -> GameLogic::HandleReleaseSkill (GameLogicCombat.cpp:207)
              ├── 校验：死亡态 / 冷却（❌ 缺失职业归属校验、眩晕校验、非法 skill_id 兜底放行）
              ├── CombatWorld::CastPlayerSkill (CombatWorldSkills.cpp:97)
              │     ├── 校验：存活 / MP / 扣蓝
              │     ├── 产出 CombatSkillCastEvent
              │     ├── 自增益 Buff（❌ 当前仅识别 kind == "SHIELD"）
              │     └── 遍历存活怪物 -> CombatCalculator::SkillHitsTarget (❌ 缺 LINE 与 target_limit)
              │           └── ComputeDamage -> 护盾吸收 -> 扣血/仇恨 -> Debuff -> 击杀掉落
              └── GameLogic::EmitCombatOutput (GameLogicCombat.cpp:451)
                    ├── CombatSkillCastPush -> ListEntityWatchers(include_self=true) -> 定向 Gateway Push
                    ├── CombatDamagePush -> 55m 范围（target_killed 走 reliable=true）
                    └── CombatBuffPush -> 怪物按 55m 过滤，玩家按自身/周围过滤
[Unity] CombatWorldPresenter.OnSkillCast(push) (CombatWorldPresenter.cs:306)
  ├── 本地/远端查找 Transform -> HeroCombatAnimator.PlaySkillCast(skillId, targetPos, isQuick)
  │     └── ❌ 102..107 既触发 ArcherPresentation.Cast 又泄漏播放剑士 RunFrameSyncedVfx
  └── ❌ 远端玩家无 ArcherPresentation，且无箭矢/箭雨对象池表现
```

### 3.3 跨服迁移、切线、重连链路核查（【源码确认】）
- **切线（`SwitchLine`） / 传送门（`InteractPortal`）**：`GameLogicSpawn.cpp` 重建 `MapEntity` 时从 `GetPlayerAttributes(player_id)` 读取属性。只要 `profiles_[player_id]` 持有权威 `hero_id / profession_id` 并写入 `MapEntity`，切线/传送后天然保留正确职业并经 `ENTER` 同步给新分线所有观察者。
- **断线重连（`Reconnect`）**：`GameLogicPlayerBinding.cpp:119-145` 执行 `BindAuthenticatedPlayer` 返回 `profile_pb`，`MapRuntime::Reconnect` 恢复已有 `MapEntity`；若 `need_enter_map=true`，客户端再发 `EnterMap` 重建 `MapEntity`。两条路径均能完整恢复职业与外观。
- **跨 GameLogic 迁移（`ExportPlayerSnapshot / ImportPlayerSnapshot`）**：`GameLogicMigration.cpp` 迁移前目标节点已先 `BindPlayer`（加载 GameDB 权威 `player_profile`），`Export` 导出背包/CD/`last_client_seq` 与 `public_full_snapshot`。只要 `SelectHero` 先落库 GameDB，跨节点迁移天然强一致，无需修改 `PlayerTransferSnapshot` 校验和语义。
