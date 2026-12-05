// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <string.h>

namespace sas {
enum class AdapterControl : uint8_t { none, disconnect, reconnect };
inline void controlCDB(uint8_t (&cdb)[16], AdapterControl op) {
    const uint8_t command[16] = {0xc0, 'S', 'A', 'S', '2', '3', '0', '8', 1, uint8_t(op)};
    memcpy(cdb, command, sizeof(command));
}
inline AdapterControl parseControl(const uint8_t *cdb, unsigned length, unsigned direction,
                                   uint64_t count) {
    if (!cdb || length != 16 || direction || count || (cdb[9] != 1 && cdb[9] != 2))
        return AdapterControl::none;
    auto op = static_cast<AdapterControl>(cdb[9]);
    uint8_t expected[16];
    controlCDB(expected, op);
    return memcmp(cdb, expected, sizeof(expected)) ? AdapterControl::none : op;
}
} // namespace sas

// Validate opcode, direction and transfer size before constructing an MPI frame.
inline bool allowedTapeCommand(const uint8_t *cdb, unsigned length, unsigned direction,
                                uint64_t count) {
    if (!cdb || !length)
        return false;
    if (cdb[0] == 0x0a) { // WRITE(6), exactly one fixed or variable record.
        if (length != 6 || cdb[1] > 1 || cdb[5] || direction != 1 || !count)
            return false;
        const unsigned units = (unsigned(cdb[2]) << 16) | (unsigned(cdb[3]) << 8) | cdb[4];
        return units == (cdb[1] ? 1 : count);
    }
    if (cdb[0] == 0x10) // Synchronous WRITE FILEMARKS(6), including count zero to flush.
        return length == 6 && !direction && !count && !cdb[1] && !cdb[5];
    if (cdb[0] == 0x15) { // MODE SELECT(6) with one short block descriptor.
        const uint8_t select[] = {0x15, 0x10, 0, 0, 12, 0};
        return length == sizeof(select) && direction == 1 && count == 12 &&
               !memcmp(cdb, select, sizeof(select));
    }
    if (cdb[0] == 0x1b) { // Synchronous UNLOAD.
        const uint8_t unload[] = {0x1b, 0, 0, 0, 0, 0};
        return length == sizeof(unload) && !direction && !count &&
               !memcmp(cdb, unload, sizeof(unload));
    }
    if (count ? direction != 2 : direction != 0 && direction != 2)
        return false;
    unsigned expected;
    bool motion = false;
    switch (cdb[0]) {
    case 0x00:
    case 0x01:
    case 0x11:
        expected = 6;
        motion = true;
        break; // TUR, rewind, space
    case 0x03:
    case 0x05:
    case 0x08:
    case 0x12:
    case 0x1a:
        expected = 6;
        break;
    case 0x2b:
        expected = 10;
        motion = true;
        break; // locate(10)
    case 0x34:
    case 0x4d:
    case 0x5a:
        expected = 10;
        break;
    case 0x88:
        expected = 16;
        break; // read(16)
    case 0x92:
        expected = 16;
        motion = true;
        break; // locate(16)
    case 0xa0:
        expected = 12;
        break; // report LUNs
    default:
        return false;
    }
    return length == expected && !cdb[length - 1] && (!motion || !count);
}
