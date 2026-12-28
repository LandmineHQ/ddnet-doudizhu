# 架构与投影机制

这套斗地主没有修改客户端，也没有扩展网络协议。它复用了原版 DDNet 的快照对象，把牌、按钮、牌桌和提示都渲染成"看起来像 tee 的东西"，再由每个客户端按自己的视角解读。这一页说明这个取舍带来的约束，以及代码是怎么绕过这些约束的。

## 一、为什么走投影

改客户端意味着维护一个分叉、处理多平台构建、跟随上游协议变化。相比之下，服务端能控制的东西已经足够：快照里每个对象有 id、坐标、朝向、皮肤、名称和队伍。把这些字段排布到合适的位置，客户端就会把它们画成 tee。

代价是：

- 所有投射物都必须是合法快照对象，字段取值范围受协议限制。
- 一张快照里的 id 数量受 `MAX_CLIENTS` 约束，牌、按钮、身份标签都要挤进同一个 id 空间。
- 客户端会绘制它认为固定的装饰（血条、名称、武器），必须逐项关掉。

## 二、服务端权威的牌局

`CTableSession` 是唯一的牌局状态持有者：

- 座位、手牌、当前出牌、阶段、倍数、得分。
- 所有状态变更都经过带校验的入口：`Bid`、`Rob`、`DeclineRob`、`Reveal`、`DeclineReveal`、`Play`、`Pass`、`Double`、`Ready`。
- 校验失败返回错误字符串，控制器把它显示给玩家，状态不变。

控制器 `CGameControllerDouDizhu` 不直接改牌局，它只做三件事：把客户端输入翻译成 session 调用、把 session 状态翻译成每个客户端该看到的投影、把 AI 决策当作一种输入喂给同一个 session。

AI 因此与真人走完全相同的入口。它没有后门，也不会产生真人无法产生的动作。

## 三、逐客户端投影

<figure class="ddz-figure">
<img class="ddz-art" src="/images/projection.png" alt="同一份牌局按观看者生成三份投影：相对座位决定几何，手牌可见性决定内容，朝向按视角换算" width="1440" height="760">
<figcaption>左边的 `CTableSession` 只有一份，右边每个观看者各得到一份 `CProjection`。</figcaption>
</figure>

[查看原尺寸图（1440×760）](/images/projection.png)

`Snap` 对每个客户端单独生成一份 `CProjection`：

```
Snap(SnappingClient)
  ├── UpdateVisualIds(SnappingClient)        分配该视角用的快照 id
  ├── UpdateFreezeWindows(Tick)              结算倒计时
  ├── 选择 Flow                              LANGUAGE / RESOURCE / VERIFICATION / LOBBY / SEATED / SPECTATOR
  ├── BuildProjection(...)                   生成 tee 列表
  └── SnapProjection(...)                    把每个 tee 写成四类快照对象
```

同一个牌局，三个座位和旁观者各自拿到一份画面。区别在于：

- **相对座位**：所有几何以观看者自己的座位为基准。`RelativeSeat(Seat, ViewerSeat, SeatCount)` 在 `ViewerSeat < 0`（旁观）时直接返回原座位，所以旁观的相对座位就是绝对座位。
- **手牌**：只有 `SEATED` 且相对座位为 0 时才生成手牌投影。旁观者没有手牌，只看到三个方向的牌数。
- **朝向**：`LookDirection(FromRelative, ToRelative, ...)` 把绝对朝向换算到观看者坐标系，所以同一次"看向 A"在不同视角里角度不同。

## 四、id 空间与借用

原版协议里一张快照的 id 是 `0..MAX_CLIENTS-1`。这套实现把第三方牌全部塞进这个空间，用一个显式的分配表管理：

- `CVisualId` 给每类对象一段固定的 id 区间：头像、手牌、按钮、资源条目、提示、验证候选。
- `CVisualId::COUNT` 有 `static_assert(COUNT <= MAX_CLIENTS)` 兜底。
- 每个真实客户端都由原版 `CPlayer::Snap` 输出 `ClientInfo`/`PlayerInfo` 留在计分板中，因此 `UpdateVisualIds` 保留所有在局真实客户端的 id，并按当前视角用 `BuildAllowedVisualSlots` 只映射该视角实际会用到的槽位；未使用的槽位保持 `-1`。`BuildVisualIdMapForSlots` 在分配优先级上保持头部槽位优先于尾部对手牌背（满员时只截断尾部牌背），同时匹配原版客户端按 `ClientId` 升序绘制的顺序，把保留下来的槽位锚定在空闲 id 空间高端并排为三层：人物槽（`Avatar`/`Spectator`，仅 `ViewProjectsPeople(View)` 为真即 `SEATED`/`SPECTATOR`/`LOBBY` 时）在最低段 → 对手牌背居中 → 其余 UI/交互槽（含单独借用的托管按钮）在最顶端。这样头像不会盖住牌面或按钮，重叠牌扇保持升序层序，且低 id 端增删玩家不会让 UI 槽位整体位移。`RESOURCE` 视图借用 `Avatar`/`Spectator` 放皮肤网格，`ViewProjectsPeople(RESOURCE)` 为 `false` 以维持原有层序。
- 控制器复用的 `m_ProjectionInput` 在 `UpdateProjectionInput` 与 `UpdateLobbyProjectionInput` 开头统一调用 `ResetProjectionViewFlags`，清除包括 `m_VerificationVisible`/`m_pVerification` 在内的所有互斥视图标志，避免新进验证码房间的玩家污染上桌玩家的按钮位置（`ButtonPosition` 在 `m_VerificationVisible` 为真时会把槽位 1 移到确认坐标 `(0, 300)`）。`BuildProjection` 对 `ViewerSeat >= 0` 也直接使用 `CLayout::ButtonOffset` 作为纵深防御。
- 座位标签的槽位是借来的：`SeatLabel(Relative)` 复用 `SeatToggle` 的区间，`SelfSeatLabel()` 复用 `SeatToggle(1)`。上桌和旁观视角都不投影 switch 按钮，所以这个借用不会冲突；大厅投影虽然会用到 switch，但不构造座位标签，因此跨视图复用成立。

借用槽位时必须保证同一份快照里该 id 只出现一次，这一点有单元测试守着。

## 五、四类快照对象

每个投影 tee 写成四个对象，缺一不可：

| 对象 | 作用 | 关键处理 |
| --- | --- | --- |
| `CNetObj_ClientInfo` | 名称、皮肤、颜色 | 非人物对象的名称与氏族置空，避免名称牌盖住牌面 |
| `CNetObj_PlayerInfo` | 队伍、分数 | 真实玩家由原版 `CPlayer::Snap` 输出（含尚未完成验证码的玩家）进入玩家列表；所有投影对象（头像、旁观头像、牌、按钮、聊天替身）统一用蓝队，不进入玩家或旁观列表（原版 0.6 客户端旁观菜单 `CSpectator::OnRender` 仍会列出所有非 `TEAM_SPECTATORS` 项，属不改客户端前提下的既有协议限制）；真实玩家的分数位显示积分（不计时间，也不写 clan），超出显示范围只截断显示值 |
| `CNetObj_Character` | 坐标、朝向、动作 | 所有投影对象 `m_Weapon = -1`、`m_AttackTick = 0`，不画武器与攻击动画；非旁观人物 `m_Direction/m_Jumped` 归零防抖动，旁观头像同步真实角色的方向与跳跃；所有人物投影（`AVATAR`、`LOBBY_AVATAR`、`SPECTATOR_AVATAR`）携带其真实角色的眼表情 `DetermineEyeEmote`，牌与按钮保持中性 |
| `CNetObj_DDNetCharacter` | 冻结、朝向向量 | `m_Flags = 0` 避免半透明或禁move 的渲染，`m_JumpedTotal = 0` 让客户端采用 `m_TargetX/Y` |

真实角色在服务端始终以 `SetInvincible(true)` 提供冻结、伤害与无尽跳跃保护；`ModifyCharacterSnapshot` 只在该连接持有上一手获胜资格时保留快照里的 `CHARACTERFLAG_INVINCIBLE`，客户端据此为获胜方绘制星光尾迹。该位同时输入客户端预测角色，因此本地预测也会在资格失效后立即停止尾迹；投影对象从不携带该位。

非可走动固定视图（`LANGUAGE`、`VERIFICATION`、`SEATED`、`SPECTATOR`）的真实角色由 `UpdateCharacterInteraction` 清空武器库存（`SetWeaponGot(Weapon, false)`，不改 `m_ActiveWeapon` 因而不会播放 `SOUND_WEAPON_SWITCH`），`ModifyCharacterSnapshot` 再经 `ApplyFixedViewWeaponSnapshot` 清掉快照中的 `m_Weapon = -1`、`m_AmmoCount = -1` 与全部 `CHARACTERFLAG_WEAPON_*` 位。若只把 `m_Weapon` 改成 `-1` 却保留 `CHARACTERFLAG_WEAPON_HAMMER/GUN`，客户端预测会在每次收到快照后将活动武器重置为 `-1` 又因库存仍持有而切回，循环触发 `SOUND_WEAPON_SWITCH`。可走动房间保持完整武器库存与显示。

`m_TargetX/m_TargetY` 是朝向的真实来源。客户端只有在 `m_JumpedTotal != -1` 时才用它们替代旧的 `m_Angle` 字段。朝向量化到 `AIM_QUANTIZATION`，因此投影里的角度是离散的，测试里也用同一量化值比较。

托管真人座位的皮肤替换分为两条投影路径：其他观看者看到的 `AVATAR` / `LOBBY_AVATAR` 经 `RefreshSeatIdentity` 调用 `ApplyDelegatedSkinOverride` 覆写为官方 `Robot` 皮肤并清空自定义颜色（同时 `ToggleSeatDelegate` 立即刷新座位身份）；托管玩家自己的居中本地角色不经过 `SnapProjection`，而是由 `ModifyClientInfoSnapshot` 经 `LocalProjectionSkin(IsOwnSpectator, IsDelegatedSeat, ...)` 改为 `Robot` 并清空快照中的 `m_UseCustomColor`/`m_ColorBody`/`m_ColorFeet`（不修改 `pPlayer->TeeInfos()`）。两者都依赖 `docs/public/skins/Robot.png` 与 `docs/public/skins/community/Robot.png` 的精确大小写文件名。

气泡表情（`Sv_Emoticon`）按接收者经 `RouteEmoticon` 转发：`Snap` 根据本次实际构建出的 `CProjection` 通过 `CaptureEmoticonRoutes` 记录人物投影的 `(真实 client id, 投影 id)` 映射（`SPECTATOR_AVATAR` 覆盖旁观者与上桌玩家视角的旁观栏，`AVATAR`/`LOBBY_AVATAR` 覆盖上桌玩家在对方、旁观与大厅视角里的座位头像）。旁观者自己的气泡也发往其弧线上的 `SPECTATOR_AVATAR`，因为本人真实 tee 在牌桌中心被透明皮肤隐藏；不渲染该说话者的接收者直接丢弃气泡，避免占用他人投影槽位。眼表情由 `UpdateSeatEmotes` 每帧从座位持有者的角色 `DetermineEyeEmote()` 同步到 `AVATAR` 与 `LOBBY_AVATAR`。

准备阶段的爱心与道具命中粒子之外，局内投掷物由控制器内的 `doudizhu::CItemProjectilePool`（`src/game/server/doudizhu/item_projectile.{h,cpp}`，最多同时 8 枚、飞行 16 tick，槽满时驱逐最早一枚并立即触发命中）管理：它不继承 `CPickup`、不建世界实体、不调用 `SnapNewId()`，由 `SnapItemProjectiles` 仅为 `SEATED`/`SPECTATOR` 且支持 0.6 与 128 槽的客户端在 `[0, MAX_CLIENTS)` 内分配与真实玩家及 `m_aVisualId` 投影槽位严格不相交的稳定快照 ID（飞行中保持稳定，被占则迁移，无空闲槽则跳过飞行 tee），与 `SnapProjection`、`SnapChatHeads` 共用每帧 `aUsedSnapIds` 防止任何卡牌/按钮/聊天替身/投掷物产生重复 `(Type, Id)` 键（重复键会导致服务端与客户端 CRC 不一致进而触发全量重传风暴）。每个 viewer 的轨迹用 `ResolveItemTrajectory` 在自己的座位/旁观弧坐标系上计算线性插值加正弦弧高；到期由控制器按 viewer 发 `CreateHammerHit`，不触发 `CreateExplosion` 或任何伤害。所有投影 tee（卡牌、按钮、头像、旁观头像、道具圆盘、投掷物）的 `CNetObj_Character` 统一经 `FillProjectedCharacter` 写 `m_Tick = 0` 与 `m_HookX = m_HookY = 0`，避免每帧重传不受速度外推影响的静态投影。托管 `Auto`/`Resume` 按钮借用 `OpponentBack(0,0)` 槽，两个悬停道具圆盘选项借用桌边 AI 开关空闲槽 `SeatToggle(2)`/`SeatToggle(3)`（`ItemWheelOption(0..1)`），因此 `CVisualId::COUNT` 保持 127，不挤占聊天槽且不破坏 `StandaloneDelegate` 判定。

准备阶段的爱心不走 tee 投影，而是 `CReadyHeartEntity`：它继承 `CPickup`，以 `POWERUP_HEALTH`、`PICKUPFLAG_NO_PREDICT` 写入原生 `CNetObj_Pickup`/`CNetObj_DDNetPickup` 快照，不产生 `CNetObj_Character`，因此不占 `CVisualId` 槽位。其 `Tick`/`TickPaused` 为空、`CanCollide` 为假且 `Reset` 仅标记销毁，所以不会触发拾取、物理或干扰角色移动；`PICKUPFLAG_NO_PREDICT` 避免客户端预测产生副作用。爱心只在 `LOBBY` 且对应座位 `m_Ready` 时存在（AI 座位由 `SetBot` 直接置为已准备），每个 `SnappingClient` 在 `Snap` 中通过控制器 `ReadyHeartPositionForViewer` 按其视角与区域计算世界坐标：桌面/旁观按 `RelativeSeat` 旋转到座位旁，未入桌大厅缩略图按 `LobbySeatOffset` 定位；不支持的客户端、0.7 客户端、非 `LOBBY`/`TABLE` 区域或未准备座位不投影。仅 `(48,-52)` 为展示偏移常量。

## 六、区域与锚点

地图里有五个互不重叠的区域，各自有一个世界坐标锚点：

| 区域 | 用途 |
| --- | --- |
| `LANGUAGE` | 进服语言选择房间（17920, 1024） |
| `RESOURCE` | 材质房间 |
| `VERIFICATION` | 验证码房间 |
| `LOBBY` | 大厅 |
| `TABLE` | 牌桌 |

投影内部的所有坐标都是相对坐标，`SnapProjection` 在写快照时加上当前区域的锚点。这让同一份几何可以在不同区域复用，也让投影转储文件里的坐标是客户端真正收到的世界坐标。

材质房间和大厅是唯二可以走动的房间：两者都有地板，角色在那里保留左右移动与跳跃，投影也锚定在区域而不是角色身上，所以角色走动不会带动画面。真实玩家的 `CPlayer` 对象对所有收发视角都放行以进入计分板；可走动房间另外用 `SnapCharacter` 向同房间的观察者放行彼此的原生角色，因此站在原地能看到旁边的人。同房间可见角色的规则仍按最低 id 选人设上限（材质房 35 位同伴、大厅 66 位同伴，由槽位布局推导），超出的后来者不显示角色；所有真实客户端 id 仍由 `UpdateVisualIds` 保留给计分板。放行的角色仍然无碰撞、无钩子、无武器，不会互相推挤或干扰按钮。`CanSpawn` 与 `UpdateCharacterInteraction` 通过 `CanSpawnControllerCharacter` / `IsWalkableCharacterInteraction` 拒绝 `TEAM_SPECTATORS` 与 `!ClientIngame` 客户端：既防止旁观队伍角色出生在房间里产生不可见碰撞体（`CCharacter::TickDeferred` 会把其 `m_Pos` 改成瞄准目标而 `m_Core.m_Pos` 仍留在地板），也保证重连中间态（`ClientRejoinCallback`）残留的角色被每 tick 中性化。

语言选择房间、验证码房间、牌桌与旁观视图是固定构图：角色被钉在锚点上，每 tick 重新放回，只呈现自己与投影对象，看不到其他房间或同房间的人。这也意味着五个区域彼此隔离，不会透过墙看到对方。

## 六之二、语言选择房间与按语言加载

进服后客户端先进入 `LANGUAGE` 房间，投影只有两个国家球选项：左侧 `china` 皮肤、名称「中文」（`ELanguage::ZH`），右侧 `united_states` 皮肤、名称 `English`（`ELanguage::EN`），同时每 8 秒向该客户端发一次 broadcast 提示（客户端广播持续 10 秒，8 秒刷新保持不淡出）。两个选项借用了按钮槽位 `Button(0)` / `Button(1)`，不占用 `ChatHead` 槽。点击后设语言并推进到材质房间（或 `sv_ddz_resource_room 0` 时直接进大厅）；F3 投票菜单的语言项仍可随时切换。

材质房间对每个观看者只投影其语言的 84 条清单：59 条语言无关皮肤（54 张牌面、卡背、透明皮肤、空白按钮与 2 张共享道具皮肤）加 25 个该语言按钮。清单顺序由 `ResourceSkinNameForLanguage` 给出；完整 109 条清单仍用于磁盘皮肤校验与打包。网格为 16 列 × 6 行（最后一行只有 4 项）。

皮肤 URL 系统私聊只在 `EResourcePhase::PENDING`（点击 LOAD 之前）每 10 秒发送；点 LOAD 进入 `LOADING` 后立即停止。

## 七、验证码房间

验证房间独立于牌桌，原因有两个：

- 验证码需要在大厅之前展示，而大厅本身要留出座位空间。
- 验证失败要整体重洗，把重洗限制在一个专用房间里，不会影响已经在大厅的其他玩家。

验证码用透明 tee 的名称显示，所以它天然是"文字"，不需要客户端字体或贴图资源。投影本身向上偏移，因为客户端把名称画在 tee 上方。

## 八、积分与系统私聊

积分不存放在 `CSeatState::m_Score` 里。`m_Score` 只是本张桌子的累计结果，而积分属于玩家名，跳桌子、跳重连都存在。两者分开后，控制器需要在每个快照里把名字对应的积分填给头像：`CProjectionInput::m_pSeatPoints` 覆盖座位头像与大厅缩略图，`CSpectatorVisual::m_Points` 覆盖旁观者列表。没有填值时才回退到 session 的桌子分数。

写库走 `CDbConnectionPool` 的异步通道，不阻塞服务端 tick。一类是读取（连接时按名字加载），一类是结算写入（一手牌一个事务）。写入以「手号 + 玩家名」为幂等键，重放同一手不会重复加分；主库失败时备份行保留，不自动回搬。表结构、幂等键与四阶段写入见 `docs/DATABASE.md`。

系统私聊不用普通服务器消息。普通 `SendChatTarget` 在客户端只显示为一条普通行，而积分增减需要客户端把它当作"收到了私聊"高亮并伴提示音，因此用的是 `TEAM_WHISPER_RECV` 的聊天对象。发送人不是真实玩家，而是一个只存在于该快照里的系统身份（中文 `系统`，其余 `system`），其名称与皮肤在入队时按接收者语言捕获进 `CQueuedChat::m_Identity`。客户端会丢弃作者名为空的聊天，所以这个身份同样必须占用一个真实的快照 id。

发送人与玩家、旁观者的聊天替身共用 `CVisualId::ChatHead(0..3)` 这 4 个槽和同一条 `m_aQueuedChat` 队列：槽位按 `m_Sequence % CHAT_HEADS` 轮转，任一时刻一个槽只描述一个身份，因此身份之间不会互相覆盖，也不需要为系统作者另开一条查槽路径。投影侧只有一个约束：这 4 个槽不被任何视图占用——桌面、大厅、验证房与资源房的 84 项网格都不借用聊天段（`ResourceSlot` 从 `AVATARS` 直接跳到 `SPECTATOR_SLOTS` 与 `OpponentBack`），所以发送人 id 永远不会落在一张牌、一个按钮或一个头像上。同一快照里出现重复的 `(对象类型, id)` 时，服务端会把两份都算进 CRC，而客户端在解 delta 时按同一个键覆盖成一份，于是两边 CRC 恒不相等，客户端逐帧拒绝快照、画面停在上一帧。

发送走 `FlushQueuedChat`，按 `m_Sequence` 升序而非数组下标顺序，保证多行消息（如三条皮肤提示）不乱序。某个接收者的槽位尚无可用映射 id 时该行等待，过期（15 秒）则丢弃并记日志，不借用真实玩家 id。

道具扣款不再对局内免费鸡蛋/西红柿触发：`EGG_PRICE = TOMATO_PRICE = 0`，`TryThrowItem` 直接生成投掷物、触发 AI 反应并向被砸真人发系统私聊，不写数据库。`CPoints::SubmitItemPurchase` / `WriteSettlement` 的 `item-<nonce>-<client>-<seq>` 付费扣款账本事务仍保留并由单测覆盖。

## 九、声音与音乐

客户端没有合成器，`CSound` 只播放解码后的 PCM，也没有变调或逐 voice 控制，所以实时 MIDI 不可行。牌桌的全部声音都是离线渲染好的 Ogg Opus，直接内嵌在 `doudizhu.map` 里：客户端加载地图时用 `LoadOpusFromMem` 解码进 `CMapSounds`，运行期不需要下载，也不需要额外的客户端代码。地图上限 `MAX_MAPSOUNDS = 64`，当前用了 31 条。

规范来源分三处，互不重叠：`src/game/server/doudizhu/sound.h` 定义 31 个 `ESound` 与它们的名字，`tools/doudizhu/make_map.py` 的 `SOUND_MANIFEST` 按同一顺序写出 `MAPITEMTYPE_SOUND`（声音 id 就是下标），`data/sounds/doudizhu/<name>.opus` 是被嵌入的字节。三者由 `tools/doudizhu/test_audio.py` 交叉校验，顺序或名字对不上会直接失败。

**背景音乐**走 `LAYERTYPE_SOUNDS`：每个房间在自己的锚点上放一个循环源，`m_Loop = 1`、`m_Pan = 0`、`SHAPE_RECTANGLE`、`m_Falloff = 255`。最后一项是关键——矩形声场的衰减公式在 `m_Falloff = 255` 时整块内部恒为 1.0，房间内音量处处相同，走到墙边不会变小声；矩形之外直接静音。箱体取 3600 × 3200，房宽 1216 加准星最大偏移仍在其内，而五房锚点相距 4096 大于箱宽，所以最近的一对矩形也不会重叠，跨房串音为零。全部曲目都带 `LOOP_START=0` 注释，循环点由解码器精确对齐到采样。BGM 由客户端的 `snd_ambient_volume` 控制，与服务端无关，也不占任何网络带宽。

六个循环源是同一个房间的两套编排：`bgm_calm` / `bgm_lobby` / `bgm_table` 是电子 Remix 编配，`bgm_calm_midi` / `bgm_lobby_midi` / `bgm_table_midi` 是同一房间的经典 General MIDI 编配（钢琴、拨奏弦乐、木琴、铜管、手风琴、立式贝斯与轻型原声鼓组）。两套音源同锚点重叠放置，靠音源自带的 `m_SoundEnv` 轮流发声：地图写两条 90 秒周期的声量包络（`MAPITEMTYPE_ENVELOPE` 加一个共用的 `MAPITEMTYPE_ENVPOINTS`），前 45 秒 Remix 为 1、MIDI 为 0，后 45 秒互换，两个交接处各用 2 秒 Hermite 平滑交叉淡化，任意时刻两者之和恒为 1。客户端 `CMapSounds::OnRender` 每帧把包络红通道写进 voice 音量，所以轮换不需要客户端改动、不需要服务端发包，也不需要每个房间多开一层音频层。`make_map.py` 的 `check_map` 用与客户端相同的求值规则（含对末点取模与 SMOOTH 曲线）逐点校验互补性，包络写错会让地图生成直接失败。

**事件音效**走 `Sv_MapSoundGlobal`：服务端只发一个下标，客户端解析成 `CMapSounds::Play(CHN_GLOBAL, id)`，听的是 `snd_game_volume`。控制器侧只有 `PlayMapSound`/`PlayTableSound` 两个入口，前者过滤未入局、0.7 与不支持 128 槽位的客户端，后者只发给 `SEATED` 与 `SPECTATOR`。25 条事件覆盖按钮、选牌、入座离座、发牌、叫分、抢地主、加倍、各类牌型、轮到谁、倒计时与胜负。除了点击类直接挂在输入路径上，桌面级事件统一由 `UpdateSessionAudio()` 每 tick 比对 session 进度产生：新动作按 `ActionHistory` 回放、地主确定、进入 SETTLING 后按是否春天与最后是否为炸弹延迟若干 tick 再播胜负乐句，因此人点、AI 打、超时代打产生同一套声音，也天然不会重复。`sv_ddz_sound 0` 可整体关闭事件音效。

**桌面广播**与事件音效平行但独立：准备成功与 AI 入座准备在 `AnnounceReady` 中入队，牌局动作由 `UpdateSessionNotices` 扫描新动作入队，再由 `FlushNotices` 每 tick 最多发送一条、按接收者语言用 `SendBroadcast` 发给 `LOBBY`/`SEATED`/`SPECTATOR` 且支持投影的真实客户端。通知队列上限 64，溢出丢弃最旧；事件发生时捕获座位名，避免中途换人串名。广播覆盖叫分（含不叫）、抢地主、明牌、加倍与各类牌型（`PASS`/`DECLINE_ROB` 不播报），`NoticeUsesMultiplier` 标出叫分、抢地主、明牌、加倍、炸弹与火箭并附带当前公共倍数（`SessionDisplayMultiplier` 在 `BIDDING` 阶段补入 `HighestBid()`，封顶同配置上限）；农民 `DOUBLE` 文案明确仅本方底注翻倍。通知游标 `m_NoticeHandIndex`/`m_NoticeActionCount` 与音频游标分开：`Settle()` 在结算开始就递增 `HandIndex`，而 `ActionHistory` 要到 `EndHandToLobby` 才清空，因此 `ScanNoticeActions` 对结算时的同手尾动作只扫描尚未播报的部分，对空历史或跨手异常跳变对齐到历史结尾，避免重放整手或漏播下一手。

曲目与音效全部由 `tools/doudizhu/generate_audio.py` 从符号谱面渲染：拨弦用物理建模（拨点梳状塑形、分音非谐性、按次衰减），木鱼/竹板/编钟/堂鼓各有自己的模态比例与衰减，房间混响是早期反射加扩散尾巴。三段循环曲是 Remix 编制：拨弦与木竹打击乐保留民乐色彩，电子 lead、八度跳跃合成贝斯、反拍和弦 chop、按四分音符摆动的 sidechain pad 与流行鼓组负责律动，每段 A 段八小节、B 段提升八小节，而不是把一小节重复半分钟。循环点先把尾巴按模回卷到开头，再把接缝处的残余阶跃按 4 ms 斜坡摊平；此前那版把开头几毫秒混进结尾，反而在接缝处造出一个可听的跳变。渲染只在本机进行，产物提交进仓库，构建与 CI 都不需要音频编码器。

## 十、日志与可观测性

服务端在关键节点写结构化日志：

- `resource load start` / `resource load done`：材质房间的阶段变化。
- `seat assigned`：玩家上桌。
- `bot action`：AI 的动作、档位、世界数、候选数、节点数。
- `hand finished`：一手牌结算，含地主座位与倍数。
- `skin reminder`：点击 LOAD 之前每 10 秒一次的材质提醒，含是否已配置地址。
- `language room enter` / `language set`：进入语言选择房间与选择语言。

这些日志是自动化验收的主要证据来源，因为客户端截图像素在无窗口环境下拿不到。

## 十一、相关页面

- 每个阶段的输入：[界面、视角与输入](presentation.md)
- 地图与材质的生成：[地图与材质打包](assets.md)
- AI 的决策路径：[AI 档位与决策](ai.md)
