/*
 * AppleM2ScalerCSCDriver stand-in (OnePlus 2 / MSM8994).
 *
 * From main (iOS 12, 2026-11-17): IOSurfaceAcceleratorCreate() matches this class name and IOServiceOpen()s it;
 * there every transform was refused.
 *
 * iOS 15 (I9 step D3, 2026-12-04): CoreAnimation copies each rendered frame into the display page with
 * IOSurfaceAcceleratorTransformSurface (CA::WindowServer::IOSurface::copy_iosurface). With no service the copy
 * failed, IOMFBDisplay::finish_update cancelled the swap, and backboardd rendered ~3000 frames a minute for nothing.
 * IOSurfaceAccelerator.framework (iOS 15.6) sends a transform as IOConnectCallStructMethod(selector 1, 360-byte
 * struct): +0 source IOSurface id, +4 destination id, +8..+0x1f optional completion (callback, refcons).
 * This driver copies source to destination on the CPU (32-bit pixels, nearest neighbour when the sizes differ) and
 * returns at once; the completion callback is not sent yet. Other selectors: success, zeroed output, logged.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_MSM8994)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/system.h>
#include <sys/proc.h>
#include "OP2Surface.h"

class AppleM2ScalerCSCDriver : public IOService
{
	OSDeclareDefaultStructors(AppleM2ScalerCSCDriver);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class OP2ScalerUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(OP2ScalerUserClient);
public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleM2ScalerCSCDriver, IOService);
OSDefineMetaClassAndStructors(OP2ScalerUserClient, IOUserClient);

uint64_t op2_scaler_transforms, op2_scaler_fails;   /* printed on OP2Framebuffer's per-minute TL line */

bool
AppleM2ScalerCSCDriver::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	registerService();
	IOLog("OP2 Scaler: AppleM2ScalerCSCDriver registered (CPU copy transforms)\n");
	return true;
}

IOReturn
AppleM2ScalerCSCDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
#pragma unused(securityID, type)
	OP2ScalerUserClient *uc = new OP2ScalerUserClient;
	if (uc == NULL) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, NULL, 0) || !uc->attach(this) || !uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

IOReturn
OP2ScalerUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
OP2ScalerUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
#pragma unused(port, type, refCon)
	return kIOReturnSuccess;
}

static inline uint32_t
op2_sc_get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

/* CPU copy of surface src into dst (32-bit pixels); nearest neighbour when the sizes differ */
static IOReturn
op2_scaler_copy(uint32_t srcID, uint32_t dstID, const char **why)
{
	OP2Surface *src = op2_surface_copy(srcID);
	OP2Surface *dst = op2_surface_copy(dstID);
	IOReturn ret = kIOReturnSuccess;
	*why = "ok";
	if (src == NULL || dst == NULL) {
		*why = "no such surface";
		ret = kIOReturnNotFound;
		goto out;
	}
	{
		uint32_t sbpe = src->bytesPerElement ? src->bytesPerElement : 4;
		uint32_t dbpe = dst->bytesPerElement ? dst->bytesPerElement : 4;
		if (sbpe != 4 || dbpe != 4 || src->planeCount > 1 || dst->planeCount > 1) {
			*why = "not a 32-bit single-plane surface";
			ret = kIOReturnUnsupported;
			goto out;
		}
		uintptr_t sa = src->kernelAddress();
		uintptr_t da = dst->kernelAddress();
		if (sa == 0 || da == 0 || src->width == 0 || src->height == 0 || dst->width == 0 || dst->height == 0) {
			*why = "no kernel mapping";
			ret = kIOReturnNoMemory;
			goto out;
		}
		const uint8_t *s0 = (const uint8_t *)(sa + src->offset);
		uint8_t *d0 = (uint8_t *)(da + dst->offset);
		if (src->width == dst->width && src->height == dst->height) {
			size_t row = (size_t)dst->width * 4;
			for (uint32_t y = 0; y < dst->height; y++) {
				memcpy(d0 + (size_t)y * dst->bytesPerRow, s0 + (size_t)y * src->bytesPerRow, row);
			}
		} else {
			for (uint32_t y = 0; y < dst->height; y++) {
				uint32_t sy = (uint32_t)(((uint64_t)y * src->height) / dst->height);
				const uint32_t *sr = (const uint32_t *)(const void *)(s0 + (size_t)sy * src->bytesPerRow);
				uint32_t *dr = (uint32_t *)(void *)(d0 + (size_t)y * dst->bytesPerRow);
				uint64_t step = ((uint64_t)src->width << 16) / dst->width, sx = 0;
				for (uint32_t x = 0; x < dst->width; x++, sx += step) {
					dr[x] = sr[sx >> 16];
				}
			}
		}
	}
out:
	if (src != NULL) {
		src->release();
	}
	if (dst != NULL) {
		dst->release();
	}
	return ret;
}

IOReturn
OP2ScalerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
#pragma unused(dispatch, target, reference)
	static int logged;
	uint32_t in_b = args->structureInputDescriptor != NULL ?
	    (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	IOReturn ret = kIOReturnSuccess;

	if (selector == 1 && args->structureInput != NULL && args->structureInputSize >= 8) {
		const uint8_t *p = (const uint8_t *)args->structureInput;
		uint32_t srcID = op2_sc_get32(p, 0), dstID = op2_sc_get32(p, 4);
		const char *why = "";
		ret = op2_scaler_copy(srcID, dstID, &why);
		op2_scaler_transforms++;
		if (ret != kIOReturnSuccess) {
			op2_scaler_fails++;
		}
		if (op2_scaler_transforms <= 6 || (ret != kIOReturnSuccess && op2_scaler_fails <= 6)) {
			OP2Surface *s = op2_surface_copy(srcID), *d = op2_surface_copy(dstID);
			IOLog("OP2 Scaler: transform #%llu %u (%ux%u fmt 0x%x) -> %u (%ux%u fmt 0x%x) in %u bytes -> 0x%x %s\n",
			    op2_scaler_transforms, srcID, s ? s->width : 0, s ? s->height : 0, s ? s->pixelFormat : 0,
			    dstID, d ? d->width : 0, d ? d->height : 0, d ? d->pixelFormat : 0, in_b, ret, why);
			if (s != NULL) {
				s->release();
			}
			if (d != NULL) {
				d->release();
			}
		}
		return ret;
	}

	/* everything else: success, zeroed outputs */
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	if (args->structureOutput != NULL && args->structureOutputSize > 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (logged < 20) {
		logged++;
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("OP2 Scaler: %s selector %u in %u/%u out %u/%u -> 0x%x\n", name, selector, args->scalarInputCount,
		    in_b, args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}

#endif /* ARM64_BOARD_CONFIG_MSM8994 */
