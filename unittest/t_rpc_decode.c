/*
 * Regression (rpc/rpc_pkg.c, fixed): the rpc_decode() length check used
 * to overflow. pkg_size = RPC_PKG_HEAD_SIZE + ext_size + body_size is a
 * uint32_t sum; with body_size close to 4G it wrapped to a small number,
 * passed the check of the size and - the sender controls the crc too -
 * the packet was accepted, handing the handler body_size = 0xFFFFFFxx with
 * a body pointer into a 1MB buffer.
 */
# include <pthread.h>
# include "common.h"
# include "rpc_pkg.h"

/* a well formed packet that does not start at a multiple of 8, as the
 * second packet in a read buffer does when the first has an odd size.
 * rpc_decode reads the header through a rpc_pkg pointer, which is allowed
 * at any address only because the struct is packed: without the pragma
 * UBSan stops here (regression). */
static void test_unaligned(void)
{
    char store[256];
    memset(store, 0, sizeof(store));
    for (int shift = 1; shift < 8; ++shift) {
        char *buf = store + shift;
        rpc_pkg head;
        memset(&head, 0, sizeof(head));
        head.magic = RPC_PKG_MAGIC;
        head.command = 7;
        head.sequence = 0x01020304;
        head.req_id = 0x1122334455667788ull;
        head.body_size = 5;
        memcpy(buf, &head, RPC_PKG_HEAD_SIZE);
        memcpy(buf + RPC_PKG_HEAD_SIZE, "hello", 5);
        head.checksum = rpc_checksum(rpc_checksum(0, buf, RPC_PKG_HEAD_SIZE), "hello", 5);
        memcpy(buf, &head, RPC_PKG_HEAD_SIZE);

        CHECK_EQ(rpc_decode(NULL, buf, RPC_PKG_HEAD_SIZE + 5), RPC_PKG_HEAD_SIZE + 5);
        rpc_pkg got;
        memcpy(&got, buf, RPC_PKG_HEAD_SIZE);
        CHECK_EQ(got.command, 7);
        CHECK_EQ(got.sequence, 0x01020304);
        CHECK(got.req_id == 0x1122334455667788ull);
        CHECK_EQ(got.body_size, 5);
        CHECK(got.checksum == head.checksum);
    }
}

/* rpc_pack_head writes the header that rpc_pack puts in front, and the
 * three pieces one after the other are a packet rpc_decode accepts. the
 * checksum is that of the header without it, then of ext, then of body */
static void test_pack_head(void)
{
    char ext[3] = "xyz";
    char body[13] = "hello, pieces";
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = 9;
    pkg.pkg_type = RPC_PKG_TYPE_PUSH;
    pkg.result = 4;
    pkg.sequence = 0x0a0b0c0d;
    pkg.req_id = 0x1122334455667788ull;
    pkg.ext = ext;
    pkg.ext_size = sizeof(ext);
    pkg.body = body;
    pkg.body_size = sizeof(body);
    pkg.resv = 77;                      /* not sent */
    rpc_pkg before = pkg;
    uint32_t total = RPC_PKG_HEAD_SIZE + sizeof(ext) + sizeof(body);

    for (int with = 1; with >= 0; --with) {
        rpc_set_checksum(with);
        char store[128];
        memset(store, 0x5a, sizeof(store));
        char *wire = store + 3;         /* not at a multiple of anything */
        CHECK_EQ(rpc_pack_head(&pkg, wire), 0);
        CHECK(memcmp(&pkg, &before, sizeof(pkg)) == 0);
        memcpy(wire + RPC_PKG_HEAD_SIZE, ext, sizeof(ext));
        memcpy(wire + RPC_PKG_HEAD_SIZE + sizeof(ext), body, sizeof(body));

        uint32_t size = 0;
        void *whole = rpc_pack(&pkg, &size);
        CHECK(whole != NULL);
        CHECK_EQ(size, total);
        CHECK(memcmp(whole, wire, total) == 0);

        rpc_pkg head;
        memcpy(&head, wire, RPC_PKG_HEAD_SIZE);
        uint32_t sent = le32toh(head.checksum);
        head.checksum = 0;
        uint32_t sum = rpc_checksum(0, &head, RPC_PKG_HEAD_SIZE);
        sum = rpc_checksum(sum, ext, sizeof(ext));
        sum = rpc_checksum(sum, body, sizeof(body));
        CHECK_EQ(sent, with ? sum : 0);
        CHECK(memcmp(wire, "beep", 4) == 0);
        CHECK_EQ(le32toh(head.resv), 0);

        CHECK_EQ(rpc_decode(NULL, wire, total), (int)total);
        rpc_pkg got;
        memcpy(&got, wire, RPC_PKG_HEAD_SIZE);
        CHECK_EQ(got.command, 9);
        CHECK_EQ(got.pkg_type, RPC_PKG_TYPE_PUSH);
        CHECK_EQ(got.result, 4);
        CHECK_EQ(got.sequence, 0x0a0b0c0d);
        CHECK(got.req_id == 0x1122334455667788ull);
        CHECK_EQ(got.ext_size, sizeof(ext));
        CHECK_EQ(got.body_size, sizeof(body));
    }
    rpc_set_checksum(true);

    /* a header and nothing else */
    rpc_pkg bare;
    memset(&bare, 0, sizeof(bare));
    bare.command = 1;
    char only[RPC_PKG_HEAD_SIZE];
    CHECK_EQ(rpc_pack_head(&bare, only), 0);
    CHECK_EQ(rpc_decode(NULL, only, sizeof(only)), (int)RPC_PKG_HEAD_SIZE);

    /* sizes that do not add up to 32 bits: nothing is read from body,
     * which is not there */
    bare.body_size = 0xFFFFFFF0u;
    CHECK_EQ(rpc_pack_head(&bare, only), -1);
}

/* rpc_pack puts a packet together in a buffer that every thread has for
 * itself: the same one each time on a thread, another one on another
 * thread, freed when that thread ends (the leak checkers look at that),
 * and one that grows when a packet is bigger than it */
static void *pack_on_thread(void *arg)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = 3;
    uint32_t size = 0;
    void *data = rpc_pack(&pkg, &size);
    CHECK_EQ(size, RPC_PKG_HEAD_SIZE);
    return data;
}

static void test_pack_buffer(void)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = 3;
    uint32_t size = 0;
    void *mine = rpc_pack(&pkg, &size);
    CHECK(mine != NULL);
    CHECK(rpc_pack(&pkg, &size) == mine);

    pthread_t thread;
    void *theirs = NULL;
    CHECK_EQ(pthread_create(&thread, NULL, pack_on_thread, NULL), 0);
    CHECK_EQ(pthread_join(thread, &theirs), 0);
    CHECK(theirs != NULL && theirs != mine);

    /* packets that grow: the buffer grows with them, and what was put
     * into it is right every time */
    static char filler[300000];
    for (size_t i = 0; i < sizeof(filler); ++i)
        filler[i] = (char)(i * 13 + 1);
    pkg.body = filler;
    for (uint32_t n = 1000; n <= sizeof(filler); n *= 3) {
        pkg.body_size = n;
        char *data = rpc_pack(&pkg, &size);
        CHECK(data != NULL);
        CHECK_EQ(size, RPC_PKG_HEAD_SIZE + n);
        CHECK(memcmp(data + RPC_PKG_HEAD_SIZE, filler, n) == 0);
        CHECK_EQ(rpc_decode(NULL, data, size), (int)size);
    }

    /* a packet of some megabytes: the buffer grows for it, and is the
     * one that is used from then on */
    uint32_t much = 3 * 1024 * 1024 + 5;
    char *body = malloc(much);
    CHECK(body != NULL);
    for (uint32_t i = 0; i < much; ++i)
        body[i] = (char)(i * 31 + 7);
    pkg.body = body;
    pkg.body_size = much;
    char *big = rpc_pack(&pkg, &size);
    CHECK(big != NULL);
    CHECK_EQ(size, RPC_PKG_HEAD_SIZE + much);
    CHECK(memcmp(big + RPC_PKG_HEAD_SIZE, body, much) == 0);
    CHECK_EQ(rpc_decode(NULL, big, size), (int)size);
    pkg.body = filler;
    pkg.body_size = 100;
    char *small = rpc_pack(&pkg, &size);
    CHECK(small == big);
    CHECK_EQ(size, RPC_PKG_HEAD_SIZE + 100);
    CHECK(memcmp(small + RPC_PKG_HEAD_SIZE, filler, 100) == 0);
    /* sizes that do not add up to 32 bits */
    pkg.body_size = 0xFFFFFFF0u;
    CHECK(rpc_pack(&pkg, &size) == NULL);
    free(body);
}

int main(void)
{
    test_unaligned();
    test_pack_head();
    test_pack_buffer();

    char buf[256];
    memset(buf, 0, sizeof(buf));
    rpc_pkg *pkg = (rpc_pkg *)buf;
    pkg->magic = RPC_PKG_MAGIC;
    pkg->command = 100;
    pkg->body_size = 0xFFFFFFF0u;       /* head(40) + 0 + this wraps to 24 */
    /* right for a packet of the size that this wraps to, 24 */
    uint32_t wrapped = (uint32_t)(RPC_PKG_HEAD_SIZE + pkg->body_size);
    pkg->checksum = rpc_checksum(0, buf, wrapped);

    int ret = rpc_decode(NULL, buf, RPC_PKG_HEAD_SIZE);
    fprintf(stderr, "rpc_decode(body_size=%u) = %d\n", pkg->body_size, ret);
    CHECK_EQ(ret, -2);

    /* how big a packet may be is what a buf of its connection holds,
     * the max_pkg_size of the cfg */
    nw_buf_pool pool;
    memset(&pool, 0, sizeof(pool));
    pool.size = 1024;
    nw_ses conn;
    memset(&conn, 0, sizeof(conn));
    conn.pool = &pool;
    memset(buf, 0, sizeof(buf));
    pkg->magic = RPC_PKG_MAGIC;
    pkg->body_size = 1024 - RPC_PKG_HEAD_SIZE + 1;          /* one byte too many */
    CHECK_EQ(rpc_decode(&conn, buf, RPC_PKG_HEAD_SIZE), -2);
    pkg->ext_size = 1;
    pkg->body_size = 1024 - RPC_PKG_HEAD_SIZE;              /* ext counts too */
    CHECK_EQ(rpc_decode(&conn, buf, RPC_PKG_HEAD_SIZE), -2);
    pkg->ext_size = 0;                                      /* exactly the maximum: wait for more */
    CHECK_EQ(rpc_decode(&conn, buf, RPC_PKG_HEAD_SIZE), 0);
    /* without a connection there is no such limit */
    pkg->body_size = 64 * 1024 * 1024;
    CHECK_EQ(rpc_decode(NULL, buf, RPC_PKG_HEAD_SIZE), 0);
    pkg->magic = 0;
    CHECK_EQ(rpc_decode(NULL, buf, RPC_PKG_HEAD_SIZE), -1);
    CHECK_EQ(rpc_decode(NULL, buf, RPC_PKG_HEAD_SIZE - 1), 0);

    /* a well formed packet, and the same one with a flipped bit */
    memset(buf, 0, sizeof(buf));
    pkg->magic = RPC_PKG_MAGIC;
    pkg->command = 7;
    pkg->ext_size = 2;
    pkg->body_size = 5;
    memcpy(buf + RPC_PKG_HEAD_SIZE, "exhello", 7);
    uint32_t sum = rpc_checksum(0, buf, RPC_PKG_HEAD_SIZE);
    pkg->checksum = rpc_checksum(rpc_checksum(sum, "ex", 2), "hello", 5);
    CHECK_EQ(rpc_decode(NULL, buf, sizeof(buf)), RPC_PKG_HEAD_SIZE + 7);
    buf[RPC_PKG_HEAD_SIZE + 3] ^= 1;
    CHECK_EQ(rpc_decode(NULL, buf, sizeof(buf)), -3);

    /* a checksum of 0: the sender has computed none, and nothing is verified.
     * the header is converted as usual */
    memset(buf, 0, sizeof(buf));
    pkg->magic = htole32(RPC_PKG_MAGIC);
    pkg->command = htole32(7);
    pkg->body_size = htole32(5);
    memcpy(buf + RPC_PKG_HEAD_SIZE, "hello", 5);
    CHECK_EQ(rpc_decode(NULL, buf, sizeof(buf)), RPC_PKG_HEAD_SIZE + 5);
    CHECK_EQ(pkg->command, 7);
    CHECK_EQ(pkg->checksum, 0);
    /* any other value is a checksum, and has to be the right one */
    memset(buf, 0, sizeof(buf));
    pkg->magic = htole32(RPC_PKG_MAGIC);
    pkg->body_size = htole32(5);
    pkg->checksum = htole32(1);
    memcpy(buf + RPC_PKG_HEAD_SIZE, "hello", 5);
    CHECK_EQ(rpc_decode(NULL, buf, sizeof(buf)), -3);
    return 0;
}
