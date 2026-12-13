# 图示字体

`NotoSansSC-Subset.otf` 是 `tools/doudizhu/render_docs_art.py` 把标注转成 SVG 路径所用的字体子集。

## 来源

- 上游：Noto Sans CJK SC（Noto Sans CJK 简体中文），版本 2.004，`© 2014-2021 Adobe`。
- 上游文件：`Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf`，来自 <https://github.com/notofonts/noto-cjk>。
- 许可证：SIL Open Font License 1.1，见同目录的 `OFL.txt`；字体 `name` 表的 ID 13 保留上游声明。

## 为什么提交一个子集

图里的中文如果留给渲染器去排版，同一个 SVG 在装了中文字体与没装中文字体的机器上会显示成不同宽度，甚至变成方框，导出的 PNG 也会随系统和浏览器版本漂移。因此生成器用 `fontTools.subset` 只保留脚本中出现过的字符，再把每个字转成路径写进 SVG。SVG 因此不依赖任何运行时字体，也不引用外部文件。

子集只包含 `render_docs_art.py` 里的字符与基本 ASCII。修改标注后若新增了字，生成器会明确报错说出缺哪个字符，此时重新生成子集：

```sh
# 上游原始字体放在当前目录，不提交。
python - <<'PY'
import pathlib
from fontTools import subset

src = pathlib.Path("NotoSansCJKsc-Regular.otf")
out = pathlib.Path("tools/doudizhu/diagram_font/NotoSansSC-Subset.otf")
script = pathlib.Path("tools/doudizhu/render_docs_art.py").read_text(encoding="utf-8")

chars = "".join(sorted({c for c in script if ord(c) > 127}))
chars += "".join(chr(c) for c in range(0x20, 0x7F))
chars += "\u2660\u2665\u2666\u2663\u2264\u2265\u2192\u2190\u00d7\u00b7\u2014"

subset.main([
    str(src),
    f"--text={chars}",
    f"--output-file={out}",
    "--layout-features=*",
    "--glyph-names",
    "--no-hinting",
    "--desubroutinize",
    "--name-IDs=*",
    "--drop-tables+=DSIG",
])
PY
```

字符集合取三部分：脚本里出现的全部非 ASCII 字符（中文标注）、全部可打印 ASCII（牌面点数、`level 0`、`playout` 这类词）、以及花色与箭头符号（`♠♥♦♣≤≥→←×·—`）。脚本里只用转义写花色，扫源码时可能漏掉，所以显式补上。

子集文件是上游字体的衍生作品，继续适用 OFL；它不再随本仓库的代码许可证授权。
