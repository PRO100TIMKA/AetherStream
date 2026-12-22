#ifndef AETHER_PROTOCOL_H
#define AETHER_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AETHER_MAGIC              0xAE
#define AETHER_RELAY_MAGIC        0xAF
#define AETHER_PROTOCOL_VERSION   1

#define AETHER_FLAG_ENCRYPTED     0x01
#define AETHER_FLAG_RELAYED       0x02

#define AETHER_DIR_HOST_TO_CLIENT 0x01
#define AETHER_DIR_CLIENT_TO_HOST 0x02

#define AETHER_HEADER_SIZE        16
#define AETHER_TAG_SIZE           16
#define AETHER_NONCE_SIZE         12
#define AETHER_RELAY_HEADER_SIZE  16
#define AETHER_RELAY_TOKEN_SIZE   12
#define AETHER_MAX_UDP_PAYLOAD    1200
#define AETHER_VIDEO_FRAG_HDR     20
#define AETHER_VIDEO_FRAG_MTU     (AETHER_MAX_UDP_PAYLOAD - AETHER_HEADER_SIZE - AETHER_TAG_SIZE - AETHER_VIDEO_FRAG_HDR)
#define AETHER_FEC_MAX_GROUP      8

/* Relay wrapper message types */
enum AetherRelayMsgType {
    AETHER_RELAY_BIND      = 0x01,
    AETHER_RELAY_DATA      = 0x02,
    AETHER_RELAY_ECHO_REQ  = 0x03,
    AETHER_RELAY_ECHO_RESP = 0x04
};

enum AetherRelayRole {
    AETHER_ROLE_HOST   = 0x01,
    AETHER_ROLE_CLIENT = 0x02
};

/* Core packet types */
enum AetherPacketType {
    AETHER_PKT_PUNCH           = 0x01,
    AETHER_PKT_PUNCH_ACK       = 0x02,

    AETHER_PKT_HELLO           = 0x10,
    AETHER_PKT_HELLO_ACK       = 0x11,
    AETHER_PKT_KEY_CONFIRM     = 0x12,
    AETHER_PKT_KEY_CONFIRM_ACK = 0x13,

    AETHER_PKT_VIDEO_FRAG      = 0x20,
    AETHER_PKT_AUDIO_FRAME     = 0x21,
    AETHER_PKT_VIDEO_FEC       = 0x22,

    AETHER_PKT_INPUT_EVENT     = 0x30,

    AETHER_PKT_PING            = 0x40,
    AETHER_PKT_PONG            = 0x41,
    AETHER_PKT_NACK            = 0x42,
    AETHER_PKT_KEYFRAME_REQ    = 0x43,
    AETHER_PKT_BITRATE_CTRL    = 0x44,
    AETHER_PKT_CURSOR_INFO     = 0x45,
    AETHER_PKT_DISCONNECT      = 0x4F
};

/* Video codecs */
enum AetherVideoCodec {
    AETHER_CODEC_H264 = 1,
    AETHER_CODEC_HEVC = 2
};

/* Video frame flags */
enum AetherVideoFlags {
    AETHER_VFLAG_KEYFRAME      = 0x01,
    AETHER_VFLAG_HEVC          = 0x02,
    AETHER_VFLAG_CONFIG        = 0x04,
    AETHER_VFLAG_INTRA_REFRESH = 0x08
};

/* Input event types */
enum AetherInputType {
    AETHER_INPUT_MOUSE_ABS   = 1,
    AETHER_INPUT_MOUSE_REL   = 2,
    AETHER_INPUT_MOUSE_BTN   = 3,
    AETHER_INPUT_MOUSE_WHEEL = 4,
    AETHER_INPUT_KEY         = 5,
    AETHER_INPUT_HOTKEY      = 6,
    AETHER_INPUT_GAMEPAD     = 7,
    AETHER_INPUT_TEXT_UTF8   = 8
};

/* Hotkey IDs */
enum AetherHotkeyId {
    AETHER_HOTKEY_WIN          = 1,
    AETHER_HOTKEY_ALT_TAB      = 2,
    AETHER_HOTKEY_ESC          = 3,
    AETHER_HOTKEY_CTRL_ALT_DEL = 4,
    AETHER_HOTKEY_WIN_D        = 5,
    AETHER_HOTKEY_ALT_F4       = 6
};

/* XInput-compatible gamepad button bitmask */
enum AetherGamepadButton {
    AETHER_GP_DPAD_UP        = 0x0001,
    AETHER_GP_DPAD_DOWN      = 0x0002,
    AETHER_GP_DPAD_LEFT      = 0x0004,
    AETHER_GP_DPAD_RIGHT     = 0x0008,
    AETHER_GP_START          = 0x0010,
    AETHER_GP_BACK           = 0x0020,
    AETHER_GP_LEFT_THUMB     = 0x0040,
    AETHER_GP_RIGHT_THUMB    = 0x0080,
    AETHER_GP_LEFT_SHOULDER  = 0x0100,
    AETHER_GP_RIGHT_SHOULDER = 0x0200,
    AETHER_GP_GUIDE          = 0x0400,
    AETHER_GP_A              = 0x1000,
    AETHER_GP_B              = 0x2000,
    AETHER_GP_X              = 0x4000,
    AETHER_GP_Y              = 0x8000
};

/* Mouse button IDs */
enum AetherMouseButton {
    AETHER_MBTN_LEFT   = 1,
    AETHER_MBTN_RIGHT  = 2,
    AETHER_MBTN_MIDDLE = 3
};

#if defined(_MSC_VER)
#pragma pack(push, 1)
#define AETHER_PACKED
#else
#define AETHER_PACKED __attribute__((packed))
#endif

typedef struct AETHER_PACKED AetherHeader {
    uint8_t  magic;
    uint8_t  version_flags;
    uint8_t  packet_type;
    uint8_t  direction;
    uint64_t seq;
    uint32_t session_id;
} AetherHeader;

typedef struct AETHER_PACKED AetherRelayHeader {
    uint8_t magic;
    uint8_t version;
    uint8_t msg_type;
    uint8_t role;
    uint8_t token[AETHER_RELAY_TOKEN_SIZE];
} AetherRelayHeader;

typedef struct AETHER_PACKED AetherVideoFragHeader {
    uint32_t frame_id;
    uint16_t frag_index;
    uint16_t frag_count;     /* number of DATA shards in frame */
    uint32_t capture_ts_ms;
    uint16_t encode_us_x10;  /* encoder duration in 10us units (0..655.35 ms) */
    uint8_t  flags;
    uint8_t  codec;
    uint16_t payload_len;
    uint8_t  fec_group_size; /* 0 = disabled, otherwise K data shards per XOR parity shard */
    uint8_t  fec_group_idx;  /* group index within frame */
} AetherVideoFragHeader;

typedef struct AETHER_PACKED AetherAudioHeader {
    uint32_t frame_id;
    uint32_t ts_ms;
    uint16_t sample_rate_div100; /* 480 => 48000 Hz */
    uint8_t  channels;
    uint8_t  frame_ms;           /* 10 or 20 */
} AetherAudioHeader;

typedef struct AETHER_PACKED AetherHelloPayload {
    uint8_t  pub_key[32];
    uint8_t  nonce[32];
    uint8_t  preferred_codec;
    uint8_t  preferred_fps;
    uint16_t max_width;
    uint16_t max_height;
    uint32_t target_bitrate_kbps;
} AetherHelloPayload;

typedef struct AETHER_PACKED AetherHelloAckPayload {
    uint8_t  pub_key[32];
    uint8_t  nonce[32];
    uint8_t  active_codec;
    uint8_t  active_fps;
    uint16_t width;
    uint16_t height;
    uint32_t active_bitrate_kbps;
    uint8_t  gamepad_supported;
    uint8_t  reserved[3];
} AetherHelloAckPayload;

typedef struct AETHER_PACKED AetherGamepadState {
    uint16_t buttons;
    uint8_t  left_trigger;
    uint8_t  right_trigger;
    int16_t  thumb_lx;
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
} AetherGamepadState;

typedef struct AETHER_PACKED AetherPingPayload {
    uint64_t send_ts_us;
} AetherPingPayload;

typedef struct AETHER_PACKED AetherPongPayload {
    uint64_t echo_ts_us;
    uint16_t loss_x100;      /* e.g. 250 = 2.50% */
    uint16_t jitter_ms;
    uint16_t decode_fps;
    uint16_t reserved;
} AetherPongPayload;

typedef struct AETHER_PACKED AetherBitrateCtrlPayload {
    uint32_t target_bitrate_kbps;
    uint8_t  target_fps;
    uint8_t  codec;
    uint16_t reserved;
} AetherBitrateCtrlPayload;

#if defined(_MSC_VER)
#pragma pack(pop)
#endif

#ifdef __cplusplus
}
#endif

#endif /* AETHER_PROTOCOL_H */
