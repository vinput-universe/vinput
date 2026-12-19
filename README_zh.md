<div align="center">

# Vinput

**Linux 桌面通用语音输入方案（Fcitx5 / Fcitx4 / IBus）— 本地与云端 ASR、LLM 改写、多发行版支持**

[![License](https://img.shields.io/github/license/vinput-universe/vinput)](LICENSE)
[![CI](https://github.com/vinput-universe/vinput/actions/workflows/release.yml/badge.svg)](https://github.com/vinput-universe/vinput/actions/workflows/release.yml)
[![Release](https://img.shields.io/github/v/release/vinput-universe/vinput)](https://github.com/vinput-universe/vinput/releases)
[![AUR](https://img.shields.io/aur/version/fcitx5-vinput-bin)](https://aur.archlinux.org/packages/fcitx5-vinput-bin)
[![Downloads](https://img.shields.io/github/downloads/vinput-universe/vinput/total)](https://github.com/vinput-universe/vinput/releases)

[English](README.md) | [中文](README_zh.md) | [文档站点](https://vinput-universe.github.io/zh-cn/)

https://github.com/user-attachments/assets/5a548a68-153c-4842-bab6-926f30bb720e

</div>

## 功能特性

- **多前端解耦架构** — 核心守护进程 `vinput-daemon`（D-Bus：`org.vinput.Daemon`）与输入法前端完全分离，按需选装 **Fcitx5**（`fcitx5-vinput`）、**Fcitx4**（`fcitx4-vinput`）或 **IBus**（`ibus-vinput`）
- **两种触发模式** — 短按切换录音，长按即说即停（push-to-talk）
- **本地与云端 ASR** — 离线 [sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) 模型或云端提供商（豆包、阿里百炼、ElevenLabs、OpenAI 兼容）
- **LLM 后处理** — 通过场景实现纠错、格式化、翻译
- **命令模式** — 选中文本，语音指令直接改写
- **GUI 与 CLI** — `vinput-gui`（自动适配当前桌面输入法环境）与 `vinput` CLI
- **多发行版** — Arch、Fedora、openSUSE、Ubuntu/Debian、Nix、Flatpak

## 软件包结构

Vinput 3.0 按输入法框架直接发行**自包含单包**（每个包均内置 `vinput-daemon`、`vinput` CLI、`vinput-gui` 与对应前端），**无默认捆绑项**——按你使用的桌面输入法直接装对应的 **1 个包** 即可：

| 包名 | 适用输入法 | 版本变体 |
|------|------------|----------|
| `fcitx5-vinput` / `fcitx5-vinput-lite` | Fcitx5 | 完整版（带本地 `sherpa-onnx` 离线推理）/ Lite 版（纯云端 ASR + LLM） |
| `ibus-vinput` / `ibus-vinput-lite` | IBus | 完整版 / Lite 版 |
| `fcitx4-vinput` / `fcitx4-vinput-lite` | Fcitx4 | 完整版 / Lite 版（Debian 11 / 银河麒麟 V10 / 统信 UOS V20 及 Arch AUR 模板） |

## 安装

### Fedora (COPR)

```bash
sudo dnf copr enable xifan/fcitx5-vinput-bin

# Fcitx5（完整版或 Lite 版）：
sudo dnf install fcitx5-vinput
sudo dnf install fcitx5-vinput-lite

# IBus（完整版或 Lite 版）：
sudo dnf install ibus-vinput
sudo dnf install ibus-vinput-lite
```

### openSUSE Leap

从 [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest) 下载对应单包 RPM（`fcitx5-vinput` / `ibus-vinput` 或各自 `-lite`）：

```bash
sudo zypper install ./fcitx5-vinput-*.rpm
# 或 IBus：
sudo zypper install ./ibus-vinput-*.rpm
```

### Ubuntu 24.04 (PPA)

```bash
sudo add-apt-repository ppa:xifan233/ppa
sudo apt update

# Fcitx5（完整版或 Lite 版）：
sudo apt install fcitx5-vinput
sudo apt install fcitx5-vinput-lite

# IBus（完整版或 Lite 版）：
sudo apt install ibus-vinput
sudo apt install ibus-vinput-lite
```

### Ubuntu / Debian（手动安装）

从 [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest) 下载对应单包 `.deb`：

```bash
# Ubuntu 24.04 / Debian 12 / Debian 11（Fcitx5 或 IBus）：
sudo apt install ./fcitx5-vinput_*.deb
sudo apt install ./ibus-vinput_*.deb

# Debian 11 / 银河麒麟 V10 / 统信 UOS V20（Fcitx4）：
sudo apt install ./fcitx4-vinput_*.deb
```

### Arch Linux

从 [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest) 下载对应单包 `.pkg.tar.zst`（或使用 [archlinuxcn](https://www.archlinuxcn.org/archlinux-cn-repo-and-mirror/) / AUR）：

```bash
sudo pacman -U fcitx5-vinput-*.pkg.tar.zst
# 或 IBus / Lite 版：
sudo pacman -U ibus-vinput-*.pkg.tar.zst
sudo pacman -U fcitx5-vinput-lite-*.pkg.tar.zst
```

若在 Arch Linux 上使用 Fcitx4（需先从 AUR 安装 `fcitx`），可使用 `packaging/arch/PKGBUILD.fcitx4.in` 构建自包含的 `fcitx4-vinput`。

### Nix (nixpkgs)

Fcitx5 扩展由 nixpkgs 维护，提供 `fcitx5-vinput`（本地与云端 ASR）和 `fcitx5-vinput-lite`（纯云端 ASR）。请二选一。在 NixOS 或 Home Manager 中启用 Fcitx5 并通过 `i18n.inputMethod.fcitx5.addons` 添加：

```nix
i18n.inputMethod = {
  enable = true;
  type = "fcitx5";
  fcitx5.addons = with pkgs; [
    fcitx5-vinput # 或 fcitx5-vinput-lite
  ];
};
```

其他 Linux 发行版上的 Nix 用户可以通过 profile 安装：

```bash
# 完整版：
nix --extra-experimental-features 'nix-command flakes' profile install nixpkgs#fcitx5-vinput
# Lite 版（纯云端 ASR）：
nix --extra-experimental-features 'nix-command flakes' profile install nixpkgs#fcitx5-vinput-lite
```

若 Fcitx5 未由 NixOS/Home Manager 或 `fcitx5-with-addons` 包装（例如来自系统仓库，或直接使用未包装的 `pkgs.fcitx5`），请在重启 Fcitx5 前让它能看到 Nix profile：将 `$HOME/.nix-profile/share` 加入 `XDG_DATA_DIRS`，并将 `$HOME/.nix-profile/lib/fcitx5` 与已有的扩展目录一起加入 `FCITX_ADDON_DIRS`。如有需要，请将 `$HOME/.nix-profile` 替换为实际的 profile 路径。目前 nixpkgs 中的包仅提供 Fcitx5 前端。

该包自带 `vinput-daemon.service`，但 NixOS 与 Home Manager 都不会自动启用包内提供的用户单元。请在用户会话中启用它，避免首次录音时因 ASR 冷启动超过 5 秒的 D-Bus 调用超时而失败。

对于非 NixOS 的 profile 安装，请直接通过 profile 创建用户单元链接。这会替换旧版本指向旧 `/nix/store` 路径的链接，并让链接持续跟随 profile 升级，而不是固定在旧的 store 路径上：

```bash
mkdir -p "$HOME/.config/systemd/user"
ln -sfn "$HOME/.nix-profile/share/systemd/user/vinput-daemon.service" \
  "$HOME/.config/systemd/user/vinput-daemon.service"
systemctl --user daemon-reload
systemctl --user enable --now vinput-daemon.service
```

升级软件包后，运行 `systemctl --user daemon-reload` 和 `systemctl --user restart vinput-daemon.service`，以加载新单元并使用新二进制文件重启守护进程。

在 NixOS 上，请通过 `systemd.packages` 显式提供该包的用户单元，重建系统后再启用（若选择 Lite，请将 `fcitx5-vinput` 替换为 `fcitx5-vinput-lite`）：

```nix
systemd.packages = [ pkgs.fcitx5-vinput ];
```

```bash
systemctl --user enable --now vinput-daemon.service
```

Home Manager 用户也可以用声明式配置提供并启用包内单元（若选择 Lite，请将下面片段中的 `fcitx5-vinput` 替换为 `fcitx5-vinput-lite`）：

```nix
systemd.user.packages = [ pkgs.fcitx5-vinput ];

xdg.configFile."systemd/user/default.target.wants/vinput-daemon.service".source =
  "${pkgs.fcitx5-vinput}/share/systemd/user/vinput-daemon.service";
```

### Flatpak（Fcitx5 沙箱扩展）

```bash
flatpak remote-add --if-not-exists xifan https://xifan2333.github.io/flatpak-auto/xifan.flatpakrepo

# 完整版（带本地 sherpa-onnx 离线推理）
flatpak install https://xifan2333.github.io/flatpak-auto/refs/org.fcitx.Fcitx5.Addon.Vinput.flatpakref

# 极简 Lite 版（纯云端 ASR + LLM，零本地 ONNX 运行时）
flatpak install https://xifan2333.github.io/flatpak-auto/refs/org.fcitx.Fcitx5.Addon.Vinput.Lite.flatpakref
```

安装后需要授予额外权限并重启 Fcitx5：

```bash
flatpak override --user --socket=pulseaudio org.fcitx.Fcitx5
flatpak override --user --filesystem=xdg-config/systemd:create org.fcitx.Fcitx5
flatpak override --user --filesystem=xdg-cache org.fcitx.Fcitx5
flatpak kill org.fcitx.Fcitx5
```

### GitHub Releases

从 [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest) 下载对应安装包：

| 安装包 | 适用系统 | 说明 |
|--------|----------|------|
| `*ubuntu24.04_{amd64,arm64}.deb` | Ubuntu 24.04+、Linux Mint 22+ | glibc 2.39+、Qt 6；`fcitx5-vinput` 与 `ibus-vinput`（+ `-lite`） |
| `*debian12_{amd64,arm64}.deb` | Debian 12+ 及基于 Debian 12 的发行版 | glibc 2.36+、Qt 6；`fcitx5-vinput` 与 `ibus-vinput`（+ `-lite`） |
| `*debian11_{amd64,arm64}.deb` | Debian 11、银河麒麟 V10/V11、统信 UOS V20/V25 等基于 glibc 2.31 的发行版 | glibc 2.31+、Qt 5（`>= 5.12`）；`fcitx5-vinput`、`fcitx4-vinput`、`ibus-vinput`（+ `-lite`） |
| `*.rpm` | Fedora 43+、openSUSE Leap 15.6+ | Qt 6；`fcitx5-vinput` 与 `ibus-vinput`（+ `-lite`） |
| `*.pkg.tar.zst` | Arch Linux 及 Arch 系发行版 | Qt 6；`fcitx5-vinput` 与 `ibus-vinput`（+ `-lite`） |
| `*.flatpak` | Flatpak 版 `org.fcitx.Fcitx5` 环境 | Fcitx5 沙箱扩展 |
| `vinput_*_linux_{x86_64,aarch64}_*.tar.gz` | 通用 Linux（`x86_64` / `aarch64`） | 基于 Ubuntu 24.04 基线构建 |

### 最低支持基线与源码构建

- **最低运行基线：** `glibc 2.31+`（`GLIBCXX_3.4.28+`）、`PulseAudio` 或 `pipewire-pulse`（通过 `libpulse` 接入）、`Qt 5.12+` 或 `Qt 6.x`，搭配任意受支持的输入法框架（`Fcitx5 >= 5.0.5`、`Fcitx4` 或 `IBus`）。
- **CMake 构建开关：**
  - `-DVINPUT_BUILD_CORE=ON|OFF` — 构建守护进程、CLI、GUI、数据与翻译（默认 `ON`）
  - `-DVINPUT_ENABLE_LOCAL_ASR=ON|OFF` — 启用本地 `sherpa-onnx` 运行时（默认 `ON`）
  - `-DVINPUT_BUILD_FCITX5_ADDON=ON|OFF` — 构建 Fcitx5 前端（默认 `ON`）
  - `-DVINPUT_BUILD_FCITX4_ADDON=ON|OFF` — 构建 Fcitx4 前端（默认 `OFF`）
  - `-DVINPUT_BUILD_IBUS_FRONTEND=ON|OFF` — 构建 IBus 前端（默认 `OFF`）
  - `-DVINPUT_QT_MAJOR=auto|6|5` — 指定 Qt 版本（默认 `auto`）

```bash
# 完整核心 + 全部三个前端
sudo bash scripts/build-sherpa-onnx.sh
cmake --preset release-clang-mold \
  -DVINPUT_BUILD_FCITX5_ADDON=ON \
  -DVINPUT_BUILD_FCITX4_ADDON=ON \
  -DVINPUT_BUILD_IBUS_FRONTEND=ON
cmake --build --preset release-clang-mold
sudo cmake --install build

# 仅构建 Lite 核心 + IBus 前端
cmake --preset release-clang-mold \
  -DVINPUT_ENABLE_LOCAL_ASR=OFF \
  -DVINPUT_BUILD_FCITX5_ADDON=OFF \
  -DVINPUT_BUILD_IBUS_FRONTEND=ON
cmake --build --preset release-clang-mold
sudo cmake --install build
```

## 快速开始

1. 启用并启动守护进程：

```bash
systemctl --user enable --now vinput-daemon.service
```

2. 打开 **Vinput GUI**（`vinput-gui`）→ **资源 → 模型** → 下载并激活本地 ASR 模型（或配置云端 ASR 服务商）。

3. 启用对应的输入法前端：

### Fcitx5（`fcitx5-vinput`）

```bash
fcitx5 -r
```

Fcitx5 会自动加载 `Vinput` 附加组件，所有快捷键均可在 **Fcitx5 配置 → 附加组件 → Vinput** 中自定义。

### IBus（`ibus-vinput`）

```bash
ibus restart
```

在桌面输入源设置（如 GNOME 设置 → 键盘 → 输入源，或 `ibus-setup`）中添加 **Vinput Voice Input**（`vinput`），需要语音输入时通过桌面快捷键（如 `Super+Space`）切换至该引擎即可使用。

### Fcitx4（`fcitx4-vinput`）

```bash
fcitx -r
```

Fcitx4 会自动加载全局模块 `fcitx-vinput`，在任意 Fcitx4 输入法状态下均可直接按热键触发语音输入，无需切换输入法。

## 按键说明

| 按键 | 默认 | 功能 |
|------|------|------|
| 触发键 | `Alt_R` | 短按（< 200ms）切换录音；长按（>= 200ms）即说即停 |
| 命令键 | `Control_R` | 选中文本后按住，语音指令修改选中内容 |
| 菜单 / 命令面板键 | `Shift_R` | Fcitx5：统一命令面板（`/model`、`/asr`、`/scene`、`/proc`）；Fcitx4 & IBus：场景切换菜单 |

## 文档

ASR 配置、场景与 LLM、CLI 参考和资源仓库贡献规范请查看[文档站点](https://vinput-universe.github.io/zh-cn/)。

## 许可证

[GPL-3.0](LICENSE)

## 贡献者

<a href="https://github.com/vinput-universe/vinput/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=vinput-universe/vinput" />
</a>

## 赞赏

如果这个项目对你有帮助，欢迎赞赏支持。

<img src="https://raw.githubusercontent.com/xifan2333/xifan2333/main/assets/donate.png" alt="赞赏码" width="300" />
