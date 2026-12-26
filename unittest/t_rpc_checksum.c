/*
 * rpc_checksum: the values of the format, so that it does not change by
 * accident and is the one of the README (which is where they are from); the
 * same bytes give the same value wherever they lie; and damage is seen.
 */
# include "common.h"
# include "rpc_pkg.h"

/* the same bytes, copied to every offset within 16 */
static void test_place(const unsigned char *buf)
{
    unsigned char store[400];
    for (size_t size = 0; size <= 300; ++size) {
        uint32_t sum = rpc_checksum(0, buf, size);
        for (size_t off = 1; off < 16; ++off) {
            memset(store, 0xa5, sizeof(store));
            memcpy(store + off, buf, size);
            CHECK_EQ(rpc_checksum(0, store + off, size), sum);
        }
    }
}

/* every single bit, and zeros added at the end, in bytes of all kinds */
static void test_damage(const unsigned char *buf)
{
    unsigned char data[320];
    for (int kind = 0; kind < 3; ++kind) {
        memcpy(data, buf, sizeof(data));
        if (kind > 0)
            memset(data, kind == 1 ? 0 : 0xff, sizeof(data));
        for (size_t size = 1; size <= 200; ++size) {
            uint32_t sum = rpc_checksum(0, data, size);
            for (size_t bit = 0; bit < size * 8; ++bit) {
                data[bit / 8] ^= 1 << (bit % 8);
                CHECK(rpc_checksum(0, data, size) != sum);
                data[bit / 8] ^= 1 << (bit % 8);
            }
            for (size_t more = 1; more <= 40; ++more)
                CHECK(rpc_checksum(0, data, size + more) != sum);
        }
    }

    /* what came before has its say after any bytes: a second half that makes
     * one factor 0 took it away once */
    unsigned char zero[16] = { 0 };
    uint64_t k = htole64(0xa0761d6478bd642full);
    memcpy(zero + 8, &k, 8);
    CHECK(rpc_checksum(1, zero, 16) != rpc_checksum(2, zero, 16));
    memcpy(data, buf, 32);
    memcpy(data + 16, zero, 16);
    uint32_t sum = rpc_checksum(0, data, 32);
    data[3] ^= 4;
    CHECK(rpc_checksum(0, data, 32) != sum);
}

int main(void)
{
    CHECK_EQ(rpc_checksum(0, "", 0), 0x620de9c0u);
    CHECK_EQ(rpc_checksum(0, "a", 1), 0x092ea5b3u);
    CHECK_EQ(rpc_checksum(0, "12345678", 8), 0x231b5731u);
    CHECK_EQ(rpc_checksum(0, "123456789", 9), 0x5607dfb6u);
    CHECK_EQ(rpc_checksum(0, "1234567890abcdef", 16), 0x16a14852u);
    CHECK_EQ(rpc_checksum(0, "The quick brown fox jumps over the lazy dog", 43), 0x35b35126u);
    CHECK_EQ(rpc_checksum(0xffffffffu, "123456789", 9), 0xa3b9884au);

    unsigned char *buf = malloc(4096 + 16);
    CHECK(buf != NULL);
    uint32_t seed = 12345;
    for (size_t i = 0; i < 4096 + 16; ++i) {
        seed = seed * 1103515245 + 12345;
        buf[i] = seed >> 16;
    }
    CHECK_EQ(rpc_checksum(0, buf, 4096), 0x5bcce735u);
    /* all sizes up to 300 at 16 places, each on top of the one before */
    uint32_t sum = 0;
    for (size_t off = 0; off < 16; ++off) {
        for (size_t size = 0; size <= 300; ++size)
            sum = rpc_checksum(sum, buf + off, size);
    }
    CHECK_EQ(sum, 0xb11df9c1u);

    test_place(buf);
    test_damage(buf);
    free(buf);
    return 0;
}
