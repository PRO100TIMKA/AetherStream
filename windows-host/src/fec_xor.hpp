#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace aether {

// Lightweight zero-RTT group XOR FEC.
// Encodes K data shards into 1 parity shard containing [xor_len_le16][xor_bytes...].
// Recovers any single missing data shard inside a group instantaneously with no retransmit.
inline std::vector<uint8_t> BuildXorParityShard(const uint8_t* const* shards, const size_t* lens, size_t count) {
    size_t maxLen = 0;
    for (size_t i = 0; i < count; ++i) {
        if (lens[i] > maxLen) maxLen = lens[i];
    }
    std::vector<uint8_t> parity(2 + maxLen, 0);
    uint16_t lenXor = 0;
    for (size_t i = 0; i < count; ++i) {
        uint16_t l = static_cast<uint16_t>(lens[i]);
        lenXor ^= l;
        const uint8_t* s = shards[i];
        for (size_t j = 0; j < lens[i]; ++j) {
            parity[2 + j] ^= s[j];
        }
    }
    parity[0] = static_cast<uint8_t>(lenXor & 0xFF);
    parity[1] = static_cast<uint8_t>((lenXor >> 8) & 0xFF);
    return parity;
}

// Reconstructs a single missing shard inside a group from parity + present shards.
inline bool RecoverXorShard(
    const std::vector<uint8_t>& parity,
    const std::vector<const uint8_t*>& presentData,
    const std::vector<size_t>& presentLens,
    std::vector<uint8_t>& outRecovered) {
    if (parity.size() < 2) return false;
    size_t maxLen = parity.size() - 2;
    uint16_t lenXor = static_cast<uint16_t>(parity[0] | (parity[1] << 8));
    std::vector<uint8_t> work(parity.begin() + 2, parity.end());
    for (size_t i = 0; i < presentData.size(); ++i) {
        lenXor ^= static_cast<uint16_t>(presentLens[i]);
        size_t lim = std::min(maxLen, presentLens[i]);
        for (size_t j = 0; j < lim; ++j) {
            work[j] ^= presentData[i][j];
        }
    }
    if (lenXor > maxLen) return false;
    work.resize(lenXor);
    outRecovered = std::move(work);
    return true;
}

} // namespace aether
