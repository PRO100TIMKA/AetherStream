# AetherStream Protocol v1 (`aether-proto-1`)

Low-latency, end-to-end encrypted WAN/LAN game streaming protocol between **AetherStream Windows Host** and **AetherStream iOS Client**.

## 1. Architecture Overview

```text
+-----------------------+       WS/WSS Signaling        +-----------------------+
|   Windows Host (.exe) | <---------------------------> |  Signaling / Relay    |
|  DXGI + MF H264/HEVC  |                               |  Server (Node.js)     |
|  WASAPI + Opus        |    STUN / UDP Echo (NAT)      |  - WS Room Broker     |
|  SendInput + ViGEmBus | <---------------------------> |  - UDP Echo (STUN-lt) |
+-----------+-----------+                               |  - E2EE UDP Relay     |
            |                                           +-----------+-----------+
            |      1) Direct P2P UDP (hole punching)                ^
            |         ChaCha20-Poly1305 (RFC 8439)                  |
            +-------------------------------------------------------+
                   2) Automatic UDP Relay fallback (0xAF wrapper)
                      Relay CANNOT decrypt media or input
                                    |
                                    v
                       +-------------------------+
                       |   iOS Client (.ipa)     |
                       |   VideoToolbox + Metal  |
                       |   Opus + AVAudioEngine  |
                       |   Touch + GCController  |
                       +-------------------------+
```

## 2. Signaling Messages (JSON over WebSocket `ws://` / `wss://`)

| Direction | `type` | Fields | Description |
| --- | --- | --- | --- |
| Host → Server | `register_host` | `hostCode` (8 chars), `name`, `codec`, `width`, `height`, `fps` | Registers host in directory |
| Server → Host | `host_registered` | `hostCode`, `relayUdpPort`, `serverTime` | Registration ACK |
| Client → Server | `join_host` | `hostCode`, `clientName` | Requests session with host |
| Server → Both | `peer_matched` | `roomId`, `relayToken` (24 hex chars), `relayUdpPort`, `role`, `peerName` | Room matched, start candidate gathering |
| Both → Server → Peer | `candidate` | `roomId`, `candidateType` (`local`/`reflexive`/`relay`), `ip`, `port` | ICE-style endpoint candidate |
| Both → Server → Peer | `ready_punch` | `roomId` | Trigger simultaneous UDP hole punching |
| Host/Client → Server | `ping` | `ts` | Keepalive |
| Server → Client/Host | `pong` | `ts` | Keepalive ACK |
| Server → Both | `peer_left` | `roomId`, `reason` | Peer disconnected |
| Server → Sender | `error` | `code`, `message` | Error message |

## 3. Packet Framing (Single UDP Socket)

### 3.1 Relay Envelope (Optional, only when traversing UDP Relay)

| Offset | Size | Field | Value |
| --- | --- | --- | --- |
| 0 | 1 | `magic` | `0xAF` |
| 1 | 1 | `version` | `0x01` |
| 2 | 1 | `msgType` | `0x01` BIND, `0x02` DATA, `0x03` ECHO_REQ, `0x04` ECHO_RESP |
| 3 | 1 | `role` | `0x01` Host, `0x02` Client |
| 4 | 12 | `relayToken` | 96-bit room token from signaling server |
| 16 | N | `payload` | Complete `0xAE` AetherStream packet (or 8-byte client tx timestamp for ECHO) |

### 3.2 Direct AetherStream Header (16 bytes, Little-Endian, used as AEAD AAD)

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| 0 | 1 | `magic` | `0xAE` |
| 1 | 1 | `versionFlags` | High nibble: version (`1`); Low nibble: flags (`0x01` = ENCRYPTED, `0x02` = RELAYED) |
| 2 | 1 | `packetType` | See table below |
| 3 | 1 | `direction` | `0x01` Host→Client, `0x02` Client→Host |
| 4 | 8 | `seq` | Strictly monotonic per-sender packet counter |
| 12 | 4 | `sessionId` | `0` pre-handshake; derived 32-bit ID post-handshake |

When `flags & 0x01` is set:
- Wire layout: `[Header 16B] [Ciphertext N B] [Poly1305 Tag 16B]`
- Algorithm: **RFC 8439 ChaCha20-Poly1305**
- 96-bit Nonce: `[direction, 0, 0, 0, seq_le64[0..7]]`
- AAD: exact 16-byte plaintext header
- Key: direction-specific 32-byte key (`hostToClientKey` or `clientToHostKey`)
- Replay protection: 128-packet sliding bitmask window

### 3.3 Packet Types

| ID | Name | Encrypted | Purpose |
| --- | --- | --- | --- |
| `0x01` | `PUNCH` | No (HMAC) | NAT hole-punch probe |
| `0x02` | `PUNCH_ACK` | No (HMAC) | NAT hole-punch ACK |
| `0x10` | `HELLO` | No | Client ephemeral X25519 pubkey, nonce, codec/fps/bitrate prefs |
| `0x11` | `HELLO_ACK` | No | Host ephemeral X25519 pubkey, nonce, active codec/res/fps |
| `0x12` | `KEY_CONFIRM` | No (HMAC) | Client HMAC proof bound to PIN + transcript |
| `0x13` | `KEY_CONFIRM_ACK` | No (HMAC) | Host HMAC proof + session accepted |
| `0x20` | `VIDEO_FRAG` | Yes | Fragmented Annex-B H.264/HEVC frame chunk (20B header incl. `encode_us_x10`, `fec_group_size`, `fec_group_idx`) |
| `0x21` | `AUDIO_FRAME` | Yes | Single Opus frame (48kHz stereo, 10ms) |
| `0x22` | `VIDEO_FEC` | Yes | Zero-RTT group XOR parity shard (`[xor_len_le16][xor_bytes...]`) |
| `0x30` | `INPUT_EVENT` | Yes | Batched mouse / keyboard / gamepad / hotkey event |
| `0x40` | `PING` | Yes | RTT & loss probe |
| `0x41` | `PONG` | Yes | Echo timestamp + rx stats |
| `0x42` | `NACK` | Yes | Missing video fragment indices |
| `0x43` | `KEYFRAME_REQ` | Yes | Immediate IDR / PLI request |
| `0x44` | `BITRATE_CTRL` | Yes | Client→Host ABR feedback or config update |
| `0x45` | `CURSOR_INFO` | Yes | Optional cursor position/visibility sync |
| `0x4F` | `DISCONNECT` | Yes | Clean teardown |

## 4. Cryptographic Key Schedule (PIN-Bound E2EE)

1. Both sides compute `pinKey = HKDF-SHA256(ikm = UTF8(pin), salt = UTF8("aether-pin-v1:" + hostCode), info = "pin-auth", len = 32)`.
2. `PUNCH` / `PUNCH_ACK` carry `HMAC-SHA256(pinKey, header || body)[0..15]`.
3. Client generates ephemeral X25519 `(cPriv, cPub)` + `cNonce[32]`; Host generates `(hPriv, hPub)` + `hNonce[32]`.
4. `sharedSecret = X25519(myPriv, peerPub)`. Reject all-zero shared secrets.
5. `transcriptHash = SHA256(UTF8(hostCode) || cPub || cNonce || hPub || hNonce)`.
6. `prk = HKDF-Extract(salt = pinKey || transcriptHash, ikm = sharedSecret)`.
7. Derive:
   - `hostToClientKey` (32B): `info = "h2c-key"`
   - `clientToHostKey` (32B): `info = "c2h-key"`
   - `confirmKey` (32B): `info = "confirm"`
   - `sessionId` (4B LE): `info = "session-id"`
8. Client sends `KEY_CONFIRM = HMAC-SHA256(confirmKey, "client" || transcriptHash)`.
9. Host verifies constant-time, responds with `KEY_CONFIRM_ACK = HMAC-SHA256(confirmKey, "host" || transcriptHash)`.
10. Neither an untrusted relay server nor an attacker without the PIN can impersonate either peer or decrypt traffic.

## 5. Adaptive Bitrate (ABR) & Recovery

- Client sends `PONG` / feedback every 250ms with measured RTT, jitter, packet loss %, and decode queue depth.
- If loss > 3% or RTT spikes > +40ms above baseline, Host steps bitrate down by 20% (clamped to `[1 Mbps, targetBitrate]`).
- If loss == 0% and RTT is stable for 3s, Host steps bitrate up by 10% toward `targetBitrate`.
- Any missing video fragment triggers `NACK` (hinting packet loss) or `KEYFRAME_REQ` (instant IDR via `CODECAPI_AVEncVideoForceKeyFrame`).
- If no encrypted packet arrives for 1.5s, transport probes both direct P2P and relay path automatically; after 5s, it auto-reconnects through signaling with the cached room/host code.
