# nautilus-preview-plus

给 GNOME Files (Nautilus 43+/51+) 用的窗口内快速预览扩展。

在文件管理器里选中文件按 **`Space`**（或者右键菜单点「快速预览」），预览面板会直接从当前 Nautilus 窗口下边缘滑出，不会单独弹出新窗口乱飞。

整个扩展编译出来是一个 128 KB 左右的 `.so` 文件，Nautilus 启动时只注册一个 D-Bus 名称和右键菜单入口，不预先加载 FFmpeg、Poppler 或 Python，平时几乎不占内存，也不拖慢打开速度。

---

## 界面预览

![界面预览](screenshots/preview.png)

---

## 支持格式

- **图片**：PNG / JPG / WebP / GIF / SVG / AVIF / HEIF 等（自动标注清晰度等级，支持平滑缩放、中键拖动、一键复制）
- **音视频**：MP4 / MKV / WebM / MOV / AVI / MP3 / FLAC / WAV / OGG / Opus / M4A 等（直接复用系统 FFmpeg + PulseAudio 解码播放，无需额外装 GStreamer 插件；已接入 MPRIS2，可与系统状态栏媒体控件/键盘媒体键联动）
- **Markdown**：`libmd4c` 解析渲染，表格原生对齐，按 `Tab` 切源码
- **PDF**：`poppler-glib` 连续滚动，打开自动适应窗口宽度
- **Office / 表格**：`.docx` / `.xlsx` / `.pptx` / `.odt` / `.csv` / `.tsv`
- **代码与纯文本**：常见源码、JSON、YAML、KDL、配置文件等

---

## 依赖说明

编译与运行需要以下系统组件（主流桌面通常已自带大部分）：

- **构建工具**：`gcc`、`make`、`pkg-config`
- **基础与界面**：`nautilus`（`libnautilus-extension-4`）、`gtk4`、`libadwaita-1`
- **文档与媒体**：`poppler-glib`、`md4c`、`ffmpeg`（`libavformat` / `libavcodec` / `libavutil` / `libswscale` / `libswresample`）、`libpulse`（`libpulse-simple`）、`python3`

各发行版安装依赖参考：

```bash
# Arch / CachyOS
sudo pacman -S --needed base-devel pkgconf gtk4 libadwaita poppler-glib nautilus ffmpeg libpulse md4c python

# Debian / Ubuntu
sudo apt install build-essential pkg-config libgtk-4-dev libadwaita-1-dev libpoppler-glib-dev libnautilus-extension-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev libpulse-dev libmd4c-dev python3

# Fedora
sudo dnf install gcc make pkgconf-pkg-config gtk4-devel libadwaita-devel poppler-glib-devel nautilus-devel ffmpeg-free-devel pulseaudio-libs-devel md4c-devel python3
```

---

## 安装、控制与卸载

### 一键安装（curl）
```bash
curl -fsSL https://github.com/StarWhiteIsBusy/nautilus-preview-plus/archive/refs/heads/main.tar.gz -o /tmp/npp.tar.gz
tar -xzf /tmp/npp.tar.gz -C /tmp && bash /tmp/nautilus-preview-plus-main/install.sh
```

### 终端控制命令 `npp`
安装完成后会注册终端命令 `npp`（安装至 `~/.local/bin/npp`）：

```bash
npp               # 显示帮助信息
npp -help         # 显示帮助信息
npp -start        # 启动 / 启用预览插件（运行中则提示 reboot now 并重启生效）
npp -stop         # 关闭 / 禁用预览插件（已关闭则提示 already closed）
npp -uninstall    # 卸载插件（保留所有系统共用组件）
```

- 所有安装、启动、关闭、卸载操作均带有动态进度条，并在下方实时显示当前修改的文件路径。
- 若输入无效参数，会提示：`no code there, press  npp -help for help`。

### 本地源码安装与卸载
```bash
# 安装（会自动检查依赖并编译安装）
bash install.sh

# 只检查依赖，不安装
bash install.sh --check-only

# 卸载（只删插件本身，不会动任何系统共用库）
bash uninstall.sh
```

---

## 快捷键

| 操作 | 作用 |
| :--- | :--- |
| `Space` / `Esc` | 打开 / 关闭预览 |
| `←` / `→` | 切换同目录上一个 / 下一个文件 |
| 标题栏滚轮 | 在标题栏区域滚动直接切上下文件 |
| `Ctrl + 滚轮` | 围绕鼠标指针平滑放大 / 缩小（图片、视频、PDF） |
| 鼠标中键按住拖动 | 平移放大后的画面 |
| `+` / `-` / `0` | 常规缩放与适应窗口 |
| `Tab` | Markdown 渲染视图 / 源码视图切换 |
| `K` / `P` | 音视频播放 / 暂停 |
| `L` / `M` | 循环播放 / 静音 |
| `[` / `]` | 快退 / 快进 5 秒 |
| `Enter` | 用系统默认应用打开当前文件 |
