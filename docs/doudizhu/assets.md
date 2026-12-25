# 地图与材质打包

斗地主需要一副能看清的牌面，而原版 DDNet 的皮肤系统只接受玩家皮肤。这一页说明牌面材质怎么来、地图为什么必须由代码生成，以及构建时如何把两者打成可复现的发布物。

## 一、为什么地图必须生成

牌桌要求所有 tile 填满，角色不能在上面行走。手工维护这样一张地图有三个问题：

- 四个房间的锚点坐标必须与代码里的常量严格一致，手改一次就可能错位。
- 地图是二进制格式，冲突无法 review，diff 也读不出来。
- 每次调整房间大小时都要重新导出，容易漏提交。

因此地图只由 `tools/doudizhu/make_map.py` 生成，不手工编辑。CMake 里 `doudizhu_map` 是 custom target 而不是 `add_custom_command(OUTPUT ...)`：前者每次构建都会运行，后者在输出已存在时会被跳过。

```
game-server   → 依赖 doudizhu_map
testrunner    → 依赖 doudizhu_map
doudizhu_assets → 依赖 doudizhu_map
```

生成器自己会做地图校验（`check_map`），把四个锚点处的 tile 读出来比对，并打印 SHA-256。校验失败会让构建失败，而不是产出一张错位的地图。

结构性属性固定为 480×100 tiles、1139 quads、4 个房间。本机与 CI 的 Linux 构建生成 26024 字节、SHA-256 `ebd267bc983c72025a116562d79a6939817f7f7f73feed8333c75513b387c424`；CI 的 Windows 构建使用另一套 zlib 实现，生成 25615 字节、SHA-256 `288a9a7385dbeed7d70c222ddf5f2d2ebc6317475d313f35f5195347a100c6e6`。两端解压后的 tile 与 quad 内容一致，字节数和哈希只用于核对同一构建的产物（`check_build_outputs.py` 比对归档内的地图与本次生成的地图），不作为跨平台固定常量。

## 二、牌面材质

109 张 512×256 的 PNG：

| 类别 | 数量 | 说明 |
| --- | --- | --- |
| 点数 × 花色 | 52 | `ddz1_<rank><suit>`，rank 为 `3..10,j,q,k,a,2`，suit 为 `s,h,c,d` |
| 大小王 | 2 | `ddz1_jb`、`ddz1_jr` |
| 牌背 | 1 | `ddz1_back` |
| 透明皮肤 | 1 | `ddz1_transparent`，用于承载文字提示 |
| 空按钮底 | 1 | `ddz1_button` |
| 共享道具皮肤 | 2 | `ddz1_item_egg`、`ddz1_item_tomato` |
| 按钮图标 | 25 | 英文 25 个 `ddz1_button_<label>` 与其中文 25 个 `ddz1_button_zh_<label>`（每语言加载其中 25 个），label 来自服务端清单 |

这些文件是唯一的规范来源，放在 `data/skins/`。清单本身由 `src/game/server/doudizhu/resources.cpp` 的 `s_apButtonLabels` 决定，脚本从 C++ 源码重新推导期望列表，而不是复制一份常量。

`tools/doudizhu/check_skins.py` 做这件事：读出按钮标签，拼出完整的 109 个名字，与目录里的文件比对。多一张或少一张都报错，不静默过滤。

## 三、确定性打包

`tools/doudizhu/package_assets.py` 把地图与 109 张材质打成一个 ZIP：

- 成员按名字排序，顺序固定。
- 时间戳固定为 `1980-01-01 00:00:00`。
- 权限位固定为 `0o100644`，`create_system = 3`。
- 先写临时文件再 `os.replace`，失败不会留下半个包。

因此同一批输入两次打包得到完全相同的 SHA-256。当前产物约 1.56 MB、110 个成员（1 张地图 + 109 张材质），SHA-256 `dcd78867db0f45b98237f81acd2063c0ebacf648f5927c33476e4e55bf5d02cc`；其中地图为 26037 字节、SHA-256 `ebf34d30583909e71cf84df73f14450164feeee2eaf5465135cf8eefb84602a5`。包大小随地图 quads 变化，改座垫等几何后这两个数值会变，不能当成固定常量。

打包前会逐个校验：

- PNG 签名正确，第一个 chunk 必须是 IHDR 且长度为 13。
- 画布必须是 512×256。
- 清单里的每个文件都存在，目录里没有清单之外的文件。

任何一项不满足都直接失败，不会产出"能用但缺牌"的包。

## 四、皮肤同时发布为静态站点

`package_assets.py --pages-public-dir docs/public` 只把同一批皮肤逐张写入文档站的静态目录，ZIP 不进站点：

```
docs/public/skins/ddz1_*.png              109 张，供客户端逐张下载
docs/public/skins/community/ddz1_*.png    同一批 109 张，供 community 基址下载
```

自定义牌面同时写入根目录与 `skins/community/`。原因是客户端变量 `cl_download_community_skins 1` 时只按 `cl_skin_community_download_url` 拼路径，不回退到 `cl_skin_download_url`：玩家若在游戏内选中 `ddz1_*`，客户端就走 community 基址。只发布一份会让这些玩家看到默认 tee。

两个目录各自清理：删掉不在清单里的 `ddz1_*.png`，不碰目录中的其他文件。这一步是幂等的，可以反复运行。

站点只承担逐张下载：客户端从不请求整包，`cl_skin_download_url` 与 `cl_skin_community_download_url` 都是拼接基址与文件名。因此整包不作静态文件发布，只作为 Release 附件（[发布页](https://github.com/LandmineHQ/ddnet-doudizhu/releases)）。`--pages-public-dir` 还负一项清理：若站点目录里还留着早期的 `downloads/doudizhu-assets.zip`，把它删掉；只删这一个文件，同目录的其它文件不动。

`docs/public/skins/` 下的副本随仓库提交，不由 Pages 构建阶段生成。Pages 因此只需要 `npm ci` 与站点构建就能提供文档和材质；克隆仓库后不必先跑 C++ 构建，用任意静态服务器指向 `docs/public/` 即可得到与线上相同的目录结构。CI 的 `docs` 任务不依赖两个平台构建，三者同时起跑，并仍会调用 `package_assets.py` 重写一遍皮肤（打包是确定性的，重复生成不改变文件内容）；整包由构建作业生成并作为 Release 附件发布。

## 五、官方皮肤镜像

客户端被指向本服务器后，`cl_skin_download_url` 只有一个基址，不会先试这里、失败再回退到 DDNet 官方数据库。玩家的皮肤若只存在于官方库，缺文件时客户端只会画默认 tee。`docs/public/skins/` 因此同时存放官方库的静态镜像，目录结构沿用官方路径，不需要任何重定向：

```
docs/public/skins/<name>.png                   官方 normal 皮肤（也包含跨类发布的 community 皮肤）
docs/public/skins/uhd/<name>.png               同一张皮肤的 UHD 版本
docs/public/skins/community/<name>.png         官方 community 皮肤（也包含跨类发布的 normal 皮肤）
docs/public/skins/community/uhd/<name>.png     同一张皮肤的 UHD 版本
docs/public/skins/ddz1_*.png                   自定义牌面（109 张，见上一节）
docs/public/skins/community/ddz1_*.png         同一批自定义牌面（109 张）
```

客户端在 `cl_download_community_skins 0` 时只请求 `cl_skin_download_url`（`skins/`），在开启 `cl_download_community_skins 1` 时只请求 `cl_skin_community_download_url`（`skins/community/`），两者是二选一，不会在缺文件时回退到另一个基址。因此官方库的每一张皮肤（`normal` 与 `community`，含 UHD 版本，语言选择房间使用的 `china` 与 `united_states` 也在内）都会同时发布到 `skins/` 与 `skins/community/` 两处；若官方目录中同一名称（忽略大小写）同时存在于两个分类，两个分类各自保留自己的上游文件，不互相覆盖，避免在大小写不敏感的检出环境中冲突。

镜像由 `tools/doudizhu/sync_official_skins.py` 生成，数据源是官方站自己的目录 `<https://skins.ddnet.org/skin/skins.json>`。2026-12-25 快照：目录共 2239 条记录，其中 1005 条 `normal`、1234 条 `community`；上游图片 3144 个（normal 1005 + UHD 297、community 1234 + UHD 608），加上 3144 个跨类副本后站点共发布 6288 个官方镜像 PNG（`skins/` 与 `skins/community/` 各 3144 个）。自定义牌面另在两处各占 109 个名字。

同步是事务性的：所有新文件先下载并逐张校验（PNG 签名、chunk 链到 IEND、大小上限 20 MiB），全部通过后才落盘。中途任何失败都返回非零并保留上一版镜像，不会发布一个缺牌的目录。重跑时对已有文件发 `If-None-Match` 条件请求，官方返回 304 就不重复下载；上游图片被替换时返回 200 与新字节，脚本据此更新。

`.github/workflows/sync-ddnet-skins.yml` 每日 UTC 02:00 运行一次，也可手动 `workflow_dispatch`。只有检测到变化才提交 `chore: sync DDNet skin mirror`，且只 `git add` `docs/public/skins/` 与 `docs/public/mirrors/ddnet-skins/`。提交后还有一步断言镜像覆盖了目录中全部 `normal` 与 `community` 记录。这次提交会触发普通构建与 Pages 部署，工作流本身不部署。

workflow 的提交范围有一个例外要注意：`git add docs/public/skins/` 会把 `skins/community/ddz1_*.png` 一并暂存，但这些文件由 `package_assets.py` 从 `data/skins/` 重新生成，内容相同，提交不会产生额外变化。

### 授权

目录中每条被镜像记录的 `creator` 与 `license` 标签被原样写入 `docs/public/mirrors/ddnet-skins/manifest.json` 与该目录下的 `LICENSES.md`。官方库的许可并非统一：实测包含 CC BY、CC BY-SA、CC BY-NC-SA、CC BY-NC-ND、CC0、zlib 与 `unknown`。镜像不改写这些标签，不把 `unknown` 解释为可自由使用，也不代表本仓库对任何皮肤再授权。`source-skins.json` 保留完整的原始目录，便于逐条追溯。

## 六、客户端如何取材质

服务端的 `sv_ddz_skin_download_url` 与 `sv_ddz_skin_community_download_url` 通过私聊下发给客户端：一条操作说明，之后每个有值的基址各一条独立消息：

```
cl_skin_download_url https://landminehq.github.io/ddnet-doudizhu/skins/
cl_skin_community_download_url https://landminehq.github.io/ddnet-doudizhu/skins/community/
```

消息分开下发，客户端把每条命令当作单独一行输入。基址与文件名直接拼接，因此两条命令结尾的 `/` 都必须保留，服务端在下发前会补齐缺失的尾斜杠。两个基址互相独立；community 基址留空而普通基址有值时，服务端按 `普通基址 + community/` 推导。对应的原始文件地址形如：

```
https://landminehq.github.io/ddnet-doudizhu/skins/ddz1_back.png
https://landminehq.github.io/ddnet-doudizhu/skins/community/ddz1_back.png
```

这两个地址是部署目标。在本仓库推送并启用 GitHub Pages 之前，它们是未验证的；仓库内的构建只保证生成的静态文件结构正确。整包不在站点上，取自 [Releases](https://github.com/LandmineHQ/ddnet-doudizhu/releases)。

GitHub Pages 的静态文件不需要额外 token，克隆仓库后本地也能用任意静态服务器复现同样的目录结构。

## 七、为什么地址放在配置里

材质地址属于部署决策，不属于代码。写进二进制会导致：

- 换一个托管地址就要重新编译。
- 分叉仓库必须改源码才能用自己的地址。
- 无法同时支持公有部署与私有部署。

所以 C++ 里两个内置值都是空字符串，默认值写在 `data/autoexec_server.cfg` 与容器配置中。服务端读取 `Config()->m_SvDdzSkinDownloadUrl` 与 `Config()->m_SvDdzSkinCommunityDownloadUrl`，经 `doudizhu::ResolveSkinDownloadUrls` 归一化后下发；两者都为空时只告诉客户端"服务器未配置地址"，不会退回某个硬编码域名。

## 八、构建命令

```sh
# 生成地图
python tools/doudizhu/make_map.py --out build/data/maps/doudizhu.map

# 打包并重写文档站的皮肤静态副本
python tools/doudizhu/package_assets.py \
  --map build/data/maps/doudizhu.map \
  --skins-dir data/skins \
  --output build/data/doudizhu-assets.zip \
  --pages-public-dir docs/public

# 校验地图与整包彼此一致
python tools/doudizhu/check_build_outputs.py \
  --map build/data/maps/doudizhu.map \
  --archive build/data/doudizhu-assets.zip

# 刷新官方皮肤镜像（需要网络，约 3000 张图片、normal 与 community 两个分类）
python tools/doudizhu/sync_official_skins.py

# 离线把现有镜像逐条补齐到另一皮肤目录（不联网）
python tools/doudizhu/sync_official_skins.py --sync-local-copies

# 只校验现有镜像与清单是否一致，不联网
python tools/doudizhu/sync_official_skins.py --check-only
```

`check_build_outputs.py` 会确认包里的地图就是本次构建生成的那一份，而不是源码树里碰巧存在的副本。安装规则与 portable 包都显式用生成的地图覆盖 `data/maps/doudizhu.map`，理由相同。

## 九、相关页面

- 材质在什么位置被画出：[界面、视角与输入](presentation.md)
- 构建与发布的完整流程：[快速开始](quick-start.md)
