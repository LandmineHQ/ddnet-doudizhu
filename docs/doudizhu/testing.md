# 测试与已验证边界

这一页列出哪些结论有实测支撑、用什么命令复现，以及哪些部分**没有**被验证。区分这两类是为了让读者能判断每条陈述的可信度。

## 一、实际运行过的检查

以下都是在本仓库的 Windows 开发机上真实执行过的命令与输出特征。

### C++ 单元测试

```sh
cmake --build build --target game-server testrunner -j 8
./build/testrunner.exe --gtest_filter='*DouDizhu*' --gtest_brief=1
```

覆盖范围：规则引擎的牌型判定与比较、session 状态机的合法/非法转移、投影的 id 槽位唯一性与对手牌组几何、身份标签与提示的字段、私聊节流节奏、AI 的动作合法性与三档不变量、明牌在旁观与各上桌视角下的可见性，以及语言层：地区到语言的映射、每条规则错误的中文对应、中英两版投影标注。

输出形态为 gtest 的通过计数。具体数量会随用例增减变化，因此不在文档里写死；判断标准是 `FAILED` 为 0。

最近一次在 Windows/MinGW 开发机上实际运行的结果是 262 个 DouDizhu 用例全部通过、退出码 0（涵盖纯神经三档 AI、`DDZNN01` v4 19.7M 参数 3 角色主干与 4 阶段头 INT8 `< 1e-4` 数值一致性、108 维对手信念头与 V3 公开信息零泄漏边界、无模型 `NO_MODEL` 安全兜底、明牌/未明牌精确残局求解、`CBotSocialController` 队友失误/对手干扰砸道具与防乒乓反击及真人托管排除、`ResolveSeatEmoticonVisualId` 跨视角 AI 气泡路由、托管按钮几何与 UI 焦点输入门控、旁观投影无武器与胜者尾迹资格、固定视图武器快照过滤与低 id 增删投影稳定等），另有 2 个禁用用例不计入失败；`DDNet-Server.exe` 与 `testrunner.exe` 均可直接启动。早期两者曾因 `build/libwinpthread-1.dll` 与工具链自带同名 DLL 大小不一致而以 `0xC0000139` 退出，换上匹配的 DLL 后解除，见第五节。

AI 与社交用例重点覆盖：`doudizhu_expert_test.cpp` 中的独立参考 minimax（只调用 `rules.h::LegalResponses` 与真实 `CCardList`）与专家残局精确求解逐根动作对比、V4 INT8 与 Python 量化副本逐层对齐、`V3FeatureAndBeliefMaskRespectPublicContract`（54 张守恒、公开底牌归属地主、明牌零隐藏不确定性与未公开手牌零泄漏）、固定完整合法世界战术断言；`doudizhu_bot_test.cpp` 的纯神经三档确定性与 `NoModelFallsBackSafelyWithoutHeuristics` 兜底检查；`doudizhu_interaction_test.cpp` 的 AI 社交砸道具/主动表情/冷却与单手上限定量校验及托管真人排除；`doudizhu_presentation_test.cpp` 的 AI 座位气泡路由校验；`doudizhu_benchmark_test.cpp` 的跨手/跨部署覆盖率归一化与配对汇总。

本轮新增用例针对两处新行为：明牌后的地主手牌对旁观者与另外两个上桌视角都投影为牌面、地主本人不重复投影、未明牌手牌与发牌阶段仍只有牌背；以及两家对手牌组在 `OTHER_X = ±180`、`OPPONENT_STEP_X = 24`、每行 10 张两行时的组宽、中央净距、外缘不越毛毡、AI 开关仍在 360 瞄准半径内且不与牌体重叠。

投影转储里的 `seatRevealed` 列（`WriteProjectionFile` 的测试 CSV 末列）取自会话 `CSeatState::m_Revealed` 的只读副本，只供 `check_projection.py` 判定「该座位确实明牌」。它不是网络协议字段，也不进入生产快照；缺该列的旧转储按 0 处理，即继续按未明牌严格校验。

### Python 静态检查

```sh
python -m unittest tools.doudizhu.test_check_projection tools.doudizhu.test_package_assets tools.doudizhu.test_sync_official_skins tools.doudizhu.test_check_server_package
```

- `test_check_projection` 用合成投影行验证检查器本身的规则：三身份、相对座位、透明皮肤、提示长度上限、variance 与 landlord 一致性、三条资源提示与 LOAD 同行（`RESOURCE_HINT_Y = BUTTON_Y`）、以及中英两版标注与「超出5个」溢出文案。
- `test_package_assets` 用临时目录构造一份缩小的合成清单（65 张最小合法 PNG，8 个按钮标签）验证打包器的成员数、固定时间戳、可复现性、缺图/多图/错画布/非 PNG/截断 PNG/缺地图/重复清单等失败路径，以及 `ddz1_*` 同时发布到 `skins/` 与 `skins/community/`：两目录各与合成清单项数相同、内容一致、过期文件各自清理、重复运行幂等。合成清单只为覆盖路径，与真实的 109 张清单无关，断言一律以清单长度而不是硬编码数字为准。
- `test_sync_official_skins` 用进程内的 HTTP 夹具模拟官方目录，验证 `normal` 与 `community` 双类型及跨类双向发布：两类各自的标准/UHD 主路径会同步生成到另一皮肤目录（且不产生额外 HTTP 下载）、community 图片从 `/community/` 前缀请求、同名及大小写变体在两个分类各留一份且不互相覆盖、只有 community 记录的目录也能镜像、重跑零下载、上游图片替换同步更新跨类副本、缺失/被篡改的跨类副本在重跑或离线 `materialize_local_mirrors` 时恢复、目录增删与同名跨类切换正确清理或替换、下载失败保留上一版镜像、坏 community PNG 与截断 PNG 在发布前拒收、大小写冲突（含 community 内）、`ddz1_*` 与手写文件不被删除、路径穿越与命名空间冲突、空目录、非法类型，以及 `check_mirror` 对主路径与跨类副本的缺失、篡改与未知类型的检出。没有任何测试访问外网。
- `test_check_server_package` 在临时目录合成最小 ZIP 与 tar.xz，验证服务端包校验器：合法包通过，缺地图、缺 `data/mapres/` 标记、`mapres` 内出现图片、混入皮肤/字体/音频/根级精灵、混入客户端可执行文件、多个顶层目录、缺词表、缺 `maps7`、路径穿越、空归档与未知扩展名都失败。
- `test_container_entrypoint` 用临时目录直接运行 `tools/doudizhu/container-entrypoint.sh`，验证容器入口：首次启动补齐模板、已有文件不被覆盖、删除后重启补回、新版本新增文件进入旧卷、卷内额外文件保留、空 `mapres` 重建、嵌套目录逐级创建、同名目录/符号链接/文件占目录/不可写目录均非零退出且不启动服务端、参数透传。Windows 开发机用 Git 自带的 `sh.exe` 运行，不可写目录用例在 Windows 上跳过。

这些测试验证的是检查器与打包器，不是游戏本身。它们不能替代真实对局。

### 构建产物一致性

```sh
python tools/doudizhu/check_build_outputs.py \
  --map build/data/maps/doudizhu.map \
  --archive build/data/doudizhu-assets.zip
```

校验：地图非空、ZIP 内地图与本次生成的一致、成员数为 1 张地图 + 清单声明的材质数、无路径穿越、CRC 正常。这个检查只针对 `doudizhu-assets.zip`，也就是客户端资源包，与服务端包是两件独立产物。

### 服务端包只含服务端数据

```sh
python tools/doudizhu/check_server_package.py build/DDNet-20.3-win64.zip   # 或 .tar.xz
```

这个检查读取构建产出的真实归档，验证服务端包只携带服务端运行所需的数据：

- 必须有：服务端可执行文件、`license.txt`、`storage.cfg`、`data/maps/`、`data/maps7/`、`data/mapres/`、`data/autoexec_server.cfg`、`data/doudizhu_ai.bin`、`data/wordlist.txt`、`data/censorlist.txt`、`data/announcement.txt`、`data/maps/doudizhu.map`；
- `data/mapres/` 必须是空目录：DDNet 的存储层只靠这个路径是否存在来识别数据目录，服务端不读取其中的图片；
- 不得出现：客户端可执行文件、`data/skins/`、`data/fonts/`、`data/audio/`、`data/editor/`、`data/languages/`、`data/shader/`、`data/themes/`、`data/countryflags/`、`data/communityicons/`、`data/menuimages/`、`data/assets/`、`data/skins7/`，以及 `data/` 根下的图片。

`ci.yml` 在 `Package the server` 之后、上传 artifact 与构建镜像之前运行这个检查，所以泄露客户端资源的包不会进入 Release，也不会成为镜像的基础。它同样检查唯一顶层目录、重复成员与路径穿越。

本地实测（Windows，`CLIENT=OFF`）：服务端包从 52,089,716 字节、986 个归档条目降到 13,397,368 字节、57 个条目；`doudizhu-assets.zip` 不受影响，当前 392,852 字节、81 个成员（1 张地图 + 109 张材质，大小随地图 quads 变化）。解压该包后在包目录启动服务端，日志出现 `storage: added path '$DATADIR' ('data')`、`Dou Dizhu mod v0.0.1-beta4 / DDNet 20.3`、`Found ... maps for maplist`，三个 AI 座位自动入座，说明空的 `data/mapres/` 足以让服务端识别数据目录并加载地图。

### 容器数据卷

镜像用命名卷保存 `/opt/ddnet/data`，入口脚本每次启动前只补卷中缺失的普通文件。`ci.yml` 的 `Build the container image` 任务用真实命名卷验证以下性质，不靠读 Dockerfile 推断：

- 首次启动后卷内有 `autoexec_server.cfg`、`maps/doudizhu.map`、`wordlist.txt`，`mapres/` 存在且为空；
- 入口新建的目录和文件属主为 `ddnet`（uid 10001），服务端进程的 effective uid 也是 10001，而不是入口用过的 root（从 `/proc/*/status` 读 `DDNet-Server` 的 `Uid:`，因为 `docker exec` 以容器的 root 运行，不能用来判断服务端身份）；
- 容器内 `HOME=/home/ddnet` 且家目录属主为 uid 10001，日志里 `$USERDIR` 为 `/home/ddnet/.local/share/ddnet`，同时出现 `server name is '斗地主 DouDiZhu - 来一盘斗地主吧！'` 与 `controller initialized`：补完卷不一定意味着服务端能启动，这两行证明它真的跑起来了；
- 修改卷内 `autoexec_server.cfg` 并删除地图和词表后重启：日志出现 `entrypoint: restored maps/doudizhu.map` 与 `entrypoint: restored wordlist.txt`，被删文件恢复、改动保留、文件属主不变；
- 把 `wordlist.txt` 位置建成目录后启动：容器非零退出，日志含 `entrypoint:` 与 `not a regular file`。

本地复跑入口逻辑（无需 Docker，但需要 POSIX `sh`）：

```sh
python -m unittest tools.doudizhu.test_container_entrypoint
```

共 15 条用例。其中 root 降权分支的两条（把运行用户的家目录交给服务端、取不到家目录即拒绝启动）通过 `PATH` 上的替身 `id`/`chown`/`setpriv`/`getent` 模拟，不需要真实 root；Windows 的 Git `sh` 会把 `/usr/bin` 排在传入的 `PATH` 之前，替身无法生效，因此这两条在 Windows 上跳过、在 Linux CI 上实跑。

真实容器验证只能在 Linux 上做，本地开发机没有 Docker，因此 `setpriv` 降权、卷属主与容器内 `HOME`/`$USERDIR` 三项**只在 CI 上验过**，请勿当成已本地验证。

### 地图可复现

连续两次构建 `doudizhu_map`，生成的 `doudizhu.map` 的 SHA-256 必须相同。生成器自身也会校验四个锚点处的 tile 并打印 hash。

### 站点产物

```sh
python tools/doudizhu/check_site_output.py \
  --dist docs/.vitepress/dist \
  --source src/game/server/doudizhu/resources.cpp \
  --images-dir docs/public/images \
  --mirror-dir docs/public/mirrors/ddnet-skins
```

校验：`index.html` 存在、`skins/` 与清单完全一致、站点里的截图与 `docs/public/images/` 一致；`downloads/doudizhu-assets.zip` 若出现在 `dist` 里则直接失败——整包只作 Release 附件，不进站点。加上 `--mirror-dir` 后还会按 `manifest.json` 逐张核对官方镜像的 SHA-256 与 `LICENSES.md` 是否存在；不传该参数时不检查镜像。

### 图示

文档里的五张示意图由脚本生成，不手改 PNG。生成代码与字体子集在 `svg/`，产物在 `docs/art/*.svg` 与 `docs/public/images/*.png`：

```sh
python svg/render_docs_art.py --browser /path/to/chrome              # 重写 SVG 与 PNG
python svg/render_docs_art.py --check --browser /path/to/chrome      # 重渲染比对
python svg/render_docs_art.py --check-committed                      # 标准库，无浏览器
python svg/render_docs_art.py --check-svg                            # 生成器与已提交 SVG 比对
```

生成时每个标注都用字形轮廓量出墨水范围：标注跑出页面边距，或两个标注的墨水范围相交超过 1 px，脚本直接报错，不写文件。`--check` 另外做一次重渲染与逐像素比对，允许 1.2% 的像素轻微差异。两者分工不同：前者管「标注有没有撞在一起」，后者管「同一份源码在新机器上渲染是否漂移」。它们都不判断版式是否好看。

Chrome 与 Edge 在本机渲染同一份源码的差异为 0.0000%，所以 1.2% 的容差是宽裕的，不是勉强卡过。

`render-docs-art.yml` 监听 `svg/**`：该目录改动时，它先用 `--check-svg` 比对生成器输出与已提交的 SVG，只有两者不同才在固定版本 Chromium 下重渲染、提交 `docs/art` 与 `docs/public/images`，然后派发一次 `ci.yml`（带 `deploy=true`）把新产物构建并发布；手动触发则总是重渲染。普通 CI 的 `docs` 作业只跑 `--check-committed`，不安装浏览器、Playwright 或 fontTools。派发是必需的：用 `GITHUB_TOKEN` 推送的提交不会触发新的 `push` 运行。

测试用 `python -S` 启动四个无浏览器用例（它们只跑 `--check-committed`），因此误引入第三方依赖会直接失败；两个 `--check-svg` 用例与三个启动无头浏览器重渲染五图的用例需要 fontTools，前者只要生成器能建图即可，后者约耗时 1 分钟且没有浏览器时跳过并说明原因。

## 二、证据的性质

需要明确区分三类证据：

| 类型 | 例子 | 能证明什么 |
| --- | --- | --- |
| 服务端快照数值 | `check_projection.py` 读取的投影转储 | 服务端实际发出的坐标、id、皮肤、朝向 |
| 客户端 stdout | 客户端日志中的连接与加载记录 | 客户端确实连上并请求了资源 |
| 真实像素/鼠标 | 人工截图、真人操作 | 肉眼观感与手感 |

本仓库的自动化证据以第一类为主。客户端截图像素路径在无窗口环境下会在 `WindowActive()` 处提前返回，读不到像素，因此不能声称做过逐像素验收。

第二类只在少数验收运行里作为连接成功的旁证。第三类仅来自开发过程中的人工观察，且截图是历史界面的记录，不作为本轮改动的验收。

## 三、没有验证的部分

明确未验证，不应从现有证据推断为已通过：

- **Windows 11 实机**：CI 在 `windows-latest`（Windows Server）上构建 x64 目标，没有在 Windows 11 桌面实机运行过。工作流里的 `_WIN32_WINNT` 与 `NTDDI_VERSION` 只是把目标版本声明为 Windows 10/11，不等于实机验证。
- **真实鼠标与手感**：所有输入路径都由合成输入或单元测试覆盖，没有真人逐像素点击的验收记录。
- **容器镜像**：本机没有 Docker/Podman，没有 `docker pull` 过任何已发布的镜像，也没有在本机运行过容器。镜像本身在 GitHub runner 上构建并烟测：`ci.yml` 的 `Build the container image` job 用 CI 产出的 Linux 包构建镜像，再启动容器读取启动日志。run `49066963380` 的该 job 全部 11 步成功，日志含 `server: Dou Dizhu mod v0.0.1-beta4 / DDNet 20.3`、`server: version 20.3 on linux amd64`、`server: Found 20 maps for maplist`，容器状态为 `running exit=0`。运行基座是 `ubuntu:26.04`，与构建 runner 的 glibc 一致（二进制要求 `GLIBC_2.43`/`2.39`，Debian 12 的基座在动态加载阶段即失败）；Dockerfile 里的 `ldd` 步骤负责在构建期暴露缺库。
- **128 客户端满载**：没有做过满载延迟与稳定性测试。
- **AI 强度对比与社交观感**：新版纯神经 V4 模型（`DDZNN01` v4，19.16 MB）已在本仓库从未参与训练的独立确认种子 `20270101`–`20270103` 上验证：相对旧版 V2 专家档在 1,200 局配对中胜率 **`+4.92pp`**（`599/1200` vs `540/1200`，`p = 0.0005`）、场均豆差 **`+13.34`**；三档阶梯在 `20270101`（各 400 局）呈清晰单调递增（`EXPERT` 对 `BASIC` `+12.75pp / +48.25 豆`，`EXPERT` 对 `ADVANCED` `+6.75pp / +16.70 豆`，`ADVANCED` 对 `BASIC` `+2.75pp / +22.45 豆`）；单线程 Release 出牌延迟 `p50=4.00 ms`、`p95=8.15 ms`、`p99=13.54 ms`、`max=24.63 ms`，全量 0 拒绝、0 回退，详表见 [ai.md](ai.md) 第六节。但仍**未做过**真实人类高手大规模对战、跨规则变体泛化、128 客户端满载并发延迟，以及真实客户端下 AI 砸道具抛物线与气泡表情的肉眼验收。
- **跨平台一致性**：Linux 构建只在 CI 里完整跑过，本地只在 Windows/MinGW 上完整跑过。
- **真实的多人客户端观感**：旁观者在结算后是否真的回到大厅、旁观与同桌看到的明牌是否与心跳同步、两家牌组与地图座垫挪开后实际是否不再相接，都需要真人多客户端确认。服务端侧的单测与投影检查已实际运行，但它们只能证明投影输入与几何，不能代替肉眼验收；`ddz1_transparent` 的透明效果、资源提示位置等旧项同样仍无逐像素验收。
- **旁观结算回大厅的集成路径**：控制器 `Tick()` 的 `SETTLEMENT -> LOBBY` 分支会把仍在旁观同一局的客户端送回大厅并写日志，但本轮没有针对该分支的控制器集成测试，只有代码路径与日志字段；因此上面那条仍待人工确认。

## 四、线上发布的状态

仓库已推送到 GitHub，站点与版本都已发布。以下状态按发布时的实际接口核对过，不是计划：

- **文档站点**：`https://landminehq.github.io/ddnet-doudizhu/`，Pages 的 `build_type` 为 `workflow`；站点根与 `downloads/doudizhu-assets.zip` 均返回 HTTP 200，该 zip 为 391022 B。
- **Release**：`v0.0.1-beta0` 到 `v0.0.1-beta4` 全部为 pre-release、非草稿，各带三个附件：`doudizhu-windows-x64.zip`、`doudizhu-linux-x64.tar.xz`、`doudizhu-assets.zip`。
- **GHCR 镜像**：只有 `v0.0.1-beta3` 与 `v0.0.1-beta4` 真正推送成功（各同时更新 `latest`）。`v0.0.1-beta0` 到 `v0.0.1-beta2` 的 Release 正文提到镜像，但当时镜像推送失败，对应 tag 在 GHCR 上不存在。
- **版本号一致性**：`v0.0.1-beta1` 到 `v0.0.1-beta3` 的二进制是在同步 `version.h` 之前构建的，启动日志里仍是 `v0.0.1-beta0`；`v0.0.1-beta4` 起二进制内版本与 tag 一致，已由烟测日志核到。
- **发布流程**：`v0.0.1-beta4` 起使用 `ci.yml` + `publish-binaries.yml` + `publish-docker-image.yml`。tag 只触发两个发布工作流，它们查找该 commit 已成功的 CI run 并复用其 artifact，发布阶段不编译。接受的 run 是该 commit 在 `main` 上的 push，或 `ci.yml` 在该 commit 上的手动派发（工作流 token 推送的提交不会产生 push 运行，插图更新链走的正是派发）。`v0.0.1-beta4` 的镜像在 `Verify the image archive matches this run` 首次失败（元数据里记的是带 `ghcr.io/` 前缀的完整名，断言比的是不带前缀的仓库名），修正断言后用 `workflow_dispatch`（`ci_run_id=49066963380`）补发，产物本身没有变化。

## 五、验收发现的真实缺陷

这个项目在开发过程中出现过若干只有靠日志才能定位的问题，记录在此以免重复：

- **对局结束不回大厅**：玩家停留在牌桌上且没有 LEAVE 按钮。根因是结算后没有重置该客户端的流程状态。
- **旁观者看不到身份**：身份标签只在 `SEATED` 视角生成，旁观视角没有生成三条标签。
- **AI 接手后身份未更新**：座位交给 AI 后投影仍显示原玩家名称，大厅缩略图同样没有刷新。
- **手牌点击范围偏小**：牌用圆形半径判定，导致牌的上方和下方点不到。改为按牌的完整高度做矩形判定。
- **流程状态缺验证房间分支**：`FlowForClient` / `RegionForClient` 没有 `VERIFYING` 分支，验证房间的客户端拿到错误区域锚点。
- **本机测试程序启动即退出**：`testrunner.exe` 与 `DDNet-Server.exe` 以 `0xC0000139`（STATUS_ENTRYPOINT_NOT_FOUND）退出、无任何输出。根因是 `build/libwinpthread-1.dll`（56,466 字节）与 MinGW UCRT 工具链自带的同名 DLL（56,832 字节）不一致，Windows 优先加载 exe 同目录的那一份。换成工具链匹配的 DLL 后两者均可启动，gtest 因此得以在本机实际执行。
- **左侧对手牌组相接**：两家座位在 `±160`、步长 30 时，两扇 10 张牌背在中间相接。座位外移到 `±180`、步长收到 24，中央留出 80 单位净距，同时把 AI 开关向内收 20 以保持在瞄准半径内，并重新生成地图座垫。

这些问题现在都有对应的单元测试或投影检查覆盖。

## 六、如何复跑

最小复跑集合：

```sh
# 1. 构建与单元测试
cmake --build build --target game-server testrunner doudizhu_assets -j 8
./build/testrunner.exe --gtest_filter='*DouDizhu*' --gtest_brief=1

# 2. Python 检查器与打包器
python -m unittest tools.doudizhu.test_check_projection tools.doudizhu.test_package_assets tools.doudizhu.test_sync_official_skins tools.doudizhu.test_check_server_package
python -m unittest tools.doudizhu.test_container_entrypoint

# 3. 产物一致性
python tools/doudizhu/check_build_outputs.py \
  --map build/data/maps/doudizhu.map \
  --archive build/data/doudizhu-assets.zip

# 4. 服务端包只含服务端数据
cmake --build build --target package_default
python tools/doudizhu/check_server_package.py build/DDNet-20.3-win64.zip

# 5. 站点
DOCS_BASE=/ npm run build --prefix docs
python tools/doudizhu/check_site_output.py --dist docs/.vitepress/dist
```

如果要跑真实对局，用 `bohrium/Play_DouDizhu.cmd` 启动一个服务端与一个客户端，或按 [快速开始](quick-start.md) 的说明用容器。

## 七、相关页面

- 被测试的对象：[规则与房间流程](gameplay.md)、[架构与投影机制](architecture.md)
- AI 的证据与限制：[AI 档位与决策](ai.md)
- 长版开发记录：[M1_ACCEPTANCE.zh-CN.md](M1_ACCEPTANCE.zh-CN.md)、[M2_ACCEPTANCE.zh-CN.md](M2_ACCEPTANCE.zh-CN.md)、[PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md)
