// SPDX-License-Identifier: GPL-2.0-only
#include "SAS2308Driver.h"
#include "Transport.hpp"
#include "DMABuffer.hpp"
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOInterruptDispatchSource.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/OSAction.h>
#include <DriverKit/OSDictionary.h>
#include <PCIDriverKit/IOPCIFamilyDefinitions.h>

struct Registers {
    IOPCIDevice *pci;
    uint8_t index;
    IODispatchQueue *irqQueue = nullptr;
    bool irqEnabled = false, signalled = false; // signalled is owned by irqQueue
    void pauseForReply() {
        if (!irqEnabled) {
            pause();
            return;
        }
        // Release only the interrupt queue while sleeping. The worker retains
        // sole ownership of both descriptor rings throughout the wait.
        irqQueue->DispatchSync(^{
          if (!signalled)
              irqQueue->SleepWithDeadline(&signalled, kIOTimerClockMonotonicRaw,
                  clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) + 2000000);
          signalled = false;
        });
    }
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
    OSAction *irqAction = nullptr;
    IOInterruptDispatchSource *irq = nullptr;
    bool irqSeen = false, irqSetupAttempted = false;
    std::atomic<bool> published{false}, disconnected{false};
    bool stopping = false, asleep = false;
    static constexpr unsigned taskSlots = 32;
    struct Slot {
        bool inUse = false; // default queue owns the slot until completion
        uint64_t tag = 0;
        uint8_t lun = 0;
        std::atomic<bool> cancelled{false};
    } slots[taskSlots];
    unsigned assigned = 0;
    // The default queue owns the timer and the data-free control completion.
    IOTimerDispatchSource *disconnectTimer = nullptr;
    OSAction *timerAction = nullptr, *disconnectCompletion = nullptr;
    SCSIUserParallelResponse disconnectFailure{};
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
        if (ivars->irqAction)
            ivars->irqAction->release();
        if (ivars->irq)
            ivars->irq->release();
        if (ivars->transport.io.irqQueue)
            ivars->transport.io.irqQueue->release();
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
void SAS2308Driver::SetupInterrupt() {
    if (ivars->irqSetupAttempted)
        return;
    ivars->irqSetupAttempted = true;
    // Thunderbolt can publish legacy INTx at index zero and MSI at index one.
    // Select the message-signalled vector explicitly when both are present.
    uint32_t selected = UINT32_MAX;
    uint64_t interruptType = 0;
    for (uint32_t index = 0; index < 32; ++index) {
        uint64_t type = 0;
        if (IOInterruptDispatchSource::GetInterruptType(ivars->pci, index, &type))
            break;
        if (type & (kIOInterruptTypePCIMessaged | kIOInterruptTypePCIMessagedX)) {
            selected = index;
            interruptType = type;
            break;
        }
        if (type == kIOInterruptDispatchSourceTypeEdge && selected == UINT32_MAX) {
            selected = index;
            interruptType = type;
        }
    }
    auto &io = ivars->transport.io;
    if (selected != UINT32_MAX &&
        !IODispatchQueue::Create("SASInterrupt", kIODispatchQueueReentrant, 0, &io.irqQueue) &&
        !IOInterruptDispatchSource::Create(ivars->pci, selected, io.irqQueue, &ivars->irq) &&
        !CreateActionInterrupt(0, &ivars->irqAction) &&
        !ivars->irq->SetHandler(ivars->irqAction) && !ivars->irq->SetEnable(true))
        io.irqEnabled = true;
    os_log(OS_LOG_DEFAULT, "SAS2308: reply interrupts enabled %d index %u type %llx",
           io.irqEnabled, selected, interruptType);
}
void IMPL(SAS2308Driver, Interrupt) {
    auto &io = ivars->transport.io;
    io.signalled = true;
    io.irqQueue->Wakeup(&io.signalled);
    if (!ivars->irqSeen) {
        ivars->irqSeen = true;
        os_log(OS_LOG_DEFAULT, "SAS2308: received reply interrupt count %llu", count);
    }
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
    SetupInterrupt();
    if (!core.initialize(core.io.irqEnabled)) {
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
      auto &core = ivars->transport;
      bool found = false;
      while (!core.draining()) {
          if ((!core.opened && OpenController() != kIOReturnSuccess) || !core.discover()) {
              // Nothing is published yet. Keep checking for a later drive power-on;
              // Stop and sleep can interrupt the wait without waiting for a device.
              for (unsigned i = 0; i < 20 && !core.draining(); ++i)
                  IOSleep(100);
              continue;
          }
          found = true;
          break;
      }
      ivars->lifecycle->DispatchAsync(^{
        if (found && !ivars->transport.draining()) {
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
    ivars->transport.beginDrain(10000);
    if (!ivars->worker || !ivars->lifecycle)
        return Stop(provider, SUPERDISPATCH);
    retain();
    provider->retain();
    ivars->worker->DispatchAsync(^{
      if (!ivars->transport.finishDrain())
          os_log(OS_LOG_DEFAULT, "SAS2308: stop could not confirm buffered data");
      ivars->lifecycle->DispatchAsync(^{
        if (ivars->published.exchange(false))
            UserDestroyTargetForID(0);
        auto finish = ^{
          ivars->main->DispatchAsync(^{
            Stop(provider, SUPERDISPATCH);
            provider->release();
            release();
          });
        };
        if (ivars->irq) {
            ivars->irq->SetEnable(false);
            ivars->irq->Cancel(^{
              auto *action = ivars->irqAction;
              ivars->irqAction = nullptr;
              if (action)
                  action->release();
              finish();
            });
        } else {
            finish();
        }
      });
    });
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, SetPowerState) {
    if (!(powerFlags & kIOServicePowerCapabilityOn) && ivars->worker && !ivars->stopping &&
        !ivars->asleep) {
        ivars->asleep = true;
        ivars->transport.beginDrain(10000);
        retain();
        ivars->worker->DispatchAsync(^{
          if (!ivars->transport.finishDrain())
              os_log(OS_LOG_DEFAULT, "SAS2308: sleep could not confirm buffered data");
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
        ivars->transport.resume();
        if (!ivars->disconnected.load() && UserInitializeController() == kIOReturnSuccess)
            UserStartController();
    }
    return SetPowerState(powerFlags, SUPERDISPATCH);
}
bool SAS2308Driver::ArmDisconnectTimer(OSAction *completion, uint64_t identifier, uint64_t target) {
    auto &v = *ivars;
    if (IOTimerDispatchSource::Create(v.main, &v.disconnectTimer) ||
        CreateActionDisconnectTimeout(0, &v.timerAction) ||
        v.disconnectTimer->SetHandler(v.timerAction) || v.disconnectTimer->SetEnable(true) ||
        v.disconnectTimer->WakeAtTime(kIOTimerClockMonotonicRaw,
                                     v.transport.disconnectLimit() * 1000000ULL, 0)) {
        ReleaseDisconnectTimer();
        return false;
    }
    v.disconnectFailure = {};
    v.disconnectFailure.version = 1;
    v.disconnectFailure.fTargetID = target;
    v.disconnectFailure.fControllerTaskIdentifier = identifier;
    v.disconnectFailure.fServiceResponse = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    v.disconnectFailure.fCompletionStatus = kSCSITaskStatus_DeliveryFailure;
    v.disconnectCompletion = completion; // retained by the worker until retirement
    return true;
}

void SAS2308Driver::ReleaseDisconnectTimer() {
    auto timer = ivars->disconnectTimer;
    auto action = ivars->timerAction;
    ivars->disconnectTimer = nullptr;
    ivars->timerAction = nullptr;
    if (timer) {
        timer->SetEnable(false);
        // DriverKit uses the source until its asynchronous cancel callout.
        timer->Cancel(^{
          if (action)
              action->release();
          timer->release();
        });
    } else if (action) {
        action->release();
    }
}

void IMPL(SAS2308Driver, DisconnectTimeout) {
    if (action != ivars->timerAction || !ivars->disconnectCompletion)
        return;
    auto completion = ivars->disconnectCompletion;
    ivars->disconnectCompletion = nullptr;
    auto &r = ivars->disconnectFailure;
    ivars->slots[r.fControllerTaskIdentifier - 1].inUse = false;
    os_log(OS_LOG_DEFAULT, "SAS2308: disconnect deadline expired");
    ParallelTaskCompletion(completion, r);
}

kern_return_t IMPL(SAS2308Driver, UserProcessParallelTask) {
    if (!completion || !ivars->main || !ivars->worker)
        return kIOReturnBadArgument;
    auto task = parallelRequest;
    if (!task.fControllerTaskIdentifier || task.fControllerTaskIdentifier > ivars->taskSlots)
        return kIOReturnBadArgument;
    auto slot = &ivars->slots[task.fControllerTaskIdentifier - 1];
    if (slot->inUse)
        return kIOReturnBusy;
    const uint8_t zeroTail[6]{};
    const bool valid = task.version == 1 && task.fTargetID == 0 &&
        (task.fLogicalUnitBytes[0] == 0 || task.fLogicalUnitBytes[0] == 0x40) &&
        !memcmp(task.fLogicalUnitBytes + 2, zeroTail, sizeof(zeroTail)) &&
        task.fRequestedTransferCount <= 8 * 1024 * 1024;
    const auto control = sas::parseControl(task.fCommandDescriptorBlock, task.fCommandSize,
                                           task.fTransferDirection, task.fRequestedTransferCount);
    // Snapshot admission in submission order. Earlier tasks get to drain; a task
    // arriving behind this disconnect must not run later, even if the flush fails.
    auto &transport = ivars->transport;
    const bool admitted = valid && ivars->published && !transport.draining() &&
                          !transport.disconnectPending();
    const bool disconnect = admitted && control == sas::AdapterControl::disconnect &&
                            transport.beginDisconnect(task.fTimeoutInMilliSec);
    if (disconnect && !ArmDisconnectTimer(completion, task.fControllerTaskIdentifier, task.fTargetID)) {
        transport.endDisconnect();
        return kIOReturnNoResources;
    }
    const uint64_t admittedAt = disconnect ? transport.io.now() : 0;
    if (disconnect) {
        unsigned outstanding = 0;
        for (const auto &entry : ivars->slots)
            outstanding += entry.inUse;
        os_log(OS_LOG_DEFAULT, "SAS2308: disconnect admitted lun %u outstanding %u",
               unsigned(task.fLogicalUnitBytes[1]), outstanding);
    }
    slot->inUse = true;
    slot->tag = task.fTaskTagIdentifier;
    slot->lun = task.fLogicalUnitBytes[1];
    slot->cancelled = false;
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
        ivars->transport.manageIdle();
        ivars->transport.activeTag = task.fTaskTagIdentifier;
        if (admitted && !slot->cancelled && !ivars->transport.draining() &&
            !ivars->transport.deadlineExpired() && ivars->published) {
            auto &core = ivars->transport;
            if (control != sas::AdapterControl::none) {
                bool ok;
                if (control == sas::AdapterControl::disconnect) {
                    const auto queuedMs = core.io.now() - admittedAt;
                    ok = disconnect && core.disconnect(task.fLogicalUnitBytes[1], task.fLogicalUnitBytes[0]);
                    os_log(OS_LOG_DEFAULT, "SAS2308: disconnect lun %u queued ms %llu total ms %llu clean %d",
                           unsigned(task.fLogicalUnitBytes[1]), queuedMs, core.io.now() - admittedAt, ok);
                    if (ok)
                        ivars->disconnected = true;
                } else {
                    ok = core.opened && core.target && !ivars->disconnected.load();
                    if (!ok && !core.draining() && (core.opened || OpenController() == kIOReturnSuccess)) {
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
                // A later readiness probe may recover the controller after a fault.
                // Never resubmit the command which lost its completion.
                const uint8_t op = task.fCommandDescriptorBlock[0];
                if (!ivars->disconnected && !core.draining() && (!core.opened || !core.target) &&
                    (op == 0x00 || op == 0x12) && (core.opened || OpenController() == kIOReturnSuccess))
                    core.discover();
                sas::Completion completed;
                if (!ivars->disconnected.load() &&
                    core.sequentialLUN(task.fLogicalUnitBytes[1], task.fLogicalUnitBytes[0]) &&
                    !slot->cancelled && core.execute(core.target, task.fCommandDescriptorBlock, task.fCommandSize,
                                 task.fTransferDirection, task.fBufferIOVMAddr, uint32_t(task.fRequestedTransferCount),
                                 task.fTimeoutInMilliSec ? task.fTimeoutInMilliSec : 60000,
                                 completed, task.fLogicalUnitBytes[1], task.fLogicalUnitBytes[0])) {
                    r.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
                    r.fCompletionStatus = static_cast<SCSITaskStatus>(completed.status);
                    r.fBytesTransferred = completed.transferred;
                    static_assert(sizeof(r.fSenseBuffer) >= sizeof(completed.sense));
                    r.fSenseLength = completed.senseCount;
                    memcpy(r.fSenseBuffer, completed.sense, r.fSenseLength);
                }
            }
        }
        ivars->main->DispatchAsync(^{
          bool deliver = true;
          if (disconnect) {
              deliver = ivars->disconnectCompletion != nullptr;
              ivars->disconnectCompletion = nullptr;
              ReleaseDisconnectTimer();
              ivars->transport.endDisconnect();
          }
          if (deliver) {
              slot->inUse = false;
              ParallelTaskCompletion(completion, r);
          }
          completion->release();
          release();
        });
      });
    });
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserReportHBAHighestLogicalUnitNumber) {
    *value = 255;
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
    *count = ivars->taskSlots;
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
    if (ivars->assigned >= ivars->taskSlots)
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
kern_return_t SAS2308Driver::Manage(uint64_t target, uint64_t lun, uint64_t tag,
                                    uint8_t operation, uint32_t *response) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    auto &core = ivars->transport;
    if (target || lun > 255 || ivars->stopping || ivars->asleep || ivars->disconnected ||
        !ivars->published || core.draining() || core.disconnectPending())
        return kIOReturnSuccess;
    const auto action = static_cast<sas::TaskAction>(operation);
    if (!core.management.enqueue(action, uint8_t(lun), tag))
        return kIOReturnSuccess;
    for (auto &slot : ivars->slots) {
        if (!slot.inUse || action == sas::TaskAction::clearACA)
            continue;
        if (action != sas::TaskAction::resetTarget && slot.lun != lun)
            continue;
        if (action != sas::TaskAction::abortTask || slot.tag == tag)
            slot.cancelled = true;
    }
    retain();
    ivars->worker->DispatchAsync(^{
      ivars->transport.manageIdle();
      release();
    });
    const uint64_t deadline = core.io.now() + 6000;
    while (core.management.pending() && core.io.now() < deadline)
        IOSleep(1);
    if (core.management.collect())
        *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}
kern_return_t IMPL(SAS2308Driver, UserAbortTaskRequest) {
    return Manage(theT, theL, theQ, uint8_t(sas::TaskAction::abortTask), response);
}
kern_return_t IMPL(SAS2308Driver, UserAbortTaskSetRequest) {
    return Manage(theT, theL, 0, uint8_t(sas::TaskAction::abortSet), response);
}
kern_return_t IMPL(SAS2308Driver, UserClearACARequest) {
    return Manage(theT, theL, 0, uint8_t(sas::TaskAction::clearACA), response);
}
kern_return_t IMPL(SAS2308Driver, UserClearTaskSetRequest) {
    return Manage(theT, theL, 0, uint8_t(sas::TaskAction::clearSet), response);
}
kern_return_t IMPL(SAS2308Driver, UserLogicalUnitResetRequest) {
    return Manage(theT, theL, 0, uint8_t(sas::TaskAction::resetLUN), response);
}
kern_return_t IMPL(SAS2308Driver, UserTargetResetRequest) {
    return Manage(theT, 0, 0, uint8_t(sas::TaskAction::resetTarget), response);
}
