#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SO_NAME="libnautilus-quickview.so"
EXT_DIR="/usr/lib/nautilus/extensions-4"
DBUS_DIR="$HOME/.local/share/dbus-1/services"
DBUS_SERVICE="$DBUS_DIR/org.gnome.NautilusPreviewer.service"
BIN_DIR="$HOME/.local/bin"
CFG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/nautilus-preview-plus"

_pb_init=false
show_progress() {
    local pct="$1"
    local file="$2"
    local width=28
    local filled=$(( pct * width / 100 ))
    local empty=$(( width - filled ))
    local bar=""
    local i
    for ((i = 0; i < filled; i++)); do bar+="█"; done
    for ((i = 0; i < empty; i++)); do bar+="░"; done

    if [[ -t 1 ]]; then
        if [[ "$_pb_init" == true ]]; then
            printf "\033[2A"
        fi
        _pb_init=true
        printf "\r\033[K[%s] %3d%%\n" "$bar" "$pct"
        printf "\r\033[K当前文件: %s\n" "$file"
    else
        printf "[%s] %3d%% - %s\n" "$bar" "$pct" "$file"
    fi
}

# 1. Check build tools
missing_tools=()
for cmd in gcc make pkg-config python3 gdbus nautilus; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        missing_tools+=("$cmd")
    fi
done
if ((${#missing_tools[@]} > 0)); then
    echo "[ERROR] 缺少基础命令/工具: ${missing_tools[*]}"
    echo "参考安装命令 (Arch/CachyOS): sudo pacman -S --needed base-devel pkgconf python nautilus"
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

if [[ "${1:-}" == "--check-only" ]]; then
    echo "[OK] 所有依赖检查通过。"
    exit 0
fi

sudo -v

show_progress 15 "$PROJECT_DIR/Makefile"
make -C "$PROJECT_DIR" clean >/dev/null 2>&1 || true
make -C "$PROJECT_DIR" >/dev/null

if [[ ! -d "$EXT_DIR" ]]; then
    if [[ -d /usr/lib64/nautilus/extensions-4 ]]; then
        EXT_DIR="/usr/lib64/nautilus/extensions-4"
    else
        sudo mkdir -p "$EXT_DIR"
    fi
fi

show_progress 45 "$EXT_DIR/$SO_NAME"
sudo install -m 755 "$PROJECT_DIR/$SO_NAME" "$EXT_DIR/$SO_NAME"

show_progress 65 "$BIN_DIR/npp"
mkdir -p "$BIN_DIR" "$CFG_DIR"
rm -f "$CFG_DIR/disabled"
install -m 755 "$PROJECT_DIR/src/npp" "$BIN_DIR/npp"

show_progress 80 "$DBUS_SERVICE"
mkdir -p "$DBUS_DIR"
cat > "$DBUS_SERVICE" <<'EOF'
[D-BUS Service]
Name=org.gnome.NautilusPreviewer
Exec=/usr/bin/true
EOF
pkill -f '^python3 .*nautilus-quickview' 2>/dev/null || true
gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
    --method org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true

show_progress 95 "/usr/bin/nautilus (重启应用)"
nautilus -q >/dev/null 2>&1 || true

show_progress 100 "$BIN_DIR/npp"
echo "succeed"

if [[ ":$PATH:" != *":$BIN_DIR:"* ]]; then
    echo "提示: $BIN_DIR 当前不在 PATH 中，可将 export PATH=\"\$HOME/.local/bin:\$PATH\" 加入 ~/.bashrc 或 ~/.zshrc。"
fi
