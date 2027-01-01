# Architecture

BloodVNC is one app, both server and client, written in [Blood](https://github.com/anomalyco/blood) **0.0.25** (pinned). Blood holds the protocol, security logic, sessions, app logic and UI. A thin native library per platform does only what needs the operating system: capture, codecs, windows, input, tray. `native/include/bloodvnc.h` is the whole boundary.

## Processes

One program, three roles. Each role loads only what it uses.

| Command | Role |
|---|---|
| `bloodvnc` | The app window: connect, pair, share. Closing it leaves the tray. |
| `bloodvnc host` | Tray and server. Asleep unless someone is connected. |
| `bloodvnc view ADDRESS [--workspace N] [--monitor ID] [--size WxH]` | One remote screen in one native window. |

The app window starts `view` as a separate process, so a decoder fault can't take down the app, and each view owns its main thread (macOS needs that). The app talks to the local host over the same encrypted protocol on loopback, using this device's own key.

## Layout

| Path | What | Owner |
|---|---|---|
| `workspace.blood` | toolchain pin, grants | Core |
| `src/core` | package `bloodvnc.core`: native bindings, crypto, transport, host and viewer loops, `api.blood` for the UI | Core |
| `src/ui` | package `bloodvnc.ui`: the app window | App UI |
| `src/app` | package `bloodvnc`: `main`, picks a role | Core |
| `src/host/hyprland`, `src/platform/*` | platform logic in Blood | platform owners |
| `native/include` | the C ABI | Core |
| `native/linux-hyprland`, `native/linux`, `native/macos`, `native/windows` | implementations | platform owners |
| `native/stub` | builds everywhere, does nothing real; for tests | Core |
| `third_party/libsodium` | fetched and checksum-checked by `tools/deps.sh`, not committed | Core |

## Native library

`native/<platform>/build.sh` writes `build/native/libbvnative.a` (`bvnative.lib` on Windows) from the repo root. Rules are at the top of the header. Extra system libraries go in the platform's `Link` in `src/core/package.blood`: ask Core. Prefer loading them at run time.

On Linux one library covers everything: `native/linux/build.sh` builds the common parts and includes `native/linux-hyprland`. `bv_host_*` is a dispatcher in `native/linux` that picks Hyprland, another Wayland compositor or X11 at run time. Each backend exports the same functions with a prefix: `bv_hypr_host_*`, `bv_x11_host_*`, `bv_portal_host_*`. The shared encoder and decoder live in `native/linux/codec`, with their own header `bv_codec.h`; Blood never sees it.

Capture and encode are one call, as are decode and present, so pixels stay on the GPU.

## Session list

`bv_host_sessions` returns:

```json
{"backend":"hyprland","state":"ready",
 "monitors":[{"id":0,"name":"DP-1","x":0,"y":0,"width":2560,"height":1440,"scale":1.0,"transform":0,"refresh":144,"primary":true}],
 "workspaces":[{"id":5,"name":"5","monitor":0,"visible":false,"windows":2,"title":"Editor"}]}
```

`state` is `ready`, `locked`, `login` or `asleep`. `width` and `height` are what a person sees, after rotation. Leave `workspaces` empty where the system has none.

## What a host can do

After each new stream the host sends `MSG_FEATURES`, a 32-bit mask, and again whenever it changes, such as on a lock screen. A host that never sends it (v0.0.5 and older) has none of them. Only after hearing it does a viewer send the newer messages:

| Message | Body |
|---|---|
| `MSG_FEATURES` 19, host to viewer | `u32` mask; bit 0: relative mouse. Ignore unknown bits and extra bytes. |
| `MSG_INPUT_FLAGS` 20, viewer to host | like `MSG_INPUT`, plus a `u32` of flags per event; bit 0: `BV_IN_NO_POS` |
| `MSG_CAPTURED` 21, viewer to host | one byte, 1 while the viewer holds its mouse |

Relative moves are added up, never dropped. The viewer frees a captured mouse after 2 seconds without a word from the host, and the host lets go of every key and button after 2 seconds without a word from a captured viewer.

## Latency rules

1. Nothing queues frames. `bv_host_stream_next` captures the newest picture when it's called, and the host calls it again only when the network has room.
2. Encoders use no B-frames, no lookahead and one frame in flight.
3. The viewer presents a frame as soon as it's decoded, and skips any that's already old.
4. Lost video is never resent late. The client reports the last good frame, and the host encodes the next one against it, or sends a key frame.
5. The pointer is drawn by the client. Its position doesn't wait for video.
6. An unchanged screen sends nothing.

## Video formats

The viewer says what it can decode, and the host picks the first of AV1, HEVC and H.264 that both ends handle in hardware. AV1 takes part only when it is turned on at both ends. H.264 can also be made on the CPU.

- **AV1 is off by default.** `bloodvnc av1 share on` allows it on the computer that shares, `bloodvnc av1 view on` on the one that views, and `bloodvnc av1` shows both settings. They are kept in the data folder as `av1.share` and `av1.view`, and count from the next connection. The optional Windows service has a data folder of its own and doesn't take this setting over, so it shares without AV1.
- With it off, a viewer never asks for AV1, doesn't try its GPU with it, and refuses AV1 pictures a host sends anyway. A host removes AV1 from what a viewer asks for before it picks an encoder. Both checks are in `src/core`, so they hold on every platform.
- **AV1 encoding in hardware is untested.** It is written for VA-API and NVENC on Linux and for Media Foundation on Windows, but it hasn't run on a GPU that can do it. `tools/av1-check` tests one. A release never makes AV1 on the CPU. macOS offers no AV1 encoder.
- With AV1 on, a viewer offers it only after its GPU has decoded a test picture at once. It never decodes AV1 on the CPU.
- When AV1 fails on the host, the same picture goes out as a key frame in HEVC or H.264. When it fails three times on the viewer, the viewer asks again without AV1. The session carries on either way. That covers AV1 that fails. Falling back when AV1 is only slow or looks bad has not been shown to work.
- Versions that don't know AV1 never ask for it, so they are never sent it.

## Security

See `docs/SECURITY.md`. In short: Noise XX over libsodium primitives, one-time pairing codes, device keys, no unauthenticated screen data, and listening only on private and Tailscale addresses by default.

## Building

See [BUILDING.md](BUILDING.md).
