/*
 * HakiosMali: the Galaxy S9's Mali-G72 for programs to draw with.
 *
 * Where it comes from: HakiOS's RedwoodMali, the same service for the Infinix Hot 20's Mali-G52,
 * kernel/iokit/Kernel/RedwoodMali.cpp of github.com/oosexgang/hakios-mt6768 at commit 93ea250 (Apple Public Source
 * License 2.0, as every file of that repository's kernel/ is), renamed: RedwoodMali to HakiosMali, its user client
 * HakiosMaliUserClient, redwood_mali_* to hakios_mali_*, its own requests' names kRedwood* to kHakiosMali* (their numbers
 * and structures are the same: a program built for RedwoodMali needs only the service's new name). Nothing in it is
 * the X6826B's: it changes with the GPU only in what drivers/gpu/mali/hakios.mali.c answers it.
 *
 * drivers/gpu/mali/hakios.mali.c brings the GPU up (boot-arg mali=N) and, at its last step, once a job has run through the
 * GPU's page tables, starts this service. A program that opens it speaks the interface of Linux's panfrost DRM driver,
 * the one Mesa's panfrost knows: every request is a call of the user client with the request's number as the selector
 * and its structure passed in and back -- as HakiosGPU (hakios.gpu.cpp) does it for the POCO's Adreno and freedreno.
 * What Linux does with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is: parameters, buffers (made, entered into the GPU's address space, told their address, mapped, given
 * back), and job chains, queued and run one at a time by a thread of hakios.mali.c's, with a number to wait for. A
 * buffer is wired kernel memory, zero when made and write-combined, so what the program writes goes to memory where the
 * GPU, which does not look into the processors' caches here, reads it. Requests 0x79 to 0x7f are ours: a surface's
 * pixels written by the client's GPU work (its seed changed), a range of a buffer's lines cleaned and invalidated, pages
 * of the program's own as a buffer, an IOSurface's memory as a buffer, the job a surface is drawn by, a wait for a job by
 * its number, and a test's pixels shown. Not here yet: an address space for each program, interrupts, buffers shared between programs as file descriptors.
 *
 * Who may open it: whoever asks, as HakiosGPU. The window server's process, backboardd, does not run as root (PixOS
 * found that out on another phone), so nothing here asks for root.
 *
 * The display waits for a surface's pixels before it shows them (MiniIOSurfaceDrawn(), the display's driver): for one
 * the Mali draws into that is HakiosMaliDrawn() here, which waits for the surface's job (`maliSeq`, MiniIOSurface.h).
 * The original's common tree had that wait in MiniIOSurfaceDrawn() itself; this tree's is the Adreno's
 * (hakios.gpu.cpp), or drivers/core/hakios.stubs.cpp's without it, and both ask this one.
 *
 * Status: written and built into the S9's kernel (CONFIG_HAKIOS_MALI); not yet run on the phone.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
extern "C" void hakios_sb_anim_pulse(void); /* osfmk/kern/sched_prim.c (gl1371) */
#include <mach/vm_param.h>
#include <sys/systm.h>

#include "MiniIOSurface.h"
#include <pexpert/pexpert.h>

extern "C" void hakios_keep(const char * format, ...) __printflike(1, 2);
/* (gl1272) the serial-log interface (sys/hakios.log.h: say is hakios_say); printf here does not reach the
 * serial console, which is why gl1271's mali perf lines never appeared in the log. */
extern "C" int hakios_say(const char * format, ...) __printflike(1, 2);

extern "C" {
/* drivers/gpu/mali/hakios.mali.c (declared in bsd/sys/hakios.input.h, which is not seen from here) */
bool hakios_mali_ready(void);
bool hakios_mali_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_mali_address(uint64_t size, bool executable);
bool hakios_mali_map(uint64_t gpu, uint64_t phys);
bool hakios_mali_map_read_only(uint64_t gpu, uint64_t phys);
bool hakios_mali_map_pages(uint64_t gpu, const uint64_t *phys, uint32_t count, bool writable);
void hakios_mali_mapped(void);
void hakios_mali_unmap(uint64_t gpu, uint64_t size);
bool hakios_mali_unmap_later(uint64_t gpu, uint64_t size, uint64_t seq, void *cookie, void (*release)(void *cookie));
uint32_t hakios_mali_submit(uint64_t chain, bool fragment);
uint64_t hakios_mali_enqueue_for(uint64_t chain, bool fragment, uint32_t owner);
struct mali_batch_item {
	uint64_t jc;
	uint32_t requirements;
	uint32_t pad;
};
uint64_t hakios_mali_enqueue_batch(const struct mali_batch_item *items, uint32_t count, uint32_t owner);
void hakios_mali_room(void);
void hakios_mali_room_for(uint32_t count);
bool hakios_mali_refused(uint32_t owner);
void hakios_mali_forget(uint32_t owner);
bool hakios_mali_wait(uint64_t seq, uint64_t timeout_ns);

void HakiosMaliStart(void);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);      /* osfmk/arm64/caches_asm.s */
vm_offset_t phystokv(uint64_t pa);                              /* osfmk/arm64/pmap: the kernel's alias of RAM */
boolean_t pmap_valid_address(uint64_t addr);                    /* memory the kernel manages */

/* what programs have done with the GPU so far, for drivers/gpu/mali/hakios.mali.c to repeat in the log */
uint32_t gMaliClients, gMaliBuffers, gMaliSubmits, gMaliFailed, gMaliShown;
}

/* Linux's include/uapi/drm/panfrost_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kPanfrostSubmit         = 0x40,
	kPanfrostWaitBO         = 0x41,
	kPanfrostCreateBO       = 0x42,
	kPanfrostMmapBO         = 0x43,
	kPanfrostGetParam       = 0x44,
	kPanfrostGetBOOffset    = 0x45,
	kPanfrostMadvise        = 0x48,
	kHakiosMaliSubmitMany   = 0x78,         /* (gl1328) batch submit multiple chains in one request (struct mali_submit_many) */
	kHakiosMaliWritten      = 0x79,         /* ours: a surface's pixels written by work the client submitted (struct mali_written) */
	kHakiosMaliSync         = 0x7a,         /* ours: a range of a buffer's lines cleaned and invalidated (struct mali_sync) */
	kHakiosMaliUserMemory   = 0x7b,         /* ours: pages of the caller's own as a buffer, as HakiosGPU's 0x7d (struct mali_user_memory) */
	kHakiosMaliSurfaceSeq   = 0x7c,         /* ours: a surface's last job, or "drawing, not yet sent" (struct mali_surface_seq) */
	kHakiosMaliWait         = 0x7d,         /* ours: wait for a job by its number (struct mali_wait) */
	kHakiosMaliSurface      = 0x7e,         /* ours, as HakiosGPU's: an IOSurface's memory as a buffer */
	kHakiosMaliShow         = 0x7f,         /* ours, as HakiosGPU's: a test's pixels onto the panel */
};

struct mali_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kMaliDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
#define kMaliDescribe           0xffffffffu

/* kHakiosMaliUserMemory: as tools/mesa/hakios-drm's hakios_drm_user_memory() passes it (HakiosGPU's struct hakios_user_memory) */
struct mali_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;                         /* back: kMaliUserReadOnly */
};
#define kMaliUserReadOnly       1u              /* pages the client may only read, which the GPU may only read too */
#define kMaliBufferReadOnly     (1u << 31)      /* newBuffer(): mapped for the GPU to read only (not Linux's PANFROST_BO_*) */

/* kHakiosMaliSync: as tools/mesa/hakios-drm's hakios_drm_sync() passes it; bytes offset to offset + size of buffer `handle` */
struct mali_sync {
	uint32_t handle;
	uint32_t flags;                         /* kMaliSyncWhole / kMaliSyncNext, or 0 for the range above */
	uint64_t offset, size;
};
/* (gl1316) The Metal frontend cleans a cached buffer at most once per commit, not at every one of the
 * fifty-odd jobs a frame sends. kMaliSyncNext moves the client's sync epoch on (one ioctl per commit);
 * kMaliSyncWhole cleans and invalidates the whole BO and marks it as cleaned for the current epoch;
 * submit() then skips its own clean for a BO marked in the current epoch and still cleans every other
 * cached BO at every submission (a client that never sends these keeps the old behaviour). A mark from
 * an older epoch is not trusted: the buffer may have been written since, so submit cleans it again. */
#define kMaliSyncWhole          (1u << 0)
#define kMaliSyncNext           (1u << 1)

/*
 * kHakiosMaliWritten: work the client submitted writes the pixels of the surface of buffer `handle` (tools/mesa/hakios-drm's
 * hakios_drm_surface_written(), which the Metal frontend calls once the work is queued): the surface's seed changes, as at a
 * device's write (MiniIOSurfaceWritten()), so another process that keeps what it made of the pixels makes it again.
 */
struct mali_written {
	uint32_t handle;
	uint32_t surface;                       /* the surface's ID, which the buffer must be of */
};

/*
 * Submissions (kPanfrostSubmit): a handle of bo_handles with kMaliSubmitWritten set names a buffer the job chain writes
 * (tools/mesa/panfrost-written-bos.patch: Mesa's panfrost knows which), and a surface's seed then changes once the chain is
 * queued. A client sees whether the kernel takes the bit as parameter kMaliParamWrittenHandles (1).
 */
#define kMaliSubmitWritten      (1u << 31)
#define kMaliParamWrittenHandles 0x7900u
/*
 * A handle with kMaliSubmitSampled set names a buffer the job chain may only read (PanVK names every IOSurface it imported
 * so: tools/mesa/panvk/panvk-sampled-surfaces.patch): a surface's lines are cleaned before the job by its seed, as for
 * any buffer named, and the buffer is kept until the job is done, but the display does not wait for the job to show the
 * surface (maliSeq is a writer's). Parameter kMaliParamSampledHandles (1) says the kernel takes the bit.
 */
#define kMaliSubmitSampled      (1u << 30)
#define kMaliParamSampledHandles 0x7901u
#define kMaliSubmitFlags        (kMaliSubmitWritten | kMaliSubmitSampled)

/* kHakiosMaliWait: job `seq` (what kPanfrostSubmit gave back in `jc`) done within timeout_ns, or kIOReturnTimeout */
struct mali_wait {
	uint64_t seq;
	int64_t timeout_ns;
};

/* kHakiosMaliSurfaceSeq: the job after which the surface is drawn (HakiosMaliDrawn), or MALI_SEQ_PENDING while the
 * Metal driver's thread has its frame still to send */
struct mali_surface_seq {
	uint32_t surface, pad;
	uint64_t seq;
};
#define MALI_SEQ_PENDING        (~0ull)

struct mali_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

struct drm_gem_close {
	uint32_t handle, pad;
};

struct drm_panfrost_submit {
	uint64_t jc;
	uint64_t in_syncs;
	uint32_t in_sync_count;
	uint32_t out_sync;
	uint64_t bo_handles;
	uint32_t bo_handle_count;
	uint32_t requirements;
};
#define PANFROST_JD_REQ_FS      (1u << 0)

struct mali_submit_many {
	uint64_t chains;                        /* user pointer to struct mali_batch_item[chain_count] */
	uint32_t chain_count;
	uint32_t handle_count;
	uint64_t handles;                       /* user pointer to deduplicated uint32_t[handle_count] */
	uint64_t out_seq;                       /* back: last queued job seq */
};

struct drm_panfrost_wait_bo {
	uint32_t handle, pad;
	int64_t timeout_ns;
};

struct drm_panfrost_create_bo {
	uint32_t size, flags, handle, pad;
	uint64_t offset;
};
/* its flags: NOEXEC, no code is run from it (its addresses may then cross a 16 MB line); HEAP, the tiler's heap, which
 * Linux grows on a fault and which is made whole here (Mesa's is 128 MB). Both taken from Mesa as 1.1 of the interface
 * has them. */
#define PANFROST_BO_NOEXEC      (1u << 0)
#define PANFROST_BO_HEAP        (1u << 1)

struct drm_panfrost_mmap_bo {
	uint32_t handle, flags;
	uint64_t offset;
};

struct drm_panfrost_get_param {
	uint32_t param, pad;
	uint64_t value;
};

struct drm_panfrost_get_bo_offset {
	uint32_t handle, pad;
	uint64_t offset;
};

struct drm_panfrost_madvise {
	uint32_t handle, madv, retained;
};

/* (hakios, metal 310) ours, in PANFROST_BO_*'s unused bit: the CPU mapping is write-back and the
 * owner flushes the ranges it wrote; the GPU reads memory, so that is enough. */
#define MALI_BO_CACHED          (1u << 2)

#define MALI_BUFFERS            4096
#define MALI_BUFFER_MAX         (256ull << 20)

struct mali_buffer {
	IOMemoryDescriptor * memory;            /* made here, or the pixels of an IOSurface (`surface`) */
	MiniIOSurface * surface;
	uint64_t address, size;
	uint64_t last_seq;                      /* the last job given it (kPanfrostSubmit's bo_handles) */
	bool user;                              /* pages of the client's, wired while the buffer is there (userBuffer) */
	bool cached;                            /* (metal 310) mapped write-back; the owner flushed what it wrote */
	uint32_t synced_epoch;                  /* (gl1316) epoch of kMaliSyncWhole that cleaned this BO whole, 0: none */
};

static IOLock * gMaliLock;

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * Whether the Mali is done with a surface's pixels, waiting for at most so many milliseconds: what the display asks
 * before it shows a surface (MiniIOSurfaceDrawn()). The surface's `maliSeq` is the last job that names it (0: none, so
 * nothing to wait for), or MALI_SEQ_PENDING while the program drawing into it has not sent its frame yet: that is waited
 * out first, asking again every 200 us, and then the job.
 */
#define MALI_ASK_AGAIN_US       200

/*
 * The GPU here is not coherent with the processors (COHERENCY_ENABLE = 31, drivers/gpu/mali/hakios.mali.c): it reads and
 * writes memory, never the processors' caches. The buffers this client makes are mapped write-combining and need
 * nothing; an IOSurface's pixels are ordinary cached memory, written by programs (CoreAnimation's layers drawn by the
 * processor, uploads) and read by the processor (the display, which copies them to the panel; a program reading back).
 * So their cache lines are written back and invalidated, to the point of coherency, around the GPU's use of them:
 *   - before a job that names one is queued, where a processor may have written the pixels since they were last
 *     cleaned: IOSurface asks a writer to lock the surface for writing, which changes its seed (MiniIOSurfaceLines(); a
 *     device's writes keep the lines' state). Not under the lock every request takes, and not again at every submission
 *     that names the surface: a framebuffer the GPU draws into frame after frame was cleaned whole at each of them (5 MB,
 *     about 400 us of the submitting thread, docs/metal.md phase 7);
 *   - after a job that wrote one is waited for, by the display (HakiosMaliDrawn()) or by the program (WAIT_BO): what
 *     the GPU wrote is not hidden behind lines the processor fetched before.
 * Through the kernel's own mapping of the pixels (kpixels): the data caches are physically tagged, so that covers every
 * mapping of the same pages. An upstream port on a non-coherent Mali (the Infinix Hot 20's G52) saw some frames drawn
 * wrong and nothing here did this. Boot-arg mali_flush=0: not done (for measuring what it costs); mali_flush=2: before
 * every job that names a surface, whatever its seed (as before the seed was looked at, for comparing).
 */
static uint32_t gMaliFlush = 1;

/*
 * (hakios, metal 306) Buffers this client makes, in ordinary cached memory rather than write-combined.
 *
 * The window server uploads a 64 KiB uniform block per draw (air_metal.c: an unaligned
 * `constant` binding is served as a user_buffer, and panfrost copies it into its batch
 * pool). Write-combined memory makes that copy a store per cache line to DRAM, and
 * docs/metal.md measured about 800 us a draw -- the frame-rate ceiling of this port.
 * The GPU here is not coherent with the processors (COHERENCY_ENABLE = 31), so the
 * lines have to be pushed out before a submission that may read the buffer, and pulled
 * in before a program reads what a job wrote: submit() cleans, WAIT_BO invalidates.
 * Boot-arg gpu_cached=0 keeps the old mapping (and is what to compare against).
 */
static uint32_t gMaliCached = 0;

static void
flushSurface(MiniIOSurface * s)
{
	/* (a surface of fb_zc's scan-out pool is write-combined everywhere: no line of it is in a cache) */
	if (gMaliFlush && s != NULL && s->kpixels != NULL && s->info.allocSize != 0 && s->scanPhys == 0) {
		FlushPoC_DcacheRegion((vm_offset_t) s->kpixels, s->info.allocSize);
	}
}

bool
HakiosMaliDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint64_t seq = surface->maliSeq, interval, deadline, now, left = 0;

	if (seq == 0 || !hakios_mali_ready()) {
		return true;
	}
	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &interval);
	deadline = mach_absolute_time() + interval;
	while ((seq = surface->maliSeq) == MALI_SEQ_PENDING && mach_absolute_time() < deadline) {
		delay_for_interval(MALI_ASK_AGAIN_US, NSEC_PER_USEC);
	}
	if (seq == MALI_SEQ_PENDING) {
		return false;
	}
	if (seq == 0) {
		return true;
	}
	now = mach_absolute_time();
	if (now < deadline) {
		absolutetime_to_nanoseconds(deadline - now, &left);
	}
	if (!hakios_mali_wait(seq, left)) {
		return false;
	}
	flushSurface(surface);                  /* what the GPU drew, not lines the processor read before it */
	return true;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosMali : public IOService
{
	OSDeclareDefaultStructors(HakiosMali);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMali, IOService);

bool
HakiosMali::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosMaliUserClient");
	setName("HakiosMali");
	registerService();
	return true;
}

void
HakiosMaliStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosMali * gpu;

	gMaliLock = IOLockAlloc();
	(void)PE_parse_boot_argn("mali_flush", &gMaliFlush, sizeof(gMaliFlush));
	(void)PE_parse_boot_argn("gpu_cached", &gMaliCached, sizeof(gMaliCached));
	gpu = OSTypeAlloc(HakiosMali);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosMali: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosMali: the service did not start\n");
	}
	gpu->release();
	IOLog("HakiosMali: the GPU is there for programs to draw with\n");
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosMaliUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosMaliUserClient);

	struct mali_buffer *    fBuffers;               /* handle n is fBuffers[n - 1] */
	uint32_t                fNextBuffer;
	uint32_t                fSubmits, fFailed, fRequests;
	uint32_t                fOwner;                 /* its number among the clients, for the queue (hakios.mali.c) */
	uint32_t                fSyncEpoch;             /* (gl1316) bumped by kMaliSyncNext; starts at 1 */
	task_t                  fTask;
	bool                    fIsBackboardd;          /* (gl1367) backboardd client for fence-thread RT boost */
	bool                    fIsSpringBoard;         /* (gl1371) SpringBoard client for dynamic animation yield */
	thread_t                fWaitBoostedThread;     /* (gl1367) cached boosted completion thread */
	struct mali_buffer * buffer(uint32_t handle);
	IOReturn createBO(struct drm_panfrost_create_bo * request);
	struct mali_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t * handle,
	    uint32_t flags);
	IOReturn surfaceBuffer(struct mali_surface * request);
	IOReturn userBuffer(struct mali_user_memory * request);
	IOReturn syncBuffer(const struct mali_sync * request);
	IOReturn submit(struct drm_panfrost_submit * request);
	IOReturn submitMany(struct mali_submit_many * request);
	IOReturn closeBuffer(uint32_t handle);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMaliUserClient, IOUserClient);

bool
HakiosMaliUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	fWaitBoostedThread = THREAD_NULL;
	{
		char pname[24] = { 0 };
		proc_selfname(pname, sizeof(pname));
		fIsBackboardd = (strcmp(pname, "backboardd") == 0);
		fIsSpringBoard = (strcmp(pname, "SpringBoard") == 0);
	}
	return true;
}

bool
HakiosMaliUserClient::start(IOService * provider)
{
	if (!hakios_mali_ready() || !IOUserClient::start(provider)) {
		IOLog("HakiosMali: a client could not be started\n");
		return false;
	}
	IOLog("HakiosMali: a client opened the GPU\n");
	fOwner = (uint32_t) OSIncrementAtomic((SInt32 *) &gMaliClients) + 1;
	fSyncEpoch = 1;
	fBuffers = IONewZero(struct mali_buffer, MALI_BUFFERS);
	return fBuffers != NULL;
}

struct mali_buffer *
HakiosMaliUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > MALI_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/* With the lock held. */
/*
 * A handle and GPU addresses for `size` bytes of `memory` from byte `from` on, every page entered into the GPU's tables.
 * `flags` are Linux's PANFROST_BO_*: without NOEXEC the GPU may run code from it, and its addresses do not cross a 16 MB
 * line (hakios_mali_address()).
 * With the lock held; NULL: no handle, no addresses, or a page that would not go in. The caller sets `memory` (and
 * `surface`) of what comes back.
 */
struct mali_buffer *
HakiosMaliUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t * handle,
    uint32_t flags)
{
	struct mali_buffer * b = NULL;
	bool mapped = true;

	for (uint32_t n = 0; n < MALI_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % MALI_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	if (b == NULL) {
		IOLog("HakiosMali: no handles left\n");
		return NULL;
	}
	b->address = hakios_mali_address(size, !(flags & PANFROST_BO_NOEXEC));
	/* (gl1271) Every 4 KB page entered into the GPU's tables, the same entries as before, but physically
	 * contiguous runs are stepped by the length the descriptor reports and up to 256 pages (2 KB of stack)
	 * go in one hakios_mali_map_pages() call (one lock and one cache clean per bottom table span, not per
	 * page). An 11 MB texture was 2816 locked page writes with a dmb + dsb each: about 8 ms. */
	if (b->address != 0) {
		uint64_t phys_batch[256];
		uint32_t count = 0;
		uint64_t batch_gpu = b->address;
		bool writable = !(flags & kMaliBufferReadOnly);
		uint64_t offset = 0;

		while (offset < size && mapped) {
			IOByteCount length = 0;
			addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);

			/* (hakios_mali_map() takes only memory the kernel manages: pmap_valid_address()) */
			if (phys == 0 || length == 0) {
				mapped = false;
				break;
			}
			if (length > size - offset) {
				length = size - offset;
			}
			if (length % 4096 != 0) {
				/* not page-aligned runs: flush what is batched and finish page by page */
				if (count != 0) {
					mapped = hakios_mali_map_pages(batch_gpu, phys_batch, count, writable);
					count = 0;
				}
				for (uint64_t at = offset; at < offset + length && mapped; at += 4096) {
					IOByteCount one = 0;
					addr64_t p = memory->getPhysicalSegment(from + at, &one, kIOMemoryMapperNone);
					uint64_t p64 = (uint64_t)p;

					mapped = p != 0 && hakios_mali_map_pages(b->address + at, &p64, 1, writable);
				}
				offset += length;
				continue;
			}
			for (IOByteCount sub = 0; sub + 4096 <= length; sub += 4096) {
				if (count == 0) {
					batch_gpu = b->address + offset + sub;
				}
				phys_batch[count++] = (uint64_t)phys + sub;
				if (count == sizeof(phys_batch) / sizeof(phys_batch[0])) {
					mapped = hakios_mali_map_pages(batch_gpu, phys_batch, count, writable);
					count = 0;
					if (!mapped) {
						break;
					}
				}
			}
			offset += length;
		}
		if (mapped && count != 0) {
			mapped = hakios_mali_map_pages(batch_gpu, phys_batch, count, writable);
		}
	} else {
		mapped = false;
	}
	if (b->address == 0 || !mapped) {
		if (b->address != 0) {
			hakios_mali_unmap(b->address, size);
		}
		bzero(b, sizeof(*b));
		IOLog("HakiosMali: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	hakios_mali_mapped();
	OSIncrementAtomic((SInt32 *) &gMaliBuffers);
	b->size = size;
	return b;
}

/* (gl1376) Allocates physical pages and cleans cache without gMaliLock held so large
 * background texture allocations never stall backboardd's GPU submissions or small BOs. */
IOReturn
HakiosMaliUserClient::createBO(struct drm_panfrost_create_bo * request)
{
	uint64_t size = round_page_64(request->size);
	IOBufferMemoryDescriptor * memory;
	struct mali_buffer * b;

	if (size == 0 || size > MALI_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
	    ((gMaliCached || (request->flags & MALI_BO_CACHED)) ? 0 : kIOMapWriteCombineCache),
	    (vm_size_t) size, PAGE_SIZE);
	if (memory == NULL) {
		IOLog("HakiosMali: no memory for a buffer of %llu bytes\n", size);
		return kIOReturnNoMemory;
	}
	if (gMaliCached || (request->flags & MALI_BO_CACHED)) {
		/* the pages come zeroed; making them cached leaves the zeroes in the cache until something
		 * needs them out, and the GPU reads memory */
		FlushPoC_DcacheRegion((vm_offset_t) memory->getBytesNoCopy(), (size_t) size);
	}
	IOLockLock(gMaliLock);
	b = newBuffer(memory, 0, size, &request->handle, request->flags);
	if (b != NULL) {
		b->memory = memory;
		b->cached = (request->flags & MALI_BO_CACHED) != 0;
		request->offset = b->address;
	}
	IOLockUnlock(gMaliLock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The pixels of an IOSurface as a buffer, from the page after the surface's shared state on (MiniIOSurface.h): what the
 * window server draws into, and what is shown. The surface is held for as long as the buffer is there; a surface that is
 * a buffer of this client's already is that buffer again. Asked only to describe (kMaliDescribe), no buffer is made. As
 * HakiosGPU's.
 */
IOReturn
HakiosMaliUserClient::surfaceBuffer(struct mali_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct mali_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {                /* a program's own memory with a surface around it: not whole pages */
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	size = round_page_64(s->info.allocSize);
	/* (fb_zc: the pixels are the scan-out pool's, not the pages after the shared state) */
	memory = s->scan != NULL ? IOSubMemoryDescriptor::withSubRange(s->scan, 0, size, kIODirectionInOut) :
	    IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, kIODirectionInOut);
	if (memory == NULL || size == 0 || size > MALI_BUFFER_MAX) {
		OSSafeReleaseNULL(memory);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = s->info.offset;
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (request->handle == kMaliDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < MALI_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	b = s->scan != NULL ? newBuffer(s->scan, 0, size, &request->handle, PANFROST_BO_NOEXEC) :
	    newBuffer(s->memory, PAGE_SIZE, size, &request->handle, PANFROST_BO_NOEXEC);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	b->memory = memory;
	b->surface = s;
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr and HakiosGPU's request 0x7d: wired for as long as the buffer
 * is there and entered into the GPU's address space. Vulkan's VK_EXT_external_memory_host over it (PanVK,
 * tools/mesa/panvk/panvk-host-memory.patch): Metal's no-copy buffers, which metal2vulkan otherwise copies at every
 * commit. They are ordinary cached memory, which the GPU does not see through the processors' caches: whoever writes them
 * cleans its lines before a job reads them, and invalidates them before it reads what a job wrote (PanVK's
 * vkFlushMappedMemoryRanges and vkInvalidateMappedMemoryRanges over its non-coherent type, which metal2vulkan calls, and
 * which ask this client to do it: kHakiosMaliSync, syncBuffer()).
 *
 * Pages the client may write are wired for writing, and the GPU may write them. Pages it may only read are wired for
 * reading and entered for the GPU to read only (kMaliUserReadOnly back in `flags`): a job that writes one faults, as
 * the processor would. The window server on Metal had 168 of its 353 no-copy buffers refused when only writable pages
 * were taken (docs/metal.md, phase 6), every one of them read only to it: CoreAnimation's images shared from other
 * processes (VM tag 51, shared, mapped by 3 to 40 of them) and read-only copies of its own (tag 7, up to 9 MB), which
 * metal2vulkan then copied in at every commit, 1.2 MB a commit.
 * Called without the lock: wiring may wait for the pages.
 */
IOReturn
HakiosMaliUserClient::userBuffer(struct mali_user_memory * request)
{
	IOMemoryDescriptor * memory;
	struct mali_buffer * b;
	IOReturn prepared;
	bool readOnly = false;

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > MALI_BUFFER_MAX || fTask == NULL) {
		return kIOReturnBadArgument;
	}
	memory = IOMemoryDescriptor::withAddressRange(request->address, request->size, kIODirectionInOut, fTask);
	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	prepared = memory->prepare();
	if (prepared != kIOReturnSuccess) {
		/* not writable by the client: for reading, then */
		memory->release();
		memory = IOMemoryDescriptor::withAddressRange(request->address, request->size, kIODirectionOut, fTask);
		if (memory == NULL) {
			return kIOReturnNoMemory;
		}
		readOnly = true;
		prepared = memory->prepare();
	}
	if (prepared != kIOReturnSuccess) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosMali: pages at %#llx (%llu bytes) of the client's cannot be wired: %#x\n",
			    request->address, request->size, prepared);
		}
		memory->release();
		return kIOReturnVMError;
	}
	IOLockLock(gMaliLock);
	b = newBuffer(memory, 0, request->size, &request->handle,
	    PANFROST_BO_NOEXEC | (readOnly ? kMaliBufferReadOnly : 0));
	if (b != NULL) {
		b->memory = memory;
		b->user = true;
	}
	IOLockUnlock(gMaliLock);
	if (b == NULL) {
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	request->flags = readOnly ? kMaliUserReadOnly : 0;
	return kIOReturnSuccess;
}

/*
 * A range of a buffer's lines cleaned and invalidated to the point of coherency (kHakiosMaliSync): what PanVK's
 * vkFlushMappedMemoryRanges and vkInvalidateMappedMemoryRanges ask for the client's own pages (userBuffer), which are
 * cached and which the GPU does not see through the processors' caches. Before a job reads them, what the processors
 * wrote goes out to memory; after a job wrote them, the processors read memory, not lines fetched before.
 *
 * The program cannot do this itself at any speed: with the Exynos M3s up, EL0's cache maintenance by VA traps
 * (SCTLR_EL1.UCI clear, xnu patch 1511) and costs about 0.67 us a line, 44 ms for 4 MB, where here it is the
 * instruction's own cost; and iOS's sys_dcache_flush() is a DSB alone. Done on the kernel's alias of each page, as
 * patch 1511 does (the data caches are physically tagged), so a page the client unmapped meanwhile cannot fault the
 * kernel: the pages stay wired while the buffer is there, and the descriptor is held across the work, done without the
 * lock. An IOSurface's buffer has its pixels' lines done the same way through the kernel's mapping (flushSurface's);
 * a buffer this client made is write-combined, with nothing in a cache.
 */
static void
flushPhysical(uint64_t phys, uint64_t length)
{
	while (length != 0) {
		uint64_t n = PAGE_SIZE - (phys & PAGE_MASK);

		if (n > length) {
			n = length;
		}
		if (pmap_valid_address(phys)) {
			FlushPoC_DcacheRegion(phystokv(phys), (size_t) n);
		}
		phys += n;
		length -= n;
	}
}

/*
 * (hakios, metal 306) The lines of a buffer of this client's, out to memory and forgotten: what a
 * submission may read, and what a program is about to read after the GPU wrote it. Through the
 * physical segments because a buffer here is an IOMemoryDescriptor, not necessarily the
 * IOBufferMemoryDescriptor createBO made.
 */
/* (gl1401) Lock-free helper to clean a retained IOMemoryDescriptor outside gMaliLock. */
static void
flushMemory(IOMemoryDescriptor * memory, uint64_t size)
{
	if (memory == NULL || size == 0) {
		return;
	}
	for (uint64_t offset = 0; offset < size;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

		if (phys == 0 || length == 0) {
			break;
		}
		if (length > size - offset) {
			length = (IOByteCount) (size - offset);
		}
		flushPhysical(phys, length);
		offset += length;
	}
}

static void
flushBuffer(struct mali_buffer * b)
{
	if (b == NULL || b->memory == NULL || b->surface != NULL || b->user) {
		return;
	}
	flushMemory(b->memory, b->size);
}

IOReturn
HakiosMaliUserClient::syncBuffer(const struct mali_sync * request)
{
	IOMemoryDescriptor * memory = NULL;
	uint64_t flush_size = 0;
	struct mali_buffer * b;
	uint64_t end;

	/* (gl1316) the Metal frontend's per-commit protocol: a new epoch, then one whole-BO clean per
	 * cached buffer it is about to use; see kMaliSyncWhole / kMaliSyncNext above. */
	if (request->flags == kMaliSyncNext) {
		IOLockLock(gMaliLock);
		if (++fSyncEpoch == 0) {
			fSyncEpoch = 1;
		}
		IOLockUnlock(gMaliLock);
		return kIOReturnSuccess;
	}
	if (request->flags == kMaliSyncWhole) {
		IOLockLock(gMaliLock);
		b = buffer(request->handle);
		if (b == NULL) {
			IOLockUnlock(gMaliLock);
			return kIOReturnNotFound;
		}
		if (b->user || b->surface != NULL) {
			IOLockUnlock(gMaliLock);
			return kIOReturnBadArgument;
		}
		if ((gMaliCached || b->cached) && b->memory != NULL) {
			memory = b->memory;
			memory->retain();
			flush_size = b->size;
			b->synced_epoch = fSyncEpoch;
		}
		IOLockUnlock(gMaliLock);
		if (memory != NULL) {
			flushMemory(memory, flush_size);
			memory->release();
		}
		return kIOReturnSuccess;
	}
	if (request->flags != 0) {
		return kIOReturnBadArgument;
	}
	IOLockLock(gMaliLock);
	b = buffer(request->handle);
	if (b == NULL || request->offset >= b->size) {
		IOLockUnlock(gMaliLock);
		return b == NULL ? kIOReturnNotFound : kIOReturnBadArgument;
	}
	end = request->size > b->size - request->offset ? b->size : request->offset + request->size;
	if (b->user) {
		memory = b->memory;
		memory->retain();
	} else if ((gMaliCached || b->cached) && b->memory != NULL && b->surface == NULL) {
		memory = b->memory;
		memory->retain();
		flush_size = b->size;
	} else if (b->surface != NULL && gMaliFlush && b->surface->kpixels != NULL && b->surface->scanPhys == 0 &&
	    request->offset < b->surface->info.allocSize) {
		uint64_t stop = end < b->surface->info.allocSize ? end : b->surface->info.allocSize;

		FlushPoC_DcacheRegion((vm_offset_t) b->surface->kpixels + request->offset, (size_t) (stop - request->offset));
	}
	IOLockUnlock(gMaliLock);
	if (memory != NULL && flush_size != 0) {
		flushMemory(memory, flush_size);
		memory->release();
		return kIOReturnSuccess;
	}
	for (uint64_t at = request->offset; memory != NULL && at < end;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);

		if (phys == 0 || length == 0) {
			break;
		}
		if (length > end - at) {
			length = (IOByteCount) (end - at);
		}
		flushPhysical(phys, length);
		at += length;
	}
	OSSafeReleaseNULL(memory);
	return kIOReturnSuccess;
}

/*
 * A job chain to the queue (kPanfrostSubmit): its number goes back in `jc`, and every buffer it names remembers it
 * (kPanfrostWaitBO, and no buffer is freed under a job that uses it). The client's buffer list is read first, without the
 * lock; the lines processors wrote into the surfaces it names are cleaned without it too; and a full queue is waited
 * out without it (hakios_mali_room()): the lock is every other client's, and the window server's display thread slept
 * here for room in a full queue with every other request held up behind it (docs/metal.md, phase 7). A surface the chain
 * writes (kMaliSubmitWritten) gets a new seed once the chain is queued, so a reader in another process sees that the
 * pixels changed, in the queue's order (a reader that saw the seed submits after this chain). A client whose jobs hung
 * too often is answered with no job (`jc` 0, done) and nothing is run (hakios.mali.c).
 */
IOReturn
HakiosMaliUserClient::submit(struct drm_panfrost_submit * request)
{
	uint32_t count = request->bo_handle_count < 4096 ? request->bo_handle_count : 4096;
	uint32_t * handles = NULL;
	MiniIOSurface * clean[16], * written[16];
	uint32_t seeds[16], cleaned = 0, wrote = 0;
	uint64_t seq = 0;
	struct mali_buffer * b;

	OSIncrementAtomic((SInt32 *) &fSubmits);
	OSIncrementAtomic((SInt32 *) &gMaliSubmits);
	if (request->jc == 0) {
		return kIOReturnSuccess;
	}
	if (hakios_mali_refused(fOwner)) {
		request->jc = 0;
		return kIOReturnSuccess;
	}
	if (count != 0) {
		handles = (uint32_t *) IOMallocData(count * sizeof(uint32_t));
		if (handles == NULL) {
			return kIOReturnNoMemory;
		}
		if (copyin((user_addr_t) request->bo_handles, handles, count * sizeof(uint32_t)) != 0) {
			IOFreeData(handles, count * sizeof(uint32_t));
			return kIOReturnBadArgument;
		}
	}
	/* (gl1100) A surface the display is still waiting for or copying out is not overwritten by
	 * the next frame: wait (bounded, as SWAP_GPU_MS) until the display drops its hold. */
	if (count != 0) {
		uint64_t started = mach_absolute_time(), waited_ns = 0, panelStart = 0;

		while (waited_ns < 500ull * NSEC_PER_MSEC) {
			bool displaying = false, panelOnly = false;

			IOLockLock(gMaliLock);
			for (uint32_t i = 0; i < count; i++) {
				b = buffer(handles[i] & ~kMaliSubmitFlags);
				/* (gl1273) Only a handle the chain writes can overwrite pixels the display is
				 * reading. A sampled-only surface (kMaliSubmitSampled) is read by the GPU and the
				 * display at the same time, which is no conflict; waiting on it serialised every
				 * submission behind show() (gl1272 mali perf: displaywait was 95% of submit time). */
				if (b == NULL || b->surface == NULL) {
					continue;
				}
				bool onDisplay = b->surface->displayRead > 0;
				bool onPanel = b->surface->panelRead > 0;       /* (gl1284: fb_zc/fb_planes' scan-out) */

				if (!onDisplay && !onPanel) {
					continue;
				}
				if (handles[i] & kMaliSubmitSampled) {
					continue;
				}
				/*
				 * (gl1284, gl1285) A surface the controller scans out is waited for too (panelRead, raised by
				 * scanTaken() only while the surface is the one being scanned, bounded to 20 ms: if
				 * CoreAnimation draws the same surface again with no flip to take it off the panel, the GPU
				 * is let go rather than held forever). displayRead keeps its 500 ms bound.
				 */
				if (!onDisplay && onPanel) {
					if (panelStart != 0) {
						uint64_t panelNs;

						absolutetime_to_nanoseconds(mach_absolute_time() - panelStart, &panelNs);
						if (panelNs >= 20ull * NSEC_PER_MSEC) {
							continue;
						}
					}
					panelOnly = true;
				}
				displaying = true;
				break;
			}
			IOLockUnlock(gMaliLock);
			if (!displaying) {
				break;
			}
			if (panelOnly && panelStart == 0) {
				panelStart = mach_absolute_time();
			}
			delay_for_interval(20, NSEC_PER_USEC);
			absolutetime_to_nanoseconds(mach_absolute_time() - started, &waited_ns);
		}
	}
	/* first what the processors wrote into the surfaces it names, out to memory (flushSurface), a few at a time */
	for (uint32_t i = 0; gMaliFlush && i < count;) {
		IOLockLock(gMaliLock);
		for (; i < count && cleaned < 16; i++) {
			uint32_t seed = 0;

			b = buffer(handles[i] & ~kMaliSubmitFlags);
			if (b != NULL && b->surface != NULL && (MiniIOSurfaceLines(b->surface, &seed) || gMaliFlush == 2) &&
			    (clean[cleaned] = MiniIOSurfaceCopy(b->surface->sid)) != NULL) {
				seeds[cleaned++] = seed;
			}
		}
		IOLockUnlock(gMaliLock);
		for (uint32_t k = 0; k < cleaned; k++) {
			flushSurface(clean[k]);
			MiniIOSurfaceCleaned(clean[k], seeds[k]);
			MiniIOSurfaceDrop(clean[k]);
		}
		cleaned = 0;
	}
	IOLockLock(gMaliLock);
	/*
	 * (hakios, metal 307) WHAT THE GPU READS GOES TO MEMORY FIRST, and this has to be BEFORE the
	 * job is queued: hakios_mali_enqueue_for() hands the chain to the GPU, which can read any
	 * buffer it names at once. metal 306 cleaned in the loop below (after the queue), so the
	 * first frames read the previous contents of every cached buffer -- the screen flashed and
	 * went black. A submission that only reads a surface is served above; this is the client's
	 * own buffers in cached memory (flushBuffer skips surfaces and user pages).
	 */
	/*
	 * (gl1310) and the BOs the client asked for in cached memory (MALI_BO_CACHED: panfrost's buffer
	 * objects, Metal's buffers). Every draw copies its uniform blocks out of this mapping; a
	 * write-combined read runs at about 25 MB/s, which was 1.78 ms a frame of the draw path's
	 * pf_fs. Clean every such BO before the job reads it: this client does not flush its own ranges.
	 * (gl1316) a BO the client cleaned whole in the current epoch (kMaliSyncWhole after kMaliSyncNext:
	 * the Metal frontend does it once per commit per buffer, which took the 50-odd cleans a frame of
	 * the same 256 KB buffers down to one each) needs no clean here; everything else is cleaned at
	 * every submission as before, so a client that does not use the epoch protocol is unchanged.
	 */
	for (uint32_t i = 0; i < count; i++) {
		struct mali_buffer * b = buffer(handles[i] & ~kMaliSubmitFlags);

		if (b != NULL && (gMaliCached || b->cached) &&
		    !(b->synced_epoch != 0 && b->synced_epoch == fSyncEpoch)) {
			flushBuffer(b);
		}
	}
	while ((seq = hakios_mali_enqueue_for(request->jc, request->requirements & PANFROST_JD_REQ_FS, fOwner)) == 0) {
		IOLockUnlock(gMaliLock);
		hakios_mali_room();
		IOLockLock(gMaliLock);
	}
	for (uint32_t i = 0; i < count; i++) {
		b = buffer(handles[i] & ~kMaliSubmitFlags);
		if (b == NULL) {
			continue;
		}
		b->last_seq = seq;
		if (b->surface != NULL && !(handles[i] & kMaliSubmitSampled)) {
			b->surface->maliSeq = seq;      /* (HakiosMaliDrawn) */
			if ((handles[i] & kMaliSubmitWritten) && wrote < 16 && (written[wrote] = MiniIOSurfaceCopy(b->surface->sid)) != NULL) {
				wrote++;
			}
		}
	}
	IOLockUnlock(gMaliLock);
	for (uint32_t k = 0; k < wrote; k++) {
		MiniIOSurfaceWritten(written[k]);
		MiniIOSurfaceDrop(written[k]);
	}
	if (handles != NULL) {
		IOFreeData(handles, count * sizeof(uint32_t));
	}
	request->jc = seq;
	return kIOReturnSuccess;
}

/* (gl1328) Queue multiple job chains from one request with deduplicated BO handles. */
IOReturn
HakiosMaliUserClient::submitMany(struct mali_submit_many * request)
{
	struct mali_batch_item * chains = NULL;
	uint32_t * handles = NULL;
	uint32_t chain_count = request->chain_count;
	uint32_t count = request->handle_count;
	MiniIOSurface * clean[16];
	MiniIOSurface * written[64];
	uint32_t seeds[16];
	uint32_t cleaned = 0, wrote = 0;
	struct mali_buffer * b;
	uint64_t seq;

	if (chain_count == 0 || chain_count > 128 || request->chains == 0 || count > 4096) {
		return kIOReturnBadArgument;
	}
	if (hakios_mali_refused(fOwner)) {
		request->out_seq = 0;
		return kIOReturnSuccess;
	}
	chains = (struct mali_batch_item *) IOMallocData(chain_count * sizeof(*chains));
	if (chains == NULL) {
		return kIOReturnNoMemory;
	}
	if (copyin((user_addr_t) request->chains, chains, chain_count * sizeof(*chains)) != 0) {
		IOFreeData(chains, chain_count * sizeof(*chains));
		return kIOReturnBadArgument;
	}
	if (count > 0) {
		handles = (uint32_t *) IOMallocData(count * sizeof(uint32_t));
		if (handles == NULL) {
			IOFreeData(chains, chain_count * sizeof(*chains));
			return kIOReturnNoMemory;
		}
		if (copyin((user_addr_t) request->handles, handles, count * sizeof(uint32_t)) != 0) {
			IOFreeData(handles, count * sizeof(uint32_t));
			IOFreeData(chains, chain_count * sizeof(*chains));
			return kIOReturnBadArgument;
		}
	}
	gMaliSubmits += chain_count;
	/* Wait if any target surface is currently being read by display/panel. */
	if (count > 0) {
		uint64_t started = mach_absolute_time(), panelStart = 0, waited_ns = 0;

		while (waited_ns < 50ull * NSEC_PER_MSEC) {
			bool displaying = false, panelOnly = false;

			IOLockLock(gMaliLock);
			for (uint32_t i = 0; i < count; i++) {
				if ((handles[i] & kMaliSubmitWritten) == 0) {
					continue;
				}
				b = buffer(handles[i] & ~kMaliSubmitFlags);
				if (b == NULL || b->surface == NULL) {
					continue;
				}
				if (__sync_fetch_and_add(&b->surface->displayRead, 0) > 0) {
					displaying = true;
					break;
				}
				if (__sync_fetch_and_add(&b->surface->panelRead, 0) > 0) {
					if (panelStart != 0) {
						uint64_t pns = 0;
						absolutetime_to_nanoseconds(mach_absolute_time() - panelStart, &pns);
						if (pns >= 20ull * NSEC_PER_MSEC) {
							continue;
						}
					}
					panelOnly = true;
					displaying = true;
					break;
				}
			}
			IOLockUnlock(gMaliLock);
			if (!displaying) {
				break;
			}
			if (panelOnly && panelStart == 0) {
				panelStart = mach_absolute_time();
			}
			delay_for_interval(20, NSEC_PER_USEC);
			absolutetime_to_nanoseconds(mach_absolute_time() - started, &waited_ns);
		}
	}
	for (uint32_t i = 0; gMaliFlush && i < count;) {
		IOLockLock(gMaliLock);
		for (; i < count && cleaned < 16; i++) {
			uint32_t seed = 0;

			b = buffer(handles[i] & ~kMaliSubmitFlags);
			if (b != NULL && b->surface != NULL && (MiniIOSurfaceLines(b->surface, &seed) || gMaliFlush == 2) &&
			    (clean[cleaned] = MiniIOSurfaceCopy(b->surface->sid)) != NULL) {
				seeds[cleaned++] = seed;
			}
		}
		IOLockUnlock(gMaliLock);
		for (uint32_t k = 0; k < cleaned; k++) {
			flushSurface(clean[k]);
			MiniIOSurfaceCleaned(clean[k], seeds[k]);
			MiniIOSurfaceDrop(clean[k]);
		}
		cleaned = 0;
	}
	/* (gl1401) Clean cached BOs outside gMaliLock so large flushes never block other clients. */
	for (uint32_t i = 0; i < count;) {
		IOMemoryDescriptor * flush_mem[16];
		uint64_t flush_sz[16];
		uint32_t nf = 0;

		IOLockLock(gMaliLock);
		for (; i < count && nf < 16; i++) {
			b = buffer(handles[i] & ~kMaliSubmitFlags);
			if (b != NULL && (gMaliCached || b->cached) &&
			    b->memory != NULL && b->surface == NULL && !b->user &&
			    !(b->synced_epoch != 0 && b->synced_epoch == fSyncEpoch)) {
				b->memory->retain();
				flush_mem[nf] = b->memory;
				flush_sz[nf] = b->size;
				nf++;
			}
		}
		IOLockUnlock(gMaliLock);
		for (uint32_t k = 0; k < nf; k++) {
			flushMemory(flush_mem[k], flush_sz[k]);
			flush_mem[k]->release();
		}
	}
	IOLockLock(gMaliLock);
	while ((seq = hakios_mali_enqueue_batch(chains, chain_count, fOwner)) == 0) {
		IOLockUnlock(gMaliLock);
		hakios_mali_room_for(chain_count);
		IOLockLock(gMaliLock);
	}
	for (uint32_t i = 0; i < count; i++) {
		b = buffer(handles[i] & ~kMaliSubmitFlags);
		if (b == NULL) {
			continue;
		}
		b->last_seq = seq;
		if (b->surface != NULL && !(handles[i] & kMaliSubmitSampled)) {
			b->surface->maliSeq = seq;
			if ((handles[i] & kMaliSubmitWritten) && wrote < 64 &&
			    (written[wrote] = MiniIOSurfaceCopy(b->surface->sid)) != NULL) {
				wrote++;
			}
		}
	}
	IOLockUnlock(gMaliLock);
	for (uint32_t k = 0; k < wrote; k++) {
		MiniIOSurfaceWritten(written[k]);
		MiniIOSurfaceDrop(written[k]);
	}
	if (handles != NULL) {
		IOFreeData(handles, count * sizeof(uint32_t));
	}
	IOFreeData(chains, chain_count * sizeof(*chains));
	request->out_seq = seq;
	return kIOReturnSuccess;
}

struct mali_late_cookie {
	IOMemoryDescriptor *memory;
	MiniIOSurface *surface;
	bool user;
};

static void
releaseLateBuffer(void *cookie)
{
	struct mali_late_cookie * c = (struct mali_late_cookie *) cookie;

	if (c->user) {
		c->memory->complete();
	}
	c->memory->release();
	if (c->surface != NULL) {
		MiniIOSurfaceDrop(c->surface);
	}
	IOFreeData(c, sizeof(*c));
}

static void
retireDetachedBuffer(uint64_t address, uint64_t size, uint64_t seq, IOMemoryDescriptor * memory,
    MiniIOSurface * surface, bool user)
{
	struct mali_late_cookie * c = (struct mali_late_cookie *) IOMallocData(sizeof(*c));

	if (c != NULL) {
		c->memory = memory;
		c->surface = surface;
		c->user = user;
		if (hakios_mali_unmap_later(address, size, seq, c, releaseLateBuffer)) {
			return;
		}
		IOFreeData(c, sizeof(*c));
	}
	if (seq != 0) {
		(void)hakios_mali_wait(seq, 3500ull * NSEC_PER_MSEC);
	}
	hakios_mali_unmap(address, size);
	if (user) {
		memory->complete();
	}
	memory->release();
	if (surface != NULL) {
		MiniIOSurfaceDrop(surface);
	}
}

/*
 * (gl1323) A buffer given back (DRM_IOCTL_GEM_CLOSE): detach under gMaliLock and hand unmap + release to
 * hakios_mali_unmap_later() so closeBuffer() returns immediately without blocking on the GPU or holding gMaliLock.
 */
IOReturn
HakiosMaliUserClient::closeBuffer(uint32_t handle)
{
	struct mali_buffer * b;
	uint64_t address, size, seq;
	IOMemoryDescriptor * memory;
	MiniIOSurface * surface;
	bool user;

	IOLockLock(gMaliLock);
	b = buffer(handle);
	if (b == NULL) {
		IOLockUnlock(gMaliLock);
		return kIOReturnNotFound;
	}
	address = b->address;
	size = b->size;
	seq = b->last_seq;
	memory = b->memory;
	surface = b->surface;
	user = b->user;
	bzero(b, sizeof(*b));
	IOLockUnlock(gMaliLock);
	retireDetachedBuffer(address, size, seq, memory, surface, user);
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::clientClose(void)
{
	for (;;) {
		uint64_t address = 0, size = 0, seq = 0;
		IOMemoryDescriptor * memory = NULL;
		MiniIOSurface * surface = NULL;
		bool user = false;

		IOLockLock(gMaliLock);
		for (uint32_t i = 0; fBuffers != NULL && i < MALI_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL) {
				address = fBuffers[i].address;
				size = fBuffers[i].size;
				seq = fBuffers[i].last_seq;
				memory = fBuffers[i].memory;
				surface = fBuffers[i].surface;
				user = fBuffers[i].user;
				bzero(&fBuffers[i], sizeof(fBuffers[i]));
				break;
			}
		}
		IOLockUnlock(gMaliLock);
		if (memory == NULL) {
			break;
		}
		retireDetachedBuffer(address, size, seq, memory, surface, user);
	}
	hakios_mali_forget(fOwner);
	terminate();
	return kIOReturnSuccess;
}

void
HakiosMaliUserClient::free(void)
{
	if (fBuffers != NULL) {
		IODelete(fBuffers, struct mali_buffer, MALI_BUFFERS);
		fBuffers = NULL;
	}
	IOUserClient::free();
}

IOReturn
HakiosMaliUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct mali_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gMaliLock);
	b = buffer(type);
	if (b != NULL) {
		b->memory->retain();
		*memory = b->memory;
		/* (fb_zc: the scan-out pool is no memory of the kernel's, and would be mapped as a device's: write-combined) */
		*options = b->surface != NULL && b->surface->scan != NULL ? kIOMapWriteCombineCache : 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gMaliLock);
	return ret;
}

IOReturn
HakiosMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct drm_gem_close close;
		struct drm_panfrost_submit submit;
		struct drm_panfrost_wait_bo wait;
		struct drm_panfrost_create_bo create;
		struct drm_panfrost_mmap_bo mmap;
		struct drm_panfrost_get_param param;
		struct drm_panfrost_get_bo_offset offset;
		struct drm_panfrost_madvise madvise;
		struct mali_show show;
		struct mali_surface surface;
		struct mali_wait waitseq;
		struct mali_surface_seq sseq;
		struct mali_user_memory user;
		struct mali_sync sync;
		struct mali_written written;
		struct mali_submit_many submit_many;
	} r;
	size_t size = args->structureInputSize;
	struct mali_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (!hakios_mali_ready()) {
		return kIOReturnNotReady;
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	/* the two waits, without holding everybody else up */
	if (selector == kHakiosMaliWait || selector == kPanfrostWaitBO) {
		/* (gl1367) Promote backboardd's default-priority fence completion thread to RT to prevent
		 * 70-90 ms priority inversion stalls on fb_rt in hakiosWaitFenceIdle(). */
		if (fIsBackboardd) {
			thread_t cur = current_thread();
			if (cur != fWaitBoostedThread) {
				fWaitBoostedThread = cur;
				thread_time_constraint_policy_data_t cur_rt;
				mach_msg_type_number_t cnt = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
				boolean_t not_rt = TRUE;
				if (thread_policy_get(cur, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t) &cur_rt, &cnt, &not_rt) == KERN_SUCCESS && not_rt) {
					thread_time_constraint_policy_data_t rt;
					uint64_t period, work, constraint;
					nanoseconds_to_absolutetime(16666667ull, &period);
					nanoseconds_to_absolutetime(2000000ull, &work);
					nanoseconds_to_absolutetime(8000000ull, &constraint);
					rt.period = (uint32_t) period;
					rt.computation = (uint32_t) work;
					rt.constraint = (uint32_t) constraint;
					rt.preemptible = TRUE;
					(void) thread_policy_set(cur, THREAD_TIME_CONSTRAINT_POLICY,
					    (thread_policy_t) &rt, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
				}
			}
		}
		uint64_t seq = r.waitseq.seq;
		int64_t timeout = r.waitseq.timeout_ns;

		if (selector == kPanfrostWaitBO) {
			IOLockLock(gMaliLock);
			b = buffer(r.wait.handle);
			seq = b != NULL ? b->last_seq : 0;
			IOLockUnlock(gMaliLock);
			timeout = r.wait.timeout_ns;
			if (b == NULL) {
				return kIOReturnNotFound;
			}
		}
		ret = seq == 0 || hakios_mali_wait(seq, timeout > 0 ? (uint64_t) timeout : 0) ? kIOReturnSuccess : kIOReturnTimeout;
		if (selector == kPanfrostWaitBO && ret == kIOReturnSuccess && seq != 0) {
			/* the program is about to read what the GPU wrote: a surface's lines invalidated (flushSurface) */
			IOLockLock(gMaliLock);
			b = buffer(r.wait.handle);
			if (b != NULL && b->surface != NULL) {
				flushSurface(b->surface);
			} else if (b != NULL && (gMaliCached || b->cached)) {
				/* (hakios, metal 306) and a buffer of this client's in cached memory: what the GPU
				 * wrote must not be hidden behind lines the processor fetched before it (gl1310:
				 * also the MALI_BO_CACHED buffers panfrost asked for, cleaned before the job too) */
				flushBuffer(b);
			}
			IOLockUnlock(gMaliLock);
		}
		if (args->structureOutput != NULL && args->structureOutputSize >= size) {
			memcpy(args->structureOutput, &r, size);
			args->structureOutputSize = (uint32_t) size;
		}
		return ret;
	}
	/* lines cleaned and invalidated, a client's pages without the lock held (syncBuffer) */
	if (selector == kHakiosMaliSync) {
		return syncBuffer(&r.sync);
	}
	/* a job chain, batch of chains, and a buffer given back: none holds the lock while it waits */
	if (selector == kPanfrostSubmit || selector == kHakiosMaliSubmitMany || selector == kDrmGemClose) {
		if (fIsSpringBoard && selector != kDrmGemClose) {
			hakios_sb_anim_pulse();
		}
		if (selector == kPanfrostSubmit) {
			ret = submit(&r.submit);
		} else if (selector == kHakiosMaliSubmitMany) {
			ret = submitMany(&r.submit_many);
		} else {
			ret = closeBuffer(r.close.handle);
		}
		if (ret == kIOReturnSuccess && args->structureOutput != NULL && args->structureOutputSize >= size) {
			memcpy(args->structureOutput, &r, size);
			args->structureOutputSize = (uint32_t) size;
		}
		return ret;
	}
	/* (gl1376) allocate pages and flush cache before taking gMaliLock (createBO) */
	if (selector == kPanfrostCreateBO) {
		ret = createBO(&r.create);
		if (ret == kIOReturnSuccess && args->structureOutput != NULL && args->structureOutputSize >= size) {
			memcpy(args->structureOutput, &r, size);
			args->structureOutputSize = (uint32_t) size;
		}
		return ret;
	}
	/* pages of the client's: wired before the lock is taken (userBuffer) */
	if (selector == kHakiosMaliUserMemory) {
		ret = userBuffer(&r.user);
		if (ret == kIOReturnSuccess && args->structureOutput != NULL && args->structureOutputSize >= size) {
			memcpy(args->structureOutput, &r, size);
			args->structureOutputSize = (uint32_t) size;
		}
		return ret;
	}
	IOLockLock(gMaliLock);
	switch (selector) {
	case kPanfrostGetParam:
		if (r.param.param == kMaliParamWrittenHandles) {
			r.param.value = 1;              /* (submit(): kMaliSubmitWritten) */
		} else if (r.param.param == kMaliParamSampledHandles) {
			r.param.value = 1;              /* (submit(): kMaliSubmitSampled) */
		} else if (!hakios_mali_parameter(r.param.param, &r.param.value)) {
			ret = kIOReturnBadArgument;
		}
		break;
	case kPanfrostMmapBO:                   /* the offset is the handle: the program maps client memory of that type */
		ret = buffer(r.mmap.handle) != NULL ? kIOReturnSuccess : kIOReturnNotFound;
		r.mmap.offset = (uint64_t) r.mmap.handle << 12;
		break;
	case kPanfrostGetBOOffset:
		b = buffer(r.offset.handle);
		ret = b != NULL ? kIOReturnSuccess : kIOReturnNotFound;
		r.offset.offset = b != NULL ? b->address : 0;
		break;
	case kHakiosMaliSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kHakiosMaliWritten:
		b = buffer(r.written.handle);
		if (b == NULL || b->surface == NULL || b->surface->sid != r.written.surface) {
			ret = kIOReturnNotFound;
		} else {
			MiniIOSurfaceWritten(b->surface);       /* (the surfaces' lock under this one, as MiniIOSurfaceCopy() elsewhere) */
		}
		break;
	case kHakiosMaliSurfaceSeq: {
		MiniIOSurface * surface = MiniIOSurfaceCopy(r.sseq.surface);

		if (surface != NULL) {
			/* drawing begins into a surface the display still holds (queued or being copied): what it
			 * shows would be part this frame, part the next -- counted, the first few by name */
			static uint32_t overDisplayed;

			if (r.sseq.seq == ~0ull && surface->useCount[0] != 0 && ++overDisplayed <= 8) {
				hakios_keep("HakiosMali: surface %u drawn into while the display holds it (%u so far)",
				    r.sseq.surface, overDisplayed);
			} else if (r.sseq.seq == ~0ull && surface->useCount[0] != 0 && (overDisplayed & 255) == 0) {
				hakios_keep("HakiosMali: surfaces drawn into while the display holds them: %u", overDisplayed);
			}
			surface->maliSeq = r.sseq.seq;
			MiniIOSurfaceDrop(surface);
			wakeup((caddr_t) &surface->maliSeq);
		} else {
			ret = kIOReturnNotFound;
		}
		break;
	}
	case kHakiosMaliShow: {
		struct mali_show * show = (struct mali_show *) &r;
		uint64_t bytes = (uint64_t) show->rowBytes * show->height;
		uint8_t * pixels;

		if (show->width == 0 || show->width > 4096 || show->height == 0 || show->height > 4096 ||
		    show->rowBytes < 4 * show->width || (pixels = (uint8_t *) IOMallocData(bytes)) == NULL) {
			ret = kIOReturnBadArgument;
			break;
		}
		if (copyin((user_addr_t) show->pixels, pixels, bytes) != 0) {
			ret = kIOReturnVMError;
		} else {
			MiniIOMobileFramebufferShow(pixels, show->width, show->height, show->rowBytes);
			gMaliShown++;
		}
		IOFreeData(pixels, bytes);
		break;
	}
	case kPanfrostWaitBO:                   /* (answered above, without the lock) */
		ret = buffer(r.wait.handle) != NULL ? kIOReturnSuccess : kIOReturnNotFound;
		break;
	case kPanfrostMadvise:
		r.madvise.retained = 1;
		break;
	default:
		IOLog("HakiosMali: request %#x (%zu bytes) is not known here\n", selector, size);
		ret = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(gMaliLock);

	if (args->structureOutput != NULL && args->structureOutputSize >= size) {
		memcpy(args->structureOutput, &r, size);
		args->structureOutputSize = (uint32_t) size;
	}
	return ret;
}
