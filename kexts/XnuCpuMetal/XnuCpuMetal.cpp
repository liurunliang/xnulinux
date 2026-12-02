// SPDX-License-Identifier: APSL-2.0
// XnuCpuMetal: the hosted macOS's Metal device, as a kext of the kernel collection (written for xnulinux, clean room).
// Metal.framework finds GPUs by watching IOServiceMatching("IOAccelerator") and loads the plugin bundle named by the service's
// MetalPluginName from /Library/GPUBundles, taking MetalPluginClassName (an IOGPUMetalDevice subclass) as the device class.
// XnuCpuMetalDevice runs its work in the calling process (Metal -> metal2vulkan -> Mesa), so the service is only a registry
// entry. It sits on the device tree's sgx node: System Information describes the GPU from that node's first child.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <mach/kmod.h>

// IOGraphicsFamily's abstract accelerator class; scripts/kclink fills the subclass's vtable from it (the JSON's "vtable").
class IOAccelerator : public IOService {
	OSDeclareAbstractStructors(IOAccelerator)
};

class XnuCpuMetalAccelerator : public IOAccelerator {
	OSDeclareDefaultStructors(XnuCpuMetalAccelerator)
public:
	bool start(IOService *provider) override;
#ifdef __x86_64__
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
#endif
};

OSDefineMetaClassAndStructors(XnuCpuMetalAccelerator, IOAccelerator)

#ifdef __x86_64__
static constexpr UInt32 kIOAccelDisplayPipeUserClientType = 4;

IOReturn XnuCpuMetalAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	if (type == kIOAccelDisplayPipeUserClientType) {
		OSObject *obj = OSMetaClass::allocClassWithName("IOAccelDisplayPipeUserClient2");
		IOUserClient *uc = OSDynamicCast(IOUserClient, obj);
		if (!uc) {
			if (obj) obj->release();
			return kIOReturnNoMemory;
		}
		if (!uc->initWithTask(owningTask, securityID, type) || !uc->attach(this)) {
			uc->release();
			return kIOReturnUnsupported;
		}
		if (!uc->start(this)) {
			uc->detach(this);
			uc->release();
			return kIOReturnUnsupported;
		}
		*handler = uc;
		return kIOReturnSuccess;
	}
	return IOService::newUserClient(owningTask, securityID, type, handler);
}
#endif

bool XnuCpuMetalAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	setProperty("MetalPluginName", "XnuCpuMetal");
	setProperty("MetalPluginClassName", "XnuCpuMetalDevice");
#ifdef __x86_64__
	setProperty("IOAccelRevision", static_cast<uint64_t>(2), 32);
	if (OSDictionary *caps = OSDictionary::withCapacity(2)) {
		if (OSNumber *one = OSNumber::withNumber(1ULL, 32)) {
			caps->setObject("DisplayPipeSupported", one);
			caps->setObject("TransactionsSupported", one);
			one->release();
		}
		setProperty("IOAccelDisplayPipeCapabilities", caps);
		caps->release();
	}
#endif
	// No "Removable" / "SafeEjectRequested": Metal (-[MTLIOAccelService initWithAcceleratorPort:deviceClass:]) skips
	// a service on which either is present at all, whatever the value.
	{
		// the host GPU's name (the node's "model") and its PCI vendor
		char name[64] = "XnuCpuMetal (lavapipe)";
		if (OSData *m = OSDynamicCast(OSData, provider->getProperty("model"))) {
			size_t len = m->getLength();
			if (len > 1) {
				if (len >= sizeof(name)) len = sizeof(name) - 1;
				memcpy(name, m->getBytesNoCopy(), len);
				name[len] = 0;
			}
		} else if (OSString *ms = OSDynamicCast(OSString, provider->getProperty("model"))) {
			if (ms->getLength() > 0)
				strlcpy(name, ms->getCStringNoCopy(), sizeof(name));
		}
		setProperty("model", name);
		uint32_t vendor = 0;
		if (OSData *vd = OSDynamicCast(OSData, provider->getProperty("vendor-id"))) {
			if (vd->getLength() >= sizeof(vendor))
				memcpy(&vendor, vd->getBytesNoCopy(), sizeof(vendor));
		}
		if (!vendor) {
			auto hasSub = [](const char *hay, const char *ndl) -> bool {
				size_t nl = strlen(ndl);
				for (const char *p = hay; *p; p++)
					if (!strncmp(p, ndl, nl)) return true;
				return false;
			};
			if (!strncmp(name, "NVIDIA", 6) || hasSub(name, "GeForce") || hasSub(name, "Quadro") ||
			    hasSub(name, "RTX") || hasSub(name, "GTX"))
				vendor = 0x10de;
			else if (!strncmp(name, "AMD", 3) || hasSub(name, "Radeon"))
				vendor = 0x1002;
			else if (!strncmp(name, "Intel", 5) || hasSub(name, "UHD") || hasSub(name, "Iris") || hasSub(name, "Arc"))
				vendor = 0x8086;
			else if (!strncmp(name, "Apple", 5))
				vendor = 0x106b;
		}
		// ANGLE's Metal backend rejects NVIDIA vendor-id (0x10de) on macOS; keep model name, omit 0x10de vendor-id.
		if (vendor && vendor != 0x10de) setProperty("vendor-id", &vendor, sizeof(vendor));
		setProperty("IOUserClientClass", "AGXDeviceUserClient");
		registerService();
		IOLog("xnucpumetal: Metal accelerator published on %s (%s, vendor=0x%04x)\n",
		      provider->getName(), name, static_cast<unsigned>(vendor));
	}
	return true;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
