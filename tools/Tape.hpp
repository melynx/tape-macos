// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <IOKit/IOKitLib.h>
#include <cstdint>
#include <string>
#include <vector>

enum class Adapter { sas2308, qle2560 };
struct TapeDrive {
    uint64_t id;
    io_service_t service;
    Adapter adapter;
    std::string model;
};

// Discovery transfers one retained service reference per result to the caller.
kern_return_t findTapeDrives(std::vector<TapeDrive> &drives);
int tapeCLI(int argc, char **argv);
namespace sas_tape {
int run(int argc, char **argv, io_service_t endpoint);
}
namespace scsi_tape {
int run(int argc, char **argv, io_service_t endpoint, Adapter adapter);
}
