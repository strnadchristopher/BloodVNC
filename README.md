<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/header-dark.svg">
    <img src="docs/brand/header-light.svg" alt="BloodVNC" width="480">
  </picture>
</p>

<p align="center">
  <a href="https://ko-fi.com/strnadchristopher">Support BloodVNC on Ko-fi</a>
</p>

Open your other computer's screen in a window and use it from here. BloodVNC connects straight to it over your own network or Tailscale, with no account and no server in between.

**BloodVNC is not affiliated with RealVNC and doesn't speak the VNC protocol (RFB).** It won't work with VNC clients or servers. You need BloodVNC on both computers.

> **BloodVNC is experimental.** Use it only on a private network or Tailscale, between computers you trust. Its security has had no independent audit. While you're connected, text you copy on either computer is shared with the other.

## What it does

- **On Hyprland, opens a single workspace,** even one no monitor is showing.
- **Uses the GPU** to encode and decode video where it can, and the CPU where it can't.
- **Keeps the picture current.** On a slow network it makes pictures smaller instead of falling behind.
- **Shares the keyboard, mouse and clipboard text,** and reconnects by itself after a dropped connection.
- **Goes full screen, or captures the mouse,** from a small bar at the top of the picture. Ctrl+Alt+Shift+Z captures the mouse and lets it go again.
- **Pairs once,** with an 8-digit code that lasts two minutes. If the other computer's key ever changes, it refuses to connect.

It doesn't carry sound, copy files or connect through a relay.

## What works where

| | View from it | Share it |
|---|---|---|
| **Linux, GNOME 48** | Yes. GNOME asks once about shortcuts | Yes. Someone must allow it at that computer the first time |
| **Linux, KDE** | Not tested | Yes. Someone must allow it at that computer the first time |
| **Linux, Hyprland** | Not tested | Yes, no permission prompt |
| **Linux, Sway and labwc** | Yes | Yes on Sway 1.11 or labwc 0.9, or newer, with no permission prompt. Older versions can't share, including Debian 13's Sway 1.10 |
| **Linux, X11** | Yes | Yes |
| **Windows 11** | Yes, tested in a virtual machine | Tested in a virtual machine only |
| **macOS** | Not in this release | Not in this release |

Good to know:

- **GNOME:** also switch on "Allow Remote Interaction" in the prompt. Characters your keyboard layout has no key for won't type.
- **KDE:** nobody has clicked through KDE's own permission prompt with BloodVNC yet. We granted it by command in our test.
- **Graphics cards:** tested on AMD, on Linux. **Intel, NVIDIA and any graphics card on Windows are not tested.** Without a usable GPU, the CPU does the video work.
- **Tray icon on Linux:** only tested with Waybar. GNOME needs an extension to show one.
- **Games:** mouse look works in the one game we tried, Luanti, viewed from Linux and from Windows 11 in a virtual machine. Both ends were on one computer each time. Other games, Alt+Tab in a game and playing over a network are not tested.
- **Knowing someone is connected:** Sway, labwc and X11 show a sign at the top of the screen. Hyprland shows a notice for six seconds when someone connects, and nothing after that unless you have a tray.

## Try it

Get the files from [Releases](https://github.com/strnadchristopher/BloodVNC/releases).

- **Windows:** unzip, keep the files together and open `bloodvnc-window.exe`. See the Windows warning below.
- **Linux:** install the `.deb` or Arch package, or unpack the `.tar.gz` and run `./install.sh`, which needs no sudo. You need a 64-bit Intel or AMD processor and glibc 2.35 or newer: Ubuntu 22.04, Mint 21, Debian 12, or anything later. For a Raspberry Pi or another 64-bit ARM computer, see below. Ubuntu 20.04, Debian 11, and RHEL, Alma and Rocky 9 are too old.
  - **Debian, Ubuntu, Mint:** in the folder you downloaded to, run `sudo apt install ./bloodvnc_*_amd64.deb`.
  - **Arch:** run `sudo pacman -U ./bloodvnc-*-x86_64.pkg.tar.zst`. If pacman asks which `vulkan-driver` to install, pick the one for your graphics card. The default is NVIDIA's, a large download.
  - **`.tar.gz`:** if the installer says `~/.local/bin` isn't on your PATH, use the full path it prints, or sign out and in again. The app window also needs a Vulkan driver, which this archive doesn't install: `mesa-vulkan-drivers` on Debian and Ubuntu.
  - **To check a download,** put `SHA256SUMS` in the same folder and run `sha256sum -c --ignore-missing SHA256SUMS`. It should say OK.
- **Raspberry Pi and other 64-bit ARM Linux (experimental):** install the file ending in `_arm64.deb`, or unpack the one ending in `-linux-aarch64.tar.gz`. It needs the 64-bit Raspberry Pi OS, version 12 or newer; the 32-bit one won't run it. Tested on Raspberry Pi OS 13 in a virtual machine, **not yet on a real Raspberry Pi**. BloodVNC doesn't use the Pi's video hardware, so the processor does the video work, and we don't know yet how fast that is.

**The Windows warning.** The programs aren't signed, so SmartScreen says "Windows protected your PC" and "Unknown publisher". That means Windows can't tell who made the file. Only continue if you downloaded it from this repository and its checksum matches `SHA256SUMS` on the release page. In PowerShell, `Get-FileHash ~\Downloads\FILE.zip` prints the checksum. Then choose **More info**, **Run anyway**. On a work computer, ask IT first.

**1. On the computer you want to see,** open the BloodVNC window and switch on **Share this computer**. It shows the address and the code. If Windows Firewall asks about `bloodvnc`, choose **Allow**, but only on a network you trust, such as your home network. Don't share on public Wi-Fi. Windows needs an administrator to allow it.

Or use a terminal:

```sh
bloodvnc host    # share this computer; leave it running
bloodvnc code    # in a second terminal: make a pairing code
```

A code works for one try. If you mistype it, run `bloodvnc code` again.

On Windows, open PowerShell in the unzipped folder and type `.\bloodvnc` instead of `bloodvnc`, here and in step 2.

To find this computer's address on Linux, run `hostname -I`; it's usually the first one. If that command is missing, use `ip -4 addr`. With Tailscale, use `tailscale ip -4`.

**2. On the computer in front of you,** open the BloodVNC window, type the other computer's address, then the code. Or use a terminal:

```sh
bloodvnc pair ADDRESS CODE
bloodvnc view ADDRESS                  # its screen
bloodvnc list ADDRESS                  # its monitors and workspaces, each with an "id"
bloodvnc view ADDRESS --monitor ID     # one monitor, by its id from the list
bloodvnc view ADDRESS --workspace 5    # Hyprland
```

AV1 video is coming in the next release; 0.0.15 doesn't have it. It will be off by default. To try it then, run `bloodvnc av1 share on` on the shared computer and `bloodvnc av1 view on` on the other. It's used only when both graphics cards can handle it. **Making AV1 on a graphics card is untested.** If AV1 stops working, BloodVNC goes back to HEVC or H.264, but we haven't shown that it does so when AV1 is only slow or looks bad.

If there's no answer, allow port 47820, TCP and UDP, through the firewall on the shared computer. Without UDP it uses TCP. BloodVNC refuses connections from public internet addresses.

## How fast is it?

**These results are from version 0.0.5, an earlier test build, not the current release.** They leave out the network, your monitor and input delay. Both ends ran on one laptop: Ryzen 5 7520U, built-in Radeon graphics, 1920x1080, Linux with Sway.

| On screen | Pictures a second | Capture to viewer window, average | Slowest picture | CPU, sharing / viewing |
|---|---|---|---|---|
| Scrolling text | 57 | 9.5 ms | 33 ms | 4.4% / 6.9% of one core |
| Full-screen 60 fps video | 60 | 11.7 ms | 65 ms | 7.3% / 9.2% of one core |
| Nothing moving (Sway) | 0 | | | 0.2% / 0.3% of one core |

Each row is the median of five 30-second runs, after 5 seconds to settle. "Slowest picture" is the worst in all five. To measure your own connection, add `--stats` to `bloodvnc view`.

## Security

BloodVNC is experimental and has had no independent audit. Don't open its port to the internet.

The clipboard is shared both ways while you're connected: text only, up to 1 MB. It's meant to skip text that a password manager marks as secret, but not every program marks it.

To see or remove the devices that may connect to a computer, open **Paired devices** in the app, or run `bloodvnc devices` and `bloodvnc remove-device ID`. Removing a device also ends its session.

Connections are encrypted and tied to the two computers' keys. The handshake is Noise XX, the cryptography comes from libsodium, and the code joining them is ours. [Read the design and its limits](docs/SECURITY.md).

## How it's built

The protocol, sessions, security logic and app are written in [Blood](https://github.com/anomalyco/blood). Capture, video, windows and input use a native library for each system. [Architecture](docs/ARCHITECTURE.md)

To build the Linux packages you need Docker and Blood 0.0.25 in `~/.local/blood-0.0.25`:

```sh
native/linux/pkg/package.sh    # writes build/dist
```

For Windows, tests and releases, see [Building](docs/BUILDING.md).

## Help

[Open an issue](https://github.com/strnadchristopher/BloodVNC/issues) with your system, desktop, graphics card and a few lines of `--stats`. Results from NVIDIA and Intel graphics and real Windows hosts would help most.

[MIT licence](LICENSE)
