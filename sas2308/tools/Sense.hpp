// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <stddef.h>
namespace sas_tape {
inline uint32_t be32(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
inline uint64_t be64(const uint8_t *p) {
    return uint64_t(be32(p)) << 32 | be32(p + 4);
}
struct Sense {
    bool valid = false, filemark = false, eom = false, ili = false, informationValid = false,
         deferred = false;
    uint8_t key = 0, asc = 0, ascq = 0;
    int64_t information = 0;
};
inline Sense decodeSense(const uint8_t *p, size_t size) {
    Sense s;
    if (!p || size < 8)
        return s;
    const uint8_t format = p[0] & 0x7f;
    if (format == 0x70 || format == 0x71) {
        s.valid = true;
        s.deferred = format == 0x71;
        s.key = p[2] & 15;
        s.filemark = p[2] & 0x80;
        s.eom = p[2] & 0x40;
        s.ili = p[2] & 0x20;
        s.informationValid = p[0] & 0x80;
        s.information = int32_t(be32(p + 3));
        if (size >= 14 && p[7] >= 6) {
            s.asc = p[12];
            s.ascq = p[13];
        }
    } else if (format == 0x72 || format == 0x73) {
        s.valid = true;
        s.deferred = format == 0x73;
        s.key = p[1] & 15;
        s.asc = p[2];
        s.ascq = p[3];
        size_t end = 8 + p[7];
        if (end > size)
            end = size;
        for (size_t cursor = 8; cursor + 2 <= end;) {
            const size_t length = p[cursor + 1] + 2;
            if (length > end - cursor) {
                s.valid = false;
                break;
            }
            if (p[cursor] == 4 && length >= 4) {
                s.filemark = p[cursor + 3] & 0x80;
                s.eom = p[cursor + 3] & 0x40;
                s.ili = p[cursor + 3] & 0x20;
            }
            if (p[cursor] == 0 && length >= 12) {
                s.informationValid = p[cursor + 2] & 0x80;
                s.information = int64_t(be64(p + cursor + 4));
            }
            cursor += length;
        }
    }
    return s;
}
} // namespace sas_tape
