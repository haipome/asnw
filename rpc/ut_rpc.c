/*
 * Description: ut_rpc, a simple rpc protocol on top of asnw: packet format
 *     History: yang@haipo.me, 2016/03/30, create
 */

# include <stdlib.h>
# include <string.h>
# include <time.h>
# include <assert.h>
# include <endian.h>
# include <unistd.h>

# include "ut_rpc.h"
# include "ut_crc32.h"

/* htole16/32/64 and le16/32/64toh come from <endian.h> */

/* whether rpc_send computes a checksum, see rpc_set_checksum */
static bool checksum = true;

void rpc_set_checksum(bool on)
{
    checksum = on;
}

int rpc_decode(nw_ses *ses, void *data, size_t max)
{
    if (max < RPC_PKG_HEAD_SIZE)
        return 0;

    rpc_pkg *pkg = data;
    if (le32toh(pkg->magic) != RPC_PKG_MAGIC)
        return -1;
    /* check body_size on its own first: the sum below is 32 bit and a
     * body_size near 4G would wrap around to a small, valid looking size */
    uint32_t body_size = le32toh(pkg->body_size);
    if (body_size > RPC_MAX_PKG_SIZE)
        return -2;
    uint32_t pkg_size = RPC_PKG_HEAD_SIZE + le16toh(pkg->ext_size) + body_size;
    if (pkg_size > RPC_MAX_PKG_SIZE)
        return -2;
    if (max < pkg_size)
        return 0;

    /* 0: the sender has computed none */
    uint32_t crc32 = le32toh(pkg->crc32);
    if (crc32 != 0) {
        pkg->crc32 = 0;
        if (crc32 != generate_crc32(data, pkg_size))
            return -3;
        pkg->crc32 = crc32;
    }

    pkg->magic     = le32toh(pkg->magic);
    pkg->command   = le32toh(pkg->command);
    pkg->pkg_type  = le16toh(pkg->pkg_type);
    pkg->ext_size  = le16toh(pkg->ext_size);
    pkg->result    = le32toh(pkg->result);
    pkg->sequence  = le32toh(pkg->sequence);
    pkg->req_id    = le64toh(pkg->req_id);
    pkg->body_size = le32toh(pkg->body_size);
    pkg->resv      = le32toh(pkg->resv);

    return pkg_size;
}

int rpc_pack_head(rpc_pkg *pkg, void *head)
{
    if (pkg->body_size > RPC_MAX_PKG_SIZE)
        return -1;
    if (RPC_PKG_HEAD_SIZE + pkg->ext_size + pkg->body_size > RPC_MAX_PKG_SIZE)
        return -1;

    rpc_pkg *out = head;
    memcpy(out, pkg, RPC_PKG_HEAD_SIZE);
    out->magic     = htole32(RPC_PKG_MAGIC);
    out->command   = htole32(pkg->command);
    out->pkg_type  = htole16(pkg->pkg_type);
    out->ext_size  = htole16(pkg->ext_size);
    out->result    = htole32(pkg->result);
    out->sequence  = htole32(pkg->sequence);
    out->req_id    = htole64(pkg->req_id);
    out->body_size = htole32(pkg->body_size);
    out->resv      = 0;

    /* the checksum is of the whole packet with this field at 0: ext and
     * body are read where they are */
    out->crc32 = 0;
    if (checksum) {
        uint32_t crc = update_crc32(0, head, RPC_PKG_HEAD_SIZE);
        if (pkg->ext_size)
            crc = update_crc32(crc, pkg->ext, pkg->ext_size);
        if (pkg->body_size)
            crc = update_crc32(crc, pkg->body, pkg->body_size);
        out->crc32 = htole32(crc);
    }
    return 0;
}

void *rpc_pack(rpc_pkg *pkg, void *small, size_t small_size, uint32_t *size)
{
    char head[RPC_PKG_HEAD_SIZE];
    if (rpc_pack_head(pkg, head) < 0)
        return NULL;

    uint32_t pkg_size = RPC_PKG_HEAD_SIZE + pkg->ext_size + pkg->body_size;
    void *buf = small;
    if (pkg_size > small_size) {
        buf = malloc(pkg_size);
        if (buf == NULL)
            return NULL;
    }

    memcpy(buf, head, RPC_PKG_HEAD_SIZE);
    if (pkg->ext_size)
        memcpy(buf + RPC_PKG_HEAD_SIZE, pkg->ext, pkg->ext_size);
    if (pkg->body_size)
        memcpy(buf + RPC_PKG_HEAD_SIZE + pkg->ext_size, pkg->body, pkg->body_size);

    *size = pkg_size;
    return buf;
}

int rpc_send(nw_ses *ses, rpc_pkg *pkg)
{
    /* the packet is put together on the stack, a big one on the heap */
    char small[65536];
    uint32_t size;
    void *data = rpc_pack(pkg, small, sizeof(small), &size);
    if (data == NULL)
        return -1;
    int ret = nw_ses_send(ses, data, size);
    if (data != small)
        free(data);
    return ret;
}

double rpc_monotonic_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1000000000.0;
}

double current_timestamp(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1000000000.0;
}
