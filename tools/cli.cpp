// SPDX-License-Identifier: GPL-2.0-only
#include "Tape.hpp"
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string_view>

static int usage(bool help) {
    std::fputs("Usage: tape [--device ID] [OPTIONS] COMMAND [ARG]\n"
               "Both adapters: list, status, position, seek OBJECT, rewind, read, write, filemark, eod, safe-disconnect, reconnect\n"
               "SAS2308: read-record, append-record FILE\n"
               "Both adapters: inquiry, fsf, bsf, fsr, bsr, unload, health, alerts, log-page, limits, flush\n"
               "read (also read-file) streams through a filemark or end of data to stdout.\n"
               "Streaming accepts --block-size BYTES and --timeout-ms MS. The write command streams from stdin\n"
               "at the current tape position and ends with a filemark. SAS append-record writes one record at end of data.\n"
               "Use list to see adapter names and registry IDs. With multiple drives, use --device ID.\n",
               help ? stdout : stderr);
    return help ? 0 : 2;
}

static bool parseID(std::string_view text, uint64_t &value) {
    int base = 10;
    if (text.substr(0, 2) == "0x" || text.substr(0, 2) == "0X") {
        text.remove_prefix(2);
        base = 16;
    }
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, value, base);
    return result.ec == std::errc{} && result.ptr == end && value != 0;
}

static int dispatch(const std::vector<TapeDrive> &drives, uint64_t id, std::vector<char *> &args,
                    size_t commandIndex) {
    std::string_view command(args[commandIndex]);
    const TapeDrive *selected = nullptr;
    unsigned matches = 0;
    for (const auto &drive : drives) {
        if (id && id != drive.id)
            continue;
        selected = &drive;
        ++matches;
        if (command == "list")
            printf("%" PRIu64 "\t%s\t%s\n", drive.id,
                   drive.adapter == Adapter::sas2308 ? "SAS2308 (SAS)" : "QLE2560 (Fibre Channel)",
                   drive.model.c_str());
    }
    if (!matches) {
        fprintf(stderr, "No matching SAS2308 or QLE2560 tape drive. Run tape list.\n");
        return 1;
    }
    if (command == "list")
        return 0;
    if (matches != 1) {
        fprintf(stderr, "Found %u tape drives. Select one with tape --device ID.\n", matches);
        return 2;
    }

    const bool sasPrivate = command == "read-record" || command == "append-record" ||
                            command == "safe-disconnect" || command == "reconnect";
    if (selected->adapter == Adapter::sas2308 && sasPrivate) {
        if (commandIndex != 1)
            return usage(false);
        return sas_tape::run(int(args.size() - 1), args.data(), selected->service);
    }
    char readStream[] = "read";
    if (command == "read-file")
        args[commandIndex] = readStream;
    return scsi_tape::run(int(args.size() - 1), args.data(), selected->service, selected->adapter);
}

int tapeCLI(int argc, char **argv) {
    uint64_t id = 0;
    std::vector<char *> args{argv[0]};
    int i = 1;
    while (i < argc && !strncmp(argv[i], "--", 2)) {
        std::string_view option(argv[i++]);
        if (option == "--help")
            return usage(true);
        if (i == argc)
            return usage(false);
        if (option == "--device") {
            if (id || !parseID(argv[i], id))
                return usage(false);
        } else if (option == "--timeout-ms" || option == "--block-size") {
            args.push_back(argv[i - 1]);
            args.push_back(argv[i]);
        } else {
            return usage(false);
        }
        ++i;
    }
    const size_t commandIndex = args.size();
    if (i == argc || (!strcmp(argv[i], "list") && (i + 1 != argc || commandIndex != 1)))
        return usage(false);
    args.insert(args.end(), argv + i, argv + argc);
    args.push_back(nullptr);
    std::vector<TapeDrive> drives;
    auto kr = findTapeDrives(drives);
    int rc = 1;
    if (kr)
        fprintf(stderr, "Tape discovery failed (IOKit 0x%x).\n", kr);
    else
        rc = dispatch(drives, id, args, commandIndex);
    for (const auto &drive : drives)
        IOObjectRelease(drive.service);
    return rc;
}
