#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>


static inline uint32_t lz4t_read32(const void* p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint16_t lz4t_read16(const void* p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void lz4t_write16(void* p, uint16_t v) {
    memcpy(p, &v, sizeof(v));
}

static inline int lz4t_decompress(const uint8_t* src, size_t src_size,
                                  uint8_t* dst, size_t dst_cap) {
    if (!src || !dst || src_size == 0)
        return -1;

    const uint8_t* ip = src;
    const uint8_t* const iend = src + src_size;
    uint8_t* op = dst;
    uint8_t* const oend = dst + dst_cap;

    for (;;) {
        if (ip >= iend)
            return -1;

        uint8_t token = *ip++;
        size_t lit_len = (size_t)(token >> 4);
        if (lit_len == 15) {
            uint8_t s;
            do {
                if (ip >= iend)
                    return -1;
                s = *ip++;
                lit_len += s;
            } while (s == 255);
        }

        if (lit_len > (size_t)(iend - ip) || lit_len > (size_t)(oend - op))
            return -1;

        if (lit_len > 0) {
            memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }

        if (ip == iend)
            break;

        if ((size_t)(iend - ip) < 2)
            return -1;

        uint16_t offset = lz4t_read16(ip);
        ip += 2;
        if (offset == 0 || offset > (size_t)(op - dst))
            return -1;

        size_t match_len = (size_t)(token & 0x0Fu);
        if (match_len == 15) {
            uint8_t s;
            do {
                if (ip >= iend)
                    return -1;
                s = *ip++;
                match_len += s;
            } while (s == 255);
        }
        match_len += 4;

        if (match_len > (size_t)(oend - op))
            return -1;

        const uint8_t* match = op - offset;
        if (offset >= 8) {
            while (match_len >= 8) {
                memcpy(op, match, 8);
                op += 8;
                match += 8;
                match_len -= 8;
            }
        }
        while (match_len--) {
            *op++ = *match++;
        }
    }

    return (int)(op - dst);
}

#define LZ4T_HASH_LOG 14
#define LZ4T_HASH_SIZE (1u << LZ4T_HASH_LOG)

static inline uint32_t lz4t_hash4(uint32_t seq) {
    return (seq * 2654435761u) >> (32 - LZ4T_HASH_LOG);
}

static inline uint8_t* lz4t_emit_len(uint8_t* op, uint8_t* oend, size_t len) {
    while (len >= 255) {
        if (op >= oend) return NULL;
        *op++ = 255;
        len -= 255;
    }
    if (op >= oend) return NULL;
    *op++ = (uint8_t)len;
    return op;
}

static inline size_t lz4t_compress(const uint8_t* src, size_t src_size,
                                   uint8_t* dst, size_t dst_cap,
                                   uint32_t* hash_table) {
    if (!src || !dst || !hash_table || src_size == 0 || dst_cap == 0)
        return 0;

    memset(hash_table, 0, LZ4T_HASH_SIZE * sizeof(uint32_t));

    const uint8_t* ip = src;
    const uint8_t* anchor = src;
    const uint8_t* const iend = src + src_size;
    const uint8_t* const mflimit = (src_size >= 12) ? (iend - 12) : src;
    const uint8_t* const matchlimit = (src_size >= 5) ? (iend - 5) : src;

    uint8_t* op = dst;
    uint8_t* const oend = dst + dst_cap;

    if (src_size < 13)
        goto emit_last_literals;

    ip++;
    for (;;) {
        const uint8_t* match;
        uint8_t* token_ptr;
        size_t step = 1;
        size_t search_miss = 64;

        for (;;) {
            const uint8_t* next_ip = ip + step;
            step = search_miss++ >> 6;
            if (ip >= mflimit)
                goto emit_last_literals;

            uint32_t h = lz4t_hash4(lz4t_read32(ip));
            uint32_t ref_idx = hash_table[h];
            hash_table[h] = (uint32_t)(ip - src);
            match = src + ref_idx;

            if (ref_idx > 0 && (size_t)(ip - match) <= 65535u &&
                lz4t_read32(match) == lz4t_read32(ip)) {
                break;
            }
            ip = next_ip;
        }

        while (ip > anchor && match > src && ip[-1] == match[-1]) {
            ip--;
            match--;
        }

        size_t lit_len = (size_t)(ip - anchor);
        if (op >= oend) return 0;
        token_ptr = op++;
        if (lit_len >= 15) {
            *token_ptr = (uint8_t)(15u << 4);
            op = lz4t_emit_len(op, oend, lit_len - 15);
            if (!op) return 0;
        } else {
            *token_ptr = (uint8_t)(lit_len << 4);
        }

        if (lit_len > (size_t)(oend - op)) return 0;
        if (lit_len > 0) {
            memcpy(op, anchor, lit_len);
            op += lit_len;
        }

        for (;;) {
            if ((size_t)(oend - op) < 2) return 0;
            uint16_t offset = (uint16_t)(ip - match);
            lz4t_write16(op, offset);
            op += 2;

            ip += 4;
            match += 4;
            const uint8_t* match_start = ip;
            while (ip < matchlimit && *ip == *match) {
                ip++;
                match++;
            }
            size_t match_len = (size_t)(ip - match_start);

            if (match_len >= 15) {
                *token_ptr |= 15u;
                op = lz4t_emit_len(op, oend, match_len - 15);
                if (!op) return 0;
            } else {
                *token_ptr |= (uint8_t)match_len;
            }

            anchor = ip;
            if (ip >= mflimit)
                goto emit_last_literals;

            hash_table[lz4t_hash4(lz4t_read32(ip - 2))] = (uint32_t)((ip - 2) - src);

            uint32_t h = lz4t_hash4(lz4t_read32(ip));
            uint32_t ref_idx = hash_table[h];
            hash_table[h] = (uint32_t)(ip - src);
            match = src + ref_idx;
            if (ref_idx > 0 && (size_t)(ip - match) <= 65535u &&
                lz4t_read32(match) == lz4t_read32(ip)) {
                if (op >= oend) return 0;
                token_ptr = op++;
                *token_ptr = 0;
                continue;
            }

            ip++;
            break;
        }
    }

emit_last_literals:
    {
        size_t last_lit = (size_t)(iend - anchor);
        if (op >= oend) return 0;
        uint8_t* token_ptr = op++;
        if (last_lit >= 15) {
            *token_ptr = (uint8_t)(15u << 4);
            op = lz4t_emit_len(op, oend, last_lit - 15);
            if (!op) return 0;
        } else {
            *token_ptr = (uint8_t)(last_lit << 4);
        }
        if (last_lit > (size_t)(oend - op)) return 0;
        if (last_lit > 0) {
            memcpy(op, anchor, last_lit);
            op += last_lit;
        }
    }

    return (size_t)(op - dst);
}
