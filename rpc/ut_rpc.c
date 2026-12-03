/*
 * Description: ut_rpc, a simple rpc protocol on top of asnw: packet format
 *     History: yang@haipo.me, 2016/03/30, create
 */

# include <stdlib.h>
# include <stdbool.h>
# include <limits.h>
# include <string.h>
# include <time.h>
# include <endian.h>
# include <pthread.h>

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
    /* in 64 bits: a body_size near 4G would wrap a sum of 32 bits around
     * to a small, valid looking size */
    uint64_t pkg_size = (uint64_t)RPC_PKG_HEAD_SIZE + le16toh(pkg->ext_size) + le32toh(pkg->body_size);
    if (pkg_size > INT_MAX)
        return -2;
    /* a packet has to fit into one buf of its connection, which is the
     * max_pkg_size of the cfg: a bigger one could never be completed.
     * to say so now spares the wait for the buf to fill */
    if (ses && pkg_size > ses->pool->size)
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
    if ((uint64_t)RPC_PKG_HEAD_SIZE + pkg->ext_size + pkg->body_size > UINT32_MAX)
        return -1;

    /* every field of the header is written */
    rpc_pkg *out = head;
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

/* the buffer a packet is put together in before it is sent. every thread
 * that sends has one, so that threads can send at the same time. it grows
 * with the packets up to SEND_BUF_KEEP_SIZE; a bigger one is made for the
 * packet that needs it and given back when a small packet follows, so a
 * single big packet does not hold its memory for good. freed when the
 * thread ends */
# define SEND_BUF_MIN_SIZE  (64 * 1024)
# define SEND_BUF_KEEP_SIZE (1024 * 1024)

static __thread void *send_buf;
static __thread size_t send_buf_size;
static pthread_key_t send_buf_key;
static bool send_buf_key_ok;
static pthread_once_t send_buf_once = PTHREAD_ONCE_INIT;

static void create_send_buf_key(void)
{
    send_buf_key_ok = pthread_key_create(&send_buf_key, free) == 0;
}

static void *get_send_buf(size_t size)
{
    if (size <= send_buf_size && (send_buf_size <= SEND_BUF_KEEP_SIZE || size > SEND_BUF_KEEP_SIZE))
        return send_buf;

    size_t want = size;
    if (size <= SEND_BUF_KEEP_SIZE) {
        /* twice what is asked for, not to grow again for every packet
         * that is a little bigger than the last */
        want = size * 2;
        if (want < SEND_BUF_MIN_SIZE)
            want = SEND_BUF_MIN_SIZE;
        if (want > SEND_BUF_KEEP_SIZE)
            want = SEND_BUF_KEEP_SIZE;
    }
    pthread_once(&send_buf_once, create_send_buf_key);
    if (!send_buf_key_ok)
        return NULL;
    void *buf = malloc(want);
    if (buf == NULL)
        return NULL;
    /* the key is what frees it at the end of the thread */
    if (pthread_setspecific(send_buf_key, buf) != 0) {
        free(buf);
        return NULL;
    }
    free(send_buf);
    send_buf = buf;
    send_buf_size = want;
    return buf;
}

void *rpc_pack(rpc_pkg *pkg, uint32_t *size)
{
    uint64_t pkg_size = (uint64_t)RPC_PKG_HEAD_SIZE + pkg->ext_size + pkg->body_size;
    if (pkg_size > UINT32_MAX)
        return NULL;
    void *buf = get_send_buf(pkg_size);
    if (buf == NULL)
        return NULL;
    /* the sizes were looked at above: it can't fail */
    rpc_pack_head(pkg, buf);
    if (pkg->ext_size)
        memcpy(buf + RPC_PKG_HEAD_SIZE, pkg->ext, pkg->ext_size);
    if (pkg->body_size)
        memcpy(buf + RPC_PKG_HEAD_SIZE + pkg->ext_size, pkg->body, pkg->body_size);

    *size = pkg_size;
    return buf;
}

int rpc_send(nw_ses *ses, rpc_pkg *pkg)
{
    uint32_t size;
    void *data = rpc_pack(pkg, &size);
    if (data == NULL)
        return -1;
    return nw_ses_send(ses, data, size);
}

double rpc_monotonic_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1000000000.0;
}
