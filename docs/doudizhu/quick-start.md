# 快速开始

本仓库是 DDNet 的服务端分支，只发布斗地主服务端，不会编译或发布客户端。服务端跑起来以后，用与本次构建协议兼容的 DDNet 0.6 客户端连接即可。

当前版本：模组 `v0.0.1-beta4`，基于 DDNet `20.3`。版本号定义在 `src/game/server/doudizhu/version.h`，同时出现在启动日志、进服 MOTD 与聊天提示、`/info` 以及 Release 说明里；`src/engine/shared/config_variables.h` 里的 MOTD/welcome 默认值含同一版本字面量（该文件不能引用版本头，只能手写），发版时要一起改。进服提示会显示「模组版本 / DDNet 版本」，并给出牌面皮肤地址、材质与地图包地址、文档地址。

CI 与发布分开：`ci.yml` 在 `main` 上编译、测试、打包并构建与烟测容器镜像，上传 Windows/Linux 服务端包、材质包与镜像归档；`publish-binaries.yml` 与 `publish-docker-image.yml` 在推送 `v*` tag 时查找该 commit 已成功的 CI run，下载同一批产物并发布 Release 与 GHCR 镜像，发布阶段不重新编译。两者都支持手动 `workflow_dispatch`（指定 `version`、可选的 `ci_run_id`），用于补发。

客户端库（Android、Emscripten、iOS）的构建工作流已移除；CI 只构建 `game-server`、`testrunner` 与材质包，产物为 Windows/Linux 服务端包和 `doudizhu-assets.zip`。

## 一、使用容器镜像

镜像里已经有服务端、服务端地图与配置，宿主机不需要任何构建依赖。牌面纹理不在镜像内，客户端按服务端下发的地址从文档站下载。

推荐用 Docker Compose 部署：把下面的内容保存为 `compose.yaml`，之后用 `docker compose` 管理启动、日志与停止。

```yaml
services:
  ddnet-doudizhu:
    image: ghcr.io/landminehq/ddnet-doudizhu:latest
    container_name: ddnet-doudizhu
    restart: unless-stopped
    ports:
      - "8303:8303/udp"
```

```sh
docker compose up -d      # 拉取镜像并在后台启动
docker compose logs -f    # 跟踪服务端日志，第一次启动时用它确认版本与地图加载
docker compose down       # 停止并删除容器
```

正式部署时把 `image` 固定到具体版本（例如 `v0.0.1-beta4`）而不是 `latest`：`latest` 指向最近一次发布，`docker compose pull` 之后会换成新版本。

不用 Compose 时，等价的单条命令是：

```sh
docker run -d --name ddnet-doudizhu --restart unless-stopped -p 8303:8303/udp ghcr.io/landminehq/ddnet-doudizhu:latest
```

这里的 `--restart` 与 `--rm` 不能同时使用，因此用 `-d` 让容器常驻；停止后执行 `docker rm -f ddnet-doudizhu` 清理。

端口是 **UDP**，`8303/udp` 不是 TCP。客户端的服务器地址写 `主机:8303`。

模板没有挂载卷，因为牌局本身不落盘：牌局状态全在内存里，容器内的 `logfile` 为空表示日志直接写标准输出，由 `docker compose logs` 读取，重启容器不会保留上一局的记录。容器里唯一会写文件的是 DDNet 通用服务端的 SQLite 排名库（`sv_sqlite_file` 默认 `ddnet-server.sqlite`），按 `$HOME` 落在 `/home/ddnet/.local/share/DDNet/`；斗地主不使用这个库，删掉容器不影响牌局。要保留它，就在同一个 service 下补 `volumes`，并在文件顶层的 `volumes` 里声明具名卷：

```yaml
services:
  ddnet-doudizhu:
    volumes:
      - ddnet-data:/home/ddnet/.local/share/DDNet

volumes:
  ddnet-data:
```

镜像内的 `data/` 是精简后的服务端只读数据：`maps/`、`maps7/`、几个服务端配置文件，以及一个空的 `mapres/` 目录。它不含牌面 PNG、字体、音频等客户端资源。不要把空的宿主目录挂载到 `data/`，否则服务端会在缺少地图的情况下启动。

镜像不在内部编译代码：CI 先构建并验证 Linux 二进制包，再用该产物制作镜像，因此镜像与 Release 中的 `doudizhu-linux-x64.tar.xz` 是同一份代码。

## 二、使用二进制包

从 Releases 下载对应平台的包，解压后进入包内唯一的顶层目录：

```sh
./DDNet-Server -f data/autoexec_server.cfg          # Linux x64
DDNet-Server.exe -f data/autoexec_server.cfg        # Windows 11 x64
```

`autoexec_server.cfg` 位于包内的 `data/` 目录，不在包根目录；服务端按工作目录解析相对路径，所以在包根目录执行上面的命令。

`autoexec_server.cfg` 会加载服务端的默认配置，其中已经包含斗地主房间和纹理地址的默认值。地图在包内的 `data/maps/` 与 `data/maps7/` 下，服务端按工作目录解析这些相对路径。

服务端包只携带服务端运行所需的数据：`data/maps/`、`data/maps7/`、`data/autoexec_server.cfg`、`data/wordlist.txt`、`data/censorlist.txt`、`data/announcement.txt`，以及一个空的 `data/mapres/` 目录。空目录不是遗漏：DDNet 的存储层靠 `data/mapres` 是否存在来判断工作目录里的 `data/` 是不是数据目录，服务端并不读取其中的图片，所以包里只保留这个标记。79 张牌面纹理属于客户端资源，继续通过 Release 中的 `doudizhu-assets.zip` 与文档站分发，不进入 Windows/Linux 服务端包，也不进入容器镜像。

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
- `sv_map doudizhu` 选择专用空地图。地图由 `tools/doudizhu/make_map.py` 生成，四个房间都在其中。
- `sv_ddz_resource_room 1` 让客户端先进入材质加载房间，而不是直接进大厅。
- `sv_ddz_bots 1` 用服务端 AI 填满空座位，这样一个客户端也能打完一手牌。

## 四、材质地址

客户端用 `cl_skin_download_url` 下载牌面材质，这个地址由服务端配置 `sv_ddz_skin_download_url` 下发。二进制内置值为空，默认部署值写在 `data/autoexec_server.cfg` 和容器配置里：

```
sv_ddz_skin_download_url "https://landminehq.github.io/ddnet-doudizhu/skins/"
```

结尾的 `/` 是必需的。客户端直接把这个基址与文件名拼接成 `基址 + 文件名`，少了斜杠就会拼出错误地址。私有部署时把它改成自己托管的目录，只要其中放有同一批 `ddz1_*.png` 即可，完整材质包见 Release 中的 `doudizhu-assets.zip`。

地址只存在于配置，不存在于二进制。C++ 代码里没有任何部署域名，改配置即可换材质源。

同一个基址还托管官方 DDNet 皮肤库中 `normal` 记录的静态镜像：`skins/<name>.png` 与 `skins/uhd/<name>.png`。`community` 皮肤走另一个客户端变量、默认关闭，本服务器也不下发，因此不在镜像范围内。这不需要客户端改动，也不需要任何重定向：玩家穿着官方库里的 normal 皮肤时，客户端请求的就是这些路径。镜像由 `.github/workflows/sync-ddnet-skins.yml` 每日 UTC 02:00 同步，也可以用 `python tools/doudizhu/sync_official_skins.py` 手动刷新。

## 五、客户端侧的加载流程

客户端进入服务器后会经历四步，每一步都由点击推进，没有自动传送：

1. **材质房间**：79 张牌面材质逐条出现，点 LOAD 开始加载。
2. **验证房间**：屏幕上方用透明 tee 的名称显示一个四张牌组成的验证码，点出同样的四张牌后确认。
3. **大厅**：三个座位可选，点 JOIN 上桌，点 Ready 准备。
4. **牌局**：叫分、抢地主、明牌、出牌，结束后回到大厅。

如果验证码一直没通过，服务端每 10 秒会私聊一次材质下载指引，直到进入大厅为止。

## 六、本地构建

```sh
cmake -S . -B build -G Ninja -DCLIENT=OFF -DTOOLS=OFF -DSERVER=ON -DDOWNLOAD_GTEST=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target game-server testrunner doudizhu_assets
```

`game-server` 依赖 `doudizhu_map`，所以每次构建都会重新生成 `build/data/maps/doudizhu.map`；`doudizhu_assets` 再把地图与 79 张材质打成 `build/data/doudizhu-assets.zip`，并同步到 `docs/public/`。

Windows 上需要 MSVC，并且 Rust 使用原生 MSVC 目标；如果用 MinGW 交叉编译，必须显式传 `-DCMAKE_RUST_COMPILER_TARGET=x86_64-pc-windows-gnu`，否则 cargo 产出 `.lib` 而链接器在找 `.a`。

## 七、下一步

- 想知道房间里发生了什么：[规则与房间流程](gameplay.md)
- 想知道画面是怎么拼出来的：[架构与投影机制](architecture.md)
- 想调 AI：[AI 档位与决策](ai.md)
- 想确认哪些结论有实测支撑：[测试与已验证边界](testing.md)
