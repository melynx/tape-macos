// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <atomic>
#include <stddef.h>

namespace mpi2 {
constexpr unsigned doorbell = 0x00, interruptStatus = 0x30;
constexpr uint32_t active = 0x08000000, ready = 0x10000000, stateMask = 0xf0000000;
constexpr uint32_t hostToIOC = 0x80000000, iocToHost = 1;
enum class Result { success, unavailable, busy, timeout, badReply };

// IO supplies register reads/writes, a monotonic millisecond clock and a 1 ms wait.
// Use a single deadline for the whole transaction, including an oversized reply.
template <class IO>
Result exchange(IO &io, const uint32_t *request, unsigned words, uint8_t *reply, size_t capacity,
                size_t &received, const std::atomic<uint64_t> *disconnectDeadline = nullptr) {
    received = 0;
    if (!words || words > 255 || capacity < 4)
        return Result::badReply;
    uint32_t state = io.read(doorbell);
    if ((state & stateMask) != ready)
        return Result::unavailable;
    if (state & active)
        return Result::busy;
    const uint64_t deadline = io.now() + 5000;
    auto wait = [&](uint32_t bit, bool set) {
        while (io.now() < deadline && (!disconnectDeadline || io.now() < disconnectDeadline->load())) {
            auto status = io.read(interruptStatus);
            if (status == UINT32_MAX)
                return Result::unavailable;
            if (bool(status & bit) == set)
                return Result::success;
            io.pause();
        }
        return Result::timeout;
    };
    io.write(interruptStatus, 0);
    io.write(doorbell, 0x42000000u | (words << 16));
    auto r = wait(iocToHost, true);
    if (r != Result::success)
        return r;
    state = io.read(doorbell);
    if (state == UINT32_MAX || !(state & active))
        return Result::unavailable;
    io.write(interruptStatus, 0);
    r = wait(hostToIOC, false);
    if (r != Result::success)
        return r;
    for (unsigned i = 0; i < words; ++i) {
        io.write(doorbell, request[i]);
        r = wait(hostToIOC, false);
        if (r != Result::success)
            return r;
    }

    unsigned halfwords = 2;
    for (unsigned i = 0; i < halfwords; ++i) {
        r = wait(iocToHost, true);
        if (r != Result::success)
            return r;
        auto value = io.read(doorbell);
        if (value == UINT32_MAX)
            return Result::unavailable;
        if (i * 2 + 1 < capacity) {
            reply[2 * i] = uint8_t(value);
            reply[2 * i + 1] = uint8_t(value >> 8);
        }
        io.write(interruptStatus, 0);
        if (i == 1)
            halfwords = (value & 0xff) * 2;
    }
    r = wait(iocToHost, true);
    if (r != Result::success)
        return r;
    state = io.read(doorbell);
    io.write(interruptStatus, 0);
    received = halfwords * 2;
    if (state == UINT32_MAX || state & active)
        return Result::unavailable;
    if (received < 16 || received > capacity || reply[3] != (request[0] >> 24) || reply[14] ||
        (reply[15] & 0x7f))
        return Result::badReply;
    return Result::success;
}
inline uint16_t le16(const uint8_t *bytes) {
    return bytes[0] | (uint16_t(bytes[1]) << 8);
}
} // namespace mpi2
