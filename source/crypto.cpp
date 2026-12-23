#include "crypto.h"
#include <mbedtls/md.h>
#include <mbedtls/md5.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

namespace {
struct Tables {
    uint8_t sbox[256], inverse[256];
    uint32_t e[4][256], d[4][256];

    static uint8_t twice(uint8_t x) { return (uint8_t) (x << 1 ^ (x & 0x80 ? 0x1B : 0)); }
    static uint8_t multiply(uint8_t a, uint8_t b) {
        uint8_t r = 0;
        for (; b; b >>= 1, a = twice(a))
            if (b & 1) r ^= a;
        return r;
    }
    static uint32_t right(uint32_t v, int n) { return n ? v >> n | v << (32 - n) : v; }

    Tables() {
        uint8_t p = 1, q = 1; // q is always the inverse of p
        do {
            p = (uint8_t) (p ^ twice(p));
            q ^= (uint8_t) (q << 1);
            q ^= (uint8_t) (q << 2);
            q ^= (uint8_t) (q << 4);
            if (q & 0x80) q ^= 0x09;
            auto left = [&](int n) { return (uint8_t) (q << n | q >> (8 - n)); };
            sbox[p] = (uint8_t) (q ^ left(1) ^ left(2) ^ left(3) ^ left(4) ^ 0x63);
        } while (p != 1);
        sbox[0] = 0x63;
        for (int i = 0; i < 256; i++) inverse[sbox[i]] = (uint8_t) i;
        for (int i = 0; i < 256; i++) {
            const uint8_t s = sbox[i], v = inverse[i];
            const uint32_t a = (uint32_t) twice(s) << 24 | s << 16 | s << 8 | (twice(s) ^ s);
            const uint32_t b = (uint32_t) multiply(v, 14) << 24 | multiply(v, 9) << 16 | multiply(v, 13) << 8 | multiply(v, 11);
            for (int n = 0; n < 4; n++) {
                e[n][i] = right(a, n * 8);
                d[n][i] = right(b, n * 8);
            }
        }
    }
};
const Tables T;
} // namespace

Aes::Aes(const uint8_t *key) {
    for (int i = 0; i < 4; i++) enc[i] = be32(key + i * 4);
    uint8_t round = 1;
    for (int i = 4; i < 44; i++) {
        uint32_t t = enc[i - 1];
        if (i % 4 == 0) {
            t = (uint32_t) T.sbox[t >> 16 & 255] << 24 | T.sbox[t >> 8 & 255] << 16 | T.sbox[t & 255] << 8 | T.sbox[t >> 24];
            t ^= (uint32_t) round << 24;
            round = Tables::twice(round);
        }
        enc[i] = enc[i - 4] ^ t;
    }
    for (int r = 0; r <= 10; r++)
        for (int i = 0; i < 4; i++) {
            const uint32_t v = enc[(10 - r) * 4 + i];
            dec[r * 4 + i] = r == 0 || r == 10 ? v
                                               : T.d[0][T.sbox[v >> 24]] ^ T.d[1][T.sbox[v >> 16 & 255]] ^
                                                     T.d[2][T.sbox[v >> 8 & 255]] ^ T.d[3][T.sbox[v & 255]];
        }
}

void Aes::encrypt(const uint8_t *iv, const uint8_t *in, uint8_t *out, size_t size) const {
    uint32_t a = be32(iv), b = be32(iv + 4), c = be32(iv + 8), d = be32(iv + 12);
    const auto &E = T.e;
    for (; size >= 16; size -= 16, in += 16, out += 16) {
        const uint32_t *k = enc;
        a ^= be32(in) ^ k[0];
        b ^= be32(in + 4) ^ k[1];
        c ^= be32(in + 8) ^ k[2];
        d ^= be32(in + 12) ^ k[3];
        for (int r = 1; r < 10; r++) {
            k += 4;
            const uint32_t w = E[0][a >> 24] ^ E[1][b >> 16 & 255] ^ E[2][c >> 8 & 255] ^ E[3][d & 255] ^ k[0];
            const uint32_t x = E[0][b >> 24] ^ E[1][c >> 16 & 255] ^ E[2][d >> 8 & 255] ^ E[3][a & 255] ^ k[1];
            const uint32_t y = E[0][c >> 24] ^ E[1][d >> 16 & 255] ^ E[2][a >> 8 & 255] ^ E[3][b & 255] ^ k[2];
            const uint32_t z = E[0][d >> 24] ^ E[1][a >> 16 & 255] ^ E[2][b >> 8 & 255] ^ E[3][c & 255] ^ k[3];
            a = w, b = x, c = y, d = z;
        }
        const uint8_t *S = T.sbox;
        k += 4;
        const uint32_t w = ((uint32_t) S[a >> 24] << 24 | S[b >> 16 & 255] << 16 | S[c >> 8 & 255] << 8 | S[d & 255]) ^ k[0];
        const uint32_t x = ((uint32_t) S[b >> 24] << 24 | S[c >> 16 & 255] << 16 | S[d >> 8 & 255] << 8 | S[a & 255]) ^ k[1];
        const uint32_t y = ((uint32_t) S[c >> 24] << 24 | S[d >> 16 & 255] << 16 | S[a >> 8 & 255] << 8 | S[b & 255]) ^ k[2];
        const uint32_t z = ((uint32_t) S[d >> 24] << 24 | S[a >> 16 & 255] << 16 | S[b >> 8 & 255] << 8 | S[c & 255]) ^ k[3];
        put32(out, a = w);
        put32(out + 4, b = x);
        put32(out + 8, c = y);
        put32(out + 12, d = z);
    }
}

void Aes::decrypt(const uint8_t *iv, const uint8_t *in, uint8_t *out, size_t size) const {
    uint32_t p0 = be32(iv), p1 = be32(iv + 4), p2 = be32(iv + 8), p3 = be32(iv + 12);
    const auto &D = T.d;
    for (; size >= 16; size -= 16, in += 16, out += 16) {
        const uint32_t *k = dec;
        const uint32_t c0 = be32(in), c1 = be32(in + 4), c2 = be32(in + 8), c3 = be32(in + 12);
        uint32_t a = c0 ^ k[0], b = c1 ^ k[1], c = c2 ^ k[2], d = c3 ^ k[3];
        for (int r = 1; r < 10; r++) {
            k += 4;
            const uint32_t w = D[0][a >> 24] ^ D[1][d >> 16 & 255] ^ D[2][c >> 8 & 255] ^ D[3][b & 255] ^ k[0];
            const uint32_t x = D[0][b >> 24] ^ D[1][a >> 16 & 255] ^ D[2][d >> 8 & 255] ^ D[3][c & 255] ^ k[1];
            const uint32_t y = D[0][c >> 24] ^ D[1][b >> 16 & 255] ^ D[2][a >> 8 & 255] ^ D[3][d & 255] ^ k[2];
            const uint32_t z = D[0][d >> 24] ^ D[1][c >> 16 & 255] ^ D[2][b >> 8 & 255] ^ D[3][a & 255] ^ k[3];
            a = w, b = x, c = y, d = z;
        }
        const uint8_t *S = T.inverse;
        k += 4;
        put32(out, ((uint32_t) S[a >> 24] << 24 | S[d >> 16 & 255] << 16 | S[c >> 8 & 255] << 8 | S[b & 255]) ^ k[0] ^ p0);
        put32(out + 4, ((uint32_t) S[b >> 24] << 24 | S[a >> 16 & 255] << 16 | S[d >> 8 & 255] << 8 | S[c & 255]) ^ k[1] ^ p1);
        put32(out + 8, ((uint32_t) S[c >> 24] << 24 | S[b >> 16 & 255] << 16 | S[a >> 8 & 255] << 8 | S[d & 255]) ^ k[2] ^ p2);
        put32(out + 12, ((uint32_t) S[d >> 24] << 24 | S[c >> 16 & 255] << 16 | S[b >> 8 & 255] << 8 | S[a & 255]) ^ k[3] ^ p3);
        p0 = c0, p1 = c1, p2 = c2, p3 = c3;
    }
}

Sha1 sha1(const void *data, size_t size) {
    Sha1 out;
#if MBEDTLS_VERSION_MAJOR < 3
    mbedtls_sha1_ret(static_cast<const uint8_t *>(data), size, out.data());
#else
    mbedtls_sha1(static_cast<const uint8_t *>(data), size, out.data());
#endif
    return out;
}

Sha256 sha256(const void *data, size_t size) {
    Sha256 out;
#if MBEDTLS_VERSION_MAJOR < 3
    mbedtls_sha256_ret(static_cast<const uint8_t *>(data), size, out.data(), 0);
#else
    mbedtls_sha256(static_cast<const uint8_t *>(data), size, out.data(), 0);
#endif
    return out;
}

Key wiiuTitleKey(uint64_t titleId, const char *password) {
    // The scheme (from NUSspli): a salt is the MD5 of a fixed secret followed by the low 7 bytes of the Title ID;
    // the plain title key is that password stretched over the salt with PBKDF2-HMAC-SHA1 (20 rounds, 16 bytes).
    static const uint8_t secret[10] = {0xfd, 0x04, 0x01, 0x05, 0x06, 0x0b, 0x11, 0x1c, 0x2d, 0x49};
    uint8_t tid[8];
    put64(tid, titleId); // big-endian, so tid[1..7] are the Title ID's low 7 bytes
    uint8_t buf[17];
    memcpy(buf, secret, sizeof secret);
    memcpy(buf + 10, tid + 1, 7);
    uint8_t salt[16];
#if MBEDTLS_VERSION_MAJOR < 3
    mbedtls_md5_ret(buf, sizeof buf, salt);
#else
    mbedtls_md5(buf, sizeof buf, salt);
#endif

    Key out{};
    const auto *pw = reinterpret_cast<const unsigned char *>(password);
#if MBEDTLS_VERSION_MAJOR < 3
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), 1);
    const int rc = mbedtls_pkcs5_pbkdf2_hmac(&ctx, pw, strlen(password), salt, sizeof salt, 20, 16, out.data());
    mbedtls_md_free(&ctx);
#else
    const int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA1, pw, strlen(password), salt, sizeof salt, 20, 16,
                                                 out.data());
#endif
    if (rc != 0) out.fill(0);
    return out;
}
