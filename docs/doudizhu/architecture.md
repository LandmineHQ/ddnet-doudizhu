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
  ├── 选择 Flow                              RESOURCE / VERIFICATION / LOBBY / SEATED / SPECTATOR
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
- 座位标签的槽位是借来的：`SeatLabel(Relative)` 复用 `SeatToggle` 的区间，`SelfSeatLabel()` 复用 `SeatToggle(1)`。上桌和旁观视角都不投影 switch 按钮，所以这个借用不会冲突；大厅投影虽然会用到 switch，但不构造座位标签，因此跨视图复用成立。

借用槽位时必须保证同一份快照里该 id 只出现一次，这一点有单元测试守着。

## 五、四类快照对象

每个投影 tee 写成四个对象，缺一不可：

| 对象 | 作用 | 关键处理 |
| --- | --- | --- |
| `CNetObj_ClientInfo` | 名称、皮肤、颜色 | 非人物对象的名称与氏族置空，避免名称牌盖住牌面 |
| `CNetObj_PlayerInfo` | 队伍、分数 | 人物用红队进玩家列表，牌与按钮用蓝队不进列表；人物的分数位显示积分（不计时间，也不写 clan），超出显示范围只截断显示值 |
| `CNetObj_Character` | 坐标、朝向、动作 | 非旁观人物 `m_Weapon = -1` 隐藏武器，`m_Direction/m_Jumped` 归零防抖动 |
| `CNetObj_DDNetCharacter` | 冻结、朝向向量 | `m_Flags = 0` 避免半透明或禁move 的渲染，`m_JumpedTotal = 0` 让客户端采用 `m_TargetX/Y` |

`m_TargetX/m_TargetY` 是朝向的真实来源。客户端只有在 `m_JumpedTotal != -1` 时才用它们替代旧的 `m_Angle` 字段。朝向量化到 `AIM_QUANTIZATION`，因此投影里的角度是离散的，测试里也用同一量化值比较。

## 六、区域与锚点

地图里有四个互不重叠的区域，各自有一个世界坐标锚点：

| 区域 | 用途 |
| --- | --- |
| `RESOURCE` | 材质房间 |
| `VERIFICATION` | 验证码房间 |
| `LOBBY` | 大厅 |
| `TABLE` | 牌桌 |

投影内部的所有坐标都是相对坐标，`SnapProjection` 在写快照时加上当前区域的锚点。这让同一份几何可以在不同区域复用，也让投影转储文件里的坐标是客户端真正收到的世界坐标。

因为每个房间都是"全 tile 填充"的封闭空间，玩家在房间里无法移动。这不是缺陷，而是设计：桌子必须完全填满 tile，否则角色会掉下去或在桌子上面走动，破坏画面。移动输入在服务端被中和（`NeutralizeRoomInput`），只保留光标位置。

## 七、验证码房间

验证房间独立于牌桌，原因有两个：

- 验证码需要在大厅之前展示，而大厅本身要留出座位空间。
- 验证失败要整体重洗，把重洗限制在一个专用房间里，不会影响已经在大厅的其他玩家。

验证码用透明 tee 的名称显示，所以它天然是"文字"，不需要客户端字体或贴图资源。投影本身向上偏移，因为客户端把名称画在 tee 上方。

## 八、积分与系统私聊

积分不存放在 `CSeatState::m_Score` 里。`m_Score` 只是本张桌子的累计结果，而积分属于玩家名，跳桌子、跳重连都存在。两者分开后，控制器需要在每个快照里把名字对应的积分填给头像：`CProjectionInput::m_pSeatPoints` 覆盖座位头像与大厅缩略图，`CSpectatorVisual::m_Points` 覆盖旁观者列表。没有填值时才回退到 session 的桌子分数。

写库走 `CDbConnectionPool` 的异步通道，不阻塞服务端 tick。一类是读取（连接时按名字加载），一类是结算写入（一手牌一个事务）。写入以「手号 + 玩家名」为幂等键，重放同一手不会重复加分；主库失败时备份行保留，不自动回搬。表结构、幂等键与四阶段写入见 `docs/DATABASE.md`。

系统私聊不用普通服务器消息。普通 `SendChatTarget` 在客户端只显示为一条普通行，而积分增减需要客户端把它当作"收到了私聊"高亮并伴提示音，因此用的是 `TEAM_WHISPER_RECV` 的聊天对象。发送人不是真实玩家，而是一个只存在于该快照里的系统身份（中文 `系统`，其余 `system`），其名称与皮肤在入队时按接收者语言捕获进 `CQueuedChat::m_Identity`。客户端会丢弃作者名为空的聊天，所以这个身份同样必须占用一个真实的快照 id。

发送人与玩家、旁观者的聊天替身共用 `CVisualId::ChatHead(0..3)` 这 4 个槽和同一条 `m_aQueuedChat` 队列：槽位按 `m_Sequence % CHAT_HEADS` 轮转，任一时刻一个槽只描述一个身份，因此身份之间不会互相覆盖，也不需要为系统作者另开一条查槽路径。投影侧只有一个约束：这 4 个槽不被任何视图占用——桌面、大厅、验证房与资源房的 80 项网格都不借用聊天段（`ResourceSlot` 从 `AVATARS` 直接跳到 `SPECTATOR_SLOTS` 与 `OpponentBack`），所以发送人 id 永远不会落在一张牌、一个按钮或一个头像上。同一快照里出现重复的 `(对象类型, id)` 时，服务端会把两份都算进 CRC，而客户端在解 delta 时按同一个键覆盖成一份，于是两边 CRC 恒不相等，客户端逐帧拒绝快照、画面停在上一帧。

发送走 `FlushQueuedChat`，按 `m_Sequence` 升序而非数组下标顺序，保证多行消息（如三条皮肤提示）不乱序。某个接收者的槽位尚无可用映射 id 时该行等待，过期（15 秒）则丢弃并记日志，不借用真实玩家 id。

## 九、日志与可观测性

服务端在关键节点写结构化日志：

- `resource load start` / `resource load done`：材质房间的阶段变化。
- `seat assigned`：玩家上桌。
- `bot action`：AI 的动作、档位、世界数、候选数、节点数。
- `hand finished`：一手牌结算，含地主座位与倍数。
- `skin reminder`：每 10 秒一次的材质提醒，含是否已配置地址。

这些日志是自动化验收的主要证据来源，因为客户端截图像素在无窗口环境下拿不到。

## 十、相关页面

- 每个阶段的输入：[界面、视角与输入](presentation.md)
- 地图与材质的生成：[地图与材质打包](assets.md)
- AI 的决策路径：[AI 档位与决策](ai.md)
