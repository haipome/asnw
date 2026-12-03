/*
 * Description: checksum used by ut_rpc
 *     History: yang@haipo.me, 2016/03/29, create
 */

# ifndef _UT_CRC32_H_
# define _UT_CRC32_H_

# include <stddef.h>
# include <stdint.h>

/* checksum of size bytes: the standard CRC-32 (IEEE 802.3, the one of
 * zlib and zip), so a peer written in another language can use its
 * ordinary crc32 function. not CRC-32C (Castagnoli) */
uint32_t ut_crc32(const void *data, size_t size);

/* the same for bytes that come in pieces: crc is the checksum of the pieces
 * before, 0 for the first one. ut_crc32(p, n) is ut_crc32_update(0, p, n) */
uint32_t ut_crc32_update(uint32_t crc, const void *data, size_t size);

# endif
