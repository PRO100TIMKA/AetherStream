#pragma once

#include <aether_protocol.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace aether {

using Key32 = std::array<uint8_t, 32>;
using Nonce12 = std::array<uint8_t, 12>;
using Tag16 = std::array<uint8_t, 16>;

void RandomBytes(uint8_t* out, size_t len);
Key32 Sha256(const uint8_t* data, size_t len);
Key32 HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen);
Key32 HkdfExtractSha256(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen);
std::vector<uint8_t> HkdfExpandSha256(const Key32& prk, const uint8_t* info, size_t infoLen, size_t outLen);
std::vector<uint8_t> HkdfSha256(
    const uint8_t* salt, size_t saltLen,
    const uint8_t* ikm, size_t ikmLen,
    const uint8_t* info, size_t infoLen,
    size_t outLen);

Key32 DerivePinAuthKey(const std::string& pin, const std::string& hostCode);
bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len);

// RFC 8439 ChaCha20-Poly1305 (interoperable with Apple CryptoKit ChaChaPoly)
void AeadEncryptIetf(
    const Key32& key,
    const Nonce12& nonce,
    const uint8_t* aad, size_t aadLen,
    const uint8_t* plaintext, size_t ptLen,
    uint8_t* ciphertext,
    Tag16& tagOut);

bool AeadDecryptIetf(
    const Key32& key,
    const Nonce12& nonce,
    const uint8_t* aad, size_t aadLen,
    const uint8_t* ciphertext, size_t ctLen,
    const Tag16& tag,
    uint8_t* plaintext);

class ReplayWindow {
public:
    void Reset();
    // Checks without mutating state.
    bool WouldAccept(uint64_t seq) const;
    // Records a validated sequence number.
    void Accept(uint64_t seq);

private:
    bool initialized_ = false;
    uint64_t max_seq_ = 0;
    uint64_t mask_lo_ = 0; // diffs [0..63]
    uint64_t mask_hi_ = 0; // diffs [64..127]
};

class HostCryptoSession {
public:
    void ConfigureAuth(const std::string& hostCode, const std::string& pin);
    void ResetHandshake();

    // Signs/verifies PUNCH / PUNCH_ACK packets (truncated 16B HMAC-SHA256 with pinKey)
    Tag16 ComputePunchTag(const uint8_t* data, size_t len) const;
    bool VerifyPunchTag(const uint8_t* data, size_t len, const Tag16& tag) const;

    // Step 1: Host receives client HELLO, generates ephemeral X25519 keys, derives session keys, produces HELLO_ACK
    bool ProcessHello(
        const AetherHelloPayload& clientHello,
        uint8_t activeCodec,
        uint8_t activeFps,
        uint16_t width,
        uint16_t height,
        uint32_t activeBitrateKbps,
        bool gamepadSupported,
        AetherHelloAckPayload& outAck);

    // Step 2: Host verifies client KEY_CONFIRM HMAC and outputs KEY_CONFIRM_ACK HMAC
    bool ProcessKeyConfirm(const Key32& clientConfirm, Key32& outHostConfirm);

    bool IsEstablished() const { return established_.load(std::memory_order_acquire); }
    uint32_t SessionId() const { return session_id_.load(std::memory_order_relaxed); }

    // Encrypts a Host->Client packet: returns wire buffer [Header 16B][Ciphertext][Tag 16B]
    std::vector<uint8_t> SealPacket(
        uint8_t packetType,
        bool relayed,
        const uint8_t* payload,
        size_t payloadLen);

    // Zero-allocation encrypt into caller-provided buffer (must hold header + payload + tag).
    // Returns total bytes written (0 if not established).
    size_t SealPacketInto(
        uint8_t packetType,
        bool relayed,
        const uint8_t* payload,
        size_t payloadLen,
        uint8_t* outBuf,
        size_t outCap);

    // Decrypts a Client->Host packet: verifies header, replay window, and Poly1305 tag
    bool OpenPacket(
        const uint8_t* wire,
        size_t wireLen,
        AetherHeader& outHeader,
        std::vector<uint8_t>& outPlaintext);

private:
    std::string host_code_;
    Key32 pin_key_{};
    Key32 host_priv_{};
    Key32 host_pub_{};
    Key32 host_nonce_{};
    Key32 transcript_hash_{};
    Key32 h2c_key_{};
    Key32 c2h_key_{};
    Key32 confirm_key_{};
    std::atomic<uint32_t> session_id_{ 0 };
    std::atomic<uint64_t> send_seq_{ 1 };
    ReplayWindow replay_;
    bool keys_derived_ = false;
    std::atomic<bool> established_{ false };
};

} // namespace aether
