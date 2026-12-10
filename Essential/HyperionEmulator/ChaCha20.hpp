#pragma once
// ChaCha20 stream cipher — RFC 7539, sigma "expand 32-byte k".
// Pure C++20, no external deps. Used by the page translator.
#include <cstdint>
#include <cstring>

namespace HyperionEmulator {

struct ChaCha20State {
    uint32_t s[16];
};

static inline uint32_t Rotl32(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

#define QR(a,b,c,d) \
    a += b; d ^= a; d = Rotl32(d,16); \
    c += d; b ^= c; b = Rotl32(b,12); \
    a += b; d ^= a; d = Rotl32(d, 8); \
    c += d; b ^= c; b = Rotl32(b, 7)

static inline void ChaCha20Block(const ChaCha20State& in, uint32_t out[16]) {
    uint32_t x[16];
    memcpy(x, in.s, 64);
    for (int i = 0; i < 10; ++i) {
        // columns
        QR(x[0],x[4],x[ 8],x[12]);
        QR(x[1],x[5],x[ 9],x[13]);
        QR(x[2],x[6],x[10],x[14]);
        QR(x[3],x[7],x[11],x[15]);
        // diagonals
        QR(x[0],x[5],x[10],x[15]);
        QR(x[1],x[6],x[11],x[12]);
        QR(x[2],x[7],x[ 8],x[13]);
        QR(x[3],x[4],x[ 9],x[14]);
    }
    for (int i = 0; i < 16; ++i)
        out[i] = x[i] + in.s[i];
}

#undef QR

// key: 32 bytes, nonce: 12 bytes, counter starts at 0 per RFC 7539.
static inline void ChaCha20Init(ChaCha20State& st,
                                const uint8_t key[32],
                                const uint8_t nonce[12],
                                uint32_t counter = 0)
{
    // sigma constant "expand 32-byte k"
    st.s[0]  = 0x61707865u;
    st.s[1]  = 0x3320646eu;
    st.s[2]  = 0x79622d32u;
    st.s[3]  = 0x6b206574u;
    memcpy(&st.s[4],  key,       16);
    memcpy(&st.s[8],  key + 16,  16);
    st.s[12] = counter;
    memcpy(&st.s[13], nonce, 12);
}

// XOR-encrypt/decrypt `len` bytes in-place. counter = block index for the page.
static inline void ChaCha20Crypt(const uint8_t key[32],
                                  const uint8_t nonce[12],
                                  uint32_t      startBlock,
                                  uint8_t*      data,
                                  size_t        len)
{
    ChaCha20State st;
    ChaCha20Init(st, key, nonce, startBlock);

    size_t off = 0;
    while (off < len) {
        uint32_t block[16];
        ChaCha20Block(st, block);
        st.s[12]++;

        size_t chunk = (len - off < 64) ? (len - off) : 64;
        const uint8_t* kb = reinterpret_cast<const uint8_t*>(block);
        for (size_t i = 0; i < chunk; ++i)
            data[off + i] ^= kb[i];
        off += chunk;
    }
}

} // namespace HyperionEmulator
