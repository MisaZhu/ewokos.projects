# EWUI 核心工具包：Tailwind CSS 与 EWUI 声明式构建器

本文件介绍 `projects/ewuikit/libs/ewuikit` 提供的 EWUI 核心工具包。它在系统原版
`system/xwin/libs/widget++`（保持上游 master 不变）的设计之上，以独立项目的
方式扩展实现：包含扩展后的核心控件树（`Widget`/`Container`/`RootWidget` 等）、
Tailwind 样式引擎（`Style`）、EWUI 声明式构建器（`Ewui.h`）、扩展控件、
`ScrollView` 与 `Markdown` 控件。头文件统一位于 `include/ewui/`，命名空间保持
`Ewok`，编译为自包含的 `libewuikit.a`，应用不需要链接 `libwidget++`，也不需要
QuickJS、HTML 或外部样式表。未设置 `class` 的控件继续使用原有绘制路径。

特点：

- **EWUI 风格的声明式链式 API**（`ewui/Ewui.h`）：`div()`、`label()`、
  `button()`、`input()` 以及 `.flex().flex_col().gap_4().bg("slate-900")`；
  `.hover([](Tw& s) { s.bg("blue-600"); })` 接受样式闭包，和 EWUI 的
  `.hover(|style| ...)` 一致。
- **Tailwind 工具类**：尺寸、间距、flex、grid、颜色（含完整调色板和
  `rgb()`/`rgba()`）、圆角、边框、阴影、渐变、透明度、字号/对齐/粗细。
- **状态与响应式变体**：`hover:`、`active:`、`focus:`、`disabled:`、`dark:`、
  `checked:`、`sm/md/lg/xl/2xl:`，可在闭包中嵌套组合。
- **直接集成到 Widget++ 控件**：`Container`（flex/grid 布局）、`Blank`、
  `RootWidget`、`Label`、`Button`、`LabelButton`、`EditLine`、`SwitchButton`。
- **主题**：`RootWidget::setStyleTheme(true)` 切换深色，并支持 semantic 颜色
  （`surface`、`primary`、`secondary`、`accent`、`on-accent`、`line` 等）和
  自定义 `StyleTheme` 调色板。

## 使用方式

```cpp
#include <ewui/Ewui.h>
using namespace Ewok;

Element view = root().flex().flex_col().size_full().p_8().gap_4()
    .bg("slate-100").dark([](Tw& s) { s.bg("slate-900"); });
RootWidget* rw = static_cast<RootWidget*>(view.widget());

Element counter = label("0").text_6xl().font_bold().text_color("indigo-600");
Label* value = counter.widgetAs<Label>();

Element plus = button("+").px_6().py_2().rounded_xl()
    .bg("indigo-500").text_color("white").font_semibold()
    .hover([](Tw& s) { s.bg("indigo-400"); })
    .active([](Tw& s) { s.bg("indigo-600"); })
    .on_click([value]() { value->setLabel("1"); });

view.child(plus);
win.setRoot(static_cast<RootWidget*>(view.release()));
```

`Element` 负责构建阶段的控件所有权；`child()` 将控件移交给容器，
`release()` 将根节点交给 `WidgetWin`/`RootWidget`。元素对象可作为轻量句柄
复制，同一底层控件被容器接管后不会重复释放。

等价于传统方式的 `setClass()`：

```cpp
root->setClass("flex-col gap-4 p-8 bg-slate-100 dark:bg-slate-900");
button->setClass("px-6 py-2 rounded-xl bg-indigo-500 hover:bg-indigo-400");
```

## 示例 Demo

完整示例位于 [`../apps/ewuikit_demos/tailwindDemo`](../apps/ewuikit_demos/tailwindDemo)：
一个带计数器、调色板、渐变、阴影、禁用/悬停按钮和深浅主题切换的窗口。
窗口打开后会在 Applications（xapps）的 **ewuikit_demos** 文件夹中以 **tailwindDemo** 图标出现，也可以在
xterm 中运行：

```sh
/apps/ewuikit_demos/tailwindDemo/tailwindDemo
```

构建：

```sh
make -C projects/ewuikit ARCH=aarch64 HW=virt
# 单个 demo：
make -C projects/ewuikit/apps/ewuikit_demos/tailwindDemo ARCH=aarch64 HW=virt
```

或在构建系统 SDK 后走项目集成入口：

```sh
make -C porting.qemu/system ARCH=aarch64 x -j8
make -C porting.qemu/system ARCH=aarch64 projs ewuikit
```

## 支持的样式范围

`Style::resolve()`（`src/Style.cc`）解析常见的 Tailwind 类名：

| 类别 | 示例 |
| --- | --- |
| 尺寸与间距 | `p-4 px-2.5 pt-[7px] m-1 gap-2 w-full h-[31px] min-w-12 max-h-64 size-5` |
| 排列 | `flex-row flex-col flex-1 flex-wrap items-center justify-between grid grid-cols-2` |
| 颜色 | `bg-slate-900 text-white border-slate-700 bg-[#505050ff] bg-black/50` |
| 绘制 | `rounded-2xl border border-2 shadow-lg shadow-black/20 opacity-40` |
| 排版 | `text-xs … text-6xl text-left/center/right font-normal/medium/semibold/bold` |
| 渐变与变换 | `bg-gradient-to-r from-indigo-500 via-violet-500 to-sky-500` |
| 变体 | `hover:bg-blue-600 active:bg-blue-700 focus:border-2 disabled:opacity-40 dark:bg-slate-800 md:flex-row` |

样式在控件绘制和布局时按当前状态（指针悬停、按下、焦点、禁用、深色、
视口宽度）解析，因此无需重建控件树即可切换主题或响应状态。

## 测试

主机端样式解析器测试：

```sh
make -C projects/ewuikit/libs/ewuikit ARCH=aarch64 HW=virt test-style
```

输出 `WIDGET_STYLE_OK` 表示解析器检查通过。完整界面行为可通过构建
`tailwindDemo` 并在 QEMU 的 X 桌面中交互验证。

## 对齐 NSH 元素参考的控件

参考 <https://nsh.dev/zh-CN/elements/> 后新增或完善了以下原生控件（头文件位于
`include/ewui/`）：

| 控件 | 说明 | 主要 API |
| --- | --- | --- |
| `Checkbox` | 勾选 / 未勾选 / 半选，支持禁用和标签 | `setChecked()`、`setIndeterminate()`、`setOnChange()` |
| `Radio`、`RadioGroup` | 单选按钮与单分组，支持方向键切换 | `setChecked()`、`RadioGroup::setSelected()`、`setAxis()` |
| `Toggle`、`ToggleGroup` | 开 / 关可按压按钮，支持互斥组 | `setPressed()`、`setExclusive()`、`setOnChange()` |
| `Progress` | 0–100 线性进度条或不确定状态 | `setValue()`、`setIndeterminate()`、`setIndicatorClass()` |
| `Collapsible` | 可展开内容区（header 子控件 + content） | `setOpen()`、`setContent()`、`setOnChange()` |
| `Accordion`、`AccordionItem` | 单项 / 多项手风琴分区 | `setMultiple()`、`setExpanded()`、`setTitle()` |
| `Tabs`、`Tab` | 标签列表，支持选中状态和方向键切换 | `Tabs::setSelected()`、`Tab::setOnPress()` |
| `Avatar`、`AvatarGroup` | 图片 / 首字母头像及带数量限制的头像组 | `setSrc()`、`setName()`、`setLimit()`、`setOverflowText()` |
| `Link` | 可点击文字链接，支持 `href` / `onOpen` | `setHref()`、`setOnOpen()`、`setOnPress()` |
| `Canvas` | 自定义绘制回调画布 | `setPainter()` |
| `NumberInput` | 加减按钮 + 文本输入的数字框 | `setValue()`、`setRange()`、`setOnChange()` |
| `OtpInput` | 固定位数验证码输入框 | `setCount()`、`setValue()`、`setOnChange()` |
| `Pagination` | 上一页 / 页码 / 下一页 | `setPages()`、`setPage()`、`setOnChange()` |
| `Toolbar`、`ToolbarGroup`、`ToolbarSeparator` | 工具栏容器、分组和分隔线 | 容器/分隔控件 |
| `TitleBar` | 应用自绘标题栏（标题 + 副标题） | `setTitle()`、`setSubtitle()` |
| `Toast`、`ToastStack` | 可关闭 / 定时消失的提示栈 | `ToastStack::push()`、`Toast::dismiss()` |

已有控件同步完善：

- `EditLine`：增加 `placeholder`、`readonly`、`masked`、`maxLength`、
  `onChange`、`onSubmit`，点击时获取焦点；`styleType()` 对应参考的 `Input`。
- `Button` / `LabelButton`：增加 `selected`、`busy`、`expanded`、`hasPopup`
  状态及 `selected:` / `aria-expanded:` 样式解析。
- 样式状态扩展：`indeterminate:`、`selected:`、`expanded:` / `aria-expanded:`、
  `pressed:` / `aria-pressed:`、`focus-visible:`、`focus-within:`。
- `Widget` 增加 `computedState()`、`resolveStyle()`、`setVisible()` 与
  `setOnClick()`，新的状态样式按参考的 `AccessibilityState` 语义解析。

EWUI 风格工厂也已补齐：`checkbox()`、`radio()`、`radioGroup()`、`toggle()`、
`toggleGroup()`、`progress()`、`collapsible()`、`accordion()`、
`accordionItem()`、`tabs()`、`tab()`、`avatar()`、`link()`、`numberInput()`、
`otpInput()`、`pagination()`、`toolbar()`、`toolbarGroup()`、
`toolbarSeparator()`、`titleBar()`、`toast()`、`toastStack()`、`canvas()`。

控件总览示例位于 [`projects/ewuikit/apps/ewuikit_demos/widgetGallery`](../apps/ewuikit_demos/widgetGallery) 。

带有控件列表、实时预览、C++ 代码、中文开发教程以及多控件组合工作台案例的
完整示例与教程见 [`projects/ewuikit/apps/ewuikit_demos/widgetLab`](../apps/ewuikit_demos/widgetLab/README.md)
（其中 `Markdown` 页展示 Markdown 控件并附使用说明）。

裁剪扩展：`Container::setClipChildren(bool)` 会在重绘时把子控件绘制裁剪到容器自身矩形，
`Widget` 内部通过 `paintClip`/`hasPaintClip` 沿容器树传递该裁剪；可用来实现滚动视口
（`ScrollView` 已提升为通用控件，见 `include/ewui/ScrollView.h`）。

## Markdown 控件

`Markdown`（`include/ewui/Markdown.h`，实现于 `src/Markdown.cc`）是原生
C++ Markdown 渲染控件，基于 FreeType / graph 与 Tailwind 样式；数学公式由自研
TeX 排版模块 `MarkdownMath`（`src/MarkdownMath.*`）完成，SVG 由
`libsvg`（plutosvg/plutovg）渲染。

支持的语法：

| 类别 | 支持内容 |
| --- | --- |
| 块级 | ATX / setext 标题、段落、引用、有序 / 无序 / 任务（复选框）/ 嵌套列表、围栏与缩进代码块（语言标签）、GFM 表格（表头、对齐、斑马纹）、分隔线 |
| 行内 | `**粗体**`、`*斜体*`、`***粗斜体***`、`~~删除线~~`、`` `行内代码` ``、链接、图片、自动链接、`<br>`、反斜杠转义 |
| 数学 | 行内 `$...$` / `\(...\)`，块级 `$$...$$` / `\[...\]` / ```` ```math ````；分数、根号、上下标、撇号、`\sum`/`\prod`/`\int`/`\lim` 上下限、`\left...\right` 自动缩放括号、矩阵（matrix/pmatrix/bmatrix/Bmatrix/vmatrix）、`\vec`/`\bar`/`\hat`/`\tilde`/`\dot` 等重音、希腊字母与常用运算符 |
| 图片与 SVG | `![alt](path)` 自动加载 PNG/JPEG/GIF/SVG；```` ```svg ```` 围栏块与 `<svg>...</svg>` 原始块直接渲染 SVG 流程图 |
| 滚动 | 鼠标滚轮、拖拽页面、内置滚动条、聚焦后方向键 / 空格 / Home / End |

用法：

```cpp
#include <ewui/Ewui.h>
#include <ewui/Markdown.h>
using namespace Ewok;

Element mdEl = markdown(doc).flex_1().w_full().bg("white").rounded_2xl().p_6();
Markdown* md = mdEl.widgetAs<Markdown>();
md->setBasePath(resDir);        // 相对图片 / SVG 路径的基准目录
md->setFontSize(15);           // 正文字号（默认 15）
md->setTextColor(0xff1e293b);  // 可选；否则取样式 color 或直接用 slate-800
md->setMarkdown(newDoc);       // 重新解析、布局并回到顶部
```

- 正文使用 `system-cn`（覆盖 Latin、中文、希腊字母与常用数学符号），代码使用
  `Hack-Regular`；粗体、斜体由 EWUI 的 `ewui/FontDraw.h`（`FontDraw.cc`，基于
  libfont 公共 API，1px 重绘 + 斜切字形位图）合成，不需要额外字体文件；
- 背景、圆角、内边距与文字颜色可由 `setClass()`/EWUI 的 Tailwind 工具类控制
  （`bg-white p-6 rounded-2xl` 等）；
- 图片路径解析顺序：绝对路径 → `setBasePath()` 目录 → 当前目录 → 应用 `res/`；
- 完整示例见 [`../apps/ewuikit_demos/markdownDemo`](../apps/ewuikit_demos/markdownDemo/README.md)。



## EWUI Kit（同一项目）

59 个 EWUI Kit 组件源码位于 `libs/ewuikit/src/Kit*.cc`，声明在
`libs/ewuikit/include/ewui/Kit.h`（`#include <ewui/Kit.h>`），与核心工具包一起
编译进 `libewuikit.a`：

- 组件参考：[`README.md`](README.md)
- Demo：[`../apps/ewuikit_demos/ewuiKitDemo`](../apps/ewuikit_demos/ewuiKitDemo/README.md)
- Wiki 教程：[中文](../../../docs/wiki/36-ewui-kit.zh.md) / [English](../../../docs/wiki/36-ewui-kit.md)
- 构建：`make -C projects/ewuikit ARCH=aarch64 HW=virt`

应用只需链接 `libewuikit.a`（不链接 `libwidget++`，参考 `apps/demo.mk`）并包含
`<ewui/Ewui.h>`、`<ewui/Kit.h>`、`<ewui/ScrollView.h>`。
