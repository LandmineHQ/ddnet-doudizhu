# 快速开始

本仓库是 DDNet 的服务端分支，只发布斗地主服务端，不会编译或发布客户端。服务端跑起来以后，用与本次构建协议兼容的 DDNet 0.6 客户端连接即可。

当前版本：模组 `v0.0.1-beta23`，基于 DDNet `20.3`。版本号定义在 `src/game/server/doudizhu/version.h`，同时出现在启动日志、进服 MOTD 与聊天提示、`/info` 以及 Release 说明里；`src/engine/shared/config_variables.h` 与 `src/game/server/gamemodes/doudizhu.cpp` 里的 MOTD/welcome 默认值含同一版本字面量（前者不能引用版本头，后者必须逐字节匹配默认值），发版时要一起改。进服提示会显示「模组版本 / DDNet 版本」，并给出牌面皮肤地址、皮肤与地图包发布页、文档地址；同一份提示按收件人的界面语言拆成中英两版，不再堆叠双语。

CI 与发布分开：`ci.yml` 在 `main` 上编译、测试、打包并构建与烟测容器镜像，上传 Windows/Linux 服务端包、材质包与镜像归档。Windows 与 Linux 是两个并列的构建作业；文档站作业不依赖编译，与两者同时起跑，`deploy-pages` 只等它；容器镜像作业只依赖 Linux 构建，不等 Windows。`publish-binaries.yml` 与 `publish-docker-image.yml` 在推送 `v*` tag 时查找该 commit 已成功的 CI run，下载同一批产物并发布 Release 与 GHCR 镜像，发布阶段不重新编译。接受的 run 是该 commit 在 `main` 上的一次 push，或 `ci.yml` 在该 commit 上的手动派发——后者是必要的：用工作流 token 推送的提交（例如 `render-docs-art.yml` 更新的插图）不会触发新的 push 运行。两者都支持手动 `workflow_dispatch`（指定 `version`、可选的 `ci_run_id`），用于补发。

客户端库（Android、Emscripten、iOS）的构建工作流已移除；CI 只构建 `game-server`、`testrunner` 与材质包，产物为 Windows/Linux 服务端包和 `doudizhu-assets.zip`。

## 一、使用容器镜像

镜像里已经有服务端、服务端地图与默认配置，宿主机不需要任何构建依赖。牌面纹理不在镜像内，客户端按服务端下发的地址从文档站下载。

推荐用 Docker Compose 部署：把下面的内容保存为 `compose.yaml`，之后用 `docker compose` 管理启动、日志与停止。

```yaml
services:
  ddnet-doudizhu:
    image: ghcr.io/landminehq/ddnet-doudizhu:latest
    container_name: ddnet-doudizhu
    restart: unless-stopped
    ports:
      - "8303:8303/udp"
    volumes:
      - ddnet-server-data:/opt/ddnet/data

volumes:
  ddnet-server-data:
```

```sh
docker compose up -d      # 拉取镜像并在后台启动
docker compose logs -f    # 跟踪服务端日志，第一次启动时用它确认版本与地图加载
docker compose down       # 停止并删除容器
```

正式部署时把 `image` 固定到具体版本（例如 `v0.0.1-beta23`）而不是 `latest`：`latest` 指向最近一次发布，`docker compose pull` 之后会换成新版本。

不用 Compose 时，等价的单条命令是：

```sh
docker run -d --name ddnet-doudizhu --restart unless-stopped \
  -p 8303:8303/udp \
  --mount source=ddnet-server-data,target=/opt/ddnet/data \
  ghcr.io/landminehq/ddnet-doudizhu:latest
```

这里的 `--restart` 与 `--rm` 不能同时使用，因此用 `-d` 让容器常驻；停止后执行 `docker rm -f ddnet-doudizhu` 清理。

端口是 **UDP**，`8303/udp` 不是 TCP。客户端的服务器地址写 `主机:8303`。

模板把命名卷 `ddnet-server-data` 挂到 `/opt/ddnet/data`。服务端的数据目录、配置和通用地图都在这个卷里，容器重建不会丢失；容器内的服务端仍按相对路径 `data/` 访问它们，因为镜像在包目录里为 `data` 留了指向该固定路径的符号链接。

<figure class="ddz-figure">
<img class="ddz-art" src="/images/deployment.png" alt="镜像内的只读模板与命名卷：入口只补缺失文件，已有文件不覆盖，位置类型冲突时拒绝启动" width="1440" height="760">
<figcaption>左侧是镜像内的只读模板，中间是命名卷，右侧是由文档站分发的客户端材质；下方四条规则是入口每次启动时执行的判断。</figcaption>
</figure>

[查看原尺寸图（1440×760）](/images/deployment.png)

| 数据 | 是否落盘 |
| --- | --- |
| 牌局状态 | 否，全在内存里，重启即清空 |
| 服务端日志 | 否，`logfile` 为空，写标准输出，由 `docker compose logs` 读取 |
| 配置与地图 | 是，位于卷内 `/opt/ddnet/data/` |
| DDNet/Dou Dizhu SQLite 数据库 | 是，位于卷内 `/opt/ddnet/data/ddnet-server.sqlite`；`sv_sqlite_file` 默认仍是 `ddnet-server.sqlite`，入口脚本把 `/home/ddnet/.local/share/ddnet` 链到卷上，所以这个文件写入的就是命名卷 |

每次容器启动时，入口脚本会先对比镜像内的只读模板与卷内内容，只补卷中缺失的普通文件：

- 卷里已有的文件一律不覆盖，哪怕它与当前镜像版本内容不同，因此你改过的 `autoexec_server.cfg`、地图和 `myServerconfig.cfg` 不会被升级抹掉；
- 手动删掉的文件会在下次启动时补回，新版本新增的地图或配置文件也会进入旧卷；
- 空目录 `mapres/` 会保留：DDNet 只靠它识别数据目录，服务端不读取其中任何图片；
- 如果模板需要文件的位置在卷里是目录或符号链接、卷不可写或复制失败，容器打印 `entrypoint:` 开头的错误并以非零状态退出，不会带着残缺数据启动；
- 入口需要以 root 补卷，补完后用 `setpriv` 降为 `ddnet`（uid 10001）再启动服务端；已存在文件的属主和权限不改，新建文件和目录归 `ddnet` 所有。降权时同时把 `HOME` 设为 `/home/ddnet`。服务端仍按默认 `sv_sqlite_file ddnet-server.sqlite` 在 `$USERDIR` 下打开数据库，但入口会把 `/home/ddnet/.local/share/ddnet` 做成指向卷的符号链接，`$USERDIR` 日志仍是 `/home/ddnet/.local/share/ddnet`，实际写盘却落在 `/opt/ddnet/data/ddnet-server.sqlite`：DDNet 竞速积分与斗地主 `%s_ddz_points` / `%s_ddz_hands` 都在这一个文件里。升级旧容器首次启动时，如果家目录里还存在旧的真实目录，入口会把 `ddnet-server.sqlite` 与它的 `-wal`、`-shm` 一起移进卷；卷里已有同名库时不覆盖，旧副本改名为 `.legacy` 保留在卷内。

配置项直接改卷内的 `data/autoexec_server.cfg`。命名卷不在宿主机的普通路径下，用项目镜像把文件取出来改，再放回去；不需要额外镜像，也不需要容器内有编辑器：

```sh
# 取出到当前目录
docker run --rm --entrypoint cp \
  -v ddnet-server-data:/data -v "$PWD":/host \
  ghcr.io/landminehq/ddnet-doudizhu:latest /data/autoexec_server.cfg /host/autoexec_server.cfg

# 用宿主机上的编辑器修改 ./autoexec_server.cfg，然后写回卷
docker run --rm --entrypoint cp \
  -v ddnet-server-data:/data -v "$PWD":/host \
  ghcr.io/landminehq/ddnet-doudizhu:latest /host/autoexec_server.cfg /data/autoexec_server.cfg
```

改完后 `docker compose restart ddnet-doudizhu` 生效。只想加少量部署覆盖时，也可以在卷里建 `data/myServerconfig.cfg`：`autoexec_server.cfg` 最后一行会 `exec` 它，后读到的值覆盖前面的默认值。

`docker compose down` 保留卷，只有 `docker compose down -v` 才会删除 `ddnet-server-data`；删除卷等于删除配置和地图，下次启动会从镜像模板重新生成一份默认内容。旧模板里的 bind mount（把宿主机目录挂到 `/opt/ddnet/data`）仍然可用，同样只补缺失文件；从更早的、没有挂载卷的容器升级时不会自动搬迁旧容器内部的文件，需要重新在卷内配置。

镜像不在内部编译代码：CI 先构建并验证 Linux 二进制包，再用该产物制作镜像，因此镜像与 Release 中的 `doudizhu-linux-x64.tar.xz` 是同一份代码。

## 二、使用二进制包

从 Releases 下载对应平台的包，解压后进入包内唯一的顶层目录：

```sh
./DDNet-Server -f data/autoexec_server.cfg          # Linux x64
DDNet-Server.exe -f data/autoexec_server.cfg        # Windows 11 x64
```

`autoexec_server.cfg` 位于包内的 `data/` 目录，不在包根目录；服务端按工作目录解析相对路径，所以在包根目录执行上面的命令。

`autoexec_server.cfg` 会加载服务端的默认配置，其中已经包含斗地主房间和纹理地址的默认值。地图在包内的 `data/maps/` 与 `data/maps7/` 下，服务端按工作目录解析这些相对路径。

服务端包只携带服务端运行所需的数据：`data/maps/`、`data/maps7/`、`data/autoexec_server.cfg`、`data/doudizhu_ai.bin`（专家档量化神经网络权重，约 3.76 MB）、`data/wordlist.txt`、`data/censorlist.txt`、`data/announcement.txt`，以及一个空的 `data/mapres/` 目录。空目录不是遗漏：DDNet 的存储层靠 `data/mapres` 是否存在来判断工作目录里的 `data/` 是不是数据目录，服务端并不读取其中的图片，所以包里只保留这个标记。109 张材质皮肤属于客户端资源，继续通过 Release 中的 `doudizhu-assets.zip` 与文档站上逐张发布的皮肤文件分发，不进入 Windows/Linux 服务端包，也不进入容器镜像。

Windows 包自带运行期 DLL（libcurl、libpng、sqlite3、zlib、libwinpthread 等），不需要额外安装。

## 三、必要的服务端配置

最小可用的一组配置：

```
sv_gametype doudizhu
sv_map doudizhu
sv_port 8303
sv_register 0
sv_ddz_resource_room 1
sv_ddz_bots 1
```

- `sv_gametype doudizhu` 选择斗地主控制器。没有它，地图里只有空房间。
- `sv_map doudizhu` 选择专用空地图。地图由 `tools/doudizhu/make_map.py` 生成，五个房间都在其中。
- `sv_ddz_resource_room 1` 让客户端在选择语言后进入材质加载房间，而不是直接进大厅。
- `sv_ddz_bots 1` 用服务端 AI 填满空座位，这样一个客户端也能打完一手牌。

积分相关的两项（默认值即为推荐值，只在大厅生效；手牌进行中修改会被忽略并沿用下一局）：

```
sv_ddz_base_score 10
sv_ddz_max_multiplier 64
```

- `sv_ddz_base_score`：一个农民底注的底分。
- `sv_ddz_max_multiplier`：叫分、炸弹、抢地主、明牌与春天的组合倍率上限；农民的单独加倍不在这个上限内。

积分存在模组自己的表里（`%s_ddz_points`、`%s_ddz_hands`、`%s_ddz_hands_backup`），与 `sv_sqlite_file` 指向的跑图排名库共用同一个文件，但表名与读写互不影响；默认 Docker 部署中该文件在命名卷的 `/opt/ddnet/data/ddnet-server.sqlite`。没有可用的数据库连接时，牌局仍能发牌、结算与显示，但积分只在本局内存中有效，重连后从 0 开始。

## 四、材质地址

客户端从两个基址下载牌面材质：`cl_skin_download_url` 取普通皮肤，开启 community 皮肤下载后改用 `cl_skin_community_download_url`。两个基址分别由 `sv_ddz_skin_download_url` 与 `sv_ddz_skin_community_download_url` 下发。二进制内置值均为空，默认部署值写在 `data/autoexec_server.cfg` 和容器配置里：

```
sv_ddz_skin_download_url "https://landminehq.github.io/ddnet-doudizhu/skins/"
sv_ddz_skin_community_download_url "https://landminehq.github.io/ddnet-doudizhu/skins/community/"
```

两个基址互相独立，可以指向不同主机或不同目录；community 基址留空而普通基址有值时，服务端按 `普通基址 + community/` 推导，已在运行的容器卷不需要迁移。

结尾的 `/` 是必需的。客户端直接把这个基址与文件名拼接成 `基址 + 文件名`，少了斜杠就会拼出错误地址；服务端会先补齐缺失的尾斜杠再下发。私有部署时把它们改成自己托管的目录，只要其中放有同一批 `ddz1_*.png` 即可，完整材质包见 Release 中的 `doudizhu-assets.zip`。

地址只存在于配置，不存在于二进制。C++ 代码里没有任何部署域名，改配置即可换材质源，配置项到客户端指令的归一化集中在 `doudizhu::ResolveSkinDownloadUrls`。

同一个基址还托管官方 DDNet 皮肤库的静态镜像，覆盖目录中的 `normal` 与 `community` 两类记录。客户端按 `cl_download_community_skins` 只选一个基址且不回退，因此两条记录及其 UHD 版本都会同时发布在两套路径下：`skins/<name>.png` / `skins/uhd/<name>.png` 与 `skins/community/<name>.png` / `skins/community/uhd/<name>.png`（若同名皮肤同时存在于两个分类，则各自保留自己的文件）。这不需要客户端改动，也不需要任何重定向：玩家穿官方库里的皮肤（包括语言选择房间的 `china` 与 `united_states`）时，无论是否开启 community 皮肤下载，客户端请求的路径都有对应文件。镜像由 `.github/workflows/sync-ddnet-skins.yml` 每日 UTC 02:00 同步，也可以用 `python tools/doudizhu/sync_official_skins.py` 手动刷新。

### 私聊下发的消息

服务端用收到私聊（客户端高亮并带提示音）下发，发送人名称随收件人语言显示为 `系统` 或 `system`。开启了 community 皮肤下载的客户端只用 `cl_skin_community_download_url`，不回退到 `cl_skin_download_url`，所以两条命令都要设：

```
cl_skin_download_url https://landminehq.github.io/ddnet-doudizhu/skins/
cl_skin_community_download_url https://landminehq.github.io/ddnet-doudizhu/skins/community/
```

第一条消息是操作说明（按 F1 后依次输入下面的配置），之后每个有值的基址各占一条独立消息，只含对应的 `cl_skin_*_download_url` 一行；分开发送是为了让客户端把每条命令单独当成一行输入。两条都未配置时只告知客户端服务器未配置皮肤地址，不会退回任何硬编码域名。自定义牌面同时发布在 `skins/` 与 `skins/community/` 两处，正是为了让这两种客户端都能取到 `ddz1_*`。

## 五、客户端侧的加载流程

客户端进入服务器后会经历五步，每一步都由点击推进，没有自动传送：

1. **语言选择房间**：左侧中国球皮肤 `china`、名称「中文」，右侧美国球皮肤 `united_states`、名称 `English`，屏幕上方用 broadcast 提示点击选择；点一侧即确定语言。
2. **材质房间**：按所选语言加载 84 个条目（52 张牌面、双王、卡背、透明皮肤、空白按钮、2 张共享道具皮肤与 25 个当前语言的标签按钮；109 张皮肤仍全部发布），点 LOAD 开始加载。
3. **验证房间**：屏幕上方用透明 tee 的名称显示一个四张牌组成的验证码，点出同样的四张牌后确认。
4. **大厅**：三个座位可选，点 JOIN 上桌，点 Ready 准备。
5. **牌局**：叫分、抢地主、明牌、出牌，结束后回到大厅。

材质下载链接的私聊指引只在点击 LOAD 之前每 10 秒提醒一次；一旦点了 LOAD 就不再发送。

积分的增减同样用收到私聊提示，例如「你获得了 20 欢乐豆」。这类提示的发送人是服务端构造的系统身份，不是任何真实玩家；普通流程提示（上桌、准备、阶段状态）仍走普通服务器消息。

不上桌而选 SPECTATE 时，自己的 tee 会在旁观视角里换成透明皮肤：牌桌和手牌区就在那个位置，实体 tee 会挡住它们。这只改本地看到的自己，其他玩家看到的仍是玩家设置的皮肤；旁观列表里的头像同理保留原皮肤。

跟牌时牌桌上会多出一个 HINT 按钮。点它只替你选中一套合法的出牌，不会直接打出；自己领出这一轮时没有这个按钮。

## 六、界面语言

模组自己产生的文字有两种版本：聊天提示、错误原因、状态行、座位身份牌、语言选择房间与材质/验证房间的固定标注。DDNet 0.6 协议不传 `cl_languagefile`，服务端读不到客户端界面语言；因此进服后先进入语言选择房间，由玩家自己点选：左侧中国球皮肤 `china`、名称「中文」，右侧美国球皮肤 `united_states`、名称 `English`。选择之后该客户端只加载该语言的 84 条皮肤清单。

该房间同时用 broadcast 提示选择语言；离开房间后 broadcast 立即清空。聊天指令 `/lang` 已删除，不再支持。

之后仍可随时在投票菜单里切换：按 F3 打开菜单，Language / 语言版块下有「中文（简体）」与「English」两项，点下即对本人生效，不会发起投票。菜单里另有「脱离卡死 / Unstuck」，用于界面异常时把自己恢复到进服前的状态：牌局进行中会把座位交给 AI 打完这一手，本人回到材质房间（尚未选语言则回到语言选择房间），积分与语言不受影响。

积分相关：

```
/points [player_name]   查询自己或指定玩家的精确欢乐豆
/rank [player_name]     查询自己或指定玩家的欢乐豆排名
```

不翻译的内容：皮肤材质名（`ddz1_*`）、按钮图标上的字、玩家昵称与 AI 名字、自由聊天。这些是资源标识或玩家数据，翻译后反而对不上文件与人物。牌桌上的 `LANDLORD` / `FARMER` 身份牌属于模组文字，中文读者看到的是「地主」/「农民」。

服务端所有者自己写的 `sv_motd` / `sv_welcome` 原样下发。仓库内置的那两条双语默认串是例外：检测到配置仍等于内置值时，服务端改为按语言给出单语版本。判断用精确字节比较，改过一个字符就会被当作自定义内容。

## 七、本地构建

```sh
cmake -S . -B build -G Ninja -DCLIENT=OFF -DTOOLS=OFF -DSERVER=ON -DDOWNLOAD_GTEST=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target game-server testrunner doudizhu_assets
```

`game-server` 依赖 `doudizhu_map`，所以每次构建都会重新生成 `build/data/maps/doudizhu.map`；`doudizhu_assets` 再把地图与 109 张材质打成 `build/data/doudizhu-assets.zip`，并把皮肤逐张重写到 `docs/public/skins/`（每语言房间只加载其中 84 张）。ZIP 是 Release 资产，站点不发布它。

Windows 上需要 MSVC，并且 Rust 使用原生 MSVC 目标；如果用 MinGW 交叉编译，必须显式传 `-DCMAKE_RUST_COMPILER_TARGET=x86_64-pc-windows-gnu`，否则 cargo 产出 `.lib` 而链接器在找 `.a`。

## 八、下一步

- 想知道房间里发生了什么：[规则与房间流程](gameplay.md)
- 想知道画面是怎么拼出来的：[架构与投影机制](architecture.md)
- 想调 AI：[AI 档位与决策](ai.md)
- 想确认哪些结论有实测支撑：[测试与已验证边界](testing.md)
