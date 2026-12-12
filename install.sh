#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SO_NAME="libnautilus-quickview.so"
EXT_DIR="/usr/lib/nautilus/extensions-4"
DBUS_DIR="$HOME/.local/share/dbus-1/services"
DBUS_SERVICE="$DBUS_DIR/org.gnome.NautilusPreviewer.service"

# 1. Check build tools
missing_tools=()
for cmd in gcc make pkg-config python3 gdbus nautilus; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        missing_tools+=("$cmd")
    fi
done

if ((${#missing_tools[@]} > 0)); then
    echo "[ERROR] 缺少基础命令/工具: ${missing_tools[*]}"
    echo "请先安装后再运行安装脚本，例如 (Arch/CachyOS):"
    echo "  sudo pacman -S --needed base-devel pkgconf python nautilus"
    exit 1
fi

# 2. Check pkg-config libraries
required_pkgs=(
    gtk4
    libadwaita-1
    poppler-glib
    libnautilus-extension-4
    libavformat
    libavcodec
    libavutil
    libswscale
    libswresample
    libpulse-simple
)
missing_pkgs=()
for pkg in "${required_pkgs[@]}"; do
    if ! pkg-config --exists "$pkg" 2>/dev/null; then
        missing_pkgs+=("$pkg")
    fi
done

# 3. Check md4c header & library
has_md4c=true
if [[ ! -f /usr/include/md4c.h ]] && ! pkg-config --exists md4c 2>/dev/null; then
    has_md4c=false
fi
if ! ldconfig -p 2>/dev/null | grep -q 'libmd4c\.so' && [[ ! -e /usr/lib/libmd4c.so ]] && [[ ! -e /usr/lib64/libmd4c.so ]]; then
    has_md4c=false
fi
if [[ "$has_md4c" == false ]]; then
    missing_pkgs+=("md4c")
fi

if ((${#missing_pkgs[@]} > 0)); then
    echo "[ERROR] 缺少以下编译/运行依赖库: ${missing_pkgs[*]}"
    echo ""
    echo "参考安装命令："
    echo "  Arch / CachyOS:  sudo pacman -S --needed gtk4 libadwaita poppler-glib nautilus ffmpeg libpulse md4c"
    echo "  Debian / Ubuntu: sudo apt install libgtk-4-dev libadwaita-1-dev libpoppler-glib-dev libnautilus-extension-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev libpulse-dev libmd4c-dev"
    echo "  Fedora:          sudo dnf install gtk4-devel libadwaita-devel poppler-glib-devel nautilus-devel ffmpeg-free-devel pulseaudio-libs-devel md4c-devel"
    exit 1
fi

echo "[OK] 所有依赖检查通过。"

# Support --check-only mode for dry-run verification
if [[ "${1:-}" == "--check-only" ]]; then
    exit 0
fi

# 4. Build shared library
echo "[INFO] 正在编译 $SO_NAME ..."
make -C "$PROJECT_DIR" clean >/dev/null 2>&1 || true
make -C "$PROJECT_DIR"

# 5. Install extension to Nautilus extensions-4 directory
if [[ ! -d "$EXT_DIR" ]]; then
    if [[ -d /usr/lib64/nautilus/extensions-4 ]]; then
        EXT_DIR="/usr/lib64/nautilus/extensions-4"
    else
        sudo mkdir -p "$EXT_DIR"
    fi
fi

echo "[INFO] 安装扩展到 $EXT_DIR/$SO_NAME (需要 sudo 权限)..."
sudo install -m 755 "$PROJECT_DIR/$SO_NAME" "$EXT_DIR/$SO_NAME"

# 6. Register D-Bus activatable placeholder so Nautilus enables Space shortcut
mkdir -p "$DBUS_DIR"
cat > "$DBUS_SERVICE" <<'EOF'
[D-BUS Service]
Name=org.gnome.NautilusPreviewer
Exec=/usr/bin/true
EOF

# Stop any leftover standalone Python previewer if present
pkill -f '^python3 .*nautilus-quickview' 2>/dev/null || true

gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true

# 7. Restart Nautilus to load the extension
nautilus -q >/dev/null 2>&1 || true

echo ""
echo "[DONE] Nautilus Preview Plus 安装完成！"
echo "请重新打开 Nautilus，选中任意文件按 Space 或右键选择「快速预览 (QuickView)」即可使用。"
