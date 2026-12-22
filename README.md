# AetherStream

End-to-end encrypted remote desktop and game streaming system from **Windows PC** to **iPhone**, designed to work over both **LAN** and **WAN (internet behind NAT without a public IP)**.

## Components

| Component | Stack | Output Artifact |
| --- | --- | --- |
| `windows-host/` | C++20, CMake, DXGI Desktop Duplication, Media Foundation (NVENC/AMF/QSV), WASAPI, libopus, ViGEmClient, WinHTTP WS, Monocypher (X25519 + RFC 8439 ChaCha20-Poly1305), CNG | `AetherStreamHost.exe` (static MSVC `/MT`, single self-contained binary) |
| `ios-client/` | Swift 5.9, SwiftUI, VideoToolbox, Metal (NV12 zero-copy), AVAudioEngine + libopus, GameController, CryptoKit, BSD UDP sockets | `AetherStream.ipa` (unsigned, standard permissions only — ready for AltStore / SideStore / Sideloadly / Xcode re-signing) |
| `relay-server/` | Zero-dependency Node.js 18+ (RFC 6455 WebSocket signaling, STUN-lite UDP echo, E2EE UDP relay) | Self-hostable `server.js` / Docker image |
| `protocol/` | `PROTOCOL.md`, `aether_protocol.h` | Wire specification and C/C++ shared definitions |

## Quick Start

### 1. Run the Signaling & Relay Server (for WAN access without a public IP)

Deploy on any small Linux VPS (or run locally for LAN testing):

```bash
cd relay-server
PORT=8080 UDP_PORT=3479 npm start
```

Or with Docker:

```bash
docker build -t aetherstream-relay ./relay-server
docker run -d -p 8080:8080/tcp -p 3479:3479/udp aetherstream-relay
```

Put Nginx/Caddy in front for `wss://relay.yourdomain.com` (keeping UDP `3479` open directly in the firewall).

### 2. Run Windows Host (`AetherStreamHost.exe`)

- Download `AetherStreamHost-windows-x64` from **GitHub Actions → Artifacts**.
- Launch `AetherStreamHost.exe` (optional: install [ViGEmBus driver](https://github.com/nefarius/ViGEmBus/releases) on Windows to enable virtual Xbox 360 gamepad emulation; mouse & keyboard work without it).
- Set the **Signaling / Relay Server** URL (`ws://...` or `wss://...`), select codec (**H.264 / HEVC**), FPS (**30 / 60 / 120**), and bitrate, then click **Apply & Save**.
- Note the **Host Code** (8 chars) and **6-digit PIN**. Closing the window minimizes it to the system tray.

> **Note on UAC / Ctrl+Alt+Del:** DXGI Desktop Duplication handles resolution changes, fullscreen games, and desktop switches automatically with graceful recovery. Reading elevated UAC / secure desktop prompts or invoking native `SendSAS` (`Ctrl+Alt+Del`) requires running as a Windows service with `SYSTEM`/`UIAccess` privileges; without elevation, `CAD` falls back to opening Task Manager (`Ctrl+Shift+Esc`).

### 3. Install iOS Client (`AetherStream.ipa`)

- Download `AetherStream-ios-unsigned-ipa` from **GitHub Actions → Artifacts**.
- Sign and install onto your iPhone using AltStore, SideStore, Sideloadly, or Xcode (no private jailbreak entitlements are used).
- Open **Settings**, enter the same Relay URL, then connect using **Host Code + PIN** (WAN) or **Direct IP:Port + PIN** (LAN).

## Build Pipelines (GitHub Actions)

- `.github/workflows/windows-host.yml` (`windows-latest`): CMake Release build, CTest (`ProtocolCryptoTest` including official RFC 8439 ChaCha20-Poly1305 vector), `--self-test`, uploads `AetherStreamHost.exe`.
- `.github/workflows/ios-client.yml` (`macos-latest`): compiles static `libopus.a` for `iphoneos arm64`, generates `AetherStream.xcodeproj` via `xcodegen`, builds unsigned `xcarchive`, copies with `COPYFILE_DISABLE=1 ditto`, strips xattrs with `xattr -cr`, zips with `COPYFILE_DISABLE=1 zip -qry AetherStream.ipa Payload`, uploads `AetherStream.ipa`.
- `.github/workflows/relay-server.yml` (`ubuntu-latest`): runs `npm test` covering WebSocket room matching, ICE candidate forwarding, UDP echo, and E2EE UDP relay.

## Local Tests

```bash
cd relay-server
npm test
```
