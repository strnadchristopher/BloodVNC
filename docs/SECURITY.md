# Security

## Report a problem

Please report a security problem privately, not in a public issue: [open a private report](https://github.com/strnadchristopher/BloodVNC/security/advisories/new). Say which version and system you used and how to repeat it. Leave out pairing codes, `device.key` files and screenshots of private things.

Only the newest release gets fixes. This is a one-person project, so there is no promised reply time and no reward.

# Security design

This describes the intended design. It has had no independent review. The primitives come from [libsodium](https://doc.libsodium.org) 1.0.23. The protocol code that combines them is ours.

## Connection

1. TCP control connection, default port 47820. Handshake: `Noise_XX_25519_ChaChaPoly_SHA256`. Both sides prove possession of a long-term device key, and every session has fresh keys.
2. The prologue contains the protocol name and version, so a downgrade breaks the handshake.
3. UDP video uses the same port number. Its keys are derived from the finished handshake, one per direction. Each packet carries a 64-bit counter used as the nonce, and a sliding window rejects replays. An address is used for video only after a valid packet arrives from it, and only if it is the address of the control connection.
4. If UDP doesn't get through, video travels over the control connection.

Nothing about the screen, monitors, windows or user is sent before the client is authorised.

## Pairing

The host shows an 8-digit code for 2 minutes. It works once. After the Noise handshake, both sides run a balanced password-authenticated exchange (CPace construction, ristretto255) bound to the handshake hash, then confirm with a MAC in each direction. Someone in the middle gets one guess per code and learns nothing to test offline. A wrong guess destroys the code. After success each side stores the other's device key.

Later connections need only the device keys. A changed host key is an error, never a prompt to click through. Removing a device ends its session within about a second.

## Limits

- 5 failed pairings per address per minute, 20 in total. Devices that are already paired are not affected.
- At most 16 connections that have not signed in. Each has 5 seconds to speak and 20 in total. When all 16 places are taken, the oldest from the busiest address makes way.
- Anyone who can reach the port can use up an open pairing code with a wrong guess. They learn nothing, and you make a new code.
- Every length is checked before memory is reserved.
- AV1 video is read before the decoder sees it (`native/common/av1_size.h`). A picture of another size than announced is refused, and so is every AV1 feature that can change the size later.
- Times, positions, movement and sizes from the other side are cut to a sensible range before anything calculates with them.

## Exposure

By default the host accepts peers only from loopback, private and link-local ranges, and Tailscale's 100.64.0.0/10. For IPv6, private means all of fc00::/7, which includes Tailscale's fd7a:115c:a1e0::/48. There is no setting to accept public addresses.

## On the host

- A sign that someone is connected. It depends on the system:

  | Shared computer | What it shows |
  |---|---|
  | Windows, Sway, labwc, X11 | A sign on screen for as long as someone is connected |
  | Hyprland | A notice for six seconds when someone connects, then nothing |
  | GNOME, KDE | Nothing of ours. We rely on the desktop's own sharing sign, which we haven't checked |

  Where there is a tray and the app is running, its icon also changes while someone is connected.
- Device keys are stored in a folder only the user can read.
- Typed keys, clipboard contents, credentials and screen contents are never logged or stored.
- The login screen, where supported, is the system's own. Credentials pass through as key presses.
