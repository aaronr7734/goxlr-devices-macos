# GoXLR Devices for macOS

GoXLR Devices gives each of a full-size GoXLR's channels its own audio device on macOS. There are five to play into (System, Game, Chat, Music and Sample) and three to record from (Broadcast-Mix, Chat Mic and Sampler). Each one has the same two channels the GoXLR uses for it, and the audio passes through untouched.

The devices appear when the GoXLR is plugged in and disappear when it's unplugged, so apps switch to another device just as they would for any USB interface.

You need an Apple Silicon Mac running macOS 13 or later, Xcode's command-line tools, CMake, and a full-size GoXLR set to 48 kHz. The GoXLR Mini isn't supported. If you use the GoXLR Utility, turn off its macOS aggregate devices setting, or you'll end up with two sets of per-channel devices.

## How it works

There are two parts.

`GoXLRDevices.driver` is an audio server plug-in built with [libASPL](https://github.com/gavv/libASPL). It creates the eight devices and a hidden bridge device with 10 inputs and 6 outputs. All of them run on one shared clock, which lets the plug-in pass audio between them through ring buffers indexed by sample time.

`GoXLR Devices Helper.app` runs as a LaunchAgent. When the GoXLR and the bridge are both present, it joins them in a private aggregate device clocked by the GoXLR and copies audio across: bridge inputs 1 to 10 go to GoXLR outputs 1 to 10, and GoXLR inputs 1 to 6 go to bridge outputs 1 to 6.

The helper finds the GoXLR by its name, manufacturer and channel count. It can't use the device's UID, because that changes with the USB port.

The GoXLR's clock and the Mac's never run at exactly the same rate (on the unit this was built with, they differ by about 15 ppm). So four times a second the helper reads the GoXLR's timeline from the aggregate and sends it to the plug-in through a custom property on the bridge. The timeline is a sample time, the host time it happened at, and the GoXLR's rate. The plug-in runs every device's clock on that timeline, which means the aggregate has no drift to correct and nothing gets resampled.

coreaudiod and the plug-in are shared by every account on the Mac, but each logged-in user runs their own helper. Only the helper belonging to the user at the console drives the GoXLR, so with fast user switching one helper stops and the other takes over. A helper also waits if the bridge is still running for someone else's.

The plug-in shows the devices while the bridge is running. When the helper reports that the GoXLR is gone, the plug-in removes them straight away. If the bridge stops for any other reason, usually a helper restart, it waits two seconds first so the devices don't flicker.

## Build and install

```sh
git submodule update --init
cmake -S . -B build -DCODESIGN_ID="Developer ID Application: <name> (<team>)"
cmake --build build
scripts/install.sh
```

Every identifier starts with `GOXLR_DEVICES_ID`, which is set in `CMakeLists.txt` and defaults to `org.goxlr-devices`.

`CODESIGN_ID` defaults to `-` for ad-hoc signing. That's enough for a build you made on the same Mac (notarization only applies to downloaded files), but macOS will treat every rebuild as a new app and ask for microphone permission again. Signing with a Developer ID avoids that.

`install.sh` needs sudo. It:

1. copies the plug-in to `/Library/Audio/Plug-Ins/HAL`
2. installs the helper in `/Library/Application Support/GoXLRDevices`
3. writes `/Library/LaunchAgents/org.goxlr-devices.helper.plist`, so every account starts the helper at login
4. restarts Core Audio and starts the helper in any session that's already logged in

Core Audio has to restart because coreaudiod only loads plug-ins when it starts, and System Integrity Protection blocks `launchctl kickstart` for it. The script asks coreaudiod to quit and launchd starts it again, which interrupts audio for a second or two. It restarts AirPlayXPCHelper first: AirPlayXPCHelper adds a coreaudiod interruption handler every time coreaudiod restarts and never removes the old ones, so each restart would otherwise double its driver registrations.

The first time the helper runs in an account, it asks for microphone permission before it starts any audio. If coreaudiod raised that prompt itself, it would do so from inside its IO path and could stall until it was restarted.

`scripts/uninstall.sh` removes everything and restarts Core Audio.

## Diagnostics

```sh
log stream --predicate 'subsystem == "org.goxlr-devices"'
build/probe info                           # bridge, clock lock and devices
build/probe record <uid> <secs> <file>     # raw interleaved float32 capture
build/probe tone <uid> <secs> <hz> <dbfs>  # sine on every output channel
```

The helper uses a 256-frame IO buffer. To change it, set the variable when you install, for example `GOXLR_DEVICES_BUFFER_FRAMES=128 scripts/install.sh`, and the installer writes it into the LaunchAgent.

## Layout

- `driver/` is the plug-in.
- `helper/` is the helper.
- `tools/probe.cpp` is the diagnostic tool.
- `common/Protocol.h` has the identifiers and property formats all three share.
- `common/HAL.h` has Core Audio helpers used by the helper and the probe.

## License

MIT, see [LICENSE](LICENSE). The plug-in links [libASPL](https://github.com/gavv/libASPL), which is MIT licensed and includes Apple sample code under Apple's own license (see the `LICENSE` files in `third_party/libASPL`). If you distribute built binaries, include those notices.
