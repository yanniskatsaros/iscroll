# iscroll

A small macOS daemon written in C and built with Zig. It inverts vertical mouse wheel scrolling while leaving trackpad natural scrolling alone.

Keep Natural Scrolling turned on in macOS System Settings. `iscroll` watches scroll wheel events through `CGEventTap` and flips vertical deltas for external mice (both standard notched wheels and smooth-scrolling drivers like Logi Options+) without touching trackpad gestures or horizontal scrolling.

## Build and install

Requires Zig `0.18.0-dev` (or newer) and macOS Command Line Tools.

```sh
make install   # ReleaseSafe build -> ~/.local/bin/iscroll (opens Accessibility settings if needed)
make dev       # Debug build -> ./zig-out/bin/iscroll
make release   # ReleaseSafe build -> ./zig-out/bin/iscroll
make uninstall # Unload LaunchAgent and remove ~/.local/bin/iscroll
make clean     # Remove zig-out/ and .zig-cache/
```

To install somewhere else, pass `PREFIX`: `make install PREFIX=/usr/local`.

## First-time setup

1. Run `make install`. It installs `~/.local/bin/iscroll` and opens System Settings > Privacy & Security > Accessibility if the daemon cannot start yet.
2. Click `+`, press `Cmd+Shift+.` to show hidden folders (or `Cmd+Shift+G` and enter `~/.local/bin`), select `iscroll`, and turn it on.
3. Start the background daemon:
   ```sh
   iscroll on
   ```

Rebuilding via `make install` changes the binary's ad-hoc code signature, which can make macOS revoke its Accessibility grant. If `iscroll on` fails after a rebuild, remove the old `iscroll` entry in Accessibility with `-`, add `~/.local/bin/iscroll` again, and run `iscroll on`.

## Usage

```sh
iscroll on          # Write & load LaunchAgent (starts at login)
iscroll off         # Unload LaunchAgent (nothing running in background)
iscroll status      # Show daemon state and PID
iscroll run         # Run the event tap in the foreground
iscroll uninstall   # Unload and delete ~/Library/LaunchAgents/com.local.iscroll.plist
```

## How it works

All application code lives in `src/main.c`. `build.zig` compiles it as a pure-C11 Zig module (`-Wall -Wextra -Werror -Wpedantic`) linked against `CoreGraphics`, `CoreFoundation`, and `ApplicationServices`.

### Scroll filtering and inversion

`cmd_run` registers a `CGEventTap` on `kCGSessionEventTap` for `kCGEventScrollWheel` only, so mouse moves, clicks, and keystrokes never wake the process.

Trackpad gestures always set a non-zero `kCGScrollWheelEventScrollPhase` or `kCGScrollWheelEventMomentumPhase`. Standard mouse wheels and smooth-scrolling drivers like Logi Options+ emit events where both phases are `0`. When both are `0`, `scroll_callback` reads all three vertical delta fields first, skips pure horizontal events, and writes the negated values back in order: `DeltaAxis1`, then `PointDeltaAxis1`, then `FixedPtDeltaAxis1` last so CoreGraphics keeps sub-pixel smooth-scroll precision. Integer fields use 32-bit saturating negation (`safe_negate_i32_field`) to avoid `-INT64_MIN` / `INT32_MIN` overflow traps under `ReleaseSafe`.

### LaunchAgent and macOS quirks

The LaunchAgent plist is written atomically to `~/Library/LaunchAgents/com.local.iscroll.plist` under label `com.local.iscroll`, with `LimitLoadToSessionType = Aqua`, `ProcessType = Interactive`, and `KeepAlive.SuccessfulExit = false`.

- `cmd_run` checks `AXIsProcessTrusted()` before calling `CGEventTapCreate()` and exits `0` when untrusted. Calling `CGEventTapCreate()` without trust under `launchd` causes macOS to re-add the binary to Accessibility and pop up the permission dialog repeatedly. Exiting `0` stops `launchd` from respawning it.
- `cmd_on` and `cmd_status` check live `launchd` state (`launchctl print gui/<uid>/com.local.iscroll`) rather than calling `AXIsProcessTrusted()` from the shell. In a terminal, macOS checks TCC against the terminal app (the responsible process) instead of `~/.local/bin/iscroll`, which gives false positives when the terminal has Accessibility permission.
- Calls to `/bin/launchctl` use `posix_spawn()` rather than `fork()` because forking after CoreFoundation or ApplicationServices initialization can deadlock on macOS.
- Shutdown relies on default `SIGINT`/`SIGTERM` termination instead of calling `CFRunLoopStop()` from a signal handler, which is not async-signal-safe and can deadlock CoreFoundation's run-loop lock.
- `cmd_run` takes a non-blocking `flock()` on `$TMPDIR/iscroll.<uid>.lock` so two instances cannot run at once and cancel each other out.
- If macOS disables the tap (`kCGEventTapDisabledByTimeout` or `kCGEventTapDisabledByUserInput`), the callback checks `CFMachPortIsValid` and `AXIsProcessTrusted()` before re-enabling. If `CFRunLoopRun()` returns unexpectedly (for example after a WindowServer restart), `cmd_run` exits `1` so `launchd` restarts it.

## Troubleshooting

- Check daemon state: `iscroll status` or `launchctl print gui/$(id -u)/com.local.iscroll`.
- Test in the foreground: `iscroll off && iscroll run`.
- Clean reset after a rebuild or stuck permission: `make uninstall`, remove `iscroll` in System Settings > Privacy & Security > Accessibility with `-`, then run `make install`.

## TODO

- [ ] Support Apple Magic Mouse (it emits continuous scroll events with trackpad-like scroll/momentum phases, so separating it from the built-in trackpad requires matching the source HID device).
