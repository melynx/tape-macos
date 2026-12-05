// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "MPI2.hpp"
#include <atomic>
#include <string.h>
#include "TapeCommands.hpp"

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
    bool online = false, pendingWrites = false;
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

    // The caller owns reply until the next submission.
    bool submit(bool scsi, uint16_t handle, unsigned timeout, uint8_t *reply, size_t capacity) {
        if (!online || stopping.load())
            return false;
        const uint8_t function = request()[3];
        std::atomic_thread_fence(std::memory_order_seq_cst);
        io.write(0xc0, 0x00010000 | (scsi ? 0 : 8));
        io.write(0xc4, uint32_t(handle) << 16);
        const auto deadline = io.now() + timeout;
        while (!stopping.load() && io.now() < deadline) {
            auto slot = reinterpret_cast<volatile uint64_t *>(dma.bytes + post) + postIndex;
            const auto descriptor = *slot;
            const uint32_t address = descriptor >> 32;
            const uint8_t kind = descriptor & 15;
            if (address == UINT32_MAX || kind == 15) {
                uint32_t state = io.read(mpi2::doorbell);
                if ((state & mpi2::stateMask) != 0x20000000)
                    break;
                io.pause();
                continue;
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            const auto smid = uint16_t(descriptor >> 16);
            if (kind == 1) {
                const uint32_t offset = address - uint32_t(dma.address + frames);
                if (offset >= replies * replySize || offset % replySize)
                    break;
                const auto src = dma.bytes + frames + offset;
                const size_t len = src[2] * 4u;
                if (len < 16 || len > replySize)
                    break;
                if (smid == 1) {
                    if (src[3] != function || len > capacity)
                        break;
                    memcpy(reply, src, len);
                }
                freeIndex = (freeIndex + 1) % depth;
                put32(dma.bytes + freeRing + 4 * freeIndex, address);
                std::atomic_thread_fence(std::memory_order_release);
                io.write(0x48, freeIndex);
            } else if (kind != 0 || !scsi || smid != 1)
                break;
            *slot = UINT64_MAX;
            postIndex = (postIndex + 1) % depth;
            std::atomic_thread_fence(std::memory_order_release);
            io.write(0x6c, postIndex);
            if (smid == 1)
                return true;
            if (smid != 0)
                break;
        }
        // A timed-out transfer may still be owned by hardware. Fence PCI DMA
        // before reporting a completion or permitting reuse of any buffer.
        shutdown();
        return false;
    }

  public:
    Registers io{};
    std::atomic<bool> stopping{false};
    uint16_t target = 0;
    uint64_t targetAddress = 0; // Retain the identity across PCI sessions.
    uint8_t facts[256]{};
    bool opened = false;
    Owner *owner = nullptr;
    bool initialize() {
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
            if (io.now() >= readyDeadline || (state & mpi2::stateMask) == 0x40000000)
                return false;
            io.pause();
        }
        if (state == UINT32_MAX)
            return false;
        postIndex = 0;
        freeIndex = depth - 1;
        target = 0;
        const uint32_t getFacts[] = {0x03000000, 0, 0};
        size_t length = 0;
        if (mpi2::exchange(io, getFacts, 3, facts, sizeof(facts), length) !=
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
        if (mpi2::exchange(io, initWords, 18, reply, sizeof(reply), length) !=
            mpi2::Result::success)
            return false;
        const auto deadline = io.now() + 5000;
        while ((io.read(0) & mpi2::stateMask) != 0x20000000) {
            if (io.now() >= deadline)
                return false;
            io.pause();
        }
        io.write(0x48, freeIndex);
        io.write(0x6c, 0);
        online = true;
        return true;
    }
    bool shutdown() {
        bool fenced = false;
        if (online && (io.read(0) & mpi2::stateMask) == 0x20000000) {
            io.write(0, 0x40000000); // stop references to this session's rings
            const auto deadline = io.now() + 5000;
            while (io.now() < deadline && (io.read(0) & mpi2::stateMask) == 0x20000000)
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

    bool disconnect() {
        if (!online || !opened || stopping.load())
            return false;
        if (pendingWrites) {
            const uint8_t flush[6] = {0x10};
            Completion result;
            if (!execute(target, flush, sizeof(flush), 0, 0, 0, 600000, result) || result.status)
                return false;
        }
        return shutdown();
    }

    bool execute(uint16_t handle, const uint8_t *cdb, unsigned length, unsigned direction, uint64_t addr,
                 uint32_t count, unsigned timeout, Completion &result) {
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
        const bool writing = direction == 1;
        put32(p + 0x3c, count ? (writing ? 0x01000000 : 0x02000000) : 0);
        memcpy(p + 0x40, cdb, length);
        sge(p + 0x60, count, count ? addr : UINT64_MAX, writing);
        uint8_t reply[256]{};
        if (cdb[0] == 0x0a || (cdb[0] == 0x10 && (cdb[2] || cdb[3] || cdb[4])))
            pendingWrites = true; // A failed write may have reached the drive.
        if (!submit(true, handle, timeout, reply, sizeof(reply)))
            return false;
        if (!reply[2]) {
            if (cdb[0] == 0x10)
                pendingWrites = false;
            result.transferred = count;
            return true;
        } // direct success descriptor
        if (reply[2] * 4u < 28 || mpi2::le16(reply) != handle)
            return false;
        const unsigned status = mpi2::le16(reply + 14) & 0x7fff;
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
            pendingWrites = false;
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
        for (unsigned i = 0; i < 256 && !stopping.load(); i++) {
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
                return true;
            }
            if (!online)
                return false;
        }
        return false;
    }
};
} // namespace sas
