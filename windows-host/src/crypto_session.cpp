#include "crypto_session.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <monocypher.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace aether {

namespace {
class BcryptAlgHandle {
public:
    BcryptAlgHandle(LPCWSTR algId, ULONG flags) {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&handle_, algId, nullptr, flags))) {
            handle_ = nullptr;
        }
    }
    ~BcryptAlgHandle() {
        if (handle_) BCryptCloseAlgorithmProvider(handle_, 0);
    }
    BCRYPT_ALG_HANDLE get() const { return handle_; }
private:
    BCRYPT_ALG_HANDLE handle_ = nullptr;
};

Nonce12 MakeNonce(uint8_t direction, uint64_t seq) {
    Nonce12 nonce{};
    nonce[0] = direction;
    nonce[1] = 0;
    nonce[2] = 0;
    nonce[3] = 0;
    std::memcpy(nonce.data() + 4, &seq, sizeof(seq));
    return nonce;
}
} // namespace

static_assert(sizeof(AetherHeader) == 16, "AetherHeader must be 16 bytes");
static_assert(sizeof(AetherRelayHeader) == 16, "AetherRelayHeader must be 16 bytes");
static_assert(sizeof(AetherVideoFragHeader) == 20, "AetherVideoFragHeader must be 20 bytes");
static_assert(sizeof(AetherAudioHeader) == 12, "AetherAudioHeader must be 12 bytes");
static_assert(sizeof(AetherHelloPayload) == 74, "AetherHelloPayload must be 74 bytes");
static_assert(sizeof(AetherHelloAckPayload) == 78, "AetherHelloAckPayload must be 78 bytes");
static_assert(sizeof(AetherGamepadState) == 12, "AetherGamepadState must be 12 bytes");

void RandomBytes(uint8_t* out, size_t len) {
    if (len == 0) return;
    BCryptGenRandom(nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

Key32 Sha256(const uint8_t* data, size_t len) {
    Key32 digest{};
    static BcryptAlgHandle alg(BCRYPT_SHA256_ALGORITHM, 0);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (alg.get() && BCRYPT_SUCCESS(BCryptCreateHash(alg.get(), &hash, nullptr, 0, nullptr, 0, 0))) {
        if (len > 0) {
            BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0);
        }
        BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
        BCryptDestroyHash(hash);
    }
    return digest;
}

Key32 HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen) {
    Key32 mac{};
    static BcryptAlgHandle alg(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (alg.get() && BCRYPT_SUCCESS(BCryptCreateHash(
            alg.get(), &hash, nullptr, 0,
            const_cast<PUCHAR>(key), static_cast<ULONG>(keyLen), 0))) {
        if (dataLen > 0) {
            BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(dataLen), 0);
        }
        BCryptFinishHash(hash, mac.data(), static_cast<ULONG>(mac.size()), 0);
        BCryptDestroyHash(hash);
    }
    return mac;
}

Key32 HkdfExtractSha256(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen) {
    uint8_t zeroSalt[32] = {};
    if (!salt || saltLen == 0) {
        salt = zeroSalt;
        saltLen = sizeof(zeroSalt);
    }
    return HmacSha256(salt, saltLen, ikm, ikmLen);
}

std::vector<uint8_t> HkdfExpandSha256(const Key32& prk, const uint8_t* info, size_t infoLen, size_t outLen) {
    std::vector<uint8_t> okm;
    okm.reserve(outLen);
    std::vector<uint8_t> prev;
    std::vector<uint8_t> buf;
    uint8_t counter = 1;
    while (okm.size() < outLen) {
        buf.clear();
        buf.insert(buf.end(), prev.begin(), prev.end());
        if (info && infoLen > 0) {
            buf.insert(buf.end(), info, info + infoLen);
        }
        buf.push_back(counter++);
        Key32 t = HmacSha256(prk.data(), prk.size(), buf.data(), buf.size());
        prev.assign(t.begin(), t.end());
        size_t take = std::min(t.size(), outLen - okm.size());
        okm.insert(okm.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(take));
    }
    return okm;
}

std::vector<uint8_t> HkdfSha256(
    const uint8_t* salt, size_t saltLen,
    const uint8_t* ikm, size_t ikmLen,
    const uint8_t* info, size_t infoLen,
    size_t outLen) {
    Key32 prk = HkdfExtractSha256(salt, saltLen, ikm, ikmLen);
    return HkdfExpandSha256(prk, info, infoLen, outLen);
}

Key32 DerivePinAuthKey(const std::string& pin, const std::string& hostCode) {
    std::string saltStr = "aether-pin-v1:" + hostCode;
    constexpr const char kInfo[] = "pin-auth";
    auto raw = HkdfSha256(
        reinterpret_cast<const uint8_t*>(saltStr.data()), saltStr.size(),
        reinterpret_cast<const uint8_t*>(pin.data()), pin.size(),
        reinterpret_cast<const uint8_t*>(kInfo), sizeof(kInfo) - 1,
        32);
    Key32 out{};
    std::memcpy(out.data(), raw.data(), 32);
    return out;
}

bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

void AeadEncryptIetf(
    const Key32& key,
    const Nonce12& nonce,
    const uint8_t* aad, size_t aadLen,
    const uint8_t* plaintext, size_t ptLen,
    uint8_t* ciphertext,
    Tag16& tagOut) {
    crypto_aead_ctx ctx;
    crypto_aead_init_ietf(&ctx, key.data(), nonce.data());
    crypto_aead_write(&ctx, ciphertext, tagOut.data(), aad, aadLen, plaintext, ptLen);
    crypto_wipe(&ctx, sizeof(ctx));
}

bool AeadDecryptIetf(
    const Key32& key,
    const Nonce12& nonce,
    const uint8_t* aad, size_t aadLen,
    const uint8_t* ciphertext, size_t ctLen,
    const Tag16& tag,
    uint8_t* plaintext) {
    crypto_aead_ctx ctx;
    crypto_aead_init_ietf(&ctx, key.data(), nonce.data());
    int rc = crypto_aead_read(&ctx, plaintext, tag.data(), aad, aadLen, ciphertext, ctLen);
    crypto_wipe(&ctx, sizeof(ctx));
    return rc == 0;
}

void ReplayWindow::Reset() {
    initialized_ = false;
    max_seq_ = 0;
    mask_lo_ = 0;
    mask_hi_ = 0;
}

bool ReplayWindow::WouldAccept(uint64_t seq) const {
    if (seq == 0) return false;
    if (!initialized_) return true;
    if (seq > max_seq_) return true;
    uint64_t diff = max_seq_ - seq;
    if (diff >= 128) return false;
    if (diff < 64) return (mask_lo_ & (1ULL << diff)) == 0;
    return (mask_hi_ & (1ULL << (diff - 64))) == 0;
}

void ReplayWindow::Accept(uint64_t seq) {
    if (!initialized_) {
        initialized_ = true;
        max_seq_ = seq;
        mask_lo_ = 1ULL;
        mask_hi_ = 0;
        return;
    }
    if (seq > max_seq_) {
        uint64_t shift = seq - max_seq_;
        if (shift >= 128) {
            mask_lo_ = 1ULL;
            mask_hi_ = 0;
        } else if (shift >= 64) {
            mask_hi_ = (mask_lo_ << (shift - 64));
            mask_lo_ = 1ULL;
        } else {
            mask_hi_ = (mask_hi_ << shift) | (mask_lo_ >> (64 - shift));
            mask_lo_ = (mask_lo_ << shift) | 1ULL;
        }
        max_seq_ = seq;
    } else {
        uint64_t diff = max_seq_ - seq;
        if (diff < 64) mask_lo_ |= (1ULL << diff);
        else if (diff < 128) mask_hi_ |= (1ULL << (diff - 64));
    }
}

void HostCryptoSession::ConfigureAuth(const std::string& hostCode, const std::string& pin) {
    host_code_ = hostCode;
    pin_key_ = DerivePinAuthKey(pin, hostCode);
    ResetHandshake();
}

void HostCryptoSession::ResetHandshake() {
    crypto_wipe(host_priv_.data(), host_priv_.size());
    crypto_wipe(h2c_key_.data(), h2c_key_.size());
    crypto_wipe(c2h_key_.data(), c2h_key_.size());
    crypto_wipe(confirm_key_.data(), confirm_key_.size());
    session_id_.store(0, std::memory_order_relaxed);
    send_seq_.store(1, std::memory_order_relaxed);
    replay_.Reset();
    keys_derived_ = false;
    established_.store(false, std::memory_order_release);
}

Tag16 HostCryptoSession::ComputePunchTag(const uint8_t* data, size_t len) const {
    Key32 full = HmacSha256(pin_key_.data(), pin_key_.size(), data, len);
    Tag16 tag{};
    std::memcpy(tag.data(), full.data(), 16);
    return tag;
}

bool HostCryptoSession::VerifyPunchTag(const uint8_t* data, size_t len, const Tag16& tag) const {
    Tag16 expected = ComputePunchTag(data, len);
    return ConstantTimeEqual(expected.data(), tag.data(), 16);
}

bool HostCryptoSession::ProcessHello(
    const AetherHelloPayload& clientHello,
    uint8_t activeCodec,
    uint8_t activeFps,
    uint16_t width,
    uint16_t height,
    uint32_t activeBitrateKbps,
    bool gamepadSupported,
    AetherHelloAckPayload& outAck) {
    ResetHandshake();

    RandomBytes(host_priv_.data(), host_priv_.size());
    crypto_x25519_public_key(host_pub_.data(), host_priv_.data());
    RandomBytes(host_nonce_.data(), host_nonce_.size());

    Key32 shared{};
    crypto_x25519(shared.data(), host_priv_.data(), clientHello.pub_key);
    Key32 zero{};
    if (ConstantTimeEqual(shared.data(), zero.data(), 32)) {
        crypto_wipe(shared.data(), shared.size());
        return false;
    }

    // transcriptHash = SHA256(hostCode || cPub || cNonce || hPub || hNonce)
    std::vector<uint8_t> transcript;
    transcript.reserve(host_code_.size() + 128);
    transcript.insert(transcript.end(), host_code_.begin(), host_code_.end());
    transcript.insert(transcript.end(), clientHello.pub_key, clientHello.pub_key + 32);
    transcript.insert(transcript.end(), clientHello.nonce, clientHello.nonce + 32);
    transcript.insert(transcript.end(), host_pub_.begin(), host_pub_.end());
    transcript.insert(transcript.end(), host_nonce_.begin(), host_nonce_.end());
    transcript_hash_ = Sha256(transcript.data(), transcript.size());

    // prk = HKDF-Extract(pinKey || transcriptHash, sharedSecret)
    std::array<uint8_t, 64> salt{};
    std::memcpy(salt.data(), pin_key_.data(), 32);
    std::memcpy(salt.data() + 32, transcript_hash_.data(), 32);
    Key32 prk = HkdfExtractSha256(salt.data(), salt.size(), shared.data(), shared.size());
    crypto_wipe(shared.data(), shared.size());

    auto k1 = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("h2c-key"), 7, 32);
    auto k2 = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("c2h-key"), 7, 32);
    auto k3 = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("confirm"), 7, 32);
    auto sid = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("session-id"), 10, 4);
    crypto_wipe(prk.data(), prk.size());

    std::memcpy(h2c_key_.data(), k1.data(), 32);
    std::memcpy(c2h_key_.data(), k2.data(), 32);
    std::memcpy(confirm_key_.data(), k3.data(), 32);
    uint32_t sidVal = 0;
    std::memcpy(&sidVal, sid.data(), 4);
    session_id_.store(sidVal, std::memory_order_relaxed);
    keys_derived_ = true;

    std::memset(&outAck, 0, sizeof(outAck));
    std::memcpy(outAck.pub_key, host_pub_.data(), 32);
    std::memcpy(outAck.nonce, host_nonce_.data(), 32);
    outAck.active_codec = activeCodec;
    outAck.active_fps = activeFps;
    outAck.width = width;
    outAck.height = height;
    outAck.active_bitrate_kbps = activeBitrateKbps;
    outAck.gamepad_supported = gamepadSupported ? 1 : 0;
    return true;
}

bool HostCryptoSession::ProcessKeyConfirm(const Key32& clientConfirm, Key32& outHostConfirm) {
    if (!keys_derived_) return false;

    std::vector<uint8_t> cMsg;
    cMsg.reserve(6 + 32);
    const char cLabel[] = "client";
    cMsg.insert(cMsg.end(), cLabel, cLabel + 6);
    cMsg.insert(cMsg.end(), transcript_hash_.begin(), transcript_hash_.end());
    Key32 expectedClient = HmacSha256(confirm_key_.data(), confirm_key_.size(), cMsg.data(), cMsg.size());

    if (!ConstantTimeEqual(expectedClient.data(), clientConfirm.data(), 32)) {
        ResetHandshake();
        return false;
    }

    std::vector<uint8_t> hMsg;
    hMsg.reserve(4 + 32);
    const char hLabel[] = "host";
    hMsg.insert(hMsg.end(), hLabel, hLabel + 4);
    hMsg.insert(hMsg.end(), transcript_hash_.begin(), transcript_hash_.end());
    outHostConfirm = HmacSha256(confirm_key_.data(), confirm_key_.size(), hMsg.data(), hMsg.size());

    send_seq_.store(1, std::memory_order_relaxed);
    replay_.Reset();
    established_.store(true, std::memory_order_release);
    return true;
}

size_t HostCryptoSession::SealPacketInto(
    uint8_t packetType,
    bool relayed,
    const uint8_t* payload,
    size_t payloadLen,
    uint8_t* outBuf,
    size_t outCap) {
    if (!established_.load(std::memory_order_acquire)) return 0;
    size_t total = AETHER_HEADER_SIZE + payloadLen + AETHER_TAG_SIZE;
    if (outCap < total) return 0;

    AetherHeader hdr{};
    hdr.magic = AETHER_MAGIC;
    hdr.version_flags = static_cast<uint8_t>((AETHER_PROTOCOL_VERSION << 4) | AETHER_FLAG_ENCRYPTED | (relayed ? AETHER_FLAG_RELAYED : 0));
    hdr.packet_type = packetType;
    hdr.direction = AETHER_DIR_HOST_TO_CLIENT;
    hdr.seq = send_seq_.fetch_add(1, std::memory_order_relaxed);
    hdr.session_id = session_id_.load(std::memory_order_relaxed);
    std::memcpy(outBuf, &hdr, sizeof(hdr));

    Nonce12 nonce = MakeNonce(hdr.direction, hdr.seq);
    Tag16 tag{};
    AeadEncryptIetf(
        h2c_key_,
        nonce,
        outBuf, AETHER_HEADER_SIZE,
        payload, payloadLen,
        outBuf + AETHER_HEADER_SIZE,
        tag);
    std::memcpy(outBuf + AETHER_HEADER_SIZE + payloadLen, tag.data(), AETHER_TAG_SIZE);
    return total;
}

std::vector<uint8_t> HostCryptoSession::SealPacket(
    uint8_t packetType,
    bool relayed,
    const uint8_t* payload,
    size_t payloadLen) {
    std::vector<uint8_t> out(AETHER_HEADER_SIZE + payloadLen + AETHER_TAG_SIZE);
    size_t written = SealPacketInto(packetType, relayed, payload, payloadLen, out.data(), out.size());
    out.resize(written);
    return out;
}

bool HostCryptoSession::OpenPacket(
    const uint8_t* wire,
    size_t wireLen,
    AetherHeader& outHeader,
    std::vector<uint8_t>& outPlaintext) {
    if (!established_.load(std::memory_order_acquire)) return false;
    if (wireLen < AETHER_HEADER_SIZE + AETHER_TAG_SIZE) return false;

    std::memcpy(&outHeader, wire, sizeof(outHeader));
    if (outHeader.magic != AETHER_MAGIC) return false;
    if ((outHeader.version_flags >> 4) != AETHER_PROTOCOL_VERSION) return false;
    if ((outHeader.version_flags & AETHER_FLAG_ENCRYPTED) == 0) return false;
    if (outHeader.direction != AETHER_DIR_CLIENT_TO_HOST) return false;
    if (outHeader.session_id != session_id_.load(std::memory_order_relaxed)) return false;
    if (!replay_.WouldAccept(outHeader.seq)) return false;

    size_t ctLen = wireLen - AETHER_HEADER_SIZE - AETHER_TAG_SIZE;
    Tag16 tag{};
    std::memcpy(tag.data(), wire + AETHER_HEADER_SIZE + ctLen, AETHER_TAG_SIZE);

    outPlaintext.resize(ctLen);
    Nonce12 nonce = MakeNonce(outHeader.direction, outHeader.seq);
    bool ok = AeadDecryptIetf(
        c2h_key_,
        nonce,
        wire, AETHER_HEADER_SIZE,
        wire + AETHER_HEADER_SIZE, ctLen,
        tag,
        outPlaintext.data());
    if (!ok) {
        outPlaintext.clear();
        return false;
    }

    replay_.Accept(outHeader.seq);
    return true;
}

} // namespace aether
