// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <atomic>
#include <stdint.h>

namespace sas {
enum class TaskAction : uint8_t {
    abortTask = 1,
    abortSet = 2,
    resetTarget = 3,
    resetLUN = 5,
    clearSet = 6,
    clearACA = 8
};

// A synchronous DriverKit management caller and the serial MPI ring worker.
// Only the worker touches firmware frames. An expired queued request cannot
// execute later; an already posted one retains its slot until it is retired.
class Management {
    enum State { idle, queued, running, succeeded, failed, abandoned };
    std::atomic<State> state{idle};

  public:
    TaskAction action{};
    uint8_t lun = 0;
    uint64_t tag = 0;
    bool enqueue(TaskAction op, uint8_t unit, uint64_t taskTag) {
        if (state.load() != idle)
            return false;
        action = op;
        lun = unit;
        tag = taskTag;
        state.store(queued);
        return true;
    }
    bool claim() {
        State expected = queued;
        return state.compare_exchange_strong(expected, running);
    }
    void finish(bool ok) {
        State expected = running;
        if (!state.compare_exchange_strong(expected, ok ? succeeded : failed))
            state.store(idle); // caller abandoned a posted request
    }
    bool pending() const {
        auto value = state.load();
        return value == queued || value == running;
    }
    bool collect() {
        auto value = state.load();
        for (;;) {
            if (value == idle || value == abandoned)
                return false;
            if (state.compare_exchange_weak(value, value == running ? abandoned : idle))
                return value == succeeded;
        }
    }
};
} // namespace sas
