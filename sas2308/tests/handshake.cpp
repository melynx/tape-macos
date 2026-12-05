// SPDX-License-Identifier: GPL-2.0-only
#include "../driver/MPI2.hpp"
#include <cassert>
#include <vector>

struct Model {
    std::vector<uint16_t> reply;
    std::vector<uint32_t> request;
    size_t position = 0;
    unsigned writes = 0, phase = 0;
    uint64_t millis = 0;
    bool stalled = false, missing = false, busy = false;
    uint64_t now() {
        return millis;
    }
    void pause() {
        ++millis;
    }
    uint32_t read(unsigned reg) {
        if (missing)
            return UINT32_MAX;
        if (reg == mpi2::interruptStatus)
            return !stalled && (phase == 1 || phase == 3 || phase == 4) ? 1 : 0;
        uint32_t state = mpi2::ready;
        if (busy || (phase >= 1 && phase <= 3))
            state |= mpi2::active;
        if (phase == 3)
            state |= reply.at(position);
        return state;
    }
    void write(unsigned reg, uint32_t data) {
        ++writes;
        if (reg == mpi2::doorbell) {
            if (!phase) {
                assert(data == 0x42030000);
                phase = 1;
            } else {
                assert(phase == 2);
                request.push_back(data);
                if (request.size() == 3)
                    phase = 3;
            }
        } else {
            assert(reg == mpi2::interruptStatus && data == 0);
            if (phase == 1)
                phase = 2;
            else if (phase == 3 && ++position == reply.size())
                phase = 4;
            else if (phase == 4)
                phase = 5;
        }
    }
};

int main() {
    using mpi2::Result;
    const uint32_t request[] = {0x03000000, 0, 0};
    uint8_t reply[64]{};
    size_t length = 0;
    auto run = [&](Model &io) {
        return mpi2::exchange(io, request, 3, reply, sizeof(reply), length);
    };
    Model good;
    good.reply.resize(32);
    good.reply[0] = 0x0200;
    good.reply[1] = 0x0310;
    Model badFunction = good, failed = good, oversized = good, stalled = good;
    assert(run(good) == Result::success && length == 64 && good.phase == 5);
    assert(good.request == std::vector<uint32_t>(request, request + 3));
    assert(mpi2::le16(reply) == 0x0200);
    badFunction.reply[1] = 0x0510;
    assert(run(badFunction) == Result::badReply);
    failed.reply[7] = 0x8001;
    assert(run(failed) == Result::badReply);
    oversized.reply.resize(36);
    oversized.reply[1] = 0x0312;
    assert(run(oversized) == Result::badReply && oversized.phase == 5);
    stalled.stalled = true;
    assert(run(stalled) == Result::timeout && stalled.millis == 5000);
    Model missing, busy;
    missing.missing = true;
    assert(run(missing) == Result::unavailable && !missing.writes);
    busy.busy = true;
    assert(run(busy) == Result::busy && !busy.writes);
}
