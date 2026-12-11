// MagpieController: spike of a hardware-less SCSI controller dext.
//
// Question this spike answers: can an IOUserSCSIParallelInterfaceController
// subclass load with IOUserResources as its provider (no PCI device), and
// will macOS attach its own CD/DVD stack to a target the dext invents?
//
// It is a "software controller" (macOS 27.3 and later): the kernel creates no
// DMA mapping for a task, and the data is reached through UserCopyDataBuffer.
// Before 27.3 a controller without an IOMMU could only serve buffers of one
// physical segment (README findings 2 and 3).
//
// The single target is ID 0, LUN 0. While a bridge is attached (the host app,
// through MagpieUserClient), its commands are forwarded to the bridge and
// complete when the bridge answers. Without a bridge an EmulatedDrive with an
// empty tray answers them.

#include <os/log.h>
#include <string.h>

#include <DriverKit/DriverKit.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOReturn.h>
#include <DriverKit/IOKitKeys.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/OSBoolean.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSNumber.h>
#include <DriverKit/storage/IOStorageControllerCharacteristics.h>
#include <SCSIControllerDriverKit/IOUserSCSIParallelInterfaceController.h>

#include "MagpieController.h"
#include "MagpieUserClient.h"
#include "MagpieBridge.h"
#include "EmulatedDrive.h"

#define Log(fmt, ...) os_log(OS_LOG_DEFAULT, "magpie: " fmt, ##__VA_ARGS__)

static const uint64_t kInitiatorID = 7;
static const uint64_t kTargetID    = 0;

static const uint32_t kMaxTasks = 16;

// A command that was sent to the bridge and waits for its answer.
struct PendingTask {
    uint32_t                   tag;          // 0: slot is free
    uint32_t                   slot;         // index in the table, picks the completion queue
    SCSIUserParallelTask       task;
    OSAction *                 completion;   // retained
    IOBufferMemoryDescriptor * buffer;       // data-in buffer at +1, or null
};

struct MagpieController_IVars {
    IOLock *           lock;                 // guards bridge, pending and nextBridgeTag
    MagpieUserClient * bridge;               // retained while attached
    PendingTask        pending[kMaxTasks];
    uint32_t           nextBridgeTag;
    IODispatchQueue * auxiliaryQueue;
    IODispatchQueue * interruptQueue;
    IODispatchQueue * completionQueues[2 * kMaxTasks];   // see completeLater: one per pending slot, then a pool for local answers
    uint32_t          nextLocalQueue;
    uint32_t          nextTaskID;
    uint32_t          lastLoggedOutcome[3];   // TEST UNIT READY, GET EVENT STATUS, READ CD
    uint64_t          largestReadCD;          // bytes, largest READ CD transfer seen so far
    bool              loggedDataAddress;      // fBufferIOVMAddr of the first data-in task was logged
    magpie::EmulatedDrive drive;
};

// MARK: - Lifecycle

bool MagpieController::init()
{
    if (!super::init()) {
        return false;
    }
    ivars = IONewZero(MagpieController_IVars, 1);
    if (!ivars) {
        return false;
    }
    ivars->lock = IOLockAlloc();
    if (!ivars->lock) {
        return false;
    }
    ivars->drive.reset();
    ivars->drive.setDiscAvailable(false);
    return true;
}

void MagpieController::free()
{
    if (ivars) {
        OSSafeReleaseNULL(ivars->auxiliaryQueue);
        OSSafeReleaseNULL(ivars->interruptQueue);
        for (uint32_t i = 0; i < 2 * kMaxTasks; i++) {
            OSSafeReleaseNULL(ivars->completionQueues[i]);
        }
        OSSafeReleaseNULL(ivars->bridge);
        IOLockFreeZero(ivars->lock);
    }
    IOSafeDeleteNULL(ivars, MagpieController_IVars, 1);
    super::free();
}

kern_return_t IMPL(MagpieController, Start)
{
    Log("Start, provider class %{public}s", provider ? provider->GetClassName() : "(null)");

    // The header says the dext should create "AuxiliaryQueue" and
    // "InterruptQueue". Only AuxiliaryQueue is named by a QUEUENAME in the
    // class, and SetDispatchQueue("InterruptQueue") fails with
    // kIOReturnBadArgument (seen on macOS 27.2 and 27.3), so that one is best effort.
    kern_return_t ret = IODispatchQueue::Create("AuxiliaryQueue", 0, 0, &ivars->auxiliaryQueue);
    if (ret != kIOReturnSuccess) {
        Log("creating AuxiliaryQueue failed: 0x%x", ret);
        return ret;
    }
    ret = SetDispatchQueue("AuxiliaryQueue", ivars->auxiliaryQueue);
    if (ret != kIOReturnSuccess) {
        Log("setting AuxiliaryQueue failed: 0x%x", ret);
        return ret;
    }
    ret = IODispatchQueue::Create("InterruptQueue", 0, 0, &ivars->interruptQueue);
    if (ret != kIOReturnSuccess) {
        Log("creating InterruptQueue failed: 0x%x", ret);
        return ret;
    }
    ret = SetDispatchQueue("InterruptQueue", ivars->interruptQueue);
    if (ret != kIOReturnSuccess) {
        Log("setting InterruptQueue failed (continuing): 0x%x", ret);
    }

    for (uint32_t i = 0; i < 2 * kMaxTasks; i++) {
        ret = IODispatchQueue::Create("MagpieCompletion", 0, 0, &ivars->completionQueues[i]);
        if (ret != kIOReturnSuccess) {
            Log("creating a completion queue failed: 0x%x", ret);
            return ret;
        }
    }

    ret = Start(provider, SUPERDISPATCH);
    Log("super Start returned 0x%x", ret);
    return ret;
}

kern_return_t IMPL(MagpieController, Stop)
{
    Log("Stop");
    return Stop(provider, SUPERDISPATCH);
}

// MARK: - Controller description

kern_return_t IMPL(MagpieController, UserInitializeController)
{
    Log("UserInitializeController");

    // Declare a software controller. The key is only accepted here, while the
    // controller initializes, and stays set for its life. Without it the
    // controller would fall back to DMA mappings, which cannot work without an
    // IOMMU, so a refusal is an error.
    OSDictionary * properties = OSDictionary::withCapacity(1);
    if (!properties) {
        return kIOReturnNoMemory;
    }
    properties->setObject(kIOPropertySoftwareIOKey, kOSBooleanTrue);
    kern_return_t ret = UserSetHBAProperties(properties);
    OSSafeReleaseNULL(properties);
    Log("UserSetHBAProperties (software I/O) returned 0x%x", ret);
    if (ret != kIOReturnSuccess) {
        return ret;
    }

    OSDictionary * constraints = OSDictionary::withCapacity(8);
    if (!constraints) {
        return kIOReturnNoMemory;
    }
    auto put = [constraints](const char * key, uint64_t value) {
        OSNumber * n = OSNumber::withNumber(value, 64);
        constraints->setObject(key, n);
        OSSafeReleaseNULL(n);
    };
    // Upper layers may hand us any buffer. No byte-count limit is set: this
    // call ignores those keys, they would have to go in the Info.plist
    // personality (README finding 3). A segment count of 1 makes
    // IOBlockStorageDriver cut a request at every page boundary and round down
    // to whole sectors, which leaves nothing for a sector that straddles two
    // pages.
    put(kIOMaximumSegmentCountReadKey, 256);
    put(kIOMaximumSegmentCountWriteKey, 256);
    put(kIOMaximumSegmentByteCountReadKey, 64 * 1024);
    put(kIOMaximumSegmentByteCountWriteKey, 64 * 1024);
    put(kIOMinimumSegmentAlignmentByteCountKey, 1);
    put(kIOMaximumSegmentAddressableBitCountKey, 64);
    put(kIOMinimumHBADataAlignmentMaskKey, 0);

    ret = UserReportHBAConstraints(constraints);
    OSSafeReleaseNULL(constraints);
    Log("UserReportHBAConstraints returned 0x%x", ret);
    return ret;
}

kern_return_t IMPL(MagpieController, UserStartController)
{
    Log("UserStartController");
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserReportInitiatorIdentifier)
{
    *id = kInitiatorID;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserReportHighestSupportedDeviceID)
{
    // The family scans IDs 0...highest (skipping the initiator): only target 0.
    *id = kTargetID;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserReportHBAHighestLogicalUnitNumber)
{
    *value = 0;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserReportMaximumTaskCount)
{
    *count = kMaxTasks;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserDoesHBAPerformDeviceManagement)
{
    // Let the family probe for targets itself.
    *result = false;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserDoesHBASupportSCSIParallelFeature)
{
    *result = false;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserInitializeTargetForID)
{
    Log("UserInitializeTargetForID %llu", targetID);
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserDoesHBAPerformAutoSense)
{
    *result = true;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserDoesHBASupportMultiPathing)
{
    *result = false;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserGetDMASpecification)
{
    // A software controller gets no DMA mappings, so nothing here restricts a
    // buffer. Do not ask for page alignment: before 27.3 that made the kernel
    // copy misaligned transfers through a bounce buffer, and they came back as
    // zeros with a GOOD status (README finding 3).
    Log("UserGetDMASpecification");
    *maxTransferSize = 1024 * 1024;
    *alignment = 1;
    *numAddressBits = 64;
    *segmentType = kDMAOutputSegmentHost64;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserMapHBAData)
{
    // Task ID 0 is reserved.
    ivars->nextTaskID += 1;
    if (ivars->nextTaskID == 0) {
        ivars->nextTaskID = 1;
    }
    *uniqueTaskID = ivars->nextTaskID;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserMapBundledParallelTaskCommandAndResponseBuffers)
{
    // Decline (header says kIOReturnFailure, which DriverKit does not define):
    // the framework then uses UserProcessParallelTask, one task at a time.
    return kIOReturnUnsupported;  // any non-success value
}

void IMPL(MagpieController, UserProcessBundledParallelTasks)
{
    // Not used: bundled buffers were declined above.
    Log("unexpected UserProcessBundledParallelTasks (%u tasks)", parallelRequestSlotIndicesCount);
}

// MARK: - Completing tasks

static void logOutcome(MagpieController_IVars * ivars, const SCSIUserParallelTask & task, const char * via,
                       uint8_t status, const uint8_t * sense, uint8_t senseLength, uint64_t length)
{
    // Polling (TEST UNIT READY, GET EVENT STATUS) and bulk reads would flood
    // the log: log those only when the outcome changes. A READ CD is also
    // logged when it is the largest so far.
    const uint8_t * cdb = task.fCommandDescriptorBlock;
    const uint8_t op = cdb[0];
    const bool noisy = op == 0x00 || op == 0x4A || op == 0xBE;
    const uint32_t slot = op == 0x00 ? 0 : op == 0x4A ? 1 : 2;
    const uint32_t outcome = ((uint32_t)op << 16) | ((uint32_t)status << 8) | (senseLength > 12 ? sense[12] : 0);
    const bool largest = op == 0xBE && task.fRequestedTransferCount > ivars->largestReadCD;
    if (largest) ivars->largestReadCD = task.fRequestedTransferCount;
    if (noisy && !largest && outcome == ivars->lastLoggedOutcome[slot]) {
        return;
    }
    if (noisy) ivars->lastLoggedOutcome[slot] = outcome;
    if (senseLength > 13) {
        Log("%{public}s op 0x%02x [%02x %02x %02x %02x %02x %02x %02x %02x %02x] len %llu -> status 0x%02x sense %x/%02x/%02x",
            via, op, cdb[1], cdb[2], cdb[3], cdb[4], cdb[5], cdb[6], cdb[7], cdb[8], cdb[9],
            task.fRequestedTransferCount, status, sense[2] & 0x0F, sense[12], sense[13]);
    } else {
        Log("%{public}s op 0x%02x [%02x %02x %02x %02x %02x %02x %02x %02x %02x] len %llu -> status 0x%02x, %llu bytes",
            via, op, cdb[1], cdb[2], cdb[3], cdb[4], cdb[5], cdb[6], cdb[7], cdb[8], cdb[9],
            task.fRequestedTransferCount, status, length);
    }
}

static SCSIUserParallelResponse makeResponse(const SCSIUserParallelTask & task, SCSIServiceResponse service,
                                             uint8_t status, const uint8_t * sense, uint8_t senseLength, uint64_t length)
{
    SCSIUserParallelResponse resp;
    memset(&resp, 0, sizeof(resp));
    resp.version = kScsiUserParallelTaskResponseCurrentVersion1;
    resp.fTargetID = task.fTargetID;
    resp.fControllerTaskIdentifier = task.fControllerTaskIdentifier;
    resp.fServiceResponse = service;
    resp.fCompletionStatus = (SCSITaskStatus)status;
    resp.fBytesTransferred = length;
    if (senseLength) {
        memcpy(resp.fSenseBuffer, sense, senseLength);
        resp.fSenseLength = senseLength;
    }
    return resp;
}

// Fixed-format sense data for CHECK CONDITION.
static void makeSense(uint8_t * sense, uint8_t key, uint8_t asc, uint8_t ascq)
{
    memset(sense, 0, 18);
    sense[0] = 0x70; sense[2] = key; sense[7] = 10; sense[12] = asc; sense[13] = ascq;
}

// Completes a task on a completion queue: the one of its pending slot, or for
// an answer of the local drive one of a second pool (slot kMaxTasks and up).
// ParallelTaskCompletion can block, and while it does the kernel calls back
// into the dext: completing a failed read makes the kernel start removing the
// disc inside that call. So it must not run on a queue the dext needs to
// answer the kernel: not in the user client's ExternalMethod, and not inline
// in UserProcessParallelTask. Each of those left the dext stuck and a read
// hanging when the daemon went away mid-read (seen on macOS 27.3).
// Takes over the caller's reference to `completion`.
static void completeLater(MagpieController * controller, MagpieController_IVars * ivars, uint32_t slot,
                          OSAction * completion, const SCSIUserParallelResponse & response)
{
    const SCSIUserParallelResponse resp = response;
    ivars->completionQueues[slot % (2 * kMaxTasks)]->DispatchAsync(^{
        controller->ParallelTaskCompletion(completion, resp);
        completion->release();
    });
}

// MARK: - Bridge

kern_return_t IMPL(MagpieController, NewUserClient)
{
    IOService * client = nullptr;
    kern_return_t ret = Create(this, "UserClientProperties", &client);
    if (ret != kIOReturnSuccess || !client) {
        Log("creating the user client failed: 0x%x", ret);
        return ret != kIOReturnSuccess ? ret : kIOReturnError;
    }
    *userClient = OSDynamicCast(IOUserClient, client);
    if (!*userClient) {
        client->release();
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

kern_return_t MagpieController::BridgeAttach(MagpieUserClient * client)
{
    IOLockLock(ivars->lock);
    const bool taken = ivars->bridge != nullptr;
    if (!taken) {
        client->retain();
        ivars->bridge = client;
    }
    IOLockUnlock(ivars->lock);
    Log("bridge %{public}s", taken ? "refused: one is attached already" : "attached");
    return taken ? kIOReturnExclusiveAccess : kIOReturnSuccess;
}

// Takes the pending tasks out of the table (all, or the one with this task
// tag) and completes them without a drive answer.
static uint32_t takePending(MagpieController_IVars * ivars, bool all, uint64_t taskTag, PendingTask * out)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < kMaxTasks; i++) {
        PendingTask & p = ivars->pending[i];
        if (p.tag != 0 && (all || p.task.fTaskTagIdentifier == taskTag)) {
            out[count++] = p;
            p.tag = 0;
        }
    }
    return count;
}

void MagpieController::BridgeDetach(MagpieUserClient * client)
{
    PendingTask lost[kMaxTasks];
    uint32_t count = 0;
    MagpieUserClient * old = nullptr;
    IOLockLock(ivars->lock);
    if (ivars->bridge == client) {
        old = ivars->bridge;
        ivars->bridge = nullptr;
        count = takePending(ivars, true, 0, lost);
        ivars->drive.setDiscAvailable(false);   // the local drive reports a removed disc
    }
    IOLockUnlock(ivars->lock);
    if (!old) {
        return;
    }
    Log("bridge detached, %u commands were waiting", count);
    // The disc is gone with the bridge: NOT READY, MEDIUM NOT PRESENT.
    uint8_t sense[18];
    makeSense(sense, 0x02, 0x3A, 0x00);
    for (uint32_t i = 0; i < count; i++) {
        OSSafeReleaseNULL(lost[i].buffer);   // before the task completes
        completeLater(this, ivars, lost[i].slot, lost[i].completion,
                      makeResponse(lost[i].task, kSCSIServiceResponse_TASK_COMPLETE, kSCSITaskStatus_CHECK_CONDITION, sense, 18, 0));
    }
    OSSafeReleaseNULL(old);
}

kern_return_t MagpieController::BridgeComplete(const MagpieBridgeCompletion * header, const uint8_t * data)
{
    PendingTask done = {};
    IOLockLock(ivars->lock);
    for (uint32_t i = 0; i < kMaxTasks; i++) {
        if (header->tag != 0 && ivars->pending[i].tag == header->tag) {
            done = ivars->pending[i];
            ivars->pending[i].tag = 0;
            break;
        }
    }
    IOLockUnlock(ivars->lock);
    if (done.tag == 0) {
        return kIOReturnNotFound;   // aborted meanwhile, or never sent
    }

    uint64_t length = 0;
    if (header->outcome == kMagpieOutcomeCompleted && header->dataLength > 0 && done.buffer) {
        IOAddressSegment range = {};
        done.buffer->GetAddressRange(&range);
        length = header->dataLength;
        if (length > range.length) length = range.length;
        if (length > done.task.fRequestedTransferCount) length = done.task.fRequestedTransferCount;
        memcpy((void *)range.address, data, (size_t)length);
    }
    OSSafeReleaseNULL(done.buffer);   // before the task completes

    SCSIUserParallelResponse resp;
    if (header->outcome == kMagpieOutcomeCompleted) {
        logOutcome(ivars, done.task, "bridge", header->status, header->sense, header->senseLength, length);
        resp = makeResponse(done.task, kSCSIServiceResponse_TASK_COMPLETE, header->status, header->sense, header->senseLength, length);
    } else {
        // The command did not reach the drive, or the drive did not answer
        // in time: ABORTED COMMAND, LOGICAL UNIT COMMUNICATION FAILURE.
        Log("bridge op 0x%02x -> not delivered (outcome %u)", done.task.fCommandDescriptorBlock[0], header->outcome);
        uint8_t sense[18];
        makeSense(sense, 0x0B, 0x08, 0x00);
        resp = makeResponse(done.task, kSCSIServiceResponse_TASK_COMPLETE, kSCSITaskStatus_CHECK_CONDITION, sense, 18, 0);
    }
    completeLater(this, ivars, done.slot, done.completion, resp);
    return kIOReturnSuccess;
}

// MARK: - Task management functions

// An aborted or reset task is taken away from the bridge; its late answer is
// then dropped in BridgeComplete.
static void MagpieFailPending(MagpieController * controller, MagpieController_IVars * ivars, bool all, uint64_t taskTag)
{
    PendingTask lost[kMaxTasks];
    IOLockLock(ivars->lock);
    const uint32_t count = takePending(ivars, all, taskTag, lost);
    IOLockUnlock(ivars->lock);
    for (uint32_t i = 0; i < count; i++) {
        Log("giving up on op 0x%02x (abort or reset)", lost[i].task.fCommandDescriptorBlock[0]);
        OSSafeReleaseNULL(lost[i].buffer);
        uint8_t sense[18];
        makeSense(sense, 0x0B, 0x08, 0x00);   // ABORTED COMMAND, as for an undelivered command
        completeLater(controller, ivars, lost[i].slot, lost[i].completion,
                      makeResponse(lost[i].task, kSCSIServiceResponse_TASK_COMPLETE, kSCSITaskStatus_CHECK_CONDITION, sense, 18, 0));
    }
}

kern_return_t IMPL(MagpieController, UserAbortTaskRequest)
{
    MagpieFailPending(this, ivars, false, theQ);
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserAbortTaskSetRequest)
{
    MagpieFailPending(this, ivars, true, 0);
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserClearACARequest)
{
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserClearTaskSetRequest)
{
    MagpieFailPending(this, ivars, true, 0);
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserLogicalUnitResetRequest)
{
    MagpieFailPending(this, ivars, true, 0);
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserTargetResetRequest)
{
    MagpieFailPending(this, ivars, true, 0);
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

// MARK: - Commands

kern_return_t IMPL(MagpieController, UserProcessParallelTask)
{
    const SCSIUserParallelTask & task = parallelRequest;
    const uint8_t * cdb = task.fCommandDescriptorBlock;
    const bool dataIn = task.fTransferDirection == kSCSIDataTransfer_FromTargetToInitiator && task.fRequestedTransferCount > 0;
    const bool dataOut = task.fTransferDirection == kSCSIDataTransfer_FromInitiatorToTarget && task.fRequestedTransferCount > 0;

    // Get the data-in buffer, if any. It comes back at +1 and is released
    // before the task completes.
    IOBufferMemoryDescriptor * buffer = nullptr;
    if (dataIn) {
        if (!ivars->loggedDataAddress) {
            ivars->loggedDataAddress = true;
            Log("first data-in task: fBufferIOVMAddr 0x%llx (0 = software I/O is active)", task.fBufferIOVMAddr);
        }
        kern_return_t ret = UserCopyDataBuffer(task.fTargetID, task.fControllerTaskIdentifier, &buffer);
        if (ret != kIOReturnSuccess || !buffer) {
            Log("UserCopyDataBuffer failed: 0x%x", ret);
            buffer = nullptr;
        }
    }

    // With a bridge attached, hand the command to it and complete later.
    // Commands that send data to the drive are never forwarded.
    if (task.fTargetID == kTargetID && !dataOut) {
        MagpieUserClient * bridge = nullptr;
        uint32_t tag = 0;
        IOLockLock(ivars->lock);
        if (ivars->bridge) {
            for (uint32_t i = 0; i < kMaxTasks; i++) {
                PendingTask & p = ivars->pending[i];
                if (p.tag == 0) {
                    if (++ivars->nextBridgeTag == 0) ivars->nextBridgeTag = 1;
                    tag = p.tag = ivars->nextBridgeTag;
                    p.slot = i;
                    p.task = task;
                    completion->retain();
                    p.completion = completion;
                    p.buffer = buffer;
                    bridge = ivars->bridge;
                    bridge->retain();
                    break;
                }
            }
        }
        IOLockUnlock(ivars->lock);
        if (bridge) {
            uint64_t scalars[kMagpieCommandScalarCount] = {};
            scalars[kMagpieCommandTag] = tag;
            memcpy(&scalars[kMagpieCommandCDBLow], cdb, 8);        // little-endian hosts: byte 0 lowest
            memcpy(&scalars[kMagpieCommandCDBHigh], cdb + 8, 8);
            scalars[kMagpieCommandCDBLength] = task.fCommandSize;
            scalars[kMagpieCommandDataLength] = dataIn && buffer ? task.fRequestedTransferCount : 0;
            scalars[kMagpieCommandTimeoutMs] = task.fTimeoutInMilliSec;
            bridge->SendCommand(scalars, kMagpieCommandScalarCount);
            bridge->release();
            *response = kSCSIServiceResponse_Request_In_Process;
            return kIOReturnSuccess;
        }
    }

    // No bridge: the local drive with an empty tray answers.
    magpie::ScsiResult result;
    if (task.fTargetID == kTargetID && !dataOut) {
        uint8_t * data = nullptr;
        size_t capacity = 0;
        if (buffer) {
            IOAddressSegment range = {};
            buffer->GetAddressRange(&range);
            data = (uint8_t *)range.address;
            capacity = (size_t)(range.length < task.fRequestedTransferCount ? range.length : task.fRequestedTransferCount);
        }
        result = ivars->drive.execute(cdb, data, capacity);
    } else {
        // Another target, or a data-out command: ILLEGAL REQUEST.
        result.status = kSCSITaskStatus_CHECK_CONDITION;
        makeSense(result.sense, 0x05, task.fTargetID == kTargetID ? 0x20 : 0x25, 0x00);
        result.senseLength = 18;
    }
    OSSafeReleaseNULL(buffer);
    logOutcome(ivars, task, "local", result.status, result.sense, result.senseLength, result.length);

    *response = kSCSIServiceResponse_Request_In_Process;
    completion->retain();
    const uint32_t queue = kMaxTasks + (ivars->nextLocalQueue++ % kMaxTasks);
    completeLater(this, ivars, queue, completion,
                  makeResponse(task, kSCSIServiceResponse_TASK_COMPLETE, result.status, result.sense, result.senseLength, result.length));
    return kIOReturnSuccess;
}
