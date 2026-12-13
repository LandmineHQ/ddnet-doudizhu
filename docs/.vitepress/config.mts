import { defineConfig } from 'vitepress'

// The site is also the skin host: the server hands clients the URL of the
// `skins/` directory of this deployment. That is why the base is configurable.
// GitHub Pages serves a project site under /<repository>/, so the release
// workflow sets DOCS_BASE to that prefix. A local `npm run docs:dev` leaves it
// at `/` and works without any prefix.
export default defineConfig({
  base: process.env.DOCS_BASE ?? '/',
  cleanUrls: true,
  // `docs/` also carries the upstream DDNet markdown files. They are kept in the
  // repository for reference but are not part of this site: some of their links
  // point at paths that only exist in the upstream layout, and rendering them
  // here would fail the dead link check and, worse, publish half-broken pages.
  srcExclude: [
    'BENCHMARKING.md',
    'BUILDING*.md',
    'CONTRIBUTING.md',
    'DATABASE.md',
    'DEBUGGING.md',
  ],
  lang: 'zh-CN',
  title: 'DDNet 斗地主服务端',
  description: 'DDNet 服务端斗地主玩法：规则、投影渲染、材质流程与 AI 档位',
  head: [
    ['meta', { name: 'theme-color', content: '#2f6f4f' }],
  ],
  themeConfig: {
    // The icon in the top bar. It points at the repository root, not at the
    // published site, so a reader can find the sources and the issues.
    socialLinks: [
      { icon: 'github', link: 'https://github.com/LandmineHQ/ddnet-doudizhu' },
    ],
    // Every page gets an edit link. `:path` is resolved against the site source
    // directory, which is `docs/`, so the URL keeps that leading `docs/`. The
    // Pages `base` (`/ddnet-doudizhu/`) is a publish path and must not appear
    // here; the two are unrelated.
    editLink: {
      pattern: 'https://github.com/LandmineHQ/ddnet-doudizhu/edit/main/docs/:path',
      text: '在 GitHub 上编辑此页',
    },
    nav: [
      { text: '首页', link: '/' },
      { text: '快速开始', link: '/doudizhu/quick-start' },
      { text: '架构', link: '/doudizhu/architecture' },
      { text: 'AI', link: '/doudizhu/ai' },
    ],
    sidebar: [
      {
        text: '斗地主服务端',
        items: [
          { text: '快速开始', link: '/doudizhu/quick-start' },
          { text: '规则与房间流程', link: '/doudizhu/gameplay' },
          { text: '架构与投影机制', link: '/doudizhu/architecture' },
          { text: '界面、视角与输入', link: '/doudizhu/presentation' },
          { text: '地图与材质打包', link: '/doudizhu/assets' },
          { text: 'AI 档位与决策', link: '/doudizhu/ai' },
          { text: '测试与已验证边界', link: '/doudizhu/testing' },
        ],
      },
    ],
    outline: { level: [2, 3], label: '本页目录' },
    docFooter: { prev: '上一页', next: '下一页' },
    lastUpdated: { text: '最后更新' },
    returnToTopLabel: '回到顶部',
    sidebarMenuLabel: '目录',
    darkModeSwitchLabel: '主题',
    langMenuLabel: '语言',
  },
})
