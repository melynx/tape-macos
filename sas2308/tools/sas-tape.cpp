// SPDX-License-Identifier: GPL-2.0-only
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/scsi/SCSITaskLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include "Sense.hpp"
#include "../../tools/Tape.hpp"
#include "../driver/TapeCommands.hpp"
#include <charconv>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <cerrno>
#include <cinttypes>
#include <vector>
#include <string>
#include <unistd.h>
#include <signal.h>

namespace sas_tape {
struct Reply {
    IOReturn error = kIOReturnError;
    SCSITaskStatus status = kSCSITaskStatus_No_Status;
    SCSIServiceResponse service = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    uint64_t transferred = 0;
    uint8_t sense[252]{};
    Sense parsed;
    bool good() const {
        return !error && service == kSCSIServiceResponse_TASK_COMPLETE &&
               status == kSCSITaskStatus_GOOD;
    }
};
struct IdleSleepAssertion {
    IOPMAssertionID id = kIOPMNullAssertionID;
    bool acquire() {
        return IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep,
                                           kIOPMAssertionLevelOn, CFSTR("SAS2308 tape operation"),
                                           &id) == kIOReturnSuccess;
    }
    ~IdleSleepAssertion() {
        if (id != kIOPMNullAssertionID)
            IOPMAssertionRelease(id);
    }
};
struct Device {
    SCSITaskDeviceInterface **interface = nullptr;
    ~Device() {
        if (interface) {
            (*interface)->ReleaseExclusiveAccess(interface);
            (*interface)->Release(interface);
        }
    }
    bool open(io_service_t service) {
        IOCFPlugInInterface **plugin = nullptr;
        SInt32 score = 0;
        auto r = IOCreatePlugInInterfaceForService(service, kIOSCSITaskDeviceUserClientTypeID,
                                                   kIOCFPlugInInterfaceID, &plugin, &score);
        if (r || !plugin)
            return false;
        HRESULT query =
            (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOSCSITaskDeviceInterfaceID),
                                      reinterpret_cast<LPVOID *>(&interface));
        // QueryInterface retains the device interface. Drop only our plugin
        // reference; IODestroyPlugInInterface also stops the shared plugin.
        (*plugin)->Release(plugin);
        if (query || !interface)
            return false;
        r = (*interface)->ObtainExclusiveAccess(interface);
        if (r) {
            fprintf(stderr, "Exclusive tape access failed: 0x%x\n", r);
            (*interface)->Release(interface);
            interface = nullptr;
            return false;
        }
        return true;
    }
    Reply command(const uint8_t *cdb, uint8_t length, void *data = nullptr, uint32_t count = 0,
                  uint32_t timeout = 60000) {
        Reply result;
        auto **task = (*interface)->CreateSCSITask(interface);
        if (!task) {
            fprintf(stderr, "CreateSCSITask failed\n");
            return result;
        }
        const char *stage = "SetCommandDescriptorBlock";
        uint8_t local[16]{};
        memcpy(local, cdb, length);
        auto r = (*task)->SetCommandDescriptorBlock(task, local, length);
        if (!r) {
            stage = "SetTimeoutDuration";
            r = (*task)->SetTimeoutDuration(task, timeout);
        }
        if (!r) {
            stage = "SetTaskAttribute";
            r = (*task)->SetTaskAttribute(task, kSCSITask_SIMPLE);
        }
        SCSITaskSGElement sg{};
        sg.address = reinterpret_cast<mach_vm_address_t>(data);
        sg.length = count;
        if (!r) {
            stage = "SetScatterGatherEntries";
            const auto direction = cdb[0] == 0x0a ? kSCSIDataTransfer_FromInitiatorToTarget
                                                  : kSCSIDataTransfer_FromTargetToInitiator;
            r = (*task)->SetScatterGatherEntries(task, count ? &sg : nullptr, count ? 1 : 0, count,
                                                 count ? direction : kSCSIDataTransfer_NoDataTransfer);
        }
        if (!r) {
            stage = "SetAutoSenseDataBuffer";
            r = (*task)->SetAutoSenseDataBuffer(
                task, reinterpret_cast<SCSI_Sense_Data *>(result.sense), sizeof(result.sense));
        }
        UInt64 transferred = 0;
        if (!r) {
            stage = "ExecuteTaskSync";
            r = (*task)->ExecuteTaskSync(task, nullptr, &result.status, &transferred);
        }
        if (r)
            fprintf(stderr, "%s failed: 0x%x\n", stage, r);
        result.error = r;
        result.transferred = transferred;
        (*task)->GetSCSIServiceResponse(task, &result.service);
        result.parsed = decodeSense(result.sense, sizeof(result.sense));
        (*task)->Release(task);
        return result;
    }
};
static void report(const Reply &r) {
    fprintf(stderr,
            "SCSI error=0x%x service=%u status=0x%02x transferred=%" PRIu64
            " sense=%x/%02x/%02x filemark=%u EOM=%u ILI=%u\n",
            r.error, unsigned(r.service), unsigned(r.status), r.transferred, r.parsed.key,
            r.parsed.asc, r.parsed.ascq, r.parsed.filemark, r.parsed.eom, r.parsed.ili);
    if (r.parsed.valid) {
        // This is the sense header's declared length, bounded by our zero-filled
        // autosense buffer, not an independently reported received byte count.
        const size_t length = std::min(sizeof(r.sense), size_t(8) + r.sense[7]);
        fprintf(stderr,
                "Sense response=0x%02x deferred=%u information-valid=%u information=%" PRId64
                " raw-header-length=%zu raw=",
                r.sense[0] & 0x7f, r.parsed.deferred, r.parsed.informationValid,
                r.parsed.information, length);
        for (size_t i = 0; i < length; ++i)
            fprintf(stderr, "%s%02x", i ? " " : "", r.sense[i]);
        fputc('\n', stderr);
    }
}
static std::vector<io_service_t> devices() {
    auto matching = IOServiceMatching("IOService");
    auto properties = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(properties, CFSTR(kIOPropertySCSITaskDeviceCategory),
                         CFSTR(kIOPropertySCSITaskUserClientDevice));
    CFDictionarySetValue(matching, CFSTR(kIOPropertyMatchKey), properties);
    CFRelease(properties);
    io_iterator_t iterator = 0;
    std::vector<io_service_t> found;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator))
        return found;
    while (auto service = IOIteratorNext(iterator)) {
        CFTypeRef userClass = IORegistryEntrySearchCFProperty(
            service, kIOServicePlane, CFSTR("IOUserClass"), nullptr,
            kIORegistryIterateRecursively | kIORegistryIterateParents);
        bool ours = userClass && CFEqual(userClass, CFSTR("SAS2308Driver"));
        if (userClass)
            CFRelease(userClass);
        if (ours)
            found.push_back(service);
        else
            IOObjectRelease(service);
    }
    IOObjectRelease(iterator);
    return found;
}
static bool outputAll(const uint8_t *data, size_t size) {
    while (size) {
        ssize_t n = ::write(STDOUT_FILENO, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        data += n;
        size -= size_t(n);
    }
    return true;
}
static bool ready(Device &device) {
    uint8_t cdb[6]{};
    for (unsigned i = 0; i < 4; ++i) {
        auto r = device.command(cdb, 6);
        if (r.good())
            return true;
        // A reset or media change can leave a pending unit attention.
        if (r.error || r.service != kSCSIServiceResponse_TASK_COMPLETE || !r.parsed.valid ||
            r.parsed.key != 6) {
            report(r);
            return false;
        }
    }
    return false;
}
static bool blockMode(Device &device, uint32_t &fixed, bool &protectedMedia) {
    uint8_t mode[12]{};
    const uint8_t modeSense[] = {0x1a, 0, 0, 0, sizeof(mode), 0};
    auto r = device.command(modeSense, 6, mode, sizeof(mode));
    if (!r.good() || r.transferred < sizeof(mode) || mode[3] < 8) {
        report(r);
        return false;
    }
    protectedMedia = (mode[2] & 0x80) != 0;
    fixed = uint32_t(mode[9]) << 16 | uint32_t(mode[10]) << 8 | mode[11];
    return true;
}
static int readFile(Device &device, bool oneRecord) {
    uint32_t fixed;
    bool protectedMedia;
    if (!blockMode(device, fixed, protectedMedia))
        return 1;
    uint32_t capacity = fixed ? fixed : 8u << 20;
    if (capacity > 8u << 20) {
        fprintf(stderr, "Tape block exceeds 8 MiB\n");
        return 1;
    }
    std::vector<uint8_t> buffer(capacity);
    const unsigned units = fixed ? 1 : capacity;
    uint8_t cdb[] = {
        8, uint8_t(fixed != 0), uint8_t(units >> 16), uint8_t(units >> 8), uint8_t(units), 0};
    do {
        auto r = device.command(cdb, 6, buffer.data(), capacity, 600000);
        const auto &s = r.parsed;
        const bool check = !r.error && r.service == kSCSIServiceResponse_TASK_COMPLETE &&
                           r.status == kSCSITaskStatus_CHECK_CONDITION && s.valid && !s.deferred;
        const bool shortBlock = check && !fixed && s.key == 0 && s.ili && s.informationValid &&
                                s.information >= 0 && uint64_t(s.information) <= capacity &&
                                r.transferred == capacity - uint64_t(s.information);
        const bool end = check && ((s.key == 0 && s.filemark) || s.key == 8);
        if (r.transferred > capacity || (!r.good() && !shortBlock && !end)) {
            report(r);
            return 1;
        }
        if (r.transferred && !outputAll(buffer.data(), r.transferred)) {
            perror("stdout");
            return 1;
        }
        if (end)
            return 0;
        if (!r.transferred) {
            fprintf(stderr, "Empty record without an end condition\n");
            return 1;
        }
    } while (!oneRecord);
    return 0;
}
struct Position {
    uint32_t partition;
    uint64_t object, file;
    bool objectKnown, fileKnown, bop, eop;
};
static bool position(Device &device, Position &p) {
    const uint8_t cdb[10] = {0x34, 6};
    uint8_t data[32]{};
    auto r = device.command(cdb, sizeof(cdb), data, sizeof(data));
    if (!r.good() || r.transferred != sizeof(data)) {
        report(r);
        return false;
    }
    p = {be32(data + 4), be64(data + 8), be64(data + 16),
         !(data[0] & 4), !(data[0] & 8), bool(data[0] & 0x80), bool(data[0] & 0x40)};
    return true;
}
static bool seekObject(Device &device, uint64_t object, Position &actual) {
    uint8_t locate[16] = {0x92};
    for (unsigned i = 0; i < 8; ++i)
        locate[4 + i] = uint8_t(object >> (56 - i * 8));
    auto r = device.command(locate, sizeof(locate), nullptr, 0, 1800000);
    if (!r.good()) {
        report(r);
        return false;
    }
    if (!position(device, actual) || !actual.objectKnown || actual.object != object) {
        fprintf(stderr, "Seek position verification failed\n");
        return false;
    }
    return true;
}
static void printPosition(const Position &p) {
    printf("partition=%u object=%s file=%s BOP=%u EOP=%u\n", p.partition,
           p.objectKnown ? std::to_string(p.object).c_str() : "unknown",
           p.fileKnown ? std::to_string(p.file).c_str() : "unknown", p.bop, p.eop);
}
// Hold exclusive access across positioning, one write, flush and independent readback.
static int appendRecord(Device &device, const char *path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    auto size = input.tellg();
    if (size <= 0 || size > (8 << 20)) {
        fprintf(stderr, "Input must be a readable file containing 1 byte to 8 MiB.\n");
        return 1;
    }
    std::vector<uint8_t> expected(static_cast<size_t>(size));
    if (!input.seekg(0).read(reinterpret_cast<char *>(expected.data()), size))
        return 1;
    const uint32_t length = static_cast<uint32_t>(expected.size());
    uint32_t fixed;
    bool protectedMedia;
    if (!blockMode(device, fixed, protectedMedia))
        return 1;
    if (protectedMedia || (fixed && fixed != length)) {
        fprintf(stderr, "Cannot append: write-protect=%u, fixed block size=%u, input size=%u\n",
                protectedMedia, fixed, length);
        return 1;
    }
    const uint8_t endOfData[] = {0x11, 3, 0, 0, 0, 0};
    auto r = device.command(endOfData, sizeof(endOfData), nullptr, 0, 1800000);
    if (!r.good()) {
        report(r);
        return 1;
    }
    Position pos{};
    if (!position(device, pos) || !pos.objectKnown) {
        fprintf(stderr, "Could not determine append position.\n");
        return 1;
    }
    const uint64_t object = pos.object;
    fprintf(stderr, "Appending %u bytes at logical object %" PRIu64 "\n", length, object);
    const uint32_t units = fixed ? 1 : length;
    uint8_t transfer[] = {
        0x0a, uint8_t(fixed != 0), uint8_t(units >> 16), uint8_t(units >> 8), uint8_t(units), 0};
    r = device.command(transfer, 6, expected.data(), length, 600000);
    if (!r.good() || r.transferred != length) {
        fprintf(stderr, "WRITE was issued once; the result may be partial or unknown.\n");
        report(r);
        return 1;
    }
    const uint8_t flush[] = {0x10, 0, 0, 0, 0, 0};
    r = device.command(flush, 6, nullptr, 0, 600000);
    if (!r.good()) {
        fprintf(stderr, "Tape flush failed.\n");
        report(r);
        return 1;
    }
    if (!seekObject(device, object, pos)) {
        fprintf(stderr, "Readback locate failed.\n");
        return 1;
    }
    transfer[0] = 0x08;
    std::vector<uint8_t> actual(length);
    r = device.command(transfer, 6, actual.data(), length, 600000);
    if (!r.good() || r.transferred != length || actual != expected) {
        fprintf(stderr, "Readback verification failed.\n");
        report(r);
        return 1;
    }
    printf("Verified %u bytes against the input file at logical object %" PRIu64 "\n", length,
           object);
    return 0;
}
int run(int argc, char **argv, io_service_t endpoint) {
    const std::string command = argc > 1 ? argv[1] : "";
    const bool append = command == "append-record";
    const bool seek = command == "seek";
    const bool reading = command == "read-file" || command == "read-record";
    auto control = sas::AdapterControl::none;
    if (command == "safe-disconnect")
        control = sas::AdapterControl::disconnect;
    if (command == "reconnect")
        control = sas::AdapterControl::reconnect;
    const bool known = append || seek || reading || control != sas::AdapterControl::none ||
                       command == "list" || command == "rewind" || command == "status" ||
                       command == "position";
    uint64_t object = 0;
    bool valid = known && argc == (append || seek ? 3 : 2);
    if (valid && seek) {
        const char *end = argv[2] + strlen(argv[2]);
        auto parsed = std::from_chars(argv[2], end, object);
        valid = parsed.ec == std::errc{} && parsed.ptr == end;
    }
    if (!valid) {
        bool help = argc == 2 && command == "--help";
        fprintf(help ? stdout : stderr, "Usage: sas-tape list|status|position|seek OBJECT|rewind|"
                "read-record|read-file|safe-disconnect|reconnect|append-record FILE\n");
        return help ? 0 : 2;
    }
    // The unified CLI retains the exact registry endpoint selected during discovery.
    std::vector<io_service_t> tapes;
    if (endpoint) {
        IOObjectRetain(endpoint);
        tapes.push_back(endpoint);
    } else {
        tapes = devices();
    }
    if (!strcmp(argv[1], "list")) {
        printf("%zu SAS2308 tape device(s)\n", tapes.size());
        for (auto tape : tapes) {
            io_string_t path{};
            if (!IORegistryEntryGetPath(tape, kIOServicePlane, path))
                puts(path);
            IOObjectRelease(tape);
        }
        return tapes.empty() ? 1 : 0;
    }
    if (tapes.size() != 1) {
        fprintf(stderr, "Expected one SAS2308 tape drive, found %zu\n", tapes.size());
        return 1;
    }
    if (control != sas::AdapterControl::none) {
        auto capability = IORegistryEntrySearchCFProperty(tapes[0], kIOServicePlane,
            CFSTR("SAS2308CoordinatedDisconnect"), nullptr,
            kIORegistryIterateRecursively | kIORegistryIterateParents);
        bool supported = capability && CFEqual(capability, kCFBooleanTrue);
        if (capability)
            CFRelease(capability);
        if (!supported) {
            IOObjectRelease(tapes[0]);
            fprintf(stderr, "The attached SAS2308 driver does not support software disconnect.\n");
            return 1;
        }
    }
    if (reading && isatty(STDOUT_FILENO)) {
        fprintf(stderr, "Redirect binary tape data to a file or pipe\n");
        return 2;
    }
    Device device;
    bool opened = device.open(tapes[0]);
    IOObjectRelease(tapes[0]);
    if (!opened)
        return 1;
    IdleSleepAssertion assertion;
    assertion.acquire();
    if (control != sas::AdapterControl::none) {
        uint8_t command[16];
        sas::controlCDB(command, control);
        auto r = device.command(command, sizeof(command), nullptr, 0, 900000);
        if (!r.good()) {
            report(r);
            return 1;
        }
        puts(control == sas::AdapterControl::disconnect ? "Adapter disconnected" : "Adapter connected");
        return 0;
    }
    if (!ready(device))
        return 1;
    if (command == "status") {
        puts("Ready");
        return 0;
    }
    if (command == "position" || seek) {
        Position actual{};
        if (!(seek ? seekObject(device, object, actual) : position(device, actual)))
            return 1;
        printPosition(actual);
        return 0;
    }
    if (append)
        return appendRecord(device, argv[2]);
    if (reading)
        return readFile(device, !strcmp(argv[1], "read-record"));
    const uint8_t rewind[] = {1, 0, 0, 0, 0, 0};
    auto r = device.command(rewind, 6, nullptr, 0, 600000);
    if (!r.good())
        report(r);
    return r.good() ? 0 : 1;
}
} // namespace sas_tape

#ifndef TAPE_UNIFIED
int main(int argc, char **argv) {
    const std::string command = argc > 1 ? argv[1] : "";
    if (command == "list" || command == "status" || command == "read-file" ||
        command == "read-record" || command == "append-record" || command == "safe-disconnect" ||
        command == "reconnect")
        return sas_tape::run(argc, argv, IO_OBJECT_NULL);
    if (command == "--help")
        puts("SAS2308 also supports read-file, read-record, append-record, safe-disconnect and reconnect.");
    return scsi_tape::run(argc, argv, IO_OBJECT_NULL, Adapter::sas2308);
}
#endif
