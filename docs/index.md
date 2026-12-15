---
layout: home

hero:
  name: DDNet 斗地主服务端
  text: 在 DDNet 里打一副斗地主
  tagline: 服务端权威的牌局、逐客户端投影的桌面、三档服务端 AI（含纯 C++17 量化神经专家），以及可复现的材质与地图打包
  actions:
    - theme: brand
      text: 快速开始
      link: /doudizhu/quick-start
    - theme: alt
      text: 架构与投影
      link: /doudizhu/architecture
    - theme: alt
      text: AI 档位
      link: /doudizhu/ai

features:
  - title: 服务端权威
    details: 牌局状态只存在于服务端。每个客户端收到的是为它自己生成的桌面投影，客户端不参与规则判定。
  - title: 逐客户端投影
    details: 同一副牌在三个座位和旁观视角下渲染成不同画面，身份、朝向和手牌都按视角映射，使用的仍是未修改客户端能读的快照对象。
  - title: 可复现的物料
    details: 地图由脚本生成，109 张牌面与界面材质校验后打成确定性 ZIP，并同时发布为本站的静态文件，客户端直接从本站下载。
  - title: 三档服务端 AI
    details: 基础档为启发式前瞻，高级档为公开信息确定化多世界搜索，专家档通过纯 C++17 零 ML 依赖推理引擎加载量化神经权重（出牌网络 + 叫抢明加倍决策头）并叠加小残局精确求解。
---

<figure class="ddz-figure">
<img class="ddz-art" src="/images/overview.png" alt="未修改的 DDNet 0.6 客户端把点击提交给服务端；服务端持有牌局，并按观看者生成三份不同的桌面投影" width="1440" height="760">
<figcaption>总览：客户端只提交点击，牌局、手牌与阶段都在服务端。图中右半部分的逐客户端投影在 <a href="/doudizhu/architecture">架构与投影机制</a> 展开。</figcaption>
</figure>

[查看原尺寸图（1440×760）](/images/overview.png)

## 四张图看懂实现

首图之外的每个环节各有一张同风格的图，放在对应页面里：

- [房间流程与牌局阶段](/doudizhu/gameplay)：四个房间的顺序，以及从叫分到结算的单向阶段链。
- [逐客户端投影](/doudizhu/architecture)：同一份牌局如何按观看者生成三份不同的桌面。
- [AI 档位与回退路径](/doudizhu/ai)：三档 AI 共用的只读观测与校验入口、神经专家架构，以及搜索或模型加载失败时的回退路径。
- [容器数据卷与持久化](/doudizhu/quick-start)：镜像内模板、命名卷，以及入口补文件的四条规则。

这些图由 `svg/render_docs_art.py` 生成，SVG 源码在 `docs/art/`。它们示意服务端写入快照的对象，不是客户端截图。
