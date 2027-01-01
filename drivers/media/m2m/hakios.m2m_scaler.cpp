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
#include <string.h>
#include <sys/systm.h>
#include <libkern/OSAtomic.h>
#include "hakios.m2m_core.h"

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

	/* diag_start_xudaz */
	m2m_log(M2M_LOG "start: this=%p provider=%p\n", this, provider);
	/* diag_end_xudaz */
	(void)PE_parse_boot_argn("m2m", &on, sizeof(on));
	/* diag_start_xudaz */
	m2m_log(M2M_LOG "start: m2m on=%u\n", on);
	/* diag_end_xudaz */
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
	setProperty(kIOUserClientClassKey, "HakiosM2MScalerUserClient");
	registerService();
	/* diag_start_xudaz */
	m2m_log(M2M_LOG "start: registered, user client class set\n");
	/* diag_end_xudaz */
	IOLog(M2M_LOG "AppleM2ScalerCSCDriver registered (MiniIOSurface, CPU BGRA -> 420f)\n");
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
	/* diag_start_xudaz */
	m2m_log(M2M_LOG "client init: type=%u task=%p\n", type, (void *) owningTask);
	/* diag_end_xudaz */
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
	/* diag_start_xudaz */
	m2m_log(M2M_LOG "client %u close (pid %d)\n", fID, proc_selfpid());
	/* diag_end_xudaz */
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
	uint64_t cb, bits;
	/* diag_start_xudaz */
	bool verbose = (n <= 12) || ((n % 120) == 1);

	if (verbose) {
		m2m_log(M2M_LOG "transform %u enter: in=%p size=%zu desc=%p\n", n, args->structureInput,
		    args->structureInputSize, args->structureInputDescriptor);
	}
	/* diag_end_xudaz */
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
	cb = m2m_get64(t, 0x08);
	bits = m2m_get64(t, 0x20);
	/* diag_start_xudaz */
	if (verbose) {
		m2m_log(M2M_LOG "transform %u args: src=%u dst=%u cb=%#llx bits=%#llx tsize=%zu\n",
		    n, src_id, dst_id, cb, bits, tsize);
	}
	/* diag_end_xudaz */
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
	/* diag_start_xudaz */
	if (verbose) {
		m2m_log(M2M_LOG "transform %u: src %u fmt=%#x %ux%u pc=%u bpr=%u; dst %u fmt=%#x %ux%u pc=%u p0bpr=%u p1bpr=%u\n",
		    n, src_id, src->info.pixelFormat, src->info.width, src->info.height, src->info.planeCount,
		    src->info.planeCount > 0 ? src->planes[0].bytesPerRow : src->info.bytesPerRow, dst_id,
		    dst->info.pixelFormat, dst->info.width, dst->info.height, dst->info.planeCount,
		    dst->info.planeCount > 0 ? dst->planes[0].bytesPerRow : 0,
		    dst->info.planeCount > 1 ? dst->planes[1].bytesPerRow : 0);
	}
	/* diag_end_xudaz */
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

		(void) MiniIOSurfaceDrawn(src, 30);
		MiniIOSurfaceSyncRead(src);
		spix = src->readPixels() + (src->info.planeCount > 0 ? src->planes[0].offset : 0);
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
		/* diag_start_xudaz */
		if (verbose) {
			m2m_log(M2M_LOG "transform %u: convert spix=%p sbpr=%u dy=%p dybpr=%u duv=%p duvbpr=%u dw=%u dh=%u\n",
			    n, spix, sbpr, dy, dybpr, duv, duvbpr, dw, dh);
		}
		/* diag_end_xudaz */
		t0 = mach_absolute_time();
		if (!m2m_bgra_to_420f(spix, src->info.width, src->info.height, sbpr, dy, dybpr, duv, duvbpr, dw, dh)) {
			ret = m2m_refuse(n, "bad dimensions", ((uint64_t) src->info.width << 32) | src->info.height);
			goto out;
		}
		MiniIOSurfaceWritten(dst);
		/* diag_start_xudaz */
		if (verbose) {
			m2m_log(M2M_LOG "transform %u: converted, flushing dst\n", n);
		}
		/* diag_end_xudaz */
		if (dst->memory != NULL) {
			(void) dst->memory->performOperation(kIOMemoryIncoherentIOStore, 0, dst->memory->getLength());
		}
		t1 = mach_absolute_time();
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		/* diag_start_xudaz */
		if (mine <= 12 || (mine % 120) == 1 || n == 30) {
			m2m_log(M2M_LOG "transfer %u (client %u, pid %d): surface %u BGRA %ux%u -> surface %u 420f %ux%u: done in %llu us\n",
			    n, fID, proc_selfpid(), src_id, src->info.width, src->info.height, dst_id, dw, dh, ns / 1000);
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
	/* diag_start_xudaz */
	{
		static uint32_t emn;

		emn++;
		if (emn <= 12 || (emn % 120) == 1) {
			m2m_log(M2M_LOG "client %u externalMethod sel=%u in=%p inSize=%zu desc=%p outCnt=%lu\n", fID,
			    selector, args->structureInput, args->structureInputSize, args->structureInputDescriptor,
			    (unsigned long) args->scalarOutputCount);
		}
	}
	/* diag_end_xudaz */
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

	/* diag_start_xudaz */
	m2m_log(M2M_LOG "publish: provider=%p\n", provider);
	/* diag_end_xudaz */
	if (provider == NULL) {
		return;
	}
	svc = OSTypeAlloc(AppleM2ScalerCSCDriver);
	/* diag_start_xudaz */
	m2m_log(M2M_LOG "publish: svc=%p\n", svc);
	/* diag_end_xudaz */
	if (svc == NULL) {
		return;
	}
	if (!svc->init()) {
		/* diag_start_xudaz */
		m2m_log(M2M_LOG "publish: init failed\n");
		/* diag_end_xudaz */
		svc->release();
		return;
	}
	if (!svc->attach(provider)) {
		/* diag_start_xudaz */
		m2m_log(M2M_LOG "publish: attach failed\n");
		/* diag_end_xudaz */
		svc->release();
		return;
	}
	if (!svc->start(provider)) {
		/* diag_start_xudaz */
		m2m_log(M2M_LOG "publish: start failed\n");
		/* diag_end_xudaz */
		svc->detach(provider);
		svc->release();
		return;
	}
	svc->release();
}
#endif /* !SWEET */
