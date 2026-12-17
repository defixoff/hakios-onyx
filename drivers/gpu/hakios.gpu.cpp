/*
 * HakiosGPU: the phone's Adreno for programs to draw with.
 *
 * drivers/gpu/hakios.adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: tools/mesa/hakios-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * Not here yet: interrupts (waiting is asking again five times a millisecond), more than one
 * program's worth of care (every client's buffers are in the one address space; a client that
 * goes takes its own away), recovery of a GPU that has stopped answering (it is reported, see
 * hakios_gpu_report(), and stays stopped), fences and buffers as file descriptors.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
extern "C" {
#include <mach/vm_map.h>
#include <mach/mach_vm.h>
#include <vm/vm_kern.h>
#include <kern/task.h>
}
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
#include <sys/systm.h>

#include "MiniIOSurface.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

extern "C" {
/* drivers/gpu/hakios.adreno.c ("the GPU kept on"; declared in bsd/sys/hakios.input.h, which is not seen from here) */
bool hakios_gpu_ready(void);
bool hakios_gpu_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_gpu_address(uint64_t size);
void hakios_gpu_address_free(uint64_t address, uint64_t size);
bool hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only);
bool hakios_gpu_map_range(uint64_t address, uint64_t phys, uint64_t size, bool read_only, bool uncached);
bool hakios_gpu_recover(void);
void hakios_gpu_mapped(void);
void hakios_gpu_unmap(uint64_t address, uint64_t size);
void hakios_gpu_to_memory(void * start, uint64_t size);
uint32_t hakios_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count);
extern uint32_t gpu_log;
bool hakios_gpu_done(uint32_t fence);
void hakios_gpu_wait_event(uint32_t fence, uint32_t poll_us);
uint32_t hakios_gpu_last(void);
void hakios_gpu_worked(uint64_t * microseconds, uint32_t * submissions, uint32_t by[7]);
void hakios_gpu_report(const char * why);
void hakios_gpu_stop(void);

void HakiosGPUStart(void);
void HakiosGPUStop(void);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
}

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kHakiosUserMemory      = 0x7d,         /* ours: pages of the caller's own as a buffer (Linux's userptr) */
	kHakiosSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kHakiosShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
};

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct hakios_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;
};
struct hakios_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kHakiosDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
struct hakios_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

#define kHakiosDescribe        0xffffffffu

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_BO_SCANOUT_UNCACHED 0x80000000u
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define GPU_BUFFERS             8192            /* a client's, at most */
#define GPU_BUFFER_MAX          (256u << 20)
#define GPU_SUBMIT_CMDS         512
#define GPU_SUBMIT_BOS          8192
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        50              /* initial poll interval while waiting for the core */
#define GPU_ASK_AGAIN_SLOW_US   150             /* poll interval after 2 ms of waiting */
#define GPU_CLIENT_FAST_BYTES   (64u << 10)     /* small dynamic client BOs (uniforms/rings) always flushed */
/* Boot-arg gpu_push_again_ms=N: periodic re-flush interval for large writable client BOs (0 = first-use/cpuPrep only). */
static TUNABLE(uint32_t, gPushAgainMs, "gpu_push_again_ms", 5000);
/* Boot-arg gpu_surf_reflush_ms=N: periodic re-flush for unchanged-seed IOSurfaces (0 = seed-driven only). */
static TUNABLE(uint32_t, gSurfaceReflushMs, "gpu_surf_reflush_ms", 0);
/* Boot-arg gpu_surf_clean=1: use clean-only (dc cvac) for CPU->GPU IOSurface flushes when !b->seen (0 = dc civac). */
static TUNABLE(uint32_t, gSurfaceCleanOnly, "gpu_surf_clean", 1);
/* Boot-arg gpu_client_clean=1: clean-only (dc cvac) for small <=64KB dynamic staging/uniform client BOs (2 = all client BOs). */
static TUNABLE(uint32_t, gClientCleanOnly, "gpu_client_clean", 1);
/* Boot-arg gpu_client_hash=1: skip dc cvac for small <=64KB client BOs whose 128-bit content hash is unchanged. */
static TUNABLE(uint32_t, gClientHashSkip, "gpu_client_hash", 0);
static TUNABLE(uint32_t, gClientAdaptive, "gpu_client_adaptive", 1);

static inline void
gpuHashRange(const void * start, uint64_t size, uint64_t * out0, uint64_t * out1)
{
	const uint8_t * s = (const uint8_t *) start;
	uint64_t h0 = 0x243f6a8885a308d3ULL ^ size;
	uint64_t h1 = 0x13198a2e03707344ULL ^ (size << 7);
	uint64_t n = size;

	while (n >= 64) {
		uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
#if defined(__aarch64__)
		__asm__ volatile (
		    "prfm pldl1keep, [%8, #256]\n\t"
		    "ldp %0, %1, [%8]\n\t"
		    "ldp %2, %3, [%8, #16]\n\t"
		    "ldp %4, %5, [%8, #32]\n\t"
		    "ldp %6, %7, [%8, #48]"
		    : "=&r"(a0), "=&r"(a1), "=&r"(a2), "=&r"(a3),
		      "=&r"(a4), "=&r"(a5), "=&r"(a6), "=&r"(a7)
		    : "r"(s)
		    : "memory");
#else
		const uint64_t * q = (const uint64_t *) s;
		a0 = q[0]; a1 = q[1]; a2 = q[2]; a3 = q[3];
		a4 = q[4]; a5 = q[5]; a6 = q[6]; a7 = q[7];
#endif
		h0 = ((h0 ^ a0) * 0x9e3779b97f4a7c15ULL) + a2 + (a4 ^ (a6 >> 17));
		h1 = ((h1 + a1) * 0xbf58476d1ce4e5b9ULL) ^ (a3 + a5) ^ (a7 << 13);
		s += 64;
		n -= 64;
	}
	while (n >= 8) {
		uint64_t v;
		memcpy(&v, s, 8);
		h0 = (h0 ^ v) * 0x9e3779b97f4a7c15ULL;
		h1 = (h1 + v) * 0xbf58476d1ce4e5b9ULL;
		s += 8;
		n -= 8;
	}
	*out0 = h0;
	*out1 = h1;
}

static inline void
gpuCleanInvalidateRange(const void * start, uint64_t size)
{
	uintptr_t line = (uintptr_t) start & ~(uintptr_t) 63;
	uintptr_t end = (uintptr_t) start + (uintptr_t) size;

	for (; line < end; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
}

static inline void
gpuCleanRange(const void * start, uint64_t size)
{
	uintptr_t line = (uintptr_t) start & ~(uintptr_t) 63;
	uintptr_t end = (uintptr_t) start + (uintptr_t) size;

	for (; line < end; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
}

static inline void
gpuCacheBarrier(void)
{
	__asm__ volatile ("dsb sy" : : : "memory");
}

static IOLock * gGPULock;                       /* around everything that is the GPU's (hakios_gpu_...) */
static bool gGPUReported;
static bool gGPUCached;                         /* boot-arg gpu_cached=1 */

/* What the last seconds' submissions were and cost here, for the log. */
static struct {
	uint64_t since, flushing, waiting, taking, taking_user; /* times of the processor's clock */
	uint64_t flushed;                       /* bytes sent out of the cache */
	uint64_t flush_surf, flush_csmall, flush_clarge, flush_other;
	uint32_t submissions, commands, buffers, surfaces, userptrs, waits, over;
	uint32_t made, given_again, surf_hit;   /* buffers made, fKept hits, fSurfCache SMMU hits */
	uint32_t kept_miss_empty, kept_miss_flags, kept_miss_size;
	uint32_t made_bins[6];                  /* size histogram of new GEM BOs: <=16K, <=64K, <=256K, <=1M, <=4M, >4M */
	uint64_t making;                        /* ... and the time it took to make the others */
} gGPUStat;

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of while waiting. */
static bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	if (hakios_gpu_done(fence)) {
		return true;
	}
	if (milliseconds == 0 || __atomic_load_n(&gGPUReported, __ATOMIC_RELAXED)) {
		return false;
	}

	uint64_t began = mach_absolute_time(), patience, fast_window;

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	nanoseconds_to_absolutetime(2 * NSEC_PER_MSEC, &fast_window);
	IOLockUnlock(gGPULock);
	bool done = false;
	for (;;) {
		uint64_t elapsed = mach_absolute_time() - began;
		uint32_t step = elapsed < fast_window ? GPU_ASK_AGAIN_US : GPU_ASK_AGAIN_SLOW_US;

		hakios_gpu_wait_event(fence, step);
		if (hakios_gpu_done(fence)) {
			done = true;
			break;
		}
		if (mach_absolute_time() - began >= patience || __atomic_load_n(&gGPUReported, __ATOMIC_RELAXED)) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
	}
	IOLockLock(gGPULock);
	if (done) {
		gGPUStat.waits++;
		gGPUStat.waiting += mach_absolute_time() - began;
		return true;
	}
	if (milliseconds >= 1000 && !gGPUReported) {
		hakios_gpu_report("no answer");
		if (hakios_gpu_recover()) {
			IOLog("HakiosGPU: recovered GPU after hang (fence %u)\n", fence);
			return true;
		}
		gGPUReported = true;
	}
	return false;
}

bool
MiniIOSurfaceDrawnFence(MiniIOSurface * surface, uint32_t fence, uint64_t milliseconds)
{
	if (fence == 0) {
		fence = __atomic_load_n(&surface->drawn, __ATOMIC_ACQUIRE);
	}
	bool done = true;

	if (fence != 0 && gGPULock != NULL) {
		if (!hakios_gpu_ready() || hakios_gpu_done(fence)) {
			if (surface->scanoutPhys != 0) {
				__asm__ volatile ("dsb sy" ::: "memory");
			}
			return true;
		}
		IOLockLock(gGPULock);
		done = !hakios_gpu_ready() || gpuWait(fence, milliseconds);
		IOLockUnlock(gGPULock);
		if (done && surface->scanoutPhys != 0) {
			__asm__ volatile ("dsb sy" ::: "memory");
		}
	}
	return done;
}

bool
MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	return MiniIOSurfaceDrawnFence(surface, 0, milliseconds);
}

/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		hakios_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past.
 * Userspace (hakios-drm) passes CLOCK_MONOTONIC (uptime since XNU boot: calendar - boottime),
 * whereas mach_continuous_time() includes pre-boot CNTPCT_EL0 time (hundreds of seconds in ABL/xnuloader). */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	clock_sec_t cal_sec = 0, boot_sec = 0;
	clock_nsec_t cal_nsec = 0, boot_nsec = 0;
	uint64_t now_cont;
	int64_t now_mono, left, end;

	if (when->seconds == 0 && when->nanoseconds == 0) {
		return 0;
	}
	/* the seconds are the caller's: a number too big to be nanoseconds is a time far ahead (or far behind), not a wrapped one */
	if (__builtin_mul_overflow(when->seconds, (int64_t) NSEC_PER_SEC, &end) || __builtin_add_overflow(end, when->nanoseconds, &end)) {
		return when->seconds > 0 && when->nanoseconds >= 0 ? GPU_PATIENCE_MS : 0;
	}
	if (end <= 0) {
		return 0;                       /* (the clock's reading is never negative: this is past) */
	}
	clock_get_calendar_nanotime(&cal_sec, &cal_nsec);
	clock_get_boottime_nanotime(&boot_sec, &boot_nsec);
	now_mono = ((int64_t) cal_sec - (int64_t) boot_sec) * (int64_t) NSEC_PER_SEC + ((int64_t) cal_nsec - (int64_t) boot_nsec);
	left = end - now_mono;
	if (left > (int64_t) GPU_PATIENCE_MS * (int64_t) NSEC_PER_MSEC) {
		/* Caller may have used mach_continuous_time() instead of CLOCK_MONOTONIC */
		absolutetime_to_nanoseconds(mach_continuous_time(), &now_cont);
		int64_t left_cont = end - (int64_t) now_cont;

		if (left_cont >= 0 && left_cont <= (int64_t) GPU_PATIENCE_MS * (int64_t) NSEC_PER_MSEC) {
			left = left_cont;
		}
	}
	if (left <= 0) {
		return 0;
	}
	uint64_t ms = ((uint64_t) left + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC;
	return ms > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : ms;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("HakiosGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosGPUUserClient");
	setName("HakiosGPU");
	registerService();
	return true;
}

void
HakiosGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosGPU * gpu;
	uint32_t cached = 0;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	gGPULock = IOLockAlloc();
	gpu = OSTypeAlloc(HakiosGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosGPU: the service did not start\n");
	}
	gpu->release();
}

/* The run is ending (hakios.adreno.c): nobody is in the middle of anything when the GPU goes. */
void
HakiosGPUStop(void)
{
	IOLockLock(gGPULock);
	hakios_gpu_stop();
	IOLockUnlock(gGPULock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	MiniIOSurface *                 surface;        /* whose memory it is, when not its own */
	bool                            client;         /* the client's own pages */
	mach_vm_address_t               kremap;         /* the client's own pages (remapped into kernel_map so user vm_deallocate never blocks on wired_count) */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
	uint32_t                        createdFence;   /* fLastFence when allocated (for O(1) fence tracking) */
	uint32_t                        flushPos;       /* 1-based index in fFlushBos (0 = not tracked, bzero-safe) */
	uint64_t                        hash0, hash1;   /* last flushed 128-bit content hash for small client BOs */
	uint8_t                         cleanStreak;    /* consecutive unchanged submits (cold at >= 4) */
};

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	MiniIOSurface *                 surface;
	bool                            client;
	mach_vm_address_t               kremap;
	uint64_t                        address, size;
	uint32_t                        fence, flags;
};
#define GPU_LEFT                1024

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
	int32_t                         next, prev;
	uint8_t                         bucket;
	uint8_t                         zeroed;         /* 1 = already zeroed & flushed for gGPUKeep==2 */
};
#define GPU_KEPT                2048
#define GPU_KEPT_BUCKETS        6
#define GPU_KEPT_BYTES          (512ull << 20)
#define GPU_KEPT_SECONDS        300             /* keep warm >4M & slab BOs across short idles */
#define GPU_KEEP_FROM           PAGE_SIZE       /* bytes: recycle all page-sized+ command/staging/texture buffers */
static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 2);      /* boot-arg gpu_keep=0: none kept; 1: unclean; 2 (default): cleared on reuse */
static TUNABLE(uint32_t, gGPUSlab, "gpu_slab", 1);      /* boot-arg gpu_slab=1: quantize <=256KB GEM BOs to 16K/32K/64K/128K/256K tiers (default 1) */

static inline unsigned
keptBucketForSize(uint64_t size)
{
	if (size <= (16u << 10)) return 0;
	if (size <= (64u << 10)) return 1;
	if (size <= (256u << 10)) return 2;
	if (size <= (1u << 20)) return 3;
	if (size <= (4u << 20)) return 4;
	return 5;
}

/* Global cross-client pre-zeroed BO pool (all clients share one SMMU space; gGPUKeep==2 zeroes before reuse). */
static struct gpu_kept *        gKept;
static uint64_t                 gKeptBytes;
static int32_t                  gKeptFreeHead = -1;
static int32_t                  gKeptBucketHead[GPU_KEPT_BUCKETS];
static int32_t                  gKeptBucketTail[GPU_KEPT_BUCKETS];
static thread_call_t            gZeroCall;
static bool                     gZeroScheduled;
struct gpu_surf_kept {
	MiniIOSurface *                 surface;        /* NULL: free */
	IOMemoryDescriptor *            memory;
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
};
#define GPU_SURF_CACHE          256
#define GPU_SURF_CACHE_BYTES    (32ull << 20)
#define GPU_SURF_CACHE_SECONDS  8
static TUNABLE(uint32_t, gGPUSurfCache, "gpu_surf_cache", 1);

/*
 * Background GPU buffer pre-allocator ("spares", ported from ios-hyper BoardGPU.cpp):
 * Pre-allocates, zeroes, cache-cleans, and SMMU-maps recently seen 1-32 MB buffer sizes on a
 * background thread so first-time allocations (opening apps, Safari tabs, keyboard) never stall a 120 Hz frame.
 */
#define GPU_SPARE_SIZES         12u
#define GPU_SPARE_EACH          4u
#define GPU_SPARES              (GPU_SPARE_SIZES * GPU_SPARE_EACH)
#define GPU_SPARE_FROM          (64ull << 10)
#define GPU_SPARE_TO            (64ull << 20)
#define GPU_SPARE_BYTES         (256ull << 20)
#define GPU_SPARE_SECONDS       240u
#define GPU_SPARE_RUN           64u             /* pages mapped per lock acquisition */
static TUNABLE(uint32_t, gGPUSpare, "gpu_spare", 1);
static TUNABLE(uint32_t, gGPUFairMs, "gpu_fair_ms", 8);

struct gpu_spare_size {
	uint64_t        size;
	uint64_t        last;
	uint32_t        asked;
};
struct gpu_spare {
	IOBufferMemoryDescriptor * memory;
	uint8_t *       kernel;
	uint64_t        address;
	uint64_t        size;
	bool            making;
};
static struct gpu_spare_size gSpareSizes[GPU_SPARE_SIZES];
static struct gpu_spare      gSpares[GPU_SPARES];
static uint64_t              gSpareBytes;
static uint32_t              gSpareMade, gSpareGiven, gSpareMissed;
static uint64_t              gSpareLastMissSize;
static bool                  gSpareThreadStarted;
static volatile uint64_t     gGPUCompositorLastSubmit;
static uint64_t              gGPUFairWaits;

static void
spareAskedLocked(uint64_t size, bool missed)
{
	if (gGPUSpare == 0 || size < GPU_SPARE_FROM || size > GPU_SPARE_TO) {
		return;
	}
	struct gpu_spare_size * e = NULL, * least = NULL;
	for (uint32_t i = 0; i < GPU_SPARE_SIZES && e == NULL; i++) {
		struct gpu_spare_size * s = &gSpareSizes[i];
		if (s->size == size) {
			e = s;
		} else if (least == NULL || (least->size != 0 && (s->size == 0 || s->last < least->last))) {
			least = s;
		}
	}
	if (e == NULL) {
		if (!missed) {
			return;
		}
		e = least;
		e->size = size;
		e->asked = 0;
	}
	e->last = mach_absolute_time();
	if (missed) {
		e->asked++;
		gSpareMissed++;
		gSpareLastMissSize = size;
		if (size > (4ull << 20)) {
			IOLog("HakiosGPU: spare >4M miss size=%llu KB (asked=%u, pool=%llu/%llu MB)\n",
			    (unsigned long long)(size >> 10), e->asked,
			    (unsigned long long)(gSpareBytes >> 20), (unsigned long long)(GPU_SPARE_BYTES >> 20));
		}
	}
	IOLockWakeup(gGPULock, &gSpares, false);
}

static void
spareDropLocked(struct gpu_spare * s)
{
	if (hakios_gpu_ready()) {
		hakios_gpu_unmap(s->address, s->size);
		hakios_gpu_address_free(s->address, s->size);
	}
	if (s->memory != NULL) {
		s->memory->release();
		s->memory = NULL;
	}
	s->kernel = NULL;
	gSpareBytes -= s->size;
	s->size = 0;
}

static bool keepGlobal(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags, bool alreadyZeroed);

static void
prewarmKeptPool(uint64_t size, uint32_t flags, uint32_t count)
{
	for (uint32_t k = 0; k < count; k++) {
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(
		    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
		    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
		if (memory == NULL) {
			break;
		}
		if (memory->prepare() != kIOReturnSuccess) {
			memory->release();
			break;
		}
		uint8_t * kernel = (uint8_t *) memory->getBytesNoCopy();
		if (kernel == NULL) {
			memory->release();
			break;
		}
		if (gGPUCached) {
			hakios_gpu_to_memory(kernel, size);
		} else {
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		IOLockLock(gGPULock);
		uint64_t address = 0;
		bool ok = hakios_gpu_ready() && (address = hakios_gpu_address(size)) != 0;
		for (uint64_t offset = 0; ok && offset < size; ) {
			IOByteCount got = 0;
			addr64_t phys = memory->getPhysicalSegment(offset, &got, kIOMemoryMapperNone);
			uint64_t run = got > 0 ? MIN((uint64_t) got, size - offset) : PAGE_SIZE;
			run &= ~((uint64_t) PAGE_SIZE - 1);
			if (run == 0) run = PAGE_SIZE;
			ok = (phys != 0) && hakios_gpu_map_range(address + offset, phys, run,
			    false, false);
			offset += run;
		}
		if (ok) {
			if (!keepGlobal(memory, kernel, address, size, flags, true)) {
				hakios_gpu_unmap(address, size);
				hakios_gpu_address_free(address, size);
				memory->release();
			}
		} else {
			if (address != 0 && hakios_gpu_ready()) {
				hakios_gpu_unmap(address, size);
				hakios_gpu_address_free(address, size);
			}
			memory->release();
		}
		IOLockUnlock(gGPULock);
	}
}

static void
spareThread(__unused void * parameter, __unused wait_result_t result)
{
	/* P0-6: pre-warm unified RW small/medium CS & staging BOs in gKept off the critical path (~24 MB total) to absorb app-launch bursts. */
	if (gGPUKeep != 0) {
		prewarmKeptPool(32ull << 10, 0, 24);
		prewarmKeptPool(64ull << 10, 0, 128);
		prewarmKeptPool(128ull << 10, 0, 48);
		prewarmKeptPool(256ull << 10, 0, 224);
	}
	IOLockLock(gGPULock);
	/* v51 P0-6: pre-warm 32 MB, 48 MB and 64 MB BOs at startup in the 256 MB spare pool. */
	if (gSpareSizes[0].size == 0) {
		gSpareSizes[0].size = 32ull << 20;
		gSpareSizes[0].last = mach_absolute_time();
		gSpareSizes[0].asked = 1;
	}
	if (gSpareSizes[1].size == 0) {
		gSpareSizes[1].size = 48ull << 20;
		gSpareSizes[1].last = mach_absolute_time();
		gSpareSizes[1].asked = 1;
	}
	if (gSpareSizes[2].size == 0) {
		gSpareSizes[2].size = 64ull << 20;
		gSpareSizes[2].last = mach_absolute_time();
		gSpareSizes[2].asked = 1;
	}
	for (;;) {
		uint64_t now = mach_absolute_time(), old = 0, size = 0;
		AbsoluteTime deadline;
		struct gpu_spare * slot = NULL;

		nanoseconds_to_absolutetime((uint64_t)GPU_SPARE_SECONDS * NSEC_PER_SEC, &old);
		for (uint32_t i = 0; i < GPU_SPARE_SIZES; i++) {
			if (gSpareSizes[i].size != 0 && now - gSpareSizes[i].last > old) {
				bzero(&gSpareSizes[i], sizeof(gSpareSizes[i]));
			}
		}
		for (uint32_t i = 0; i < GPU_SPARES; i++) {
			if (gSpares[i].memory == NULL || gSpares[i].making) {
				continue;
			}
			bool wanted = false;
			for (uint32_t j = 0; j < GPU_SPARE_SIZES; j++) {
				if (gSpareSizes[j].size == gSpares[i].size) {
					wanted = true;
					break;
				}
			}
			if (!wanted) {
				spareDropLocked(&gSpares[i]);
			}
		}
		for (uint32_t j = 0; size == 0 && j < GPU_SPARE_SIZES && hakios_gpu_ready(); j++) {
			struct gpu_spare_size * e = &gSpareSizes[j];
			if (e->size == 0 || gSpareBytes + e->size > GPU_SPARE_BYTES) {
				continue;
			}
			uint32_t have = 0;
			for (uint32_t i = 0; i < GPU_SPARES; i++) {
				if ((gSpares[i].memory != NULL || gSpares[i].making) && gSpares[i].size == e->size) {
					have++;
				}
			}
			uint32_t want = e->asked < GPU_SPARE_EACH ? e->asked : GPU_SPARE_EACH;
			if (have < want) {
				size = e->size;
			}
		}
		for (uint32_t i = 0; size != 0 && slot == NULL && i < GPU_SPARES; i++) {
			if (gSpares[i].memory == NULL && !gSpares[i].making) {
				slot = &gSpares[i];
			}
		}
		if (slot == NULL) {
			/* v47: Background refill of 64K kept pool so App Switcher bursts never hit cold allocs. */
			if (gGPUKeep != 0 && gKept != NULL && hakios_gpu_ready() && gKeptBytes + (4ull << 20) <= GPU_KEPT_BYTES) {
				uint32_t have64 = 0;
				for (int32_t k = gKeptBucketHead[keptBucketForSize(64ull << 10)]; k >= 0; k = gKept[k].next) {
					if (gKept[k].size == (64ull << 10) && gKept[k].flags == 0) {
						have64++;
					}
				}
				if (have64 < 48) {
					uint32_t need64 = 96u - have64;
					IOLockUnlock(gGPULock);
					prewarmKeptPool(64ull << 10, 0, need64);
					IOLockLock(gGPULock);
					continue;
				}
				/* v50 P0-7: Background refill of 256K kept pool to eliminate cold 256K alloc bursts. */
				if (gKeptBytes + (16ull << 20) <= GPU_KEPT_BYTES) {
					uint32_t have256 = 0;
					for (int32_t k = gKeptBucketHead[keptBucketForSize(256ull << 10)]; k >= 0; k = gKept[k].next) {
						if (gKept[k].size == (256ull << 10) && gKept[k].flags == 0) {
							have256++;
						}
					}
					if (have256 < 32) {
						uint32_t need256 = 64u - have256;
						IOLockUnlock(gGPULock);
						prewarmKeptPool(256ull << 10, 0, need256);
						IOLockLock(gGPULock);
						continue;
					}
				}
			}
			clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
			(void) IOLockSleepDeadline(gGPULock, &gSpares, deadline, THREAD_UNINT);
			continue;
		}
		slot->making = true;
		slot->size = size;
		gSpareBytes += size;
		IOLockUnlock(gGPULock);

		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(
		    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
		    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
		uint8_t * kernel = NULL;
		if (memory != NULL) {
			if (memory->prepare() != kIOReturnSuccess) {
				memory->release();
				memory = NULL;
			} else {
				kernel = (uint8_t *) memory->getBytesNoCopy();
				if (kernel != NULL) {
					if (gGPUCached) {
						hakios_gpu_to_memory(kernel, size);
					} else {
						__asm__ volatile ("dsb sy" ::: "memory");
					}
				}
			}
		}
		uint64_t address = 0;
		bool mapped = (memory != NULL && kernel != NULL);

		IOLockLock(gGPULock);
		if (mapped && (!hakios_gpu_ready() || (address = hakios_gpu_address(size)) == 0)) {
			mapped = false;
		}
		uint32_t pagesInChunk = 0;
		for (uint64_t offset = 0; mapped && offset < size; ) {
			IOByteCount got = 0;
			addr64_t phys = memory->getPhysicalSegment(offset, &got, kIOMemoryMapperNone);
			uint64_t run = got > 0 ? MIN((uint64_t) got, size - offset) : PAGE_SIZE;
			run &= ~((uint64_t) PAGE_SIZE - 1);
			if (run == 0) run = PAGE_SIZE;
			mapped = (phys != 0) && hakios_gpu_map_range(address + offset, phys, run, false, false);
			offset += run;
			pagesInChunk += (uint32_t)(run >> 12);
			if (mapped && pagesInChunk >= GPU_SPARE_RUN && offset < size) {
				hakios_gpu_mapped();
				pagesInChunk = 0;
				IOLockUnlock(gGPULock);
				IOLockLock(gGPULock);
				mapped = hakios_gpu_ready();
			}
		}
		if (mapped) {
			hakios_gpu_mapped();
			slot->memory = memory;
			slot->kernel = kernel;
			slot->address = address;
			slot->making = false;
			gSpareMade++;
		} else {
			if (address != 0 && hakios_gpu_ready()) {
				hakios_gpu_unmap(address, size);
				hakios_gpu_address_free(address, size);
			}
			if (memory != NULL) {
				memory->release();
			}
			slot->size = 0;
			slot->making = false;
			gSpareBytes -= size;
			clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
			(void) IOLockSleepDeadline(gGPULock, &gSpareMade, deadline, THREAD_UNINT);
		}
	}
}

class HakiosGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosGPUUserClient);

	task_t                  fTask;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	struct gpu_left *       fLeft;
	uint32_t                fLeftCount;

	struct gpu_surf_kept *  fSurfCache;
	uint64_t                fSurfCacheBytes;
	IOLock *                fSubmitLock;
	struct msm_gem_submit_bo *  fSubmitBos;
	uint32_t                fSubmitBosCap;
	struct msm_gem_submit_cmd * fSubmitCmds;
	uint32_t *              fSubmitCmdHandles;
	uint64_t *              fSubmitAddrs;
	uint32_t *              fSubmitWords;
	uint32_t *              fFlushBos;              /* compact list of dirty/surface/client BO indices in fBuffers */
	uint32_t                fFlushCount;
	uint32_t                fLastFence;             /* last fence submitted via fastList (O(1) for non-tracked WC BOs) */
	bool                    fHasScanoutSurface;

	bool                    fClosing;

	struct gpu_buffer * buffer(uint32_t handle);
	void trackFlushBo(struct gpu_buffer * b);
	void untrackFlushBo(struct gpu_buffer * b);
	uint32_t effectiveFence(const struct gpu_buffer * b) const;
	void flushOneBo(struct gpu_buffer * b, uint64_t began, uint64_t again);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle);
	void freeBuffer(struct gpu_buffer * b);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags, bool alreadyZeroed = false);
	void unlinkKept(struct gpu_kept * k);
	void dropKept(struct gpu_kept * k);
	static void zeroKeptFired(thread_call_param_t self, thread_call_param_t unused);
	void zeroKept(void);
	bool keepSurface(MiniIOSurface * surface, IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size);
	void dropSurfKept(struct gpu_surf_kept * k);
	void reap(void);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct hakios_surface * request);
	IOReturn userBuffer(struct hakios_user_memory * request);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	IOReturn show(const struct hakios_show * request);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPUUserClient, IOUserClient);

bool
HakiosGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

static uint32_t gGPUActiveClients;

bool
HakiosGPUUserClient::start(IOService * provider)
{
	if (!hakios_gpu_ready()) {
		IOLog("HakiosGPU: client start refused: GPU not ready (active=%u)\n", gGPUActiveClients);
		return false;
	}
	if (!IOUserClient::start(provider)) {
		IOLog("HakiosGPU: client IOUserClient::start failed (active=%u)\n", gGPUActiveClients);
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	fLeft = IONewZero(struct gpu_left, GPU_LEFT);
	fSurfCache = IONewZero(struct gpu_surf_kept, GPU_SURF_CACHE);
	fSubmitLock = IOLockAlloc();
	fSubmitCmds = IONew(struct msm_gem_submit_cmd, GPU_SUBMIT_CMDS);
	fSubmitCmdHandles = IONew(uint32_t, GPU_SUBMIT_CMDS);
	fSubmitAddrs = IONew(uint64_t, GPU_SUBMIT_CMDS);
	fSubmitWords = IONew(uint32_t, GPU_SUBMIT_CMDS);
	fFlushBos = IONew(uint32_t, GPU_BUFFERS);
	if (fBuffers == NULL || fLeft == NULL || fSurfCache == NULL || fSubmitLock == NULL ||
	    fSubmitCmds == NULL || fSubmitCmdHandles == NULL || fSubmitAddrs == NULL || fSubmitWords == NULL || fFlushBos == NULL) {
		return false;
	}
	IOLockLock(gGPULock);
	if (gKept == NULL) {
		gKept = IONewZero(struct gpu_kept, GPU_KEPT);
		if (gKept != NULL) {
			for (unsigned b = 0; b < GPU_KEPT_BUCKETS; b++) {
				gKeptBucketHead[b] = -1;
				gKeptBucketTail[b] = -1;
			}
			gKeptFreeHead = 0;
			for (int32_t i = 0; i < GPU_KEPT; i++) {
				gKept[i].next = (i + 1 < GPU_KEPT) ? (i + 1) : -1;
				gKept[i].prev = -1;
			}
			gZeroCall = thread_call_allocate(&HakiosGPUUserClient::zeroKeptFired, NULL);
			gZeroScheduled = false;
		}
	}
	if (gGPUSpare != 0 && !gSpareThreadStarted) {
		thread_t sth = THREAD_NULL;
		if (kernel_thread_start(spareThread, NULL, &sth) == KERN_SUCCESS) {
			gSpareThreadStarted = true;
			thread_deallocate(sth);
		}
	}
	gGPUActiveClients++;
	IOLockUnlock(gGPULock);
	fClosing = false;
	return true;
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
void
HakiosGPUUserClient::trackFlushBo(struct gpu_buffer * b)
{
	if (b->flushPos == 0 && fFlushBos != NULL && fFlushCount < GPU_BUFFERS) {
		fFlushBos[fFlushCount++] = (uint32_t) (b - fBuffers);
		b->flushPos = fFlushCount;
	}
}

void
HakiosGPUUserClient::untrackFlushBo(struct gpu_buffer * b)
{
	if (b->flushPos != 0) {
		uint32_t pos = b->flushPos - 1;
		uint32_t idx = (uint32_t) (b - fBuffers);
		if (pos < fFlushCount && fFlushBos[pos] == idx) {
			uint32_t last = fFlushBos[--fFlushCount];
			if (pos < fFlushCount) {
				fFlushBos[pos] = last;
				fBuffers[last].flushPos = pos + 1;
			}
		}
		b->flushPos = 0;
	}
}

uint32_t
HakiosGPUUserClient::effectiveFence(const struct gpu_buffer * b) const
{
	uint32_t f = b->fence;
	if (b->flushPos == 0 && fLastFence != 0 && (int32_t) (fLastFence - b->createdFence) > 0) {
		if (f == 0 || (int32_t) (fLastFence - f) > 0) {
			f = fLastFence;
		}
	}
	return f;
}

void
HakiosGPUUserClient::freeBuffer(struct gpu_buffer * slot)
{
	/*
	 * gpuWait() below lets go of the lock: take the buffer out of its handle first and work on a copy, so that
	 * a second close of the same handle (or the client's closing) cannot free the same memory and address twice.
	 */
	uint32_t bfence = effectiveFence(slot);
	untrackFlushBo(slot);
	struct gpu_buffer saved = *slot;
	saved.fence = bfence;
	struct gpu_buffer * b = &saved;

	slot->memory = NULL;
	slot->surface = NULL;
	slot->client = false;
	fBufferCount--;
	fBufferBytes -= b->size;

	uint32_t fence = b->fence;
	if (fence == 0 && fLastFence != 0 && fLastFence != b->createdFence) {
		fence = fLastFence;
	}
	bool busy = hakios_gpu_ready() && fence != 0 && !hakios_gpu_done(fence);
	/* Only stall synchronously if pages are wired directly in fTask's vm_map (fallback path when kremap == 0). */
	bool must_unwire = (b->client && b->kremap == 0) ||
	    (b->surface != NULL && b->surface->client != NULL && b->surface->clientKRemap == 0);

	if (busy && (must_unwire || fLeftCount == GPU_LEFT)) {
		busy = !gpuWait(fence, 1000);           /* (nowhere to keep it, or client vm_map wiring must drop now) */
	}
	if (busy && !must_unwire && fLeftCount < GPU_LEFT) {
		struct gpu_left * left = &fLeft[fLeftCount++];

		left->memory = b->memory;
		left->surface = b->surface;
		left->client = b->client;
		left->kremap = b->kremap;
		left->address = b->address;
		left->size = b->size;
		left->fence = fence;
		left->flags = b->flags;
	} else {
		if (busy) {
			static uint32_t said;

			if (b->surface == NULL) {
				b->memory->retain();
			} else {
				b->surface->memory->retain();
			}
			if (said++ < 8) {
				IOLog("HakiosGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
			}
		} else if (b->surface == NULL && !b->client && hakios_gpu_ready() &&
		    keep(b->memory, b->kernel, b->address, b->size, b->flags)) {
			b->memory = NULL;               /* (now the kept one's) */
		} else if (b->surface != NULL && !b->client && hakios_gpu_ready() &&
		    keepSurface(b->surface, b->memory, b->kernel, b->address, b->size)) {
			b->memory = NULL;
			b->surface = NULL;
		} else if (hakios_gpu_ready()) {
			hakios_gpu_unmap(b->address, b->size);
			hakios_gpu_address_free(b->address, b->size);
		}
		if (b->memory != NULL) {
			if (b->client && !busy) {
				b->memory->complete();
			}
			b->memory->release();
		}
		if (b->kremap != 0 && !busy) {
			vm_deallocate(kernel_map, b->kremap, b->size);
		}
		if (b->surface != NULL) {
			MiniIOSurfaceDrop(b->surface);
		}
	}
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
HakiosGPUUserClient::reap(void)
{
	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];

		if (hakios_gpu_ready() && !hakios_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (left->surface == NULL && !left->client && hakios_gpu_ready() &&
		    keep(left->memory, NULL, left->address, left->size, left->flags)) {
			left->memory = NULL;
		} else if (left->surface != NULL && !left->client && hakios_gpu_ready() &&
		    keepSurface(left->surface, left->memory, left->surface->kpixels, left->address, left->size)) {
			left->memory = NULL;
			left->surface = NULL;
		} else if (hakios_gpu_ready()) {
			hakios_gpu_unmap(left->address, left->size);
			hakios_gpu_address_free(left->address, left->size);
		}
		if (left->memory != NULL) {
			if (left->client) {
				left->memory->complete();
			}
			left->memory->release();
		}
		if (left->kremap != 0) {
			vm_deallocate(kernel_map, left->kremap, left->size);
		}
		if (left->surface != NULL) {
			MiniIOSurfaceDrop(left->surface);
		}
		*left = fLeft[--fLeftCount];
	}
}

IOReturn
HakiosGPUUserClient::clientClose(void)
{
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		fClosing = true;
		/* what the client had the GPU do last may still be going on, in these buffers */
		if (hakios_gpu_ready()) {
			gpuWait(hakios_gpu_last(), 1000);
		}
		for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL) {
				freeBuffer(&fBuffers[i]);
			}
		}
		reap();
		if (fSurfCache != NULL) {
			for (uint32_t i = 0; i < GPU_SURF_CACHE; i++) {
				dropSurfKept(&fSurfCache[i]);
			}
		}
		if (fLeftCount != 0) {
			IOLog("HakiosGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		}
		if (gGPUActiveClients > 0) {
			gGPUActiveClients--;
		}
		IOLockUnlock(gGPULock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosGPUUserClient::free(void)
{

	if (fSubmitBos != NULL) {
		IODelete(fSubmitBos, struct msm_gem_submit_bo, fSubmitBosCap);
		fSubmitBos = NULL;
		fSubmitBosCap = 0;
	}
	if (fSubmitCmds != NULL) {
		IODelete(fSubmitCmds, struct msm_gem_submit_cmd, GPU_SUBMIT_CMDS);
		fSubmitCmds = NULL;
	}
	if (fSubmitCmdHandles != NULL) {
		IODelete(fSubmitCmdHandles, uint32_t, GPU_SUBMIT_CMDS);
		fSubmitCmdHandles = NULL;
	}
	if (fSubmitAddrs != NULL) {
		IODelete(fSubmitAddrs, uint64_t, GPU_SUBMIT_CMDS);
		fSubmitAddrs = NULL;
	}
	if (fSubmitWords != NULL) {
		IODelete(fSubmitWords, uint32_t, GPU_SUBMIT_CMDS);
		fSubmitWords = NULL;
	}
	if (fFlushBos != NULL) {
		IODelete(fFlushBos, uint32_t, GPU_BUFFERS);
		fFlushBos = NULL;
		fFlushCount = 0;
	}
	if (fSubmitLock != NULL) {
		IOLockFree(fSubmitLock);
		fSubmitLock = NULL;
	}

	if (fSurfCache != NULL) {
		IODelete(fSurfCache, struct gpu_surf_kept, GPU_SURF_CACHE);
		fSurfCache = NULL;
		fSurfCacheBytes = 0;
	}
	if (fLeft != NULL) {
		IODelete(fLeft, struct gpu_left, GPU_LEFT);
		fLeft = NULL;
		fLeftCount = 0;
	}
	if (fBuffers != NULL) {
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	IOUserClient::free();
}

struct gpu_buffer *
HakiosGPUUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16) {
			IOLog("HakiosGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
HakiosGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle)
{
	struct gpu_buffer * b = NULL;
	bool mapped = true;

	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	if (b == NULL || (b->address = hakios_gpu_address(size)) == 0) {
		IOLog("HakiosGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		return NULL;
	}
	for (uint64_t offset = 0; offset < size && mapped;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);

		if (phys == 0 || length < 4096) {
			mapped = false;
			break;
		}
		uint64_t run = MIN((uint64_t) length, size - offset) & ~4095ULL;
		bool mapReadOnly = (gGPUKeep == 0) && ((flags & MSM_BO_GPU_READONLY) != 0);
		mapped = hakios_gpu_map_range(b->address + offset, phys, run, mapReadOnly, (flags & MSM_BO_SCANOUT_UNCACHED) != 0);
		offset += run;
	}
	hakios_gpu_mapped();
	if (!mapped) {
		hakios_gpu_unmap(b->address, size);
		hakios_gpu_address_free(b->address, size);
		IOLog("HakiosGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->fence = 0;
	b->createdFence = fLastFence;
	b->flushPos = 0;
	b->surface = NULL;
	b->client = false;
	b->kremap = 0;
	fBufferCount++;
	fBufferBytes += size;
	return b;
}

/* With the lock held. */
static void
unlinkKeptGlobal(struct gpu_kept * k)
{
	int32_t idx = (int32_t) (k - gKept);
	unsigned b = k->bucket;

	if (k->prev >= 0) {
		gKept[k->prev].next = k->next;
	} else {
		gKeptBucketHead[b] = k->next;
	}
	if (k->next >= 0) {
		gKept[k->next].prev = k->prev;
	} else {
		gKeptBucketTail[b] = k->prev;
	}
	k->next = gKeptFreeHead;
	k->prev = -1;
	gKeptFreeHead = idx;
}

static void
dropKeptGlobal(struct gpu_kept * k)
{
	if (k->memory == NULL) {
		return;
	}
	unlinkKeptGlobal(k);
	if (hakios_gpu_ready()) {
		hakios_gpu_unmap(k->address, k->size);
		hakios_gpu_address_free(k->address, k->size);
	}
	k->memory->release();
	k->memory = NULL;
	gKeptBytes -= k->size;
}

static bool
keepGlobal(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags, bool alreadyZeroed)
{
	if (gGPUKeep == 0 || gKept == NULL || size < GPU_KEEP_FROM || size > GPU_KEPT_BYTES / 4 || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	while (gKeptFreeHead < 0 || gKeptBytes + size > GPU_KEPT_BYTES) {
		int32_t victim = -1;
		/* Prefer evicting LRU from mid buckets (3..4) before permanent slab buckets (0..2) and >4M RT bucket (5). */
		static const int order[GPU_KEPT_BUCKETS] = { 3, 4, 5, 2, 1, 0 };
		for (int i = 0; i < GPU_KEPT_BUCKETS; i++) {
			int b = order[i];
			if (gKeptBucketTail[b] >= 0) {
				victim = gKeptBucketTail[b];
				break;
			}
		}
		if (victim < 0) {
			return false;
		}
		dropKeptGlobal(&gKept[victim]);
	}
	int32_t idx = gKeptFreeHead;
	struct gpu_kept * place = &gKept[idx];
	gKeptFreeHead = place->next;

	unsigned cls = keptBucketForSize(size);
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->since = mach_absolute_time();
	place->bucket = (uint8_t) cls;
	place->zeroed = (alreadyZeroed || gGPUKeep != 2) ? 1 : 0;
	place->prev = -1;
	place->next = gKeptBucketHead[cls];
	if (gKeptBucketHead[cls] >= 0) {
		gKept[gKeptBucketHead[cls]].prev = idx;
	} else {
		gKeptBucketTail[cls] = idx;
	}
	gKeptBucketHead[cls] = idx;
	gKeptBytes += size;
	if (!place->zeroed && gZeroCall != NULL && !gZeroScheduled) {
		gZeroScheduled = true;
		thread_call_enter(gZeroCall);
	}
	return true;
}

void
HakiosGPUUserClient::unlinkKept(struct gpu_kept * k)
{
	unlinkKeptGlobal(k);
}

void
HakiosGPUUserClient::dropKept(struct gpu_kept * k)
{
	dropKeptGlobal(k);
}

bool
HakiosGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags, bool alreadyZeroed)
{
	return keepGlobal(memory, kernel, address, size, flags, alreadyZeroed);
}

void
HakiosGPUUserClient::zeroKeptFired(thread_call_param_t self, thread_call_param_t unused)
{
	(void) self;
	(void) unused;
	for (;;) {
		IOMemoryDescriptor * memory = NULL;
		uint8_t * kernel = NULL;
		uint64_t address = 0, size = 0;
		uint32_t flags = 0;

		IOLockLock(gGPULock);
		if (gKept == NULL) {
			gZeroScheduled = false;
			IOLockUnlock(gGPULock);
			return;
		}
		struct gpu_kept * target = NULL;
		for (unsigned b = 0; b < GPU_KEPT_BUCKETS && target == NULL; b++) {
			for (int32_t cur = gKeptBucketHead[b]; cur >= 0; cur = gKept[cur].next) {
				if (gKept[cur].memory != NULL && !gKept[cur].zeroed && gKept[cur].kernel != NULL) {
					target = &gKept[cur];
					break;
				}
			}
		}
		if (target == NULL) {
			gZeroScheduled = false;
			IOLockUnlock(gGPULock);
			return;
		}
		memory = target->memory;
		kernel = target->kernel;
		address = target->address;
		size = target->size;
		flags = target->flags;
		unlinkKeptGlobal(target);
		target->memory = NULL;
		gKeptBytes -= size;
		IOLockUnlock(gGPULock);

		/* Clear off the gemNew() critical path; WC memory only needs dsb sy, not 64MB of dc civac. */
		bzero(kernel, (size_t) size);
		if (gGPUCached) {
			hakios_gpu_to_memory(kernel, size);
		} else {
			__asm__ volatile ("dsb sy" ::: "memory");
		}

		IOLockLock(gGPULock);
		if (!hakios_gpu_ready() || !keepGlobal(memory, kernel, address, size, flags, true)) {
			if (hakios_gpu_ready()) {
				hakios_gpu_unmap(address, size);
				hakios_gpu_address_free(address, size);
			}
			memory->release();
		}
		IOLockUnlock(gGPULock);
	}
}

void
HakiosGPUUserClient::zeroKept(void)
{
	zeroKeptFired(NULL, NULL);
}

void
HakiosGPUUserClient::dropSurfKept(struct gpu_surf_kept * k)
{
	if (k->surface == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		hakios_gpu_unmap(k->address, k->size);
		hakios_gpu_address_free(k->address, k->size);
	}
	if (k->memory != NULL) {
		k->memory->release();
		k->memory = NULL;
	}
	MiniIOSurfaceDrop(k->surface);
	k->surface = NULL;
	fSurfCacheBytes -= k->size;
}

bool
HakiosGPUUserClient::keepSurface(MiniIOSurface * surface, IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size)
{
	/* Never cache direct-scanout surfaces in fSurfCache: keeping them alive pins scarce DRAM/cont_splash scanout slots for 30s. */
	if (gGPUSurfCache == 0 || fSurfCache == NULL || surface == NULL || surface->scanoutPhys != 0 ||
	    memory == NULL || size == 0 || size > GPU_SURF_CACHE_BYTES / 2) {
		return false;
	}
	struct gpu_surf_kept * place = NULL;
	for (;;) {
		struct gpu_surf_kept * oldest = NULL;
		place = NULL;
		for (uint32_t i = 0; i < GPU_SURF_CACHE; i++) {
			if (fSurfCache[i].surface == NULL) {
				place = place != NULL ? place : &fSurfCache[i];
			} else if (oldest == NULL || fSurfCache[i].since < oldest->since) {
				oldest = &fSurfCache[i];
			}
		}
		if (place != NULL && fSurfCacheBytes + size <= GPU_SURF_CACHE_BYTES) {
			break;
		}
		if (oldest == NULL) {
			return false;
		}
		dropSurfKept(oldest);
	}
	place->surface = surface;
	place->memory = memory;
	place->kernel = kernel;
	place->address = address;
	place->size = size;
	place->since = mach_absolute_time();
	fSurfCacheBytes += size;
	return true;
}

IOReturn
HakiosGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t size = round_page_64(request->size), began = mach_absolute_time();
	struct gpu_buffer * b;
	IOBufferMemoryDescriptor * memory;

	if (size == 0 || size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	if (gGPUSlab != 0 && size <= (4u << 20)) {
		if (size <= (16u << 10)) size = 16u << 10;
		else if (size <= (32u << 10)) size = 32u << 10;
		else if (size <= (64u << 10)) size = 64u << 10;
		else if (size <= (128u << 10)) size = 128u << 10;
		else if (size <= (256u << 10)) size = 256u << 10;
		else if (size <= (512u << 10)) size = 512u << 10;
		else if (size <= (1u << 20)) size = 1u << 20;
		else if (size <= (2u << 20)) size = 2u << 20;
		else size = 4u << 20;
	}
	/*
	 * Reclaim any GPU-completed buffers from fLeft before searching fKept, then do an O(1)
	 * MRU lookup in the matching size bucket (bounded scan for exact/tight best-fit).
	 */
	IOLockLock(gGPULock);
	if (fLeftCount != 0) {
		reap();
	}
	struct gpu_kept * exact = NULL;
	struct gpu_kept * bestFit = NULL;
	uint64_t old, maxFit = size + MAX(size >> 1, (uint64_t)(128u << 10));
	unsigned cls = keptBucketForSize(size);

	nanoseconds_to_absolutetime(GPU_KEPT_SECONDS * NSEC_PER_SEC, &old);
	/* Lazily expire stale mid-sized buckets only under memory pressure (>256 MB kept); keep 64K/256K and >4M warm. */
	if (gKept != NULL && gKeptBytes > (GPU_KEPT_BYTES / 2)) {
		for (unsigned b = 3; b < GPU_KEPT_BUCKETS - 1; b++) {
			int32_t tail = gKeptBucketTail[b];
			if (tail >= 0 && began - gKept[tail].since > old) {
				dropKeptGlobal(&gKept[tail]);
			}
		}
	}
	/* Search matching bucket (and next bucket if maxFit crosses boundary), preferring pre-zeroed BOs. */
	unsigned lastCls = (cls + 1 < GPU_KEPT_BUCKETS && keptBucketForSize(maxFit) > cls) ? cls + 1 : cls;
	bool sawAny = false, sawFlagMismatch = false;
	for (unsigned c = cls; gKept != NULL && c <= lastCls && (exact == NULL || !exact->zeroed); c++) {
		unsigned steps = 0;
		for (int32_t cur = gKeptBucketHead[c]; cur >= 0 && steps < 128; cur = gKept[cur].next, steps++) {
			struct gpu_kept * k = &gKept[cur];
			sawAny = true;
			if (((k->flags ^ request->flags) & MSM_BO_SCANOUT_UNCACHED) != 0) {
				sawFlagMismatch = true;
				continue;
			}
			if (k->size == size) {
				if (exact == NULL || (!exact->zeroed && k->zeroed)) {
					exact = k;
					if (exact->zeroed) {
						break;
					}
				}
			} else if (k->size > size && k->size <= maxFit) {
				if (bestFit == NULL || (!bestFit->zeroed && k->zeroed) ||
				    (bestFit->zeroed == k->zeroed && k->size < bestFit->size)) {
					bestFit = k;
				}
			}
		}
	}
	struct gpu_kept * found = exact != NULL ? exact : bestFit;
	if (found == NULL && gGPUSpare != 0 && (request->flags & MSM_BO_SCANOUT_UNCACHED) == 0 &&
	    size >= GPU_SPARE_FROM && size <= GPU_SPARE_TO) {
		for (uint32_t i = 0; i < GPU_SPARES; i++) {
			if (gSpares[i].memory != NULL && !gSpares[i].making && gSpares[i].size == size) {
				for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
					uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;
					if (fBuffers[h].memory == NULL) {
						b = &fBuffers[h];
						bzero(b, sizeof(*b));
						b->memory = gSpares[i].memory;
						b->kernel = gSpares[i].kernel;
						b->address = gSpares[i].address;
						b->size = gSpares[i].size;
						b->flags = request->flags;
						b->createdFence = fLastFence;
						fNextBuffer = h + 1;
						fBufferCount++;
						fBufferBytes += b->size;
						request->handle = h + 1;
						gSpares[i].memory = NULL;
						gSpares[i].kernel = NULL;
						gSpareBytes -= gSpares[i].size;
						gSpares[i].size = 0;
						gSpareGiven++;
						spareAskedLocked(size, false);
						IOLockUnlock(gGPULock);
						return kIOReturnSuccess;
					}
				}
				break;
			}
		}
		spareAskedLocked(size, true);
	}
	if (found == NULL) {
		if (!sawAny) gGPUStat.kept_miss_empty++;
		else if (sawFlagMismatch) gGPUStat.kept_miss_flags++;
		else gGPUStat.kept_miss_size++;
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			uint64_t keptSize = found->size;
			bool wasZeroed = (found->zeroed != 0);
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = keptSize;
			b->flags = request->flags;
			b->createdFence = fLastFence;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += keptSize;
			request->handle = h + 1;
			unlinkKeptGlobal(found);
			found->memory = NULL;
			gKeptBytes -= keptSize;
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			if (gGPUKeep == 2 && !wasZeroed) {
				bzero(b->kernel, (size_t) b->size);
				if (gGPUCached) {
					hakios_gpu_to_memory(b->kernel, b->size);
				} else {
					__asm__ volatile ("dsb sy" ::: "memory");
				}
			}
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(gGPULock);
	/* (the memory comes zeroed, and making it write-combined pushes the zeroes out of the cache) */
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
	    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
	if (memory == NULL) {
		IOLog("HakiosGPU: no memory for a buffer of %llu bytes (%u buffers, %llu MB with this client)\n", size, fBufferCount,
		    fBufferBytes >> 20);
		return kIOReturnNoMemory;
	}
	if (gGPUCached) {
		hakios_gpu_to_memory(memory->getBytesNoCopy(), size);
	}

	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = (uint8_t *) memory->getBytesNoCopy();
		gGPUStat.made++;
		if (size <= (16u << 10)) gGPUStat.made_bins[0]++;
		else if (size <= (64u << 10)) gGPUStat.made_bins[1]++;
		else if (size <= (256u << 10)) gGPUStat.made_bins[2]++;
		else if (size <= (1u << 20)) gGPUStat.made_bins[3]++;
		else if (size <= (4u << 20)) gGPUStat.made_bins[4]++;
		else {
			gGPUStat.made_bins[5]++;
			IOLog("HakiosGPU: >4M alloc size=%llu KB flags=%#x\n", (unsigned long long)(size >> 10), request->flags);
		}
		gGPUStat.making += mach_absolute_time() - began;
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h). The surface is held for as long as the buffer is there. A surface
 * that is a buffer of this client's already is that buffer again, as with Linux's handles: so
 * the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kHakiosDescribe), no buffer is made.
 */
IOReturn
HakiosGPUUserClient::surfaceBuffer(struct hakios_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct gpu_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size, began = mach_absolute_time();

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		/* (memory of a program's own with a surface made around it: not in whole pages, and seldom in rows the GPU takes) */
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	size = round_page_64(s->info.allocSize);
	uint64_t pixelOff = s->scanoutPhys != 0 ? 0 : PAGE_SIZE;
	memory = IOSubMemoryDescriptor::withSubRange(s->memory, pixelOff, size, kIODirectionInOut);
	if (memory == NULL || size == 0 || size > GPU_BUFFER_MAX) {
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
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b == NULL && fSurfCache != NULL) {
		uint64_t oldSurf;
		nanoseconds_to_absolutetime(GPU_SURF_CACHE_SECONDS * NSEC_PER_SEC, &oldSurf);
		for (uint32_t i = 0; i < GPU_SURF_CACHE; i++) {
			struct gpu_surf_kept * k = &fSurfCache[i];
			if (k->surface == NULL) {
				continue;
			}
			if (k->surface == s && k->size == size) {
				for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
					uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;
					if (fBuffers[h].memory == NULL) {
						b = &fBuffers[h];
						bzero(b, sizeof(*b));
						b->memory = k->memory;
						b->kernel = k->kernel;
						b->address = k->address;
						b->size = k->size;
						b->flags = s->scanoutPhys != 0 ? MSM_BO_SCANOUT_UNCACHED : 0;
						if (s->scanoutPhys != 0) {
							fHasScanoutSurface = true;
						}
						b->surface = k->surface;
						b->createdFence = fLastFence;
						fNextBuffer = h + 1;
						fBufferCount++;
						fBufferBytes += k->size;
						request->handle = h + 1;
						fSurfCacheBytes -= k->size;
						k->surface = NULL;
						k->memory = NULL;
						trackFlushBo(b);
						gGPUStat.surf_hit++;
						break;
					}
				}
				break;
			} else if (began - k->since > oldSurf) {
				dropSurfKept(k);
			}
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
	} else if ((b = newBuffer(s->memory, pixelOff, size, s->scanoutPhys != 0 ? MSM_BO_SCANOUT_UNCACHED : 0, &request->handle)) != NULL) {
		if (s->scanoutPhys != 0) {
			fHasScanoutSurface = true;
		}
		b->memory = memory;
		b->kernel = s->kpixels;
		b->surface = s;
		trackFlushBo(b);
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr: wired for as long as the buffer is there,
 * entered into the GPU's address space, and seen by the kernel through a mapping of its own (for the
 * cache: they are ordinary memory, pushed out of this processor's cache at every submission that
 * names them). Vulkan's VK_EXT_external_memory_host over it (Turnip, tools/mesa/hakios-drm): Metal's
 * no-copy buffers, CoreAnimation's backing stores.
 */
IOReturn
HakiosGPUUserClient::userBuffer(struct hakios_user_memory * request)
{
	IOMemoryDescriptor * memory = NULL;
	struct gpu_buffer * b;
	uint64_t began = mach_absolute_time();

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > GPU_BUFFER_MAX) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: not whole pages of %u bytes\n",
			    request->address, request->size, (unsigned) PAGE_SIZE);
		}
		return kIOReturnBadArgument;
	}
	/* Remap the client's pages into kernel_map (copy=FALSE: shares the exact same vm_object/physical pages)
	 * and wire the kernel_map entry instead of fTask's vm_map. That keeps fTask's entry->wired_count == 0
	 * so QuartzCore's mach_vm_deallocate() can NEVER deadlock in vm_map_entry_wait()! */
	mach_vm_address_t kremap = 0;
	vm_prot_t cur_prot = VM_PROT_NONE, max_prot = VM_PROT_NONE;
	kern_return_t kr = mach_vm_remap(kernel_map, &kremap, request->size, 0, VM_FLAGS_ANYWHERE,
	    get_task_map(fTask), request->address, FALSE, &cur_prot, &max_prot, VM_INHERIT_NONE);
	IOReturn prepared = kIOReturnNoMemory;
	if (kr == KERN_SUCCESS) {
		IODirection dir = (cur_prot & VM_PROT_WRITE) ? kIODirectionInOut : kIODirectionOut;
		if (!(cur_prot & VM_PROT_WRITE)) {
			request->flags |= MSM_BO_GPU_READONLY;
		}
		memory = IOMemoryDescriptor::withAddressRange(kremap, request->size, dir, kernel_task);
		if (memory != NULL) {
			prepared = memory->prepare();
			if (prepared != kIOReturnSuccess) {
				memory->release();
				memory = NULL;
			}
		}
		if (memory == NULL) {
			vm_deallocate(kernel_map, kremap, request->size);
			kremap = 0;
		}
	} else {
		/* Fallback to direct fTask wiring if vm_map_remap fails (e.g. non-remappable region) */
		for (int pass = 0; pass < 2 && prepared != kIOReturnSuccess; pass++) {
			memory = IOMemoryDescriptor::withAddressRange(request->address, request->size,
			    pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
			if (memory == NULL) {
				return kIOReturnNoMemory;
			}
			prepared = memory->prepare();
			if (prepared != kIOReturnSuccess) {
				memory->release();
				memory = NULL;
			} else if (pass == 1) {
				request->flags |= MSM_BO_GPU_READONLY;
			}
		}
	}
	if (memory == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's cannot be wired: kr=%#x prep=%#x\n",
			    request->address, request->size, kr, prepared);
		}
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, request->size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = kremap != 0 ? (uint8_t *) kremap : NULL;
		b->kremap = kremap;
		b->client = true;
		b->seen = true;
		if ((request->flags & MSM_BO_GPU_READONLY) && b->kernel != NULL) {
			/* Immutable in client vm_map: clean to PoC once here, never re-flush on submit. */
			gpuCleanRange(b->kernel, b->size);
			gpuCacheBarrier();
			b->pushed = 1;
		} else {
			trackFlushBo(b);
		}
		gGPUStat.userptrs++;
	}
	gGPUStat.taking_user += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no room for them in the GPU\n",
			    request->address, request->size);
		}
		memory->complete();
		memory->release();
		if (kremap != 0) {
			vm_deallocate(kernel_map, kremap, request->size);
		}
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		request->value = b->address;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

void
HakiosGPUUserClient::flushOneBo(struct gpu_buffer * b, uint64_t began, uint64_t again)
{
	if (b->surface != NULL) {
		if (b->surface->scanoutPhys != 0) {
			/* Direct-scanout cont_splash IOSurface is Write-Combine (kIOMapWriteCombineCache): no D-cache flush needed. */
			return;
		}
		uint32_t seed = b->surface->shared()->seed;

		if (seed == b->seed) {
			if (!b->seen) {
				if (gSurfaceReflushMs == 0) {
					return;
				}
				uint64_t surfAgain;
				nanoseconds_to_absolutetime((uint64_t) gSurfaceReflushMs * NSEC_PER_MSEC, &surfAgain);
				if (began - b->pushed < surfAgain) {
					return;
				}
			} else if (b->pushed != 0 && (again == 0 || began - b->pushed < again)) {
				return;
			}
		}
		b->seed = seed;
		b->pushed = began ? began : 1;
		if (!b->seen && gSurfaceCleanOnly != 0) {
			gpuCleanRange(b->kernel, b->size);
		} else {
			gpuCleanInvalidateRange(b->kernel, b->size);
		}
		gGPUStat.flushed += b->size;
		gGPUStat.flush_surf += b->size;
		return;
	} else if (b->client) {
		if ((b->flags & MSM_BO_GPU_READONLY) && b->pushed != 0) {
			return;
		}
		/*
		 * Small dynamic client BOs (<= 64 KB, uniforms/staging rings) are always flushed;
		 * large writable client BOs (textures/assets in malloc heap) are flushed on first
		 * use, after kMsmGemCpuPrep, or periodically (gpu_push_again_ms).
		 */
		if (b->size > GPU_CLIENT_FAST_BYTES && b->pushed != 0 && (again == 0 || began - b->pushed < again)) {
			return;
		}
		if (b->kernel != NULL) {
			if (b->size <= GPU_CLIENT_FAST_BYTES && !(b->flags & MSM_BO_GPU_READONLY)) {
				if (gClientAdaptive != 0) {
					if (b->cleanStreak >= 4 && b->pushed != 0 && (again == 0 || began - b->pushed < again)) {
						return;
					}
					uint64_t h0, h1;
					gpuHashRange(b->kernel, b->size, &h0, &h1);
					if (b->pushed != 0 && b->hash0 == h0 && b->hash1 == h1) {
						if (b->cleanStreak < 4) {
							b->cleanStreak++;
						}
						b->pushed = began ? began : 1;
						return;
					}
					b->hash0 = h0;
					b->hash1 = h1;
					b->cleanStreak = 0;
				} else if (gClientHashSkip != 0) {
					uint64_t h0, h1;
					gpuHashRange(b->kernel, b->size, &h0, &h1);
					if (b->pushed != 0 && b->hash0 == h0 && b->hash1 == h1) {
						return;
					}
					b->hash0 = h0;
					b->hash1 = h1;
				}
			}
			if ((b->flags & MSM_BO_GPU_READONLY) ||
			    (gClientCleanOnly >= 2) ||
			    (gClientCleanOnly != 0 && b->size <= GPU_CLIENT_FAST_BYTES)) {
				gpuCleanRange(b->kernel, b->size);
			} else {
				gpuCleanInvalidateRange(b->kernel, b->size);
			}
			b->pushed = began ? began : 1;
			gGPUStat.flushed += b->size;
			if (b->size <= GPU_CLIENT_FAST_BYTES) {
				gGPUStat.flush_csmall += b->size;
			} else {
				gGPUStat.flush_clarge += b->size;
			}
			return;
		}
		/* Fallback when kremap failed: flush by physical segments. */
		for (uint64_t offset = 0; offset < b->size;) {
			IOByteCount length = 0;
			addr64_t phys = b->memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

			if (phys == 0 || length == 0) {
				break;
			}
			length = MIN(length, b->size - offset);
			flush_dcache64(phys, (unsigned) length, TRUE);
			offset += length;
		}
		b->pushed = began ? began : 1;
		gGPUStat.flushed += b->size;
		if (b->size <= GPU_CLIENT_FAST_BYTES) {
			gGPUStat.flush_csmall += b->size;
		} else {
			gGPUStat.flush_clarge += b->size;
		}
		return;
	} else if (!b->seen || !gGPUCached) {
		return;
	}
	gpuCleanInvalidateRange(b->kernel, b->size);
	gGPUStat.flushed += b->size;
	gGPUStat.flush_other += b->size;
}

IOReturn
HakiosGPUUserClient::submit(struct msm_gem_submit * request)
{
	struct msm_gem_submit_bo * bos = NULL;
	struct msm_gem_submit_cmd * cmds = NULL;
	uint32_t * cmdHandles = fSubmitCmdHandles;
	uint64_t * addresses = fSubmitAddrs;
	uint32_t * words = fSubmitWords;
	uint32_t count = 0;
	uint64_t began, nanos, again;
	bool fastList = request->nr_bos > 64 && !gpu_log;
	IOReturn ret = kIOReturnBadArgument;

	if (request->nr_cmds == 0 || request->nr_cmds > GPU_SUBMIT_CMDS || request->nr_bos == 0 || request->nr_bos > GPU_SUBMIT_BOS) {
		IOLog("HakiosGPU: a submission of %u command buffers in %u buffers: not taken\n", request->nr_cmds, request->nr_bos);
		return kIOReturnBadArgument;
	}
	/* Prevent GPU from overwriting the live direct-scanout surface while DPU is still scanning it. */
	if (fHasScanoutSurface) {
		__atomic_store_n(&gGPUCompositorLastSubmit, mach_absolute_time(), __ATOMIC_RELAXED);
		MiniFBWaitDirectFlipDone();
	} else if (gGPUFairMs != 0 && fLastFence != 0 && !hakios_gpu_done(fLastFence)) {
		uint64_t compLast = __atomic_load_n(&gGPUCompositorLastSubmit, __ATOMIC_RELAXED);
		uint64_t compWindow = 0;
		nanoseconds_to_absolutetime(25ULL * NSEC_PER_MSEC, &compWindow);
		if (compLast != 0 && mach_absolute_time() - compLast < compWindow) {
			IOLockLock(gGPULock);
			(void) gpuWait(fLastFence, MIN(gGPUFairMs, 50u));
			gGPUFairWaits++;
			IOLockUnlock(gGPULock);
		}
	}
	IOLockLock(fSubmitLock);
	cmds = fSubmitCmds;
	if (copyin((user_addr_t) request->cmds, cmds, request->nr_cmds * sizeof(*cmds)) != 0) {
		ret = kIOReturnVMError;
		goto out;
	}
	if (fastList) {
		/*
		 * Turnip passes its entire global BO list (~1500-2000 BOs) on every submit.
		 * Avoid copying ~32 KB and scanning 2000 handles under gGPULock: only fetch the
		 * 1-4 command-buffer BO entries needed for IB addresses, and walk the compact
		 * fFlushBos list (~20-80 surface/client BOs) for cache maintenance and fences.
		 */
		uint32_t cacheIdx[16], cacheHandle[16], cacheLen = 0;
		for (uint32_t i = 0; i < request->nr_cmds; i++) {
			struct msm_gem_submit_bo cbo;
			uint32_t sidx = cmds[i].submit_idx;

			if (cmds[i].type != MSM_SUBMIT_CMD_BUF || sidx >= request->nr_bos) {
				cmdHandles[i] = 0;
				continue;
			}
			uint32_t found = 0;
			for (uint32_t c = 0; c < cacheLen; c++) {
				if (cacheIdx[c] == sidx) {
					found = cacheHandle[c];
					break;
				}
			}
			if (found != 0) {
				cmdHandles[i] = found;
				continue;
			}
			if (copyin((user_addr_t) request->bos + (user_addr_t) sidx * sizeof(cbo),
			    &cbo, sizeof(cbo)) != 0) {
				ret = kIOReturnVMError;
				goto out;
			}
			if (cacheLen < 16) {
				cacheIdx[cacheLen] = sidx;
				cacheHandle[cacheLen] = cbo.handle;
				cacheLen++;
			}
			cmdHandles[i] = cbo.handle;
		}
	} else {
		if (request->nr_bos > fSubmitBosCap) {
			uint32_t newCap = request->nr_bos < 2048 ? 2048 : request->nr_bos;
			struct msm_gem_submit_bo * newBos = IONew(struct msm_gem_submit_bo, newCap);

			if (newBos == NULL) {
				IOLockUnlock(fSubmitLock);
				return kIOReturnNoMemory;
			}
			if (fSubmitBos != NULL) {
				IODelete(fSubmitBos, struct msm_gem_submit_bo, fSubmitBosCap);
			}
			fSubmitBos = newBos;
			fSubmitBosCap = newCap;
		}
		bos = fSubmitBos;
		if (copyin((user_addr_t) request->bos, bos, request->nr_bos * sizeof(*bos)) != 0) {
			ret = kIOReturnVMError;
			goto out;
		}
	}
	IOLockLock(gGPULock);
	began = mach_absolute_time();
	again = 0;
	if (gPushAgainMs != 0) {
		nanoseconds_to_absolutetime((uint64_t) gPushAgainMs * NSEC_PER_MSEC, &again);
	}
	if (fastList) {
		for (uint32_t i = 0; i < fFlushCount; i++) {
			flushOneBo(&fBuffers[fFlushBos[i]], began, again);
		}
	} else {
		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);

			if (b != NULL) {
				flushOneBo(b, began, again);
			}
		}
	}
	gpuCacheBarrier();                             /* one barrier for all flushed buffers */
	gGPUStat.flushing += mach_absolute_time() - began;
	gGPUStat.buffers += fastList ? fFlushCount : request->nr_bos;
	for (uint32_t i = 0; i < request->nr_cmds; i++) {
		uint32_t handle = fastList ? cmdHandles[i] :
		    (cmds[i].submit_idx < request->nr_bos ? bos[cmds[i].submit_idx].handle : 0);
		struct gpu_buffer * b = handle != 0 ? buffer(handle) : NULL;

		if (cmds[i].type != MSM_SUBMIT_CMD_BUF) {
			continue;                               /* the other kinds are for a GPU shared between address spaces */
		}
		if (b == NULL || cmds[i].nr_relocs != 0 || (cmds[i].size & 3) || (cmds[i].submit_offset & 3) ||
		    (uint64_t) cmds[i].submit_offset + cmds[i].size > b->size) {
			IOLog("HakiosGPU: command buffer %u of a submission: buffer %u, offset %u, %u bytes, %u relocations: not taken\n",
			    i, cmds[i].submit_idx, cmds[i].submit_offset, cmds[i].size, cmds[i].nr_relocs);
			IOLockUnlock(gGPULock);
			goto out;
		}
		addresses[count] = b->address + cmds[i].submit_offset;
		words[count++] = cmds[i].size / 4;
	}
	request->fence = hakios_gpu_submit(addresses, words, count);
	if (gpu_log && request->fence != 0) {
		/* "tl: Q FENCE at US: N buffers, B of 4 MB or more, W words of commands": what was given (tl: q: what it took) */
		uint32_t big = 0, all_words = 0;
		uint64_t ns;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);

			big += b != NULL && b->size >= (4u << 20);
		}
		for (uint32_t i = 0; i < count; i++) {
			all_words += words[i];
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_tl("tl: Q %u at %llu: %u buffers, %u big, %u words\n", request->fence, ns / 1000, request->nr_bos, big, all_words);
	}
	if (request->flags & MSM_SUBMIT_FENCE_FD_OUT) {
		request->fence_fd = -1;
	}
	if (request->fence == 0 && !gGPUReported) {
		hakios_gpu_report("the ring is full");
		if (hakios_gpu_recover()) {
			request->fence = hakios_gpu_submit(addresses, words, count);
		}
		if (request->fence == 0) {
			gGPUReported = true;
		}
	}
	if (request->fence != 0) {
		if (fastList) {
			fLastFence = request->fence;
			for (uint32_t i = 0; i < request->nr_cmds; i++) {
				struct gpu_buffer * cb = cmdHandles[i] != 0 ? buffer(cmdHandles[i]) : NULL;
				if (cb != NULL) {
					cb->fence = request->fence;
				}
			}
			for (uint32_t i = 0; i < fFlushCount; i++) {
				struct gpu_buffer * b = &fBuffers[fFlushBos[i]];

				b->fence = request->fence;
				if (b->surface != NULL) {
					__atomic_store_n(&b->surface->drawn, request->fence, __ATOMIC_RELEASE);
				}
			}
		} else {
			for (uint32_t i = 0; i < request->nr_bos; i++) {
				struct gpu_buffer * b = buffer(bos[i].handle);

				if (b != NULL) {
					b->fence = request->fence;
					if (b->surface != NULL) {
						__atomic_store_n(&b->surface->drawn, request->fence, __ATOMIC_RELEASE);
					}
				}
			}
		}
	}
	reap();
	if (fSubmits++ < 4) {
		/* (addresses and words are only set up to `count`: with no command buffer among the commands, the first would be stack garbage) */
		IOLog("HakiosGPU: submission %u: %u command buffers, the first at %#llx, %u words\n", request->fence, count,
		    count != 0 ? addresses[0] : 0ull, count != 0 ? words[0] : 0u);
	}
	/* every five seconds in which something was submitted: how much, and what it cost here */
	gGPUStat.submissions++;
	gGPUStat.commands += count;
	if (gGPUStat.since == 0) {
		gGPUStat.since = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - gGPUStat.since, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t flushing, waiting, taking, worked;
		uint32_t timed, by[7];

		absolutetime_to_nanoseconds(gGPUStat.flushing, &flushing);
		absolutetime_to_nanoseconds(gGPUStat.waiting, &waiting);
		uint64_t taking_user;
		absolutetime_to_nanoseconds(gGPUStat.taking, &taking);
		absolutetime_to_nanoseconds(gGPUStat.taking_user, &taking_user);
		hakios_gpu_worked(&worked, &timed, by);
		uint64_t making;

		absolutetime_to_nanoseconds(gGPUStat.making, &making);
		IOLog("HakiosGPU: buffers: %u made in %llu us each [<=16K:%u 64K:%u 256K:%u 1M:%u 4M:%u >4M:%u], %u kept ones given again (%llu MB kept, miss e:%u f:%u s:%u), %u surf_hit (%llu MB scache)\n",
		    gGPUStat.made, gGPUStat.made ? making / NSEC_PER_USEC / gGPUStat.made : 0,
		    gGPUStat.made_bins[0], gGPUStat.made_bins[1], gGPUStat.made_bins[2],
		    gGPUStat.made_bins[3], gGPUStat.made_bins[4], gGPUStat.made_bins[5],
		    gGPUStat.given_again, gKeptBytes >> 20,
		    gGPUStat.kept_miss_empty, gGPUStat.kept_miss_flags, gGPUStat.kept_miss_size,
		    gGPUStat.surf_hit, fSurfCacheBytes >> 20);
		IOLog("HakiosGPU: %u submissions in %llu ms: %u command buffers and %u buffers named, %llu KB [s:%llu cS:%llu cL:%llu o:%llu] out of the cache "
		    "in %llu us a submission; the GPU worked %llu us on each of %u (%u under 0.1 ms, %u under 0.25, %u under 0.5, "
		    "%u under 1, %u under 2, %u under 4, %u longer; %llu ms in all); %u waits of %llu us, %u over before they "
		    "began; %u IOSurfaces (%llu us) + %u userptr (%llu us); %u buffers, %llu MB\n",
		    gGPUStat.submissions, nanos / NSEC_PER_MSEC, gGPUStat.commands, gGPUStat.buffers,
		    (gGPUStat.flushed >> 10) / gGPUStat.submissions,
		    (gGPUStat.flush_surf >> 10) / gGPUStat.submissions,
		    (gGPUStat.flush_csmall >> 10) / gGPUStat.submissions,
		    (gGPUStat.flush_clarge >> 10) / gGPUStat.submissions,
		    (gGPUStat.flush_other >> 10) / gGPUStat.submissions,
		    flushing / NSEC_PER_USEC / gGPUStat.submissions,
		    timed ? worked / timed : 0, timed, by[0], by[1], by[2], by[3], by[4], by[5], by[6], worked / 1000,
		    gGPUStat.waits, gGPUStat.waits ? waiting / NSEC_PER_USEC / gGPUStat.waits : 0, gGPUStat.over,
		    gGPUStat.surfaces, gGPUStat.surfaces ? taking / NSEC_PER_USEC / gGPUStat.surfaces : 0,
		    gGPUStat.userptrs, gGPUStat.userptrs ? taking_user / NSEC_PER_USEC / gGPUStat.userptrs : 0, fBufferCount,
		    fBufferBytes >> 20);
		bzero(&gGPUStat, sizeof(gGPUStat));
	}
	IOLockUnlock(gGPULock);
	ret = request->fence != 0 ? kIOReturnSuccess : kIOReturnTimeout;
out:
	IOLockUnlock(fSubmitLock);
	return ret;
}

/* Pixels of the caller's (32 bits each, blue first) copied to the panel: for a test to show what it has drawn. */
IOReturn
HakiosGPUUserClient::show(const struct hakios_show * request)
{
	uint64_t size = (uint64_t) request->rowBytes * request->height;
	uint8_t * pixels;
	IOReturn ret = kIOReturnSuccess;

	if (request->width == 0 || request->width > 4096 || request->height == 0 || request->height > 4096 ||
	    request->rowBytes < 4 * request->width) {
		return kIOReturnBadArgument;
	}
	/* rowBytes is the caller's own number: without a limit it asks for terabytes of wired memory (no more than a buffer may be) */
	if (size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	pixels = (uint8_t *) IOMallocData(size);
	if (pixels == NULL) {
		return kIOReturnNoMemory;
	}
	if (copyin((user_addr_t) request->pixels, pixels, size) != 0) {
		ret = kIOReturnVMError;
	} else {
		MiniIOMobileFramebufferShow(pixels, request->width, request->height, request->rowBytes);
	}
	IOFreeData(pixels, size);
	return ret;
}

IOReturn
HakiosGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		if (gGPUCached) {
			trackFlushBo(b);
		}
		*memory = b->memory;
		*options = (!gGPUCached && b->surface == NULL && !b->client) ? kIOMapWriteCombineCache : 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct hakios_surface surface;
		struct hakios_user_memory user;
		struct hakios_show show;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (!hakios_gpu_ready() && selector != kHakiosShow) {
		return kIOReturnNotReady;                       /* given back: the run is ending */
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = hakios_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
		if (r.param.param != 0x0b && r.param.param != 0x0c && r.param.param != 0x0d) {
			ret = kIOReturnUnsupported;
		}
		break;
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* is the GPU done with this buffer's last submission */
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		b = buffer(r.cpuPrep.handle);
		if (b != NULL && b->client && !(b->flags & MSM_BO_GPU_READONLY)) {
			b->pushed = 0;                  /* CPU may write after cpuPrep: re-flush on next submit */
			b->cleanStreak = 0;
		}
		{
			uint32_t target = (b != NULL) ? effectiveFence(b) : hakios_gpu_last();

			if (target != 0) {
				patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
				if (!gpuWait(target, patience)) {
					ret = kIOReturnBusy;
					if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
						waitOver(&r.cpuPrep.timeout, target);
					}
				}
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		/* Lock-free fast path for already-completed fences and non-blocking polls (timeout == 0). */
		if ((int32_t)(r.waitFence.fence - hakios_gpu_last()) <= 0) {
			if (hakios_gpu_done(r.waitFence.fence)) {
				break;
			}
			if (r.waitFence.timeout.seconds == 0 && r.waitFence.timeout.nanoseconds == 0) {
				ret = kIOReturnTimeout;
				break;
			}
		}
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		/* a fence that was never issued is never done: refuse it, so that waiting for it cannot make gpuWait() declare the GPU dead for every client */
		if ((int32_t)(r.waitFence.fence - hakios_gpu_last()) > 0) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnBadArgument;
			break;
		}
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWait(r.waitFence.fence, patience)) {
			ret = kIOReturnTimeout;
			if (patience == 0 && (r.waitFence.timeout.seconds != 0 || r.waitFence.timeout.nanoseconds != 0)) {
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			copyout(&zero, (user_addr_t) r.query.data, sizeof(zero));
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		break;
	case kHakiosSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kHakiosUserMemory:
		ret = userBuffer(&r.user);
		break;
	case kHakiosShow:
		ret = show(&r.show);
		break;
	default:
		IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}
