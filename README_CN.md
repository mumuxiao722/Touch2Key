# Touch2Key

[English](README.md)

<p align="center">
  <img src="data/icons/hicolor/256x256/apps/touch2key.png" alt="Touch2Key 图标" width="128" height="128">
</p>

[![License: GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-blue.svg)](LICENSE)

Touch2Key 将触摸屏变为 Linux Wayland 会话中的键盘、鼠标和虚拟手柄覆盖层。
它提供 GTK4 布局编辑器、可拖动的会话内菜单、触摸模式切换、屏幕控件、键盘
和鼠标模拟、Xbox 360 uinput 与 USB/IP 虚拟手柄，以及面向不支持
`wlr-layer-shell` 的合成器的嵌套 labwc 回退后端。

布局采用带版本的 JSON 文件，可在会话内实时编辑。

## 合成器支持

| 桌面 / 合成器 | 状态 | 运行方式 |
| --- | --- | --- |
| **Sway** | 已支持（在 Sway 上实测） | 原生 `zwlr_layer_shell_v1` 覆盖层（`--backend native_layer_shell`，满足条件时自动选择）。通过 Sway IPC 隔离触摸/指针 seat 并协调输出。 |
| **GNOME** | 通过嵌套 labwc 支持 | GNOME/Mutter 不提供 `wlr-layer-shell`；Touch2Key 在嵌套的 **labwc** 合成器中运行会话（`--backend nested_labwc`，安装 `labwc` 后自动回退选择）。 |
| **KWin、Hyprland、Niri 等其他合成器** | **暂未实测，等待后续支持** | 尚未验证，目前不官方支持。 |

> Sway 使用 `native_layer_shell`，可用时自动启用 Sway IPC 进行 seat 隔离和
> 输出协调。Sway 支持需要合成器提供 `zwlr_layer_shell_v1` 和
> `zwlr_virtual_pointer_manager_v1`，并需要 `swaymsg`。GNOME 支持需要
> `labwc` 可执行文件；Fedora 软件包将其列为 `Recommends`。在其他合成器上
> 请先运行 `touch2key probe`，确认可用的 Wayland 全局接口。

## 功能

### 触摸覆盖层与输入模拟

- **透明 Wayland 触摸覆盖层**：在运行中的应用上方绘制屏幕控件，并通过 Wayland 触摸事件接收输入，不直接抓取物理触摸屏；多个控件可由不同手指同时操作。
- **键盘模拟**：单键、可配置间隔的 2 至 4 键组合键，以及用于屏幕摇杆/十字键的四向键盘组（如 WASD）。
- **鼠标模拟**：左键、右键、中键、滚轮上下、按住并随手指移动的鼠标键，以及支持轻点即点击、双指轻点右键、双击右键、轻点拖动和相对移动的触控板 worker。
- **手柄模拟**：模拟摇杆、带方向迟滞的八向十字键、模拟扳机、面键/肩键/主页键/功能键、触控板按下、麦克风静音和 Capture 控件；可通过 Xbox 360 uinput、Xbox 360 USB/IP、DualShock、DualSense 和 Switch Pro USB/IP 后端提供。
- **逐控件调节**：死区、摇杆灵敏度、方向迟滞、滑动触发阈值和滑出取消边距、可开关锁存、按住连发间隔、可拖动控件，以及标签文字样式、对齐和旋转。
- **布局与场景**：独立的横屏/竖屏布局、每布局的触摸模式和指针选项、具有 `always`、`gui` 或 `camera` 可见性的图层、图层切换按钮，以及带版本的 JSON 布局文件。

### 触摸模式

会话菜单可以在三种触摸模式之间切换当前布局，选择会自动保存回该布局：

1. **触控板**（`touchpad`）：空白区域的触摸像触控板一样移动指针，支持轻点即点击、双指轻点右键和可选的轻点拖动。
2. **直接点击**（`touchscreen`）：点击定位光标并点击；在相机区域拖动可转动相机。
3. **仅按键**（`touchscreen_blocked`）：只响应屏幕控件上的触摸，控件外的触摸由覆盖层吞掉，外接鼠标仍可使用。

### 控件与控件约定

- **控件类型**：按键、摇杆、十字键、触控板、图层切换和固定 GUI 键。控件可绑定到键盘、鼠标或手柄输入，也可绑定到打开编辑器、退出等会话动作。
- **添加控件菜单**：**摇杆**和**十字键**为整行入口，点击后弹出二级菜单选择**手柄**（模拟摇杆或方向键）或**键盘**（WASD 式四向实现）；同一菜单也包含固定 **GUI** 键。
- **场景可见性**：每个控件和图层都可以始终显示、仅在 GUI 场景显示或仅在相机场景显示；图层切换按钮可按需显示或隐藏一组控件。
- **会话菜单键**：可拖动、四圆角的按键，用于打开会话内管理菜单。
- **固定 GUI 键**：用于隐藏/显示 overlay 控件。它是长方形、不可拖动、固定四圆角且不可修改，可在“添加控件 → GUI”中添加。
- **圆角**：所有圆角使用统一半径。每个可编辑控件提供四个独立开关，排列顺序为**左上 → 左下 → 右上 → 右下**；没有 `corners` 字段的布局默认四角均为圆角。

### 会话菜单与布局管理

- 切换布局、重新加载当前布局、基于当前布局新建布局（创建后立即切换）、复制布局，或在确认后删除用户布局。删除使用桌面回收站；不可用时回退到布局目录内的回收站。
- 在三种触摸模式之间切换当前布局；所选模式会自动保存回该布局。
- 打开**控件编辑**或**布局编辑**；在允许时向当前活动窗口发送键值；切换界面语言；确认退出。
- 如果游戏/应用是通过 `--launch` 作为受管子进程启动的，退出动作可连同游戏一起结束 Touch2Key；未使用 `--launch` 时，外部启动的游戏会继续运行。

### 布局编辑器

使用 `touch2key edit [LAYOUT.json]` 或在会话菜单中选择编辑即可打开 GTK4 +
Cairo/Pango 编辑器。支持：

- 横屏和竖屏方向、图层、场景可见性和逐布局设置；撤销/重做、选择、拖动、调整大小、复制/副本、删除、重排、对齐以及键盘/指针绑定编辑；
- 控件检查器：标签文字、对齐、旋转、圆角、场景可见性、输入绑定、组合键、控制器选择，以及可开关、带动鼠标、滑动触发、连发、死区、灵敏度和迟滞等行为选项；
- GUI / 相机场景实时预览、可选 PNG 底图，以及通过画布内遮罩面板切换模板（点击空白处或按 `Esc` 关闭）；
- 统一的“添加控件”菜单，其中**摇杆**和**十字键**点击后弹出二级菜单选择**手柄**或**键盘**实现；
- 控件复制/删除浮动栏限制在画布可见区域内，不会压到左右面板；
- 保存前先校验布局，再原子替换目标文件；无效或不完整的修改会被拒绝；会话内编辑保存后会实时重载，无需重启覆盖层。

编辑模板时，布局会以稳定的哈希文件名复制到
`$XDG_CONFIG_HOME/touch2key/`（通常为 `~/.config/touch2key/`）。

### 指针、触控板与手势选项

每个布局独立保存指针偏好：光标闲置自动隐藏延时、触摸时隐藏光标、触控板轻点即点击、双指轻点右键、双击右键、轻点拖动和双击判定间隔。手势引擎可全局启用，并提供 GUI 与相机各自的默认值；最多 32 条按应用 ID 或窗口标题匹配的窗口规则可覆盖轻点/长按动作（左键、右键或无）及长按时间。

### 会话集成与恢复

- **Sway 原生会话**：layer-shell 覆盖层通过 Sway IPC 将物理触摸/指针设备和虚拟输入设备隔离到不同 seat，在正常退出或通过崩溃守卫恢复 seat 配置，并在会话锁定/解锁期间暂停输入注入。
- **显示变化**：检测输出热插拔、模式、缩放、旋转和布局变化，并重新应用到覆盖层和触摸映射。
- **嵌套 labwc 会话**：私有 labwc 合成器，支持到宿主输出的可选分数缩放映射、为 Steam/Wine/Proton 客户端提供持久化 XWayland、可选的 `ibus-wayland` 输入法桥接，以及省略 `--launch` 时的应用选择器。
- **受管子进程**：`--launch "CMD"` 在任意后端都可用；Touch2Key 将 `CMD` 作为子进程启动并作为受管游戏跟踪，退出时可一并结束。
- **实时重载与验证**：切换布局、修改触摸模式和编辑器保存都会先验证再应用；被拒绝的修改不会影响当前输入状态。

### 界面语言

界面默认跟随系统 locale。可在编辑器或会话菜单中手动选择语言。

支持 9 种语言：`zh_CN`、`zh_TW`、`en_US`、`ja_JP`、`ko_KR`、`fr_FR`、
`de_DE`、`es_ES`、`ru_RU`。

### USB/IP 手柄与振动

USB/IP 是可选功能。如果 USB/IP 手柄无法使用，可以先运行 `touch2key probe`
查看缺少哪一项：

| 缺少的条件 | 会发生什么 |
| --- | --- |
| 内核不支持 `vhci_hcd`（没有已加载的控制器，也找不到模块文件） | 编辑器中的 USB/IP 手柄选项不可用并灰显；不使用 USB/IP 的布局仍可正常使用。 |
| `touch2key-usbip-helper` 缺失或无法使用 | 编辑器中的 USB/IP 手柄选项不可用并灰显。 |
| 没有空闲的 `vhci_hcd` 端口 | 无法添加 USB/IP 手柄；已有的非 USB/IP 控件仍可使用。 |
| 当前用户没有权限，且找不到 `pkexec` | 编辑器中的 USB/IP 手柄选项不可用并灰显。 |
| 没有可用的 polkit 认证代理，或授权被取消/失败 | 键盘、鼠标和 uinput 会话仍会启动；USB/IP 手柄无法挂载，选择或使用时会报错。 |
| USB/IP 不可用时仍启动了依赖 USB/IP 的布局 | Touch2Key 会给出明确错误并退出，而不是缺少手柄却继续启动。 |

**Xbox 360 (uinput)** 不需要 USB/IP。USB/IP 手柄可以打开振动开关；
Xbox 360 (uinput) 没有力反馈接口，振动开关不可用且强制关闭。

## 依赖

运行时：

- Linux Wayland 会话
- 支持 layer-shell 和 virtual-pointer 的 Sway，或已安装 `labwc` 的 GNOME（嵌套会话）
- `python3`、PyGObject（`python3-gi` / `python3-gobject`）、Cairo Python 绑定、GTK4、Pango 和 PangoCairo
- `libwayland-client`、`libinput`、`libudev`
- 对 `/dev/uinput` 的写权限和对输入事件设备的读权限（通常是将用户加入 `uinput`/`input` 组或配置等效的 udev 规则）
- USB/IP：内核 `vhci_hcd` 支持、`touch2key-usbip-helper`，以及可用的 polkit 认证代理和 `pkexec`

可选：

- `labwc`：GNOME / 嵌套 labwc 回退后端必需
- `ibus-wayland`：嵌套 labwc 会话的可选输入法桥接
- `zenity`、`yad`、`kdialog`、`rofi`、`wofi` 或 `fuzzel`：嵌套 labwc 未指定 `--launch` 时用于选择应用
- polkit 认证代理：授权 USB/IP 手柄挂载需要

检查当前会话：

```sh
touch2key probe
```

输出会列出触摸屏、`/dev/uinput`、layer-shell、virtual-pointer、Sway IPC、
labwc、USB/IP 和自动选择的 backend 等信息。

## 安装

CI 会为 `x86_64` 和 `arm64` 构建发布包：

| 格式 | 架构 | 说明 |
| --- | --- | --- |
| RPM | `x86_64`、`aarch64` | 在 Fedora 容器中基于 `packaging/touch2key.spec` 构建，推荐 `labwc` |
| DEB | `amd64`、`arm64` | 在 CI workflow 中基于 `packaging/DEBIAN/` 使用 `dpkg-deb` 构建 |

Fedora：

```sh
sudo dnf install ./touch2key-*.x86_64.rpm        # 或 *.aarch64.rpm
```

Debian / Ubuntu：

```sh
sudo apt install ./touch2key_*_amd64.deb         # 或 *_arm64.deb
```

### 从源码构建

Fedora 构建依赖：

```sh
sudo dnf install gcc make autoconf automake pkgconf-pkg-config \
  wayland-devel systemd-devel libinput-devel
# 编辑器运行时依赖：
sudo dnf install python3 python3-gobject python3-cairo gtk4 pango
# 可选嵌套回退：
sudo dnf install labwc
```

Debian / Ubuntu 构建依赖：

```sh
sudo apt install build-essential autoconf automake pkg-config \
  libwayland-dev libwayland-bin libudev-dev libinput-dev libx11-dev \
  python3 python3-gi python3-gi-cairo python3-cairo \
  gir1.2-gtk-4.0 gir1.2-pango-1.0 libgtk-4-1 libpango-1.0-0 libcairo2
# 可选嵌套回退：
sudo apt install labwc
```

然后：

```sh
autoreconf -fiv
./configure
make -j"$(nproc)"
make check
sudo make install
```

`./configure --disable-nested-fallback` 会在构建时省略嵌套 labwc 后端和
`libtouch2key-wlscale.so` LD_PRELOAD shim。`make check` 运行 C 单元测试
（`test_touch2key`、`test_actions`）。`make check-regression` 运行额外的集成
测试，需要准备好的 Wayland/嵌套测试环境。

### CI、打包与发布

打包元数据位于 `packaging/`（Debian 使用 `packaging/DEBIAN/`，RPM 使用
`packaging/touch2key.spec`）。`.github/workflows/ci.yml` 会在 Fedora 容器中
构建 `.rpm`，在 Ubuntu 24.04 runner 上基于 `packaging/DEBIAN/` 暂存文件构建
`.deb`，覆盖 `x86_64`/`amd64` 与 `arm64`/`aarch64`，执行 `make check`，上传
工作流 artifact；推送 `v*` 标签时创建 GitHub Release 并附上四个安装包。推送、
Pull Request 和手动触发都会运行该 workflow。

## 使用

```sh
touch2key probe
touch2key validate [LAYOUT.json]
touch2key edit [LAYOUT.json]
touch2key run [options]
```

`run` 常用选项：

| 选项 | 说明 |
| --- | --- |
| `--launch "CMD"` | 在任意后端（原生 layer-shell 或嵌套 labwc）中以 Touch2Key 子进程启动 `CMD` 并作为受管游戏；会话菜单可连同游戏一起结束。 |
| `--backend auto\|native_layer_shell\|nested_labwc` | 显式选择后端；默认 `auto`。 |
| `--resolution WxH` | 嵌套 labwc 请求的内层输出模式（不支持时会警告并忽略）。 |

示例：

```sh
# Sway：原生 layer-shell 覆盖层（自动启用 Sway IPC 集成）
touch2key run --backend native_layer_shell

# GNOME：嵌套 labwc 会话运行游戏/应用
touch2key run --backend nested_labwc --launch "my-game"

# 自动选择后端：以子进程启动并管理游戏
touch2key run --launch "my-game"
```

在 GNOME（或其他没有 `wlr-layer-shell` 的主机）上，`--backend nested_labwc`
会在嵌套 Wayland 会话中启动 labwc。如果省略 `--launch`，会打开应用选择器
（`zenity`、`yad`、`kdialog`、`rofi`、`wofi` 或 `fuzzel`）。桌面入口
`touch2key.desktop` 执行 `touch2key run`。

覆盖层支持会话内实时编辑：打开会话菜单，选择**控件编辑**或**布局编辑**，
保存后运行中的会话会重载通过验证的布局。

## 配置与路径

| 路径 | 用途 |
| --- | --- |
| `~/.config/touch2key/`（或 `$XDG_CONFIG_HOME/touch2key/`） | 用户布局副本和 `settings.json` |
| `~/.config/touch2key/settings.json` | 保存的界面语言（`"auto"` 或 locale 代码） |
| `/usr/share/touch2key/layouts/` | 布局文件 |
| `/usr/share/touch2key/editor/` | 编辑器 Python 模块 |
| `/usr/share/touch2key/lang/` | 翻译文件 |

布局使用 `touch2key.layout` schema、版本 `1`，包含 `orientations`
（`landscape`、`portrait`）、图层、控件、设备绑定、显示场景、触摸模式、
指针/手势选项和控制器定义。

## 第三方项目与许可

Touch2Key 主体以 **GPL-3.0-only** 发布，但包含或改编了保留各自许可的第三方
代码与协议定义。原始许可文件随软件包安装，也保留在仓库中。

### 借用 / 内置的第三方代码与数据

| 项目 | 作者 / 来源 | 许可 | 在 Touch2Key 中的使用 |
| --- | --- | --- | --- |
| **usbip-server** | Fredrik Andersson — <https://github.com/freand76/usbip-server> | MIT（`third_party/usbip-server/LICENSE`） | `third_party/usbip-server/` 下 USB/IP 设备服务器的子集（`include/` 和 `src/lib/`）。本地修改增加每设备 speed/bus ID、全速轮询、非阻塞最新状态报告和系统分配端口；详见 `third_party/usbip-server/README.touch2key.md`。 |
| **GKMD** | 4zyz4 — <https://github.com/4zyz4/GKMD> | MIT（`helper/LICENSE.GKMD`） | `helper/usbip_profiles.c`、`helper/usbip_profiles.h` 和 `helper/sony_features.h` 中的纯输入 USB/IP 手柄描述符、HID 报告布局和 Sony feature report 响应表。 |
| **HIDMaestro** | hifihedgehog — <https://github.com/hifihedgehog/HIDMaestro> | MIT（`helper/LICENSE.GKMD`） | GKMD 派生自该项目（GKMD 修改自 HIDMaestro 1.5.1）；派生描述符/报告数据保留其署名。 |
| **TouchpadEmulator** | Adam Honse (CalcProgrammer1) — <https://gitlab.com/CalcProgrammer1/TouchpadEmulator> | GPL-2.0-or-later（`LICENSE.GPL-2.0`） | `src/te_worker.c` 和 `include/te_ipc.h` 派生自 `TouchpadEmulator.c`，改造成通过 Unix socket IPC 受控的触控板 worker。 |
| **Wayland 协议 XML** | wlroots — <https://gitlab.freedesktop.org/wlroots/wlroots>；wayland-protocols — <https://gitlab.freedesktop.org/wayland/wayland-protocols> | MIT（版权和许可声明位于各 XML 文件内） | `protocols/` 中生成的客户端协议代码：wlroots 提供 `wlr-layer-shell`、`wlr-virtual-pointer` 和 `wlr-foreign-toplevel-management`；wayland-protocols 提供 `xdg-shell`、`xdg-output`、`viewporter`、`relative-pointer` 和 `pointer-constraints`。 |

### 灵感来源与参考项目

- **ZalithLauncher2**（<https://github.com/ZalithLauncher/ZalithLauncher2>）：Touch2Key 的项目灵感来源，也是布局编辑器与按钮/控件功能的主要参考。采用 GPL-3.0 许可。
- **TouchController**（<https://github.com/TouchController/TouchController>）：面向 Minecraft: Java 版的同类触摸控制项目（LGPL-3.0-or-later）。它不支持 XWayland；开发 Touch2Key 正是为了解决这一痛点，同时支持 Minecraft 以外的其他游戏。

### 参考项目与外部依赖

以下项目作为运行时组件、协议或构建/运行时依赖使用；除上表列出的内容外，其
源码未复制到本仓库：

- **Sway**（<https://swaywm.org/>）：layer-shell 合成器目标及 Sway IPC 集成；运行时调用 `swaymsg` 和 Sway IPC 命令。
- **labwc**（<https://github.com/labwc/labwc>）：面向 GNOME 及其他无原生 layer-shell 合成器的外部嵌套合成器。
- **Wayland**、**libinput**、**libudev/systemd**、**Linux uinput**、**USB/IP** 及内核 `vhci_hcd` 驱动：输入、设备和虚拟手柄的平台接口。
- **GTK4**、**Cairo**、**Pango/PangoCairo**、**PyGObject** 和 **Python 3**：编辑器、快捷菜单和界面渲染。
- **ibus-wayland**（可选）：嵌套会话的输入法桥接。
- **Xwayland**（由合成器提供）：嵌套 labwc 会话在可用时用于 X11/Proton 应用。

Touch2Key 图标和 `src/render.c` 绘制的菜单图形均为原创资产，不包含第三方图片
素材。

## 许可

Touch2Key 主体代码采用 **GPL-3.0-only**（见 `LICENSE`）。第三方部分保留各自
许可：**GPL-2.0-or-later**（`LICENSE.GPL-2.0`）、**MIT**
（`helper/LICENSE.GKMD` 和 `third_party/usbip-server/LICENSE`）以及
`protocols/*.xml` 中各文件的声明。具体文件对应关系见上节“第三方项目与许可”。
