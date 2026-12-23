#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

// AES-128-CBC and SHA for the converter. The AES tables work on whole big-endian words, which is how the
// Wii U's processor stores them, so nothing has to be swapped there.
using Key = std::array<uint8_t, 16>;
using Sha1 = std::array<uint8_t, 20>;
using Sha256 = std::array<uint8_t, 32>;

inline uint32_t be32(const void *p) {
    uint32_t v;
    memcpy(&v, p, 4);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    v = __builtin_bswap32(v);
#endif
    return v;
}
inline void put32(void *p, uint32_t v) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    v = __builtin_bswap32(v);
#endif
    memcpy(p, &v, 4);
}
inline uint16_t be16(const uint8_t *p) { return (uint16_t) (p[0] << 8 | p[1]); }
inline void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) v;
}
inline uint64_t be64(const uint8_t *p) { return (uint64_t) be32(p) << 32 | be32(p + 4); }
inline void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t) (v >> 32));
    put32(p + 4, (uint32_t) v);
}

class Aes {
public:
    explicit Aes(const uint8_t *key);
    // `size` is a multiple of 16. `in` and `out` may be the same buffer. The IV is not changed.
    void encrypt(const uint8_t *iv, const uint8_t *in, uint8_t *out, size_t size) const;
    void decrypt(const uint8_t *iv, const uint8_t *in, uint8_t *out, size_t size) const;

private:
    uint32_t enc[44], dec[44];
};

Sha1 sha1(const void *data, size_t size);
Sha256 sha256(const void *data, size_t size);

// Regenerates a Wii U title's decrypted title key from its Title ID alone, the way NUSspli and WiiUDownloader do,
// so a title with no public ticket on NUS can be downloaded without the user supplying a key. `password` is the
// per-title seed; the default "mypass" is the one almost every title uses. The result is the plain title key: a
// ticket then encrypts it with the Wii U common key.
Key wiiuTitleKey(uint64_t titleId, const char *password = "mypass");
