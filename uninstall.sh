#!/usr/bin/env bash
set -euo pipefail

SO_NAME="libnautilus-quickview.so"
DBUS_SERVICE="$HOME/.local/share/dbus-1/services/org.gnome.NautilusPreviewer.service"
OLD_DESKTOP="$HOME/.local/share/applications/nautilus-quickview.desktop"
OLD_BIN="$HOME/.local/bin/nautilus-quickview"

echo "[INFO] 开始卸载 Nautilus Preview Plus（不会删除任何系统共用依赖库）..."

# 1. Remove only our Nautilus extension binary
for dir in /usr/lib/nautilus/extensions-4 /usr/lib64/nautilus/extensions-4; do
    if [[ -f "$dir/$SO_NAME" ]]; then
        echo "[INFO] 移除扩展文件: $dir/$SO_NAME (需要 sudo 权限)"
        sudo rm -f "$dir/$SO_NAME"
    fi
done

# 2. Remove D-Bus service file only if it was created by this plugin
if [[ -f "$DBUS_SERVICE" ]] && grep -qE 'Exec=(/usr/bin/true|.*nautilus-quickview)' "$DBUS_SERVICE"; then
    echo "[INFO] 移除插件 D-Bus 注册: $DBUS_SERVICE"
    rm -f "$DBUS_SERVICE"
fi

# 3. Clean up optional legacy launcher/desktop entries if present
if [[ -L "$OLD_BIN" || -f "$OLD_BIN" ]]; then
    echo "[INFO] 移除旧版启动器: $OLD_BIN"
    rm -f "$OLD_BIN"
fi
if [[ -f "$OLD_DESKTOP" ]]; then
    echo "[INFO] 移除旧版桌面入口: $OLD_DESKTOP"
    rm -f "$OLD_DESKTOP"
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database "$HOME/.local/share/applications" >/dev/null 2>&1 || true
    fi
fi

# 4. Reload D-Bus and restart Nautilus
if command -v gdbus >/dev/null 2>&1; then
    gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
        --method org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true
fi
if command -v nautilus >/dev/null 2>&1; then
    nautilus -q >/dev/null 2>&1 || true
fi

echo "[DONE] 卸载完成。所有系统共用组件（GTK4 / Libadwaita / Poppler / FFmpeg / PulseAudio / md4c / Python3）均已完整保留。"
