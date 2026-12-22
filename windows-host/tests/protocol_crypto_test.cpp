#include "crypto_session.hpp"
#include "fec_xor.hpp"
#include "ws_signaling.hpp"

#include <monocypher.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace aether;

static std::vector<uint8_t> FromHex(const char* hex) {
    std::vector<uint8_t> out;
    size_t n = std::strlen(hex);
    for (size_t i = 0; i + 1 < n; i += 2) {
        unsigned v = 0;
        std::sscanf(hex + i, "%02x", &v);
        out.push_back(static_cast<uint8_t>(v));
    }
    return out;
}

static bool TestRfc8439Vector() {
    auto keyVec = FromHex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    auto nonceVec = FromHex("070000004041424344454647");
    auto aad = FromHex("50515253c0c1c2c3c4c5c6c7");
    const char* ptStr =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    size_t ptLen = std::strlen(ptStr);
    auto expectedTag = FromHex("1ae10b594f09e26a7e902ecbd0600691");
    auto expectedCt = FromHex(
        "d31a8d34648e60db7b86afbc53ef7ec2"
        "a4aded51296e08fea9e2b5a736ee62d6"
        "3dbea45e8ca9671282fafb69da92728b"
        "1a71de0a9e060b2905d6a5b67ecd3b36"
        "92ddbd7f2d778b8c9803aee328091b58"
        "fab324e4fad675945585808b4831d7bc"
        "3ff4def08e4b7a9de576d26586cec64b"
        "6116");

    Key32 key{};
    Nonce12 nonce{};
    std::memcpy(key.data(), keyVec.data(), 32);
    std::memcpy(nonce.data(), nonceVec.data(), 12);

    std::vector<uint8_t> ct(ptLen);
    Tag16 tag{};
    AeadEncryptIetf(key, nonce, aad.data(), aad.size(),
                    reinterpret_cast<const uint8_t*>(ptStr), ptLen, ct.data(), tag);

    if (ct != expectedCt) {
        std::fprintf(stderr, "FAIL: RFC 8439 ciphertext mismatch\n");
        return false;
    }
    if (!ConstantTimeEqual(tag.data(), expectedTag.data(), 16)) {
        std::fprintf(stderr, "FAIL: RFC 8439 tag mismatch\n");
        return false;
    }

    std::vector<uint8_t> dec(ptLen);
    if (!AeadDecryptIetf(key, nonce, aad.data(), aad.size(), ct.data(), ct.size(), tag, dec.data())) {
        std::fprintf(stderr, "FAIL: RFC 8439 decrypt failed\n");
        return false;
    }
    if (std::memcmp(dec.data(), ptStr, ptLen) != 0) {
        std::fprintf(stderr, "FAIL: RFC 8439 plaintext mismatch\n");
        return false;
    }
    // Tamper check
    ct[0] ^= 0x01;
    if (AeadDecryptIetf(key, nonce, aad.data(), aad.size(), ct.data(), ct.size(), tag, dec.data())) {
        std::fprintf(stderr, "FAIL: Tampered ciphertext should be rejected\n");
        return false;
    }
    return true;
}

static bool TestHandshakeAndPacketRoundTrip() {
    HostCryptoSession host;
    host.ConfigureAuth("AB12CD34", "654321");

    // Simulate client side X25519 + HKDF
    Key32 cPriv{}, cPub{}, cNonce{};
    RandomBytes(cPriv.data(), 32);
    crypto_x25519_public_key(cPub.data(), cPriv.data());
    RandomBytes(cNonce.data(), 32);

    AetherHelloPayload hello{};
    std::memcpy(hello.pub_key, cPub.data(), 32);
    std::memcpy(hello.nonce, cNonce.data(), 32);
    hello.preferred_codec = AETHER_CODEC_H264;
    hello.preferred_fps = 60;
    hello.max_width = 1920;
    hello.max_height = 1080;
    hello.target_bitrate_kbps = 15000;

    AetherHelloAckPayload ack{};
    if (!host.ProcessHello(hello, AETHER_CODEC_H264, 60, 1920, 1080, 15000, true, ack)) {
        std::fprintf(stderr, "FAIL: ProcessHello failed\n");
        return false;
    }

    Key32 shared{};
    crypto_x25519(shared.data(), cPriv.data(), ack.pub_key);
    std::string hostCode = "AB12CD34";
    Key32 pinKey = DerivePinAuthKey("654321", hostCode);

    std::vector<uint8_t> transcript;
    transcript.insert(transcript.end(), hostCode.begin(), hostCode.end());
    transcript.insert(transcript.end(), cPub.begin(), cPub.end());
    transcript.insert(transcript.end(), cNonce.begin(), cNonce.end());
    transcript.insert(transcript.end(), ack.pub_key, ack.pub_key + 32);
    transcript.insert(transcript.end(), ack.nonce, ack.nonce + 32);
    Key32 tHash = Sha256(transcript.data(), transcript.size());

    uint8_t salt[64];
    std::memcpy(salt, pinKey.data(), 32);
    std::memcpy(salt + 32, tHash.data(), 32);
    Key32 prk = HkdfExtractSha256(salt, sizeof(salt), shared.data(), shared.size());
    auto c2hVec = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("c2h-key"), 7, 32);
    auto h2cVec = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("h2c-key"), 7, 32);
    auto cfgVec = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("confirm"), 7, 32);
    auto sidVec = HkdfExpandSha256(prk, reinterpret_cast<const uint8_t*>("session-id"), 10, 4);
    Key32 c2h{}, h2c{}, cKey{};
    uint32_t sid = 0;
    std::memcpy(c2h.data(), c2hVec.data(), 32);
    std::memcpy(h2c.data(), h2cVec.data(), 32);
    std::memcpy(cKey.data(), cfgVec.data(), 32);
    std::memcpy(&sid, sidVec.data(), 4);

    std::vector<uint8_t> cMsg = { 'c','l','i','e','n','t' };
    cMsg.insert(cMsg.end(), tHash.begin(), tHash.end());
    Key32 clientConfirm = HmacSha256(cKey.data(), 32, cMsg.data(), cMsg.size());

    Key32 hostConfirm{};
    if (!host.ProcessKeyConfirm(clientConfirm, hostConfirm)) {
        std::fprintf(stderr, "FAIL: ProcessKeyConfirm failed\n");
        return false;
    }

    // Host -> Client packet decrypt check
    const char* msg = "hello-ios";
    auto wireH2C = host.SealPacket(AETHER_PKT_PING, false, reinterpret_cast<const uint8_t*>(msg), std::strlen(msg));
    AetherHeader hHdr{};
    std::memcpy(&hHdr, wireH2C.data(), sizeof(hHdr));
    Nonce12 hNonce{};
    hNonce[0] = hHdr.direction;
    std::memcpy(hNonce.data() + 4, &hHdr.seq, 8);
    Tag16 hTag{};
    std::memcpy(hTag.data(), wireH2C.data() + wireH2C.size() - 16, 16);
    std::vector<uint8_t> ptOut(std::strlen(msg));
    if (!AeadDecryptIetf(h2c, hNonce, wireH2C.data(), 16, wireH2C.data() + 16, ptOut.size(), hTag, ptOut.data())) {
        std::fprintf(stderr, "FAIL: H2C decrypt failed\n");
        return false;
    }

    // Client -> Host packet + replay check
    std::vector<uint8_t> wireC2H(16 + 4 + 16);
    AetherHeader cHdr{};
    cHdr.magic = AETHER_MAGIC;
    cHdr.version_flags = (AETHER_PROTOCOL_VERSION << 4) | AETHER_FLAG_ENCRYPTED;
    cHdr.packet_type = AETHER_PKT_KEYFRAME_REQ;
    cHdr.direction = AETHER_DIR_CLIENT_TO_HOST;
    cHdr.seq = 1;
    cHdr.session_id = sid;
    std::memcpy(wireC2H.data(), &cHdr, 16);
    uint8_t body[4] = { 1, 2, 3, 4 };
    Nonce12 cNonce12{};
    cNonce12[0] = cHdr.direction;
    std::memcpy(cNonce12.data() + 4, &cHdr.seq, 8);
    Tag16 cTag{};
    AeadEncryptIetf(c2h, cNonce12, wireC2H.data(), 16, body, 4, wireC2H.data() + 16, cTag);
    std::memcpy(wireC2H.data() + 20, cTag.data(), 16);

    AetherHeader parsed{};
    std::vector<uint8_t> opened;
    if (!host.OpenPacket(wireC2H.data(), wireC2H.size(), parsed, opened)) {
        std::fprintf(stderr, "FAIL: OpenPacket failed\n");
        return false;
    }
    if (host.OpenPacket(wireC2H.data(), wireC2H.size(), parsed, opened)) {
        std::fprintf(stderr, "FAIL: Replay attack should be rejected\n");
        return false;
    }

    return true;
}

static bool TestReplayWindow() {
    ReplayWindow rw;
    if (!rw.WouldAccept(1)) return false;
    rw.Accept(1);
    if (rw.WouldAccept(1)) return false;
    rw.Accept(200);
    if (rw.WouldAccept(1)) return false;   // outside 128 window
    if (!rw.WouldAccept(150)) return false; // inside window
    rw.Accept(150);
    if (rw.WouldAccept(150)) return false;
    return true;
}

static bool TestXorFecRecovery() {
    // 4 variable-length shards (simulating last shard shorter than MTU)
    std::vector<uint8_t> s0 = { 0x10, 0x20, 0x30, 0x40, 0x50 };
    std::vector<uint8_t> s1 = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
    std::vector<uint8_t> s2 = { 0x01, 0x02, 0x03, 0x04, 0x05 };
    std::vector<uint8_t> s3 = { 0x99, 0x88 }; // shorter final shard

    const uint8_t* ptrs[4] = { s0.data(), s1.data(), s2.data(), s3.data() };
    size_t lens[4] = { s0.size(), s1.size(), s2.size(), s3.size() };
    auto parity = BuildXorParityShard(ptrs, lens, 4);

    // Drop shard 3 (variable length) and recover
    std::vector<const uint8_t*> present = { s0.data(), s1.data(), s2.data() };
    std::vector<size_t> pLens = { s0.size(), s1.size(), s2.size() };
    std::vector<uint8_t> recovered;
    if (!RecoverXorShard(parity, present, pLens, recovered) || recovered != s3) {
        std::fprintf(stderr, "FAIL: XOR FEC failed to recover shorter shard s3\n");
        return false;
    }

    // Drop shard 1 and recover
    present = { s0.data(), s2.data(), s3.data() };
    pLens = { s0.size(), s2.size(), s3.size() };
    if (!RecoverXorShard(parity, present, pLens, recovered) || recovered != s1) {
        std::fprintf(stderr, "FAIL: XOR FEC failed to recover middle shard s1\n");
        return false;
    }
    return true;
}

static bool TestUrlAndJsonHelpers() {
    auto u = ParseWsUrl("wss://relay.example.com:8443/ws");
    if (!u.valid || !u.secure || u.host != "relay.example.com" || u.port != 8443 || u.path != "/ws") return false;
    std::string j = R"({"type":"peer_matched","roomId":"abc-123","relayUdpPort":3479})";
    if (JsonGetString(j, "roomId") != "abc-123") return false;
    if (JsonGetInt(j, "relayUdpPort") != 3479) return false;
    return true;
}

int main() {
    if (!TestRfc8439Vector()) return 1;
    if (!TestHandshakeAndPacketRoundTrip()) return 2;
    if (!TestReplayWindow()) return 3;
    if (!TestXorFecRecovery()) return 4;
    if (!TestUrlAndJsonHelpers()) return 5;
    std::printf("PASS: All AetherStream Windows Host protocol/crypto/FEC tests succeeded.\n");
    return 0;
}
