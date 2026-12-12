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

check_deps() {
    missing_tools=()
    for cmd in gcc make pkg-config python3 gdbus nautilus; do
        if ! command -v "$cmd" >/dev/null 2>&1; then
            missing_tools+=("$cmd")
        fi
    done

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
    if command -v pkg-config >/dev/null 2>&1; then
        for pkg in "${required_pkgs[@]}"; do
            if ! pkg-config --exists "$pkg" 2>/dev/null; then
                missing_pkgs+=("$pkg")
            fi
        done
    else
        missing_pkgs=("${required_pkgs[@]}")
    fi

    local has_md4c=true
    if [[ ! -f /usr/include/md4c.h ]] && ! pkg-config --exists md4c 2>/dev/null; then
        has_md4c=false
    fi
    if ! ldconfig -p 2>/dev/null | grep -q 'libmd4c\.so' && [[ ! -e /usr/lib/libmd4c.so ]] && [[ ! -e /usr/lib64/libmd4c.so ]]; then
        has_md4c=false
    fi
    if [[ "$has_md4c" == false ]]; then
        missing_pkgs+=("md4c")
    fi
}

install_missing_deps() {
    if command -v pacman >/dev/null 2>&1; then
        sudo pacman -S --needed base-devel pkgconf gtk4 libadwaita poppler-glib nautilus ffmpeg libpulse md4c python
    elif command -v apt-get >/dev/null 2>&1; then
        sudo apt-get update
        sudo apt-get install -y build-essential pkg-config libgtk-4-dev libadwaita-1-dev libpoppler-glib-dev libnautilus-extension-dev libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev libpulse-dev libmd4c-dev python3
    elif command -v dnf >/dev/null 2>&1; then
        sudo dnf install -y gcc make pkgconf-pkg-config gtk4-devel libadwaita-devel poppler-glib-devel nautilus-devel ffmpeg-free-devel pulseaudio-libs-devel md4c-devel python3
    else
        echo "[ERROR] 未识别的包管理器，请手动安装上述缺失依赖后重试。"
        exit 1
    fi
}

echo "[INFO] 正在检查系统依赖..."
check_deps

if ((${#missing_tools[@]} > 0 || ${#missing_pkgs[@]} > 0)); then
    ((${#missing_tools[@]} > 0)) && echo "[WARN] 缺少基础工具: ${missing_tools[*]}"
    ((${#missing_pkgs[@]} > 0)) && echo "[WARN] 缺少开发/运行库: ${missing_pkgs[*]}"

    if [[ "${1:-}" == "--check-only" ]]; then
        exit 1
    fi

    read -r -p "检测到缺少依赖，是否自动安装缺失的系统依赖？[y/N]: " ans_dep </dev/tty
    if [[ "$ans_dep" =~ ^[Yy]$ ]]; then
        install_missing_deps
        check_deps
        if ((${#missing_tools[@]} > 0 || ${#missing_pkgs[@]} > 0)); then
            echo "[ERROR] 仍有未满足的依赖: ${missing_tools[*]} ${missing_pkgs[*]}"
            exit 1
        fi
    else
        echo "已取消安装。"
        exit 1
    fi
fi

echo "[OK] 所有依赖检查通过。"
if [[ "${1:-}" == "--check-only" ]]; then
    exit 0
fi

if [[ "${1:-}" != "-y" && "${1:-}" != "--yes" ]]; then
    read -r -p "是否立即编译并安装 Nautilus Preview Plus？[Y/n]: " ans_inst </dev/tty
    if [[ -n "$ans_inst" && ! "$ans_inst" =~ ^[Yy]$ ]]; then
        echo "已取消安装。"
        exit 0
    fi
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
echo "安装完成，使用愉快. Welcome to Nautilus Preview Plus (npp)"

if [[ ":$PATH:" != *":$BIN_DIR:"* ]]; then
    echo "提示: $BIN_DIR 当前不在 PATH 中，可将 export PATH=\"\$HOME/.local/bin:\$PATH\" 加入 ~/.bashrc 或 ~/.zshrc。"
fi
