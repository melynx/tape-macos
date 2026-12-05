// SPDX-License-Identifier: GPL-2.0-only
#include "Tape.hpp"
#include <IOKit/scsi/SCSITaskLib.h>

static std::string product(io_service_t service) {
    auto value = IORegistryEntryCreateCFProperty(service, CFSTR("Product Identification"), nullptr, 0);
    char model[128]{};
    if (value) {
        if (CFGetTypeID(value) == CFStringGetTypeID())
            CFStringGetCString(static_cast<CFStringRef>(value), model, sizeof(model), kCFStringEncodingUTF8);
        CFRelease(value);
    }
    return model;
}

kern_return_t findTapeDrives(std::vector<TapeDrive> &drives) {
    // Sequential-access LUNs only. Registry enumeration works while a controller is offline.
    int type = 1;
    auto sequential = CFNumberCreate(nullptr, kCFNumberIntType, &type);
    const void *keys[] = {CFSTR(kIOPropertySCSITaskDeviceCategory), CFSTR("Peripheral Device Type")};
    const void *values[] = {CFSTR(kIOPropertySCSITaskUserClientDevice), sequential};
    auto properties = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                         &kCFTypeDictionaryValueCallBacks);
    CFRelease(sequential);
    auto matching = IOServiceMatching("IOService");
    CFDictionarySetValue(matching, CFSTR(kIOPropertyMatchKey), properties);
    CFRelease(properties);
    io_iterator_t iterator = 0;
    auto kr = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator);
    if (kr)
        return kr;
    while (auto service = IOIteratorNext(iterator)) {
        auto cls = IORegistryEntrySearchCFProperty(service, kIOServicePlane, CFSTR("IOUserClass"),
            nullptr, kIORegistryIterateRecursively | kIORegistryIterateParents);
        bool sas = cls && CFEqual(cls, CFSTR("SAS2308Driver"));
        bool qle = cls && CFEqual(cls, CFSTR("QLE2560Driver"));
        if (cls)
            CFRelease(cls);
        uint64_t id = 0;
        if (!sas && !qle) {
            IOObjectRelease(service);
            continue;
        }
        kr = IORegistryEntryGetRegistryEntryID(service, &id);
        if (kr || !id) {
            IOObjectRelease(service);
            if (!kr)
                kr = kIOReturnNotReady;
            break;
        }
        drives.push_back({id, service, sas ? Adapter::sas2308 : Adapter::qle2560, product(service)});
    }
    if (!IOIteratorIsValid(iterator))
        kr = kIOReturnNotReady;
    IOObjectRelease(iterator);
    return kr;
}

int main(int argc, char **argv) {
    return tapeCLI(argc, argv);
}
