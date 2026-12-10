#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// Plain SHA3 (FIPS 202 Keccak, pad10*1 with the 0x06 SHA3 domain suffix -- not SHAKE,
// which uses 0x1F). Windows CNG (BCrypt) has no SHA3 provider on most Windows 10/11
// builds, so crypt.hash("...", "sha3-224"/"sha3-256"/"sha3-384"/"sha3-512") needs its
// own implementation rather than depending on an OS feature that may not exist.
// Public, standard, non-proprietary algorithm -- not anything Roblox-specific.
namespace Sha3
{
    namespace detail
    {
        inline uint64_t Rotl64(uint64_t x, int n)
        {
            n &= 63;
            return n == 0 ? x : (x << n) | (x >> (64 - n));
        }

        constexpr uint64_t kRoundConstants[24] = {
            0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808AULL, 0x8000000080008000ULL,
            0x000000000000808BULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
            0x000000000000008AULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000AULL,
            0x000000008000808BULL, 0x800000000000008BULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
            0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800AULL, 0x800000008000000AULL,
            0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL
        };

        constexpr int kRotationOffsets[25] = {
            0, 1, 62, 28, 27,
            36, 44, 6, 55, 20,
            3, 10, 43, 25, 39,
            41, 45, 15, 21, 8,
            18, 2, 61, 56, 14
        };

        inline void KeccakF1600(uint64_t st[25])
        {
            for (int round = 0; round < 24; ++round)
            {
                uint64_t C[5], D[5];
                for (int x = 0; x < 5; ++x)
                    C[x] = st[x] ^ st[x + 5] ^ st[x + 10] ^ st[x + 15] ^ st[x + 20];
                for (int x = 0; x < 5; ++x)
                    D[x] = C[(x + 4) % 5] ^ Rotl64(C[(x + 1) % 5], 1);
                for (int x = 0; x < 5; ++x)
                    for (int y = 0; y < 5; ++y)
                        st[x + 5 * y] ^= D[x];

                uint64_t B[25];
                for (int x = 0; x < 5; ++x)
                {
                    for (int y = 0; y < 5; ++y)
                    {
                        int newX = y;
                        int newY = (2 * x + 3 * y) % 5;
                        B[newX + 5 * newY] = Rotl64(st[x + 5 * y], kRotationOffsets[x + 5 * y]);
                    }
                }

                for (int x = 0; x < 5; ++x)
                    for (int y = 0; y < 5; ++y)
                        st[x + 5 * y] = B[x + 5 * y] ^ ((~B[(x + 1) % 5 + 5 * y]) & B[(x + 2) % 5 + 5 * y]);

                st[0] ^= kRoundConstants[round];
            }
        }

        // outBits must be 224, 256, 384 or 512.
        inline std::vector<uint8_t> Hash(const std::string& data, int outBits)
        {
            const size_t rateBytes = 200 - static_cast<size_t>(2 * (outBits / 8));
            uint64_t state[25] = {}; // 200 bytes, naturally 8-byte aligned for KeccakF1600
            uint8_t* stateBytes = reinterpret_cast<uint8_t*>(state);

            size_t offset = 0;
            while (data.size() - offset >= rateBytes)
            {
                for (size_t i = 0; i < rateBytes; ++i)
                    stateBytes[i] ^= static_cast<uint8_t>(data[offset + i]);
                KeccakF1600(state);
                offset += rateBytes;
            }

            std::vector<uint8_t> lastBlock(rateBytes, 0);
            size_t remaining = data.size() - offset;
            if (remaining > 0)
                std::memcpy(lastBlock.data(), data.data() + offset, remaining);
            lastBlock[remaining] ^= 0x06;        // SHA3 domain-separation suffix (pad10*1 start)
            lastBlock[rateBytes - 1] ^= 0x80;    // final pad bit
            for (size_t i = 0; i < rateBytes; ++i)
                stateBytes[i] ^= lastBlock[i];
            KeccakF1600(state);

            return std::vector<uint8_t>(stateBytes, stateBytes + (outBits / 8));
        }
    }

    inline std::vector<uint8_t> Sha3_224(const std::string& data) { return detail::Hash(data, 224); }
    inline std::vector<uint8_t> Sha3_256(const std::string& data) { return detail::Hash(data, 256); }
    inline std::vector<uint8_t> Sha3_384(const std::string& data) { return detail::Hash(data, 384); }
    inline std::vector<uint8_t> Sha3_512(const std::string& data) { return detail::Hash(data, 512); }
}
