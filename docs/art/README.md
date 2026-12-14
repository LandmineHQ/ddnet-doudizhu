# 文档插图

`docs/public/images/` 里有五张用于说明实现的图，源码是 `docs/art/*.svg`，两者都由 `svg/render_docs_art.py` 生成。它们是示意图，不是客户端截图：每个方框、箭头和牌面都是由脚本画出来的，牌面只表示服务端写进快照的对象，不表示客户端的实际像素。

## 五张图用在哪里

| 文件 | 内容 | 出现在 |
| --- | --- | --- |
| `overview.png` | 客户端提交点击，服务端持有牌局，右半部分是三份按视角生成的桌面 | `README.md` 开头、`docs/index.md` 首图 |
| `room-flow.png` | 四个房间的顺序，以及从叫分到结算的单向阶段链与回到大厅的回环 | `docs/doudizhu/gameplay.md`「从连接到上桌」 |
| `projection.png` | 一份 `CTableSession` 如何按观看者生成三份 `CProjection` | `docs/doudizhu/architecture.md`「逐客户端投影」 |
| `bot-decision.png` | 两档 AI 共用的入口、各自的出牌决策与回退路径 | `docs/doudizhu/ai.md`「两档的共同部分」 |
| `deployment.png` | 镜像内只读模板、命名卷、客户端材质的归属，以及入口补文件的四条规则 | `docs/doudizhu/quick-start.md` 命名卷一段 |

页面里用 `<figure class="ddz-figure">` 包住图与说明。图片用原始 HTML 的 `<img>`（VitePress 会给它的 `src` 加上部署前缀 `base`），图下一行用 Markdown 链接指向同一张 PNG，作为「查看原尺寸」入口：**`<a href>` 写在原始 HTML 里不会被加 `base`**，这一点已用构建产物实测，所以链接必须用 Markdown 语法。

用 HTML 包一层是为了挂 `docs/.vitepress/theme/custom.css` 里的样式。图是 1440×760，正文栏只有 688px，直接缩放会把 15px 的标注压到 7px 左右；样式让宽屏上的图占到侧栏与目录栏之间实测的 880px（此时标注显示约 9.2px），更窄的视口保持 1000px 宽并在容器内横向滚动，而不是继续缩小。

`README.md` 用 Markdown 图即可：GitHub 会按容器宽度缩放，点开就是原图。

## 改图和重新导出

标注、坐标和配色都在 `svg/render_docs_art.py` 里。改完重跑：

```sh
python svg/render_docs_art.py --browser /path/to/chrome
```

脚本会同时重写 `docs/art/*.svg` 与 `docs/public/images/*.png`，两者要一起提交。PNG 由无头 Chromium 在固定 1440×760 视口下截图得到，所以换浏览器版本可能带来抗锯齿差异，但布局不变。

推送后不需要手动跑：`svg/` 的任何改动会触发 `render-docs-art.yml`，它先用 `--check-svg` 重建 SVG 并与仓库比对，只有生成器输出真的变了才安装 Chromium、重写两份产物并提交到默认分支，随后派发 `ci.yml`（`deploy=true`）构建并发布站点；只改本目录的 README 或 OFL 不会下载浏览器。手动 `workflow_dispatch` 跳过前置比对，总是重渲染，用于修复被手工改坏的 PNG。本地命令只用于预览或排查渲染差异。

只校验、不写文件：

```sh
python svg/render_docs_art.py --check-committed          # 标准库，无浏览器
python svg/render_docs_art.py --check --browser /path/to/chrome  # 重渲染比对
```

`--check` 重新渲染一次并与已提交的 PNG 逐像素比较，允许 1.2% 的像素存在轻微差异。缺文件、尺寸不符、方框移动或标注改变都会让它失败。普通文档构建与 CI 只跑 `--check-committed`：它确认 SVG 结构合法、PNG 能在 1440×760 解码，不需要浏览器。

## 三层校验各管什么

- **放置**：生成时每个标注都会用字形轮廓量出实际墨水范围。标注跑出页面边距，或者两个标注的墨水范围相交超过 1 px，`build_svgs()` 直接报错，不会写出文件。这一步不需要浏览器，也不用人眼看。
- **结构**：`--check-committed` 在每次文档构建里检查提交的 SVG 与 PNG：画布尺寸、`viewBox`、`title`/`desc`、无 `<text>`/脚本/外部引用，PNG 能解码且尺寸正确。
- **渲染漂移**：`--check` 的像素比对，只在 `svg/` 工作流与本地显式运行时做。它检测的是「同一份源码在新机器上画出来和提交的 PNG 不一样」，比如浏览器升级改变了抗锯齿。

它检测不了「这版式不好看」或「这两块内容放一起读起来别扭」——那是编辑判断。

## 字体

图里的中文在 SVG 里是路径，不是 `<text>`，所以没有装中文字体的机器也能正确显示，导出的 PNG 也不会随系统字体漂移。轮廓来自 Noto Sans CJK SC 的子集，见 `svg/NotoSansSC-Subset.otf` 与同目录的 `svg/README.md`：那里有子集文件、OFL 1.1 许可证原文，以及重建子集的命令。新增标注里出现子集没有的字时，生成器会报 `the font subset has no glyph for [...]`，按该 README 重建即可。
