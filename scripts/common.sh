# Shared by install.sh and uninstall.sh.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"

DRIVER_NAME="GoXLRDevices.driver"
HELPER_NAME="GoXLR Devices Helper.app"
DRIVER_DST="/Library/Audio/Plug-Ins/HAL/$DRIVER_NAME"

# The helper and its LaunchAgent are installed for every account, since
# each logged-in user runs a helper (see README).
SUPPORT_DIR="/Library/Application Support/GoXLRDevices"
HELPER_DST="$SUPPORT_DIR/$HELPER_NAME"

# The helper's bundle ID (GOXLR_DEVICES_ID in CMakeLists.txt, plus ".helper")
# doubles as the LaunchAgent label. Read it from the build, or from the
# installed copy when uninstalling without a build.
helper_plist="$BUILD/$HELPER_NAME/Contents/Info.plist"
[[ -f "$helper_plist" ]] || helper_plist="$HELPER_DST/Contents/Info.plist"
AGENT_LABEL="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$helper_plist")"
LOG_SUBSYSTEM="${AGENT_LABEL%.helper}"
AGENT_PLIST="/Library/LaunchAgents/$AGENT_LABEL.plist"

# Use an askpass program when one is provided (non-interactive installs).
SUDO=(sudo)
[[ -n "${SUDO_ASKPASS:-}" ]] && SUDO=(sudo -A)

# UIDs of users with a GUI session (logged in, active or not).
gui_session_uids() {
    ps -axo uid=,comm= | awk '$2 ~ /\/loginwindow$/ && $1 != 0 {print $1}' | sort -u
}

# Unloads the helper in every GUI session and waits until launchd has
# finished; bootout returns early, and loading the job again too soon fails.
unload_helper() {
    local uid
    for uid in $(gui_session_uids); do
        "${SUDO[@]}" launchctl bootout "gui/$uid/$AGENT_LABEL" 2>/dev/null || true
        for _ in $(seq 50); do
            "${SUDO[@]}" launchctl print "gui/$uid/$AGENT_LABEL" >/dev/null 2>&1 || break
            sleep 0.1
        done
    done
}

# Loads the helper in every GUI session. Sessions that start later load it
# from /Library/LaunchAgents at login.
load_helper() {
    local uid
    for uid in $(gui_session_uids); do
        "${SUDO[@]}" launchctl bootstrap "gui/$uid" "$AGENT_PLIST"
    done
}

# Removes files left by versions that installed the helper per user.
remove_per_user_install() {
    rm -f "$HOME/Library/LaunchAgents/$AGENT_LABEL.plist"
    rm -rf "$HOME/Library/Application Support/GoXLRDevices" "$HOME/Library/Logs/GoXLRDevices"
}

# coreaudiod loads plug-ins only at startup, so installing or removing one
# needs a restart. System Integrity Protection blocks `launchctl kickstart`
# for coreaudiod, so it is asked to quit and launchd starts it again.
#
# AirPlayXPCHelper is restarted first. It adds a coreaudiod interruption
# handler on every coreaudiod restart without removing the old ones, so each
# restart doubles the AirPlay driver registrations that hit the new coreaudiod.
restart_coreaudio() {
    "${SUDO[@]}" killall -9 AirPlayXPCHelper 2>/dev/null || true
    "${SUDO[@]}" killall coreaudiod
}
