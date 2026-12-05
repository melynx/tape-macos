// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "MPI2.hpp"
#include <atomic>
#include <string.h>
#include "TapeCommands.hpp"
#include "TaskManagement.hpp"

namespace sas {
inline void put16(uint8_t *p, uint16_t v) {
    memcpy(p, &v, 2);
}
inline void put32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, 4);
}
inline void put64(uint8_t *p, uint64_t v) {
    memcpy(p, &v, 8);
}
inline uint32_t get32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

struct Completion {
    uint8_t status = 0, sense[96]{}, senseCount = 0;
    uint32_t transferred = 0;
};

// One request at a time on the worker queue. SMID 0 is reserved by the IOC.
// The reply pool, sense and discovery buffers occupy disjoint ranges of a single
// contiguous IOVA allocation. Their high address must stay constant for MPI2.
template <class Registers, class DMABuffer, class Owner> class Transport {
    static constexpr unsigned depth = 32, replies = depth;
    static constexpr unsigned post = 4096, freeRing = 4352, sense = 4608, config = 8192,
                              frames = 16384, allocation = 65536;
    DMABuffer dma;
    unsigned requestSize = 0, replySize = 0, postIndex = 0, freeIndex = depth - 1;
    bool online = false;
    bool dirty[256]{}, tapeLUN[256]{};
    uint8_t lunMethod[256]{};
    // Main queue closes admission and shortens the in-flight worker deadline.
    std::atomic<uint64_t> drainDeadline{UINT64_MAX};
    std::atomic<uint64_t> disconnectDeadline{UINT64_MAX};
    uint64_t ioDeadline() const {
        const auto power = drainDeadline.load(), disconnect = disconnectDeadline.load();
        return power < disconnect ? power : disconnect;
    }
    uint8_t *request() {
        return dma.bytes + requestSize;
    }
    void clearRequest() {
        memset(request(), 0, requestSize);
    }
    void sge(uint8_t *p, uint32_t count, uint64_t address, bool hostToIOC = false) {
        // MPI2 simple 64-bit SGE. A chain SGE makes the controller fetch
        // another list of descriptors at the address of the data buffer.
        constexpr uint32_t last = 0x80, endBuffer = 0x40, simple = 0x10,
                           address64 = 0x02, endList = 0x01;
        put32(p, ((last | endBuffer | simple | address64 | endList | (hostToIOC ? 0x04u : 0u)) << 24) | count);
        put64(p + 4, address);
    }

    enum class Poll { waiting, complete, fault };
    struct Received {
        uint16_t smid = 0;
        bool direct = false;
        uint8_t data[256]{};
    };
    Poll poll(Received &received) {
        auto slot = reinterpret_cast<volatile uint64_t *>(dma.bytes + post) + postIndex;
        const uint64_t descriptor = *slot;
        const uint32_t address = descriptor >> 32;
        const uint8_t kind = descriptor & 15;
        if (address == UINT32_MAX || kind == 15)
            return (io.read(mpi2::doorbell) & mpi2::stateMask) == 0x20000000
                       ? Poll::waiting : Poll::fault;
        std::atomic_thread_fence(std::memory_order_acquire);
        received.smid = uint16_t(descriptor >> 16);
        received.direct = kind == 0;
        if (kind == 1) {
            const uint32_t offset = address - uint32_t(dma.address + frames);
            if (offset >= replies * replySize || offset % replySize)
                return Poll::fault;
            const uint8_t *source = dma.bytes + frames + offset;
            const size_t len = source[2] * 4u;
            if (len < 16 || len > replySize || len > sizeof(received.data))
                return Poll::fault;
            memcpy(received.data, source, len);
            freeIndex = (freeIndex + 1) % depth;
            put32(dma.bytes + freeRing + 4 * freeIndex, address);
            std::atomic_thread_fence(std::memory_order_release);
            io.write(0x48, freeIndex);
        } else if (!received.direct || received.smid != 1) {
            return Poll::fault;
        }
        *slot = UINT64_MAX;
        postIndex = (postIndex + 1) % depth;
        std::atomic_thread_fence(std::memory_order_release);
        io.write(0x6c, postIndex);
        return Poll::complete;
    }
    void postRequest(uint16_t smid, uint8_t flags, uint16_t handle) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        io.write(0xc0, uint32_t(smid) << 16 | flags);
        io.write(0xc4, uint32_t(handle) << 16);
    }
    bool startManagement(TaskAction action, uint16_t handle, uint8_t lun) {
        if (!online || !handle || !mpi2::le16(facts + 0x32) ||
            mpi2::le16(facts + 0x18) < 3 || 3 * requestSize > post)
            return false;
        auto p = dma.bytes + 2 * requestSize;
        memset(p, 0, requestSize);
        put16(p, handle);
        p[3] = 1; // MPI2_FUNCTION_SCSI_TASK_MGMT
        p[5] = uint8_t(action);
        p[13] = lun;
        if (action == TaskAction::abortTask)
            put16(p + 0x30, 1); // SMID of the active SCSI I/O
        postRequest(2, 6, 0); // high-priority descriptor, reserved high dword zero
        return true;
    }
    static bool managementGood(const Received &r, TaskAction action, uint16_t handle) {
        return !r.direct && r.data[2] >= 7 && r.data[3] == 1 &&
               mpi2::le16(r.data) == handle && r.data[5] == uint8_t(action) &&
               !(mpi2::le16(r.data + 14) & 0x7fff) && (r.data[4] == 0 || r.data[4] == 8);
    }
    bool submit(bool scsi, uint16_t handle, unsigned timeout, uint8_t *reply, size_t capacity) {
        if (!online || deadlineExpired())
            return false;
        const uint8_t function = request()[3];
        const uint8_t lun = request()[0x35];
        postRequest(1, scsi ? 0 : 8, handle);
        const auto deadline = io.now() + timeout;
        bool done = false, timedOut = false, external = false, tmPending = false;
        TaskAction action = TaskAction::abortTask;
        uint64_t tmDeadline = 0;
        // Once a SCSI request is on the wire, retain its DMA until its own
        // completion or normal abort. The independent disconnect timer can
        // fail the control without stranding this command at the target.
        while (io.now() < (scsi ? drainDeadline.load() : ioDeadline())) {
            if (tmPending && io.now() >= tmDeadline)
                break;
            if (!timedOut && !done && io.now() >= deadline) {
                timedOut = true;
                if (!scsi || tmPending || !startManagement(TaskAction::abortTask, handle, lun))
                    break;
                action = TaskAction::abortTask;
                tmPending = true;
                tmDeadline = io.now() + 5000;
            }
            if (timedOut && io.now() >= tmDeadline)
                break; // includes original I/O still owned by firmware after abort
            if (!tmPending && !timedOut && management.claim()) {
                action = management.action;
                if (action == TaskAction::abortTask &&
                    (!scsi || activeTag != management.tag || lun != management.lun)) {
                    management.finish(true); // no matching on-wire request
                } else if (startManagement(action, target, management.lun)) {
                    external = tmPending = true;
                    tmDeadline = io.now() + 5000;
                } else {
                    management.finish(false);
                }
            }
            Received r;
            const auto state = poll(r);
            if (state == Poll::waiting) {
                io.pauseForReply();
                continue;
            }
            if (state == Poll::fault)
                break;
            if (!r.smid)
                continue;
            if (r.smid == 2 && tmPending) {
                bool good = managementGood(r, action, external ? target : handle);
                if (external)
                    management.finish(good);
                external = tmPending = false;
                if (!good && timedOut)
                    break;
            } else if (r.smid == 1 && !done) {
                size_t len = r.data[2] * 4u;
                if ((r.direct && !scsi) || (!r.direct && r.data[3] != function) || len > capacity)
                    break;
                if (!r.direct && scsi && (len < 28 || mpi2::le16(r.data) != handle))
                    break;
                if (r.direct)
                    reply[2] = 0;
                else
                    memcpy(reply, r.data, len);
                done = true;
            } else {
                break;
            }
            if (done && !tmPending)
                return !timedOut;
        }
        shutdown(); // fence outstanding mappings before returning them to DriverKit
        if (external)
            management.finish(false);
        return false;
    }

  public:
    Registers io{};
    Management management;
    uint64_t activeTag = 0; // worker-owned; the framework queues carry host task tags
    void manageIdle() {
        if (!management.claim())
            return;
        if (!online || draining()) {
            management.finish(false);
            return;
        }
        const TaskAction action = management.action;
        if (action == TaskAction::abortTask) {
            management.finish(true);
            return;
        }
        if (!startManagement(action, target, management.lun)) {
            management.finish(false);
            return;
        }
        const uint64_t deadline = io.now() + 5000;
        while (io.now() < deadline && !deadlineExpired()) {
            Received r;
            const auto state = poll(r);
            if (state == Poll::waiting) {
                io.pauseForReply();
                continue;
            }
            if (state == Poll::complete && !r.smid)
                continue;
            if (state == Poll::complete && r.smid == 2) {
                management.finish(managementGood(r, action, target));
                return;
            }
            break;
        }
        shutdown();
        management.finish(false);
    }
    bool draining() const { return drainDeadline.load() != UINT64_MAX; }
    uint64_t disconnectLimit() const { return disconnectDeadline.load(); }
    bool disconnectPending() const { return disconnectDeadline.load() != UINT64_MAX; }
    bool deadlineExpired() { return io.now() >= ioDeadline(); }
    // Called on the default queue, before dispatching the control to the worker.
    bool beginDisconnect(unsigned timeoutMs) {
        uint64_t idle = UINT64_MAX;
        const unsigned budget = timeoutMs && timeoutMs < 60000 ? timeoutMs : 60000;
        return disconnectDeadline.compare_exchange_strong(idle, io.now() + budget);
    }
    void endDisconnect() { disconnectDeadline = UINT64_MAX; }
    void beginDrain(unsigned milliseconds) {
        const uint64_t limit = io.now() + milliseconds;
        auto previous = drainDeadline.load();
        while (limit < previous && !drainDeadline.compare_exchange_weak(previous, limit)) {}
    }
    void resume() { drainDeadline = UINT64_MAX; }
    uint16_t target = 0;
    uint64_t targetAddress = 0; // Retain the identity across PCI sessions.
    uint8_t facts[256]{};
    bool opened = false;
    Owner *owner = nullptr;
    bool initialize(bool interrupts = false) {
        uint16_t command = UINT16_MAX;
        io.pci->ConfigurationRead16(4, &command);
        if (command == UINT16_MAX)
            return false;
        io.pci->ConfigurationWrite16(4, (command | 2) & ~4);
        uint32_t state = io.read(0);
        if (state == UINT32_MAX || (state & mpi2::active) || (state & 0x07000000) == 0x03000000)
            return false;
        if ((state & mpi2::stateMask) == 0x20000000)
            io.write(0, 0x40000000); // exclusive PCI session; return previous IOC queues to READY
        const auto readyDeadline = io.now() + 5000;
        while ((state = io.read(0)) != UINT32_MAX && (state & mpi2::stateMask) != mpi2::ready) {
            if (draining() || deadlineExpired() || io.now() >= readyDeadline || (state & mpi2::stateMask) == 0x40000000)
                return false;
            io.pause();
        }
        if (state == UINT32_MAX)
            return false;
        postIndex = 0;
        freeIndex = depth - 1;
        target = 0;
        memset(tapeLUN, 0, sizeof(tapeLUN));
        const uint32_t getFacts[] = {0x03000000, 0, 0};
        size_t length = 0;
        if (mpi2::exchange(io, getFacts, 3, facts, sizeof(facts), length, &disconnectDeadline) !=
                mpi2::Result::success ||
            length < 0x38 || facts[1] != 2 || !(mpi2::le16(facts + 0x30) & 2) ||
            mpi2::le16(facts + 0x34) < depth || mpi2::le16(facts + 0x18) < 2)
            return false;
        requestSize = mpi2::le16(facts + 0x24) * 4u;
        replySize = facts[0x36] * 4u;
        if (requestSize < 108 || 2 * requestSize > post || replySize < 48 ||
            frames + replies * replySize > allocation || dma.create(io.pci, allocation))
            return false;
        if ((dma.address >> 32) != ((dma.address + allocation - 1) >> 32))
            return false;
        memset(dma.bytes + post, 0xff, depth * 8);
        for (unsigned i = 0; i < replies; i++)
            put32(dma.bytes + freeRing + 4 * i, uint32_t(dma.address + frames + i * replySize));

        alignas(8) uint32_t initWords[18]{};
        auto init = reinterpret_cast<uint8_t *>(initWords);
        init[0] = 4;
        init[3] = 2; // host driver, IOCInit
        put16(init + 0x0c, 0x0200);
        put16(init + 0x0e, 0x1200);
        init[0x17] = interrupts && facts[0x17] ? 1 : 0; // one reply ring on vector zero
        put16(init + 0x1a, requestSize / 4);
        put16(init + 0x1c, depth);
        put16(init + 0x1e, depth);
        put32(init + 0x20, dma.address >> 32);
        put32(init + 0x24, dma.address >> 32);
        put64(init + 0x28, dma.address);
        put64(init + 0x30, dma.address + post);
        put64(init + 0x38, dma.address + freeRing);
        io.write(0x34, io.read(0x34) | 9);
        io.pci->ConfigurationWrite16(4, command | 6);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        uint8_t reply[256]{};
        if (mpi2::exchange(io, initWords, 18, reply, sizeof(reply), length, &disconnectDeadline) !=
            mpi2::Result::success)
            return false;
        const auto deadline = io.now() + 5000;
        while ((io.read(0) & mpi2::stateMask) != 0x20000000) {
            if (draining() || deadlineExpired() || io.now() >= deadline)
                return false;
            io.pause();
        }
        io.write(0x48, freeIndex);
        io.write(0x6c, 0);
        if (interrupts)
            io.write(0x34, io.read(0x34) & ~8u); // MPI2_HIM_REPLY_INT_MASK
        online = true;
        return true;
    }
    bool shutdown() {
        bool fenced = false;
        if (online && (io.read(0) & mpi2::stateMask) == 0x20000000) {
            io.write(0x34, io.read(0x34) | 8u);
            io.write(0, 0x40000000); // stop references to this session's rings
            const auto deadline = io.now() + 5000;
            while (io.now() < deadline && !deadlineExpired() &&
                   (io.read(0) & mpi2::stateMask) == 0x20000000)
                io.pause();
        }
        online = false;
        if (opened) {
            // Close revokes this PCI session and disables memory decoding and bus mastering.
            uint16_t cmd = UINT16_MAX;
            io.pci->ConfigurationRead16(4, &cmd);
            if (cmd != UINT16_MAX) {
                io.pci->ConfigurationWrite16(4, cmd & ~4);
                io.pci->ConfigurationRead16(4, &cmd);
            }
            fenced = cmd != UINT16_MAX && !(cmd & 4);
            io.pci->Close(owner, 0);
            opened = false;
        }
        dma.release();
        return fenced;
    }

  private:
    bool flushLUN(uint8_t lun, uint8_t method) {
        const uint8_t flush[6] = {0x10};
        Completion result;
        return !deadlineExpired() && sequentialLUN(lun, method) &&
               execute(target, flush, sizeof(flush), 0, 0, 0, 60000, result, lun, method) &&
               !result.status;
    }
    bool flushAndClose(int selected, uint8_t method) {
        if (!opened || !online || deadlineExpired())
            return false;
        if (selected >= 0 && !flushLUN(uint8_t(selected), method))
            return false;
        for (int lun = 0; lun < 256; ++lun) {
            if (lun != selected && dirty[lun] && !flushLUN(uint8_t(lun), lunMethod[lun]))
                return false;
        }
        return !deadlineExpired() && shutdown() && !deadlineExpired();
    }

  public:
    bool disconnect(uint8_t selected, uint8_t method) {
        return disconnectPending() && flushAndClose(selected, method);
    }

    // Stop and sleep must fence DMA even if the drive cannot confirm a flush.
    bool finishDrain() {
        if (opened) {
            const bool clean = flushAndClose(-1, 0);
            if (opened)
                shutdown();
            return clean;
        }
        for (bool outstanding : dirty)
            if (outstanding)
                return false;
        return true;
    }

    bool execute(uint16_t handle, const uint8_t *cdb, unsigned length, unsigned direction, uint64_t addr,
                 uint32_t count, unsigned timeout, Completion &result,
                 uint8_t lun = 0, uint8_t method = 0) {
        if (!online || !allowedTapeCommand(cdb, length, direction, count) ||
            count > 0xffffff || (count && !addr))
            return false;
        clearRequest();
        auto p = request();
        put16(p, handle);
        put32(p + 0x0c, uint32_t(dma.address + sense));
        p[0x12] = sizeof(result.sense);
        p[0x14] = 0x60 / 4;
        put32(p + 0x1c, count);
        put16(p + 0x24, length);
        p[0x34] = method;
        p[0x35] = lun;
        const bool writing = direction == 1;
        put32(p + 0x3c, count ? (writing ? 0x01000000 : 0x02000000) : 0);
        memcpy(p + 0x40, cdb, length);
        sge(p + 0x60, count, count ? addr : UINT64_MAX, writing);
        uint8_t reply[256]{};
        if (cdb[0] == 0x0a || (cdb[0] == 0x10 && (cdb[2] || cdb[3] || cdb[4]))) {
            dirty[lun] = true; // A failed write may have reached the drive.
            lunMethod[lun] = method;
        }
        if (!submit(true, handle, timeout, reply, sizeof(reply)))
            return false;
        if (!reply[2]) {
            if (cdb[0] == 0x10)
                dirty[lun] = false;
            result.transferred = count;
            return true;
        } // direct success descriptor
        if (reply[2] * 4u < 28 || mpi2::le16(reply) != handle)
            return false;
        const unsigned status = mpi2::le16(reply + 14) & 0x7fff;
        if ((status == 0x42 || status == 0x43) && target == handle) {
            target = 0; // firmware invalidated this handle after link loss
            memset(tapeLUN, 0, sizeof(tapeLUN));
        }
        if ((status && status != 0x45) || (reply[13] & 0x0c))
            return false;
        result.status = reply[12];
        result.transferred = get32(reply + 0x14);
        if (result.transferred > count)
            return false;
        if (reply[13] & 1) {
            const auto n = get32(reply + 0x18);
            if (n > sizeof(result.sense))
                return false;
            result.senseCount = n;
            memcpy(result.sense, dma.bytes + sense, n);
        }
        if (cdb[0] == 0x10 && !result.status)
            dirty[lun] = false;
        return true;
    }

    // A library may expose a changer or another device type at a second LUN.
    // Qualify each new LUN before permitting any tape command to reach it.
    bool sequentialLUN(uint8_t lun, uint8_t method) {
        if (!online || !target)
            return false;
        if (tapeLUN[lun])
            return true;
        const uint8_t inquiry[6] = {0x12, 0, 0, 0, 96, 0};
        Completion info;
        if (!execute(target, inquiry, 6, 2, dma.address + config, 96, 5000, info, lun, method) ||
            info.status || info.transferred < 36 || dma.bytes[config] != 1)
            return false;
        tapeLUN[lun] = true;
        return true;
    }

    bool discover() {
        if (!online)
            return false;
        clearRequest();
        request()[3] = 6; // PortEnable completes after SAS discovery
        uint8_t reply[256]{};
        if (!submit(false, 0, 120000, reply, sizeof(reply)) || mpi2::le16(reply + 14) & 0x7fff)
            return false;
        uint16_t previous = 0xffff;
        for (unsigned i = 0; i < 256 && !draining() && !deadlineExpired(); i++) {
            clearRequest();
            auto p = request();
            p[3] = 4;
            p[6] = 0x12;
            p[0x17] = 0x0f; // extended SAS Device Page 0
            put32(p + 0x18, previous);
            sge(p + 0x1c, 0, UINT64_MAX);
            if (!submit(false, 0, 5000, reply, sizeof(reply)) || reply[2] < 6 ||
                (mpi2::le16(reply + 14) & 0x7fff))
                return false;
            const unsigned bytes = mpi2::le16(reply + 4) * 4u;
            if (bytes < 0x22 || bytes > 4096)
                return false;
            p[0] = 1;
            put16(p + 4, bytes / 4);
            memcpy(p + 0x14, reply + 0x14, 4);
            sge(p + 0x1c, bytes, dma.address + config);
            if (!submit(false, 0, 5000, reply, sizeof(reply)) || (mpi2::le16(reply + 14) & 0x7fff))
                return false;
            const auto page = dma.bytes + config;
            const uint16_t handle = mpi2::le16(page + 0x18);
            if (handle == previous || handle == 0xffff || !handle)
                return false;
            previous = handle;
            if (page[0x17] || !(mpi2::le16(page + 0x20) & 1) || !(get32(page + 0x1c) & 0x400))
                continue; // accessible SSP target
            uint64_t address;
            memcpy(&address, page + 0x0c, sizeof(address));
            if (!address || (targetAddress && address != targetAddress))
                continue;
            const uint8_t inquiry[6] = {0x12, 0, 0, 0, 96, 0};
            Completion info;
            if (execute(handle, inquiry, 6, 2, dma.address + config, 96, 5000, info) && !info.status &&
                info.transferred >= 36 && page[0] == 1) {
                targetAddress = address;
                target = handle;
                tapeLUN[0] = true;
                return true;
            }
            if (!online)
                return false;
        }
        return false;
    }
};
} // namespace sas
