// SPDX-License-Identifier: GPL-2.0-only
// Destructive hardware test. Append only at the operator's expected EOD.
#define TAPE_UNIFIED
#include "../tools/sas-tape.cpp"
#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <chrono>

using namespace sas_tape;
using Clock = std::chrono::steady_clock;
constexpr size_t recordSize = 4 * 1024 * 1024;
constexpr size_t numRecords = 12;
constexpr uint8_t writeRecord[] = {0x0a, 0, uint8_t(recordSize >> 16), 0, 0, 0};
constexpr uint8_t readRecord[] = {0x08, 0, uint8_t(recordSize >> 16), 0, 0, 0};
constexpr uint8_t spaceEOD[] = {0x11, 3, 0, 0, 0, 0};

struct Request {
    SCSITaskInterface **task = nullptr;
    SCSITaskSGElement sg{};
    bool submitted = false, completed = false, acknowledged = false;
    Clock::time_point completedAt{};
    std::vector<uint8_t> data;
    unsigned index = 0;
    static void complete(SCSIServiceResponse service, SCSITaskStatus status, UInt64 bytes,
                         void *ctx) {
        auto &r = *static_cast<Request *>(ctx);
        r.completedAt = Clock::now();
        r.completed = true;
        r.acknowledged = service == kSCSIServiceResponse_TASK_COMPLETE &&
                         status == kSCSITaskStatus_GOOD && bytes == r.data.size();
        printf("completion %u service=%u status=%u bytes=%llu ack=%d\n", r.index, unsigned(service),
               unsigned(status), bytes, r.acknowledged);
    }
    bool prepare(Device &d, const uint8_t *command, size_t length, unsigned timeout = 90000) {
        task = (*d.interface)->CreateSCSITask(d.interface);
        if (!task)
            return false;
        uint8_t cdb[16]{};
        memcpy(cdb, command, length);
        sg.address = reinterpret_cast<mach_vm_address_t>(data.data());
        sg.length = data.size();
        const auto direction = command[0] == 8 ? kSCSIDataTransfer_FromTargetToInitiator
                                               : kSCSIDataTransfer_FromInitiatorToTarget;
        return !(*task)->SetCommandDescriptorBlock(task, cdb, length) &&
               !(*task)->SetTimeoutDuration(task, timeout) &&
               !(*task)->SetTaskAttribute(task, kSCSITask_SIMPLE) &&
               !(*task)->SetScatterGatherEntries(
                   task, sg.length ? &sg : nullptr, sg.length ? 1 : 0, sg.length,
                   sg.length ? direction : kSCSIDataTransfer_NoDataTransfer) &&
               !(*task)->SetTaskCompletionCallback(task, complete, this);
    }
    bool submit() {
        auto result = (*task)->ExecuteTaskAsync(task);
        submitted = result == kIOReturnSuccess;
        if (!submitted)
            fprintf(stderr, "submit %u failed 0x%x\n", index, result);
        return submitted;
    }
    ~Request() {
        if (task)
            (*task)->Release(task);
    }
};

static bool number(const char *s, uint64_t &n) {
    const char *end = s + strlen(s);
    auto result = std::from_chars(s, end, n);
    return result.ec == std::errc{} && result.ptr == end;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    uint64_t registry, start;
    const bool reading = argc == 4 && !strcmp(argv[1], "--read-timeout");
    if (argc != 4 || (!reading && strcmp(argv[1], "--scratch")) || !number(argv[2], registry) ||
        !number(argv[3], start) || start > UINT64_MAX - numRecords ||
        (reading && start < numRecords)) {
        fprintf(
            stderr,
            "Usage: disconnect-load --scratch|--read-timeout SAS_DEVICE_ID EXPECTED_EOD_OBJECT\n");
        return 2;
    }
    Device device;
    for (auto service : devices()) {
        uint64_t id;
        if (!IORegistryEntryGetRegistryEntryID(service, &id) && id == registry)
            device.open(service);
        IOObjectRelease(service);
    }
    IdleSleepAssertion assertion;
    uint32_t fixed;
    bool wp;
    Position pos{};
    if (!device.interface || !assertion.acquire() || !ready(device) ||
        !blockMode(device, fixed, wp) || fixed || (!reading && wp) ||
        !device.command(spaceEOD, 6, nullptr, 0, 1800000).good() || !position(device, pos) ||
        pos.partition || !pos.objectKnown || pos.object != start) {
        fprintf(stderr, "Device, mode, or EOD precondition failed\n");
        return 1;
    }
    printf("endpoint=%llu start=%llu file=%llu record_bytes=%zu\n", registry, start, pos.file,
           recordSize);
    if (reading && !seekObject(device, start - numRecords, pos))
        return 1;
    if ((*device.interface)
            ->AddCallbackDispatcherToRunLoop(device.interface, CFRunLoopGetCurrent()))
        return 1;
    std::array<Request, numRecords + 1> requests;
    uint8_t disconnect[16], reconnect[16];
    sas::controlCDB(disconnect, sas::AdapterControl::disconnect);
    sas::controlCDB(reconnect, sas::AdapterControl::reconnect);
    for (unsigned i = 0; i < requests.size(); ++i) {
        auto &r = requests[i];
        r.index = i;
        if (i < numRecords) {
            r.data.resize(recordSize);
            if (reading) {
                if (!r.prepare(device, readRecord, sizeof(readRecord)))
                    return 1;
                continue;
            }
            arc4random_buf(r.data.data(), r.data.size());
            memcpy(r.data.data(), &i, sizeof(i));
            uint8_t digest[CC_SHA256_DIGEST_LENGTH];
            CC_SHA256(r.data.data(), recordSize, digest);
            printf("source %u sha256=", i);
            for (auto byte : digest)
                printf("%02x", byte);
            puts("");
            if (!r.prepare(device, writeRecord, sizeof(writeRecord)))
                return 1;
        } else if (!r.prepare(device, disconnect, sizeof(disconnect), reading ? 30 : 90000))
            return 1;
    }
    size_t submitted = 0;
    for (size_t i = 0; i < numRecords; ++i) {
        if (!requests[i].submit())
            break;
        ++submitted;
    }
    auto began = Clock::now();
    bool sentControl = requests.back().submit();
    for (;;) {
        bool pending = false;
        for (const auto &r : requests)
            pending |= r.submitted && !r.completed;
        if (!pending)
            break;
        if (Clock::now() - began > std::chrono::seconds(120)) {
            fprintf(stderr, "Completion timeout. Inspect the tape before any further writes.\n");
            std::_Exit(1);
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
    }
    (*device.interface)->RemoveCallbackDispatcherFromRunLoop(device.interface);
    size_t count = 0;
    for (size_t i = 0; i < numRecords; ++i)
        count += requests[i].acknowledged;
    const auto &control = requests.back();
    if (reading) {
        if (!sentControl || !control.completed)
            return 1;
        const auto controlMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(control.completedAt - began)
                .count();
        printf("read_timeout_ms=30 control_elapsed_ms=%lld submitted=%zu reads_acknowledged=%zu "
               "disconnect_acknowledged=%d\n",
               (long long)controlMs, submitted, count, control.acknowledged);
        // A failed disconnect does not establish an offline state. Check the
        // drive after all data callbacks retire, then restore its original EOD.
        if (!ready(device))
            return 1;
        if (!device.command(spaceEOD, 6, nullptr, 0, 1800000).good() || !position(device, pos) ||
            pos.partition || !pos.objectKnown || pos.object != start)
            return 1;
        printf("ready_after_timeout=1 restored_eod=%llu\n", pos.object);
        // Allow userspace callback scheduling jitter. The driver logs the expiry separately.
        return submitted == numRecords && !control.acknowledged && controlMs <= 150 ? 0 : 1;
    }
    printf(
        "writes_submitted=%zu writes_acknowledged=%zu disconnect_acknowledged=%d elapsed_ms=%lld\n",
        submitted, count, requests.back().acknowledged,
        (long long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began)
            .count());
    uint8_t tur[6]{};
    bool offline = !device.command(tur, sizeof(tur)).good();
    bool online =
        device.command(reconnect, sizeof(reconnect), nullptr, 0, 90000).good() && ready(device);
    printf("offline_checked=%d reconnected=%d\n", offline, online);
    if (!online || !device.command(spaceEOD, 6, nullptr, 0, 1800000).good() ||
        !position(device, pos) || pos.partition || !pos.objectKnown)
        return 1;
    printf("eod_after_reconnect=%llu\n", pos.object);
    if (pos.object < start || pos.object - start > numRecords)
        return 1;
    const size_t onTape = pos.object - start;
    if (!seekObject(device, start, pos))
        return 1;
    std::array<bool, numRecords> seen{};
    std::vector<uint8_t> actual(recordSize);
    for (size_t i = 0; i < onTape; ++i) {
        auto r = device.command(readRecord, sizeof(readRecord), actual.data(), recordSize);
        unsigned id;
        memcpy(&id, actual.data(), sizeof(id));
        if (!r.good() || r.transferred != recordSize || id >= numRecords || seen[id] ||
            !requests[id].acknowledged || (count == numRecords && id != i) ||
            actual != requests[id].data) {
            fprintf(stderr, "Unexpected record at object %llu\n", start + i);
            report(r);
            return 1;
        }
        seen[id] = true;
        printf("verified object=%llu record=%u bytes=%zu\n", start + i, id, actual.size());
    }
    bool success = submitted == numRecords && sentControl && requests.back().acknowledged &&
                   offline && count == numRecords && onTape == count && position(device, pos) &&
                   pos.objectKnown && !pos.partition && pos.object == start + count;
    printf("verified_records=%zu bytes=%zu result=%s\n", onTape, onTape * recordSize,
           success ? "PASS" : "FAIL");
    return success ? 0 : 1;
}
