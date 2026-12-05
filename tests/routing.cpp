// SPDX-License-Identifier: GPL-2.0-only
#include "../tools/Tape.hpp"
#include <cassert>
#include <initializer_list>

static std::vector<TapeDrive> fixture;
static std::vector<std::string> forwarded;
static io_service_t endpoint;
static Adapter adapter;
static kern_return_t discoveryError;
static unsigned releases;

kern_return_t findTapeDrives(std::vector<TapeDrive> &drives) {
    drives = fixture;
    return discoveryError;
}
// Simulated services are owned by the fixture, including when discovery fails partway.
IOReturn IOObjectRelease(io_object_t) {
    ++releases;
    return kIOReturnSuccess;
}

static int capture(int argc, char **argv, io_service_t service, Adapter route) {
    endpoint = service;
    adapter = route;
    forwarded.assign(argv + 1, argv + argc);
    assert(argv[argc] == nullptr);
    return 73; // Backend success and error codes must pass through unmodified.
}
int sas_tape::run(int n, char **args, io_service_t service) {
    return capture(n, args, service, Adapter::sas2308);
}
int scsi_tape::run(int n, char **args, io_service_t service, Adapter route) {
    return capture(n, args, service, route);
}
static int invoke(std::initializer_list<const char *> words) {
    endpoint = 0;
    releases = 0;
    forwarded.clear();
    std::vector<std::string> strings{"tape"};
    strings.insert(strings.end(), words.begin(), words.end());
    std::vector<char *> args;
    for (auto &s : strings)
        args.push_back(s.data());
    args.push_back(nullptr);
    return tapeCLI(int(strings.size()), args.data());
}
int main() {
    TapeDrive sas{25, 91, Adapter::sas2308, "SAS LTO"};
    TapeDrive qle{57, 92, Adapter::qle2560, "FC LTO"};
    assert(invoke({"status"}) == 1 && !endpoint);
    fixture = {qle};
    assert(invoke({"read-file"}) == 73 && endpoint == 92 && adapter == Adapter::qle2560);
    assert(forwarded == std::vector<std::string>{"read"});
    fixture = {sas, qle};
    assert(invoke({"list"}) == 0 && !endpoint && releases == 2);
    assert(invoke({"write"}) == 2 && !endpoint);
    assert(invoke({"--device", "999", "write"}) == 1 && !endpoint);
    assert(invoke({"--device", "0", "write"}) == 2 && !endpoint);
    assert(invoke({"--device", "25", "--device", "57", "write"}) == 2 && !endpoint);
    assert(invoke({"--device", "0x19", "read"}) == 73 && endpoint == 91 && adapter == Adapter::sas2308);
    assert(forwarded == std::vector<std::string>{"read"});
    assert(invoke({"--block-size", "4096", "--device", "57", "write"}) == 73 && endpoint == 92);
    assert((forwarded == std::vector<std::string>{"--block-size", "4096", "write"}));
    fixture = {sas};
    assert(invoke({"safe-disconnect"}) == 73 && endpoint == 91 && releases == 1);
    assert(invoke({"--timeout-ms", "5000", "read"}) == 73 && endpoint == 91);
    assert(invoke({"--block-size", "8388608", "write"}) == 73 && adapter == Adapter::sas2308);
    discoveryError = kIOReturnNotReady;
    assert(invoke({"append-record", "test.bin"}) == 1 && !endpoint && releases == 1);
}
