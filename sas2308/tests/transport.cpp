// SPDX-License-Identifier: GPL-2.0-only
#include "../driver/Transport.hpp"
#include <cassert>
#include <vector>
#include <cstdlib>

// Simulate the PCI BAR and the DMA objects visible to firmware. The firmware
// model reads the request bytes and device addresses produced by the driver.
struct PCI {
    uint16_t command = 0;
    uint32_t state = mpi2::ready, low = 0, interruptMask = 0;
    uint64_t ms = 0, base = 0x101000000, requests = 0, post = 0, freeQ = 0;
    uint64_t replyAt = UINT64_MAX;
    uint64_t addressOnBus = 0x5000000000001234;
    bool flushFails = false, highPriority = false, holdIO = false, targetLost = false;
    bool completeOriginal = true, originalFirst = false;
    uint8_t tmResponse = 0;
    unsigned fwPost = 0;
    std::vector<uint8_t> managementOps;
    uint8_t *ram = nullptr;
    unsigned hostPost = 0, hostFree = 31, fwFree = 0, phase = 0, words = 0, half = 0, reqBytes = 0;
    bool badAddress = false, stopReply = false, closed = false;
    std::vector<uint32_t> message;
    std::vector<uint16_t> response;
    std::vector<uint8_t> opcodes, commandLUNs;
    void ConfigurationRead16(unsigned, uint16_t *v) {
        *v = command;
    }
    void ConfigurationWrite16(unsigned, uint16_t v) {
        command = v;
    }
    void Close(void *, unsigned) {
        assert(!(command & 4));
        closed = true;
    }
    uint8_t *ptr(uint64_t a, size_t size) {
        assert(a >= base && size <= 65536 && a - base <= 65536 - size);
        return ram + (a - base);
    }
    static uint64_t get64(const uint8_t *p) {
        uint64_t v;
        memcpy(&v, p, 8);
        return v;
    }
    void accept() {
        auto p = reinterpret_cast<const uint8_t *>(message.data());
        uint8_t bytes[64]{};
        bytes[3] = p[3];
        bytes[2] = 16;
        if (p[3] == 3) {
            assert(words == 3);
            bytes[1] = 2;
            bytes[0x18] = 16;
            bytes[0x24] = 32;
            bytes[0x30] = 2;
            bytes[0x32] = highPriority;
            bytes[0x34] = 64;
            bytes[0x36] = 16;
        } else {
            assert(p[3] == 2 && words == 18 && p[0] == 4);
            reqBytes = mpi2::le16(p + 26) * 4;
            assert(reqBytes == 128);
            fwFree = fwPost = 0;
            requests = get64(p + 40);
            post = get64(p + 48);
            freeQ = get64(p + 56);
            assert(mpi2::le16(p + 28) == 32 && mpi2::le16(p + 30) == 32);
        }
        response.resize(32);
        memcpy(response.data(), bytes, 64);
        half = 0;
        phase = 3;
    }
    uint32_t read(unsigned reg) {
        if (reg == 0x34)
            return interruptMask;
        if (reg == 0x30)
            return phase == 1 || phase == 3 || phase == 4;
        if (reg != 0)
            return 0;
        return state | ((phase > 0 && phase < 4) ? mpi2::active : 0) |
               (phase == 3 ? response.at(half) : 0);
    }
    void postReply(uint64_t descriptor) {
        sas::put64(ptr(post + fwPost * 8, 8), descriptor);
        fwPost = (fwPost + 1) % 32;
    }
    void submit(uint32_t high) {
        if (stopReply)
            return;
        assert(command & 4);
        const auto smid = low >> 16;
        assert(smid == 1 || smid == 2);
        auto p = ptr(requests + smid * reqBytes, reqBytes);
        auto address = sas::get32(ptr(freeQ + fwFree * 4, 4));
        uint64_t desc = uint64_t(address) << 32 | 0x10001;
        auto r = ptr((base & 0xffffffff00000000ull) | address, 64);
        memset(r, 0, 64);
        r[2] = 12;
        r[3] = p[3];
        if (smid == 2) {
            assert(highPriority && !high && (low & 0xff) == 6 && p[3] == 1);
            assert(mpi2::le16(p) == 0x45 && mpi2::le16(p + 0x30) == (p[5] == 1));
            managementOps.push_back(p[5]);
            r[2] = 7;
            r[4] = tmResponse;
            r[5] = p[5];
            sas::put16(r, 0x45);
            fwFree = (fwFree + 1) % 32;
            if (holdIO && completeOriginal && originalFirst)
                postReply(0x10000);
            postReply(uint64_t(address) << 32 | 0x20001);
            if (holdIO && completeOriginal && !originalFirst)
                postReply(0x10000);
            return;
        }
        if (p[3] == 4) {
            assert((low & 0xff) == 8 && p[6] == 0x12 && p[0x17] == 15);
            assert(p[31] == 0xd3); // a terminal simple element, including for the header request
            r[0x17] = 15;
            r[4] = 14;
            if (p[0] == 1) {
                assert((sas::get32(p + 28) & 0xffffff) == 56);
                auto page = ptr(get64(p + 32), 56);
                memset(page, 0, 56);
                sas::put64(page + 12, addressOnBus);
                page[24] = 0x45;
                page[32] = 1;
                sas::put32(page + 28, 0x401);
            } else
                assert(!p[0]);
        } else if (!p[3]) {
            assert(high >> 16 == 0x45 && (low & 0xff) == 0 && mpi2::le16(p) == 0x45 &&
                   p[0x14] == 24);
            if (holdIO)
                return;
            opcodes.push_back(p[64]);
            commandLUNs.push_back(p[0x35]);
            sas::put16(r, 0x45);
            const auto n = sas::get32(p + 28);
            if (p[64] == 0x0a) {
                assert(n == 64 && sas::get32(p + 60) == 0x01000000u);
                assert(sas::get32(p + 96) == (0xd7000000u | n));
                assert(ptr(get64(p + 100), n)[0] == 0x5a);
                sas::put32(r + 20, n);
            } else {
                assert(sas::get32(p + 60) == (n ? 0x02000000u : 0));
                assert(sas::get32(p + 96) == (0xd3000000u | n));
            }
            if (targetLost) {
                r[14] = 0x43;
            } else if (p[64] == 0x12) {
                assert(n == 96);
                ptr(get64(p + 100), n)[0] = p[0x35] == 2 ? 8 : 1;
                sas::put32(r + 20, 36);
                r[14] = 0x45;
            } else if (p[64] == 8) {
                r[12] = 2;
                r[13] = 1;
                sas::put32(r + 24, 18);
                ptr((base & 0xffffffff00000000ull) | sas::get32(p + 12), 96)[2] = 0x80;
            } else {
                assert(p[64] == 0 || p[64] == 0x0a || p[64] == 0x10);
                if (p[64] == 0x10 && flushFails)
                    r[12] = 2;
                else
                    desc = 0x10000;
            }
        } else
            assert(p[3] == 6);
        if (desc & 1)
            fwFree = (fwFree + 1) % 32;
        if (badAddress)
            desc = 0xbadbad0000010001ull;
        postReply(desc);
    }
    void write(unsigned reg, uint32_t value) {
        if (reg == 0x34)
            interruptMask = value;
        if (reg == 0) {
            if (value == 0x40000000 && !phase) {
                state = mpi2::ready;
                return;
            }
            if (!phase) {
                assert(value >> 24 == 0x42);
                words = (value >> 16) & 255;
                message.clear();
                phase = 1;
            } else {
                assert(phase == 2);
                message.push_back(value);
                if (message.size() == words)
                    accept();
            }
        } else if (reg == 0x30) {
            if (phase == 1)
                phase = 2;
            else if (phase == 3 && ++half == response.size())
                phase = 4;
            else if (phase == 4) {
                if (message[0] >> 24 == 2)
                    state = 0x20000000;
                phase = 0;
            }
        } else if (reg == 0xc0)
            low = value;
        else if (reg == 0xc4)
            submit(value);
        else if (reg == 0x6c)
            hostPost = value;
        else if (reg == 0x48)
            hostFree = value;
    }
};
struct Buffer {
    uint8_t *bytes = nullptr;
    uint64_t address = 0;
    PCI *pci = nullptr;
    int create(PCI *p, size_t n) {
        pci = p;
        address = p->base;
        bytes = (uint8_t *)calloc(1, n);
        p->ram = bytes;
        return !bytes;
    }
    void release() {
        if (bytes) {
            assert(pci->closed);
            free(bytes);
            bytes = nullptr;
        }
    }
};
struct Registers {
    PCI *pci = nullptr;
    uint64_t now() {
        return pci->ms;
    }
    void pauseForReply() { pause(); }
    void pause() {
        if (++pci->ms == pci->replyAt)
            pci->postReply(0x10000);
    }
    uint32_t read(unsigned reg) {
        return pci->read(reg);
    }
    void write(unsigned reg, uint32_t v) {
        pci->write(reg, v);
    }
};
static void managementTest() {
    using sas::TaskAction;
    PCI pci;
    pci.highPriority = true;
    sas::Transport<Registers, Buffer, void> core;
    core.opened = true;
    core.io.pci = &pci;
    assert(core.initialize(true) && !(pci.interruptMask & 8) && core.discover());
    for (auto op : {TaskAction::resetTarget, TaskAction::resetLUN, TaskAction::abortSet,
                    TaskAction::clearSet, TaskAction::clearACA}) {
        assert(core.management.enqueue(op, 0, 0));
        core.manageIdle();
        assert(core.management.collect());
        assert(pci.managementOps.back() == unsigned(op));
    }
    pci.tmResponse = 5;
    assert(core.management.enqueue(TaskAction::clearACA, 0, 0));
    core.manageIdle();
    assert(!core.management.collect());
    pci.tmResponse = 8;
    sas::Completion result;
    uint8_t tur[6]{};
    pci.holdIO = true;
    for (auto first : {true, false}) {
        pci.originalFirst = first;
        const auto before = pci.managementOps.size();
        assert(!core.execute(core.target, tur, 6, 0, 0, 0, 10, result));
        assert(core.opened && pci.managementOps.size() == before + 1 && pci.managementOps.back() == 1);
    }
    core.activeTag = 41;
    assert(core.management.enqueue(TaskAction::abortTask, 0, 41));
    assert(core.execute(core.target, tur, 6, 0, 0, 0, 10, result));
    assert(core.management.collect() && core.opened);
    // A management ack alone never releases an original I/O buffer.
    pci.completeOriginal = false;
    assert(!core.execute(core.target, tur, 6, 0, 0, 0, 10, result) && pci.closed);
    assert(core.management.enqueue(TaskAction::resetTarget, 0, 0));
    assert(!core.management.collect() && !core.management.claim());
    assert(core.management.enqueue(TaskAction::resetTarget, 0, 0) && core.management.claim());
    assert(!core.management.collect() && !core.management.enqueue(TaskAction::resetTarget, 0, 0));
    core.management.finish(true);
    assert(core.management.enqueue(TaskAction::resetTarget, 0, 0));
}

static void drainTimeoutTest() {
    PCI pci;
    sas::Transport<Registers, Buffer, void> core;
    core.opened = true;
    core.io.pci = &pci;
    assert(core.initialize() && core.discover());
    sas::Completion result;
    const uint8_t write[6] = {0x0a, 0, 0, 0, 64};
    pci.ram[8192] = 0x5a;
    assert(core.execute(core.target, write, 6, 1, pci.base + 8192, 64, 5, result));
    pci.stopReply = true;
    core.beginDrain(20);
    core.beginDrain(8);
    const auto before = pci.ms;
    assert(!core.finishDrain() && pci.closed && pci.ms - before <= 8);
    assert(!core.finishDrain()); // outstanding buffer was never confirmed
}

static void disconnectBudgetTest() {
    PCI pci;
    sas::Transport<Registers, Buffer, void> core;
    core.opened = true;
    core.io.pci = &pci;
    assert(core.initialize() && core.discover());

    // The selected LUN was never written through this controller instance.
    assert(core.sequentialLUN(1, 0x40));
    pci.flushFails = true;
    assert(core.beginDisconnect(0));
    assert(!core.disconnect(1, 0x40) && core.opened);
    assert(pci.opcodes.back() == 0x10 && pci.commandLUNs.back() == 1);
    core.endDisconnect();
    pci.flushFails = false;

    assert(core.beginDisconnect(900000));
    pci.ms += 60000;
    auto previous = pci.opcodes.size();
    assert(!core.disconnect(0, 0) && pci.opcodes.size() == previous);
    core.endDisconnect();

    // Time spent behind queued I/O is deducted from the selected LUN flush.
    assert(core.beginDisconnect(20));
    pci.ms += 17;
    pci.holdIO = true;
    pci.replyAt = pci.ms + 4;
    const auto limit = core.disconnectLimit();
    assert(limit - pci.ms == 3);
    assert(!core.disconnect(1, 0x40) && core.opened && pci.ms == limit + 1);
    // The late flush retired its DMA, but cannot close the still-usable adapter.
    pci.holdIO = false;
    core.beginDrain(10);
    core.endDisconnect();
    assert(core.draining()); // disconnect completion cannot reopen admission during sleep
    core.shutdown();
}

int main() {
    managementTest();
    drainTimeoutTest();
    disconnectBudgetTest();
    for (bool malformed : {false, true}) {
        PCI pci;
        sas::Transport<Registers, Buffer, void> core;
        core.opened = true;
        core.io.pci = &pci;
        assert(core.initialize());
        assert(core.discover());
        assert(core.target == 0x45 && pci.opcodes == std::vector<uint8_t>{0x12});
        uint8_t cdb[6] = {};
        sas::Completion result;
        for (unsigned i = 0; i < 100; i++)
            assert(core.execute(core.target, cdb, 6, 0, 0, 0, 1, result));
        cdb[0] = 8;
        assert(core.execute(core.target, cdb, 6, 2, pci.base + 8192, 64, 1, result));
        assert(result.status == 2 && result.senseCount == 18 && result.sense[2] == 0x80);
        cdb[0] = 0x0a;
        cdb[4] = 64;
        pci.ram[8192] = 0x5a;
        assert(!allowedTapeCommand(cdb, 6, 2, 64));
        assert(!allowedTapeCommand(cdb, 6, 1, 63));
        assert(core.execute(core.target, cdb, 6, 1, pci.base + 8192, 64, 5, result));
        cdb[1] = cdb[4] = 1;
        assert(allowedTapeCommand(cdb, 6, 1, 64));
        cdb[0] = 0x10;
        cdb[1] = 0;
        assert(core.execute(core.target, cdb, 6, 0, 0, 0, 5, result));
        assert(!allowedTapeCommand(cdb, 6, 1, 1));
        cdb[1] = 1;
        assert(!allowedTapeCommand(cdb, 6, 0, 0)); // IMMED would acknowledge before flush.
        cdb[1] = 0;
        const uint8_t select[] = {0x15, 0x10, 0, 0, 12, 0};
        assert(allowedTapeCommand(select, 6, 1, 12));
        assert(!allowedTapeCommand(select, 6, 2, 12));
        assert(!allowedTapeCommand(select, 6, 1, 11));
        const uint8_t unload[] = {0x1b, 0, 0, 0, 0, 0};
        assert(allowedTapeCommand(unload, 6, 0, 0));
        cdb[4] = 0;
        assert(core.execute(core.target, cdb, 6, 0, 0, 0, 5, result));
        auto before = pci.opcodes.size();
        assert(core.beginDisconnect(90000));
        assert(!core.beginDisconnect(90000));
        assert(core.disconnect(0, 0) && pci.opcodes.size() == before + 1 && pci.closed);
        assert(pci.opcodes.back() == 0x10 && pci.commandLUNs.back() == 0);
        core.endDisconnect();
        assert(!core.execute(core.target, cdb, 6, 0, 0, 0, 5, result));
        pci.closed = false;
        core.opened = true;
        assert(core.initialize());
        ++pci.addressOnBus;
        assert(!core.discover());
        --pci.addressOnBus;
        assert(core.discover());
        assert(core.sequentialLUN(1, 0x40) && !core.sequentialLUN(2, 0));
        const uint8_t write[6] = {0x0a, 0, 0, 0, 64};
        pci.ram[8192] = 0x5a;
        assert(core.execute(core.target, write, 6, 1, pci.base + 8192, 64, 5, result));
        assert(core.execute(core.target, write, 6, 1, pci.base + 8192, 64, 5, result, 1, 0x40));
        pci.flushFails = true;
        assert(core.beginDisconnect(90000));
        assert(!core.disconnect(1, 0x40) && core.opened && pci.opcodes.back() == 0x10);
        assert(pci.commandLUNs.back() == 1); // selected first even when lower LUN 0 is dirty
        core.endDisconnect();
        pci.flushFails = false;
        assert(core.beginDisconnect(90000));
        assert(core.disconnect(1, 0x40) && !core.opened && pci.opcodes.back() == 0x10);
        core.endDisconnect();
        assert(pci.commandLUNs[pci.commandLUNs.size() - 2] == 1 && pci.commandLUNs.back() == 0);
        pci.closed = false;
        core.opened = true;
        assert(core.initialize() && core.discover());
        pci.targetLost = true;
        assert(!core.execute(core.target, cdb, 6, 0, 0, 0, 5, result) && core.target == 0);
        pci.targetLost = false;
        ++pci.addressOnBus;
        assert(!core.discover());
        --pci.addressOnBus;
        assert(core.discover() && core.target == 0x45);
        uint8_t control[16];
        sas::controlCDB(control, sas::AdapterControl::reconnect);
        assert(sas::parseControl(control, 16, 0, 0) == sas::AdapterControl::reconnect);
        assert(sas::parseControl(control, 16, 1, 1) == sas::AdapterControl::none);
        control[15] = 7;
        assert(sas::parseControl(control, 16, 0, 0) == sas::AdapterControl::none);
        assert(!allowedTapeCommand(control, 16, 0, 0));
        pci.ram[8192] = 0x5a;
        assert(core.execute(core.target, write, 6, 1, pci.base + 8192, 64, 5, result));
        core.beginDrain(10);
        assert(core.draining() && core.finishDrain() && pci.closed && pci.opcodes.back() == 0x10);
        core.resume();
        pci.closed = false;
        core.opened = true;
        assert(core.initialize() && core.discover());
        auto accepted = pci.opcodes.size();
        for (auto op : {0x0a, 0x19, 0x04, 0x15, 0x8a, 0x80, 0xb5, 0xff}) {
            cdb[0] = op;
            assert(!core.execute(core.target, cdb, 6, 0, 0, 0, 5, result));
        }
        assert(accepted == pci.opcodes.size());
        cdb[0] = 8;
        assert(!allowedTapeCommand(cdb, 6, 1, 64));
        assert(!allowedTapeCommand(cdb, 5, 2, 64));
        pci.badAddress = malformed;
        pci.stopReply = !malformed;
        assert(!core.execute(core.target, cdb, 6, 2, pci.base + 8192, 64, 5, result));
        assert(pci.closed && !(pci.command & 4));
        core.shutdown();
    }
}
