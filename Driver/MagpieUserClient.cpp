#include <os/log.h>

#include <DriverKit/DriverKit.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <DriverKit/IOMemoryMap.h>
#include <DriverKit/OSData.h>

#include "MagpieUserClient.h"
#include "MagpieController.h"
#include "MagpieBridge.h"

#define Log(fmt, ...) os_log(OS_LOG_DEFAULT, "magpie: client: " fmt, ##__VA_ARGS__)

struct MagpieUserClient_IVars {
    MagpieController * controller;
    OSAction *         callback;     // the bridge's async callback, once registered
};

bool MagpieUserClient::init()
{
    if (!super::init()) {
        return false;
    }
    ivars = IONewZero(MagpieUserClient_IVars, 1);
    return ivars != nullptr;
}

void MagpieUserClient::free()
{
    if (ivars) {
        OSSafeReleaseNULL(ivars->callback);
        OSSafeReleaseNULL(ivars->controller);
    }
    IOSafeDeleteNULL(ivars, MagpieUserClient_IVars, 1);
    super::free();
}

kern_return_t IMPL(MagpieUserClient, Start)
{
    kern_return_t ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) {
        return ret;
    }
    ivars->controller = OSDynamicCast(MagpieController, provider);
    if (!ivars->controller) {
        Log("provider is not a MagpieController");
        return kIOReturnBadArgument;
    }
    ivars->controller->retain();
    Log("opened");
    return kIOReturnSuccess;
}

kern_return_t IMPL(MagpieUserClient, Stop)
{
    // The bridge closed the connection or its process ended.
    Log("closed");
    if (ivars->controller) {
        ivars->controller->BridgeDetach(this);
    }
    return Stop(provider, SUPERDISPATCH);
}

void MagpieUserClient::SendCommand(const uint64_t * scalars, uint32_t count)
{
    if (ivars->callback) {
        AsyncCompletion(ivars->callback, kIOReturnSuccess, scalars, count);
    }
}

kern_return_t MagpieUserClient::ExternalMethod(uint64_t selector,
                                               IOUserClientMethodArguments * arguments,
                                               const IOUserClientMethodDispatch * dispatch,
                                               OSObject * target,
                                               void * reference)
{
    switch (selector) {
    case kMagpieBridgeRegister: {
        if (!arguments->completion) {
            return kIOReturnBadArgument;
        }
        if (ivars->callback) {
            return kIOReturnExclusiveAccess;
        }
        arguments->completion->retain();
        ivars->callback = arguments->completion;
        kern_return_t ret = ivars->controller->BridgeAttach(this);
        if (ret != kIOReturnSuccess) {
            OSSafeReleaseNULL(ivars->callback);
        }
        return ret;
    }

    case kMagpieBridgeComplete: {
        // Up to 4096 bytes arrive inline, anything larger as a memory descriptor.
        const uint8_t * bytes = nullptr;
        uint64_t length = 0;
        IOMemoryMap * map = nullptr;
        if (arguments->structureInput) {
            bytes = (const uint8_t *)arguments->structureInput->getBytesNoCopy();
            length = arguments->structureInput->getLength();
        } else if (arguments->structureInputDescriptor) {
            kern_return_t ret = arguments->structureInputDescriptor->CreateMapping(kIOMemoryMapReadOnly, 0, 0, 0, 0, &map);
            if (ret != kIOReturnSuccess || !map) {
                Log("mapping a completion failed: 0x%x", ret);
                return ret != kIOReturnSuccess ? ret : kIOReturnNoMemory;
            }
            bytes = (const uint8_t *)map->GetAddress();
            length = map->GetLength();
        }
        kern_return_t ret = kIOReturnBadArgument;
        if (bytes && length >= sizeof(MagpieBridgeCompletion)) {
            MagpieBridgeCompletion header;
            memcpy(&header, bytes, sizeof(header));
            if (header.senseLength <= sizeof(header.sense) && header.dataLength <= length - sizeof(header)) {
                ret = ivars->controller->BridgeComplete(&header, bytes + sizeof(header));
            }
        }
        OSSafeReleaseNULL(map);
        return ret;
    }
    }
    return kIOReturnUnsupported;
}
