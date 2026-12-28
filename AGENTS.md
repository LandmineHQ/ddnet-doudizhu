# AGENTS.md

面向在本仓库中工作的自动化编码助手。内容只涉及本仓库的技术约定；凡与具体机器、账号或外部服务有关的信息都不写在此文件里。

## 一、仓库是什么

DDNet 20.3 的服务端分支，只发布服务端，不编译也不发布客户端。斗地主是服务端模组：客户端是未修改的 DDNet 0.6 客户端，牌桌、手牌、按钮、身份牌全部由服务端写进快照投影。

- 模组版本 `v0.0.1-beta25`，定义在 `src/game/server/doudizhu/version.h`，同时被启动日志、进服消息与 `/info` 读取。
- 客户端协议不做改动。0.6 协议不携带 `cl_languagefile`，也不携带皮肤像素，只看皮肤名。
- 牌局状态只在内存里，重启即清空。

主要目录：

```
src/game/server/gamemodes/doudizhu.{h,cpp}   控制器：流程、输入、快照、聊天命令
src/game/server/doudizhu/                    模组内部：规则、牌局、投影、材质、验证、语言、纯神经三档 AI、AI 社交表现与纯 C++17 神经推理
src/game/server/doudizhu/version.h           版本号与三个对外 URL
src/test/doudizhu_*_test.cpp                 C++ 单元测试
src/test/fixtures/doudizhu_ai_ref.json       DDZ-Net V4 INT8 数值一致性参考夹具
tools/doudizhu/                              地图生成、材质生成与打包、各类检查器与其单测
tools/doudizhu_ai/                           AI 离线训练框架：V3/V4 蒸馏、PTIE-PPO 联盟 RL、逆向归纳反事实阶段头、INT8 导出与对比
data/doudizhu_ai.bin                         DDZNN01 v4 INT8 全三档神经权重（约 19.16 MB，19.7M 参数，纯 C++17 加载，可选，署名见 license.txt）
data/skins/                                  109 张 ddz1_*.png（每语言房间加载 84 张），唯一规范来源
data/sounds/doudizhu/                        31 个 .opus，内嵌进 doudizhu.map 的全部声音
data/autoexec_server.cfg                     服务端默认配置
data/maps/doudizhu.map                       由脚本生成，仓库里的是上一次生成的副本
docs/doudizhu/                               文档站正文
docs/public/skins/                           客户端实际下载的静态副本
docs/art/                                    SVG 源与 PNG 渲染产物
svg/                                        图示生成器、其单测与字体子集
```

## 二、构建

```sh
cmake -S . -B build -G Ninja -DCLIENT=OFF -DTOOLS=OFF -DSERVER=ON -DDOWNLOAD_GTEST=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target game-server testrunner doudizhu_assets
```

- 服务端目标名是 `game-server`，产物叫 `DDNet-Server`（Windows 下为 `DDNet-Server.exe`）。`DDNet-Server` 不是 CMake 目标名。
- `game-server` 依赖 `doudizhu_map`，所以每次构建都会重新生成 `build/data/maps/doudizhu.map`。
- `doudizhu_assets` 把地图与 109 张材质打成 `build/data/doudizhu-assets.zip`，并把皮肤逐张重写到 `docs/public/skins/`。ZIP 只是构建产物与 Release 资产，文档站不发布它；`package_assets.py --pages-public-dir` 会顺便删掉遗留的 `docs/public/downloads/doudizhu-assets.zip`，同目录其他文件不动。
- CI 里 `docs` 作业不依赖 `build-windows-x64`/`build-linux-x64`，与它们同时起跑：站点只需仓库里的静态皮肤与 Node，`deploy-pages` 等 `docs` 完成即可部署。`image` 只依赖 `build-linux-x64`，镜像由 Linux 包组装，不等 Windows 构建。两个平台构建是并列作业而非矩阵作业：矩阵作业要等全部变体结束才被视为完成，会让镜像白白等 Windows。
- `data/maps/doudizhu.map` 是生成物的旧副本，不要手工编辑；安装规则会用构建树里的版本覆盖它。
- Windows + MSVC 生成器把可执行文件放在 `build/Release/`，而运行库在 `build/`；加载器只查 exe 同目录，所以启动前需要把 `build` 加入 `PATH`。若可执行文件启动即退出且没有任何输出，先查同目录运行库与工具链是否一致，不要先去改代码。
- MinGW 交叉编译 Rust 时必须显式传 `-DCMAKE_RUST_COMPILER_TARGET=x86_64-pc-windows-gnu`。
- 离线 AI 与基准 CMake 目标（`doudizhu_bot_benchmark`、`doudizhu_sim`、`doudizhu_phase2_datagen`）均标记 `EXCLUDE_FROM_ALL`，不影响默认构建与发布包；训练框架用法见 `tools/doudizhu_ai/README.md`。

## 三、测试

C++：

```sh
build/testrunner --gtest_filter='*DouDizhu*' --gtest_brief=1
```

Python（六个模块，逐个传参）：

```sh
python -m unittest tools.doudizhu.test_check_projection tools.doudizhu.test_check_server_package \
  tools.doudizhu.test_container_entrypoint tools.doudizhu.test_package_assets \
  tools.doudizhu.test_sync_official_skins tools.doudizhu.test_audio svg.test_render_docs_art
```

- 不要用 `python -m unittest discover -s tools/doudizhu`：该目录不是可导入的包，discover 会失败。
- `test_container_entrypoint` 需要 POSIX `sh`；不可写目录等用例在 Windows 上跳过，在 Linux 上实跑。
- `svg.test_render_docs_art` 中无浏览器用例总会跑（含标准库的 `--check-committed`）；两个 `--check-svg` 用例与三个启动无头浏览器重渲染的用例需要 fontTools 与浏览器，缺了会跳过并说明原因。
- 插图的自动重建链：`svg/**` 变更 → `render-docs-art.yml`（`--check-svg` 门控，必要时安装固定 Chromium 并渲染）→ 提交产物 → 派发 `ci.yml`（`deploy=true`）→ 构建并部署站点。用 `GITHUB_TOKEN` 推送不会触发新的 `push` 运行，所以派发是必需的一步；发布工作流也接受该 commit 的 `workflow_dispatch` run，否则插图提交无法作为发版基点。

离线校验：

```sh
python tools/doudizhu/sync_official_skins.py --check-only   # 镜像与清单是否一致，不联网
python tools/doudizhu/check_build_outputs.py --map build/data/maps/doudizhu.map --archive build/data/doudizhu-assets.zip
python tools/doudizhu/check_skins.py --skins data/skins --source src/game/server/doudizhu/resources.cpp
```

文档站：

```sh
npm ci --prefix docs
DOCS_BASE=/ npm run docs:build --prefix docs
python tools/doudizhu/check_site_output.py --dist docs/.vitepress/dist \
  --source src/game/server/doudizhu/resources.cpp --images-dir docs/public/images \
  --mirror-dir docs/public/mirrors/ddnet-skins
python tools/doudizhu/check_site_links.py --dist docs/.vitepress/dist --base /
python svg/render_docs_art.py --check-committed   # 标准库；不装浏览器与 fontTools
```

`DOCS_BASE` 在部署时是 `/<仓库名>/`，项目站点不挂在域名根下；它与 `check_site_links.py --base` 必须取同一个前缀，本地用 `/` 时两者一起改成 `/`。插图的完整重渲染（`--check --browser`）不由文档构建承担：`svg/` 的改动会触发 `render-docs-art.yml`，它用固定版本 Chromium 重写 `docs/art/*.svg` 与 `docs/public/images/*.png` 并提交，之后的普通 CI 再部署站点。`--browser` 可省略，脚本会按已知路径与 `PATH` 上的常见名称自行查找 Chromium 系浏览器。

## 四、代码与文案约束

- 未经明确要求，不改牌局规则（`rules.cpp`、`session.cpp`）、`datasrc/network.py`、客户端代码或版本号；AI 三档与状态表现属本轮已授权的模组功能，改动前仍须核对公开信息契约。版本号只随发布一起改，且要同步 `src/engine/shared/config_variables.h` 与 `gamemodes/doudizhu.cpp` 里 MOTD/welcome 默认值中的字面量；后者用于识别默认值，必须与配置头逐字节相同。
- 投影里的名称字段上限 15 字节。中文一个字 3 字节，写中文标注时按字节数核对，不要按字数。
- 皮肤材质名（`ddz1_*`）、按钮图标上的字、玩家昵称、AI 名字与自由聊天不翻译；它们是资源标识或玩家数据。
- 模组自己的文字按收件人语言取一份，不要堆叠双语：`doudizhu::Text(Language, en, zh)`，错误串用 `LocalizeError`。新增规则错误时必须同时补上 `localization.cpp` 的中文条目，否则中文玩家会看到英文原文。
- 语言由玩家在进服语言选择房间选择（左侧中国球 skin `china` 名称「中文」，右侧美国球 skin `united_states` 名称 `English`，配 broadcast 提示），也可随时经 F3 投票菜单切换；不能用"读取了客户端界面语言"表述（0.6 协议不携带）。
- `/lang` 聊天指令已删除；`HandleChatCommand` 只保留 `/points` 与 `/rank`（均支持可选精确玩家名参数），调用点仍在 `OnSayNetMessage` 斜杠分支最前。
- MOTD 必须在 `OnClientEnter` 发送，`ClientCountry` 在更早的 start info 处理中才写入，放到 `OnClientConnected` 会读到未知地区。
- `sv_motd` / `sv_welcome` 只在配置仍精确等于 `config_variables.h` 里的内置双语默认值时替换为单语；任何自定义字符串原样下发，不要改写。
- 所有文本文件使用 UTF-8。`data/autoexec_server.cfg` 是 CRLF，编辑时保持原换行风格，避免整文件 diff。

## 五、资源与皮肤镜像

- `data/skins/` 的 109 张 PNG 是唯一规范来源；`docs/public/skins/` 是发布副本，由 `package_assets.py` 从规范来源重写。
- `data/sounds/doudizhu/` 的 31 个 `.opus` 由 `tools/doudizhu/generate_audio.py` 渲染，是唯一规范来源；声音 id 与名字以 `src/game/server/doudizhu/sound.h` 为准，`make_map.py` 的 `SOUND_MANIFEST` 必须与它逐项一致，`test_audio.py` 会校验顺序、名字、循环标记与地图内嵌结果。渲染需要仓库自带的 `ddnet-libs/opus` Windows DLL，构建与 CI 不需要重新渲染。
- 背景音乐是地图里的 `LAYERTYPE_SOUNDS` 循环源，由客户端 `snd_ambient_volume` 控制；事件音效走 `Sv_MapSoundGlobal`，由 `sv_ddz_sound` 开关和客户端 `snd_game_volume` 控制。
- `ddz1_*` 同时发布到 `docs/public/skins/` 与 `docs/public/skins/community/`，两份内容必须逐字节一致，清理也只清各自目录里过期的 `ddz1_*`。ZIP 里只有一份。
- 原因：客户端 `cl_download_community_skins 1` 时只按 `cl_skin_community_download_url` 拼路径，不回退到 `cl_skin_download_url`（`src/game/client/components/skins.cpp` 里是二选一的三目表达式），只发布一份会让这些玩家看到默认 tee。
- 两个基址各自可配：`sv_ddz_skin_download_url` 与 `sv_ddz_skin_community_download_url`（`src/engine/shared/config_variables.h`，二进制默认均为空，部署值在 `data/autoexec_server.cfg`）。两者互相独立，可以指向不同主机或目录。
- community 基址留空而普通基址有值时，由 `doudizhu::ResolveSkinDownloadUrls`（`src/game/server/doudizhu/resources.{h,cpp}`）按 `普通基址 + community/` 推导，缺尾斜杠先补齐；两个基址都空时，`SendSkinReminder` 只告知客户端未配置地址（不退回硬编码域名）；入服欢迎文本与 `/info` 则退回 `version.h` 的公开 URL。新增下发路径必须走这个函数，不要在各处重复拼接。
- 私聊里分独立消息下发：一条操作说明（按 F1 后依次输入下列配置），之后每个有值的基址各一条，只含对应的 `cl_skin_*_download_url <base>` 一行。
- 这些私聊走「收到私聊」通道 `TEAM_WHISPER_RECV`（客户端会高亮并带提示音），不用 `SendChatTarget`；发送人是服务端为该快照构造的系统身份，中文客户端显示 `系统`，其余显示 `system`，不借用任何真实玩家 id。普通流程提示（上座、准备、阶段状态、错误原因）仍走 `SayLang` 的普通服务器消息。
- 官方镜像覆盖 `normal` 与 `community` 两类记录，且每条记录（含标准与 UHD，包括语言选择房间使用的 `china` 与 `united_states`）同时发布到两套根路径：`skins/<name>.png`、`skins/uhd/<name>.png`、`skins/community/<name>.png`、`skins/community/uhd/<name>.png`，否则客户端按 `cl_download_community_skins` 二选一基址时仍会 404。若两个分类定义同名（忽略大小写）皮肤，则各自保留自己的上游文件而不互相覆盖。该布局由 `sync_official_skins.py --check-only` 与 `check_site_output.py --mirror-dir` 逐张校验。同步是事务性的：先全量下载并校验，再落盘；失败保留上一版。
- 镜像已经完整时不要重跑联网同步去"确认"。用 `--check-only`。重复下载既慢又会让上游变更混进无关改动。
- 材质地址只存在于配置与 `version.h` 的对外 URL，不在别处硬编码域名；换托管地址是部署决策，不是代码改动。

## 六、投影与布局

- 几何常量集中在 `src/game/server/doudizhu/presentation.h` 的 `CLayout`。改坐标请改常量，不要在绘制与命中测试两处各写一份。
- 资源房间三条提示与 LOAD 按钮同行：`RESOURCE_HINT_Y = BUTTON_Y`，`RESOURCE_HINT_STEP_X = 260`，三条分别在 x = −260、0、+260。间距按默认字号下名称牌的文本宽度取，140 只能分开透明身体、文字仍重叠；提示只做展示，房间的点击判定仍只回答按钮本身。
- 旁观者自身的 tee 会被锚在牌桌中心，压在手牌区上。旁观时只把**该收件人自己快照副本**里的 `m_aSkin` 换成 `ddz1_transparent`（`ModifyClientInfoSnapshot`），条件是该收件人就是本人且流程为 `SPECTATOR`。
- 不要为此写 `TeeInfos`：其他玩家看到的皮肤、旁观列表里的头像都来自 `TeeInfos`，写了会一起被改。也不要在快照里清空本人的 `m_aName` —— 客户端把该字段同时用于计分板与聊天，清空会让本人在这些位置显示为空。本人名称牌由客户端选项 `cl_nameplates_own` 控制，默认关闭。
- 计分板与投影 id：`SnapPlayer` 对所有真实客户端返回 `true`，所有人都由原版 `CPlayer::Snap` 进入计分板（包括验证码房间与旁观流程里的玩家）；所有投影 tee 的 `PlayerInfo.m_Team` 一律 `TEAM_BLUE`，不进入玩家列表或旁观列表。`UpdateVisualIds` 保留所有在局真实客户端 id，并只按当前视角的 `BuildAllowedVisualSlots` 分配槽位；`BuildVisualIdMapForSlots` 分配优先级仍保持头部槽位优先于尾部对手牌背（满员时只截断尾部牌背），但为匹配原版客户端按 `ClientId` 升序绘制的层级，把保留下来的槽位锚定在空闲 id 空间高端并按绘制顺序排为三层：人物槽（`Avatar`/`Spectator`，仅在 `ViewProjectsPeople(View)` 为真即 `SEATED`/`SPECTATOR`/`LOBBY` 时）位于最低段 → 尾部对手牌背居中间 → 其余 UI/交互槽（手牌、出牌、按钮、提示、底牌、标签、离开、开关、聊天替身与单独借用的托管按钮）位于最顶端。这样 1/2 号位头像与旁观头像始终画在牌背、手牌、出牌与按钮之下，且低 id 端增删玩家不会让 UI 槽位整体位移而闪烁；`RESOURCE` 借用 `Avatar`/`Spectator` 槽位放皮肤网格，`ViewProjectsPeople(RESOURCE)` 必须为 `false` 以保留原有层序。任何投影 id 都不得与真实客户端 id 重合（重复 `ClientInfo`/`PlayerInfo` 会替换该玩家在计分板中的条目）。投影转储的 `team` 列按快照实际值写出：本人真实行写 `pPlayer->GetTeam()`，其余投影行写 `TEAM_BLUE`。已知原版 0.6 客户端限制：客户端旁观菜单（`CSpectator::OnRender`）会列出所有非 `TEAM_SPECTATORS` 的 `PlayerInfo`（含 `TEAM_BLUE`），因此空名投影（如大厅空座 `Avatar`）仍会在旁观列表中显示 `<id>: `；在不改客户端代码且不破坏计分板的前提下，服务端无单一 `m_Team` 值可同时屏蔽两处。
- 跨视角输入隔离：`m_ProjectionInput` 由所有观看者复用，任何视角构建前都须经 `ResetProjectionViewFlags` 清空全部互斥视图标志与仅属于该视角的指针/进度（含 `m_VerificationVisible` 与 `m_pVerification`）；否则新进验证码房间的客户端会污染后续上桌玩家的 `ButtonPosition(Input, 1)`，把 `Pass`/`Ready`/`Bid2`/`Rob`/`NoShow` 移到 `(0, 300)`。`BuildProjection` 在 `ViewerSeat >= 0` 时直接用 `CLayout::ButtonOffset` 作为纵深防御。
- 幽灵 tee 隔离：`CanSpawn` 与 `UpdateCharacterInteraction` 统一经 `CanSpawnControllerCharacter` / `IsWalkableCharacterInteraction` 拒绝 `TEAM_SPECTATORS` 与 `!Server()->ClientIngame(ClientId)`。原版 `CCharacter::TickDeferred` 会将旁观队伍角色的 `CEntity::m_Pos` 改成鼠标目标点而保留 `m_Core.m_Pos` 在地板上，若允许其出生会在大厅形成看不见、锤不到但能碰撞的幽灵；`CServer::ClientRejoinCallback` 重连中间态会保留 `CPlayer`/`CCharacter` 且 `ClientIngame == false`，控制器 `Tick()` 必须每 tick 中性化其碰撞/钩子/武器/速度且不运行 `RefreshFlow` 或 `PlaceCharacter`。`Tick()` 资源循环、`PlaceCharacter`、`UpdateSpectatorVisuals` 同样跳过 `!ClientIngame`（后者并跳过 `TEAM_SPECTATORS`），并清理已误留在 `TEAM_SPECTATORS` 上的角色。
- 玩家加入提示：`OnPlayerConnect` 在确定最终队伍后，对 `!ClientPrevIngame` 的连接按原版格式广播 `'<name>' entered and joined the <team>`（拒绝的 sixup/旧客户端以 `spectators` 加入，接受的客户端以 `game` 加入）。
- `ddz1_transparent` 是 512×256 全透明图集，身体、脚、轮廓与眼睛都取自它，所以自定颜色相乘后仍全透明，不需要额外清 `m_UseCustomColor`。
- 对手两家坐在 `OTHER_LEFT_X = -180`、`OTHER_RIGHT_X = 180`、`OTHER_Y = -260`，牌组每行 10 张、步长 24、两行，组半宽 140，中央净距 80，左右外缘 ±320 仍落在 `FELT_RX = 330` 内。地图座垫由 `tools/doudizhu/make_map.py` 的 `TABLE_OPPONENT_SEAT_X = 180` 同步。
- 座位 AI 开关向内收 `SEAT_TOGGLE_INSET_X = 20`，中心约 (±160, -316)，到原点约 354，仍小于默认 `cl_mouse_max_distance` 的 360；身份牌偏移 `SEAT_LABEL_OFFSET_X = 110`。改这两个量时同时核对开关可达性与旁观头像间距。
- 明牌后地主整手牌对所有视角公开，包括旁观者与另外两个上桌玩家；地主本人仍读自己的手牌，不重复投影。未明牌的农民手牌始终是牌背，发牌阶段任何手牌都不出牌面。
- 人物投影的眼表情与气泡表情：`UpdateSeatEmotes` 每帧从真人座位持有者的角色 `DetermineEyeEmote()` 填入 `m_aSeatEmotes`，纯 AI 与离座 handoff 座位（不含真人托管座位）读取 `m_BotSocial.EyeEmote(Seat, Tick)`，空座保持 `EMOTE_NORMAL`；`AVATAR` / `LOBBY_AVATAR` 与 `SPECTATOR_AVATAR` 在快照里携带对应眼表情，牌与按钮保持 `EMOTE_NORMAL`。表情路由缓存 `CEmoticonRoutes` 只在 `Snap` 中用本次构建出的 `CProjection` 调用 `CaptureEmoticonRoutes` 写入，**不要**在命中测试等非快照路径写路由缓存（旧的 `UpdateSpectatorVisuals` 曾因此用 `m_ProjectionClientId == -1` 越界写数组）；`m_aSeatAvatarVisualId` / `m_SeatAvatarTick` 额外按权威座位记录所有座位的投影头像 ID，供纯 AI 座位通过 `ResolveSeatEmoticonVisualId` 向 `SEATED`/`SPECTATOR`/`LOBBY` 视角发送气泡表情且不破坏人类路由的 `m_SeatTick` 语义；`RouteEmoticon` 经 `ResolveEmoticonRoute` 决定 `STOCK`/`PROJECTED`/`DROP`：旁观者（含本人回显）发往弧线 `SPECTATOR_AVATAR`，上桌玩家发往对方/旁观/大厅视角的 `AVATAR`/`LOBBY_AVATAR`，超出前 5 名列表的旁观者与不渲染说话者的接收者直接丢弃。
- 投影武器与攻击动画：所有投影对象在 `SnapProjection` 中统一写 `m_Weapon = -1`、`m_AttackTick = 0`，`WriteProjectionFile` 的转储列同步为 `-1`/`0`；`AppendSpectators` 不把 `CSpectatorVisual` 的武器或攻击帧复制进 `CVisualTee`。`UpdateSpectatorVisuals` 只同步旁观者的朝向、跳跃与眼表情，不读取真实角色的 `GetActiveWeapon()`/`GetAttackTick()`，避免从大厅带入的锤子、手枪或攻击动画出现在旁观头像上；真实玩家在可走动大厅中的武器库存与能力不受影响。真实角色在非可走动固定视图（`LANGUAGE`/`VERIFICATION`/`SEATED`/`SPECTATOR`）里由 `UpdateCharacterInteraction` 用 `SetWeaponGot(Weapon, false)` 清空武器库存（不改 `m_ActiveWeapon`、不触发 `SOUND_WEAPON_SWITCH`），且 `ModifyCharacterSnapshot` 通过 `ApplyFixedViewWeaponSnapshot` 同步清掉快照中的 `m_Weapon = -1`、`m_AmmoCount = -1` 及全部 `CHARACTERFLAG_WEAPON_*` 位，防止客户端预测在 `m_Weapon == -1` 时反复切回武器而循环播放切换武器声；可走动房间保留原版武器库存与显示。
- 胜者尾迹资格：`m_aVictoryTrailEligible` 是纯内存、绑定当前 `client id` 的单次资格，不写数据库、不按昵称恢复。只有当 `SeatWonSettlement` 判定为该手获胜阵营（地主胜仅地主一人，农民胜两名农民）且仍坐在本手本人座位上的真实连接，才会在 `FlushPointsSettlement()` 首次拿到有效 `SettleResult` 时获得资格；已 handoff 给 AI 的座位和 bot 不授予。`CaptureHandOwners()` 在新一手开始时先 `ClearVictoryTrails()`，`OnPlayerConnect`、`OnPlayerDisconnect`（位于 handoff 之前）、`HandOffSeat`、`ResetClientFlow` 与 `OnReset` 都会清除对应或全部资格，因此旧胜者断线后即使服务器推进多手再回来、或换人复用同一 `client id`，都不会恢复尾迹。服务端 `SetInvincible(true)` 的冻结/伤害/无尽跳跃保护保持开启，`ModifyCharacterSnapshot` 只对真实角色快照的 `DDNetCharacter::m_Flags` 过滤 `CHARACTERFLAG_INVINCIBLE`，使客户端的 `TEE_EFFECT_SPARKLE` 星光尾迹只画给上一手获胜者；投影对象从不自带该标记。
- 准备爱心：`LOBBY` 阶段已准备座位旁显示原生 `POWERUP_HEALTH`（`CReadyHeartEntity`，`PICKUPFLAG_NO_PREDICT`，无碰撞、无 tick、不占 `CVisualId`），AI 座位默认已准备直接显示；位置由 `ReadyHeartPositionForViewer` 按 `SnappingClient` 视角旋转（桌面/旁观用 `RelativeSeat`，大厅缩略图用 `LobbySeatOffset`），只在 `LOBBY` 投影，不传其他流程/不支持的客户端。
- 准备与牌局广播：Ready/AI 准备与牌局动作广播走独立通知游标与每 tick 单条队列（上限 64），按接收者语言 `SendBroadcast` 给 `LOBBY`/`SEATED`/`SPECTATOR` 真实客户端；叫分/抢地主/明牌/加倍/炸弹/火箭附带当前公共倍数，`SessionDisplayMultiplier` 在 `BIDDING` 阶段补入 `HighestBid()`，农民加倍只写本方底注 ×2。`Settle()` 提前递增 `HandIndex` 而 `ActionHistory` 稍后才清空，通知游标需用 `ScanNoticeActions` 避免结算重放与下一手漏播，不要照搬音频游标的 HandIndex 重置逻辑。
- 出牌提示占第四个按钮槽 `BUTTON_SLOT_3`，即 `CLayout::ButtonOffset` 给出的 x = +192、y = `BUTTON_Y`（+90），与 Play/Pass/Double 同一排。该槽在 `BIDDING` 阶段是 `NoBid`，两个阶段互斥，因此复用而不新增槽位。只在 `PLAYING` 且 `ViewerActs` 且 `!m_Session.IsRoundOpen()` 时点亮：自己领出这一轮时没有可跟的牌。图案是清单中的 `ddz1_button_hint`。提示只改选中状态、不出牌，所以绘制与命中测试仍共用 `ButtonPosition`，地图 quads 不需要改。

## 六之二、三档 AI、托管与道具

- 三档 AI：`EBotLevel` 为 `BASIC`/`ADVANCED`/`EXPERT`，显示名 `AI 新手`/`AI 高手`/`AI 老千`（`ServerDrivenIdentity(Seat, Level)`）。`sv_ddz_bot_level` 默认 `-1`，每次座位成为真 AI 或离座 handoff 时用独立 `secure_rand_below(3)` 选档并 pin 到 `m_aBotLevel`，不推进 session 发牌 RNG；单座位 `-1..2` 覆盖优先。**所有旧启发式 AI 已移除**，三档统一由随服务端分发的 `data/doudizhu_ai.bin`（`DDZNN01` v4，约 19.16 MB，19.7M 参数，CRC32 校验，纯 C++17 零外部 ML 运行时依赖）驱动：`DDZNetV3`（3 角色独立网络，1D-Conv + ConvResBlock + `LSTM(162→256)` + `4×640` Pre-LN SiLU ResNet 主干 + DouZero+ 公开信息掩码 108 维对手手牌信念头 + FiLM 动作残差头，输出 AlphaDou 因子化 `[win_logit, q_win, q_loss]`，综合效用 `(2·p_w - 1) + 0.32·symlog(EV)`）与 4 个 `PhaseDecisionNetV3` 阶段头（`2×384` Pre-LN SiLU ResNet，每动作输出 `[win_logit, q_win, q_loss]`，覆盖叫分/抢地主/明牌/加倍）。三档按思维精度、公开必胜链与收益感知精确残局求解深度区分：`BASIC` 为单次神经评估 + 宽温度有界采样（`T=0.24`, gap≤0.55）与阶段头轻抖动（无残局搜索）；`ADVANCED` 为紧温度有界采样（`T=0.085`, gap≤0.16）+ 2 步公开信息必胜链 + 明牌小残局收益感知精确求解（≤10 张）；`EXPERT` 为满精度贪心神经评估 + **全阶段 6 步公开信息绝对必胜链**（`< 0.05 ms`，自动优先最高倍率王炸/炸弹/保春天必胜线）+ **深度收益感知带符号倍率 Alpha-Beta 精确残局**（明牌/双公开 ≤22 张精确推导求解、未明牌 ≤16 张经 108 维对手信念加权至多 12 世界精确求解融合并强制纳入王炸/炸弹候选，必胜局最大化炸弹/春天倍率、必败局避免送炸弹并破春天）+ 最优校准阶段头护栏（`WP_BONUS=0.8`、抢地主 `ΔEV>0.30`、明牌 `ΔEV>0.80 && WP≥0.65`、加倍 `ΔEV>0.50 && WP≥0.58`）。模型缺失或校验失败时三档统一走最小合法安全兜底（`EBotFallbackReason::NO_MODEL`，叫分在无最高叫分时保底叫 1 防重发死循环、其余跟牌 Pass/领出首合法牌、不加倍），不保留启发式回退。三档及社交评估均严格只读 `CBotObservation` 公开字段，绝不访问未公开的他人手牌。离线正交蒸馏/DreamerV3 Symlog + PerfectDou PTIE-GAE + FPDou 交替联盟 RL/逆向归纳反事实数据生成与导出工具在 `tools/doudizhu_ai/`，DouZero Apache-2.0 署名在 `license.txt`。
- AI 社交表现（砸鸡蛋/西红柿与主动表情）：`doudizhu/bot_social.{h,cpp}` 实现 `CBotSocialController`，**严格限定于纯 AI 与离座 handoff 座位**（`IsPureBotSeat`，真人托管座位 `m_aSeatDelegate` 绝不代砸或代发表情）。每当公开动作流出现新动作时，基于 `CBotNeuralModel::EvaluatePublicStateValue` 的公开胜率/期望豆差波动（`ΔWp`/`ΔEv`）与纯公开战术扰动（队友压自己领出、队友炸自己、队友放跑 1–2 张地主、对手炸弹/火箭/压死领出、抢走自己叫的地主、明牌/加倍挑衅等）以自然延迟（18–45 tick）触发免费鸡蛋/西红柿投掷（直接写入 `m_ItemProjectiles`，不写积分库；砸中真人时单独发目标 `SendBroadcast` + 系统私聊，署名取 `BotIdentityName`）与主动气泡/眼表情（含自己炸弹/火箭/听牌/无奈 Pass 与结算胜负反应）；被真人或旁观者砸中时立即切眼表情、延迟气泡并按概率反砸（支持反砸旁观者弧线槽，AI 互砸不反击以杜绝乒乓循环）；受单手上限（3 次）、单座冷却（8 秒）、全局防扎堆冷却（2 秒）与表情冷却约束。
- 托管：`m_aSeatDelegate` 保留真人 `client id`、手牌、座位、`m_aSeatOwnerName` 与积分；`IsSeatDriven` 驱动 `DriveBotSeat`。真人在座时显示独立 `Auto`/`Resume` 按钮（逻辑槽借用 `OpponentBack(0,0)`，不增 `CVisualId::COUNT`，坐标 `(300,0)`，位于离开按钮 `(300,176)` 正上方同一列、避开 `y=-100` 公共出牌行与手牌/提示/阶段按钮），F3 `ddz_delegate` 为备用入口；托管时阶段按钮隐藏但手牌可见，不把真人名字改成 AI 名。托管期间每 `DELEGATE_EFFECT_INTERVAL_TICKS`（45 tick）通过 `TickDelegateEffects` 重发头顶彩带粒（`CreateBirthdayEffect`），使托管特效持续存在；`EmitSeatEffect` 对 `LOBBY` 与 `SPECTATOR` 视角合并共享 `CClientMask`，避免高频重发溢出 `CEventHandler::MAX_EVENTS=128`；托管真人的投影皮肤（`m_aSeatIdentity` 经 `ApplyDelegatedSkinOverride`）及本人本地角色（`ModifyClientInfoSnapshot` 经 `LocalProjectionSkin`）统一替换为官方 `Robot` 皮肤并清空自定义颜色（不改 `pPlayer->TeeInfos()`），恢复操作后还原。`OnReset`/`TryJoinTable`/`ReleaseSeatToLobby`/`HandOffSeat`/`OnPlayerDisconnect`/`ResetClientFlow` 清 delegate 与 `m_aDelegateEffectTick`。
- UI 焦点输入门控：`HasUiFocus`（`PLAYERFLAG_CHATTING`/`IN_MENU`/`SCOREBOARD`）进入时控制器对 `m_aInputClickGate` 与 `m_aInputHoldGate` 调用 `RequireRelease()`（`m_aUiFocusHeld` 仅在进入边沿触发一次），焦点期间不把原始 UI 包喂给 `Observe()`；因此聊天栏回车发送/关闭、菜单或计分板退出不会把 UI 期间的 Fire 计数或回车键误判为桌边按钮点击，退出后首个已松开包只重定基（re-base），随后正常点击立即生效。`CRoomFireFilter` 在 UI 焦点、固定视角、`SetFlow`、`OnCharacterSpawn` 和 `OnReset` 时都用 `RebaseRoomFireFilter`/`ContinueFrom` 从角色已接受（无角色时取最后原始输入）的 Fire 计数继续，绝不把计数清零回 0，避免 `CountInput` 跨奇数回绕触发一次锤击；`HandleLobbyInput` 只用点击门控确认后的 `UpdatePress` 推进输出。具体实现见 `HandleLobbyInput`、`FilterPlayerInput` 与 `HandleDirectInput`。
- 原生粒子/状态：只用事件型 `CreatePlayerSpawn`（上桌）、`CreateDeath`（下桌，ClientId 传原真人）、`CreateBirthdayEffect`（托管开启及持续维持）、`CreateFinishEffect`（恢复）、`CreateHammerHit`（命中），`EmitSeatEffect` 对 `LOBBY` 与 `SPECTATOR` 合并共享 `CClientMask`，其余真实 viewer 按自身 flow 的 `TABLE_ORIGIN` 或 `LOBBY_ORIGIN` 算坐标；禁止 `CreateExplosion`（会遍历角色并可能 `TakeDamage`）。
- 道具：鸡蛋与西红柿完全免费（`EGG_PRICE = TOMATO_PRICE = 0`），不再扣除欢乐豆、不写积分库、无待处理回执，点击选项直接生成投影投掷物（`TryThrowItem`）。在 `SEATED`/`SPECTATOR` 视角下把光标悬停在有效目标 tee（上桌玩家可砸另外两个对手座位或前五真实旁观头像；旁观者可砸三个有效座位或除自己的前五旁观头像；空座、自己与第 6 槽 overflow 不可作为目标）上立即显示仅本观看者可见的两个道具圆盘选项（借用 UI head 段 `SeatToggle(2)`/`SeatToggle(3)` 槽位，即 `ItemWheelOption(0..1)`，不增 `COUNT`、不破坏 `StandaloneDelegate`），图标复用 `ddz1_item_egg`/`ddz1_item_tomato`，选项不显示名称（`RoleShowsName(EVisualRole::ITEM_OPTION) == false`，`ClearName`），配合更紧凑的圆盘间距（`ITEM_OPTION_HIT_RADIUS=28`、`ITEM_SEAT_WHEEL_RADIUS=82`/半角 `22°`、`ITEM_SPECTATOR_WHEEL_RADIUS=84`/半角 `21.5°` 且无悬停位移）。悬停在目标 tee 或两个选项上保持展开；离开两者 3 秒（`ITEM_WHEEL_LEAVE_TICKS=150`）后关闭；悬停另一个有效目标立即切换；点击选项投掷后保持展开方便连砸，点击两者之外关闭且不吞掉该次点击。目标离座/换人/变 bot 或 handoff/旁观退出或改名、悬停失效、打开 UI 焦点（聊天/菜单/计分板）、拖拽手牌、切流程、断开、结算/重发回大厅与 `OnReset` 均立即关闭。服务端 `MAX_AIM_DISTANCE` 放宽至 `1024` 以支持缩放/`dyncam` 客户端命中 485–499 半径的外弧旁观者。投掷只在 FirePressed 边沿提交。F3 菜单已移除 `ddz_item_egg`/`ddz_item_tomato` 条目与命令注册。
- 投掷物：显示用飞行投掷物由控制器内的 `doudizhu::CItemProjectilePool`（`item_projectile.{h,cpp}`，最多同时 `MAX_ACTIVE = 8` 个、`FLIGHT_TICKS = 16`，槽满时驱逐最早一枚并立即触发其命中）管理，不再继承 `CPickup`、不建世界实体、不调用 `SnapNewId()`。`SnapItemProjectiles` 仅为 `SEATED`/`SPECTATOR` 且支持 0.6 与 128 槽的客户端在 `[0, MAX_CLIENTS)` 内分配与真实玩家、`m_aVisualId` 投影槽位严格不相交的稳定快照 ID（飞行中不因新增玩家改 ID，被占用时立即迁到其它空闲 ID，无空闲 ID 时跳过飞行 tee 但命中粒子与购买提示照常），与 `SnapProjection`、`SnapChatHeads` 共用每帧 `aUsedSnapIds` 防重复键；所有投影 tee（卡牌/按钮/头像/旁观/道具圆盘/投掷物）的 `CNetObj_Character` 统一经 `doudizhu::FillProjectedCharacter` 写 `m_Tick = 0` 与 `m_HookX = m_HookY = 0`，静止投影在 delta 压缩下为 0 字节。皮肤 `ddz1_item_egg`/`ddz1_item_tomato`，按 viewer 的座位/旁观弧坐标做线性+正弦弧轨迹。
- 积分幂等：手牌结算沿用 `%s_ddz_hands`/`%s_ddz_points` 事务账本；`CPoints::SubmitItemPurchase` / `item-<nonce>-<client>-<seq>` 付费道具扣款账本接口保留供单测与后续扩展使用，但当前对局中真人砸鸡蛋/西红柿免费，控制器 `TryThrowItem` 直接触发投掷与 AI 反制，不写积分库、不发购买余额私聊。被砸中的真人目标（经 `ResolveItemTargetClientId` 与名字校验）仅收系统私聊，不发 `SendBroadcast`。
- 资源清单：109 张全部发布，每语言房间加载 84 项（59 公共 + 25 本地化按钮，含 `Auto`/`Resume` 与 2 张共享道具皮肤）。`resources.h/.cpp`、`generate_assets.py`、`check_skins.py`、`check_projection.py` 与相关单测必须同步数量与索引。
- 真实客户端粒子观感、皮肤像素与点击手感不能用服务端断言证明；未做真人验收时应明确说明。

## 七、积分

- 积分使用模组自己的三张表 `%s_ddz_points` / `%s_ddz_hands` / `%s_ddz_hands_backup`，DDL 在 `IDbConnection::FormatCreateDouDizhu*`。不得读写跑图积分（`record_points` / `%s_points`），也不得把 `CSeatState::m_Score` 当作长期积分 —— 它只是本张桌子的累计值。
- 按精确玩家名保存（`BINARY` / `utf8mb4_bin` 比较），重连后按名字恢复。同名继承不是身份认证，文档与提示里不能写成防冒名。
- 写入以 `(HandId, Name)` 为幂等键：同一手重复提交不得重复计分，同一键不同 delta 视为冲突并整体回滚，总分饱和而非回绕。主库失败时保留备份行，不自动回搬，需人工核查。
- 积分用客户端整数分数栏显示：`ScoreUsesTime()` 返回 `false`，不显示时间，不写 clan。显示值截断在 `[POINTS_DISPLAY_MIN, POINTS_DISPLAY_MAX]`，即 `[-999, 99999]`；精确欢乐豆由 `/points [player_name]` 给出，排名由 `/rank [player_name]` 给出。
- 负分合法：不阻止上桌、准备或继续扣分，没有破产判定。
- `sv_ddz_base_score`（默认 10）与 `sv_ddz_max_multiplier`（默认 64）只在 `LOBBY` 生效；手牌进行中调用 `SetStakeConfig` 必须返回 `false` 且不改变当前配置。农民的单独加倍作用在自己那份底注上，位于封顶之外；三家增减始终零和。
- 积分增减用系统私聊（`TEAM_WHISPER_RECV`，作者 `系统`/`system`），正文不重复发送人名；入服时的积分说明用普通消息。
- `/points [player_name]` 与 `/rank [player_name]` 走控制器 `HandleChatCommand`（经 `ParsePointsChatCommand` 精确匹配命令词并拒绝 `/pointsfoo`、`/rankteam` 等无关指令，避免落入原版跑图命令），调用点在 `OnSayNetMessage` 的斜杠命令分支（`gamecontext.cpp`）。该调用在普通聊天的广播、禁言与刷屏检查之前，也先于斜杠消息按长度计算的刷屏检查；因此禁言玩家仍能查分与排名。移动调用点会改变这两条命令的可用性。不带参数查询自己，带参数按精确字节玩家名查询他人；超长名称直接返回过长提示而不截断成前缀名。`/points` 仅查欢乐豆（跳过全表排名计数），`/rank` 按 `Points > ?` 计算并列排名。
- 表结构与四阶段写入的说明在 `docs/DATABASE.md`。
- 投影检查器 `tools/doudizhu/check_projection.py` 里的常量必须与 C++ 侧一致；改了几何就同步改检查器与其单测，否则验收会在错误的坐标上通过。

## 七之二、投票菜单与自动准备

- 默认 `data/autoexec_server.cfg` 先 `clear_votes`，菜单版块为语言（「中文（简体）」「English」）、异常处理（「脱离卡死 / Unstuck」）与桌边互动（托管/恢复、鸡蛋 10 豆、西红柿 25 豆）。这些条目不是真投票：`OnCallVoteNetMessage` 在 `DoSeeOthers`、`RateLimitPlayerVote`、`m_VoteCloseTime` 之前，按描述在 `m_pVoteOptionFirst` 里解析出条目，把**命令**（不是显示名）交给 `IGameController::HandleVoteOption`。控制器消费即返回，不发起投票、不执行命令、不受投票冷却与他人投票阻塞。
- 菜单命令是保留 token：`ddz_lang_zh`、`ddz_lang_en`、`ddz_reset`、`ddz_delegate`。`add_vote` 会先用 `Console()->LineIsValid` 校验命令，未注册的名字会被静默丢弃（该段之后紧跟 `stdout_output_level -1`，日志里看不到），所以这些 token 在 `OnConsoleInit` 注册为空参数命令，回调 `ConDdzMenuToken` 只记一行日志。投票路径在命令执行前就拦截，因此手动输入 token 无副作用，**不要**把它实现成有副作用的真实命令。
- 改菜单文案只改 `add_vote` 的显示名；改行为要同时改 token 与控制器里的比较。
- 清空投票选项只影响菜单，不影响原生的踢人与旁观投票：`sv_vote_kick` 与 `sv_vote_spectate` 的默认值仍是 `1`，不写进 cfg。
- 复决权在 `data/autoexec_server.cfg` 的 CUSTOM VOTES 段设为 `sv_vote_veto_time 0` 关闭，不改 `src/engine/shared/config_variables.h` 的上游默认值（20）。上游语义：在线满该分钟数、非旁观且在动的玩家可对非踢人/非旁观投票行使一票否决（反对立即否决，弃权阻断通过）。
- 语言切换集中在 `SetLanguage`，进服语言房间点击两侧国家球与 F3 投票菜单共用；在语言房间内选完（点击球或菜单）即推进到材质房间（或 `sv_ddz_resource_room 0` 时直接进大厅），确认走系统私聊。语言房间期间不推进资源加载、不发皮肤 URL 私聊。
- `ShouldSendSkinReminder` 只在 `EResourcePhase::PENDING`（尚未点 LOAD）每 10 秒提醒；点 LOAD 进入 `LOADING` 后立即停止，不再提醒。
- 脱离卡死由 `ResetClientFlow` 实现：座位经 `HandOffSeat`（大厅释放、牌局中交给 AI），清材质/验证房间、手势与输入门限、验收脚手架、旁观路由、聊天替身，`SetInitialAfk(false)`、`OverrideDefaultEmote(EMOTE_NORMAL, …)`、清 `m_pLastTarget`，队伍复位后 `SetFlow` + `PlaceCharacter`。**不得**触碰 `m_Points`、`m_aLanguage*`、`m_aHandId`；尚未选语言时回到语言选择房间，`sv_ddz_resource_room 0` 时退化为回大厅。
- 自动准备：`doudizhu/ready.h` 的纯函数给出时间表（已过秒数 0,10,20,25,26,27,28,29 ↔ 剩余 30,20,10,5,4,3,2,1），`TickAutoReady` 在 `Tick` 中位于 `FillBots`/`StartHandWhenLobbyReady` 之前，用 `while` 补齐跳帧后到期调用 `m_Session.Ready`。状态是 `m_aReadyStartTick`（-1 表示未运行）与 `m_aReadyReminder`（下一个提醒索引），提示走系统私聊。
- 取消点：手动 Ready（`TryPressButton` 的 `"Ready"` 与 `ApplyInputAction` 的 `LOBBY` 分支）、`ReleaseSeatToLobby`、`HandOffSeat` 的牌局分支、`OnReset`、以及 `TickAutoReady` 内座位失效的分支。新增座位释放路径时要一并取消，否则旧倒计时会落到下一任座位上。

## 七之三、出牌提示

- 按钮在 `UpdateProjectionInput` 的 `PLAYING` 分支点亮，点击走 `TryPressButton` 的 `"Hint"` 标签分支，转给 `ApplyHint(Seat)`。不要在绘制侧另写命中坐标：按钮位置由 `CLayout::ButtonOffset` 唯一决定。
- `ApplyHint` 先校验座位与客户端有效、`State() == PLAYING`、`ActingSeat() == Seat`。`IsRoundOpen()` 时只回答「本轮由你领出，任意选牌」，不改任何状态；这条分支和投影里的按钮条件必须同时成立，任何一侧单独放宽都会让提示落到无意义的牌局状态上。
- 枚举用 `LegalResponses(Hand, m_Session.LastPlay())`（`rules.cpp`）。结果为空时**不清空**玩家已有选择，只告知只能 Pass：玩家可能已经手动选好了要弃的牌，清掉反而破坏他的操作。
- 非空时用 `Responses[secure_rand_below((int)Responses.size())]` 等概率取一套，不按牌力挑最优。`secure_rand_below` 带 `dbg_assert(below > 0)`，只能在非空分支调用。
- `doudizhu/hint.h` 的 `HintSelection(Hand, Play, pSelected, HandLimit, pSelectedCount)` 先 `std::fill(pSelected, pSelected + HandLimit, false)` 清空调用方声明的整个范围，**不是**只清 `Hand.size()`：`m_aSelected[Seat]` 是 `MAX_HAND_CARDS` 定长数组，残留的旧标记会被下一次提交当成选中。清空后按多重集匹配把出牌里的每张牌对应到一个手牌索引，每个索引最多用一次，因此对子、炸弹里的重复牌各占一个位置。入参非法或任一张牌匹配不到时返回 `false`，此时已清空且计数保持 0。越出 `HandLimit` 的索引一律不写。
- 成功后 `ClearSelection(Seat)` → `std::copy` 回 `m_aSelected[Seat]` → 写 `m_aSelectedCount[Seat]` → `EndDrag(ClientId)`，再用 `SayLang` 告知选中的牌（`FormatCards`）与「点 Play 出牌」，并记一行 `hint; seat= client_id= cards= combo=`。
- 提示永不调用 `Session.Play`，也不改轮次、积分与计时：选中的牌仍要玩家自己点 Play，服务端照常校验。
- `src/test/doudizhu_hint_test.cpp` 覆盖索引映射、对子与炸弹的重复牌匹配、越界与空出牌的拒绝、既有选择被清除、`HandLimit` 之外的索引不被写入、以及 `LegalResponses` 的每套结果都能映回手牌。

## 八、变更纪律

- 只改与任务相关的文件，不做顺手重构、全文件格式化或换行风格统一。
- 改完至少跑一次受影响的最小集合：动了 C++ 就编译 `game-server`（必要时加 `testrunner`）；动了 Python 检查器就跑对应单测；动了文档就跑站点构建与两个站点检查器。
- 编译成功不等于测试通过。测试没跑就写"未运行"，不要写成通过。
- 真实客户端观感（颜色、遮挡、字号、点击手感）无法用服务端断言证明；这类结论若未做真人验收，明确写出来。
- 未经要求不部署、不操作远端主机或容器、不提交、不推送、不打 tag、不追 CI 状态。
- 提交前用 `git diff --check` 与 `git status --short` 复核。`git diff --check` 对既有 CRLF 文件会报行尾空白，这是换行风格导致的，先确认是否本轮引入再处理。
- 代码风格由 `scripts/fix_style.py --dry-run`（clang-format）、`ruff format --check`、`ruff check`、`shellcheck`、`shfmt -d` 约束；`.clang-format`、`.clang-tidy`、`ruff.toml`、`.editorconfig` 是权威配置。

## 九、不要把机器信息写进仓库

以下内容一律不进入被跟踪的文件，也不写进提交信息、日志片段或文档示例：

- 本机的绝对路径、用户名、主机名；
- 远端主机地址、端口、账号、SSH 与容器部署命令；
- 访问令牌、Cookie、密钥、数据库连接串；
- 特定开发工具的安装路径、配置目录或缓存位置。

需要记录机器相关的设置时，放在不入库的本地文件里（例如 `data/myServerconfig.cfg` 用于部署侧的配置覆盖，它本来就被入口与 `autoexec_server.cfg` 的 `exec` 读取）。文档与示例中一律使用仓库相对路径。

## 十、相关文档

- 规则与房间流程：`docs/doudizhu/gameplay.md`
- 架构与投影机制：`docs/doudizhu/architecture.md`
- 界面、视角与输入：`docs/doudizhu/presentation.md`
- 地图与材质打包：`docs/doudizhu/assets.md`
- AI 档位、神经专家与实测：`docs/doudizhu/ai.md`
- AI 离线训练、蒸馏与后训练框架：`tools/doudizhu_ai/README.md`
- 测试与已验证边界：`docs/doudizhu/testing.md`
- 部署与本地构建：`docs/doudizhu/quick-start.md`
