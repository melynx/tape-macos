// SPDX-License-Identifier: GPL-2.0-only
#include "SAS2308Driver.h"
#include "Transport.hpp"
#include "DMABuffer.hpp"
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/OSAction.h>
#include <DriverKit/OSDictionary.h>

struct Registers {
    IOPCIDevice *pci;
    uint8_t index;
    uint32_t read(unsigned offset) {
        uint32_t value = UINT32_MAX;
        pci->MemoryRead32(index, offset, &value);
        return value;
    }
    void write(unsigned offset, uint32_t value) {
        pci->MemoryWrite32(index, offset, value);
    }
    uint64_t now() {
        return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
    }
    void pause() {
        IOSleep(1);
    }
};

struct SAS2308Driver_IVars {
    sas::Transport<Registers, DMABuffer, IOService> transport;
    IODispatchQueue *worker = nullptr, *main = nullptr, *lifecycle = nullptr;
    IOPCIDevice *pci = nullptr;
    std::atomic<bool> published{false}, disconnected{false};
    bool stopping = false, asleep = false;
    unsigned assigned = 0;
};

bool SAS2308Driver::init() {
    ivars = nullptr;
    if (!super::init())
        return false;
    ivars = new SAS2308Driver_IVars;
    return ivars != nullptr;
}
void SAS2308Driver::free() {
    if (ivars) {
        ivars->transport.shutdown();
        if (ivars->worker)
            ivars->worker->release();
        if (ivars->lifecycle)
            ivars->lifecycle->release();
        if (ivars->main)
            ivars->main->release();
        if (ivars->pci)
            ivars->pci->release();
        delete ivars;
    }
    super::free();
}
kern_return_t IMPL(SAS2308Driver, Start) {
    ivars->pci = OSDynamicCast(IOPCIDevice, provider);
    if (!ivars->pci)
        return kIOReturnUnsupported;
    ivars->pci->retain();
    auto kr = CopyDispatchQueue(kIOServiceDefaultQueueName, &ivars->main);
    if (!kr)
        kr = IODispatchQueue::Create("SASWorker", 0, 0, &ivars->worker);
    if (!kr)
        kr = IODispatchQueue::Create("AuxiliaryQueue", 0, 0, &ivars->lifecycle);
    if (!kr)
        kr = SetDispatchQueue("AuxiliaryQueue", ivars->lifecycle);
    if (kr)
        return kr;
    return Start(provider, SUPERDISPATCH);
}
kern_return_t IMPL(SAS2308Driver, UserInitializeController) {
    return OpenController();
}
kern_return_t SAS2308Driver::OpenController() {
    auto pci = ivars->pci;
    auto &core = ivars->transport;
    auto kr = pci->Open(this, 0);
    if (kr)
        return kr;
    core.owner = this;
    core.opened = true;
    core.io.pci = pci;
    uint32_t id = 0, sub = 0;
    pci->ConfigurationRead32(0, &id);
    pci->ConfigurationRead32(0x2c, &sub);
    uint8_t type = 0;
    uint64_t size = 0;
    kr = pci->GetBARInfo(kPCIMemoryRangeBAR1, &core.io.index, &size, &type);
    if (kr || id != 0x00871000 || sub != 0x30301000 || size < 0xc8 ||
        (type != kPCIBARTypeM32 && type != kPCIBARTypeM64)) {
        core.shutdown();
        return kIOReturnUnsupported;
    }
    if (!core.initialize()) {
        os_log(OS_LOG_DEFAULT, "SAS2308: MPI2 initialization failed");
        core.shutdown();
        return kIOReturnIOError;
    }
    os_log(OS_LOG_DEFAULT, "SAS2308: IOC initialized, firmware %08x",
           sas::get32(core.facts + 0x20));
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserStartController) {
    retain();
    ivars->worker->DispatchAsync(^{
      const bool found = ivars->transport.discover();
      ivars->lifecycle->DispatchAsync(^{
        if (found && !ivars->transport.stopping.load()) {
            auto properties = OSDictionary::withCapacity(1);
            if (properties) {
                ivars->published = true; // target creation calls back on the default queue
                if (UserCreateTargetForID(0, properties))
                    ivars->published = false;
                properties->release();
            }
        }
        os_log(OS_LOG_DEFAULT, "SAS2308: tape target published %d", ivars->published.load());
        release();
      });
    });
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, Stop) {
    if (ivars->stopping)
        return kIOReturnSuccess;
    ivars->stopping = true;
    ivars->transport.stopping = true;
    if (!ivars->worker || !ivars->lifecycle)
        return Stop(provider, SUPERDISPATCH);
    retain();
    provider->retain();
    ivars->worker->DispatchAsync(^{
      ivars->transport.shutdown();
      ivars->lifecycle->DispatchAsync(^{
        if (ivars->published.exchange(false))
            UserDestroyTargetForID(0);
        ivars->main->DispatchAsync(^{
          Stop(provider, SUPERDISPATCH);
          provider->release();
          release();
        });
      });
    });
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, SetPowerState) {
    if (!(powerFlags & kIOServicePowerCapabilityOn) && ivars->worker && !ivars->stopping &&
        !ivars->asleep) {
        ivars->asleep = true;
        ivars->transport.stopping = true;
        retain();
        ivars->worker->DispatchAsync(^{
          ivars->transport.shutdown();
          ivars->lifecycle->DispatchAsync(^{
            if (!ivars->disconnected.load() && ivars->published.exchange(false))
                UserDestroyTargetForID(0);
            ivars->main->DispatchAsync(^{
              SetPowerState(powerFlags, SUPERDISPATCH);
              release();
            });
          });
        });
        return kIOReturnSuccess;
    }
    if ((powerFlags & kIOServicePowerCapabilityOn) && ivars->asleep && !ivars->stopping) {
        ivars->asleep = false;
        ivars->transport.stopping = false;
        if (!ivars->disconnected.load() && UserInitializeController() == kIOReturnSuccess)
            UserStartController();
    }
    return SetPowerState(powerFlags, SUPERDISPATCH);
}
kern_return_t IMPL(SAS2308Driver, UserProcessParallelTask) {
    if (!completion || !ivars->main || !ivars->worker)
        return kIOReturnBadArgument;
    auto task = parallelRequest;
    *response = kSCSIServiceResponse_Request_In_Process;
    retain();
    completion->retain();
    // Return to the framework before completing even a locally rejected task.
    ivars->main->DispatchAsync(^{
      ivars->worker->DispatchAsync(^{
        SCSIUserParallelResponse r{};
        r.version = 1;
        r.fTargetID = task.fTargetID;
        r.fControllerTaskIdentifier = task.fControllerTaskIdentifier;
        r.fServiceResponse = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
        r.fCompletionStatus = kSCSITaskStatus_DeliveryFailure;
        const uint8_t zeroTail[7]{};
        if (!ivars->transport.stopping.load() && ivars->published.load() && task.version == 1 &&
            task.fTargetID == 0 && task.fControllerTaskIdentifier == 1 &&
            (task.fLogicalUnitBytes[0] == 0 || task.fLogicalUnitBytes[0] == 0x40) &&
            !memcmp(task.fLogicalUnitBytes + 1, zeroTail, sizeof(zeroTail)) &&
            task.fRequestedTransferCount <= 8 * 1024 * 1024) {
            auto &core = ivars->transport;
            const auto control = sas::parseControl(task.fCommandDescriptorBlock, task.fCommandSize,
                                                   task.fTransferDirection, task.fRequestedTransferCount);
            if (control != sas::AdapterControl::none) {
                bool ok;
                if (control == sas::AdapterControl::disconnect) {
                    ok = ivars->disconnected.load() || core.disconnect();
                    if (ok)
                        ivars->disconnected = true;
                } else {
                    ok = core.opened && !ivars->disconnected.load();
                    if (!ok && !core.stopping && OpenController() == kIOReturnSuccess) {
                        ok = core.discover();
                        if (!ok)
                            core.shutdown();
                    }
                    if (ok)
                        ivars->disconnected = false;
                }
                os_log(OS_LOG_DEFAULT, "SAS2308: adapter control %u success %d PCI open %d",
                       unsigned(control), ok, core.opened);
                if (ok) {
                    r.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
                    r.fCompletionStatus = kSCSITaskStatus_GOOD;
                }
            } else if (!allowedTapeCommand(task.fCommandDescriptorBlock, task.fCommandSize,
                                     task.fTransferDirection, task.fRequestedTransferCount)) {
                r.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
                r.fCompletionStatus = kSCSITaskStatus_CHECK_CONDITION;
                r.fSenseLength = 18;
                r.fSenseBuffer[0] = 0x70;
                r.fSenseBuffer[2] = 5;
                r.fSenseBuffer[7] = 10;
                r.fSenseBuffer[12] = 0x20;
            } else {
                sas::Completion completed;
                if (!ivars->disconnected.load() && core.execute(core.target, task.fCommandDescriptorBlock, task.fCommandSize,
                                 task.fTransferDirection, task.fBufferIOVMAddr, uint32_t(task.fRequestedTransferCount),
                                 task.fTimeoutInMilliSec ? task.fTimeoutInMilliSec : 60000,
                                 completed)) {
                    r.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
                    r.fCompletionStatus = static_cast<SCSITaskStatus>(completed.status);
                    r.fBytesTransferred = completed.transferred;
                    static_assert(sizeof(r.fSenseBuffer) >= sizeof(completed.sense));
                    r.fSenseLength = completed.senseCount;
                    memcpy(r.fSenseBuffer, completed.sense, r.fSenseLength);
                }
            }
        }
        ParallelTaskCompletion(completion, r);
        completion->release();
        release();
      });
    });
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserReportHBAHighestLogicalUnitNumber) {
    *value = 0;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserDoesHBASupportSCSIParallelFeature) {
    *result = false;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserInitializeTargetForID) {
    return targetID == 0 && ivars->published.load() ? kIOReturnSuccess : kIOReturnNoDevice;
}
kern_return_t IMPL(SAS2308Driver, UserDoesHBAPerformAutoSense) {
    *result = true;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserDoesHBASupportMultiPathing) {
    *result = false;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserReportInitiatorIdentifier) {
    *id = 1;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserReportHighestSupportedDeviceID) {
    *id = 1;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserReportMaximumTaskCount) {
    *count = 1;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserDoesHBAPerformDeviceManagement) {
    *result = true;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserGetDMASpecification) {
    *maxTransferSize = 8 * 1024 * 1024;
    *alignment = 1;
    *numAddressBits = 64;
    *segmentType = kDMAOutputSegmentHost64;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserMapHBAData) {
    if (ivars->assigned >= 1)
        return kIOReturnNoResources;
    *uniqueTaskID = ++ivars->assigned; // DriverKit reserves task identifier zero.
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserMapBundledParallelTaskCommandAndResponseBuffers) {
    return kIOReturnUnsupported;
}
void IMPL(SAS2308Driver, UserProcessBundledParallelTasks) {
    // The framework must use the unbundled path after mapping was declined.
    os_log(OS_LOG_DEFAULT, "SAS2308: unexpected bundled task delivery");
}
kern_return_t IMPL(SAS2308Driver, UserAbortTaskRequest) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserAbortTaskSetRequest) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserClearACARequest) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserClearTaskSetRequest) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserLogicalUnitResetRequest) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserTargetResetRequest) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    return kIOReturnSuccess;
}
