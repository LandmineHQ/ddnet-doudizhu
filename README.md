[![DDraceNetwork](https://ddnet.org/ddnet-small.png)](https://ddnet.org)

[![Dou Dizhu CI & Release](https://github.com/LandmineHQ/ddnet-doudizhu/actions/workflows/build.yml/badge.svg)](https://github.com/LandmineHQ/ddnet-doudizhu/actions/workflows/build.yml)

> [!NOTE]
> 本仓库是 DDNet 的服务端分支，只发布斗地主服务端，不发布客户端。
> 客户端请使用与本次构建协议兼容的 DDNet 0.6 客户端。
> 文档站：<https://landminehq.github.io/ddnet-doudizhu/>（部署目标；在本仓库推送并启用 Pages 之前，线上状态未经验证）。

![DDNet 斗地主服务端：未修改的客户端提交点击，服务端持有牌局并按观看者生成三份不同的桌面](docs/public/images/overview.png)

上图是示意图，不是客户端截图：牌面、按钮与座位都是服务端写进快照的投影位置，实际画面由未修改的 DDNet 0.6 客户端绘制。

## 快速开始

### 方式一：容器镜像（推荐）

镜像内置服务端、服务端地图与默认配置，宿主机不需要安装构建依赖：

```sh
docker pull ghcr.io/landminehq/ddnet-doudizhu:latest
docker run -d --name ddnet-doudizhu -p 8303:8303/udp \
  --mount source=ddnet-server-data,target=/opt/ddnet/data \
  ghcr.io/landminehq/ddnet-doudizhu:latest
```

端口是 **UDP**（`8303/udp`），不是 TCP；客户端的服务器地址写 `主机:8303`。

`/opt/ddnet/data` 是命名卷，保存配置与地图，容器重建不丢失。每次启动时入口只向卷里补缺失的文件：已有文件永不覆盖，删掉的文件会补回，镜像升级新增的地图也会进入旧卷；路径类型冲突或卷无法写入时容器报错退出，不会带残缺数据启动。入口以 root 补卷后降为 `ddnet` 运行服务端。配置改卷内的 `autoexec_server.cfg`，容器内不含牌面材质，客户端按服务端下发的地址从文档站下载。详见[快速开始](docs/doudizhu/quick-start.md)。

### 方式二：二进制包

从 [Releases](https://github.com/LandmineHQ/ddnet-doudizhu/releases) 下载对应平台的包，解压后进入包内唯一的顶层目录：

```sh
./DDNet-Server -f data/autoexec_server.cfg          # Linux x64
DDNet-Server.exe -f data/autoexec_server.cfg        # Windows 11 x64
```

`autoexec_server.cfg` 位于包内的 `data/` 目录，不在包根目录。服务端从工作目录解析相对路径，所以在包根目录执行上面的命令。

镜像与二进制包是同一份服务端代码：CI 先构建并验证二进制，再用该产物制作镜像，不在镜像内重新编译。

### 材质地址

客户端从两个基址下载牌面材质：`cl_skin_download_url` 取普通皮肤，开启 community 皮肤下载后改用 `cl_skin_community_download_url`。两个基址分别由 `sv_ddz_skin_download_url` 与 `sv_ddz_skin_community_download_url` 下发，二进制内置值均为空，默认部署值写在 `data/autoexec_server.cfg` 与容器配置里，指向本仓库的文档站：

```
sv_ddz_skin_download_url "https://landminehq.github.io/ddnet-doudizhu/skins/"
sv_ddz_skin_community_download_url "https://landminehq.github.io/ddnet-doudizhu/skins/community/"
```

两个基址互相独立，可以指向不同主机或目录；community 基址留空而普通基址有值时，服务端按 `普通基址 + community/` 推导。结尾的 `/` 必需，客户端直接把基址与文件名拼接，服务端在下发前会补齐缺失的尾斜杠。私有部署时改成自己托管的目录，只要其中放有同一批 `ddz1_*.png` 即可；完整材质包见 Release 中的 `doudizhu-assets.zip`。

逐张皮肤提交在仓库的 `docs/public/skins/` 与 `docs/public/skins/community/` 下，克隆后把静态服务器指向 `docs/public/` 就能得到与文档站相同的目录结构；整包不进站点，只作为 Release 附件发布。

`docs/public/skins/` 同时存放官方 DDNet 皮肤库的静态镜像，覆盖 `normal` 与 `community` 两类记录：前者在 `skins/<name>.png` 与 `skins/uhd/<name>.png`，后者在 `skins/community/<name>.png` 与 `skins/community/uhd/<name>.png`。镜像由 `.github/workflows/sync-ddnet-skins.yml` 每日 UTC 02:00 同步并提交。官方库的许可不统一，每条记录的 `creator` 与 `license` 标签原样保存在 `docs/public/mirrors/ddnet-skins/manifest.json` 与同目录的 `LICENSES.md`；本仓库不对任何皮肤再授权。

### 三档纯神经服务端 AI、社交表现与离线训练框架

服务端内置三档严格基于公开信息决策的纯神经 AI（`sv_ddz_bots 1` 开启，`sv_ddz_bot_level` 默认 `-1` 每手随机分配；**已全面移除旧版启发式 AI**）。三档共享随服务端分发的 INT8 量化模型 `data/doudizhu_ai.bin`（`DDZNN01` v4，约 19.16 MB，19.7M 参数，纯 C++17 零外部 ML 运行时依赖，包含 3 角色 `DDZNetV3` 出牌/信念网络与 4 个 `PhaseDecisionNetV3` 叫分/抢地主/明牌/加倍头），仅通过思维精度与精确残局求解深度区分档位：

- **基础档「AI 新手」**（`0`）：单次神经评估 + 宽温度有界采样（无残局求解）。
- **高级档「AI 高手」**（`1`）：紧温度有界神经采样 + 2 步公开信息绝对必胜链 + 明牌小残局收益感知精确求解（≤10 张）。
- **专家档「AI 老千」**（`2`）：满精度贪心神经评估（AlphaDou + DreamerV3 Symlog 效用）+ 全阶段公开信息绝对必胜链（至多 6 步，自动优先王炸/炸弹/保春天最高倍率）+ 深度收益感知 Alpha-Beta 精确残局（明牌 ≤22 张精确求解，未明牌 ≤16 张信念加权多世界精确求解）+ 最优校准阶段头护栏。模型缺失或损坏时三档统一进入最小合法安全兜底（`NO_MODEL`）。

所有纯 AI 座位还会依据公开局势的胜率/EV 波动与出牌计划干扰触发主动气泡表情、眼神表情以及免费砸鸡蛋/西红柿互动（人类托管座位不触发）。

完整的离线 V3/V4 蒸馏、PTIE-PPO 联盟 RL、逆向归纳反事实阶段头与 INT8 导出工具链收录在 [`tools/doudizhu_ai/`](tools/doudizhu_ai/README.md)（不参与默认服务端构建）。

### 斗地主服务端文档

| 主题 | 页面 |
| --- | --- |
| 规则与房间流程 | [docs/doudizhu/gameplay.md](docs/doudizhu/gameplay.md) |
| 架构与投影机制 | [docs/doudizhu/architecture.md](docs/doudizhu/architecture.md) |
| 界面、视角与输入 | [docs/doudizhu/presentation.md](docs/doudizhu/presentation.md) |
| 地图与材质打包 | [docs/doudizhu/assets.md](docs/doudizhu/assets.md) |
| AI 档位与决策逻辑 | [docs/doudizhu/ai.md](docs/doudizhu/ai.md) |
| AI 训练与蒸馏框架 | [tools/doudizhu_ai/README.md](tools/doudizhu_ai/README.md) |
| 测试与已验证边界 | [docs/doudizhu/testing.md](docs/doudizhu/testing.md) |

---

[![Code coverage](https://codecov.io/gh/ddnet/ddnet/branch/master/graph/badge.svg)](https://codecov.io/gh/ddnet/ddnet/branch/master)
[![Translation status](https://hosted.weblate.org/widget/ddnet/ddnet/svg-badge.svg)](https://hosted.weblate.org/engage/ddnet/)

Our own flavor of DDRace, a Teeworlds mod. See the [website](https://ddnet.org) for more information.

Development discussions happen on #ddnet on Quakenet ([Webchat](http://webchat.quakenet.org/?channels=ddnet&uio=d4)) or on [Discord in the developer channel](https://discord.gg/xsEd9xu).

You can get binary releases on the [DDNet website](https://ddnet.org/downloads/), find it on [Steam](https://store.steampowered.com/app/412220/DDraceNetwork/) or [install from repository](#installation-from-repository).

- [Code Browser](https://ddnet.org/codebrowser/DDNet/)
- [Source Code Documentation](https://codedoc.ddnet.org/)
- [Building Guide](docs/BUILDING.md)
- [Debugging Guide](docs/DEBUGGING.md)
- [Contributing Guide](docs/CONTRIBUTING.md)

If you want to learn about the source code, you can check the [Development](https://wiki.ddnet.org/wiki/Development) article on the wiki.

## Cloning

To clone this repository with external libraries and no history (~700 MiB):

```sh
git clone --depth 1 --recursive --shallow-submodules https://github.com/ddnet/ddnet
```

To clone this repository when you have the necessary libraries on your system already with no history (~150 MiB):

```sh
git clone --depth 1 https://github.com/ddnet/ddnet
```

To clone this repository with external libraries and full history (~1 GiB):

```sh
git clone --recursive https://github.com/ddnet/ddnet
```

To clone this repository when you have the necessary libraries on your system already with full history (~450 MiB):

```sh
git clone https://github.com/ddnet/ddnet
```

To clone this repository since we moved the libraries to https://github.com/ddnet/ddnet-libs with history (~250 MiB):

```sh
git clone --shallow-exclude=included-libs https://github.com/ddnet/ddnet
```

To clone the libraries if you have previously cloned DDNet without them, or if you require the ddnet-libs history instead of a shallow clone:

```sh
git submodule update --init --recursive
```

## Dependencies on Linux / macOS

You can install the required libraries on your system, `touch CMakeLists.txt` and CMake will use the system-wide libraries by default. You can install all required dependencies and CMake on Debian or Ubuntu like this:

```sh
sudo apt install build-essential cargo cmake git glslang-tools google-mock libavcodec-extra libavdevice-dev libavfilter-dev libavformat-dev libavutil-dev libcurl4-openssl-dev libfreetype6-dev libglew-dev libnotify-dev libogg-dev libopus-dev libopusfile-dev libpng-dev libsdl2-dev libsqlite3-dev libssl-dev libvulkan-dev libwavpack-dev libx264-dev ninja-build python3 rustc spirv-tools
```
If your distribution doesn't ship with a `rustc` that is new enough, you can use `rustup` which automatically provides `rustc` 1.85.0 and above (this command removes `rustc` and reinstalls it as part of `rustup`.):
```sh
sudo apt install rustup
```

In case the `rustc` dependency doesn't have the required version for any reason:
```sh
sudo apt install rustup-1.85
```

On older distributions like Ubuntu 18.04 don't install `google-mock`, but instead set `-DDOWNLOAD_GTEST=ON` when building to get a more recent gtest/gmock version.

On older distributions `rustc` version might be too old, to get an up-to-date Rust compiler you can use [rustup](https://rustup.rs/) with stable channel instead or try the `rustc-mozilla` package.

Or on CentOS, RedHat and AlmaLinux like this:

```sh
sudo yum install cargo cmake ffmpeg-devel freetype-devel gcc gcc-c++ git glew-devel glslang gmock-devel gtest-devel libcurl-devel libnotify-devel libogg-devel libpng-devel libx264-devel ninja-build openssl-devel opus-devel opusfile-devel python3 rust SDL2-devel spirv-tools sqlite-devel vulkan-devel wavpack-devel
```

Or on Fedora like this:

```sh
sudo dnf install cargo cmake ffmpeg-devel freetype-devel gcc gcc-c++ git glew-devel glslang gmock-devel gtest-devel libcurl-devel libnotify-devel libogg-devel libpng-devel make ninja-build openssl-devel opus-devel opusfile-devel python SDL2-devel spirv-tools sqlite-devel vulkan-devel wavpack-devel x264-devel
```

Or on Arch Linux like this:

```sh
sudo pacman -S --needed base-devel cmake curl ffmpeg freetype2 git glew glslang gmock libnotify libpng ninja opusfile python rust sdl2 spirv-tools sqlite vulkan-headers vulkan-icd-loader wavpack x264
```

Or on Gentoo like this:

```sh
emerge --ask dev-build/ninja dev-db/sqlite dev-lang/rust-bin dev-libs/glib dev-libs/openssl dev-util/glslang dev-util/spirv-headers dev-util/spirv-tools media-libs/freetype media-libs/glew media-libs/libglvnd media-libs/libogg media-libs/libpng media-libs/libsdl2 media-libs/libsdl2[vulkan] media-libs/opus media-libs/opusfile media-libs/pnglite media-libs/vulkan-loader[layers] media-sound/wavpack media-video/ffmpeg net-misc/curl x11-libs/gdk-pixbuf x11-libs/libnotify
```

Or on Void Linux like this:

```sh
sudo xbps-install -S base-devel cargo cmake ffmpeg6-devel freetype-devel git glew-devel glslang gtest-devel libcurl-devel libnotify-devel libogg-devel libpng-devel ninja openssl-devel opus-devel opusfile-devel sqlite-devel SPIRV-Tools-devel vulkan-loader wavpack-devel x264-devel SDL2-devel
```

On macOS you can use [homebrew](https://brew.sh/) to install build dependencies like this:

```sh
brew install cmake ffmpeg freetype glew glslang googletest libpng molten-vk ninja opusfile rust SDL2 spirv-tools vulkan-headers wavpack x264
```

If you don't want to use the system libraries, you can pass the `-DPREFER_BUNDLED_LIBS=ON` parameter to cmake.

DDNet requires additional libraries, some of which are bundled for the most common platforms (Windows, Mac, Linux, all x86 and x86\_64) for convenience and the official builds. The bundled libraries for official builds are now in the ddnet-libs submodule. Note that when you build and develop locally, you should ideally use your system's package manager to install the dependencies, instead of relying on ddnet-libs submodule, which does not contain all dependencies anyway (e.g. openssl, vulkan). See the previous section for how to get the dependencies. Alternatively see our [Building Guide](docs/BUILDING.md) for how to disable some features and their dependencies (for example, `-DVULKAN=OFF` won't require Vulkan).

## Building on Linux and macOS

To compile DDNet yourself, execute the following commands in the source root:

```sh
cmake -Bbuild -GNinja
cmake --build build
```

## Building on Windows with the Visual Studio IDE

Download and install some version of [Microsoft Visual Studio](https://www.visualstudio.com/) (At the time of writing, MSVS Community 2022) with **C++ support**.

You'll have to install both [Python 3](https://www.python.org/downloads/) and [Rust](https://rustup.rs/) as well.

Make sure the MSVC build tools, C++ CMake-Tools and the latest Windows SDK version appropriate to your windows version are selected in the installer.

Now open up your Project folder, Visual Studio should automatically detect and configure your project using CMake.

On your tools hotbar next to the triangular "Run" Button, you can now select what you want to start (e.g game-client or game-server) and build it.

## Building on Windows with standalone MSVC build tools

First off you will need to install the following dependencies:

- [MSVC Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/),
- [Python 3](https://www.python.org/downloads/windows/),
- [Rust](https://www.rust-lang.org/tools/install).

To compile with the Vulkan graphics backend (disabled by default), you also need to install the [Vulkan SDK](https://vulkan.lunarg.com/sdk/home).

To compile and build DDNet on Windows, use your IDE of choice either with a CMake integration (e.g Visual Studio Code), or by ~~**deprecated**~~ using the CMake GUI.

Configure CMake to use the MSVC Build Tools appropriate to your System by your IDE's instructions.

If you're using Visual Studio Code, you can use the [CMake Tools](https://marketplace.visualstudio.com/items?itemName=ms-vscode.cmake-tools) extension to configure and build the project.

You can then open the project folder in Visual Studio Code and press `Ctrl+Shift+P` to open the command palette, then search for `CMake: Configure`.

This will open up a prompt for you to select a kit, select your `Visual Studio` version and save it. You can now use the GUI (bottom left) to compile and build your project.


<a href="https://repology.org/metapackage/ddnet/versions">
	<img src="https://repology.org/badge/vertical-allrepos/ddnet.svg?header=" alt="Packaging status" align="right">
</a>

## Installation from Repository

Debian/Ubuntu

```sh
sudo apt-get install ddnet
```

MacOS

```sh
brew install --cask ddnet
```

Fedora

```sh
sudo dnf install ddnet
```

Arch Linux

```sh
yay -S ddnet
```

FreeBSD

```sh
sudo pkg install DDNet
```

Windows (Scoop)
```cmd
scoop bucket add games
scoop install games/ddnet
```

## Benchmarking

Detailed instructions can be found in [`docs/BENCHMARKING.md`](docs/BENCHMARKING.md).

## Working with the official DDNet Database

Detailed instructions can be found in [`docs/DATABASE.md`](docs/DATABASE.md).

## Debugging

Detailed instructions can be found in [`docs/DEBUGGING.md`](docs/DEBUGGING.md).

## Better Git Blame

First, use a better tool than `git blame` itself, e.g. [`tig`](https://jonas.github.io/tig/). There's probably a good UI for Windows, too. Alternatively, use the GitHub UI, click "Blame" in any file view.

For `tig`, use `tig blame path/to/file.cpp` to open the blame view, you can navigate with arrow keys or kj, press comma to go to the previous revision of the current line, q to quit.

Only then you could also set up git to ignore specific formatting revisions:

```sh
git config blame.ignoreRevsFile formatting-revs.txt
```

## (Neo)Vim Syntax Highlighting for config files

Copy the file detection and syntax files to your vim config folder:

```sh
# vim
cp -R other/vim/* ~/.vim/

# neovim
cp -R other/vim/* ~/.config/nvim/
```

## Precompiled Headers

By default precompiled headers are used for common system includes, see `src/pch.h`. In CI the Ubuntu 22.04 build disables precompiled headers to ensure we don't break compilation by forgetting includes. You might want to disable precompiled headers locally instead, at the cost of slower compile times, by setting `-DPRECOMPILE_HEADERS=OFF` in `cmake`.
