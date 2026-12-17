/*
 * Self-contained UDP transport obfuscation & AEAD encryption layer for sscp-relay:
 *   - FIPS 180-4 SHA-256 KDF (direction-separated keys & salts from PSK)
 *   - RFC 8439 ChaCha20-Poly1305 AEAD (constant-time tag verification)
 *   - Outer DTLS 1.2 Application Data (13B: 17 fe fd 00 01 <seq48> <len16>)
 *     or TLS 1.2 Application Data (5B: 17 03 03 <len16>) header
 *   - Per-process 32-bit OS CSPRNG boot_id + 48-bit monotonic seq (80-bit unique nonce)
 *   - Encrypted random padding for small packets + 4096-bit sliding anti-replay window
 *   - Stateless AEAD-authenticated probe frames (zero replay-window perturbation)
 */
#ifndef SSCP_RELAY_OBFS_H
#define SSCP_RELAY_OBFS_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

enum obfs_mode {
    OBFS_NONE = 0,
    OBFS_DTLS = 1,
    OBFS_TLS  = 2
};

enum {
    OBFS_DTLS_HDR_LEN = 13,
    OBFS_TLS_HDR_LEN  = 5,
    OBFS_BOOT_LEN     = 4,
    OBFS_SEQ_LEN      = 6,
    OBFS_TAG_LEN      = 16,
    OBFS_MAX_PAD      = 64,
    OBFS_REPLAY_WORDS = 64,
    OBFS_REPLAY_BITS  = OBFS_REPLAY_WORDS * 64,
    /* Unwrap error codes (all < 0 for backwards compatibility). */
    OBFS_ERR_AUTH        = -1,
    OBFS_ERR_REPLAY_DUP  = -2,
    OBFS_ERR_REPLAY_LATE = -3,
    /* Stateless encrypted Port-Lottery probe framing (fd == 0 + "SPLT"). */
    OBFS_PROBE_LEN       = 24,
    /* Worst-case overhead: 13B DTLS + 4B boot_id + 1B pad_len + 64B pad + 16B tag = 98B */
    OBFS_MAX_OVERHEAD = OBFS_DTLS_HDR_LEN + OBFS_BOOT_LEN + 1 + OBFS_MAX_PAD + OBFS_TAG_LEN
};

static int obfs_is_probe_payload(const uint8_t *pt, size_t len) {
    return len >= OBFS_PROBE_LEN &&
           pt[0] == 0 && pt[1] == 0 && pt[2] == 0 && pt[3] == 0 &&
           pt[4] == 'S' && pt[5] == 'P' && pt[6] == 'L' && pt[7] == 'T';
}

/* ---------- OS CSPRNG ---------- */

static int obfs_random_bytes(uint8_t *out, size_t len) {
#ifdef _WIN32
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextA(&prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
        return -1;
    BOOL ok = CryptGenRandom(prov, (DWORD)len, out);
    CryptReleaseContext(prov, 0);
    return ok ? 0 : -1;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, out + got, len - got);
        if (n <= 0) { close(fd); return -1; }
        got += (size_t)n;
    }
    close(fd);
    return 0;
#endif
}

/* ---------- Byte-order helpers ---------- */

static uint32_t obfs_load32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void obfs_store32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
    p[2] = (uint8_t)((v >> 16) & 0xffU);
    p[3] = (uint8_t)((v >> 24) & 0xffU);
}
static void obfs_store64_le(uint8_t *p, uint64_t v) {
    obfs_store32_le(p, (uint32_t)(v & 0xffffffffU));
    obfs_store32_le(p + 4, (uint32_t)(v >> 32));
}
static uint32_t obfs_load32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void obfs_store32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffU);
    p[1] = (uint8_t)((v >> 16) & 0xffU);
    p[2] = (uint8_t)((v >> 8) & 0xffU);
    p[3] = (uint8_t)(v & 0xffU);
}
static void obfs_store48_be(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)((v >> 40) & 0xffU);
    p[1] = (uint8_t)((v >> 32) & 0xffU);
    p[2] = (uint8_t)((v >> 24) & 0xffU);
    p[3] = (uint8_t)((v >> 16) & 0xffU);
    p[4] = (uint8_t)((v >> 8) & 0xffU);
    p[5] = (uint8_t)(v & 0xffU);
}
static uint64_t obfs_load48_be(const uint8_t *p) {
    return ((uint64_t)p[0] << 40) | ((uint64_t)p[1] << 32) |
           ((uint64_t)p[2] << 24) | ((uint64_t)p[3] << 16) |
           ((uint64_t)p[4] << 8) | (uint64_t)p[5];
}
static uint32_t obfs_rotl32(uint32_t v, unsigned n) {
    return (v << n) | (v >> (32U - n));
}
static uint32_t obfs_rotr32(uint32_t v, unsigned n) {
    return (v >> n) | (v << (32U - n));
}
static int obfs_ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* ---------- FIPS 180-4 SHA-256 ---------- */

static void obfs_sha256_compress(uint32_t state[8], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
        0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = obfs_load32_be(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = obfs_rotr32(w[i - 15], 7) ^ obfs_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = obfs_rotr32(w[i - 2], 17) ^ obfs_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = obfs_rotr32(e, 6) ^ obfs_rotr32(e, 11) ^ obfs_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = obfs_rotr32(a, 2) ^ obfs_rotr32(a, 13) ^ obfs_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void obfs_sha256(const uint8_t *msg, size_t len, uint8_t out[32]) {
    uint32_t state[8] = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
    };
    size_t off = 0;
    while (len - off >= 64) {
        obfs_sha256_compress(state, msg + off);
        off += 64;
    }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - off;
    if (rem) memcpy(tail, msg + off, rem);
    tail[rem] = 0x80;
    size_t total = rem < 56 ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8U;
    obfs_store32_be(tail + total - 8, (uint32_t)(bits >> 32));
    obfs_store32_be(tail + total - 4, (uint32_t)(bits & 0xffffffffU));
    obfs_sha256_compress(state, tail);
    if (total == 128) obfs_sha256_compress(state, tail + 64);
    for (int i = 0; i < 8; ++i) obfs_store32_be(out + i * 4, state[i]);
}

static void obfs_kdf(const char *label, const char *psk, uint8_t out[32]) {
    size_t ll = strlen(label), pl = strlen(psk);
    uint8_t *buf = (uint8_t *)malloc(ll + pl + 1);
    if (!buf) { memset(out, 0, 32); return; }
    memcpy(buf, label, ll);
    memcpy(buf + ll, psk, pl);
    obfs_sha256(buf, ll + pl, out);
    memset(buf, 0, ll + pl);
    free(buf);
}

/* ---------- RFC 8439 ChaCha20 ---------- */

#define OBFS_QR(a, b, c, d) do { \
    a += b; d ^= a; d = obfs_rotl32(d, 16); \
    c += d; b ^= c; b = obfs_rotl32(b, 12); \
    a += b; d ^= a; d = obfs_rotl32(d, 8);  \
    c += d; b ^= c; b = obfs_rotl32(b, 7);  \
} while (0)

static void obfs_chacha20_block(const uint8_t key[32], uint32_t counter,
                                const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t s[16];
    s[0]  = 0x61707865U; s[1]  = 0x3320646eU; s[2]  = 0x79622d32U; s[3]  = 0x6b206574U;
    for (int i = 0; i < 8; ++i) s[4 + i] = obfs_load32_le(key + i * 4);
    s[12] = counter;
    s[13] = obfs_load32_le(nonce + 0);
    s[14] = obfs_load32_le(nonce + 4);
    s[15] = obfs_load32_le(nonce + 8);

    uint32_t x[16];
    memcpy(x, s, sizeof(x));
    for (int i = 0; i < 10; ++i) {
        OBFS_QR(x[0], x[4], x[8],  x[12]);
        OBFS_QR(x[1], x[5], x[9],  x[13]);
        OBFS_QR(x[2], x[6], x[10], x[14]);
        OBFS_QR(x[3], x[7], x[11], x[15]);
        OBFS_QR(x[0], x[5], x[10], x[15]);
        OBFS_QR(x[1], x[6], x[11], x[12]);
        OBFS_QR(x[2], x[7], x[8],  x[13]);
        OBFS_QR(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; ++i) obfs_store32_le(out + i * 4, x[i] + s[i]);
}

static void obfs_chacha20_xor(const uint8_t key[32], uint32_t counter,
                              const uint8_t nonce[12],
                              const uint8_t *in, uint8_t *out, size_t len) {
    uint8_t block[64];
    size_t off = 0;
    while (off < len) {
        obfs_chacha20_block(key, counter++, nonce, block);
        size_t chunk = len - off < 64 ? len - off : 64;
        for (size_t i = 0; i < chunk; ++i) out[off + i] = (uint8_t)(in[off + i] ^ block[i]);
        off += chunk;
    }
    memset(block, 0, sizeof(block));
}

/* ---------- RFC 8439 Poly1305 (26-bit limb arithmetic, portable C99) ---------- */

struct obfs_poly1305 {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t  buf[16];
    size_t   leftover;
};

static void obfs_poly1305_init(struct obfs_poly1305 *st, const uint8_t key[32]) {
    memset(st, 0, sizeof(*st));
    st->r[0] = (obfs_load32_le(key +  0)      ) & 0x3ffffffU;
    st->r[1] = (obfs_load32_le(key +  3) >>  2) & 0x3ffff03U;
    st->r[2] = (obfs_load32_le(key +  6) >>  4) & 0x3ffc0ffU;
    st->r[3] = (obfs_load32_le(key +  9) >>  6) & 0x3f03fffU;
    st->r[4] = (obfs_load32_le(key + 12) >>  8) & 0x00fffffU;
    st->pad[0] = obfs_load32_le(key + 16);
    st->pad[1] = obfs_load32_le(key + 20);
    st->pad[2] = obfs_load32_le(key + 24);
    st->pad[3] = obfs_load32_le(key + 28);
}

static void obfs_poly1305_blocks(struct obfs_poly1305 *st, const uint8_t *m,
                                 size_t bytes, uint32_t hibit) {
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5U, s2 = r2 * 5U, s3 = r3 * 5U, s4 = r4 * 5U;
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];

    while (bytes >= 16) {
        h0 += (obfs_load32_le(m +  0)      ) & 0x3ffffffU;
        h1 += (obfs_load32_le(m +  3) >>  2) & 0x3ffffffU;
        h2 += (obfs_load32_le(m +  6) >>  4) & 0x3ffffffU;
        h3 += (obfs_load32_le(m +  9) >>  6) & 0x3ffffffU;
        h4 += (obfs_load32_le(m + 12) >>  8) | hibit;

        uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
        uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
        uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
        uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
        uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

        uint32_t c;
        c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffffU; d1 += c;
        c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffffU; d2 += c;
        c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffffU; d3 += c;
        c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffffU; d4 += c;
        c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffffU;
        h0 += c * 5U;
        c = h0 >> 26; h0 &= 0x3ffffffU; h1 += c;

        m += 16;
        bytes -= 16;
    }
    st->h[0] = h0; st->h[1] = h1; st->h[2] = h2; st->h[3] = h3; st->h[4] = h4;
}

static void obfs_poly1305_update(struct obfs_poly1305 *st, const uint8_t *m, size_t bytes) {
    if (st->leftover) {
        size_t want = 16 - st->leftover;
        if (want > bytes) want = bytes;
        memcpy(st->buf + st->leftover, m, want);
        bytes -= want;
        m += want;
        st->leftover += want;
        if (st->leftover < 16) return;
        obfs_poly1305_blocks(st, st->buf, 16, 1U << 24);
        st->leftover = 0;
    }
    if (bytes >= 16) {
        size_t want = bytes & ~(size_t)15;
        obfs_poly1305_blocks(st, m, want, 1U << 24);
        m += want;
        bytes -= want;
    }
    if (bytes) {
        memcpy(st->buf, m, bytes);
        st->leftover = bytes;
    }
}

static void obfs_poly1305_finish(struct obfs_poly1305 *st, uint8_t mac[16]) {
    if (st->leftover) {
        size_t i = st->leftover;
        st->buf[i++] = 1;
        while (i < 16) st->buf[i++] = 0;
        obfs_poly1305_blocks(st, st->buf, 16, 0);
    }
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c;
    c = h1 >> 26; h1 &= 0x3ffffffU; h2 += c;
    c = h2 >> 26; h2 &= 0x3ffffffU; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffffU; h4 += c;
    c = h4 >> 26; h4 &= 0x3ffffffU; h0 += c * 5U;
    c = h0 >> 26; h0 &= 0x3ffffffU; h1 += c;

    uint32_t g0 = h0 + 5U; c = g0 >> 26; g0 &= 0x3ffffffU;
    uint32_t g1 = h1 + c;  c = g1 >> 26; g1 &= 0x3ffffffU;
    uint32_t g2 = h2 + c;  c = g2 >> 26; g2 &= 0x3ffffffU;
    uint32_t g3 = h3 + c;  c = g3 >> 26; g3 &= 0x3ffffffU;
    uint32_t g4 = h4 + c - (1U << 26);

    uint32_t mask = (g4 >> 31) - 1U;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    h0 = ((h0      ) | (h1 << 26)) & 0xffffffffU;
    h1 = ((h1 >>  6) | (h2 << 20)) & 0xffffffffU;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffU;
    h3 = ((h3 >> 18) | (h4 <<  8)) & 0xffffffffU;

    uint64_t f;
    f = (uint64_t)h0 + st->pad[0];               h0 = (uint32_t)f;
    f = (uint64_t)h1 + st->pad[1] + (f >> 32);   h1 = (uint32_t)f;
    f = (uint64_t)h2 + st->pad[2] + (f >> 32);   h2 = (uint32_t)f;
    f = (uint64_t)h3 + st->pad[3] + (f >> 32);   h3 = (uint32_t)f;

    obfs_store32_le(mac +  0, h0);
    obfs_store32_le(mac +  4, h1);
    obfs_store32_le(mac +  8, h2);
    obfs_store32_le(mac + 12, h3);
    memset(st, 0, sizeof(*st));
}

/* ---------- RFC 8439 AEAD ChaCha20-Poly1305 ---------- */

static void obfs_aead_tag(const uint8_t key[32], const uint8_t nonce[12],
                          const uint8_t *aad, size_t aad_len,
                          const uint8_t *ct, size_t ct_len,
                          uint8_t tag[16]) {
    static const uint8_t zeros[16] = {0};
    uint8_t poly_key[64];
    obfs_chacha20_block(key, 0, nonce, poly_key);

    struct obfs_poly1305 p;
    obfs_poly1305_init(&p, poly_key);
    if (aad_len) {
        obfs_poly1305_update(&p, aad, aad_len);
        size_t rem = aad_len & 15U;
        if (rem) obfs_poly1305_update(&p, zeros, 16 - rem);
    }
    if (ct_len) {
        obfs_poly1305_update(&p, ct, ct_len);
        size_t rem = ct_len & 15U;
        if (rem) obfs_poly1305_update(&p, zeros, 16 - rem);
    }
    uint8_t lens[16];
    obfs_store64_le(lens + 0, (uint64_t)aad_len);
    obfs_store64_le(lens + 8, (uint64_t)ct_len);
    obfs_poly1305_update(&p, lens, 16);
    obfs_poly1305_finish(&p, tag);
    memset(poly_key, 0, sizeof(poly_key));
}

static void obfs_aead_seal(const uint8_t key[32], const uint8_t nonce[12],
                           const uint8_t *aad, size_t aad_len,
                           const uint8_t *pt, size_t pt_len,
                           uint8_t *ct, uint8_t tag[16]) {
    obfs_chacha20_xor(key, 1, nonce, pt, ct, pt_len);
    obfs_aead_tag(key, nonce, aad, aad_len, ct, pt_len, tag);
}

static int obfs_aead_open(const uint8_t key[32], const uint8_t nonce[12],
                          const uint8_t *aad, size_t aad_len,
                          const uint8_t *ct, size_t ct_len,
                          const uint8_t tag[16], uint8_t *pt) {
    uint8_t expected[16];
    obfs_aead_tag(key, nonce, aad, aad_len, ct, ct_len, expected);
    if (!obfs_ct_equal(expected, tag, 16)) {
        memset(expected, 0, sizeof(expected));
        return -1;
    }
    obfs_chacha20_xor(key, 1, nonce, ct, pt, ct_len);
    memset(expected, 0, sizeof(expected));
    return 0;
}

/* ---------- High-level Relay Obfuscation Context ---------- */

struct obfs_ctx {
    enum obfs_mode mode;
    int is_server;
    uint8_t max_pad;
    uint8_t tx_key[32];
    uint8_t rx_key[32];
    uint8_t tx_salt[2];
    uint8_t rx_salt[2];
    uint8_t tx_boot[OBFS_BOOT_LEN];
    uint64_t tx_seq;
    /* 1024-bit sliding anti-replay window for authenticated peer packets. */
    int rx_replay_init;
    uint8_t rx_boot[OBFS_BOOT_LEN];
    uint64_t rx_max_seq;
    uint64_t rx_bitmap[OBFS_REPLAY_WORDS];
    uint32_t pad_rng;
};

static int obfs_ctx_init(struct obfs_ctx *ctx, enum obfs_mode mode, int is_server,
                         const char *psk, uint8_t max_pad) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->mode = mode;
    ctx->is_server = is_server;
    ctx->max_pad = max_pad > OBFS_MAX_PAD ? OBFS_MAX_PAD : max_pad;
    if (mode == OBFS_NONE) return 0;
    if (!psk || !psk[0]) return -1;

    uint8_t k_c2s[32], k_s2c[32], s_c2s[32], s_s2c[32];
    obfs_kdf("sscp-aead-v1:c2s:", psk, k_c2s);
    obfs_kdf("sscp-aead-v1:s2c:", psk, k_s2c);
    obfs_kdf("sscp-aead-v1:salt-c2s:", psk, s_c2s);
    obfs_kdf("sscp-aead-v1:salt-s2c:", psk, s_s2c);
    if (is_server) {
        memcpy(ctx->tx_key, k_s2c, 32);
        memcpy(ctx->rx_key, k_c2s, 32);
        memcpy(ctx->tx_salt, s_s2c, 2);
        memcpy(ctx->rx_salt, s_c2s, 2);
    } else {
        memcpy(ctx->tx_key, k_c2s, 32);
        memcpy(ctx->rx_key, k_s2c, 32);
        memcpy(ctx->tx_salt, s_c2s, 2);
        memcpy(ctx->rx_salt, s_s2c, 2);
    }
    memset(k_c2s, 0, sizeof(k_c2s));
    memset(k_s2c, 0, sizeof(k_s2c));
    memset(s_c2s, 0, sizeof(s_c2s));
    memset(s_s2c, 0, sizeof(s_s2c));

    uint8_t rnd[8];
    if (obfs_random_bytes(rnd, sizeof(rnd)) != 0) return -1;
    memcpy(ctx->tx_boot, rnd, OBFS_BOOT_LEN);
    ctx->pad_rng = obfs_load32_le(rnd + 4) | 1U;
    ctx->tx_seq = 1;
    return 0;
}

static uint32_t obfs_next_u32(struct obfs_ctx *ctx) {
    uint32_t x = ctx->pad_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    ctx->pad_rng = x ? x : 0x9e3779b9U;
    return ctx->pad_rng;
}

static void obfs_build_nonce(const uint8_t salt[2], const uint8_t boot[4],
                             uint64_t seq, uint8_t nonce[12]) {
    nonce[0] = salt[0];
    nonce[1] = salt[1];
    memcpy(nonce + 2, boot, 4);
    obfs_store48_be(nonce + 6, seq);
}

/*
 * Wrap & encrypt one SSCP packet into `out` (caller provides >= pt_len + OBFS_MAX_OVERHEAD).
 * Returns total wire length > 0 on success, or -1 on error.
 */
static int obfs_wrap(struct obfs_ctx *ctx, const uint8_t *pt, size_t pt_len,
                     uint8_t *out, size_t out_cap) {
    if (!ctx || ctx->mode == OBFS_NONE || pt_len == 0) return -1;
    uint64_t seq = ctx->tx_seq++;
    if (seq >= (UINT64_C(1) << 48)) return -1;

    /* Optional random padding for small packets (< 256 B) to blur ACK length fingerprints. */
    uint8_t pad = 0;
    if (ctx->max_pad > 0 && pt_len < 256)
        pad = (uint8_t)(obfs_next_u32(ctx) % ((uint32_t)ctx->max_pad + 1U));

    size_t inner_len = pt_len + (size_t)pad + 1U;
    size_t hdr_len = (ctx->mode == OBFS_DTLS) ? OBFS_DTLS_HDR_LEN : OBFS_TLS_HDR_LEN;
    size_t wire_nonce_len = (ctx->mode == OBFS_DTLS) ? OBFS_BOOT_LEN : (OBFS_BOOT_LEN + OBFS_SEQ_LEN);
    size_t rec_payload_len = wire_nonce_len + inner_len + OBFS_TAG_LEN;
    size_t total_len = hdr_len + rec_payload_len;
    if (total_len > out_cap || rec_payload_len > 65535U || inner_len > 2048U) return -1;

    /* 1. Outer header (also authenticated as AEAD AAD). */
    if (ctx->mode == OBFS_DTLS) {
        out[0] = 0x17; /* DTLS Application Data */
        out[1] = 0xFE; out[2] = 0xFD; /* DTLS 1.2 */
        out[3] = 0x00; out[4] = 0x01; /* epoch = 1 */
        obfs_store48_be(out + 5, seq);
        out[11] = (uint8_t)((rec_payload_len >> 8) & 0xffU);
        out[12] = (uint8_t)(rec_payload_len & 0xffU);
        memcpy(out + 13, ctx->tx_boot, OBFS_BOOT_LEN);
    } else {
        out[0] = 0x17; /* TLS Application Data */
        out[1] = 0x03; out[2] = 0x03; /* TLS 1.2 */
        out[3] = (uint8_t)((rec_payload_len >> 8) & 0xffU);
        out[4] = (uint8_t)(rec_payload_len & 0xffU);
        memcpy(out + 5, ctx->tx_boot, OBFS_BOOT_LEN);
        obfs_store48_be(out + 5 + OBFS_BOOT_LEN, seq);
    }

    /* 2. Build inner plaintext: [sscp_pkt][random pad bytes][1B pad_len]. */
    uint8_t inner[2048];
    memcpy(inner, pt, pt_len);
    for (size_t i = 0; i < pad; ++i) inner[pt_len + i] = (uint8_t)(obfs_next_u32(ctx) & 0xffU);
    inner[pt_len + pad] = pad;

    /* 3. Encrypt + authenticate (AAD = outer record header + wire nonce bytes). */
    uint8_t nonce[12];
    obfs_build_nonce(ctx->tx_salt, ctx->tx_boot, seq, nonce);
    size_t aad_len = hdr_len + wire_nonce_len;
    uint8_t *ct = out + aad_len;
    uint8_t *tag = ct + inner_len;
    obfs_aead_seal(ctx->tx_key, nonce, out, aad_len, inner, inner_len, ct, tag);
    memset(inner, 0, inner_len);
    return (int)total_len;
}

static void obfs_bitmap_shift_left(uint64_t bm[OBFS_REPLAY_WORDS], uint64_t shift) {
    if (shift >= OBFS_REPLAY_BITS) {
        memset(bm, 0, sizeof(uint64_t) * OBFS_REPLAY_WORDS);
        return;
    }
    unsigned word_shift = (unsigned)(shift >> 6);
    unsigned bit_shift = (unsigned)(shift & 63U);
    if (word_shift > 0) {
        for (int i = OBFS_REPLAY_WORDS - 1; i >= (int)word_shift; --i)
            bm[i] = bm[i - word_shift];
        for (unsigned i = 0; i < word_shift; ++i)
            bm[i] = 0ULL;
    }
    if (bit_shift > 0) {
        for (int i = OBFS_REPLAY_WORDS - 1; i > 0; --i)
            bm[i] = (bm[i] << bit_shift) | (bm[i - 1] >> (64U - bit_shift));
        bm[0] <<= bit_shift;
    }
}

static int obfs_replay_check_and_accept(struct obfs_ctx *ctx, const uint8_t boot[4], uint64_t seq) {
    if (seq == 0) return OBFS_ERR_AUTH;
    if (!ctx->rx_replay_init || memcmp(ctx->rx_boot, boot, OBFS_BOOT_LEN) != 0) {
        /* Authenticated packet from a fresh peer boot_id: reset window. */
        memcpy(ctx->rx_boot, boot, OBFS_BOOT_LEN);
        ctx->rx_max_seq = seq;
        memset(ctx->rx_bitmap, 0, sizeof(ctx->rx_bitmap));
        ctx->rx_bitmap[0] = 1ULL;
        ctx->rx_replay_init = 1;
        return 0;
    }
    if (seq > ctx->rx_max_seq) {
        uint64_t shift = seq - ctx->rx_max_seq;
        obfs_bitmap_shift_left(ctx->rx_bitmap, shift);
        ctx->rx_bitmap[0] |= 1ULL;
        ctx->rx_max_seq = seq;
        return 0;
    }
    uint64_t diff = ctx->rx_max_seq - seq;
    if (diff >= OBFS_REPLAY_BITS) return OBFS_ERR_REPLAY_LATE;
    unsigned w = (unsigned)(diff >> 6);
    uint64_t mask = UINT64_C(1) << (unsigned)(diff & 63U);
    if (ctx->rx_bitmap[w] & mask) return OBFS_ERR_REPLAY_DUP;
    ctx->rx_bitmap[w] |= mask;
    return 0;
}

/*
 * Verify & decrypt one wire datagram into `pt_out` (caller provides >= wire_len).
 * Returns decrypted payload length > 0 on success, or OBFS_ERR_* (< 0) on failure.
 * Stateless probe frames (obfs_is_probe_payload) are authenticated & decrypted
 * without perturbing the active session's sliding replay window.
 */
static int obfs_unwrap(struct obfs_ctx *ctx, const uint8_t *wire, size_t wire_len,
                       uint8_t *pt_out, size_t pt_cap) {
    if (!ctx || ctx->mode == OBFS_NONE) return OBFS_ERR_AUTH;
    size_t hdr_len, wire_nonce_len;
    const uint8_t *boot;
    uint64_t seq;
    uint16_t rec_len;

    if (ctx->mode == OBFS_DTLS) {
        hdr_len = OBFS_DTLS_HDR_LEN;
        wire_nonce_len = OBFS_BOOT_LEN;
        if (wire_len < hdr_len + wire_nonce_len + 1 + OBFS_TAG_LEN) return OBFS_ERR_AUTH;
        if (wire[0] != 0x17 || wire[1] != 0xFE || wire[2] != 0xFD ||
            wire[3] != 0x00 || wire[4] != 0x01) return OBFS_ERR_AUTH;
        seq = obfs_load48_be(wire + 5);
        rec_len = (uint16_t)(((uint16_t)wire[11] << 8) | wire[12]);
        boot = wire + 13;
    } else {
        hdr_len = OBFS_TLS_HDR_LEN;
        wire_nonce_len = OBFS_BOOT_LEN + OBFS_SEQ_LEN;
        if (wire_len < hdr_len + wire_nonce_len + 1 + OBFS_TAG_LEN) return OBFS_ERR_AUTH;
        if (wire[0] != 0x17 || wire[1] != 0x03 || wire[2] != 0x03) return OBFS_ERR_AUTH;
        rec_len = (uint16_t)(((uint16_t)wire[3] << 8) | wire[4]);
        boot = wire + 5;
        seq = obfs_load48_be(wire + 5 + OBFS_BOOT_LEN);
    }

    if ((size_t)rec_len + hdr_len != wire_len) return OBFS_ERR_AUTH;
    size_t aad_len = hdr_len + wire_nonce_len;
    if (wire_len < aad_len + 1 + OBFS_TAG_LEN) return OBFS_ERR_AUTH;
    size_t inner_len = wire_len - aad_len - OBFS_TAG_LEN;
    if (inner_len > pt_cap) return OBFS_ERR_AUTH;

    /* Authenticate & decrypt BEFORE mutating replay window! */
    uint8_t nonce[12];
    obfs_build_nonce(ctx->rx_salt, boot, seq, nonce);
    const uint8_t *ct = wire + aad_len;
    const uint8_t *tag = ct + inner_len;
    if (obfs_aead_open(ctx->rx_key, nonce, wire, aad_len, ct, inner_len, tag, pt_out) != 0)
        return OBFS_ERR_AUTH;

    uint8_t pad = pt_out[inner_len - 1];
    if ((size_t)pad + 1U >= inner_len) return OBFS_ERR_AUTH;
    size_t pt_len = inner_len - 1U - (size_t)pad;

    /* Authenticated Port-Lottery probe frames bypass session replay window mutation. */
    if (obfs_is_probe_payload(pt_out, pt_len))
        return (int)pt_len;

    int rc = obfs_replay_check_and_accept(ctx, boot, seq);
    if (rc != 0) return rc;

    return (int)pt_len;
}

#endif /* SSCP_RELAY_OBFS_H */
