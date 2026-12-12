---
layout: home

hero:
  name: DDNet 斗地主服务端
  text: 在 DDNet 里打一副斗地主
  tagline: 服务端权威的牌局、逐客户端投影的桌面、两档服务端 AI，以及可复现的材质与地图打包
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
    details: 地图由脚本生成，79 张牌面材质校验后打成确定性 ZIP，并同时发布为本站的静态文件，客户端直接从本站下载。
  - title: 两档服务端 AI
    details: 基础档是启发式前瞻，高级档是公开信息约束下的确定化多世界搜索，两档都不需要训练数据或 GPU。
---
