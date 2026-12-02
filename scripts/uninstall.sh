#!/bin/bash
# Removes the GoXLR Devices plug-in and helper, then restarts Core Audio.
set -euo pipefail
source "$(dirname "$0")/common.sh"

unload_helper
remove_per_user_install
"${SUDO[@]}" rm -f "$AGENT_PLIST"
"${SUDO[@]}" rm -rf "$SUPPORT_DIR"
"${SUDO[@]}" rm -rf "$DRIVER_DST"
restart_coreaudio
echo "Uninstalled."
