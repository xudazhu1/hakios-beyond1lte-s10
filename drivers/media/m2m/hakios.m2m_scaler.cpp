/* SPDX-License-Identifier: MIT-0 */
/*
 * AppleM2ScalerCSCDriver on the Galaxy S9: the memory-to-memory scaler and colour-space converter that iOS 27's
 * IOSurfaceAccelerator.framework opens, done by the CPU (hakios.m2m_core.h) in the caller's thread. docs/ios27/
 * M2M-SCALER.md has the interface (read from iOS 27.2.1's files: names and numbers only) and why it is the CPU for now.
 *
 * Who asks: VideoToolbox's hardware rotation chain (VTPixelRotationSession, the camera preview's stitcher among its
 * users) and CMCapture's FigM2MController, whose +maxUpscale is this service's IOSurfaceAcceleratorCapabilitiesDict.
 * With no such service the stitcher's up-scale limit is 0 and the viewfinder stays black (CAMERA.md).
 *
 * The service: an IOService of that class name on IOResources (the fork's gIOKernelConfigTables), its registry property
 * IOSurfaceAcceleratorCapabilitiesDict made from m2m_caps (what the core does, nothing more), and a user client for
 * IOServiceOpen type 0:
 *   sel 1   transform: struct in 0x1b0 bytes (the source and destination surface ids, a completion callback, option bits,
 *           a source rectangle in 16.16, a destination rectangle): done synchronously, kIOReturnSuccess when the
 *           destination holds the picture; kIOReturnUnsupported for anything the core does not do (a format, a filter
 *           of the caller's own, border fill, HDR, shared events, a completion callback ...), so the caller falls back
 *   sel 2/3 abort transfers / captures: nothing is ever queued: success
 *   sel 5   an id for the client (scalar out)
 *   sel 10  a property (struct in 0x18): accepted and kept
 *   other   kIOReturnUnsupported
 * Boot argument m2m=0: the service is not published (iOS then has no M2M scaler, as before).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <sys/proc.h>

#if defined(SWEET)
#include "arm/SweetSurface.h"
#endif

#if defined(SWEET)
#include "hakios.m2m_core.h"

#define M2M_LOG "hakios: m2m: "

enum {
	kM2MSelTransform        = 1,
	kM2MSelAbortTransfers   = 2,
	kM2MSelAbortCaptures    = 3,
	kM2MSelGetID            = 5,
	kM2MSelSetProperty      = 10,
};

#define M2M_TRANSFORM_SIZE      0x1b0

/* The option bits (+0x20 of the transform) the core does, and the ones whose meaning changes the picture and that it does
 * not do (refused). Everything else is a hint (speed, dither of an 8-bit output that has nothing to dither, chroma
 * location of the source, which the core takes as 4:2:0 video's own) and is let pass. */
#define M2M_BIT_TRANSFORM       0x1fULL                 /* 'Transform': bits 0-2 known, 3-4 not */
#define M2M_BIT_CUSTOM_FILTER   (1ULL << 6)
#define M2M_BIT_NEAREST         (1ULL << 7)
#define M2M_BIT_BORDER_FILL     (1ULL << 28)
#define M2M_BIT_ZERO_FILL       (1ULL << 30)
#define M2M_REFUSED_BITS        (M2M_BIT_CUSTOM_FILTER | M2M_BIT_BORDER_FILL | (7ULL << 36) /* colour remap */ | \
	                         (1ULL << 40) /* HDR */ | (1ULL << 41) /* enhance */ | (1ULL << 42) /* noise estimate */ | \
	                         (1ULL << 43) /* read only */ | (1ULL << 49) /* write-only mode */ | \
	                         (1ULL << 50) /* film grain */ | (1ULL << 56) /* odd-size border fill */ | \
	                         (1ULL << 58) /* border fill of compressed formats */)

static uint32_t m2m_transfers, m2m_refusals, m2m_clients;

static uint32_t
m2m_get32(const uint8_t *p, unsigned off)
{
	uint32_t v;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static uint64_t
m2m_get64(const uint8_t *p, unsigned off)
{
	uint64_t v;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static void
m2m_fourcc(uint32_t f, char out[5])
{
	for (int i = 0; i < 4; i++) {
		char c = (char)(f >> (24 - 8 * i));
		out[i] = c >= 32 && c < 127 ? c : '?';
	}
	out[4] = 0;
}

/* The capabilities, as IOSurfaceAccelerator's readers look for them (FigM2MController needs every one of its keys, or it
 * stops at the first missing one and keeps zeros; VideoToolbox inverts the down-scale ratios it reads). */
static OSDictionary *
m2m_caps_dict(void)
{
	struct m2m_caps c;
	OSDictionary *d = OSDictionary::withCapacity(24);

	if (d == NULL) {
		return NULL;
	}
	m2m_caps_get(&c);
	const struct {
		const char *key;
		uint32_t value;
	} n[] = {
		{ "IOSurfaceAcceleratorFilterHorizontalTapsCount", c.taps },
		{ "IOSurfaceAcceleratorFilterVerticalTapsCount", c.taps },
		{ "IOSurfaceAcceleratorFilterHorizontalPhasesCount", c.phases },
		{ "IOSurfaceAcceleratorFilterVerticalPhasesCount", c.phases },
		{ "IOSurfaceAcceleratorFilterCoefficientsPrePointBits", c.coef_pre_bits },
		{ "IOSurfaceAcceleratorFilterCoefficientsPostPointBits", c.coef_post_bits },
		{ "IOSurfaceAcceleratorCapabilitiesMaxHUpscale", c.max_upscale },
		{ "IOSurfaceAcceleratorCapabilitiesMaxVUpscale", c.max_upscale },
		{ "IOSurfaceAcceleratorCapabilitiesMaxHDownscale", c.max_downscale },
		{ "IOSurfaceAcceleratorCapabilitiesMaxVDownscale", c.max_downscale },
		{ "IOSurfaceAcceleratorCapabilitiesSymmetricScaling", 0 },
		{ "IOSurfaceAcceleratorCapabilitiesMinSourceWidth", c.min_size },
		{ "IOSurfaceAcceleratorCapabilitiesMinSourceHeight", c.min_size },
		{ "IOSurfaceAcceleratorCapabilitiesMinDestWidth", c.min_size },
		{ "IOSurfaceAcceleratorCapabilitiesMinDestHeight", c.min_size },
		{ "IOSurfaceAcceleratorCapabilitiesMaxSourceWidth", c.max_size },
		{ "IOSurfaceAcceleratorCapabilitiesMaxSourceHeight", c.max_size },
		{ "IOSurfaceAcceleratorCapabilitiesMaxDestWidth", c.max_size },
		{ "IOSurfaceAcceleratorCapabilitiesMaxDestHeight", c.max_size },
		{ "IOSurfaceAcceleratorCapabilitiesFractionalDimensions", c.fractional },
		{ "IOSurfaceAcceleratorFormatIn2Planes42010", c.ten_bit },
		{ "IOSurfaceAcceleratorFormatOut2Planes42010", c.ten_bit },
	};
	for (size_t i = 0; i < sizeof(n) / sizeof(n[0]); i++) {
		OSNumber *v = OSNumber::withNumber(n[i].value, 32);
		if (v != NULL) {
			d->setObject(n[i].key, v);
			v->release();
		}
	}
	return d;
}

class AppleM2ScalerCSCDriver : public IOService {
	OSDeclareDefaultStructors(AppleM2ScalerCSCDriver);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleM2ScalerCSCDriver, IOService);

bool
AppleM2ScalerCSCDriver::start(IOService *provider)
{
	uint32_t on = 1;

	(void)PE_parse_boot_argn("m2m", &on, sizeof(on));
	if (on == 0) {
		static bool said;
		if (!said) {
			said = true;
			IOLog(M2M_LOG "m2m=0: no memory-to-memory scaler published\n");
		}
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	OSDictionary *caps = m2m_caps_dict();
	if (caps == NULL) {
		return false;
	}
	setProperty("IOSurfaceAcceleratorCapabilitiesDict", caps);
	caps->release();
	setProperty(kIOUserClientClassKey, "HakiosM2MScalerUserClient");
	registerService();
	IOLog(M2M_LOG "AppleM2ScalerCSCDriver registered: the CPU's scaler, '420v' '420f' 'x420' 'xf20' in and out, "
	    "up %ux down %ux, rotation and flips, 256-phase bilinear, box when down\n", M2M_MAX_UPSCALE, M2M_MAX_DOWNSCALE);
	return true;
}

class HakiosM2MScalerUserClient : public IOUserClient {
	OSDeclareDefaultStructors(HakiosM2MScalerUserClient);

	uint32_t fID;
	uint32_t fTransfers;            /* this client's, for the log */
	uint8_t  fProperty[0x18];

	IOReturn transform(IOExternalMethodArguments *args);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
	    OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosM2MScalerUserClient, IOUserClient);

bool
HakiosM2MScalerUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (type != 0 || !IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fID = OSIncrementAtomic((volatile SInt32 *)&m2m_clients) + 1;
	bzero(fProperty, sizeof(fProperty));
	fTransfers = 0;
	if (fID <= 32) {
		IOLog(M2M_LOG "client %u opened (pid %d)\n", fID, proc_selfpid());
	}
	return true;
}

IOReturn
HakiosM2MScalerUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
HakiosM2MScalerUserClient::registerNotificationPort(mach_port_t, UInt32, io_user_reference_t)
{
	/* the library asks for a run loop source; nothing is ever completed through it (every transfer is synchronous) */
	return kIOReturnSuccess;
}

/* A surface's two planes as the core's picture; false if the surface is not one the core can read or write. */
static bool
m2m_image_of(SweetSurface *s, struct m2m_image *im, uintptr_t *base)
{
	unsigned bits, full;

	if (s == NULL || s->memory == NULL || s->snapSize != 0 || s->planeCount != 2 ||
	    !m2m_format_info(s->pixelFormat, &bits, &full)) {
		return false;
	}
	*base = s->kernelAddress();
	if (*base == 0) {
		return false;
	}
	uint64_t length = s->memory->getLength();
	bzero(im, sizeof(*im));
	im->format = s->pixelFormat;
	im->width = s->width;
	im->height = s->height;
	for (unsigned i = 0; i < 2; i++) {
		const struct sweet_surface_plane *p = &s->planes[i];
		if ((uint64_t)p->offset + p->size > length) {
			return false;
		}
		im->plane[i].base = (uint8_t *)*base + p->offset;
		im->plane[i].size = p->size;
		im->plane[i].bytes_per_row = p->bytesPerRow;
		im->plane[i].width = p->width;
		im->plane[i].height = p->height;
	}
	return true;
}

static IOReturn
m2m_refuse(uint32_t n, const char *why, uint64_t value)
{
	uint32_t r = OSIncrementAtomic((volatile SInt32 *)&m2m_refusals) + 1;

	if (r <= 20 || (r % 1000) == 0) {
		IOLog(M2M_LOG "transfer %u refused: %s (%#llx); %u refused so far\n", n, why, value, r);
	}
	return kIOReturnUnsupported;
}

IOReturn
HakiosM2MScalerUserClient::transform(IOExternalMethodArguments *args)
{
	const uint8_t *t = (const uint8_t *)args->structureInput;
	uint32_t n = OSIncrementAtomic((volatile SInt32 *)&m2m_transfers) + 1;

	if (t == NULL || args->structureInputSize != M2M_TRANSFORM_SIZE) {
		return m2m_refuse(n, "struct size", args->structureInputSize);
	}
	uint64_t bits = m2m_get64(t, 0x20);
	if (m2m_get64(t, 0x08) != 0) {
		return m2m_refuse(n, "a completion callback (asynchronous)", m2m_get64(t, 0x08));
	}
	if (bits & M2M_REFUSED_BITS) {
		return m2m_refuse(n, "an option it does not do", bits & M2M_REFUSED_BITS);
	}
	if ((bits & M2M_BIT_TRANSFORM) & ~(uint64_t)M2M_XF_ALL) {
		return m2m_refuse(n, "a Transform it does not know", bits & M2M_BIT_TRANSFORM);
	}
	if (m2m_get32(t, 0x78) != 0 || m2m_get32(t, 0x90) != 0) {
		return m2m_refuse(n, "shared events", ((uint64_t)m2m_get32(t, 0x78) << 32) | m2m_get32(t, 0x90));
	}
	for (unsigned i = 0; i < 4; i++) {
		if (m2m_get32(t, 0x110 + 0x28 * i) != 0) {
			return m2m_refuse(n, "a colour-processing block", m2m_get32(t, 0x110 + 0x28 * i));
		}
	}

	uint32_t src_id = m2m_get32(t, 0x00), dst_id = m2m_get32(t, 0x04);
	SweetSurface *src = sweet_surface_copy(src_id), *dst = sweet_surface_copy(dst_id);
	struct m2m_job j;
	uintptr_t sbase = 0, dbase = 0;
	IOReturn ret = kIOReturnSuccess;

	bzero(&j, sizeof(j));
	if (src == NULL || dst == NULL) {
		ret = m2m_refuse(n, "no such surface", ((uint64_t)src_id << 32) | dst_id);
		goto out;
	}
	if (!m2m_image_of(src, &j.src, &sbase) || !m2m_image_of(dst, &j.dst, &dbase)) {
		ret = m2m_refuse(n, "a surface it cannot use (format, planes or memory)",
		    ((uint64_t)src->pixelFormat << 32) | dst->pixelFormat);
		goto out;
	}
	j.sx = m2m_get64(t, 0x28);
	j.sy = m2m_get64(t, 0x30);
	j.sw = m2m_get64(t, 0x38);
	j.sh = m2m_get64(t, 0x40);
	j.dx = m2m_get32(t, 0x60);
	j.dy = m2m_get32(t, 0x64);
	j.dw = m2m_get32(t, 0x68);
	j.dh = m2m_get32(t, 0x6c);
	j.transform = (uint32_t)(bits & M2M_XF_ALL);
	j.options = ((bits & M2M_BIT_ZERO_FILL) ? M2M_OPT_ZERO_FILL : 0) | ((bits & M2M_BIT_NEAREST) ? M2M_OPT_NEAREST : 0);
	{
		/* rectangles past 2^31 are nonsense; the core's arithmetic is checked for what m2m_check lets through */
		if ((j.sx | j.sy | j.sw | j.sh) >> 46) {
			ret = m2m_refuse(n, "a source rectangle out of range", j.sx | j.sy | j.sw | j.sh);
			goto out;
		}
		int e = m2m_check(&j);
		if (e != M2M_OK) {
			ret = m2m_refuse(n, e == M2M_ESCALE ? "a scale past the published limits" : e == M2M_ERECT ?
			    "a rectangle outside its surface, too small, or an odd destination origin" : e == M2M_EPLANE ?
			    "a surface's planes too small for it" : e == M2M_EFORMAT ? "a format" : "a Transform", (uint64_t)e);
			goto out;
		}
	}
	{
		uint64_t t0 = mach_absolute_time(), t1, t2, ns = 0, ns_run = 0;
		uint32_t mine = ++fTransfers;
		/* the source as memory has it (another writer's cache lines out), the destination there for its readers */
		(void)src->memory->performOperation(kIOMemoryIncoherentIOFlush, 0, src->memory->getLength());
		t1 = mach_absolute_time();
		m2m_run(&j);
		t2 = mach_absolute_time();
		(void)dst->memory->performOperation(kIOMemoryIncoherentIOStore, 0, dst->memory->getLength());
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		absolutetime_to_nanoseconds(t2 - t1, &ns_run);
		if (mine <= 2 || mine == 30 || mine == 300 || (mine % 3000) == 0 || n == 30 || n == 300) {
			char sf[5], df[5];
			m2m_fourcc(j.src.format, sf);
			m2m_fourcc(j.dst.format, df);
			IOLog(M2M_LOG "transfer %u (client %u's %u, pid %d): surface %u %ux%u '%s' rect %llu.%04llu,%llu.%04llu "
			    "%llu.%04llu x %llu.%04llu -> surface %u %ux%u '%s' rect %u,%u %ux%u, transform %u, options %#llx: done in %llu us "
			    "(pixels %llu, caches %llu)\n", n, fID, mine, proc_selfpid(),
			    src_id, j.src.width, j.src.height, sf, j.sx >> 16, ((j.sx & 0xffff) * 10000) >> 16, j.sy >> 16,
			    ((j.sy & 0xffff) * 10000) >> 16, j.sw >> 16, ((j.sw & 0xffff) * 10000) >> 16, j.sh >> 16,
			    ((j.sh & 0xffff) * 10000) >> 16, dst_id, j.dst.width, j.dst.height, df, j.dx, j.dy, j.dw, j.dh, j.transform,
			    bits, ns / 1000, ns_run / 1000, (ns - ns_run) / 1000);
		}
	}
out:
	OSSafeReleaseNULL(src);
	OSSafeReleaseNULL(dst);
	return ret;
}

IOReturn
HakiosM2MScalerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	switch (selector) {
	case kM2MSelTransform:
		return transform(args);
	case kM2MSelAbortTransfers:
	case kM2MSelAbortCaptures:
		return kIOReturnSuccess;
	case kM2MSelGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		args->scalarOutput[0] = fID;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	case kM2MSelSetProperty:
		if (args->structureInput == NULL || args->structureInputSize != sizeof(fProperty)) {
			return kIOReturnBadArgument;
		}
		memcpy(fProperty, args->structureInput, sizeof(fProperty));
		return kIOReturnSuccess;
	default: {
		static uint32_t logged;
		if (selector < 32 && !(OSBitOrAtomic(1u << selector, &logged) & (1u << selector))) {
			IOLog(M2M_LOG "selector %u not done (unsupported)\n", selector);
		}
		return kIOReturnUnsupported;
	}
	}
}

#endif /* SWEET */

#if !defined(SWEET)
/*
 * iOS 16.5 (xnu-8796) variant: this tree's IOSurface is MiniIOSurface (iokit/Kernel/MiniIOSurface.h), not the
 * ios-27 fork's SweetSurface. Same AppleM2ScalerCSCDriver service name and user client interface (selectors
 * 1/2/3/5/10, 0x170-byte transform request), but the Apple M2M path the recording mirror uses: the window server's
 * BGRA surface (1125x2436) scaled into the virtual display's 420f surface (886x1918), done on the CPU here.
 */
#include "MiniIOSurface.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#include <sys/systm.h>
#include <libkern/OSAtomic.h>
#if defined(__has_include)
#if __has_include("../../bsd/sys/hakios.exynos9820_soc.h")
#include "../../bsd/sys/hakios.exynos9820_soc.h"
#endif
#endif
#include "hakios.m2m_core.h"

extern "C" {
vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
int hakios_scanout_carve(uint64_t bytes, uint64_t *phys);
void hakios_scanout_uncarve(uint64_t phys);
int hakios_mfc_carve(uint64_t bytes, uint64_t *phys);
void hakios_mfc_uncarve(uint64_t phys);
void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
}

#define M2M_LOG "hakios: m2m: "
#define M2M_FMT_BGRA M2M_FOURCC('B', 'G', 'R', 'A')

enum {
	kM2MSelTransform      = 1,
	kM2MSelAbortTransfers = 2,
	kM2MSelAbortCaptures  = 3,
	kM2MSelGetID          = 5,
	kM2MSelSetProperty    = 10,
};

#define M2M_REQ_SIZE            0x170

static uint32_t m2m_transfers, m2m_refusals, m2m_clients;

static uint32_t
m2m_get32(const uint8_t * p, unsigned off)
{
	uint32_t v;

	memcpy(&v, p + off, sizeof(v));
	return v;
}

static uint64_t
m2m_get64(const uint8_t * p, unsigned off)
{
	uint64_t v;

	memcpy(&v, p + off, sizeof(v));
	return v;
}

static void
m2m_fourcc(uint32_t f, char out[5])
{
	for (int i = 0; i < 4; i++) {
		char c = (char)(f >> (24 - 8 * i));
		out[i] = c >= 32 && c < 127 ? c : '?';
	}
	out[4] = 0;
}

extern "C" void loader_log_line(const char * line);

/* A line to the loader's log, which the USB gadget streams to the serial console even after the kernel
 * console output is off. */
static void
m2m_log(const char * format, ...) __printflike(1, 2);

static void
m2m_log(const char * format, ...)
{
	char line[320];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static inline uint8_t
m2m_clamp8(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : (uint8_t) v;
}

#ifdef EXYNOS_MSCL_PA
/*
 * Exynos 9820 hardware Multi-Scaler (MSCL, scaler@18B10000): hardware BGRA8888 -> 420f (NV12, BT.601 Full-Range)
 * scaling + color-space conversion with 8-tap H / 4-tap V polyphase filtering.
 * Register layout, filter coefficients and CSC matrices are verified from Samsung's GPL Exynos 9820 kernel
 * (drivers/media/platform/exynos/scaler/scaler-regs.{h,c}, scaler-core.c, exynos9820.dts, cmucal-sfr.c).
 */
#define MSCL_CFG                    0x004u
#define MSCL_CFG_DRCG_EN            (1u << 31)
#define MSCL_CFG_CORE_BYP_EN        (1u << 29)
#define MSCL_CFG_SRAM_CG_EN         (1u << 28)
#define MSCL_CFG_CSC_Y_OFFSET_DST   (1u << 9)
#define MSCL_CFG_BURST_WR           (1u << 8)
#define MSCL_CFG_BURST_RD           (1u << 7)
#define MSCL_CFG_STOP_REQ           (1u << 3)
#define MSCL_CFG_RESET_OKAY         (1u << 2)
#define MSCL_CFG_SOFT_RST           (1u << 1)
#define MSCL_CFG_START_CMD          (1u << 0)

#define MSCL_INT_EN                 0x008u
#define MSCL_INT_EN_FRAME_END       (1u << 0)
#define MSCL_INT_STATUS             0x00Cu
#define MSCL_INT_STATUS_FRAME_END   (1u << 0)

#define MSCL_SRC_CFG                0x010u
#define MSCL_SRC_Y_BASE             0x014u
#define MSCL_SRC_CB_BASE            0x018u
#define MSCL_SRC_SPAN               0x01Cu
#define MSCL_SRC_Y_POS              0x020u
#define MSCL_SRC_WH                 0x024u
#define MSCL_SRC_C_POS              0x028u

#define MSCL_DST_CFG                0x030u
#define MSCL_DST_Y_BASE             0x034u
#define MSCL_DST_CB_BASE            0x038u
#define MSCL_DST_SPAN               0x03Cu
#define MSCL_DST_WH                 0x040u
#define MSCL_DST_POS                0x044u

#define MSCL_H_RATIO                0x050u
#define MSCL_V_RATIO                0x054u
#define MSCL_ROT_CFG                0x058u

#define MSCL_YHCOEF                 0x060u
#define MSCL_YVCOEF                 0x0F0u
#define MSCL_CHCOEF                 0x140u
#define MSCL_CVCOEF                 0x1D0u

#define MSCL_CSC_COEF00             0x220u
#define MSCL_DITH_CFG               0x250u
#define MSCL_VER                    0x260u
#define MSCL_SRC_CR_BASE            0x294u
#define MSCL_DST_CR_BASE            0x298u
#define MSCL_CLK_REQ                0x2CCu
#define MSCL_SRC_YH_INIT_PHASE      0x2D0u
#define MSCL_SRC_YV_INIT_PHASE      0x2D4u
#define MSCL_SRC_CH_INIT_PHASE      0x2D8u
#define MSCL_SRC_CV_INIT_PHASE      0x2DCu

#define MSCL_FMT_YCBCR420_2P        0u
#define MSCL_FMT_ARGB8888           6u /* memory order B,G,R,A (BGRA8888) */

#define MSCL_WH(w, h)               ((((uint32_t)(w) & 0x3FFFu) << 16) | ((uint32_t)(h) & 0x3FFFu))
#define MSCL_COEF(lo, hi)           (((((uint32_t)(hi)) & 0x7FFu) << 16) | (((uint32_t)(lo)) & 0x7FFu))

#define MSCL_DST_BUF_BYTES          (3u * 1024u * 1024u)
#define MSCL_SRC_BUF_BYTES          (6u * 1024u * 1024u)

static const uint32_t mscl_ratio_thresh[6] = {
	1048576u, 1198372u, 1398101u, 1677721u, 2097152u, 2796202u
};

static const uint32_t mscl_coef_8t[7][9][4] = {
	{ /* 8:8 or zoom-in */
		{MSCL_COEF( 0,   0), MSCL_COEF(  0,   0), MSCL_COEF(512,   0), MSCL_COEF(  0,   0)},
		{MSCL_COEF(-1,   2), MSCL_COEF( -9,  30), MSCL_COEF(509, -25), MSCL_COEF(  8,  -2)},
		{MSCL_COEF(-1,   5), MSCL_COEF(-19,  64), MSCL_COEF(499, -46), MSCL_COEF( 14,  -4)},
		{MSCL_COEF(-2,   8), MSCL_COEF(-30, 101), MSCL_COEF(482, -62), MSCL_COEF( 20,  -5)},
		{MSCL_COEF(-3,  12), MSCL_COEF(-41, 142), MSCL_COEF(458, -73), MSCL_COEF( 23,  -6)},
		{MSCL_COEF(-3,  15), MSCL_COEF(-53, 185), MSCL_COEF(429, -80), MSCL_COEF( 25,  -6)},
		{MSCL_COEF(-4,  19), MSCL_COEF(-63, 228), MSCL_COEF(395, -83), MSCL_COEF( 26,  -6)},
		{MSCL_COEF(-5,  21), MSCL_COEF(-71, 273), MSCL_COEF(357, -82), MSCL_COEF( 25,  -6)},
		{MSCL_COEF(-5,  23), MSCL_COEF(-78, 316), MSCL_COEF(316, -78), MSCL_COEF( 23,  -5)},
	}, { /* 8:7 */
		{MSCL_COEF( 0,  12), MSCL_COEF(-32,  52), MSCL_COEF(444,  56), MSCL_COEF(-32,  12)},
		{MSCL_COEF(-3,  13), MSCL_COEF(-39,  82), MSCL_COEF(445,  29), MSCL_COEF(-24,   9)},
		{MSCL_COEF(-3,  14), MSCL_COEF(-46, 112), MSCL_COEF(438,   6), MSCL_COEF(-16,   7)},
		{MSCL_COEF(-3,  15), MSCL_COEF(-52, 144), MSCL_COEF(426, -14), MSCL_COEF( -9,   5)},
		{MSCL_COEF(-3,  16), MSCL_COEF(-58, 177), MSCL_COEF(410, -30), MSCL_COEF( -3,   3)},
		{MSCL_COEF(-3,  16), MSCL_COEF(-63, 211), MSCL_COEF(390, -43), MSCL_COEF(  2,   2)},
		{MSCL_COEF(-2,  16), MSCL_COEF(-66, 244), MSCL_COEF(365, -53), MSCL_COEF(  7,   1)},
		{MSCL_COEF(-2,  15), MSCL_COEF(-66, 277), MSCL_COEF(338, -60), MSCL_COEF( 10,   0)},
		{MSCL_COEF(-1,  13), MSCL_COEF(-65, 309), MSCL_COEF(309, -65), MSCL_COEF( 13,  -1)},
	}, { /* 8:6 */
		{MSCL_COEF( 0,   8), MSCL_COEF(-44, 100), MSCL_COEF(384, 100), MSCL_COEF(-44,   8)},
		{MSCL_COEF( 0,   8), MSCL_COEF(-47, 123), MSCL_COEF(382,  77), MSCL_COEF(-40,   9)},
		{MSCL_COEF( 1,   7), MSCL_COEF(-49, 147), MSCL_COEF(377,  57), MSCL_COEF(-36,   8)},
		{MSCL_COEF( 2,   5), MSCL_COEF(-49, 171), MSCL_COEF(369,  38), MSCL_COEF(-32,   8)},
		{MSCL_COEF( 2,   3), MSCL_COEF(-48, 196), MSCL_COEF(358,  20), MSCL_COEF(-27,   8)},
		{MSCL_COEF( 3,   1), MSCL_COEF(-47, 221), MSCL_COEF(344,   5), MSCL_COEF(-22,   7)},
		{MSCL_COEF( 3,  -2), MSCL_COEF(-43, 245), MSCL_COEF(329,  -9), MSCL_COEF(-18,   7)},
		{MSCL_COEF( 4,  -5), MSCL_COEF(-37, 268), MSCL_COEF(310, -20), MSCL_COEF(-13,   5)},
		{MSCL_COEF( 5,  -9), MSCL_COEF(-30, 290), MSCL_COEF(290, -30), MSCL_COEF( -9,   5)},
	}, { /* 8:5 */
		{MSCL_COEF( 0,  -3), MSCL_COEF(-31, 130), MSCL_COEF(320, 130), MSCL_COEF(-31,  -3)},
		{MSCL_COEF( 3,  -6), MSCL_COEF(-29, 147), MSCL_COEF(319, 113), MSCL_COEF(-32,  -3)},
		{MSCL_COEF( 3,  -8), MSCL_COEF(-26, 165), MSCL_COEF(315,  97), MSCL_COEF(-33,  -1)},
		{MSCL_COEF( 3, -11), MSCL_COEF(-22, 182), MSCL_COEF(311,  81), MSCL_COEF(-32,   0)},
		{MSCL_COEF( 3, -13), MSCL_COEF(-17, 199), MSCL_COEF(304,  66), MSCL_COEF(-31,   1)},
		{MSCL_COEF( 3, -16), MSCL_COEF(-11, 216), MSCL_COEF(296,  52), MSCL_COEF(-30,   2)},
		{MSCL_COEF( 3, -18), MSCL_COEF( -3, 232), MSCL_COEF(286,  38), MSCL_COEF(-28,   2)},
		{MSCL_COEF( 3, -21), MSCL_COEF(  5, 247), MSCL_COEF(274,  26), MSCL_COEF(-25,   3)},
		{MSCL_COEF( 3, -23), MSCL_COEF( 15, 261), MSCL_COEF(261,  15), MSCL_COEF(-23,   3)},
	}, { /* 8:4 */
		{MSCL_COEF( 0, -12), MSCL_COEF(  0, 140), MSCL_COEF(255, 140), MSCL_COEF(  0, -11)},
		{MSCL_COEF( 0, -13), MSCL_COEF(  5, 151), MSCL_COEF(254, 129), MSCL_COEF( -4, -10)},
		{MSCL_COEF(-1, -14), MSCL_COEF( 10, 163), MSCL_COEF(253, 117), MSCL_COEF( -7,  -9)},
		{MSCL_COEF(-1, -15), MSCL_COEF( 16, 174), MSCL_COEF(250, 106), MSCL_COEF(-10,  -8)},
		{MSCL_COEF(-1, -16), MSCL_COEF( 22, 185), MSCL_COEF(246,  95), MSCL_COEF(-12,  -7)},
		{MSCL_COEF(-2, -16), MSCL_COEF( 29, 195), MSCL_COEF(241,  85), MSCL_COEF(-14,  -6)},
		{MSCL_COEF(-2, -17), MSCL_COEF( 37, 204), MSCL_COEF(236,  74), MSCL_COEF(-15,  -5)},
		{MSCL_COEF(-3, -17), MSCL_COEF( 46, 214), MSCL_COEF(229,  64), MSCL_COEF(-16,  -5)},
		{MSCL_COEF(-4, -17), MSCL_COEF( 55, 222), MSCL_COEF(222,  55), MSCL_COEF(-17,  -4)},
	}, { /* 8:3 */
		{MSCL_COEF( 0,  -6), MSCL_COEF( 31, 133), MSCL_COEF(195, 133), MSCL_COEF( 31,  -5)},
		{MSCL_COEF(-3,  -4), MSCL_COEF( 37, 139), MSCL_COEF(195, 126), MSCL_COEF( 27,  -5)},
		{MSCL_COEF(-3,  -3), MSCL_COEF( 41, 146), MSCL_COEF(194, 119), MSCL_COEF( 23,  -5)},
		{MSCL_COEF(-4,  -2), MSCL_COEF( 47, 152), MSCL_COEF(193, 112), MSCL_COEF( 19,  -5)},
		{MSCL_COEF(-4,  -2), MSCL_COEF( 53, 158), MSCL_COEF(191, 105), MSCL_COEF( 16,  -5)},
		{MSCL_COEF(-4,   0), MSCL_COEF( 59, 163), MSCL_COEF(189,  98), MSCL_COEF( 12,  -5)},
		{MSCL_COEF(-4,   1), MSCL_COEF( 65, 169), MSCL_COEF(185,  91), MSCL_COEF( 10,  -5)},
		{MSCL_COEF(-4,   3), MSCL_COEF( 71, 174), MSCL_COEF(182,  84), MSCL_COEF(  7,  -5)},
		{MSCL_COEF(-5,   5), MSCL_COEF( 78, 178), MSCL_COEF(178,  78), MSCL_COEF(  5,  -5)},
	}, { /* 8:2 */
		{MSCL_COEF( 0,  10), MSCL_COEF( 52, 118), MSCL_COEF(152, 118), MSCL_COEF( 52,  10)},
		{MSCL_COEF( 0,  11), MSCL_COEF( 56, 122), MSCL_COEF(152, 114), MSCL_COEF( 48,   9)},
		{MSCL_COEF( 1,  13), MSCL_COEF( 60, 125), MSCL_COEF(151, 110), MSCL_COEF( 45,   7)},
		{MSCL_COEF( 1,  15), MSCL_COEF( 64, 129), MSCL_COEF(150, 106), MSCL_COEF( 41,   6)},
		{MSCL_COEF( 1,  17), MSCL_COEF( 68, 132), MSCL_COEF(149, 102), MSCL_COEF( 38,   5)},
		{MSCL_COEF( 1,  19), MSCL_COEF( 72, 135), MSCL_COEF(148,  98), MSCL_COEF( 35,   4)},
		{MSCL_COEF( 1,  21), MSCL_COEF( 77, 138), MSCL_COEF(146,  94), MSCL_COEF( 31,   4)},
		{MSCL_COEF( 2,  23), MSCL_COEF( 81, 140), MSCL_COEF(145,  89), MSCL_COEF( 29,   3)},
		{MSCL_COEF( 2,  26), MSCL_COEF( 85, 143), MSCL_COEF(143,  85), MSCL_COEF( 26,   2)},
	}
};

static const uint32_t mscl_coef_4t[7][9][2] = {
	{ /* 8:8 or zoom-in */
		{MSCL_COEF(  0,   0), MSCL_COEF(512,   0)},
		{MSCL_COEF( -1,  20), MSCL_COEF(508, -15)},
		{MSCL_COEF( -3,  45), MSCL_COEF(495, -25)},
		{MSCL_COEF( -5,  75), MSCL_COEF(473, -31)},
		{MSCL_COEF( -8, 110), MSCL_COEF(443, -33)},
		{MSCL_COEF(-11, 148), MSCL_COEF(408, -33)},
		{MSCL_COEF(-14, 190), MSCL_COEF(367, -31)},
		{MSCL_COEF(-19, 234), MSCL_COEF(324, -27)},
		{MSCL_COEF(-23, 279), MSCL_COEF(279, -23)},
	}, { /* 8:7 */
		{MSCL_COEF(  0,  32), MSCL_COEF(448,  32)},
		{MSCL_COEF( -6,  55), MSCL_COEF(446,  17)},
		{MSCL_COEF( -7,  79), MSCL_COEF(437,   3)},
		{MSCL_COEF( -9, 107), MSCL_COEF(421,  -7)},
		{MSCL_COEF(-11, 138), MSCL_COEF(399, -14)},
		{MSCL_COEF(-13, 170), MSCL_COEF(373, -18)},
		{MSCL_COEF(-15, 204), MSCL_COEF(343, -20)},
		{MSCL_COEF(-18, 240), MSCL_COEF(310, -20)},
		{MSCL_COEF(-19, 275), MSCL_COEF(275, -19)},
	}, { /* 8:6 */
		{MSCL_COEF(  0,  61), MSCL_COEF(390,  61)},
		{MSCL_COEF( -7,  83), MSCL_COEF(390,  46)},
		{MSCL_COEF( -8, 106), MSCL_COEF(383,  31)},
		{MSCL_COEF( -8, 130), MSCL_COEF(371,  19)},
		{MSCL_COEF( -9, 156), MSCL_COEF(356,   9)},
		{MSCL_COEF(-10, 183), MSCL_COEF(337,   2)},
		{MSCL_COEF(-10, 210), MSCL_COEF(315,  -3)},
		{MSCL_COEF(-10, 238), MSCL_COEF(291,  -7)},
		{MSCL_COEF( -9, 265), MSCL_COEF(265,  -9)},
	}, { /* 8:5 */
		{MSCL_COEF(  0,  86), MSCL_COEF(341,  85)},
		{MSCL_COEF( -5, 105), MSCL_COEF(341,  71)},
		{MSCL_COEF( -4, 124), MSCL_COEF(336,  56)},
		{MSCL_COEF( -4, 145), MSCL_COEF(328,  43)},
		{MSCL_COEF( -3, 166), MSCL_COEF(317,  32)},
		{MSCL_COEF( -2, 187), MSCL_COEF(304,  23)},
		{MSCL_COEF( -1, 209), MSCL_COEF(288,  16)},
		{MSCL_COEF(  1, 231), MSCL_COEF(271,   9)},
		{MSCL_COEF(  5, 251), MSCL_COEF(251,   5)},
	}, { /* 8:4 */
		{MSCL_COEF(  0, 104), MSCL_COEF(304, 104)},
		{MSCL_COEF(  1, 120), MSCL_COEF(302,  89)},
		{MSCL_COEF(  2, 136), MSCL_COEF(298,  76)},
		{MSCL_COEF(  3, 153), MSCL_COEF(293,  63)},
		{MSCL_COEF(  5, 170), MSCL_COEF(285,  52)},
		{MSCL_COEF(  7, 188), MSCL_COEF(275,  42)},
		{MSCL_COEF( 10, 205), MSCL_COEF(264,  33)},
		{MSCL_COEF( 14, 221), MSCL_COEF(251,  26)},
		{MSCL_COEF( 20, 236), MSCL_COEF(236,  20)},
	}, { /* 8:3 */
		{MSCL_COEF(  0, 118), MSCL_COEF(276, 118)},
		{MSCL_COEF(  7, 129), MSCL_COEF(273, 103)},
		{MSCL_COEF(  9, 143), MSCL_COEF(270,  90)},
		{MSCL_COEF( 11, 157), MSCL_COEF(266,  78)},
		{MSCL_COEF( 14, 171), MSCL_COEF(260,  67)},
		{MSCL_COEF( 17, 185), MSCL_COEF(253,  57)},
		{MSCL_COEF( 21, 199), MSCL_COEF(244,  48)},
		{MSCL_COEF( 27, 211), MSCL_COEF(234,  40)},
		{MSCL_COEF( 33, 223), MSCL_COEF(223,  33)},
	}, { /* 8:2 */
		{MSCL_COEF(  0, 127), MSCL_COEF(258, 127)},
		{MSCL_COEF( 14, 135), MSCL_COEF(252, 111)},
		{MSCL_COEF( 15, 147), MSCL_COEF(250, 100)},
		{MSCL_COEF( 18, 159), MSCL_COEF(247,  88)},
		{MSCL_COEF( 21, 171), MSCL_COEF(242,  78)},
		{MSCL_COEF( 25, 182), MSCL_COEF(237,  68)},
		{MSCL_COEF( 30, 193), MSCL_COEF(230,  59)},
		{MSCL_COEF( 36, 204), MSCL_COEF(222,  50)},
		{MSCL_COEF( 43, 213), MSCL_COEF(213,  43)},
	},
};

/* REC.601 Wide (Full Range 420f) RGB -> YCbCr */
static const uint32_t mscl_csc_r2y_601_wide[9] = {
	0x0099u, 0x012Du, 0x003Au,
	0xFFA8u, 0xFF53u, 0x0106u,
	0x0106u, 0xFF25u, 0xFFD5u
};

static IOLock *mscl_lock;
static int mscl_state; /* 0 = uninit, 1 = ready, -1 = disabled/failed */
static volatile uint8_t *mscl_regs;
static uint32_t mscl_ver;
static bool mscl_need_clk_req;
static bool mscl_need_bus_idle;
static IOMemoryDescriptor *mscl_dst_desc;
static IOMemoryMap *mscl_dst_map;
static uint8_t *mscl_dst_kva;
static uint32_t mscl_dst_phys;
static IOMemoryDescriptor *mscl_src_desc;
static IOMemoryMap *mscl_src_map;
static uint8_t *mscl_src_kva;
static uint32_t mscl_src_phys;

static inline uint32_t
mscl_rd(volatile uint8_t *b, uint32_t off)
{
	return *(volatile uint32_t *)(b + off);
}

static inline void
mscl_wr(volatile uint8_t *b, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(b + off) = v;
	__builtin_arm_dsb(15);
}

static uint64_t
mscl_smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static bool
mscl_wait_bits(volatile uint8_t *b, uint32_t off, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t i = 0; i < us; i += 10) {
		if ((mscl_rd(b, off) & mask) == want) {
			return true;
		}
		IODelay(10);
	}
	return (mscl_rd(b, off) & mask) == want;
}

static unsigned int
mscl_filter_idx(uint32_t ratio)
{
	for (unsigned int i = 0; i < 6; i++) {
		if (ratio <= mscl_ratio_thresh[i]) {
			return i;
		}
	}
	return 6;
}

static bool
mscl_hw_init_locked(void)
{
	uint32_t hw_on = 1;
	volatile uint8_t *pmu, *cmu_top, *cmu_g2d, *mmu;
	uint32_t mmu_ctrl;
	IOByteCount seg_len = 0;
	addr64_t phys;

	if (mscl_state != 0) {
		return mscl_state == 1;
	}
	(void)PE_parse_boot_argn("m2m_hw", &hw_on, sizeof(hw_on));
	if (hw_on == 0) {
		mscl_state = -1;
		return false;
	}

	pmu = (volatile uint8_t *)ml_io_map(EXYNOS_PMU_PA, 0x5000UL);
	cmu_top = (volatile uint8_t *)ml_io_map(EXYNOS_CMU_TOP_PA, 0x8000UL);
	if (pmu == NULL || cmu_top == NULL) {
		mscl_state = -1;
		return false;
	}

	if ((mscl_rd(pmu, EXYNOS_G2D_PMU_STATUS) & EXYNOS_G2D_PD_ON) != EXYNOS_G2D_PD_ON) {
		mscl_wr(pmu, EXYNOS_G2D_PMU_CONFIG, mscl_rd(pmu, EXYNOS_G2D_PMU_CONFIG) | EXYNOS_G2D_PD_ON);
		if (!mscl_wait_bits(pmu, EXYNOS_G2D_PMU_STATUS, EXYNOS_G2D_PD_ON, EXYNOS_G2D_PD_ON, 20000)) {
			/* diag_start_xudaz */
			m2m_log(M2M_LOG "mscl: pd-g2d power-up timeout (status=%#x)\n", mscl_rd(pmu, EXYNOS_G2D_PMU_STATUS));
			/* diag_end_xudaz */
			mscl_state = -1;
			return false;
		}
		uint64_t ans = mscl_smc(0x82000410u, 1u, EXYNOS_G2D_DTZPC, EXYNOS_G2D_DTZPC_GROUP);
		if ((uint32_t)ans != 0) {
			/* diag_start_xudaz */
			m2m_log(M2M_LOG "mscl: pd-g2d DTZPC SMC failed (%#llx)\n", ans);
			/* diag_end_xudaz */
			mscl_state = -1;
			return false;
		}
	}

	mscl_wr(cmu_top, EXYNOS_G2D_TOP_GATE, mscl_rd(cmu_top, EXYNOS_G2D_TOP_GATE) | (1u << 20) | (1u << 21));
	mscl_wr(cmu_top, EXYNOS_MSCL_TOP_GATE, mscl_rd(cmu_top, EXYNOS_MSCL_TOP_GATE) | (1u << 20) | (1u << 21));

	cmu_g2d = (volatile uint8_t *)ml_io_map(EXYNOS_CMU_G2D_PA, 0x8000UL);
	if (cmu_g2d == NULL) {
		mscl_state = -1;
		return false;
	}
	mscl_wr(cmu_g2d, EXYNOS_G2D_USER_MUX_G2D, mscl_rd(cmu_g2d, EXYNOS_G2D_USER_MUX_G2D) | (1u << 4));
	(void)mscl_wait_bits(cmu_g2d, EXYNOS_G2D_USER_MUX_G2D, 1u << 7, 0, 1000);
	mscl_wr(cmu_g2d, EXYNOS_G2D_USER_MUX_MSCL, mscl_rd(cmu_g2d, EXYNOS_G2D_USER_MUX_MSCL) | (1u << 4));
	(void)mscl_wait_bits(cmu_g2d, EXYNOS_G2D_USER_MUX_MSCL, 1u << 7, 0, 1000);
	for (uint32_t q = EXYNOS_G2D_QCH_FIRST; q <= EXYNOS_G2D_QCH_LAST; q += 4) {
		mscl_wr(cmu_g2d, q, mscl_rd(cmu_g2d, q) | (1u << 1));
	}
	IODelay(100);

	mmu = (volatile uint8_t *)ml_io_map(EXYNOS_MSCL_SYSMMU_PA, EXYNOS_MSCL_SYSMMU_SIZE);
	if (mmu != NULL) {
		mmu_ctrl = mscl_rd(mmu, 0x0000u);
		if (mmu_ctrl & 5u) {
			mscl_wr(mmu, 0x0000u, 0u);
		}
	}

	mscl_regs = (volatile uint8_t *)ml_io_map(EXYNOS_MSCL_PA, EXYNOS_MSCL_SIZE);
	if (mscl_regs == NULL) {
		mscl_state = -1;
		return false;
	}
	mscl_ver = mscl_rd(mscl_regs, MSCL_VER);
	if (mscl_ver == 0u || mscl_ver == 0xFFFFFFFFu) {
		/* diag_start_xudaz */
		m2m_log(M2M_LOG "mscl: bad SCALER_VER=%#x\n", mscl_ver);
		/* diag_end_xudaz */
		mscl_state = -1;
		return false;
	}
	mscl_need_clk_req = (mscl_ver == 0x04000001u || mscl_ver == 0x04000000u || mscl_ver == 0x02000100u);
	mscl_need_bus_idle = (mscl_ver == 0x02000100u);

	uint64_t carve_phys = 0;
	const char *pool_name = "mfc";

	if (hakios_mfc_carve(MSCL_DST_BUF_BYTES, &carve_phys) != 0) {
		pool_name = "scanout";
		if (hakios_scanout_carve(MSCL_DST_BUF_BYTES, &carve_phys) != 0) {
			carve_phys = 0;
		}
	}
	if (carve_phys != 0 && (carve_phys + MSCL_DST_BUF_BYTES) <= 0x100000000ULL) {
		mscl_dst_desc = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)carve_phys,
		    MSCL_DST_BUF_BYTES, kIODirectionInOut);
		mscl_dst_map = mscl_dst_desc != NULL ? mscl_dst_desc->createMappingInTask(kernel_task, 0,
		    kIOMapAnywhere | kIOMapCopybackCache) : NULL;
		if (mscl_dst_map == NULL) {
			OSSafeReleaseNULL(mscl_dst_desc);
			if (pool_name[0] == 'm') {
				hakios_mfc_uncarve(carve_phys);
			} else {
				hakios_scanout_uncarve(carve_phys);
			}
			/* diag_start_xudaz */
			m2m_log(M2M_LOG "mscl: map carved %s phys=%#llx failed\n", pool_name, carve_phys);
			/* diag_end_xudaz */
			mscl_state = -1;
			return false;
		}
		mscl_dst_kva = (uint8_t *)mscl_dst_map->getVirtualAddress();
		mscl_dst_phys = (uint32_t)carve_phys;
	} else {
		pool_name = "iobuf";
		IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIOMemoryPhysicallyContiguous | kIODirectionInOut, MSCL_DST_BUF_BYTES, 0xFFFFF000ULL);
		if (bmd == NULL || bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
			/* diag_start_xudaz */
			m2m_log(M2M_LOG "mscl: contiguous 32-bit dst DMA alloc failed (mfc/scanout/iobuf)\n");
			/* diag_end_xudaz */
			OSSafeReleaseNULL(bmd);
			mscl_state = -1;
			return false;
		}
		phys = bmd->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
		mscl_dst_kva = (uint8_t *)bmd->getBytesNoCopy();
		if (phys == 0 || (phys + MSCL_DST_BUF_BYTES) > 0x100000000ULL || seg_len < MSCL_DST_BUF_BYTES || mscl_dst_kva == NULL) {
			/* diag_start_xudaz */
			m2m_log(M2M_LOG "mscl: bad dst DMA phys=%#llx len=%llu\n", (uint64_t)phys, (uint64_t)seg_len);
			/* diag_end_xudaz */
			bmd->complete(kIODirectionInOut);
			OSSafeReleaseNULL(bmd);
			mscl_state = -1;
			return false;
		}
		mscl_dst_desc = bmd;
		mscl_dst_phys = (uint32_t)phys;
	}

	/* Optional 6 MB contiguous bounce buffer for non-contiguous BGRA sources (eliminates 20-30 ms CPU spikes). */
	uint64_t src_carve = 0;
	bool src_from_mfc = true;
	if (hakios_mfc_carve(MSCL_SRC_BUF_BYTES, &src_carve) != 0) {
		src_from_mfc = false;
		if (hakios_scanout_carve(MSCL_SRC_BUF_BYTES, &src_carve) != 0) {
			src_carve = 0;
		}
	}
	if (src_carve != 0 && (src_carve + MSCL_SRC_BUF_BYTES) <= 0x100000000ULL) {
		mscl_src_desc = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)src_carve,
		    MSCL_SRC_BUF_BYTES, kIODirectionInOut);
		mscl_src_map = mscl_src_desc != NULL ? mscl_src_desc->createMappingInTask(kernel_task, 0,
		    kIOMapAnywhere | kIOMapCopybackCache) : NULL;
		if (mscl_src_map != NULL) {
			mscl_src_kva = (uint8_t *)mscl_src_map->getVirtualAddress();
			mscl_src_phys = (uint32_t)src_carve;
		} else {
			OSSafeReleaseNULL(mscl_src_desc);
			if (src_from_mfc) {
				hakios_mfc_uncarve(src_carve);
			} else {
				hakios_scanout_uncarve(src_carve);
			}
		}
	}

	mscl_state = 1;
	/* diag_start_xudaz */
	m2m_log(M2M_LOG "mscl: HW ready ver=%#x dst_phys=%#x (%s) src_phys=%#x mmu_ctrl=%#x\n", mscl_ver, mscl_dst_phys,
	    pool_name, mscl_src_phys, mmu != NULL ? mscl_rd(mmu, 0x0000u) : 0xDEADu);
	/* diag_end_xudaz */
	return true;
}

static bool
m2m_mscl_bgra_to_420f(uint64_t src_phys, const uint8_t *src_kva, uint32_t sw, uint32_t sh, uint32_t sbpr,
    uint8_t *dy, uint32_t dybpr, uint8_t *duv, uint32_t duvbpr, uint32_t dw, uint32_t dh)
{
	uint32_t src_span_px, y_stride, uv_stride, y_bytes, uv_bytes, total_bytes;
	uint32_t h_ratio, v_ratio, ch_ratio, cv_ratio;
	unsigned int yh_f, ch_f, yv_f, cv_f;
	uint32_t cfg, status = 0;
	bool ok = false;

	if (mscl_lock == NULL || (src_phys == 0 && src_kva == NULL)) {
		return false;
	}
	if (src_phys != 0 && (src_phys + (uint64_t)sbpr * sh) > 0x100000000ULL) {
		return false;
	}
	if ((sbpr & 3u) != 0 || sw < 16 || sh < 16 || dw < 4 || dh < 4 ||
	    sw > 8192 || sh > 8192 || dw > 8192 || dh > 8192 || (dw & 1u) != 0 || (dh & 1u) != 0) {
		return false;
	}
	/* MSCL hardware single-pass scaling limits: up 8x, down 4x */
	if (sw > dw * 4u || sh > dh * 4u || dw > sw * 8u || dh > sh * 8u) {
		return false;
	}
	y_stride = (dw + 15u) & ~15u;
	uv_stride = y_stride;
	y_bytes = (y_stride * dh + 4095u) & ~4095u;
	uv_bytes = uv_stride * (dh >> 1);
	total_bytes = y_bytes + uv_bytes;
	if (total_bytes > MSCL_DST_BUF_BYTES) {
		return false;
	}

	IOLockLock(mscl_lock);
	if (!mscl_hw_init_locked()) {
		IOLockUnlock(mscl_lock);
		return false;
	}

	uint32_t hw_src_phys;
	if (src_phys != 0) {
		src_span_px = sbpr >> 2;
		if (src_span_px < sw || src_span_px > 0x3FFFu) {
			IOLockUnlock(mscl_lock);
			return false;
		}
		hw_src_phys = (uint32_t)src_phys;
	} else {
		uint32_t tight_bpr = sw * 4u;
		uint64_t copy_bytes = (uint64_t)tight_bpr * sh;
		if (mscl_src_phys == 0 || mscl_src_kva == NULL || copy_bytes > MSCL_SRC_BUF_BYTES || sw > 0x3FFFu) {
			IOLockUnlock(mscl_lock);
			return false;
		}
		if (sbpr == tight_bpr) {
			memcpy(mscl_src_kva, src_kva, (size_t)copy_bytes);
		} else {
			for (uint32_t y = 0; y < sh; y++) {
				memcpy(mscl_src_kva + (size_t)y * tight_bpr, src_kva + (size_t)y * sbpr, tight_bpr);
			}
		}
		FlushPoC_DcacheRegion((vm_offset_t)mscl_src_kva, (size_t)copy_bytes);
		src_span_px = sw;
		hw_src_phys = mscl_src_phys;
	}

	if (mscl_need_clk_req) {
		mscl_wr(mscl_regs, MSCL_CLK_REQ, 1u);
	}
	if (mscl_need_bus_idle) {
		mscl_wr(mscl_regs, MSCL_CFG, MSCL_CFG_STOP_REQ);
		(void)mscl_wait_bits(mscl_regs, MSCL_CFG, MSCL_CFG_RESET_OKAY, MSCL_CFG_RESET_OKAY, 1000);
	}
	mscl_wr(mscl_regs, MSCL_CFG, MSCL_CFG_SOFT_RST);
	cfg = mscl_rd(mscl_regs, MSCL_CFG);
	cfg |= MSCL_CFG_DRCG_EN | MSCL_CFG_BURST_RD;
	cfg &= ~(MSCL_CFG_BURST_WR | MSCL_CFG_CSC_Y_OFFSET_DST);
	mscl_wr(mscl_regs, MSCL_CFG, cfg);

	/* CSC: REC.601 Wide (Full Range 420f) */
	for (uint32_t i = 0; i < 9; i++) {
		mscl_wr(mscl_regs, MSCL_CSC_COEF00 + i * 4u, mscl_csc_r2y_601_wide[i]);
	}

	mscl_wr(mscl_regs, MSCL_SRC_CFG, MSCL_FMT_ARGB8888);
	mscl_wr(mscl_regs, MSCL_DST_CFG, MSCL_FMT_YCBCR420_2P);

	mscl_wr(mscl_regs, MSCL_SRC_SPAN, src_span_px);
	mscl_wr(mscl_regs, MSCL_DST_SPAN, (uv_stride << 16) | y_stride);

	h_ratio = (uint32_t)(((uint64_t)sw << 20) / dw);
	v_ratio = (uint32_t)(((uint64_t)sh << 20) / dh);
	ch_ratio = h_ratio * 2u; /* 4:4:4 RGB -> 4:2:0 NV12 chroma downscale */
	cv_ratio = v_ratio * 2u;

	mscl_wr(mscl_regs, MSCL_H_RATIO, h_ratio);
	mscl_wr(mscl_regs, MSCL_V_RATIO, v_ratio);

	yh_f = mscl_filter_idx(h_ratio);
	ch_f = mscl_filter_idx(ch_ratio);
	yv_f = mscl_filter_idx(v_ratio);
	cv_f = mscl_filter_idx(cv_ratio);

	for (uint32_t p = 0; p < 9; p++) {
		mscl_wr(mscl_regs, MSCL_YHCOEF + p * 16u + 0u,  mscl_coef_8t[yh_f][p][3]);
		mscl_wr(mscl_regs, MSCL_YHCOEF + p * 16u + 4u,  mscl_coef_8t[yh_f][p][2]);
		mscl_wr(mscl_regs, MSCL_YHCOEF + p * 16u + 8u,  mscl_coef_8t[yh_f][p][1]);
		mscl_wr(mscl_regs, MSCL_YHCOEF + p * 16u + 12u, mscl_coef_8t[yh_f][p][0]);
		mscl_wr(mscl_regs, MSCL_CHCOEF + p * 16u + 0u,  mscl_coef_8t[ch_f][p][3]);
		mscl_wr(mscl_regs, MSCL_CHCOEF + p * 16u + 4u,  mscl_coef_8t[ch_f][p][2]);
		mscl_wr(mscl_regs, MSCL_CHCOEF + p * 16u + 8u,  mscl_coef_8t[ch_f][p][1]);
		mscl_wr(mscl_regs, MSCL_CHCOEF + p * 16u + 12u, mscl_coef_8t[ch_f][p][0]);
		mscl_wr(mscl_regs, MSCL_YVCOEF + p * 8u + 0u,   mscl_coef_4t[yv_f][p][1]);
		mscl_wr(mscl_regs, MSCL_YVCOEF + p * 8u + 4u,   mscl_coef_4t[yv_f][p][0]);
		mscl_wr(mscl_regs, MSCL_CVCOEF + p * 8u + 0u,   mscl_coef_4t[cv_f][p][1]);
		mscl_wr(mscl_regs, MSCL_CVCOEF + p * 8u + 4u,   mscl_coef_4t[cv_f][p][0]);
	}

	mscl_wr(mscl_regs, MSCL_SRC_Y_POS, 0u);
	mscl_wr(mscl_regs, MSCL_SRC_C_POS, 0u);
	mscl_wr(mscl_regs, MSCL_SRC_WH, MSCL_WH(sw, sh));
	mscl_wr(mscl_regs, MSCL_DST_POS, 0u);
	mscl_wr(mscl_regs, MSCL_DST_WH, MSCL_WH(dw, dh));

	mscl_wr(mscl_regs, MSCL_SRC_YH_INIT_PHASE, 0u);
	mscl_wr(mscl_regs, MSCL_SRC_YV_INIT_PHASE, 0u);
	mscl_wr(mscl_regs, MSCL_SRC_CH_INIT_PHASE, 0u);
	mscl_wr(mscl_regs, MSCL_SRC_CV_INIT_PHASE, 0u);

	mscl_wr(mscl_regs, MSCL_SRC_Y_BASE, hw_src_phys);
	mscl_wr(mscl_regs, MSCL_SRC_CB_BASE, 0u);
	mscl_wr(mscl_regs, MSCL_SRC_CR_BASE, 0u);
	mscl_wr(mscl_regs, MSCL_DST_Y_BASE, mscl_dst_phys);
	mscl_wr(mscl_regs, MSCL_DST_CB_BASE, mscl_dst_phys + y_bytes);
	mscl_wr(mscl_regs, MSCL_DST_CR_BASE, 0u);

	mscl_wr(mscl_regs, MSCL_DITH_CFG, 0u);
	mscl_wr(mscl_regs, MSCL_ROT_CFG, 0u);
	mscl_wr(mscl_regs, MSCL_INT_STATUS, 0xFFFFFFFFu);
	mscl_wr(mscl_regs, MSCL_INT_EN, MSCL_INT_EN_FRAME_END);

	cfg = mscl_rd(mscl_regs, MSCL_CFG);
	cfg |= MSCL_CFG_START_CMD | MSCL_CFG_CORE_BYP_EN | MSCL_CFG_SRAM_CG_EN;
	mscl_wr(mscl_regs, MSCL_CFG, cfg);

	for (uint32_t i = 0; i < 300; i++) {
		status = mscl_rd(mscl_regs, MSCL_INT_STATUS);
		if (status != 0u) {
			break;
		}
		IODelay(5);
	}
	if (status == 0u) {
		for (uint32_t i = 0; i < 48; i++) {
			IOSleep(1);
			status = mscl_rd(mscl_regs, MSCL_INT_STATUS);
			if (status != 0u) {
				break;
			}
		}
	}
	mscl_wr(mscl_regs, MSCL_INT_STATUS, status);
	if (mscl_need_clk_req) {
		mscl_wr(mscl_regs, MSCL_CLK_REQ, 0u);
	}

	if (status == MSCL_INT_STATUS_FRAME_END) {
		FlushPoC_DcacheRegion((vm_offset_t)mscl_dst_kva, total_bytes);
		const uint8_t *sy = mscl_dst_kva;
		const uint8_t *suv = mscl_dst_kva + y_bytes;
		if (dybpr == y_stride) {
			memcpy(dy, sy, (size_t)y_stride * dh);
		} else {
			for (uint32_t y = 0; y < dh; y++) {
				memcpy(dy + (size_t)y * dybpr, sy + (size_t)y * y_stride, dw);
			}
		}
		uint32_t ch = dh >> 1;
		if (duvbpr == uv_stride) {
			memcpy(duv, suv, (size_t)uv_stride * ch);
		} else {
			for (uint32_t y = 0; y < ch; y++) {
				memcpy(duv + (size_t)y * duvbpr, suv + (size_t)y * uv_stride, dw);
			}
		}
		ok = true;
	} else {
		/* diag_start_xudaz */
		static uint32_t err_cnt;
		if (++err_cnt <= 8) {
			m2m_log(M2M_LOG "mscl: HW run failed status=%#x (%ux%u bpr=%u -> %ux%u), fallback CPU\n",
			    status, sw, sh, sbpr, dw, dh);
		}
		/* diag_end_xudaz */
		if (status == 0u) {
			mscl_wr(mscl_regs, MSCL_CFG, MSCL_CFG_SOFT_RST);
		}
	}
	IOLockUnlock(mscl_lock);
	return ok;
}
#endif /* EXYNOS_MSCL_PA */

/*
 * BGRA (one plane, 8-bit sRGB) into 420f (two planes, full-range Y'CbCr 4:2:0, BT.601 matrix), whole source surface
 * into the whole destination, nearest neighbour; each 2x2 destination block shares one Cb Cr pair (the mean of its
 * four samples). Enough for the mirror scale; a bilinear/box filter can replace it later behind the same call.
 */
static bool
m2m_bgra_to_420f(const uint8_t * spix, uint32_t sw, uint32_t sh, uint32_t sbpr,
    uint8_t * dy, uint32_t dybpr, uint8_t * duv, uint32_t duvbpr, uint32_t dw, uint32_t dh)
{
	uint64_t xstep;

	if (sw == 0 || sh == 0 || dw == 0 || dh == 0) {
		return false;
	}
	xstep = ((uint64_t) sw << 16) / dw;
	for (uint32_t y = 0; y < dh; y += 2) {
		uint32_t y1 = (y + 1 < dh) ? y + 1 : y;
		uint32_t sy0 = (uint32_t)(((uint64_t) y * sh) / dh);
		uint32_t sy1 = (uint32_t)(((uint64_t) y1 * sh) / dh);
		uint64_t xf = 0;
		uint8_t * yrow0 = dy + (size_t) y * dybpr;
		uint8_t * yrow1 = dy + (size_t) y1 * dybpr;
		uint8_t * crow = duv + (size_t)(y >> 1) * duvbpr;

		if (sy0 >= sh) {
			sy0 = sh - 1;
		}
		if (sy1 >= sh) {
			sy1 = sh - 1;
		}
		for (uint32_t x = 0; x < dw; x += 2) {
			uint32_t xs[2];
			uint8_t ys[4];
			int sr = 0, sg = 0, sb = 0;
			int r, g, b, cb, cr;
			const uint8_t * p;

			for (int k = 0; k < 2; k++) {
				uint32_t sx = (uint32_t)(xf >> 16);
				xf += xstep;
				if (sx >= sw) {
					sx = sw - 1;
				}
				xs[k] = sx;
			}
			p = spix + (size_t) sy0 * sbpr + (size_t) xs[0] * 4;
			b = p[0]; g = p[1]; r = p[2];
			ys[0] = m2m_clamp8((77 * r + 150 * g + 29 * b + 128) >> 8);
			sr += r; sg += g; sb += b;

			p = spix + (size_t) sy0 * sbpr + (size_t) xs[1] * 4;
			b = p[0]; g = p[1]; r = p[2];
			ys[1] = m2m_clamp8((77 * r + 150 * g + 29 * b + 128) >> 8);
			sr += r; sg += g; sb += b;

			p = spix + (size_t) sy1 * sbpr + (size_t) xs[0] * 4;
			b = p[0]; g = p[1]; r = p[2];
			ys[2] = m2m_clamp8((77 * r + 150 * g + 29 * b + 128) >> 8);
			sr += r; sg += g; sb += b;

			p = spix + (size_t) sy1 * sbpr + (size_t) xs[1] * 4;
			b = p[0]; g = p[1]; r = p[2];
			ys[3] = m2m_clamp8((77 * r + 150 * g + 29 * b + 128) >> 8);
			sr += r; sg += g; sb += b;

			yrow0[x] = ys[0];
			if (x + 1 < dw) {
				yrow0[x + 1] = ys[1];
			}
			if (y + 1 < dh) {
				yrow1[x] = ys[2];
				if (x + 1 < dw) {
					yrow1[x + 1] = ys[3];
				}
			}
			sr >>= 2; sg >>= 2; sb >>= 2;
			cb = ((-43 * sr - 85 * sg + 128 * sb + 128) >> 8) + 128;
			cr = ((128 * sr - 107 * sg - 21 * sb + 128) >> 8) + 128;
			crow[(x >> 1) * 2] = m2m_clamp8(cb);
			crow[(x >> 1) * 2 + 1] = m2m_clamp8(cr);
		}
	}
	return true;
}

static IOReturn
m2m_refuse(uint32_t n, const char * why, uint64_t value)
{
	uint32_t r = OSIncrementAtomic((volatile SInt32 *)&m2m_refusals) + 1;

	/* diag_start_xudaz */
	if (r <= 20 || (n % 120) <= 1 || (r % 1000) == 0) {
		m2m_log(M2M_LOG "transfer %u refused: %s (%#llx); %u refused so far\n", n, why, value, r);
	}
	/* diag_end_xudaz */
	return kIOReturnUnsupported;
}

class AppleM2ScalerCSCDriver : public IOService {
	OSDeclareDefaultStructors(AppleM2ScalerCSCDriver);

public:
	bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleM2ScalerCSCDriver, IOService);

bool
AppleM2ScalerCSCDriver::start(IOService * provider)
{
	uint32_t on = 1;

	(void)PE_parse_boot_argn("m2m", &on, sizeof(on));
	if (on == 0) {
		static bool said;
		if (!said) {
			said = true;
			IOLog(M2M_LOG "m2m=0: no memory-to-memory scaler published\n");
		}
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
#ifdef EXYNOS_MSCL_PA
	if (mscl_lock == NULL) {
		mscl_lock = IOLockAlloc();
	}
#endif
	setProperty(kIOUserClientClassKey, "HakiosM2MScalerUserClient");
	registerService();
	IOLog(M2M_LOG "AppleM2ScalerCSCDriver registered (MiniIOSurface, Exynos MSCL HW + CPU fallback BGRA -> 420f)\n");
	return true;
}

class HakiosM2MScalerUserClient : public IOUserClient {
	OSDeclareDefaultStructors(HakiosM2MScalerUserClient);

	uint32_t fID;
	uint32_t fTransfers;
	uint8_t  fProperty[0x18];

	IOReturn transform(IOExternalMethodArguments * args);

public:
	bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args, IOExternalMethodDispatch * dispatch,
	    OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosM2MScalerUserClient, IOUserClient);

bool
HakiosM2MScalerUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (type != 0 || !IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fID = OSIncrementAtomic((volatile SInt32 *)&m2m_clients) + 1;
	bzero(fProperty, sizeof(fProperty));
	fTransfers = 0;
	if (fID <= 32) {
		IOLog(M2M_LOG "client %u opened (pid %d)\n", fID, proc_selfpid());
	}
	return true;
}

IOReturn
HakiosM2MScalerUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosM2MScalerUserClient::registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon)
{
	(void) port; (void) type; (void) refCon;
	return kIOReturnSuccess;
}

IOReturn
HakiosM2MScalerUserClient::transform(IOExternalMethodArguments * args)
{
	const uint8_t * t = (const uint8_t *) args->structureInput;
	size_t tsize = args->structureInputSize;
	IOMemoryMap * map = NULL;
	MiniIOSurface * src = NULL, * dst = NULL;
	uint32_t n = OSIncrementAtomic((volatile SInt32 *)&m2m_transfers) + 1;
	IOReturn ret = kIOReturnSuccess;
	uint32_t src_id, dst_id;
	uint64_t bits;
	if (t == NULL && args->structureInputDescriptor != NULL) {
		map = args->structureInputDescriptor->map(kIOMapReadOnly);
		if (map != NULL) {
			t = (const uint8_t *) map->getVirtualAddress();
			tsize = map->getLength();
		}
	}
	if (t == NULL || tsize < M2M_REQ_SIZE) {
		ret = m2m_refuse(n, "struct size", (uint64_t) tsize);
		goto out;
	}
	src_id = m2m_get32(t, 0x00);
	dst_id = m2m_get32(t, 0x04);
	bits = m2m_get64(t, 0x20);
	/* The synchronous path of iOS 16.5's IOSurfaceAccelerator also fills the completion structure at 0x08
	 * with a non-zero pointer (seen from CA's mirror scale); the transfer is completed synchronously here
	 * and the callback is not used. */
	if ((bits & 0x1fULL) != 0) {
		ret = m2m_refuse(n, "a Transform (flip/rotate)", bits & 0x1fULL);
		goto out;
	}
	src = MiniIOSurfaceCopy(src_id);
	dst = MiniIOSurfaceCopy(dst_id);
	if (src == NULL || dst == NULL) {
		ret = m2m_refuse(n, "no such surface", ((uint64_t) src_id << 32) | dst_id);
		goto out;
	}
	if (src->info.pixelFormat != M2M_FMT_BGRA || dst->info.pixelFormat != M2M_FMT_420F ||
	    src->info.planeCount > 1 || dst->info.planeCount != 2 ||
	    src->info.width == 0 || src->info.height == 0 || dst->info.width == 0 || dst->info.height == 0) {
		ret = m2m_refuse(n, "a format or plane layout (this build: BGRA -> 420f)",
		    ((uint64_t) src->info.pixelFormat << 32) | dst->info.pixelFormat);
		goto out;
	}
	{
		const uint8_t * spix;
		uint8_t * dbase, * dy, * duv;
		uint32_t sbpr, dybpr, duvbpr, dw = dst->info.width, dh = dst->info.height;
		uint32_t mine = ++fTransfers;
		uint64_t t0, t1, ns = 0;
		bool used_hw = false;

		(void) MiniIOSurfaceDrawn(src, 30);
		sbpr = src->info.planeCount > 0 ? src->planes[0].bytesPerRow : src->info.bytesPerRow;
		dbase = dst->kpixels + dst->info.offset;
		dy = dbase + dst->planes[0].offset;
		duv = dbase + dst->planes[1].offset;
		dybpr = dst->planes[0].bytesPerRow;
		duvbpr = dst->planes[1].bytesPerRow;
		if (dybpr < dw || duvbpr < (((dw + 1) / 2) * 2) || dst->planes[0].height < dh ||
		    dst->planes[1].height < (dh + 1) / 2) {
			ret = m2m_refuse(n, "destination planes too small", ((uint64_t) dybpr << 32) | duvbpr);
			goto out;
		}
		t0 = mach_absolute_time();
		const char *mode = "CPU";
#ifdef EXYNOS_MSCL_PA
		if (src->scanPhys != 0) {
			uint64_t src_pa = src->scanPhys + src->info.offset +
			    (src->info.planeCount > 0 ? src->planes[0].offset : 0);
			used_hw = m2m_mscl_bgra_to_420f(src_pa, NULL, src->info.width, src->info.height, sbpr,
			    dy, dybpr, duv, duvbpr, dw, dh);
			if (used_hw) {
				mode = "MSCL-HW";
			}
		} else {
			MiniIOSurfaceSyncRead(src);
			spix = src->readPixels() + (src->info.planeCount > 0 ? src->planes[0].offset : 0);
			used_hw = m2m_mscl_bgra_to_420f(0, spix, src->info.width, src->info.height, sbpr,
			    dy, dybpr, duv, duvbpr, dw, dh);
			if (used_hw) {
				mode = "MSCL-HW-CP";
			}
		}
#endif
		if (!used_hw) {
			MiniIOSurfaceSyncRead(src);
			spix = src->readPixels() + (src->info.planeCount > 0 ? src->planes[0].offset : 0);
			if (!m2m_bgra_to_420f(spix, src->info.width, src->info.height, sbpr, dy, dybpr, duv, duvbpr, dw, dh)) {
				ret = m2m_refuse(n, "bad dimensions", ((uint64_t) src->info.width << 32) | src->info.height);
				goto out;
			}
		}
		MiniIOSurfaceWritten(dst);
		t1 = mach_absolute_time();
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		/* diag_start_xudaz */
		if (mine <= 3 || (mine % 120) == 1 || mode[0] == 'C' || (mode[7] == '-' && ns > 5000000ULL)) {
			m2m_log(M2M_LOG "transfer %u (%s): %ux%u -> %ux%u in %llu us\n",
			    n, mode, src->info.width, src->info.height, dw, dh, ns / 1000);
		}
		/* diag_end_xudaz */
	}
out:
	/* MiniIOSurfaceCopy() is paired with MiniIOSurfaceDrop(), not an OSObject release: the surface table owns the
	 * object and holders counts the copies; releasing the object here frees it while the table still points at it. */
	MiniIOSurfaceDrop(src);
	MiniIOSurfaceDrop(dst);
	OSSafeReleaseNULL(map);
	return ret;
}

IOReturn
HakiosM2MScalerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	(void) dispatch; (void) target; (void) reference;
	switch (selector) {
	case kM2MSelTransform:
		return transform(args);
	case kM2MSelAbortTransfers:
	case kM2MSelAbortCaptures:
		return kIOReturnSuccess;
	case kM2MSelGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		args->scalarOutput[0] = fID;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	case kM2MSelSetProperty:
		if (args->structureInput == NULL || args->structureInputSize != sizeof(fProperty)) {
			return kIOReturnBadArgument;
		}
		memcpy(fProperty, args->structureInput, sizeof(fProperty));
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

extern "C" void
hakios_m2m_publish(IOService * provider)
{
	AppleM2ScalerCSCDriver * svc;

	if (provider == NULL) {
		return;
	}
	svc = OSTypeAlloc(AppleM2ScalerCSCDriver);
	if (svc == NULL) {
		return;
	}
	if (!svc->init()) {
		svc->release();
		return;
	}
	if (!svc->attach(provider)) {
		svc->release();
		return;
	}
	if (!svc->start(provider)) {
		svc->detach(provider);
		svc->release();
		return;
	}
	svc->release();
}
#endif /* !SWEET */
