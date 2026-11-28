/* Official NIST SHA-256 & RFC 8439 Sec 2.8.2 ChaCha20-Poly1305 test vectors + obfs tests. */
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "obfs.h"

static void test_sha256_nist(void) {
    static const uint8_t expected[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t digest[32];
    obfs_sha256((const uint8_t *)"abc", 3, digest);
    assert(memcmp(digest, expected, 32) == 0);
}

/* Official RFC 8439 Section 2.8.2 AEAD_CHACHA20_POLY1305 Test Vector. */
static void test_rfc8439_aead_vector(void) {
    static const uint8_t key[32] = {
        0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
        0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f
    };
    static const uint8_t nonce[12] = {
        0x07,0x00,0x00,0x00,0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47
    };
    static const uint8_t aad[12] = {
        0x50,0x51,0x52,0x53,0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7
    };
    static const char plaintext[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    static const uint8_t expected_ct[114] = {
        0xd3,0x1a,0x8d,0x34,0x64,0x8e,0x60,0xdb,0x7b,0x86,0xaf,0xbc,0x53,0xef,0x7e,0xc2,
        0xa4,0xad,0xed,0x51,0x29,0x6e,0x08,0xfe,0xa9,0xe2,0xb5,0xa7,0x36,0xee,0x62,0xd6,
        0x3d,0xbe,0xa4,0x5e,0x8c,0xa9,0x67,0x12,0x82,0xfa,0xfb,0x69,0xda,0x92,0x72,0x8b,
        0x1a,0x71,0xde,0x0a,0x9e,0x06,0x0b,0x29,0x05,0xd6,0xa5,0xb6,0x7e,0xcd,0x3b,0x36,
        0x92,0xdd,0xbd,0x7f,0x2d,0x77,0x8b,0x8c,0x98,0x03,0xae,0xe3,0x28,0x09,0x1b,0x58,
        0xfa,0xb3,0x24,0xe4,0xfa,0xd6,0x75,0x94,0x55,0x85,0x80,0x8b,0x48,0x31,0xd7,0xbc,
        0x3f,0xf4,0xde,0xf0,0x8e,0x4b,0x7a,0x9d,0xe5,0x76,0xd2,0x65,0x86,0xce,0xc6,0x4b,
        0x61,0x16
    };
    static const uint8_t expected_tag[16] = {
        0x1a,0xe1,0x0b,0x59,0x4f,0x09,0xe2,0x6a,0x7e,0x90,0x2e,0xcb,0xd0,0x60,0x06,0x91
    };

    uint8_t ct[114], pt[114], tag[16];
    obfs_aead_seal(key, nonce, aad, sizeof(aad), (const uint8_t *)plaintext, 114, ct, tag);
    assert(memcmp(ct, expected_ct, 114) == 0);
    assert(memcmp(tag, expected_tag, 16) == 0);
    assert(obfs_aead_open(key, nonce, aad, sizeof(aad), ct, 114, tag, pt) == 0);
    assert(memcmp(pt, plaintext, 114) == 0);

    /* Flip 1 bit in AAD, ciphertext, and tag: all must fail. */
    uint8_t bad_aad[12]; memcpy(bad_aad, aad, 12); bad_aad[0] ^= 1;
    assert(obfs_aead_open(key, nonce, bad_aad, 12, ct, 114, tag, pt) != 0);
    ct[50] ^= 0x80;
    assert(obfs_aead_open(key, nonce, aad, 12, ct, 114, tag, pt) != 0);
    ct[50] ^= 0x80;
    tag[15] ^= 0x01;
    assert(obfs_aead_open(key, nonce, aad, 12, ct, 114, tag, pt) != 0);
}

static void test_obfs_mode(enum obfs_mode mode) {
    struct obfs_ctx cli, srv, wrong;
    assert(obfs_ctx_init(&cli, mode, 0, "super-secret-psk", 48) == 0);
    assert(obfs_ctx_init(&srv, mode, 1, "super-secret-psk", 48) == 0);
    assert(obfs_ctx_init(&wrong, mode, 1, "wrong-psk", 48) == 0);

    uint8_t msg[30];
    for (int i = 0; i < 30; ++i) msg[i] = (uint8_t)(0xA0 + i);
    uint8_t wire[2048], dec[2048];

    int wlen = obfs_wrap(&cli, msg, sizeof(msg), wire, sizeof(wire));
    assert(wlen > (int)sizeof(msg));
    if (mode == OBFS_DTLS) {
        assert(wire[0] == 0x17 && wire[1] == 0xFE && wire[2] == 0xFD);
    } else {
        assert(wire[0] == 0x17 && wire[1] == 0x03 && wire[2] == 0x03);
    }

    /* Reflection back to sender must fail (direction-separated keys). */
    assert(obfs_unwrap(&cli, wire, (size_t)wlen, dec, sizeof(dec)) < 0);
    /* Wrong PSK must fail. */
    assert(obfs_unwrap(&wrong, wire, (size_t)wlen, dec, sizeof(dec)) < 0);
    /* Legitimate unwrap must succeed. */
    int dlen = obfs_unwrap(&srv, wire, (size_t)wlen, dec, sizeof(dec));
    assert(dlen == (int)sizeof(msg));
    assert(memcmp(dec, msg, sizeof(msg)) == 0);
    /* Exact replay must be rejected. */
    assert(obfs_unwrap(&srv, wire, (size_t)wlen, dec, sizeof(dec)) < 0);

    /* Out-of-order delivery within 64-packet window must succeed. */
    uint8_t w2[2048], w3[2048];
    int l2 = obfs_wrap(&cli, msg, sizeof(msg), w2, sizeof(w2));
    int l3 = obfs_wrap(&cli, msg, sizeof(msg), w3, sizeof(w3));
    assert(obfs_unwrap(&srv, w3, (size_t)l3, dec, sizeof(dec)) == (int)sizeof(msg));
    assert(obfs_unwrap(&srv, w2, (size_t)l2, dec, sizeof(dec)) == (int)sizeof(msg));
    assert(obfs_unwrap(&srv, w2, (size_t)l2, dec, sizeof(dec)) < 0);
}

int main(void) {
    test_sha256_nist();
    test_rfc8439_aead_vector();
    test_obfs_mode(OBFS_DTLS);
    test_obfs_mode(OBFS_TLS);
    puts("PASS SHA-256 NIST + RFC 8439 ChaCha20-Poly1305 + DTLS/TLS AEAD/replay/pad");
    return 0;
}
