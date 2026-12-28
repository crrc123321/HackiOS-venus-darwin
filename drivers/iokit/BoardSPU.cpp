/*
 * BoardSPU: minimal AppleSPUHIDDevice provider for virtual motion/orientation/compass
 * HID services.
 *
 * The iOS userland IOHIDEventSystem creates virtual HID services (in backboardd's
 * libdarwin.dylib), which carry a HID event-system registry ID. CoreMotion's
 * CLSPUHIDDriverInterface and IOHIDServiceClientFastPathInit resolve that ID via
 * IORegistryEntryIDMatching and then open AppleSPULib.plugin / IOHIDLib.plugin user
 * clients on the matching IOService. This provider supplies the in-tree SPU service
 * family, virtual-service registry bindings, and the shared-memory / FastPath user
 * client channel without requiring a hardware Apple SPU.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <sys/errno.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

static class AppleSPUHIDDevice *gDarwinSPU;
static IOLock *gDarwinSPULock;
static IOService *gDarwinSPUProxies[24];
static IOService *gDarwinSPUProxyParents[24];
static uint32_t gDarwinSPUProxyCount;
static uint32_t gDarwinSPUOpenCount;

static const UInt32 kDarwinSPUFastPathType = 2;
static const UInt32 kDarwinSPUFastPathLegacyType = 'HIDF';

static inline bool
isFastPathClientType(UInt32 type)
{
	return type == kDarwinSPUFastPathType || type == kDarwinSPUFastPathLegacyType;
}

class DarwinSPUHIDNode;

static void
setNumberProperty(IOService *service, const char *key, uint64_t value)
{
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (number != nullptr) {
		service->setProperty(key, number);
		number->release();
	}
}

static void
setDataU32Property(IOService *service, const char *key, uint32_t value)
{
	OSData *data = OSData::withBytes(&value, sizeof(value));
	if (data != nullptr) {
		service->setProperty(key, data);
		data->release();
	}
}

class AppleSPUHIDDeviceUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleSPUHIDDeviceUserClient);

	IOBufferMemoryDescriptor *fQueue;
	UInt32 fClientType;

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOService *getService(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn fastPathCall(uint32_t selector, IOExternalMethodArguments *arguments);
};

OSDefineMetaClassAndStructors(AppleSPUHIDDeviceUserClient, IOUserClient);

/* IOHIDFamily owns these classes on a stock kernel. CoreMotion and the FastPath
 * probe check "IOHIDDevice" and "IOHIDEventService" class identities before opening
 * the plug-ins. */
class IOHIDEventService : public IOService
{
	OSDeclareDefaultStructors(IOHIDEventService);
};

OSDefineMetaClassAndStructors(IOHIDEventService, IOService);

class IOHIDDevice : public IOHIDEventService
{
	OSDeclareDefaultStructors(IOHIDDevice);
};

OSDefineMetaClassAndStructors(IOHIDDevice, IOHIDEventService);

bool
AppleSPUHIDDeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
	if (type != 'ashd' && !isFastPathClientType(type)) {
		return false;
	}
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fClientType = type;
	if (isFastPathClientType(type)) {
		setNumberProperty(this, "UsagePercent", 100);
		setNumberProperty(this, "QueueSize", 0x4000);
	}
	fQueue = IOBufferMemoryDescriptor::withOptions(
	    kIOMemoryKernelUserShared | kIODirectionInOut, 0x4000);
	if (fQueue != nullptr) {
		memset(fQueue->getBytesNoCopy(), 0, 0x4000);
		if (type == 'ashd') {
			uint8_t *bytes = (uint8_t *)fQueue->getBytesNoCopy();
			/* SPUDataQueue header expected by AppleSPULib attach. */
			*(uint32_t *)(bytes + 0x00) = 0x4000 - 0xC0;
			*(uint32_t *)(bytes + 0x04) = 0x00070006;
		}
	}
	return fQueue != nullptr;
}

void
AppleSPUHIDDeviceUserClient::free(void)
{
	if (fQueue != nullptr) {
		fQueue->release();
		fQueue = nullptr;
	}
	IOUserClient::free();
}

IOReturn
AppleSPUHIDDeviceUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOService *
AppleSPUHIDDeviceUserClient::getService(void)
{
	if (isFastPathClientType(fClientType)) {
		return this;
	}
	return IOUserClient::getService();
}

IOReturn
AppleSPUHIDDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (type != 0 || fQueue == nullptr || memory == nullptr) {
		return kIOReturnUnsupported;
	}
	fQueue->retain();
	*memory = fQueue;
	if (options != nullptr) {
		*options = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
AppleSPUHIDDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (arguments == nullptr) {
		return kIOReturnUnsupported;
	}
	if (isFastPathClientType(fClientType)) {
		return fastPathCall(selector, arguments);
	}
	if (selector > 6) {
		return kIOReturnUnsupported;
	}
	arguments->scalarOutputCount = 0;
	if ((selector == 0 || selector == 6) && arguments->structureOutput != nullptr) {
		uint32_t output_size = arguments->structureOutputSize;
		memset(arguments->structureOutput, 0, output_size);
		arguments->structureOutputSize = output_size;
	} else {
		arguments->structureOutputSize = 0;
	}
	arguments->structureOutputDescriptorSize = 0;
	return kIOReturnSuccess;
}

class DarwinSPUHIDNode : public IOHIDDevice
{
	OSDeclareDefaultStructors(DarwinSPUHIDNode);

	IOLock *fEventLock;
	uint8_t fEvent[256];
	uint32_t fEventLength;

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	void storeEvent(const void *data, uint32_t length);
	uint32_t takeEvent(void *destination, uint32_t capacity);
};

OSDefineMetaClassAndStructors(DarwinSPUHIDNode, IOHIDDevice);

IOReturn
AppleSPUHIDDeviceUserClient::fastPathCall(uint32_t selector, IOExternalMethodArguments *arguments)
{
	uint32_t scalar_output_capacity = arguments->scalarOutputCount;
	IOByteCount structure_output_size = arguments->structureOutputSize;
	arguments->scalarOutputCount = 0;
	arguments->structureOutputSize = 0;
	switch (selector) {
	case 0:
		/* Open: FastPath passes the map policy as an input struct. */
		if (arguments->structureOutput != nullptr) {
			memset(arguments->structureOutput, 0, structure_output_size);
			arguments->structureOutputSize = structure_output_size;
		}
		return kIOReturnSuccess;
	case 1:
		/* Scalar request used by the FastPath client to query its state. */
		if (arguments->scalarOutput != nullptr && scalar_output_capacity > 0) {
			arguments->scalarOutput[0] = 0;
			arguments->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;
	case 2: {
		/* CopyEvent: write event length + serialized IOHIDEvent into shared memory type 0. */
		DarwinSPUHIDNode *node = OSDynamicCast(DarwinSPUHIDNode, getProvider());
		uint8_t *bytes = fQueue != nullptr ? (uint8_t *)fQueue->getBytesNoCopy() : nullptr;
		if (node == nullptr || bytes == nullptr) {
			return kIOReturnNotReady;
		}
		uint32_t copied = node->takeEvent(bytes + 4, 0x4000 - 4);
		*(uint32_t *)bytes = copied;
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

class AppleSPUHIDDevice : public DarwinSPUHIDNode
{
	OSDeclareDefaultStructors(AppleSPUHIDDevice);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSPUHIDDevice, DarwinSPUHIDNode);

class AppleSPUHIDDriver : public DarwinSPUHIDNode
{
	OSDeclareDefaultStructors(AppleSPUHIDDriver);
};

OSDefineMetaClassAndStructors(AppleSPUHIDDriver, DarwinSPUHIDNode);

class AppleSPUHIDService : public DarwinSPUHIDNode
{
	OSDeclareDefaultStructors(AppleSPUHIDService);
};

OSDefineMetaClassAndStructors(AppleSPUHIDService, DarwinSPUHIDNode);

class AppleSPUTimesync : public IOService
{
	OSDeclareDefaultStructors(AppleSPUTimesync);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSPUTimesync, IOService);

class AppleSPU : public IOService
{
	OSDeclareDefaultStructors(AppleSPU);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSPU, IOService);

bool
AppleSPUTimesync::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	/*
	 * SpringBoardFoundation's -[SBWakeLogger _lock_wakeDidBegin:] reads "ap", "ap-cont", "spu",
	 * and "calendar" from this dictionary on every screen wake and passes each straight to
	 * CFNumberGetValue() without a NULL check — all four 64-bit entries must be present.
	 */
	OSDictionary *timesync = OSDictionary::withCapacity(4);
	OSNumber *spu = OSNumber::withNumber((uint64_t)0, 64);
	OSNumber *ap = OSNumber::withNumber((uint64_t)0, 64);
	OSNumber *ap_cont = OSNumber::withNumber((uint64_t)0, 64);
	OSNumber *calendar = OSNumber::withNumber((uint64_t)0, 64);
	if (timesync != nullptr) {
		if (spu != nullptr) {
			timesync->setObject("spu", spu);
		}
		if (ap != nullptr) {
			timesync->setObject("ap", ap);
		}
		if (ap_cont != nullptr) {
			timesync->setObject("ap-cont", ap_cont);
		}
		if (calendar != nullptr) {
			timesync->setObject("calendar", calendar);
		}
		setProperty("timesync", timesync);
		timesync->release();
	}
	if (spu != nullptr) spu->release();
	if (ap != nullptr) ap->release();
	if (ap_cont != nullptr) ap_cont->release();
	if (calendar != nullptr) calendar->release();
	registerService(kIOServiceSynchronous);
	return true;
}

bool
AppleSPU::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setNumberProperty(this, "slaveAlignment", 0x40);
	registerService(kIOServiceSynchronous);
	return true;
}

static void
setSPUProviderProperties(IOService *service, uint32_t usage_page, uint32_t usage)
{
	service->setProperty("Built-In", kOSBooleanTrue);
	service->setProperty("Transport", "SPU");
	service->setProperty("HIDServiceSupport", kOSBooleanTrue);
	setNumberProperty(service, "UsagePercent", 100);
	setNumberProperty(service, "QueueSize", 0x4000);
	setNumberProperty(service, "PrimaryUsagePage", usage_page ? usage_page : 0x20);
	setNumberProperty(service, "PrimaryUsage", usage ? usage : 0x8a);
	if (usage_page == 0xff00 && usage == 0x04) {
		/* Front-facing clear ALS metadata read by CoreBrightness CBALSNode / AABC::open. */
		setNumberProperty(service, "ALSSensorType", 0);
		setNumberProperty(service, "Placement", 1);
		setNumberProperty(service, "Orientation", 1);
		setNumberProperty(service, "SensorLocation", 0);
		setDataU32Property(service, "use-prox-for-occlusion", 0);
		setDataU32Property(service, "supports-float-lux", 0);
	}
	service->setProperty("IOUserClientClass", "AppleSPUHIDDeviceUserClient");

	OSDictionary *plugins = OSDictionary::withCapacity(4);
	OSString *spupath = OSString::withCString("/darwin/lib/AppleSPULib.plugin");
	OSString *hidpath = OSString::withCString("/darwin/lib/IOHIDLib.plugin");
	if (plugins != nullptr && spupath != nullptr && hidpath != nullptr) {
		plugins->setObject("3BC5CC87-845E-48AB-A9C2-9436001BA68A", spupath);
		plugins->setObject("7ACF5332-1A35-4893-87CB-BA64E1887FAE", spupath);
		plugins->setObject("755EBE42-1F22-467D-8006-6C024B5F6256", spupath);
		plugins->setObject("0B842ADD-C395-4352-95F6-6585EB515623", hidpath);
		service->setProperty("IOCFPlugInTypes", plugins);
	}
	if (spupath != nullptr) spupath->release();
	if (hidpath != nullptr) hidpath->release();
	if (plugins != nullptr) plugins->release();
}

bool
DarwinSPUHIDNode::start(IOService *provider)
{
	if (fEventLock == nullptr) {
		fEventLock = IOLockAlloc();
	}
	if (fEventLock == nullptr) {
		return false;
	}
	setSPUProviderProperties(this, 0x20, 0x8a);
	return IOService::start(provider);
}

void
DarwinSPUHIDNode::free(void)
{
	if (fEventLock != nullptr) {
		IOLockFree(fEventLock);
		fEventLock = nullptr;
	}
	IOService::free();
}

void
DarwinSPUHIDNode::storeEvent(const void *data, uint32_t length)
{
	if (fEventLock == nullptr || data == nullptr || length == 0) {
		return;
	}
	if (length > sizeof(fEvent)) {
		length = sizeof(fEvent);
	}
	IOLockLock(fEventLock);
	memcpy(fEvent, data, length);
	fEventLength = length;
	IOLockUnlock(fEventLock);
}

uint32_t
DarwinSPUHIDNode::takeEvent(void *destination, uint32_t capacity)
{
	uint32_t length = 0;
	if (fEventLock == nullptr || destination == nullptr) {
		return 0;
	}
	IOLockLock(fEventLock);
	length = fEventLength;
	if (length > capacity) {
		length = capacity;
	}
	if (length > 0) {
		memcpy(destination, fEvent, length);
	}
	IOLockUnlock(fEventLock);
	return length;
}

bool
AppleSPUHIDDevice::start(IOService *provider)
{
	setName("AppleSPUHIDDevice");
	if (!DarwinSPUHIDNode::start(provider)) {
		return false;
	}
	registerService(kIOServiceSynchronous);
	setSPUProviderProperties(this, 0x20, 0x8a);
	return true;
}

IOReturn
DarwinSPUHIDNode::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (handler == nullptr || (type != 'ashd' && !isFastPathClientType(type))) {
		return kIOReturnUnsupported;
	}
	uint32_t count = OSIncrementAtomic((SInt32 *)&gDarwinSPUOpenCount) + 1;
	if (gDarwinSPU != nullptr) {
		setNumberProperty(gDarwinSPU, "DarwinSPUOpenCount", count);
	}
	AppleSPUHIDDeviceUserClient *client = OSTypeAlloc(AppleSPUHIDDeviceUserClient);
	if (client == nullptr || !client->initWithTask(owningTask, securityID, type, properties) ||
	    !client->attach(this) || !client->start(this)) {
		OSSafeReleaseNULL(client);
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

static bool
createVirtualServiceChain(uint64_t value, uint32_t usage_page, uint32_t usage)
{
	if (value == 0 || gDarwinSPU == nullptr || gDarwinSPULock == nullptr) {
		return false;
	}
	IOLockLock(gDarwinSPULock);
	for (uint32_t i = 0; i < gDarwinSPUProxyCount; i++) {
		if (gDarwinSPUProxies[i] != nullptr &&
		    gDarwinSPUProxies[i]->getRegistryEntryID() == value) {
			if (usage_page != 0 || usage != 0) {
				setSPUProviderProperties(gDarwinSPUProxies[i], usage_page, usage);
			}
			IOLockUnlock(gDarwinSPULock);
			return true;
		}
	}
	if (gDarwinSPUProxyCount >= sizeof(gDarwinSPUProxies) / sizeof(gDarwinSPUProxies[0])) {
		IOLockUnlock(gDarwinSPULock);
		return false;
	}

	AppleSPUHIDService *service = OSTypeAlloc(AppleSPUHIDService);
	AppleSPUHIDDriver *driver = OSTypeAlloc(AppleSPUHIDDriver);
	if (driver == nullptr || service == nullptr) {
		IOLockUnlock(gDarwinSPULock);
		OSSafeReleaseNULL(driver);
		OSSafeReleaseNULL(service);
		return false;
	}
	if (!driver->init() || !service->init()) {
		IOLockUnlock(gDarwinSPULock);
		OSSafeReleaseNULL(service);
		OSSafeReleaseNULL(driver);
		return false;
	}
	service->setName("AppleSPUHIDService");
	service->setProperty("Built-In", kOSBooleanTrue);
	service->setProperty("Transport", "SPU");
	driver->setName("AppleSPUHIDDriver");
	bool attached = service->attach(gDarwinSPU) &&
	    service->start(gDarwinSPU) &&
	    driver->attach(service) && driver->start(service);
	if (!attached) {
		IOLockUnlock(gDarwinSPULock);
		if (driver->getProvider() != nullptr) {
			driver->detach(service);
		}
		if (service->getProvider() != nullptr) {
			service->detach(gDarwinSPU);
		}
		OSSafeReleaseNULL(service);
		OSSafeReleaseNULL(driver);
		return false;
	}
	setSPUProviderProperties(driver, usage_page, usage);
	driver->setRegistryEntryID(value);
	driver->registerService(kIOServiceSynchronous);
	gDarwinSPUProxies[gDarwinSPUProxyCount] = driver;
	gDarwinSPUProxyParents[gDarwinSPUProxyCount] = service;
	gDarwinSPUProxyCount++;
	IOLockUnlock(gDarwinSPULock);
	return true;
}

extern "C" bool
DarwinSPUStart(void)
{
	if (gDarwinSPU != nullptr) {
		return true;
	}
	if (gDarwinSPULock == nullptr) {
		gDarwinSPULock = IOLockAlloc();
		if (gDarwinSPULock == nullptr) {
			return false;
		}
	}
	IOPlatformExpert *platform = IOService::getPlatform();
	if (platform == nullptr) {
		return false;
	}
	AppleSPUHIDDevice *service = OSTypeAlloc(AppleSPUHIDDevice);
	if (service == nullptr || !service->init() || !service->attach(platform) ||
	    !service->start(platform)) {
		OSSafeReleaseNULL(service);
		return false;
	}
	gDarwinSPU = service;

	AppleSPUTimesync *timesync = OSTypeAlloc(AppleSPUTimesync);
	if (timesync != nullptr && (!timesync->init() || !timesync->attach(platform) ||
	    !timesync->start(platform))) {
		OSSafeReleaseNULL(timesync);
	} else if (timesync != nullptr) {
		timesync->release();
	}

	AppleSPU *spu = OSTypeAlloc(AppleSPU);
	if (spu != nullptr && (!spu->init() || !spu->attach(platform) || !spu->start(platform))) {
		OSSafeReleaseNULL(spu);
	} else if (spu != nullptr) {
		spu->release();
	}
	return true;
}

extern "C" int
darwin_spu_set_virtual_id(uint64_t registry_id, uint32_t usage_page, uint32_t usage)
{
	if (gDarwinSPU == nullptr) {
		return ENXIO;
	}
	return createVirtualServiceChain(registry_id, usage_page, usage) ? 0 : ENOMEM;
}

extern "C" int
darwin_spu_post_event(uint64_t registry_id, const void *data, uint32_t length)
{
	if (registry_id == 0 || data == nullptr || length == 0) {
		return EINVAL;
	}
	if (gDarwinSPULock == nullptr) {
		return ENXIO;
	}
	IOLockLock(gDarwinSPULock);
	DarwinSPUHIDNode *target = nullptr;
	for (uint32_t i = 0; i < gDarwinSPUProxyCount; i++) {
		IOService *node = gDarwinSPUProxies[i];
		if (node != nullptr && node->getRegistryEntryID() == registry_id) {
			target = OSDynamicCast(DarwinSPUHIDNode, node);
			if (target != nullptr) {
				target->retain();
			}
			break;
		}
	}
	IOLockUnlock(gDarwinSPULock);
	if (target == nullptr) {
		return ENOENT;
	}
	target->storeEvent(data, length);
	target->release();
	return 0;
}
