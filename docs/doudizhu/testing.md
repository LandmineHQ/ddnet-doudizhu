# 测试与已验证边界

这一页列出哪些结论有实测支撑、用什么命令复现，以及哪些部分**没有**被验证。区分这两类是为了让读者能判断每条陈述的可信度。

## 一、实际运行过的检查

以下都是在本仓库的 Windows 开发机上真实执行过的命令与输出特征。

### C++ 单元测试

```sh
cmake --build build --target game-server testrunner -j 8
./build/testrunner.exe --gtest_filter='*DouDizhu*' --gtest_brief=1
```

覆盖范围：规则引擎的牌型判定与比较、session 状态机的合法/非法转移、投影的 id 槽位唯一性、身份标签与提示的字段、私聊节流节奏、AI 的动作合法性与两档不变量。

输出形态为 gtest 的通过计数。具体数量会随用例增减变化，因此不在文档里写死；判断标准是 `FAILED` 为 0。

### Python 静态检查

```sh
python -m unittest tools.doudizhu.test_check_projection tools.doudizhu.test_package_assets tools.doudizhu.test_sync_official_skins
```

- `test_check_projection` 用合成投影行验证检查器本身的规则：三身份、相对座位、透明皮肤、提示长度上限、variance 与 landlord 一致性。
- `test_package_assets` 用临时目录构造 79 个最小合法 PNG，验证打包器的成员数、固定时间戳、可复现性、缺图/多图/错画布/非 PNG/截断 PNG/缺地图/重复清单等失败路径。
- `test_sync_official_skins` 用进程内的 HTTP 夹具模拟官方目录，验证 normal-only 镜像：normal 与 UHD 两种路径、community 条目被跳过且不产生 `skins/community/` 目录、community 图片从未被请求、只有 community 的目录被拒收、重跑零下载、上游图片替换、本地副本丢失后恢复、`ddz1_*` 与手写文件不被删除、目录删减、下载失败保留上一版镜像、坏 PNG 与截断 PNG 拒收、路径穿越与命名空间冲突、大小写冲突、空目录、非法类型，以及 `check_mirror` 对缺失、篡改与 community 记录泄漏的检出。没有任何测试访问外网。

这些测试验证的是检查器与打包器，不是游戏本身。它们不能替代真实对局。

### 构建产物一致性

```sh
python tools/doudizhu/check_build_outputs.py \
  --map build/data/maps/doudizhu.map \
  --archive build/data/doudizhu-assets.zip
```

校验：地图非空、ZIP 内地图与本次生成的一致、成员数为 1 张地图 + 清单声明的材质数、无路径穿越、CRC 正常。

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

校验：`index.html` 存在、`skins/` 与清单完全一致、`downloads/doudizhu-assets.zip` 可读且 CRC 正常、站点里的截图与 `docs/public/images/` 一致。加上 `--mirror-dir` 后还会按 `manifest.json` 逐张核对官方镜像的 SHA-256 与 `LICENSES.md` 是否存在；不传该参数时不检查镜像。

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
- **容器镜像**：本机没有 Docker/Podman，`Dockerfile.doudizhu` 没有被实际构建或运行过，只做了静态审查。
- **线上 Pages / Release / GHCR**：仓库尚未推送，工作流没有在 GitHub 上运行过，因此线上站点、Release 资产和镜像都未发布、未验证。
- **128 客户端满载**：没有做过满载延迟与稳定性测试。
- **AI 强度对比**：没有与 DouZero、AP-MCTS 或人类高手做过对比；自对弈基准只对比本仓库的两档。
- **跨平台一致性**：Linux 构建在 CI 中配置，但本地只在 Windows/MinGW 上完整跑过。

## 四、验收发现的真实缺陷

这个项目在开发过程中出现过若干只有靠日志才能定位的问题，记录在此以免重复：

- **对局结束不回大厅**：玩家停留在牌桌上且没有 LEAVE 按钮。根因是结算后没有重置该客户端的流程状态。
- **旁观者看不到身份**：身份标签只在 `SEATED` 视角生成，旁观视角没有生成三条标签。
- **AI 接手后身份未更新**：座位交给 AI 后投影仍显示原玩家名称，大厅缩略图同样没有刷新。
- **手牌点击范围偏小**：牌用圆形半径判定，导致牌的上方和下方点不到。改为按牌的完整高度做矩形判定。
- **流程状态缺验证房间分支**：`FlowForClient` / `RegionForClient` 没有 `VERIFYING` 分支，验证房间的客户端拿到错误区域锚点。

这些问题现在都有对应的单元测试或投影检查覆盖。

## 五、如何复跑

最小复跑集合：

```sh
# 1. 构建与单元测试
cmake --build build --target game-server testrunner doudizhu_assets -j 8
./build/testrunner.exe --gtest_filter='*DouDizhu*' --gtest_brief=1

# 2. Python 检查器与打包器
python -m unittest tools.doudizhu.test_check_projection tools.doudizhu.test_package_assets

# 3. 产物一致性
python tools/doudizhu/check_build_outputs.py \
  --map build/data/maps/doudizhu.map \
  --archive build/data/doudizhu-assets.zip

# 4. 站点
DOCS_BASE=/ npm run build --prefix docs
python tools/doudizhu/check_site_output.py --dist docs/.vitepress/dist
```

如果要跑真实对局，用 `bohrium/Play_DouDizhu.cmd` 启动一个服务端与一个客户端，或按 [快速开始](quick-start.md) 的说明用容器。

## 六、相关页面

- 被测试的对象：[规则与房间流程](gameplay.md)、[架构与投影机制](architecture.md)
- AI 的证据与限制：[AI 档位与决策](ai.md)
- 长版开发记录：[M1_ACCEPTANCE.zh-CN.md](M1_ACCEPTANCE.zh-CN.md)、[M2_ACCEPTANCE.zh-CN.md](M2_ACCEPTANCE.zh-CN.md)、[PRESENTATION_IMPROVEMENTS.zh-CN.md](PRESENTATION_IMPROVEMENTS.zh-CN.md)
