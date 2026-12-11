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
// The single target (ID 0, LUN 0) is an EmulatedDrive holding a fake audio CD.
// A later version forwards each CDB to a Linux machine instead.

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
#include "EmulatedDrive.h"

#define Log(fmt, ...) os_log(OS_LOG_DEFAULT, "magpie: " fmt, ##__VA_ARGS__)

static const uint64_t kInitiatorID = 7;
static const uint64_t kTargetID    = 0;

struct MagpieController_IVars {
    IODispatchQueue * auxiliaryQueue;
    IODispatchQueue * interruptQueue;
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
    ivars->drive.reset();
    return true;
}

void MagpieController::free()
{
    if (ivars) {
        OSSafeReleaseNULL(ivars->auxiliaryQueue);
        OSSafeReleaseNULL(ivars->interruptQueue);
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
    *count = 16;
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

// MARK: - Task management functions

kern_return_t IMPL(MagpieController, UserAbortTaskRequest)
{
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserAbortTaskSetRequest)
{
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
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserLogicalUnitResetRequest)
{
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieController, UserTargetResetRequest)
{
    *response = kSCSIServiceResponse_FUNCTION_COMPLETE;
    return kIOReturnSuccess;
}

// MARK: - Commands

kern_return_t IMPL(MagpieController, UserProcessParallelTask)
{
    const SCSIUserParallelTask & task = parallelRequest;
    const uint8_t * cdb = task.fCommandDescriptorBlock;

    // Get the data-in buffer, if any, so the drive can fill it directly. It
    // comes back at +1 and is released below, before the task completes.
    IOBufferMemoryDescriptor * buffer = nullptr;
    uint8_t * data = nullptr;
    size_t capacity = 0;
    if (task.fTransferDirection == kSCSIDataTransfer_FromTargetToInitiator && task.fRequestedTransferCount > 0) {
        if (!ivars->loggedDataAddress) {
            ivars->loggedDataAddress = true;
            Log("first data-in task: fBufferIOVMAddr 0x%llx (0 = software I/O is active)", task.fBufferIOVMAddr);
        }
        kern_return_t ret = UserCopyDataBuffer(task.fTargetID, task.fControllerTaskIdentifier, &buffer);
        if (ret == kIOReturnSuccess && buffer) {
            IOAddressSegment range = {};
            buffer->GetAddressRange(&range);
            data = (uint8_t *)range.address;
            capacity = (size_t)(range.length < task.fRequestedTransferCount ? range.length : task.fRequestedTransferCount);
        } else {
            Log("UserCopyDataBuffer failed: 0x%x", ret);
        }
    }

    magpie::ScsiResult result;
    if (task.fTargetID == kTargetID) {
        result = ivars->drive.execute(cdb, data, capacity);
    } else {
        result.status = kSCSITaskStatus_CHECK_CONDITION;
        result.sense[0] = 0x70; result.sense[2] = 0x05; result.sense[7] = 10; result.sense[12] = 0x25;
        result.senseLength = 18;
    }
    OSSafeReleaseNULL(buffer);

    // Polling (TEST UNIT READY, GET EVENT STATUS) and bulk reads would flood
    // the log: log those only when the outcome changes. A READ CD is also
    // logged when it is the largest so far, which shows how large a transfer
    // the storage stack lets through.
    const uint8_t op = cdb[0];
    const bool noisy = op == 0x00 || op == 0x4A || op == 0xBE;
    const uint32_t outcome = ((uint32_t)op << 16) | ((uint32_t)result.status << 8) | (result.senseLength ? result.sense[12] : 0);
    const bool largest = op == 0xBE && task.fRequestedTransferCount > ivars->largestReadCD;
    if (largest) ivars->largestReadCD = task.fRequestedTransferCount;
    if (!noisy || largest || outcome != ivars->lastLoggedOutcome[op == 0x00 ? 0 : op == 0x4A ? 1 : 2]) {
        if (result.senseLength) {
            Log("op 0x%02x [%02x %02x %02x %02x %02x %02x %02x %02x %02x] len %llu -> CHECK CONDITION %x/%02x/%02x",
                op, cdb[1], cdb[2], cdb[3], cdb[4], cdb[5], cdb[6], cdb[7], cdb[8], cdb[9],
                task.fRequestedTransferCount, result.sense[2], result.sense[12], result.sense[13]);
        } else {
            Log("op 0x%02x [%02x %02x %02x %02x %02x %02x %02x %02x %02x] len %llu -> GOOD, %u bytes",
                op, cdb[1], cdb[2], cdb[3], cdb[4], cdb[5], cdb[6], cdb[7], cdb[8], cdb[9],
                task.fRequestedTransferCount, result.length);
        }
        if (noisy) ivars->lastLoggedOutcome[op == 0x00 ? 0 : op == 0x4A ? 1 : 2] = outcome;
    }

    SCSIUserParallelResponse resp;
    memset(&resp, 0, sizeof(resp));
    resp.version = kScsiUserParallelTaskResponseCurrentVersion1;
    resp.fTargetID = task.fTargetID;
    resp.fControllerTaskIdentifier = task.fControllerTaskIdentifier;
    resp.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
    resp.fCompletionStatus = (SCSITaskStatus)result.status;
    resp.fBytesTransferred = result.length;
    if (result.senseLength) {
        memcpy(resp.fSenseBuffer, result.sense, result.senseLength);
        resp.fSenseLength = result.senseLength;
    }

    *response = kSCSIServiceResponse_Request_In_Process;
    ParallelTaskCompletion(completion, resp);
    return kIOReturnSuccess;
}
