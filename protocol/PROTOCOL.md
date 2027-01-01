# iOS Mirror 4K — Ultra-Low-Latency Wire Protocol (v1)

A minimal, zero-overhead binary framing protocol optimized for wired USB (`usbmuxd`) and direct LAN TCP streaming between an iOS ReplayKit sender and a native Windows D3D11 + Media Foundation receiver.

## Transport
- **USB (wired, recommended):** The iOS Broadcast Upload Extension listens on TCP port `9000` (with `TCP_NODELAY` enabled). On Windows, the receiver connects to Apple's `usbmuxd` daemon on `127.0.0.1:27015`, lists connected iOS devices, and issues a `Connect` request to device port `9000`.
- **LAN / Local Test:** Direct TCP connection to port `9000` with `TCP_NODELAY` enabled.
- **Byte order:** Little-endian for all multi-byte header fields.

## Packet Header (16 bytes, packed)

| Offset | Size | Field | Description |
|---:|---:|---|---|
| 0 | 2 | `magic` | Always `0x4D34` (`'4'`, `'M'` in LE bytes `0x34 0x4D`) |
| 2 | 1 | `version` | Protocol version (`1`) |
| 3 | 1 | `type` | Packet type (see below) |
| 4 | 4 | `flags` | Bitmask flags (type-specific) |
| 8 | 8 | `payload_size` | Byte length of payload immediately following header |

Total frame header before payload = **16 bytes**.

> Wait: for video/audio timing accuracy, `timestamp_ns` sits at the start of `VIDEO`, `AUDIO`, `PING`, and `PONG` payloads (8 bytes, monotonic nanoseconds).

## Packet Types

### `0x01` — `HELLO` (Sender → Receiver)
Sent immediately upon connection and whenever resolution/codec changes.

Payload (20 bytes):
| Offset | Size | Field | Description |
|---:|---:|---|---|
| 0 | 1 | `codec` | `1` = H.264 (AVC), `2` = H.265 (HEVC) |
| 1 | 1 | `audio_format` | `0` = none, `1` = PCM16 LE |
| 2 | 2 | `fps` | Expected frame rate (e.g. `60`, `120`) |
| 4 | 4 | `width` | Video width in pixels (e.g. `1920`, `3840`) |
| 8 | 4 | `height` | Video height in pixels (e.g. `1080`, `2160`) |
| 12 | 4 | `audio_sample_rate` | e.g. `48000` (0 if no audio) |
| 16 | 2 | `audio_channels` | e.g. `2` (0 if no audio) |
| 18 | 2 | `reserved` | `0` |

### `0x02` — `VIDEO` (Sender → Receiver)
Flags:
- bit `0` (`0x01`): `KEYFRAME` (IDR frame; Annex-B VPS/SPS/PPS **must** be prepended to the payload)
- bit `1` (`0x02`): `CONFIG_ONLY` (optional SPS/PPS/VPS without picture slice)
- bits `2–3` (`0x0C`): `ROTATION` (`0` = `0°`, `1` = `90°` CW, `2` = `180°`, `3` = `270°` CW) — populated from iOS `RPVideoSampleOrientationKey` so the PC rotates on the GPU with zero extra latency.

Payload:
- `timestamp_ns` (`uint64`, 8 bytes) — capture/encode monotonic timestamp in nanoseconds
- `data` (`payload_size - 8` bytes) — **Annex-B** byte stream (`00 00 00 01` start codes). No B-frames (`AllowFrameReordering = false`).

### `0x03` — `AUDIO` (Sender → Receiver)
Flags:
- bit `0` (`0x01`): `APP_AUDIO` (game/system audio)
- bit `1` (`0x02`): `MIC_AUDIO` (microphone audio)

Payload:
- `timestamp_ns` (`uint64`, 8 bytes)
- `pcm_data` (`payload_size - 8` bytes) — interleaved signed 16-bit LE PCM frames matching `HELLO` sample rate & channel count.

### `0x04` — `PING` (Bidirectional)
Payload:
- `t_sender_ns` (`uint64`, 8 bytes)

### `0x05` — `PONG` (Bidirectional)
Payload:
- `t_sender_ns` (`uint64`, 8 bytes) — echoed verbatim from `PING`
- `t_receiver_ns` (`uint64`, 8 bytes) — responder monotonic clock

### `0x06` — `REQUEST_KEYFRAME` (Receiver → Sender)
Sent on connect, after packet loss, or when decoder resets. Empty payload (`payload_size = 0`).

### `0x07` — `GOODBYE` (Bidirectional)
Graceful stream shutdown. Empty payload.

## Latency Rules
1. Never buffer multiple video frames on sender or receiver.
2. Disable Nagle's algorithm (`TCP_NODELAY`) on both sockets.
3. Encode with **zero B-frames** (`AllowFrameReordering = false` on VideoToolbox; `eAVEncMPVDefaultBPictureCount = 0` on Media Foundation).
4. Set `CODECAPI_AVLowLatencyMode = TRUE` on both hardware encoder and hardware decoder.
5. On the iOS ReplayKit extension, if the encoder or socket falls behind, **drop pending frames** rather than growing memory (ReplayKit kills extensions over ~50 MB RAM).
