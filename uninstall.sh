#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -x "$HOME/.local/bin/npp" ]]; then
    exec "$HOME/.local/bin/npp" -uninstall
else
    exec "$PROJECT_DIR/src/npp" -uninstall
fi
