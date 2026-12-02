#!/bin/bash
# Installs the GoXLR Devices plug-in and helper from ./build for every
# account on this Mac, then restarts Core Audio. Needs sudo.
#
# GOXLR_DEVICES_BUFFER_FRAMES, if set when running this script, is passed
# to the helper as its IO buffer size (default 256 frames).
set -euo pipefail
source "$(dirname "$0")/common.sh"

[[ -d "$BUILD/$DRIVER_NAME" && -d "$BUILD/$HELPER_NAME" ]] || {
    echo "Build first: cmake -S . -B build && cmake --build build" >&2
    exit 1
}

echo "Installing plug-in to $DRIVER_DST"
"${SUDO[@]}" rm -rf "$DRIVER_DST"
"${SUDO[@]}" cp -R "$BUILD/$DRIVER_NAME" "$DRIVER_DST"
"${SUDO[@]}" chown -R root:wheel "$DRIVER_DST"

echo "Installing helper to $HELPER_DST"
unload_helper
remove_per_user_install
"${SUDO[@]}" mkdir -p "$SUPPORT_DIR"
"${SUDO[@]}" rm -rf "$HELPER_DST"
"${SUDO[@]}" cp -R "$BUILD/$HELPER_NAME" "$HELPER_DST"
"${SUDO[@]}" chown -R root:wheel "$SUPPORT_DIR"

environment=""
if [[ -n "${GOXLR_DEVICES_BUFFER_FRAMES:-}" ]]; then
    environment="	<key>EnvironmentVariables</key>
	<dict>
		<key>GOXLR_DEVICES_BUFFER_FRAMES</key>
		<string>$GOXLR_DEVICES_BUFFER_FRAMES</string>
	</dict>"
fi

"${SUDO[@]}" tee "$AGENT_PLIST" >/dev/null <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>$AGENT_LABEL</string>
	<key>ProgramArguments</key>
	<array>
		<string>$HELPER_DST/Contents/MacOS/GoXLR Devices Helper</string>
	</array>
	<key>LimitLoadToSessionType</key>
	<string>Aqua</string>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<true/>
	<key>ThrottleInterval</key>
	<integer>2</integer>
	<key>ProcessType</key>
	<string>Interactive</string>
$environment
</dict>
</plist>
PLIST
"${SUDO[@]}" chown root:wheel "$AGENT_PLIST"
"${SUDO[@]}" chmod 644 "$AGENT_PLIST"

echo "Restarting Core Audio"
restart_coreaudio
load_helper
echo "Installed. Logs: log stream --predicate 'subsystem == \"$LOG_SUBSYSTEM\"'"
