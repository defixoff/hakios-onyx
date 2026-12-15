/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin userland 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin userland 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
	kFBMethodWaitDirectSurface      = 90,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and Darwin knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/*
 * Boot-arg fbsubtype=N with fbscale and fbwidth/fbheight: a screen of another iPhone's class -- its pixels (fbwidth x
 * fbheight, as given, not 375 x 812 points at fbscale), its scale and its artwork-device-subtype (the device tree's
 * /product, what MobileGestalt's screen class, corner radius and artwork come from). UIKit picks the status bar's look
 * by width, scale and corner radius together and has none for the iPhone X's 375 points at 2 ("No status bar visual
 * provider ... rdar://45025538", a red bar), and PosterBoard drew no wallpaper there (2 November). fbwidth=828
 * fbheight=1792 fbscale=2 fbsubtype=1792 is the iPhone XR's: 1.85 times fewer pixels than this one's to draw.
 */
static TUNABLE(uint32_t, gFBSubtype, "fbsubtype", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 2);
/*
 * fb_filter=2 (the default): nearest neighbour while frames come, bilinear once they stop. Bilinear costs: a frame
 * took 3.6 ms to scale onto the panel as a rule and 11 ms for one in ten, at any priority (fb_pri), against 1.7 and
 * 4.3 by nearest neighbour (touch_lat=1, 30 October) -- and at 120 Hz a refresh is 8.3 ms. What nearest neighbour
 * gets wrong (a column in 25 and a row in 67 left out) does not show while the picture moves; so a frame drawn so is
 * drawn again, filtered, when no other has come for SETTLE_MS: what stands still on the screen is the bilinear one.
 *
 * Frames that come slowly are filtered at once. The home screen's clock asks for 10 frames a second, and each was drawn
 * by nearest neighbour and 40 ms later by bilinear: 51 frames and 51 drawn again in 5 seconds, every edge of a still screen
 * moving back and forth (4 November, "the screen jerks all the time"). Nearest neighbour is for FAST_FRAMES in a row and on.
 */
#define SETTLE_MS       40
#define FAST_FRAMES     2
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/*
 * Boot-arg fb_ca_hz=N: the refresh rate told to CoreAnimation (IOMFBDisplayRefresh) when it is not to be fb_hz's. On
 * this system CoreAnimation draws at half the rate it is told unless something asks it for more: told 120 it gave 60
 * (tools/frames.py: frames every 16.7 ms, with or without CADisableMinimumFrameDurationOnPhone, CA_FORCE_120HZ and
 * CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0, 30 October). The refreshes themselves still come at fb_hz.
 */
static TUNABLE(uint32_t, gCARefreshHz, "fb_ca_hz", 0);
static TUNABLE(uint32_t, gRefreshStep, "fb_refresh_step", 0);
static TUNABLE(uint32_t, gLayers, "fb_layers", 0);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 6);
/*
 * Boot-arg fb_pri=N: the scheduling priority of the threads that put frames on the panel (the presenter and its
 * helpers); 0 is the kernel's default for its threads. By default 92 (BASEPRI_PREEMPT): at the kernel's they lost the
 * processors to the window server's own real-time threads under load, and a frame took 3.6 ms to put on the panel
 * as a rule but 10.9 for one in ten (touch_lat=1, 30 October), more than the whole of a refresh at 120 Hz.
 */
static TUNABLE(uint32_t, gThreadPriority, "fb_pri", 95);
static TUNABLE(int32_t, gPresenterCpu, "fb_cpu", -1);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
/* a thread of the panel's, at fb_pri */
static kern_return_t
panel_thread_start(thread_continue_t continuation, void * parameter, thread_t * thread)
{
	if (gThreadPriority >= 1 && gThreadPriority <= 95) {
		return kernel_thread_start_priority(continuation, parameter, (integer_t) gThreadPriority, thread);
	}
	return kernel_thread_start(continuation, parameter, thread);
}
/* kern.hakios.fb_surface: the IOSurface on the panel, for a picture of what is there (SpringBoard's wallpaper_freeze=1) */
SYSCTL_DECL(_kern_hakios);
static uint32_t gShownSurface;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_surface, CTLFLAG_RD | CTLFLAG_LOCKED, &gShownSurface, 0, "the IOSurface last put on the panel");

#define SWAP_QUEUE              3                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 3);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * Boot-arg fb_measure=1: how often the panel is really refreshed. The boot loader leaves the display controller running
 * and this driver only writes into the memory it scans, so fb_hz says how often frames are made, not how often the
 * panel shows one. The frame counter of the controller's DSI interface (SM7325's DPU: INTF_1 at 0x0ae36000,
 * INTF_FRAME_COUNT at 0xac, as Linux's catalogue for sc7280 has them) is read twice, a second apart, and the
 * difference printed. Reads only, once, a minute after the driver starts (what the kernel says in its first minute
 * does not come back with the phone's log), in a thread of its own; off by default.
 */
static TUNABLE(uint32_t, gMeasure, "fb_measure", 0);
#define DPU_SC7280_INTF1        0x0ae36000UL            /* SM7325 (sc7280): INTF_1, what the panel of redwood is on */
#define DPU_SM8735_INTF1        0x0ae36000UL            /* SM8735 (onyx): DSI0 mdp_intf_base (120 Hz panel) */
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0                   /* the line the interface is scanning (Linux's dpu_hw_intf.c) */
/*
 * Boot-arg fb_beam=0: frames written to the panel's memory whenever their beat comes, as before. The panel reads the
 * very memory this driver writes (one buffer, and it takes the scan 8.3 ms to read it, this driver 3 to write it): a
 * frame written across the line being read came out torn, a piece of the last frame and a piece of this one, moving
 * bands with doubled icons and text wherever something moved (3 November, seen on the phone and in screenshots).
 * Now each thread's share of the rows waits for the scan to have passed it and is written behind the line being read,
 * in time for the next scan to read all of the new frame: that scan shows the whole frame, nothing is ever read half
 * written. The line comes from the interface's own counter; reads only. It is looked at a minute after the driver
 * starts, with fb_measure's reads, and if it does not count as a line counter should, frames stay on their beat.
 */
static TUNABLE(uint32_t, gBeam, "fb_beam", 1);
/* Boot-arg fb_flip=1: hardware DPU SSPP double-buffer page-flip inside cont_splash_region (zero-tear, zero beamWait). */
static TUNABLE(uint32_t, gFlip, "fb_flip", 1);
/* Boot-arg fb_hwscale=1: program DPU v10 VIG0 QSEED3LITE/QSEED4 hardware scaler (fWidth x fHeight -> panel) to avoid CPU scaling. */
static TUNABLE(uint32_t, gHwScale, "fb_hwscale", 1);
/* Boot-arg fb_direct=1: zero-copy 3-slot direct scanout of fullscreen BGRA IOSurfaces from cont_splash_region via DPU VIG0. */
static TUNABLE(uint32_t, gDirectScanout, "fb_direct", 0);
/* Boot-arg fb_direct_dram=1: try allocating direct-scanout swapchain in <4GB contiguous DRAM (off by default: onyx RAM is >4GB). */
static TUNABLE(uint32_t, gDirectDram, "fb_direct_dram", 0);
/* Boot-arg fb_direct_vsync=1: synchronize direct-scanout flips with DPU CTL_FLUSH/VSYNC + IOSurface useCount to eliminate flicker. */
static TUNABLE(uint32_t, gDirectVsync, "fb_direct_vsync", 1);
/* Boot-arg fb_direct_swap_wait=1: wait in kFBMethodSwapWait until in-flight direct swaps latch on DPU. */
static TUNABLE(uint32_t, gDirectSwapWait, "fb_direct_swap_wait", 1);
/* Boot-arg fb_vsync_te=1: phase-lock VSYNC timer to hardware DPU INTF_LINE_COUNT (MDP_INTF_TE). */
static TUNABLE(uint32_t, gVSyncTE, "fb_vsync_te", 1);
/* Boot-arg fb_vsync_phase_us=N: phase offset (us) after hardware TE for CADisplayLink VSYNC wakeup (default 500 us). */
static TUNABLE(uint32_t, gVSyncPhaseUs, "fb_vsync_phase_us", 50);
static uint64_t gVSyncLastUs;
static uint32_t gVSyncPeriodUs = 8333;
SYSCTL_QUAD(_kern_hakios, OID_AUTO, fb_vsync_last_us, CTLFLAG_RD | CTLFLAG_LOCKED,
    &gVSyncLastUs, "mach_absolute_time (us) of last hardware-synced VSYNC tick");
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_vsync_period_us, CTLFLAG_RD | CTLFLAG_LOCKED,
    &gVSyncPeriodUs, 0, "panel VSYNC period in microseconds");
/* Boot-arg fb_direct_gpu_sync=1: block backboardd GPU submit until in-flight direct flip latches past active line guard. */
static TUNABLE(uint32_t, gDirectGpuSync, "fb_direct_gpu_sync", 1);
/* Boot-arg fb_direct_double_retire: 0=off, 1=auto (only active when dsids>=3 & >=3 slots), 2=force always. */
static TUNABLE(uint32_t, gDirectDoubleRetire, "fb_direct_double_retire", 0);
/* Boot-arg fb_direct_max_inflight=N: max concurrent in-flight direct flips before GPU submit blocks (default 2 for 3-slot pipeline; 1 = strict v22.1). */
static TUNABLE(uint32_t, gDirectMaxInFlight, "fb_direct_max_inflight", 1);
/* Boot-arg fb_direct_per_surface=0 (default): airtight kernel-side MiniFBWaitDirectFlipDone + SwapWait (0 flicker on 2-buffer swapchain). */
static TUNABLE(uint32_t, gDirectPerSurface, "fb_direct_per_surface", 1);
/* P0-1: non-blocking SwapWait(swap_id, 0x80000000) reports kIOReturnBusy while swap_id is still scanning/in-flight -> unlocks dsids=3. */
static TUNABLE(uint32_t, gSwapWaitPoll, "fb_swap_wait_poll", 1);
/* P0-2: tunable DPU latch/retire/guard-band margins for lower gsync latency. */
static TUNABLE(uint32_t, gDirectLatchLines, "fb_direct_latch_lines", 16);
static TUNABLE(uint32_t, gDirectRetireUs, "fb_direct_retire_us", 150);
static TUNABLE(uint32_t, gDirectGuardLines, "fb_direct_guard_lines", 48);
/* Boot-arg fb_direct_smmu=1 (ported from ios-hyper dd_setup/dd_map): program APPS SMMU stream 0x800 so DPU VIG0
 * can scan out ANY scattered >4GB RAM IOSurface directly via 32-bit IOVA slots (0x10000000..), while keeping low 4GB 1:1. */
static TUNABLE(uint32_t, gDirectSmmu, "fb_direct_smmu", 1);

#define DD_SMMU_PHYS            0x15000000UL
#define DD_IOVA_BASE            0x10000000ULL
#define DD_SLOT_TABLES          8u              /* 8 x 2MB L3 tables = 16 MB per slot (fits 1125x2436x4 and 1280x2772x4) */
#define DD_SLOT_BYTES           (DD_SLOT_TABLES * 0x200000u)
#define DD_SLOTS                6u
#define DD_TABLES               (2u + DD_SLOTS * DD_SLOT_TABLES)
/* Stage-1 descriptor: AttrIndx 0 (MAIR0 0x44 Normal Uncached), AP 01 RW, Inner Shareable, Access Flag */
#define DD_ATTR                 ((1ULL << 6) | (3ULL << 8) | (1ULL << 10))

static struct {
	bool            tried;
	bool            ready;
	vm_offset_t     smmu;
	vm_offset_t     cb;
	uint32_t        bank;
	IOBufferMemoryDescriptor * tableDesc;
	vm_offset_t     tables;
	uint64_t        table_pa[DD_TABLES];
	struct {
		const void *    key;
		uint32_t        bytes;
		uint64_t        used;
	}               slot[DD_SLOTS];
	uint32_t        remaps;
	uint32_t        maps;
} gDpuSmmu;

static inline volatile uint64_t *
dpuSmmuTable(unsigned n)
{
	return (volatile uint64_t *)(gDpuSmmu.tables + 0x1000u * (vm_offset_t)n);
}

static inline void
dpuSmmuClean(const volatile void * from, size_t bytes)
{
#if defined(__aarch64__)
	for (uintptr_t line = (uintptr_t)from & ~(uintptr_t)63; line < (uintptr_t)from + bytes; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	(void)from; (void)bytes;
#endif
}

static void
dpuSmmuTlbFlush(void)
{
	*(volatile uint32_t *)(gDpuSmmu.cb + 0x618u) = 0;        /* TLBIALL */
	*(volatile uint32_t *)(gDpuSmmu.cb + 0x7f0u) = 0;        /* TLBSYNC */
	for (int i = 0; i < 1000 && (*(volatile uint32_t *)(gDpuSmmu.cb + 0x7f4u) & 1u); i++) {
		IODelay(10);
	}
}

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" uint64_t kvtophys(vm_offset_t va);

static bool
dpuSmmuSetup(void)
{
	if (gDpuSmmu.tried) {
		return gDpuSmmu.ready;
	}
	gDpuSmmu.tried = true;
	if (!gDirectSmmu) {
		return false;
	}
	vm_offset_t smmu = ml_io_map(DD_SMMU_PHYS, 0x2000u);
	if (smmu == 0) {
		IOLog("MiniIOMobileFramebuffer: dd_smmu: ml_io_map failed\n");
		return false;
	}
	uint32_t groups = *(volatile uint32_t *)(smmu + 0x20u) & 0xffu;
	uint32_t banks = *(volatile uint32_t *)(smmu + 0x24u) & 0xffu;
	uint32_t group = ~0u;
	for (uint32_t n = 0; n < groups && group == ~0u; n++) {
		uint32_t smr = *(volatile uint32_t *)(smmu + 0x800u + 4u * n);
		if ((smr >> 31) && (smr & 0x7fffu) == 0x800u) {
			group = n;
		}
	}
	if (group == ~0u) {
		IOLog("MiniIOMobileFramebuffer: dd_smmu: stream 0x800 not found (groups=%u)\n", groups);
		return false;
	}
	uint32_t s2cr = *(volatile uint32_t *)(smmu + 0xc00u + 4u * group);
	uint32_t bank = s2cr & 0xffu;
	if (((s2cr >> 16) & 3u) != 0u || bank >= banks) {
		IOLog("MiniIOMobileFramebuffer: dd_smmu: stream 0x800 group %u S2CR %#x invalid (banks=%u)\n",
		    group, s2cr, banks);
		return false;
	}
	vm_offset_t cb = ml_io_map(DD_SMMU_PHYS + (128u + bank) * 0x1000UL, 0x1000u);
	if (cb == 0) {
		return false;
	}
	uint32_t cbar = *(volatile uint32_t *)(smmu + 0x1000u + 4u * bank);
	uint32_t sctlr = *(volatile uint32_t *)(cb + 0x0u);
	if (((cbar >> 16) & 3u) != 1u || (sctlr & 1u) != 0u) {
		IOLog("MiniIOMobileFramebuffer: dd_smmu: bank %u CBAR %#x SCTLR %#x unexpected (already on or not stage-1)\n",
		    bank, cbar, sctlr);
		return false;
	}
	IOBufferMemoryDescriptor * desc = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut, (vm_size_t)(DD_TABLES * 0x1000u), PAGE_SIZE);
	if (desc == NULL) {
		IOLog("MiniIOMobileFramebuffer: dd_smmu: table alloc (%u pages) failed\n", DD_TABLES);
		return false;
	}
	if (desc->prepare() != kIOReturnSuccess) {
		desc->release();
		return false;
	}
	vm_offset_t tables = (vm_offset_t)desc->getBytesNoCopy();
	if (tables == 0) {
		desc->release();
		return false;
	}
	bzero((void *)tables, DD_TABLES * 0x1000u);
	gDpuSmmu.smmu = smmu;
	gDpuSmmu.cb = cb;
	gDpuSmmu.bank = bank;
	gDpuSmmu.tableDesc = desc;
	gDpuSmmu.tables = tables;
	for (unsigned n = 0; n < DD_TABLES; n++) {
		gDpuSmmu.table_pa[n] = kvtophys(tables + 0x1000u * (vm_offset_t)n);
		if (gDpuSmmu.table_pa[n] == 0) {
			IOLog("MiniIOMobileFramebuffer: dd_smmu: kvtophys failed for table %u\n", n);
			return false;
		}
	}
	/* Level 1: 0..1 GB via L2 table, 1..4 GB 1:1 in 1 GB blocks (preserves cont_splash at 0xfc800000). */
	dpuSmmuTable(0)[0] = gDpuSmmu.table_pa[1] | 3ULL;
	for (uint64_t g = 1; g < 4; g++) {
		dpuSmmuTable(0)[g] = (g << 30) | DD_ATTR | 1ULL;
	}
	/* Level 2: 2 MB blocks 1:1 except DD_IOVA_BASE..(DD_SLOTS*DD_SLOT_BYTES) via L3 tables. */
	for (uint64_t m = 0; m < 512; m++) {
		uint64_t iova = m << 21;
		if (iova >= DD_IOVA_BASE && iova < DD_IOVA_BASE + (uint64_t)DD_SLOTS * DD_SLOT_BYTES) {
			dpuSmmuTable(1)[m] = gDpuSmmu.table_pa[2u + (unsigned)((iova - DD_IOVA_BASE) >> 21)] | 3ULL;
		} else {
			dpuSmmuTable(1)[m] = iova | DD_ATTR | 1ULL;
		}
	}
	dpuSmmuClean((const void *)gDpuSmmu.tables, DD_TABLES * 0x1000u);

	*(volatile uint32_t *)(cb + 0x10u) = (7u << 15) | 2u;   /* TCR2: 40-bit output */
	*(volatile uint32_t *)(cb + 0x20u) = (uint32_t)gDpuSmmu.table_pa[0];
	*(volatile uint32_t *)(cb + 0x24u) = (uint32_t)(gDpuSmmu.table_pa[0] >> 32);
	*(volatile uint32_t *)(cb + 0x30u) = 32u | (1u << 23);  /* TCR: T0SZ=32 (4GB), 4KB granule, uncached walks, EPD1 */
	*(volatile uint32_t *)(cb + 0x38u) = 0x44u;             /* MAIR0 attr 0: Normal Non-Cacheable */
	*(volatile uint32_t *)(cb + 0x58u) = 0xffffffffu;       /* clear FSR */
	__asm__ volatile ("dsb sy" ::: "memory");
	uint64_t rbTtbr = ((uint64_t)*(volatile uint32_t *)(cb + 0x24u) << 32) | *(volatile uint32_t *)(cb + 0x20u);
	uint32_t rbTcr = *(volatile uint32_t *)(cb + 0x30u);
	if (rbTtbr != gDpuSmmu.table_pa[0] || rbTcr != (32u | (1u << 23))) {
		IOLog("MiniIOMobileFramebuffer: dd_smmu: bank %u refused tables (TTBR0=%#llx TCR=%#x)\n", bank, rbTtbr, rbTcr);
		return false;
	}
	dpuSmmuTlbFlush();
	/* Enable translation, TRE, AFE, CFIE/CFRE=0, CFCFG=0 (terminate on fault, never stall display pipe). */
	*(volatile uint32_t *)(cb + 0x0u) = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6);
	__asm__ volatile ("dsb sy" ::: "memory");
	IOSleep(40);
	uint32_t postSctlr = *(volatile uint32_t *)(cb + 0x0u);
	uint32_t postFsr = *(volatile uint32_t *)(cb + 0x58u);
	if ((postSctlr & 1u) == 0u || (postFsr & 0x1feu) != 0u) {
		*(volatile uint32_t *)(cb + 0x0u) = sctlr;
		__asm__ volatile ("dsb sy" ::: "memory");
		IOLog("MiniIOMobileFramebuffer: dd_smmu: bank %u faulted (SCTLR=%#x FSR=%#x FAR=%#x%08x), reverted\n",
		    bank, postSctlr, postFsr, *(volatile uint32_t *)(cb + 0x64u), *(volatile uint32_t *)(cb + 0x60u));
		return false;
	}
	gDpuSmmu.ready = true;
	IOLog("MiniIOMobileFramebuffer: dd_smmu: bank %u ON (SCTLR=%#x was %#x, ttbr=%#llx, %u slots x %u MB, FSR=%#x)\n",
	    bank, postSctlr, sctlr, gDpuSmmu.table_pa[0], DD_SLOTS, DD_SLOT_BYTES >> 20, postFsr);
	return true;
}

static uint64_t
dpuSmmuMap(const void * pixels, uint32_t bytes)
{
	if (!gDpuSmmu.ready || pixels == NULL || bytes == 0) {
		return 0;
	}
	uint64_t now = mach_absolute_time();
	unsigned s = DD_SLOTS, oldest = 0;
	uintptr_t first = (uintptr_t)pixels & ~(uintptr_t)0xfffu;
	uint32_t pages = (uint32_t)(((uintptr_t)pixels + bytes - first + 0xfffu) >> 12);
	bool changed = false;

	if (pages == 0 || pages > (DD_SLOT_BYTES >> 12)) {
		return 0;
	}
	for (unsigned i = 0; i < DD_SLOTS; i++) {
		if (gDpuSmmu.slot[i].key == pixels && gDpuSmmu.slot[i].bytes == bytes) {
			s = i;
		}
		if (gDpuSmmu.slot[i].used < gDpuSmmu.slot[oldest].used) {
			oldest = i;
		}
	}
	if (s == DD_SLOTS) {
		s = oldest;
		gDpuSmmu.slot[s].key = pixels;
		gDpuSmmu.slot[s].bytes = bytes;
		gDpuSmmu.remaps++;
	}
	gDpuSmmu.slot[s].used = now;
	for (uint32_t p = 0; p < pages; p++) {
		uint64_t pa = kvtophys((vm_offset_t)(first + ((uintptr_t)p << 12)));
		volatile uint64_t * entry = &dpuSmmuTable(2u + s * DD_SLOT_TABLES + (p >> 9))[p & 511u];
		uint64_t want = (pa != 0) ? ((pa & ~0xfffULL) | DD_ATTR | 3ULL) : 0ULL;
		if (pa == 0) {
			return 0;
		}
		if (*entry != want) {
			*entry = want;
			changed = true;
		}
	}
	if (changed) {
		dpuSmmuClean((const void *)dpuSmmuTable(2u + s * DD_SLOT_TABLES), DD_SLOT_TABLES * 0x1000u);
		dpuSmmuTlbFlush();
	}
	gDpuSmmu.maps++;
	return DD_IOVA_BASE + (uint64_t)s * DD_SLOT_BYTES + ((uintptr_t)pixels & 0xfffu);
}
/* Boot-arg fb_dirty=1: skip WC writes for unchanged 8-row bands in fb_direct=0 mode (0 flicker). */
static TUNABLE(uint32_t, gDirtyRect, "fb_dirty", 0);
#define FB_DIRTY_BAND_ROWS      8
#define FB_DIRTY_MAX_BANDS      512
static uint64_t gBandHash[3][FB_DIRTY_MAX_BANDS][2];
static uint8_t  gBandValid[3][FB_DIRTY_MAX_BANDS];
static uint32_t gFrameDirtySkip;
static uint32_t gFrameDirtyTotal;
static uint32_t gDirtyBypass;
static uint32_t gDirtyLowStreak;
static uint32_t gDirtyWarmup;
static uint64_t gProbeHash[3][2];
static bool     gProbeValid;
#define DIRECT_SLOT_COUNT 3
static IOLock * gDirectLock;
static bool gDirectReady;
static uint32_t gDirectWidth, gDirectHeight;
static uint32_t gDirectSlotCount;
static uint64_t gDirectSlotSize;
static uint64_t gDirectSlotPhys[DIRECT_SLOT_COUNT];
static bool gDirectSlotUsed[DIRECT_SLOT_COUNT];
static uint32_t gDirectDramUsed;
static bool gDirectDramFailed;
static class IOMobileFramebuffer * gDirectFB;
#define DIRECT_DRAM_MAX 8

static bool
directSlotIsUsed(uint64_t phys)
{
	if (gDirectLock == NULL || phys == 0) {
		return false;
	}
	bool used = false;
	IOLockLock(gDirectLock);
	for (unsigned i = 0; i < gDirectSlotCount; i++) {
		if (gDirectSlotPhys[i] == phys) {
			used = gDirectSlotUsed[i];
			break;
		}
	}
	IOLockUnlock(gDirectLock);
	return used;
}

static uint32_t
directSlotsAllocated(void)
{
	uint32_t n = 0;
	for (unsigned i = 0; i < gDirectSlotCount; i++) {
		if (gDirectSlotUsed[i]) {
			n++;
		}
	}
	return n + __atomic_load_n(&gDirectDramUsed, __ATOMIC_RELAXED);
}

void
MiniFBMarkDirectDramFailed(void)
{
	__atomic_store_n(&gDirectDramFailed, true, __ATOMIC_RELEASE);
}

bool
MiniFBCanDirectDram(uint32_t width, uint32_t height, uint32_t bpe, uint32_t format)
{
	if (!gDirectReady || !gDirectDram || __atomic_load_n(&gDirectDramFailed, __ATOMIC_ACQUIRE) ||
	    gDirectLock == NULL || bpe != 4 || format != 0x42475241u ||
	    width != gDirectWidth || height != gDirectHeight) {
		return false;
	}
	bool ok = false;
	IOLockLock(gDirectLock);
	if (gDirectDramUsed < DIRECT_DRAM_MAX) {
		gDirectDramUsed++;
		ok = true;
	}
	IOLockUnlock(gDirectLock);
	return ok;
}

void
MiniFBFreeDirectDram(void)
{
	if (gDirectLock == NULL) {
		return;
	}
	IOLockLock(gDirectLock);
	if (gDirectDramUsed > 0) {
		gDirectDramUsed--;
	}
	IOLockUnlock(gDirectLock);
}

bool
MiniFBAllocScanoutSlot(uint32_t width, uint32_t height, uint32_t bpe, uint32_t format, uint64_t bytes, uint64_t * physOut)
{
	if (!gDirectReady || gDirectLock == NULL || bpe != 4 || format != 0x42475241u ||
	    width != gDirectWidth || height != gDirectHeight || bytes > gDirectSlotSize) {
		return false;
	}
	bool got = false;
	IOLockLock(gDirectLock);
	for (unsigned i = 0; i < gDirectSlotCount; i++) {
		if (!gDirectSlotUsed[i] && gDirectSlotPhys[i] != 0) {
			gDirectSlotUsed[i] = true;
			*physOut = gDirectSlotPhys[i];
			got = true;
			break;
		}
	}
	IOLockUnlock(gDirectLock);
	return got;
}

void
MiniFBFreeScanoutSlot(uint64_t phys)
{
	if (gDirectLock == NULL || phys == 0) {
		return;
	}
	IOLockLock(gDirectLock);
	for (unsigned i = 0; i < gDirectSlotCount; i++) {
		if (gDirectSlotPhys[i] == phys) {
			gDirectSlotUsed[i] = false;
			break;
		}
	}
	IOLockUnlock(gDirectLock);
}
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern "C" uint64_t kvtophys(vm_offset_t va);
#define DPU_SM8735_MDP_BASE     0x0ae00000UL    /* DT mdss_mdp reg=<0xae00000 0x93800>; sspp/ctl offsets are relative to this */
#define DPU_SM8735_MDP_SIZE     0x00040000UL
#define DPU_CONT_SPLASH_BASE    0xfc800000ULL
#define DPU_CONT_SPLASH_SIZE    0x02b00000ULL
#define DPU_FLIP_STRIDE_BYTES   0x00e00000ULL   /* 14 MB: fits 1280x2772x4 = 13.54 MB with alignment */
#define SSPP_SRC_SIZE           0x000u
#define SSPP_SRC_XY             0x008u
#define SSPP_OUT_SIZE           0x00cu
#define SSPP_OUT_XY             0x010u
#define SSPP_SRC0_ADDR          0x014u
#define SSPP_SRC_YSTRIDE0       0x024u
#define SSPP_SRC_FORMAT         0x030u
#define SSPP_SRC_OP_MODE        0x038u
#define SSPP_SW_PIX_EXT_C0_LR   0x100u
#define SSPP_SW_PIX_EXT_C0_TB   0x104u
#define SSPP_SW_PIX_EXT_C0_REQ  0x108u
#define SSPP_SW_PIX_EXT_C1C2_LR 0x110u
#define SSPP_SW_PIX_EXT_C1C2_TB 0x114u
#define SSPP_SW_PIX_EXT_C1C2_REQ 0x118u
#define SSPP_SW_PIX_EXT_C3_LR   0x120u
#define SSPP_SW_PIX_EXT_C3_TB   0x124u
#define SSPP_SW_PIX_EXT_C3_REQ  0x128u
#define QSEED3_OFFSET           0xa00u          /* _VIG_SBLK scaler_blk.base on DPU 10.0 */
#define QSEED3_HW_VERSION       0x000u
#define QSEED3_OP_MODE          0x004u
#define QSEED3_PHASE_STEP_Y_H   0x010u
#define QSEED3_PHASE_STEP_Y_V   0x014u
#define QSEED3_PHASE_STEP_UV_H  0x018u
#define QSEED3_PHASE_STEP_UV_V  0x01cu
#define QSEED3_PRELOAD          0x020u
#define QSEED3_SRC_SIZE_Y_RGB_A 0x040u
#define QSEED3_SRC_SIZE_UV      0x044u
#define QSEED3_DST_SIZE         0x048u
#define QSEED3_PHASE_INIT_Y_H   0x090u
#define QSEED3_PHASE_INIT_Y_V   0x094u
#define QSEED3_PHASE_INIT_UV_H  0x098u
#define QSEED3_PHASE_INIT_UV_V  0x09cu
#define CTL_FLUSH               0x018u
#define CTL_INTF_ACTIVE         0x0f4u
static inline uint32_t refreshHz(void);

/*
 * Boot-arg fb_intf=PHYSICAL: the registers of the display interface the panel is on, for a port. Without it the SoC the kernel
 * was configured for says (hakios_kver, CONFIG_SOC): SM7325's address read on another SoC is somebody else's registers, or an
 * abort a minute after boot, so on a SoC not known here nothing is read and frames stay on their beat.
 */
static TUNABLE(uint64_t, gIntfPhysical, "fb_intf", 0);

static vm_offset_t
panelInterface(void)
{
	char version[128] = "";
	uint64_t physical = gIntfPhysical;

	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version))) {
		if (strnstr(version, "-sc7280-", sizeof(version)) != NULL) {
			physical = DPU_SC7280_INTF1;
		} else if (strnstr(version, "-sm8735-", sizeof(version)) != NULL) {
			physical = DPU_SM8735_INTF1;
		}
	}
	return physical != 0 ? ml_io_map((vm_offset_t) (physical & ~0x3fffULL), 0x4000) + (vm_offset_t) (physical & 0x3fffULL) : 0;
}

static void
measurePanel(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t intf;
	uint32_t on, first, second;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_measure: no display interface known for this SoC (fb_intf=)\n");
		return;
	}
	on = *(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN);
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOSleep(1000);
	second = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOLog("MiniIOMobileFramebuffer: the panel: DSI interface's timing engine %s, %u refreshes in one second "
	    "(frames are made at %u a second: fb_hz)\n", (on & 1) ? "on" : "OFF", second - first, refreshHz());
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */
extern "C" uint64_t loader_sound[3];            /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static TUNABLE(uint32_t, gCacheDump, "m2v_cache_dump", 0);
static IOBufferMemoryDescriptor * gSoundBlobDesc;
static uint8_t * gSoundBlobBase;
static uint64_t gSoundBlobPhys;
#define SOUND_BLOB_MAX (16ULL << 20)

static int
sysctl_sound_blob(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	if (req->newptr == USER_ADDR_NULL || req->newlen == 0) {
		uint64_t cur = loader_sound[1];
		return SYSCTL_OUT(req, &cur, sizeof(cur));
	}
	if (gSoundBlobBase == NULL) {
		return ENOMEM;
	}
	if (req->newlen < 4 || req->newlen > 65536) {
		return EINVAL;
	}
	uint32_t off = 0;
	int err = copyin(req->newptr, &off, 4);
	if (err != 0) {
		return err;
	}
	size_t dlen = req->newlen - 4;
	if ((uint64_t) off + dlen > SOUND_BLOB_MAX) {
		return E2BIG;
	}
	if (dlen > 0) {
		err = copyin(req->newptr + 4, gSoundBlobBase + off, dlen);
		if (err != 0) {
			return err;
		}
	}
	loader_sound[0] = gSoundBlobPhys;
	if (off == 0) {
		loader_sound[1] = dlen;
	} else if ((uint64_t) off + dlen > loader_sound[1]) {
		loader_sound[1] = (uint64_t) off + dlen;
	}
	loader_sound[2] = (uint64_t) (uintptr_t) gSoundBlobBase;
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sound_blob, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_sound_blob, "S", "stage a binary blob for fastboot oem sound");

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	uint32_t        fSwapFences[SWAP_QUEUE][SWAP_LAYERS];   /* ... snapshotted GPU fence at SwapEnd (immune to fastList overwrites) */
	bool            fSwapDirectPinned[SWAP_QUEUE];          /* ... layer 0 useCount incremented at SwapEnd for direct scanout */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	vm_offset_t     fBeamIntf;              /* fb_beam: the DSI interface's registers, once they were seen to count */
	uint32_t        fBeamLines;             /* ... lines of a scan, blanking included */
	uint64_t        fBeamPeriod;            /* ... how long a scan takes */
	uint64_t        fBeamScan;              /* ... when the scan that shows the frame being written begins */
	uint64_t        fBeamShare;             /* ... how long a thread's share of the rows takes to write */
	bool            fFlipEnabled;           /* fb_flip: DPU hardware SSPP triple-buffer page-flip active */
	bool            fHwScaleEnabled;        /* fb_hwscale: DPU VIG0 QSEED3LITE/QSEED4 scaling fWidth x fHeight -> panel */
	vm_offset_t     fFlipMdp;               /* mapped MDP register base */
	uint32_t        fFlipSsppOff[2];        /* active SSPP offset(s) (1 or 2 for dual-pipe) */
	uint32_t        fFlipSsppDelta[2];      /* address offset from fbPhys per SSPP */
	unsigned        fFlipSsppCount;         /* number of active SSPPs (1 or 2) */
	uint32_t        fFlipCtlOff;            /* active CTL offset */
	uint32_t        fFlipFlushBit;          /* CTL_FLUSH bitmask for active SSPP(s) */
	uint8_t *       fFlipBuf[3];            /* triple-buffer VAs in cont_splash_region */
	uint32_t        fFlipPhys[3];           /* physical addresses for SSPP_SRC0_ADDR */
	unsigned        fFlipCount;             /* active buffer count (3, or 2 fallback) */
	unsigned        fFlipFront;             /* buffer currently scanned out by DPU */
	int             fFlipPending;           /* buffer queued in CTL_FLUSH (-1 if none) */
	unsigned        fFlipBack;              /* current draw target buffer index */
	MiniIOSurface * fDirectCur;             /* surface currently scanned out by DPU (retained) */
	MiniIOSurface * fDirectPending;         /* surface armed in CTL_FLUSH, awaiting next VSYNC latch (retained) */
	MiniIOSurface * fDirectPrev;            /* previous surface kept until next flip completes (when !gDirectVsync) */
	MiniIOSurface * fDirectRetiring;        /* previous fDirectCur held 1 extra VSYNC to prevent bottom-Dock flicker */
	thread_call_t   fDirectRetireCall;      /* one-shot VSYNC-aligned callout to retire fDirectCur after latch */
	unsigned        fDirectRetireRetries;
	uint32_t        fDirectFlipFrame;
	uint32_t        fDirectRetireFrame;
	uint32_t        fDirectFallbackStride;  /* compact row stride for slot 0 fallback when 3 packed direct slots are active */
	uint32_t        fDirectCurSwapID;       /* SWAP_ID of fDirectCur */
	uint32_t        fDirectRetiringSwapID;  /* SWAP_ID of fDirectRetiring */
	uint32_t        fDirectPendingSwapID;   /* SWAP_ID of fDirectPending */
	uint32_t        fDirectLatchedSwapID;   /* last SWAP_ID latched onto DPU (for optional SwapWait) */
	uint32_t        fDirectInFlight;        /* direct swaps queued or pending VSYNC latch */
	uint32_t        fDirectCurSid;          /* atomic mirror of fDirectCur->sid */
	uint32_t        fDirectPendingSid;      /* atomic mirror of fDirectPending->sid */
	uint32_t        fDirectRetiringSid;     /* atomic mirror of fDirectRetiring->sid */
	uint32_t        fDirectPresentingSid;   /* atomic SID currently in presenter()->show() */
	uint32_t        fDirectQueuedSid[SWAP_QUEUE]; /* atomic SIDs queued in fSwap[] */
	uint32_t        fDirectLastCommittedSid; /* last scanout SID submitted to GPU (closes commit-vs-SwapEnd race) */
	uint64_t        fDirectLastCommittedAt;  /* mach_absolute_time of fDirectLastCommittedSid */
	uint32_t        fDirectKnownSids[32];    /* known scanout surface IDs */
	uint32_t        fDirectActiveDsids;      /* distinct scanout surface IDs observed (auto-gates double_retire) */
	uint32_t        fStatDirect;            /* frames presented via zero-copy direct scanout */
	uint32_t        fStatDirectSameCur;     /* direct swaps targeting the surface already active on DPU */
	uint32_t        fStatDirectSyncWaits;   /* GPU submit waits for in-flight direct flip latch */
	uint32_t        fStatDirectSyncTimeout; /* direct sync waits that hit deadline */
	uint32_t        fStatDirectCurHit;      /* waitDirectSurfaceReady allowed write to fDirectCur */
	uint32_t        fStatDirectUnknownSid;  /* scanout SID caught via MiniIOSurfaceCopy fallback */
	uint32_t        fStatDirectRetireEarly; /* retireDirectPendingLocked forced before pastLatch */
	uint64_t        fStatDirectSyncTime;    /* total mach_absolute_time spent in waitDirectFlipDone */

	uint64_t        fStatDirtySkip;
	uint64_t        fStatDirtyTotal;
	char            fFlipDiag[256];         /* diagnostic summary re-logged at t=60s */
	uint32_t        fStatScans, fStatScansMissed;   /* ... frames in time for the next scan, and those that were not */
	/* ... for each thread's share of the rows: how many, their time, begun after the scan reached them or not done before it left them, and done after it reached them */
	uint64_t        fStatShareTime[8];
	uint32_t        fStatShares[8], fStatShareTorn[8], fStatShareClose[8];
	uint32_t        fStatSettleReused;      /* ... frames not drawn again filtered: the GPU had their surface for the next frame */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatSettled;           /* frames drawn again, filtered, once they stood still (fb_filter=2) */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	int32_t         fColSx, fColSw, fColPx0, fColPx1, fColCx0, fColCx1;
	bool            fColFilter, fColValid;
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	void publishRefresh(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces, const uint32_t * fences, bool directPinned);
	static void directRetireFired(thread_call_param_t self, thread_call_param_t unused);
	inline uint32_t activeRowBytes(void) const {
		return (gDirectReady && gDirectSlotCount >= 3 && fDirectFallbackStride != 0) ? fDirectFallbackStride : fRowBytes;
	}
	bool directFramePastLatch(uint32_t waitFrame) const;
	bool waitDirectFlushUnlocked(uint32_t waitFrame, uint32_t maxUs);
	void retireDirectPending(void);
	bool retireDirectPendingLocked(bool force);
	void releaseDirectRetiringLocked(bool force);
	void scheduleDirectRetireLocked(void);
	void waitDirectFlipDone(void);
	void waitDirectSurfaceReady(uint32_t sid);
	IOReturn swapWaitPoll(uint32_t swapID, uint32_t flags);
	bool isDirectSurfaceQueued(uint32_t sid) const;
	bool isDirectKnownSid(uint32_t sid) const;
	void noteDirectKnownSid(uint32_t sid);
	bool directDoubleRetireActive(void) const;
	void waitDirectSwapLatched(uint32_t swapID);
	void settle(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool fSettling;                 /* drawing the last frame again, filtered (fb_filter=2) */
	bool fFilterFrame;              /* this frame came slowly: filtered as it is (fb_filter=2) */
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	static void beamProbeMain(void * self, wait_result_t result);
	void beamProbe(void);
	void dpuFlipProbe(void);
	void flipBegin(void);
	void flipCommit(void);
	uint64_t beamNextScan(uint64_t now);
	void beamWait(const struct RowJob * job, int32_t firstRow, int32_t lastRow);
	void beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

/*
 * The refresh the window server clocks its frames by: the property IOMFBDisplayRefresh, a dictionary of the shortest
 * interval between refreshes, the longest, and the step between them (QuartzCore, windowserver-apple-display.cpp:
 * displayMinRefreshInterval, displayRefreshStepMachTime; CoreMedia's FPSupport: displayMaxRefreshInterval,
 * displayRefreshStep). Without it CoreAnimation takes a built-in panel for a 60 Hz one whatever its timing says: the
 * mode it makes is "internal_panel (fixed)" at 60, UIScreen's maximumFramesPerSecond is 60, and frames came at 60 on
 * the 120 Hz panel (userland/src/fps_info.m, 30 October).
 * The intervals are in units of 2^-32 of a second (32.32 fixed point), not in mach_absolute_time's: given 1/120 s in
 * the phone's ticks (160000 of 19.2 MHz) CoreAnimation answered a refresh rate of 26844 a second, which is
 * 2^32 / 160000. Only the step whose name says MachTime is in ticks. This panel does not vary its rate, so all of
 * them are the one interval, fb_hz's.
 */
void
IOMobileFramebuffer::publishRefresh(void)
{
	OSDictionary * refresh = OSDictionary::withCapacity(6);
	uint32_t told = gCARefreshHz >= 1 && gCARefreshHz <= 480 ? gCARefreshHz : refreshHz();
	uint64_t interval = (1ULL << 32) / told, ticks;

	if (refresh == NULL) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / told, &ticks);
	setNumber(refresh, "displayMinRefreshInterval", interval);
	setNumber(refresh, "displayMaxRefreshInterval", interval);
	setNumber(refresh, "displayMinRefreshIntervalMachTime", ticks);
	setNumber(refresh, "displayMaxRefreshIntervalMachTime", ticks);
	setNumber(refresh, "displayRefreshStep", gRefreshStep ? interval : 0);
	setNumber(refresh, "displayRefreshStepMachTime", gRefreshStep ? ticks : 0);
	setProperty("IOMFBDisplayRefresh", refresh);
	refresh->release();
	IOLog("MiniIOMobileFramebuffer: IOMFBDisplayRefresh: %u Hz (the panel: %u), interval %llu, ticks %llu, step=%u\n",
	    told, refreshHz(), interval, ticks, gRefreshStep ? 1u : 0u);
}

void
IOMobileFramebuffer::publishModes(void)
{
	const uint32_t hz = refreshHz();
	const uint32_t hSync = 32, hBack = 42, hFront = 8, vSync = 8, vBack = 42, vFront = 32;
	const uint32_t hTotal = fWidth + hSync + hBack + hFront, vTotal = fHeight + vSync + vBack + vFront;
	const uint64_t pixelClock = (uint64_t) hTotal * vTotal * hz;
	const uint32_t lineRate = (uint32_t) (((pixelClock << 16) / hTotal) / 1000);
	const uint32_t frameRate = hz << 16;
	uint32_t timingData[20] = {
		0, hTotal, fWidth, hSync, hBack, hFront, lineRate, 1, 0,
		vTotal, fHeight, vSync, vBack, vFront, frameRate, 1, 0,
		(uint32_t) pixelClock, 13, 0,
	};
	uint8_t colorData[32] = { 8 };
	OSDictionary * timing = OSDictionary::withCapacity(24);
	OSDictionary * horizontal = OSDictionary::withCapacity(9);
	OSDictionary * vertical = OSDictionary::withCapacity(9);
	OSDictionary * color = OSDictionary::withCapacity(12);
	OSDictionary * attributes = OSDictionary::withCapacity(1);
	OSDictionary * product = OSDictionary::withCapacity(1);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	OSArray * none = OSArray::withCapacity(1);
	OSData * data;

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL ||
	    attributes == NULL || product == NULL || timings == NULL || colors == NULL || none == NULL) {
		goto out;
	}
	colorData[12] = 16;                                     /* colorimetry */
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "ElementType", 1);
	setNumber(color, "StandardType", 0);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 16);
	setNumber(color, "EOTF", 0);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "SupportsDSC", 0);
	setNumber(color, "Score", 240999);
	color->setObject("IsVirtual", kOSBooleanFalse);
	if ((data = OSData::withBytes(colorData, sizeof(colorData))) != NULL) {
		color->setObject("ElementData", data);
		data->release();
	}
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", hTotal);
	setNumber(horizontal, "SyncWidth", hSync);
	setNumber(horizontal, "BackPorch", hBack);
	setNumber(horizontal, "FrontPorch", hFront);
	setNumber(horizontal, "SyncPolarity", 1);
	setNumber(horizontal, "PixelRepetition", 0);
	setNumber(horizontal, "SyncRate", lineRate);
	setNumber(horizontal, "PreciseSyncRate", lineRate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", vTotal);
	setNumber(vertical, "SyncWidth", vSync);
	setNumber(vertical, "BackPorch", vBack);
	setNumber(vertical, "FrontPorch", vFront);
	setNumber(vertical, "SyncPolarity", 1);
	setNumber(vertical, "PixelRepetition", 0);
	setNumber(vertical, "SyncRate", frameRate);
	setNumber(vertical, "PreciseSyncRate", frameRate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "ElementType", 0);
	setNumber(timing, "StandardType", 0);
	setNumber(timing, "TimingType", 3);
	setNumber(timing, "ScanInformation", 0);
	setNumber(timing, "Score", 16346);
	setNumber(timing, "AspectRatio", 13);
	setNumber(timing, "PreciseAspectRatio", (uint64_t) fWidth * 65536 / fHeight);
	setNumber(timing, "ValidPixelEncodings", 1);
	setNumber(timing, "MinimumVariableRefreshRate", 0);
	setNumber(timing, "MaximumVariableRefreshRate", 0);
	timing->setObject("IsPreferred", kOSBooleanTrue);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("IsInterlaced", kOSBooleanFalse);
	timing->setObject("IsSplit", kOSBooleanFalse);
	timing->setObject("IsPromoted", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timing->setObject("DiscreteMediaRefreshRates", none);
	timing->setObject("UnsafeColorElementIDs", none);
	timing->setObject("DSCRequiredColorElementIDs", none);
	if ((data = OSData::withBytes(timingData, sizeof(timingData))) != NULL) {
		timing->setObject("ElementData", data);
		data->release();
	}
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	setProperty("DPTimingModeId", kFBTimingID, 32);
	setProperty("DisplayWidth", fWidth, 32);
	setProperty("DisplayHeight", fHeight, 32);
	setProperty("PixelClock", pixelClock, 64);
	attributes->setObject("ProductAttributes", product);
	setProperty("DisplayAttributes", attributes);
	publishRefresh();
	if (gLayers != 0) {
		OSDictionary * numLayers = OSDictionary::withCapacity(1);
		if (numLayers != NULL) {
			setNumber(numLayers, "MaxNumLayers", gLayers);
			setProperty("IOMFBNumLayers", numLayers);
			numLayers->release();
		}
	}
out:
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(none);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
	OSSafeReleaseNULL(attributes);
	OSSafeReleaseNULL(product);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	if (gBeam != 0 && kernel_thread_start(beamProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the panel's scan: looked at");
		thread_deallocate(thread);
	}
	if (gMeasure && kernel_thread_start(measurePanel, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	fDirectRetireCall = thread_call_allocate(&IOMobileFramebuffer::directRetireFired, this);
	if (panel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (panel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		if (gFBSubtype == 0) {
			fWidth = kFBPointsWide * scale;
			fHeight = kFBPointsHigh * scale;
		} else {
			IORegistryEntry * product = IORegistryEntry::fromPath("/product", gIODTPlane);
			uint32_t subtype = gFBSubtype;

			if (product != NULL) {
				product->setProperty("artwork-device-subtype", &subtype, sizeof(subtype));
				product->release();
			}
		}
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);

	if (gCacheDump != 0 && gSoundBlobBase == NULL) {
		gSoundBlobDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) SOUND_BLOB_MAX, ~0ULL);
		if (gSoundBlobDesc != NULL) {
			gSoundBlobBase = (uint8_t *) gSoundBlobDesc->getBytesNoCopy();
			gSoundBlobPhys = gSoundBlobDesc->getPhysicalSegment(0, NULL);
			IOLog("MiniIOMobileFramebuffer: sound_blob buffer 16 MB at %#llx\n", gSoundBlobPhys);
		}
	}
	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	setProperty("SwapLimit", 3, 32);
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

/*
 * Are the first `rows` rows of a surface, `columns` 32-bit pixels of each, inside the memory it
 * has? Its stride, element height and size come from whoever made it, so they are checked here,
 * before anything reads the rows: in 64 bits, so that nothing wraps.
 */
static bool
surfaceHolds(const MiniIOSurface * s, uint64_t rows, uint64_t columns)
{
	if (rows == 0 || columns == 0) {
		return true;
	}
	return (uint64_t) s->info.offset + (rows - 1) * s->info.bytesPerRow + columns * 4 <= s->info.allocSize;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled, invalidate, dirtyBand;
	unsigned        flipSlot;
	uint64_t        scan;           /* fb_beam: when the scan that is to show the frame begins (0: write at once) */
};

static inline void
fbInvalidateRange(const void * start, size_t size)
{
#if defined(__aarch64__)
	uintptr_t line = (uintptr_t) start & ~(uintptr_t) 63;
	uintptr_t end = (uintptr_t) start + size;

	for (; line < end; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" : : : "memory");
#else
	(void) start;
	(void) size;
#endif
}

static inline void
fbCopyRowWC(void * dst, const void * src, size_t bytes)
{
#if defined(__aarch64__)
	uint8_t * d = (uint8_t *) dst;
	const uint8_t * s = (const uint8_t *) src;

	if (((uintptr_t) d & 15) == 0 && bytes >= 64) {
		size_t n = bytes;
		while (n >= 128) {
			uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
			__asm__ volatile (
			    "prfm pldl1strm, [%8, #256]\n\t"
			    "ldp %0, %1, [%8]\n\t"
			    "ldp %2, %3, [%8, #16]\n\t"
			    "ldp %4, %5, [%8, #32]\n\t"
			    "ldp %6, %7, [%8, #48]"
			    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
			      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7)
			    : "r"(s)
			    : "memory");
			__asm__ volatile (
			    "stnp %0, %1, [%8]\n\t"
			    "stnp %2, %3, [%8, #16]\n\t"
			    "stnp %4, %5, [%8, #32]\n\t"
			    "stnp %6, %7, [%8, #48]"
			    :
			    : "r"(r0), "r"(r1), "r"(r2), "r"(r3),
			      "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(d)
			    : "memory");
			__asm__ volatile (
			    "prfm pldl1strm, [%8, #320]\n\t"
			    "ldp %0, %1, [%8, #64]\n\t"
			    "ldp %2, %3, [%8, #80]\n\t"
			    "ldp %4, %5, [%8, #96]\n\t"
			    "ldp %6, %7, [%8, #112]"
			    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
			      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7)
			    : "r"(s)
			    : "memory");
			__asm__ volatile (
			    "stnp %0, %1, [%8, #64]\n\t"
			    "stnp %2, %3, [%8, #80]\n\t"
			    "stnp %4, %5, [%8, #96]\n\t"
			    "stnp %6, %7, [%8, #112]"
			    :
			    : "r"(r0), "r"(r1), "r"(r2), "r"(r3),
			      "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(d)
			    : "memory");
			s += 128;
			d += 128;
			n -= 128;
		}
		while (n >= 64) {
			uint64_t r0, r1, r2, r3, r4, r5, r6, r7;

			__asm__ volatile (
			    "ldp %0, %1, [%8]\n\t"
			    "ldp %2, %3, [%8, #16]\n\t"
			    "ldp %4, %5, [%8, #32]\n\t"
			    "ldp %6, %7, [%8, #48]"
			    : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3),
			      "=&r"(r4), "=&r"(r5), "=&r"(r6), "=&r"(r7)
			    : "r"(s)
			    : "memory");
			__asm__ volatile (
			    "stnp %0, %1, [%8]\n\t"
			    "stnp %2, %3, [%8, #16]\n\t"
			    "stnp %4, %5, [%8, #32]\n\t"
			    "stnp %6, %7, [%8, #48]"
			    :
			    : "r"(r0), "r"(r1), "r"(r2), "r"(r3),
			      "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(d)
			    : "memory");
			s += 64;
			d += 64;
			n -= 64;
		}
		if (n > 0) {
			memcpy(d, s, n);
		}
		return;
	}
#endif
	memcpy(dst, src, bytes);
}

static inline void
fbHashBand(const uint8_t * pixels, uint32_t stride, int32_t sy, int32_t sx,
    int32_t y0, int32_t y1, size_t rowBytes, uint64_t * outH0, uint64_t * outH1)
{
	uint64_t h0 = 0x243f6a8885a308d3ULL ^ ((uint64_t) y0 << 32) ^ (uint64_t) y1;
	uint64_t h1 = 0x13198a2e03707344ULL ^ (uint64_t) rowBytes;

	for (int32_t y = y0; y < y1; y++) {
		const uint8_t * s = pixels + (size_t) (sy + y) * stride + (size_t) sx * 4;
		size_t n = rowBytes;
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
		if (n >= 4) {
			uint32_t v;
			memcpy(&v, s, 4);
			h0 ^= (uint64_t) v;
			h1 += (uint64_t) v * 0x9e3779b97f4a7c15ULL;
		}
	}
	*outH0 = h0;
	*outH1 = h1;
}

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	uint32_t targetH = fHwScaleEnabled ? fHeight : fPanelHeight;

	if (job->dirtyBand && y0 < y1) {
		int32_t cy0 = y0 < 0 ? 0 : y0;
		int32_t cy1 = y1 > (int32_t) targetH ? (int32_t) targetH : y1;
		size_t rowBytes = (size_t) sw * 4;
		unsigned slot = job->flipSlot;
		uint64_t skipped = 0, total = 0;

		for (int32_t by = cy0; by < cy1; by += FB_DIRTY_BAND_ROWS) {
			int32_t byEnd = by + FB_DIRTY_BAND_ROWS;
			if (byEnd > cy1) {
				byEnd = cy1;
			}
			unsigned band = (unsigned) (by / FB_DIRTY_BAND_ROWS);
			if (job->invalidate) {
				fbInvalidateRange(pixels + (size_t) (sy + by) * stride, (size_t) (byEnd - by) * stride);
			}
			uint64_t h0, h1;
			fbHashBand(pixels, stride, sy, sx, by, byEnd, rowBytes, &h0, &h1);
			total++;
			if (gBandValid[slot][band] != 0 &&
			    gBandHash[slot][band][0] == h0 && gBandHash[slot][band][1] == h1) {
				skipped++;
				continue;
			}
			uint32_t dstRowBytes = activeRowBytes();
			for (int32_t y = by; y < byEnd; y++) {
				uint32_t * to = (uint32_t *) (fBase + (size_t) y * dstRowBytes);
				const uint8_t * srcRow = pixels + (size_t) (sy + y) * stride + (size_t) sx * 4;
				fbCopyRowWC(to, srcRow, rowBytes);
			}
			gBandHash[slot][band][0] = h0;
			gBandHash[slot][band][1] = h1;
			gBandValid[slot][band] = 1;
		}
		__atomic_add_fetch(&fStatDirtySkip, skipped, __ATOMIC_RELAXED);
		__atomic_add_fetch(&fStatDirtyTotal, total, __ATOMIC_RELAXED);
		__atomic_add_fetch(&gFrameDirtySkip, (uint32_t) skipped, __ATOMIC_RELAXED);
		__atomic_add_fetch(&gFrameDirtyTotal, (uint32_t) total, __ATOMIC_RELAXED);
		return;
	}

	if (job->invalidate && y0 < y1) {
		int32_t cy0 = y0 < 0 ? 0 : y0;
		int32_t cy1 = y1 > (int32_t) targetH ? (int32_t) targetH : y1;
		if (cy0 < cy1) {
			int32_t src0 = job->unscaled ? (sy + cy0 - py0) : (sy + (int32_t)((int64_t)(cy0 - py0) * sh / (py1 - py0)));
			int32_t src1 = job->unscaled ? (sy + cy1 - py0) : (sy + (int32_t)((int64_t)(cy1 - 1 - py0) * sh / (py1 - py0)) + (filter ? 2 : 1));
			if (src0 < sy) src0 = sy;
			if (src1 > sy + sh) src1 = sy + sh;
			if (src1 > src0) {
				fbInvalidateRange(pixels + (size_t) src0 * stride, (size_t) (src1 - src0) * stride);
			}
		}
	}

	uint32_t dstRowBytes = activeRowBytes();
	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= targetH) {
			continue;
		}
		to = (uint32_t *) (fBase + (size_t) y * dstRowBytes);
		if (job->unscaled) {
			/* not scaled at all (or hardware-scaled by DPU VIG0 QSEED3LITE) */
			const uint8_t * srcRow = pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4;
			if (y + 1 < y1 && (uint32_t) (y + 1) < targetH) {
				__builtin_prefetch(srcRow + stride, 0, 0);
				__builtin_prefetch(srcRow + stride + 128, 0, 0);
			}
			fbCopyRowWC(to + px0, srcRow, (size_t) sw * 4);
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;
			uint32_t n = (uint32_t) (cx1 - cx0);
			uint32_t i = 0;

			if (n > 0 && (((uintptr_t) out) & 4)) {
				uint32_t c = column[0], w = weights[0], a = from[c];
				out[0] = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
				out++;
				column++;
				weights++;
				n--;
			}
			uint64_t * __restrict out64 = (uint64_t *) out;
			for (; i + 2 <= n; i += 2) {
				uint32_t c0 = column[i], w0 = weights[i], a0 = from[c0];
				uint32_t c1 = column[i + 1], w1 = weights[i + 1], a1 = from[c1];
				uint32_t p0 = w0 == 0 || a0 == from[c0 + 1] ? a0 : blend(a0, from[c0 + 1], w0);
				uint32_t p1 = w1 == 0 || a1 == from[c1 + 1] ? a1 : blend(a1, from[c1 + 1], w1);

				out64[i >> 1] = (uint64_t) p0 | ((uint64_t) p1 << 32);
			}
			for (; i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];

				out[i] = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
			}
		} else {
			const uint32_t * __restrict col = fColumn + cx0;
			uint32_t * __restrict out = to + cx0;
			uint32_t n = (uint32_t) (cx1 - cx0);
			uint32_t i = 0;

			if (y + 1 < y1 && (uint32_t) (y + 1) < fPanelHeight) {
				const uint8_t * nextRow = pixels + (size_t) (sy + (int64_t) (y + 1 - py0) * sh / (py1 - py0)) * stride;
				__builtin_prefetch(nextRow, 0, 0);
				__builtin_prefetch(nextRow + 128, 0, 0);
			}
			while (n > 0 && (((uintptr_t) out) & 15)) {
				*out++ = from[*col++];
				n--;
			}
#if defined(__aarch64__)
			uint64_t * __restrict out64 = (uint64_t *) out;
			for (; i + 8 <= n; i += 8) {
				uint64_t p0 = (uint64_t) from[col[i]]     | ((uint64_t) from[col[i + 1]] << 32);
				uint64_t p1 = (uint64_t) from[col[i + 2]] | ((uint64_t) from[col[i + 3]] << 32);
				uint64_t p2 = (uint64_t) from[col[i + 4]] | ((uint64_t) from[col[i + 5]] << 32);
				uint64_t p3 = (uint64_t) from[col[i + 6]] | ((uint64_t) from[col[i + 7]] << 32);
				uint64_t * dst = out64 + (i >> 1);

				__asm__ volatile (
				    "stnp %0, %1, [%4]\n\t"
				    "stnp %2, %3, [%4, #16]"
				    :
				    : "r"(p0), "r"(p1), "r"(p2), "r"(p3), "r"(dst)
				    : "memory");
			}
			for (; i + 4 <= n; i += 4) {
				uint64_t p0 = (uint64_t) from[col[i]]     | ((uint64_t) from[col[i + 1]] << 32);
				uint64_t p1 = (uint64_t) from[col[i + 2]] | ((uint64_t) from[col[i + 3]] << 32);

				out64[i >> 1] = p0;
				out64[(i >> 1) + 1] = p1;
			}
#else
			uint64_t * __restrict out64 = (uint64_t *) out;
			for (; i + 4 <= n; i += 4) {
				uint64_t p0 = (uint64_t) from[col[i]] | ((uint64_t) from[col[i + 1]] << 32);
				uint64_t p1 = (uint64_t) from[col[i + 2]] | ((uint64_t) from[col[i + 3]] << 32);

				out64[i >> 1] = p0;
				out64[(i >> 1) + 1] = p1;
			}
#endif
			for (; i < n; i++) {
				out[i] = from[col[i]];
			}
		}
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		rows = job->ry1 - job->ry0;
		if (job->dirtyBand) {
			int32_t bands = (rows + FB_DIRTY_BAND_ROWS - 1) / FB_DIRTY_BAND_ROWS;
			y0 = job->ry0 + (int32_t) ((int64_t) bands * (index + 1) / fb->fThreads) * FB_DIRTY_BAND_ROWS;
			y1 = job->ry0 + (int32_t) ((int64_t) bands * (index + 2) / fb->fThreads) * FB_DIRTY_BAND_ROWS;
			if (y0 > job->ry1) y0 = job->ry1;
			if (y1 > job->ry1) y1 = job->ry1;
		} else {
			y0 = job->ry0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
			y1 = job->ry0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
		}
		blend = fb->fHelperBlend[index];
		fb->beamWait(job, y0, y1);
		{
			uint64_t began = mach_absolute_time();

			fb->drawRows(job, y0, y1, blend);
			fb->beamShareDone(job, index + 1, y0, y1, began);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/* fb_beam: whether the interface's counters count as they should, and how many lines and how long a scan is. */
void
IOMobileFramebuffer::beamProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->beamProbe();
}

void
IOMobileFramebuffer::beamProbe(void)
{
	vm_offset_t intf;
	uint32_t first, frames, line, lines = 0, smallest = ~0u;
	uint64_t began, ended, until;

	IOSleep(5000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: no display interface known for this SoC (fb_intf=): frames stay on their beat\n");
		return;
	}
	if (!(*(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN) & 1)) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's timing engine is off: frames stay on their beat\n");
		return;
	}
	/* a whole number of scans, from one frame's start to another's */
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == first && mach_absolute_time() < until) {
	}
	began = mach_absolute_time();
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += began;
	while (mach_absolute_time() < until) {
		line = *(volatile uint32_t *)(intf + INTF_LINE_COUNT);
		lines = line > lines ? line : lines;
		smallest = line < smallest ? line : smallest;
	}
	IOSleep(450);
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == frames && mach_absolute_time() < until) {
	}
	ended = mach_absolute_time();
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT) - first;
	if (frames == 0 || lines < fPanelHeight || lines > fPanelHeight * 2 || smallest > fPanelHeight / 4) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's counters do not count as they should (%u frames, lines %u to %u): "
		    "frames stay on their beat\n", frames, smallest, lines);
		return;
	}
	fBeamLines = lines + 1;
	fBeamPeriod = (ended - began) / frames;
	absolutetime_to_nanoseconds(fBeamPeriod, &began);
	IOLog("MiniIOMobileFramebuffer: fb_beam: the panel's scan is %u lines, %llu us: frames are written behind it from now on\n",
	    fBeamLines, began / NSEC_PER_USEC);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	fBeamIntf = intf;
	if (gFlip != 0) {
		dpuFlipProbe();
		if (fFlipDiag[0] != '\0') {
			IOSleep(55000);
			IOLog("MiniIOMobileFramebuffer: fb_flip (t=60s): %s\n", fFlipDiag);
		}
	}
}

void
IOMobileFramebuffer::dpuFlipProbe(void)
{
	static const struct { uint32_t off; uint32_t flush; const char *name; } sspps[] = {
		{ 0x05000u, 1u << 0,  "VIG0" },
		{ 0x07000u, 1u << 1,  "VIG1" },
		{ 0x25000u, 1u << 11, "DMA0" },
		{ 0x27000u, 1u << 12, "DMA1" },
		{ 0x29000u, 1u << 24, "DMA2" },
		{ 0x2b000u, 1u << 25, "DMA3" },
		{ 0x2d000u, 1u << 13, "DMA4" },
	};
	static const uint32_t ctls[] = { 0x16000u, 0x17000u, 0x18000u, 0x19000u };
	char version[128] = "";

	if (!PE_parse_boot_argn("hakios_kver", version, sizeof(version)) || strnstr(version, "-sm8735-", sizeof(version)) == NULL) {
		return;
	}
	uint64_t fbPhys = kvtophys((vm_offset_t) fBase);
	uint64_t fbBytes = (uint64_t) fPanelHeight * fRowBytes;
	if (fbPhys < DPU_CONT_SPLASH_BASE || fbBytes == 0 || fbBytes > DPU_FLIP_STRIDE_BYTES ||
	    fbPhys + DPU_FLIP_STRIDE_BYTES + fbBytes > DPU_CONT_SPLASH_BASE + DPU_CONT_SPLASH_SIZE) {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "boot fb %#llx (%llu B) outside cont_splash; disabled", fbPhys, fbBytes);
		IOLog("MiniIOMobileFramebuffer: fb_flip: %s\n", fFlipDiag);
		return;
	}
	vm_offset_t mdp = ml_io_map(DPU_SM8735_MDP_BASE, DPU_SM8735_MDP_SIZE);
	if (mdp == 0) {
		return;
	}
	unsigned matchCount = 0;
	unsigned activeIdx = 0;
	uint32_t matchOff[2] = { 0, 0 }, matchDelta[2] = { 0, 0 }, matchFlush = 0;
	const char *matchName[2] = { "", "" };
	char dump[192] = "";
	int dpos = 0;
	bool canTriple = (fbPhys + 2 * DPU_FLIP_STRIDE_BYTES + fbBytes <= DPU_CONT_SPLASH_BASE + DPU_CONT_SPLASH_SIZE);
	for (unsigned i = 0; i < sizeof(sspps) / sizeof(sspps[0]); i++) {
		uint32_t addr = *(volatile uint32_t *)(mdp + sspps[i].off + SSPP_SRC0_ADDR);
		uint32_t stride = *(volatile uint32_t *)(mdp + sspps[i].off + SSPP_SRC_YSTRIDE0);
		if (addr != 0 && addr != 0xffffffffu && dpos < (int)sizeof(dump) - 32) {
			dpos += snprintf(dump + dpos, sizeof(dump) - dpos, "%s=%#x/%u ", sspps[i].name, addr, stride & 0xffffu);
		}
		/* Match any of the 3 cont_splash buffers across warm xnuloader restarts. */
		int slot = -1;
		uint32_t slotBase = 0;
		for (unsigned b = 0; b < (canTriple ? 3u : 2u); b++) {
			uint32_t base = (uint32_t)(fbPhys + (uint64_t) b * DPU_FLIP_STRIDE_BYTES);
			if (addr >= base && addr < base + (uint32_t) fbBytes) {
				slot = (int) b;
				slotBase = base;
				break;
			}
		}
		uint32_t s0 = stride & 0xffffu;
		bool smmuWarm = (slot < 0 && i == 0 && addr >= (uint32_t)DD_IOVA_BASE &&
		    addr < (uint32_t)(DD_IOVA_BASE + (uint64_t)DD_SLOTS * DD_SLOT_BYTES) &&
		    s0 >= 1024u && s0 <= 16384u && (s0 & 63u) == 0);
		bool dramWarm = (slot < 0 && i == 0 && addr >= 0x80000000u && addr < 0xffff0000u &&
		    s0 >= 1024u && s0 <= 16384u && (s0 & 63u) == 0);
		dramWarm = dramWarm || smmuWarm;
		if (dramWarm) {
			slot = 0;
			slotBase = addr;
		}
		if (matchCount < 2 && slot >= 0 && (s0 == fRowBytes || (s0 >= 1024u && s0 <= 16384u && (s0 & 63u) == 0))) {
			matchOff[matchCount] = sspps[i].off;
			matchDelta[matchCount] = (!dramWarm && s0 == fRowBytes) ? (addr - slotBase) : 0;
			matchName[matchCount] = sspps[i].name;
			matchFlush |= sspps[i].flush;
			if (matchCount == 0) {
				activeIdx = (unsigned) slot;
			}
			matchCount++;
		}
	}
	int foundCtl = -1;
	uint32_t ctlActive = 0;
	for (unsigned i = 0; i < sizeof(ctls) / sizeof(ctls[0]); i++) {
		uint32_t active = *(volatile uint32_t *)(mdp + ctls[i] + CTL_INTF_ACTIVE);
		if (active != 0 && active != 0xffffffffu) {
			foundCtl = (int) i;
			ctlActive = active;
			break;
		}
	}
	if (matchCount == 0) {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "no SSPP matched fb=%#llx stride=%u (ctl=%d/%#x) sspps:[%s]",
		    fbPhys, fRowBytes, foundCtl, ctlActive, dump);
		IOLog("MiniIOMobileFramebuffer: fb_flip: %s\n", fFlipDiag);
		return;
	}
	if (foundCtl < 0) {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "no active CTL for %s (fb=%#llx) sspps:[%s]",
		    matchName[0], fbPhys, dump);
		IOLog("MiniIOMobileFramebuffer: fb_flip: %s\n", fFlipDiag);
		return;
	}
	uint64_t phys1 = fbPhys + DPU_FLIP_STRIDE_BYTES;
	IOMemoryDescriptor * desc1 = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress) phys1, (IOByteCount) fbBytes, kIODirectionInOut);
	if (desc1 == NULL) {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "IOMemoryDescriptor::withPhysicalAddress(%#llx, %llu) failed", phys1, fbBytes);
		IOLog("MiniIOMobileFramebuffer: fb_flip: %s\n", fFlipDiag);
		return;
	}
	IOMemoryMap * mapObj1 = desc1->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
	desc1->release();
	if (mapObj1 == NULL) {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "createMappingInTask(%#llx, %llu) failed", phys1, fbBytes);
		IOLog("MiniIOMobileFramebuffer: fb_flip: %s\n", fFlipDiag);
		return;
	}
	vm_offset_t map1 = (vm_offset_t) mapObj1->getVirtualAddress();

	uint64_t phys2 = fbPhys + 2 * DPU_FLIP_STRIDE_BYTES;
	vm_offset_t map2 = 0;
	unsigned bufCount = 2;
	if (canTriple) {
		IOMemoryDescriptor * desc2 = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress) phys2, (IOByteCount) fbBytes, kIODirectionInOut);
		if (desc2 != NULL) {
			IOMemoryMap * mapObj2 = desc2->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
			desc2->release();
			if (mapObj2 != NULL) {
				map2 = (vm_offset_t) mapObj2->getVirtualAddress();
				bufCount = 3;
			}
		}
	}
	if (activeIdx >= bufCount) {
		activeIdx = 0;
	}
	IOLockLock(fLock);
	fFlipMdp = mdp;
	fFlipSsppCount = matchCount;
	for (unsigned i = 0; i < matchCount; i++) {
		fFlipSsppOff[i] = matchOff[i];
		fFlipSsppDelta[i] = matchDelta[i];
	}
	fFlipFlushBit = matchFlush;
	fFlipCtlOff = ctls[foundCtl];
	fFlipBuf[0] = fBase;
	fFlipBuf[1] = (uint8_t *) map1;
	fFlipBuf[2] = (uint8_t *) map2;
	fFlipPhys[0] = (uint32_t) fbPhys;
	fFlipPhys[1] = (uint32_t) phys1;
	fFlipPhys[2] = (uint32_t) phys2;
	fFlipCount = bufCount;
	for (unsigned b = 0; b < bufCount; b++) {
		if (b != activeIdx) {
			memcpy(fFlipBuf[b], fFlipBuf[activeIdx], (size_t) fbBytes);
		}
	}
	fFlipFront = activeIdx;
	fFlipPending = -1;
	fFlipBack = (activeIdx + 1) % bufCount;
	fBase = fFlipBuf[fFlipBack];
	fFlipEnabled = true;

	uint32_t qseedVer = 0;
	if (gHwScale != 0 && matchCount == 1 && matchOff[0] == 0x05000u &&
	    (fWidth != fPanelWidth || fHeight != fPanelHeight) &&
	    fWidth > 0 && fHeight > 0 && fWidth <= fPanelWidth && fHeight <= fPanelHeight &&
	    (uint64_t) fWidth * 4 <= fRowBytes) {
		vm_offset_t vig = mdp + matchOff[0];
		vm_offset_t qseed = vig + QSEED3_OFFSET;
		qseedVer = *(volatile uint32_t *)(qseed + QSEED3_HW_VERSION);
		uint32_t qseedMaj = (qseedVer >> 16) ? (qseedVer >> 16) : (qseedVer & 0xffffu);
		if (qseedVer != 0 && qseedVer != 0xffffffffu && qseedMaj >= 0x2000u) {
			uint32_t srcPacked = (fHeight << 16) | fWidth;
			uint32_t dstPacked = (fPanelHeight << 16) | fPanelWidth;
			uint32_t phaseX = (uint32_t) (((uint64_t) fWidth << 21) / fPanelWidth) & 0xffffffu;
			uint32_t phaseY = (uint32_t) (((uint64_t) fHeight << 21) / fPanelHeight) & 0xffffffu;
			uint32_t preloadH = 4u;
			uint32_t preloadV = (qseedMaj >= 0x3000u) ? 2u : 3u;
			uint32_t preload = preloadH | (preloadV << 8) | (preloadH << 16) | (preloadV << 24);
			uint32_t srcFmt = *(volatile uint32_t *)(vig + SSPP_SRC_FORMAT);
			uint32_t opMode = (1u << 0) | (3u << 16) | (1u << 31) | (1u << 14);
			if (srcFmt & (1u << 8)) {
				opMode |= (1u << 10) | (1u << 29);
			}

			*(volatile uint32_t *)(vig + SSPP_SRC_SIZE) = srcPacked;
			*(volatile uint32_t *)(vig + SSPP_SRC_XY) = 0;
			*(volatile uint32_t *)(vig + SSPP_OUT_SIZE) = dstPacked;
			*(volatile uint32_t *)(vig + SSPP_OUT_XY) = 0;
			*(volatile uint32_t *)(vig + SSPP_SRC_OP_MODE) |= (1u << 31);
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C0_LR) = 0;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C0_TB) = 0;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C0_REQ) = srcPacked;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C1C2_LR) = 0;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C1C2_TB) = 0;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C1C2_REQ) = srcPacked;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C3_LR) = 0;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C3_TB) = 0;
			*(volatile uint32_t *)(vig + SSPP_SW_PIX_EXT_C3_REQ) = srcPacked;

			*(volatile uint32_t *)(qseed + QSEED3_PHASE_INIT_Y_H) = 0;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_INIT_Y_V) = 0;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_INIT_UV_H) = 0;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_INIT_UV_V) = 0;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_STEP_Y_H) = phaseX;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_STEP_Y_V) = phaseY;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_STEP_UV_H) = phaseX;
			*(volatile uint32_t *)(qseed + QSEED3_PHASE_STEP_UV_V) = phaseY;
			*(volatile uint32_t *)(qseed + QSEED3_PRELOAD) = preload;
			*(volatile uint32_t *)(qseed + QSEED3_SRC_SIZE_Y_RGB_A) = srcPacked;
			*(volatile uint32_t *)(qseed + QSEED3_SRC_SIZE_UV) = srcPacked;
			*(volatile uint32_t *)(qseed + QSEED3_DST_SIZE) = dstPacked;
			*(volatile uint32_t *)(qseed + QSEED3_OP_MODE) = opMode;
			__asm__ volatile ("dsb sy" ::: "memory");
			*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) = fFlipFlushBit;
			fHwScaleEnabled = true;
		}
	}
	if (gDirectScanout != 0 && fFlipEnabled && fHwScaleEnabled && fFlipSsppCount == 1 && fFlipCount >= 3) {
		if (gDirectLock == NULL) {
			gDirectLock = IOLockAlloc();
		}
		if (gDirectLock != NULL) {
			gDirectWidth = fWidth;
			gDirectHeight = fHeight;
			/* Pack 4 non-overlapping slots inside 43 MB cont_splash (4 x 0x00ac0000 = 0x02b00000):
			 * account for 256-byte IOSurface row alignment (e.g. 1125*4 -> 4608 B/row * 2436 = 0xab4800 < 0xac0000).
			 * Slot 0 (0xfc800000) stays dedicated to fallback/console with compact stride alignedRow so it never overlaps slot 1. */
			uint64_t alignedRow = ((uint64_t) fWidth * 4ULL + 255ULL) & ~255ULL;
			uint64_t directBytes = alignedRow * (uint64_t) fHeight + 2ULL * PAGE_SIZE;
			uint64_t directStride = (directBytes + 0xffffULL) & ~0xffffULL;
			if (directStride < 0x00ac0000ULL && fbPhys + 4ULL * 0x00ac0000ULL <= DPU_CONT_SPLASH_BASE + DPU_CONT_SPLASH_SIZE) {
				directStride = 0x00ac0000ULL;
			}
			bool packed3 = (fbPhys + 4ULL * directStride <= DPU_CONT_SPLASH_BASE + DPU_CONT_SPLASH_SIZE) &&
			    (alignedRow <= fRowBytes) && (alignedRow * (uint64_t) fHeight <= directStride);
			uint32_t slot0Stride = packed3 ? (uint32_t) alignedRow : fRowBytes;
			/* Ensure DPU is scanning slot 0 with non-overlapping stride before handing out packed direct-scanout slots. */
			uint32_t curSsppAddr = *(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC0_ADDR);
			uint32_t curSsppStride = *(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC_YSTRIDE0) & 0xffffu;
			if (fFlipFront != 0 || curSsppAddr != fFlipPhys[0] || curSsppStride != slot0Stride) {
				if (packed3) {
					size_t copyRow = (size_t) fWidth * 4;
					uint8_t * srcBuf = fFlipBuf[fFlipFront];
					for (uint32_t y = 0; y < fHeight; y++) {
						memmove(fFlipBuf[0] + (size_t) y * slot0Stride,
						    srcBuf + (size_t) y * fRowBytes, copyRow);
					}
				} else if (fFlipFront != 0) {
					memcpy(fFlipBuf[0], fFlipBuf[fFlipFront], (size_t) fbBytes);
				}
				__asm__ volatile ("dsb sy" ::: "memory");
				*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC_YSTRIDE0) = slot0Stride;
				*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC0_ADDR) = fFlipPhys[0];
				__asm__ volatile ("dsb sy" ::: "memory");
				*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) = fFlipFlushBit;
				for (unsigned w = 0; w < 120 && (*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0; w++) {
					IODelay(150);
				}
				fFlipFront = 0;
				fFlipPending = -1;
				fFlipBack = 0;
				fBase = fFlipBuf[0];
			}
			if (packed3) {
				fDirectFallbackStride = (uint32_t) alignedRow;
				gDirectSlotSize = directStride;
				gDirectSlotCount = 3;
				gDirectSlotPhys[0] = fbPhys + 1ULL * directStride;
				gDirectSlotPhys[1] = fbPhys + 2ULL * directStride;
				gDirectSlotPhys[2] = fbPhys + 3ULL * directStride;
				gDirectSlotUsed[0] = false;
				gDirectSlotUsed[1] = false;
				gDirectSlotUsed[2] = false;
			} else {
				fDirectFallbackStride = 0;
				gDirectSlotSize = DPU_FLIP_STRIDE_BYTES;
				gDirectSlotCount = 2;
				gDirectSlotPhys[0] = fFlipPhys[1];
				gDirectSlotPhys[1] = fFlipPhys[2];
				gDirectSlotPhys[2] = 0;
				gDirectSlotUsed[0] = false;
				gDirectSlotUsed[1] = false;
				gDirectSlotUsed[2] = false;
			}
			__atomic_store_n(&gDirectFB, this, __ATOMIC_RELEASE);
			gDirectReady = true;
		}
	}
	IOLockUnlock(fLock);
	if (gDirectReady && gDirectSmmu) {
		(void) dpuSmmuSetup();
	}
	char scaleInfo[96] = "";
	if (fHwScaleEnabled) {
		snprintf(scaleInfo, sizeof(scaleInfo), " hwscale=%ux%u->%ux%u(qseed=%#x)",
		    fWidth, fHeight, fPanelWidth, fPanelHeight, qseedVer);
	} else if (gHwScale != 0 && matchCount == 1 && matchOff[0] == 0x05000u) {
		uint32_t v2000 = *(volatile uint32_t *)(mdp + matchOff[0] + 0x2000u);
		uint32_t v0200 = *(volatile uint32_t *)(mdp + matchOff[0] + 0x0200u);
		snprintf(scaleInfo, sizeof(scaleInfo), " hwscale=off(qseed@a00=%#x @2000=%#x @200=%#x)",
		    qseedVer, v2000, v0200);
	}
	if (bufCount == 3) {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "ACTIVE %u pipe(s) (%s+%#x%s%s) CTL%d+%#x(intf=%#x) flush=%#x 3x bufs=%#x/%#x/%#x (front=%u)%s%s",
		    matchCount, matchName[0], matchOff[0], matchCount > 1 ? "+" : "", matchCount > 1 ? matchName[1] : "",
		    foundCtl, fFlipCtlOff, ctlActive, fFlipFlushBit, fFlipPhys[0], fFlipPhys[1], fFlipPhys[2], fFlipFront, scaleInfo,
		    gDirectReady ? (gDpuSmmu.ready ? " direct=3x+smmu" : " direct=3x") : "");
	} else {
		snprintf(fFlipDiag, sizeof(fFlipDiag), "ACTIVE %u pipe(s) (%s+%#x%s%s) CTL%d+%#x(intf=%#x) flush=%#x 2x bufs=%#x/%#x (front=%u)%s",
		    matchCount, matchName[0], matchOff[0], matchCount > 1 ? "+" : "", matchCount > 1 ? matchName[1] : "",
		    foundCtl, fFlipCtlOff, ctlActive, fFlipFlushBit, fFlipPhys[0], fFlipPhys[1], fFlipFront, scaleInfo);
	}
	IOLog("MiniIOMobileFramebuffer: fb_flip: %s\n", fFlipDiag);
}

/* Under fLock: select a free back-buffer without waiting when triple-buffered. */
void
IOMobileFramebuffer::flipBegin(void)
{
	if (!fFlipEnabled) {
		return;
	}
	if (gDirectReady) {
		if (gDirectSlotCount >= 3) {
			/* Slot 0 (0xfc800000) with compact fDirectFallbackStride is strictly disjoint from the 3 packed direct slots. */
			if (fFlipPending == 0) {
				for (unsigned w = 0; w < 120 && (*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0; w++) {
					IODelay(150);
				}
				fFlipFront = 0;
				fFlipPending = -1;
			}
			fFlipBack = 0;
			fBase = fFlipBuf[0];
			return;
		}
		/* Prefer a cont_splash slot not owned by any direct-scanout IOSurface, and never overwrite fDirectCur. */
		uint32_t curPhys = fDirectCur != NULL ? fDirectCur->scanoutPhys : 0;
		uint32_t retPhys = fDirectRetiring != NULL ? fDirectRetiring->scanoutPhys : 0;
		unsigned chosen = 0;
		bool found = false;
		for (unsigned i = 0; i < fFlipCount; i++) {
			if (!directSlotIsUsed(fFlipPhys[i]) && fFlipPhys[i] != curPhys && fFlipPhys[i] != retPhys) {
				chosen = i;
				found = true;
				break;
			}
		}
		if (!found) {
			for (unsigned i = 0; i < fFlipCount; i++) {
				if (fFlipPhys[i] != curPhys && fFlipPhys[i] != retPhys) {
					chosen = i;
					break;
				}
			}
		}
		fFlipBack = chosen;
		fBase = fFlipBuf[chosen];
		return;
	}
	bool pending = (*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0;
	if (!pending && fFlipPending >= 0) {
		fFlipFront = (unsigned) fFlipPending;
		fFlipPending = -1;
	}
	if (fFlipCount >= 3) {
		for (unsigned i = 0; i < fFlipCount; i++) {
			if (i != fFlipFront && (int) i != fFlipPending) {
				fFlipBack = i;
				break;
			}
		}
	} else {
		for (unsigned w = 0; w < 50 && (*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0; w++) {
			IODelay(200);
		}
		if (fFlipPending >= 0) {
			fFlipFront = (unsigned) fFlipPending;
			fFlipPending = -1;
		}
		fFlipBack = fFlipFront ^ 1;
	}
	fBase = fFlipBuf[fFlipBack];
}

/* Under fLock: publish fFlipBack to DPU SSPP(s) and arm CTL_FLUSH for next VSYNC. */
void
IOMobileFramebuffer::flipCommit(void)
{
	if (!fFlipEnabled) {
		return;
	}
	uint32_t stride = activeRowBytes();
	__asm__ volatile ("dsb sy" ::: "memory");
	for (unsigned i = 0; i < fFlipSsppCount; i++) {
		*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[i] + SSPP_SRC_YSTRIDE0) = stride;
		*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[i] + SSPP_SRC0_ADDR) = fFlipPhys[fFlipBack] + fFlipSsppDelta[i];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) = fFlipFlushBit;
	__asm__ volatile ("dsb sy" ::: "memory");
	fFlipPending = (int) fFlipBack;
}

/* True once DPU has advanced past waitFrame AND entered active scan of the new frame (past VBP + 64 active lines). */
bool
IOMobileFramebuffer::directFramePastLatch(uint32_t waitFrame) const
{
	if (fBeamIntf == 0) {
		return true;
	}
	uint32_t f0 = *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT);
	int32_t diff = (int32_t)(f0 - waitFrame);
	if (diff < 1) {
		return false;
	}
	if (diff >= 2) {
		return true;
	}
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint32_t f1 = *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT);
	if (f1 != f0) {
		/* Frame wrapped again while reading line: already >= 2 frames past waitFrame. */
		return (int32_t)(f1 - waitFrame) >= 2;
	}
	uint32_t blank = (fBeamLines > fPanelHeight) ? (fBeamLines - fPanelHeight) : 0;
	uint32_t latchLines = (gDirectLatchLines <= 256u) ? gDirectLatchLines : 16u;
	uint32_t minLine = blank + latchLines;
	if (fBeamLines > 0 && minLine >= fBeamLines) {
		minLine = fBeamLines / 4u;
	}
	return line >= minLine;
}

/* Without fLock: wait until DPU clears CTL_FLUSH and is actively scanning the new frame past waitFrame. */
bool
IOMobileFramebuffer::waitDirectFlushUnlocked(uint32_t waitFrame, uint32_t maxUs)
{
	unsigned steps = maxUs / 15u;
	for (unsigned w = 0; w < steps; w++) {
		bool flushBusy = (*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0;
		if (!flushBusy && directFramePastLatch(waitFrame)) {
			return true;
		}
		delay_for_interval(15, NSEC_PER_USEC);
	}
	bool flushBusy = (*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0;
	return !flushBusy && directFramePastLatch(waitFrame);
}

/* Under fLock: release fDirectRetiring once one additional full VSYNC has elapsed after latch. */
void
IOMobileFramebuffer::releaseDirectRetiringLocked(bool force)
{
	if (fDirectRetiring == NULL) {
		return;
	}
	if (!force && fFlipEnabled && fBeamIntf != 0) {
		uint32_t curFrame = *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT);
		if ((int32_t)(curFrame - fDirectRetireFrame) < 1) {
			return;
		}
	}
	if (gDirectVsync) {
		MiniIOSurfaceUseCount(fDirectRetiring, -1);
	}
	fDirectRetiring->release();
	fDirectRetiring = NULL;
	fDirectRetiringSwapID = 0;
	__atomic_store_n(&fDirectRetiringSid, 0u, __ATOMIC_RELEASE);
	IOLockWakeup(fLock, &fDirectInFlight, false);
}

/* Under fLock: if DPU has latched fDirectPending at VSYNC, promote it to fDirectCur and retire the old surface. */
bool
IOMobileFramebuffer::retireDirectPendingLocked(bool force)
{
	bool progressed = false;
	/* Never force-drop fDirectRetiring during a normal promote check: wait for its extra VSYNC to complete. */
	if (fDirectRetiring != NULL) {
		releaseDirectRetiringLocked(false);
		if (fDirectRetiring == NULL) {
			progressed = true;
		}
	}
	if (fDirectPending == NULL) {
		return progressed;
	}
	bool flushBusy = fFlipEnabled && ((*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) & fFlipFlushBit) != 0);
	bool pastLatch = !fFlipEnabled || directFramePastLatch(fDirectFlipFrame);
	if (flushBusy || !pastLatch) {
		if (!force) {
			return progressed;
		}
		fStatDirectRetireEarly++;
	}
	if (fDirectCur != NULL) {
		if (directDoubleRetireActive() && gDirectVsync && fBeamIntf != 0) {
			/* Hold old fDirectCur for 1 full extra VSYNC so bottom scanlines (Dock) never flicker. */
			if (fDirectRetiring != NULL) {
				releaseDirectRetiringLocked(true);
			}
			fDirectRetiring = fDirectCur;
			fDirectRetiringSwapID = fDirectCurSwapID;
			__atomic_store_n(&fDirectRetiringSid, fDirectRetiring->sid, __ATOMIC_RELEASE);
			fDirectRetireFrame = *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT);
		} else {
			if (gDirectVsync) {
				MiniIOSurfaceUseCount(fDirectCur, -1);
			}
			fDirectCur->release();
		}
	}
	fDirectCur = fDirectPending;
	fDirectCurSwapID = fDirectPendingSwapID;
	fDirectPending = NULL;
	fDirectPendingSwapID = 0;
	__atomic_store_n(&fDirectCurSid, fDirectCur != NULL ? fDirectCur->sid : 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&fDirectPendingSid, 0u, __ATOMIC_RELEASE);
	fDirectLatchedSwapID = fDirectCurSwapID;
	fDirectRetireRetries = 0;
	if (fDirectInFlight > 0) {
		__atomic_sub_fetch(&fDirectInFlight, 1, __ATOMIC_RELEASE);
	}
	IOLockWakeup(fLock, &fDirectInFlight, false);
	if (fDirectRetiring != NULL) {
		scheduleDirectRetireLocked();
	}
	return true;
}

/* Under fLock: arm a one-shot callout right after the upcoming hardware VSYNC so fDirectCur/fDirectRetiring retire promptly. */
void
IOMobileFramebuffer::scheduleDirectRetireLocked(void)
{
	if (fDirectRetireCall == NULL) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t delayTicks = 0;
	if (fBeamIntf != 0 && fBeamLines > 0 && fBeamPeriod > 0) {
		uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
		uint64_t rem = fBeamPeriod * (line < fBeamLines ? (fBeamLines - line) : 1) / fBeamLines;
		uint64_t margin;
		uint32_t retireUs = (gDirectRetireUs >= 20u && gDirectRetireUs <= 2000u) ? gDirectRetireUs : 150u;
		nanoseconds_to_absolutetime((uint64_t)retireUs * NSEC_PER_USEC, &margin);
		delayTicks = rem + margin;
	} else {
		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &delayTicks);
	}
	fDirectRetireRetries = 0;
	thread_call_enter_delayed(fDirectRetireCall, now + delayTicks);
}

void
IOMobileFramebuffer::retireDirectPending(void)
{
	if (!fFlipEnabled || fLock == NULL) {
		return;
	}
	IOLockLock(fLock);
	bool progressed = retireDirectPendingLocked(false);
	if ((fDirectPending != NULL || fDirectRetiring != NULL) && fDirectRetireCall != NULL) {
		if (progressed) {
			/* retireDirectPendingLocked already armed scheduleDirectRetireLocked() for fDirectRetiring. */
			if (fDirectPending != NULL) {
				scheduleDirectRetireLocked();
			}
		} else if (fDirectRetireRetries < 32) {
			fDirectRetireRetries++;
			uint64_t delayTicks = 0;
			if (fBeamIntf != 0 && fBeamLines > 0 && fBeamPeriod > 0) {
				uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
				uint64_t rem = fBeamPeriod * (line < fBeamLines ? (fBeamLines - line) : 1) / fBeamLines;
				uint64_t shortThresh, margin;
				nanoseconds_to_absolutetime(800 * NSEC_PER_USEC, &shortThresh);
				nanoseconds_to_absolutetime(400 * NSEC_PER_USEC, &margin);
				delayTicks = (rem > shortThresh) ? (rem + margin) : margin;
			} else {
				nanoseconds_to_absolutetime(500 * NSEC_PER_USEC, &delayTicks);
			}
			thread_call_enter_delayed(fDirectRetireCall, mach_absolute_time() + delayTicks);
		}
	}
	IOLockUnlock(fLock);
}

void
IOMobileFramebuffer::directRetireFired(thread_call_param_t self, thread_call_param_t unused __unused)
{
	((IOMobileFramebuffer *) self)->retireDirectPending();
}

void
IOMobileFramebuffer::waitDirectFlipDone(void)
{
	if (!gDirectReady || !fFlipEnabled || fLock == NULL) {
		return;
	}
	uint32_t slots = directSlotsAllocated();
	bool dblRetire = directDoubleRetireActive();
	uint32_t limit = (slots >= 3 && gDirectMaxInFlight >= 2 && !dblRetire) ? 2u : 1u;
	if (__atomic_load_n(&fDirectInFlight, __ATOMIC_ACQUIRE) < limit &&
	    (limit > 1u || __atomic_load_n(&fDirectPendingSid, __ATOMIC_ACQUIRE) == 0) &&
	    !dblRetire) {
		return;
	}
	AbsoluteTime deadline;
	clock_interval_to_deadline(500, kMillisecondScale, &deadline);
	uint64_t waitStart = mach_absolute_time();
	bool waited = false;
	IOLockLock(fLock);
	while (__atomic_load_n(&fDirectInFlight, __ATOMIC_ACQUIRE) >= limit ||
	    (limit <= 1u && fDirectPending != NULL) ||
	    (dblRetire && fDirectRetiring != NULL)) {
		retireDirectPendingLocked(false);
		if (__atomic_load_n(&fDirectInFlight, __ATOMIC_ACQUIRE) < limit &&
		    (limit > 1u || fDirectPending == NULL) &&
		    (!dblRetire || fDirectRetiring == NULL)) {
			break;
		}
		waited = true;
		if (fDirectPending != NULL) {
			uint32_t waitFrame = fDirectFlipFrame;
			IOLockUnlock(fLock);
			bool latched = waitDirectFlushUnlocked(waitFrame, 25000);
			IOLockLock(fLock);
			retireDirectPendingLocked(!latched);
			if (!latched) {
				fStatDirectSyncTimeout++;
				break;
			}
			continue;
		}
		if (directDoubleRetireActive() && fDirectRetiring != NULL && fBeamIntf != 0) {
			uint32_t retFrame = fDirectRetireFrame;
			IOLockUnlock(fLock);
			for (unsigned w = 0; w < 300 && !directFramePastLatch(retFrame); w++) {
				delay_for_interval(50, NSEC_PER_USEC);
			}
			IOLockLock(fLock);
			releaseDirectRetiringLocked(false);
			if (mach_absolute_time() >= deadline) {
				fStatDirectSyncTimeout++;
				break;
			}
			continue;
		}
		/* Swap is still in fSwap[] waiting for GPU completion of frame N; sleep until show() + VSYNC latch completes. */
		if (IOLockSleepDeadline(fLock, &fDirectInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			fStatDirectSyncTimeout++;
			break;
		}
	}
	if (waited) {
		fStatDirectSyncWaits++;
		fStatDirectSyncTime += mach_absolute_time() - waitStart;
	}
	IOLockUnlock(fLock);
}

void
IOMobileFramebuffer::waitDirectSwapLatched(uint32_t swapID)
{
	if (!gDirectReady || !gDirectVsync || !gDirectSwapWait || !fFlipEnabled || fLock == NULL || swapID == 0) {
		return;
	}
	AbsoluteTime deadline;
	clock_interval_to_deadline(20, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	while ((int32_t)(fDirectLatchedSwapID - swapID) < 0) {
		retireDirectPendingLocked(false);
		if ((int32_t)(fDirectLatchedSwapID - swapID) >= 0) {
			break;
		}
		if (fDirectPending != NULL && (int32_t)(fDirectPendingSwapID - swapID) >= 0) {
			uint32_t waitFrame = fDirectFlipFrame;
			IOLockUnlock(fLock);
			bool latched = waitDirectFlushUnlocked(waitFrame, 16000);
			IOLockLock(fLock);
			retireDirectPendingLocked(!latched);
			break;
		}
		if (IOLockSleepDeadline(fLock, &fDirectInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	IOLockUnlock(fLock);
}

bool
IOMobileFramebuffer::isDirectSurfaceQueued(uint32_t sid) const
{
	if (sid == 0) {
		return false;
	}
	if (__atomic_load_n(&fDirectPresentingSid, __ATOMIC_ACQUIRE) == sid) {
		return true;
	}
	for (unsigned i = 0; i < SWAP_QUEUE; i++) {
		if (__atomic_load_n(&fDirectQueuedSid[i], __ATOMIC_ACQUIRE) == sid) {
			return true;
		}
	}
	return false;
}

bool
IOMobileFramebuffer::isDirectKnownSid(uint32_t sid) const
{
	if (sid == 0) {
		return false;
	}
	for (unsigned i = 0; i < 32; i++) {
		if (__atomic_load_n(&fDirectKnownSids[i], __ATOMIC_ACQUIRE) == sid) {
			return true;
		}
	}
	return false;
}

void
IOMobileFramebuffer::noteDirectKnownSid(uint32_t sid)
{
	if (sid == 0 || isDirectKnownSid(sid)) {
		return;
	}
	for (unsigned i = 0; i < 32; i++) {
		uint32_t expected = 0;
		if (__atomic_compare_exchange_n(&fDirectKnownSids[i], &expected, sid, false,
		    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
			return;
		}
	}
	__atomic_store_n(&fDirectKnownSids[sid & 31u], sid, __ATOMIC_RELEASE);
}

bool
IOMobileFramebuffer::directDoubleRetireActive(void) const
{
	if (gDirectDoubleRetire >= 2) {
		return true;
	}
	if (gDirectDoubleRetire == 0) {
		return false;
	}
	return directSlotsAllocated() >= 3 &&
	    __atomic_load_n(&fDirectActiveDsids, __ATOMIC_ACQUIRE) >= 3;
}

void
IOMobileFramebuffer::waitDirectSurfaceReady(uint32_t sid)
{
	if (!gDirectReady || !gDirectVsync || !fFlipEnabled || fLock == NULL || sid == 0) {
		return;
	}
	if (!isDirectKnownSid(sid) &&
	    __atomic_load_n(&fDirectCurSid, __ATOMIC_ACQUIRE) != sid &&
	    __atomic_load_n(&fDirectPendingSid, __ATOMIC_ACQUIRE) != sid &&
	    __atomic_load_n(&fDirectRetiringSid, __ATOMIC_ACQUIRE) != sid &&
	    !isDirectSurfaceQueued(sid)) {
		/* Authoritative check against MiniIOSurface::scanoutPhys so newly allocated or >32nd scanout SIDs never bypass sync. */
		MiniIOSurface * probe = MiniIOSurfaceCopy(sid);
		bool isScanout = (probe != NULL && probe->scanoutPhys != 0);
		if (probe != NULL) {
			MiniIOSurfaceDrop(probe);
		}
		if (!isScanout) {
			return;
		}
		noteDirectKnownSid(sid);
		__atomic_add_fetch(&fStatDirectUnknownSid, 1, __ATOMIC_RELAXED);
	}
	/* Lockless fast path for a free 3rd scanout slot: record commit and return immediately. */
	if (__atomic_load_n(&fDirectCurSid, __ATOMIC_ACQUIRE) != sid &&
	    __atomic_load_n(&fDirectPendingSid, __ATOMIC_ACQUIRE) != sid &&
	    __atomic_load_n(&fDirectRetiringSid, __ATOMIC_ACQUIRE) != sid &&
	    !isDirectSurfaceQueued(sid)) {
		__atomic_store_n(&fDirectLastCommittedAt, mach_absolute_time(), __ATOMIC_RELEASE);
		__atomic_store_n(&fDirectLastCommittedSid, sid, __ATOMIC_RELEASE);
		return;
	}
	AbsoluteTime deadline;
	clock_interval_to_deadline(100, kMillisecondScale, &deadline);
	uint64_t waitStart = mach_absolute_time();
	bool waited = false;
	IOLockLock(fLock);
	for (;;) {
		retireDirectPendingLocked(false);
		bool isPending = (fDirectPending != NULL && fDirectPending->sid == sid);
		bool isRetiring = (fDirectRetiring != NULL && fDirectRetiring->sid == sid);
		bool isQueued = isDirectSurfaceQueued(sid);
		uint32_t lastCom = __atomic_load_n(&fDirectLastCommittedSid, __ATOMIC_ACQUIRE);
		uint64_t lastComAt = __atomic_load_n(&fDirectLastCommittedAt, __ATOMIC_ACQUIRE);
		uint64_t lastComLimit = 0;
		nanoseconds_to_absolutetime(20 * NSEC_PER_MSEC, &lastComLimit);
		bool lastComRecent = (lastCom != 0 && lastCom != sid && lastComAt != 0 &&
		    (mach_absolute_time() - lastComAt) < lastComLimit);
		bool isCurBusy = (fDirectCur != NULL && fDirectCur->sid == sid &&
		    (fDirectPending != NULL || __atomic_load_n(&fDirectInFlight, __ATOMIC_ACQUIRE) > 0 ||
		     lastComRecent));
		if (!isPending && !isRetiring && !isQueued && !isCurBusy) {
			if (fDirectCur != NULL && fDirectCur->sid == sid) {
				fStatDirectCurHit++;
			}
			break;
		}
		waited = true;
		if (fDirectPending != NULL) {
			uint32_t waitFrame = fDirectFlipFrame;
			IOLockUnlock(fLock);
			bool latched = waitDirectFlushUnlocked(waitFrame, 25000);
			IOLockLock(fLock);
			retireDirectPendingLocked(!latched);
			if (!latched) {
				fStatDirectSyncTimeout++;
				break;
			}
			continue;
		}
		if (directDoubleRetireActive() && fDirectRetiring != NULL && fBeamIntf != 0) {
			uint32_t retFrame = fDirectRetireFrame;
			IOLockUnlock(fLock);
			for (unsigned w = 0; w < 300 && !directFramePastLatch(retFrame); w++) {
				delay_for_interval(50, NSEC_PER_USEC);
			}
			IOLockLock(fLock);
			releaseDirectRetiringLocked(false);
			if (mach_absolute_time() >= deadline) {
				fStatDirectSyncTimeout++;
				break;
			}
			continue;
		}
		AbsoluteTime sleepUntil = deadline;
		if (fDirectPending == NULL && __atomic_load_n(&fDirectInFlight, __ATOMIC_ACQUIRE) == 0 && lastComRecent) {
			clock_interval_to_deadline(2, kMillisecondScale, &sleepUntil);
			if (sleepUntil > deadline) sleepUntil = deadline;
		}
		if (IOLockSleepDeadline(fLock, &fDirectInFlight, sleepUntil, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    mach_absolute_time() >= deadline) {
			fStatDirectSyncTimeout++;
			break;
		}
	}
	__atomic_store_n(&fDirectLastCommittedAt, mach_absolute_time(), __ATOMIC_RELEASE);
	__atomic_store_n(&fDirectLastCommittedSid, sid, __ATOMIC_RELEASE);
	if (waited) {
		fStatDirectSyncWaits++;
		fStatDirectSyncTime += mach_absolute_time() - waitStart;
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebuffer::swapWaitPoll(uint32_t swapID, uint32_t flags)
{
	if (!gSwapWaitPoll || !gDirectReady || !gDirectVsync || !fFlipEnabled || fLock == NULL || swapID == 0) {
		return kIOReturnSuccess;
	}
	if ((flags & 0x80000000u) == 0) {
		return kIOReturnSuccess;
	}
	retireDirectPending();
	IOLockLock(fLock);
	retireDirectPendingLocked(false);
	bool busy = false;
	if (fDirectCur != NULL && fDirectCurSwapID == swapID) {
		busy = true;
	} else if (fDirectPending != NULL && fDirectPendingSwapID == swapID) {
		busy = true;
	} else if (fDirectRetiring != NULL && fDirectRetiringSwapID == swapID) {
		busy = true;
	} else if (__atomic_load_n(&fDirectInFlight, __ATOMIC_ACQUIRE) > 0 &&
	    (int32_t)(swapID - fDirectLatchedSwapID) > 0) {
		busy = true;
	}
	IOLockUnlock(fLock);
	return busy ? kIOReturnBusy : kIOReturnSuccess;
}

void
MiniFBWaitDirectFlipDone(void)
{
	if (gDirectPerSurface != 0) {
		return;
	}
	IOMobileFramebuffer * fb = __atomic_load_n(&gDirectFB, __ATOMIC_ACQUIRE);
	if (fb != NULL && gDirectVsync && gDirectGpuSync) {
		fb->waitDirectFlipDone();
	}
}

void
MiniFBNoteDirectKnownSid(uint32_t sid)
{
	IOMobileFramebuffer * fb = __atomic_load_n(&gDirectFB, __ATOMIC_ACQUIRE);
	if (fb != NULL && sid != 0) {
		fb->noteDirectKnownSid(sid);
	}
}

/* When the next scan the frame can be whole for begins: the first share has to be written before that scan reaches it. */
uint64_t
IOMobileFramebuffer::beamNextScan(uint64_t now)
{
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint64_t scan = now - fBeamPeriod * (line < fBeamLines ? line : fBeamLines - 1) / fBeamLines + fBeamPeriod;
	/*
	 * The first share is written from its top down about as fast as the scan reads it, so it may begin just before the
	 * scan does: by what it takes longer than the scan takes over the same rows, and a little. (Its whole time as a
	 * margin lost a frame in eight: each too late for one scan waits for the next, and all behind it with it.)
	 */
	uint64_t over = fThreads != 0 ? fBeamPeriod / fThreads : 0;
	uint64_t margin = (fBeamShare > over ? fBeamShare - over : 0) + fBeamPeriod / 16;
	bool missed = false;

	if (now + margin > scan) {
		scan += fBeamPeriod;
		missed = true;
	}
	/* (one frame a scan: the last frame's scan has its own) */
	while (fBeamScan != 0 && scan < fBeamScan + fBeamPeriod / 2) {
		scan += fBeamPeriod;
	}
	fStatScans++;
	fStatScansMissed += missed;
	return scan;
}

/* fb_beam: a share of the rows [firstRow, lastRow) waits until it can write behind the previous scan without overtaking it. */
void
IOMobileFramebuffer::beamWait(const struct RowJob * job, int32_t firstRow, int32_t lastRow)
{
	if (job->scan != 0) {
		/*
		 * In low-latency mode (fb_beam=1, default), never stall presenter() for 5-7 ms waiting
		 * for the beam to reach lower bands when another frame is already queued or the beam
		 * has not entered this band yet: only pace a share if the previous scan is actively
		 * scanning inside [firstRow, lastRow). Use fb_beam=2 for strict full-scan chasing.
		 */
		if (gBeam == 1 && __atomic_load_n(&fSwapsWaiting, __ATOMIC_RELAXED) > 0) {
			return;
		}
		/* (the lines of the blanking are counted before the first row, as far as one can tell: taken as a margin either way) */
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t tFirst = job->scan - fBeamPeriod + fBeamPeriod * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t tLast = job->scan - fBeamPeriod + fBeamPeriod * ((uint64_t) lastRow + blank) / fBeamLines;
		uint64_t now = mach_absolute_time();

		if (gBeam == 1 && (now < tFirst || now >= tLast)) {
			return;
		}
		/* Lead by a full average share draw time so the band finishes right at tLast without overshooting vsync. */
		uint64_t lead = fBeamShare;
		uint64_t earliest = tFirst + (tLast - tFirst) / 4;
		uint64_t target = tLast > lead ? tLast - lead : earliest;
		if (target < earliest) {
			target = earliest;
		}

		if (now < target) {
			clock_delay_until(target);
		}
	}
}

/* fb_beam: what a share of the rows did against the scan it is for (a frame torn at the share's edge is seen here, not in a screenshot). */
void
IOMobileFramebuffer::beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began)
{
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&fStatShareTime[share], now - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatShares[share], 1, __ATOMIC_RELAXED);
	if (job->scan != 0) {
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t top = job->scan + fBeamPeriod * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t bottom = job->scan + fBeamPeriod * ((uint64_t) lastRow + blank) / fBeamLines;

		if (began > top || now > bottom) {
			__atomic_fetch_add(&fStatShareTorn[share], 1, __ATOMIC_RELAXED);
		} else if (now > top) {
			__atomic_fetch_add(&fStatShareClose[share], 1, __ATOMIC_RELAXED);
		}
	}
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter == 1 || (gFilter == 2 && (fSettling || fFilterFrame));
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return;
	}
	/*
	 * the rectangle on the panel, worked out in 64 bits: the request's numbers are the caller's, and a
	 * rectangle of billions of rows is not drawn (nor looked at row by row)
	 */
	uint32_t targetW = fHwScaleEnabled ? fWidth : fPanelWidth;
	uint32_t targetH = fHwScaleEnabled ? fHeight : fPanelHeight;
	int64_t qx0 = fHwScaleEnabled ? (int64_t) dx : (int64_t) dx * targetW / fWidth;
	int64_t qy0 = fHwScaleEnabled ? (int64_t) dy : (int64_t) dy * targetH / fHeight;
	int64_t qx1 = fHwScaleEnabled ? (int64_t) dx + dw : ((int64_t) dx + dw) * targetW / fWidth;
	int64_t qy1 = fHwScaleEnabled ? (int64_t) dy + dh : ((int64_t) dy + dh) * targetH / fHeight;

	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return;
	}
	px0 = (int32_t) qx0;
	py0 = (int32_t) qy0;
	px1 = (int32_t) qx1;
	py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* nothing of it on the panel: nothing to draw (and the columns below are only worked out for ones that are) */
	if (px1 <= 0 || px0 >= (int32_t) targetW || py1 <= 0 || py0 >= (int32_t) targetH) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		bool allocated = fBlendRow != NULL;

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			allocated = allocated && fHelperBlend[i] != NULL;
		}
		if (!allocated) {
			/* every array that did get made is given back at the size it was made with, so that no later growth frees one with the wrong size */
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: cached across frames with identical geometry */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > targetW ? (int32_t) targetW : px1;
	if (!fColValid || fColSx != sx || fColSw != sw || fColPx0 != px0 || fColPx1 != px1 ||
	    fColCx0 != cx0 || fColCx1 != cx1 || fColFilter != filter) {
		for (int32_t x = cx0; x < cx1; x++) {
			if (filter) {
				int64_t at = sample_at(x - px0, sw, px1 - px0);

				fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
				fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
			} else {
				fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
			}
		}
		fColSx = sx;
		fColSw = sw;
		fColPx0 = px0;
		fColPx1 = px1;
		fColCx0 = cx0;
		fColCx1 = cx1;
		fColFilter = filter;
		fColValid = true;
	}
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) targetH ? (int32_t) targetH : py1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= targetW;
	job.invalidate = (s->drawn != 0 && s->scanoutPhys == 0 && !fSettling);
	job.flipSlot = fFlipEnabled ? fFlipBack : 0;
	bool canDirty = (gDirtyRect != 0 && fFlipEnabled && fFlipCount <= 3 && job.flipSlot < 3 &&
	    !fDiff && !fSettling && job.unscaled && px0 == 0 && py0 == 0 &&
	    sw == (int32_t) targetW && sh == (int32_t) targetH &&
	    targetH <= FB_DIRTY_MAX_BANDS * FB_DIRTY_BAND_ROWS);
	bool useDirty = canDirty;
	if (canDirty && gDirtyBypass > 0) {
		/* Fast 3-row probe (<1 us): stay in pure fbCopyRowWC while fullscreen is moving. */
		int32_t py[3] = { (int32_t)(targetH / 4), (int32_t)(targetH / 2), (int32_t)(targetH * 3 / 4) };
		size_t rb = (size_t) sw * 4;
		unsigned changed = 0;
		for (unsigned k = 0; k < 3; k++) {
			if (job.invalidate) {
				fbInvalidateRange(job.pixels + (size_t)(sy + py[k]) * job.stride, job.stride);
			}
			uint64_t ph0, ph1;
			fbHashBand(job.pixels, job.stride, sy, sx, py[k], py[k] + 1, rb, &ph0, &ph1);
			if (!gProbeValid || gProbeHash[k][0] != ph0 || gProbeHash[k][1] != ph1) {
				changed++;
			}
			gProbeHash[k][0] = ph0;
			gProbeHash[k][1] = ph1;
		}
		gProbeValid = true;
		if (changed >= 2) {
			gDirtyBypass = 6;
			useDirty = false;
		} else {
			gDirtyBypass--;
			if (gDirtyBypass > 0) {
				useDirty = false;
			} else {
				gDirtyWarmup = fFlipCount;
				gDirtyLowStreak = 0;
			}
		}
	}
	job.dirtyBand = useDirty;
	if (useDirty) {
		gFrameDirtySkip = 0;
		gFrameDirtyTotal = 0;
	} else if (fFlipBack < 3) {
		bzero(gBandValid[fFlipBack], sizeof(gBandValid[0]));
	}
	job.scan = (fSettling || fFlipEnabled) ? 0 : fBeamScan;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, job.ry0, job.ry1, fBlendRow);
		if (useDirty && gFrameDirtyTotal > 0) {
			if (gDirtyWarmup > 0) {
				gDirtyWarmup--;
			} else if (gFrameDirtySkip * 100 < gFrameDirtyTotal * 15) {
				if (++gDirtyLowStreak >= 2) {
					gDirtyBypass = 6;
					gDirtyLowStreak = 0;
					gProbeValid = false;
				}
			} else {
				gDirtyLowStreak = 0;
			}
		}
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last;
		if (job.dirtyBand) {
			int32_t bands = (job.ry1 - job.ry0 + FB_DIRTY_BAND_ROWS - 1) / FB_DIRTY_BAND_ROWS;
			last = job.ry0 + (int32_t) ((int64_t) bands / fThreads) * FB_DIRTY_BAND_ROWS;
			if (last > job.ry1) last = job.ry1;
		} else {
			last = job.ry0 + (int32_t) ((int64_t) (job.ry1 - job.ry0) / fThreads);
		}
		uint64_t wrote;

		beamWait(&job, job.ry0, last);
		wrote = mach_absolute_time();
		drawRows(&job, job.ry0, last, fBlendRow);
		beamShareDone(&job, 0, job.ry0, last, wrote);
		wrote = mach_absolute_time() - wrote;
		/* (on the average, lately: one preempted now and then is no reason to give up a scan every time) */
		fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
	if (useDirty && gFrameDirtyTotal > 0) {
		if (gDirtyWarmup > 0) {
			gDirtyWarmup--;
		} else if (gFrameDirtySkip * 100 < gFrameDirtyTotal * 15) {
			if (++gDirtyLowStreak >= 2) {
				gDirtyBypass = 6;
				gDirtyLowStreak = 0;
				gProbeValid = false;
			}
		} else {
			gDirtyLowStreak = 0;
		}
	}
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	retireDirectPending();
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		MiniIOSurface * surf = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
		fSwapSurfaces[slot][layer] = surf;
		fSwapFences[slot][layer] = surf != NULL ? __atomic_load_n(&surf->drawn, __ATOMIC_ACQUIRE) : 0;
	}
	fSwapDirectPinned[slot] = false;
	__atomic_store_n(&fDirectQueuedSid[slot], 0u, __ATOMIC_RELEASE);
	if (gDirectReady && gDirectVsync && fSwapSurfaces[slot][0] != NULL &&
	    (fSwapSurfaces[slot][0]->scanoutPhys != 0 ||
	     (gDpuSmmu.ready && fSwapSurfaces[slot][0]->pixels() != NULL &&
	      fSwapSurfaces[slot][0]->info.bytesPerElement == 4 && fSwapSurfaces[slot][0]->info.planeCount == 0 &&
	      fSwapSurfaces[slot][0]->info.width == fWidth && fSwapSurfaces[slot][0]->info.height == fHeight))) {
		MiniIOSurfaceUseCount(fSwapSurfaces[slot][0], +1);
		fSwapDirectPinned[slot] = true;
		noteDirectKnownSid(fSwapSurfaces[slot][0]->sid);
		uint32_t psid = fSwapSurfaces[slot][0]->sid;
		__atomic_store_n(&fDirectQueuedSid[slot], psid, __ATOMIC_RELEASE);
		uint32_t expCom = psid;
		__atomic_compare_exchange_n(&fDirectLastCommittedSid, &expCom, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		__atomic_add_fetch(&fDirectInFlight, 1, __ATOMIC_RELEASE);
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
}

extern "C" {
extern unsigned int real_ncpus;
extern processor_t * processor_array;
extern processor_t thread_bind(processor_t processor);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	int32_t cpu = gPresenterCpu >= 0 ? gPresenterCpu : (real_ncpus >= 4 ? 1 : -1);
	if (cpu >= 0 && (unsigned) cpu < real_ncpus && processor_array != NULL && processor_array[cpu] != NULL) {
		thread_bind(processor_array[cpu]);
		IOLog("MiniIOMobileFramebuffer: presenter thread bound to CPU %d (pri %u)\n", cpu, gThreadPriority);
	}
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS] = { NULL };
	bool unsettled = false;                 /* the frame on the panel was drawn unfiltered, and its surfaces are held */
	uint64_t lastFrame = 0, settleTime;
	unsigned fastFrames = 0;
	uint32_t shownDrawn[SWAP_LAYERS] = { 0 };       /* what the GPU had last been asked to draw into the surfaces on the panel */

	nanoseconds_to_absolutetime(SETTLE_MS * NSEC_PER_MSEC, &settleTime);

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			uint64_t deadline;

			if (!unsettled) {
				IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
				continue;
			}
			clock_interval_to_deadline(SETTLE_MS, NSEC_PER_MSEC, &deadline);
			if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && fSwapsWaiting == 0) {
				IOLockUnlock(fSwapLock);
				/* the frame's surfaces again, by their IDs: they were let go of as soon as the frame was on the panel */
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

					surfaces[layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
				}
				/*
				 * Not from a surface the GPU has been asked to draw into since: CoreAnimation has it back, and the
				 * next frame in it half drawn, tile by tile, is what the panel would get (bands of the picture with
				 * pieces missing, at the start of a gesture; the next frame comes in a moment anyway).
				 */
				{
					bool reused = false;

					for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
						reused = reused || (surfaces[layer] != NULL && surfaces[layer]->drawn != shownDrawn[layer]);
					}
					if (reused) {
						fStatSettleReused++;
					} else {
						settle(swap, surfaces);
					}
				}
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] != NULL) {
						MiniIOSurfaceDrop(surfaces[layer]);
						surfaces[layer] = NULL;
					}
				}
				unsettled = false;
				IOLockLock(fSwapLock);
			}
		}
		IOLockUnlock(fSwapLock);
		/* the frame before is done with now, settled or not */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		uint32_t fences[SWAP_LAYERS] = { 0 };
		bool directPinned = false;
		IOLockLock(fSwapLock);
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		memcpy(fences, fSwapFences[fSwapFirst], sizeof(fences));
		directPinned = fSwapDirectPinned[fSwapFirst];
		fSwapDirectPinned[fSwapFirst] = false;
		uint32_t popSid = __atomic_load_n(&fDirectQueuedSid[fSwapFirst], __ATOMIC_ACQUIRE);
		__atomic_store_n(&fDirectPresentingSid, popSid, __ATOMIC_RELEASE);
		__atomic_store_n(&fDirectQueuedSid[fSwapFirst], 0u, __ATOMIC_RELEASE);
		IOLockUnlock(fSwapLock);
		{
			uint64_t now = mach_absolute_time();

			fastFrames = lastFrame != 0 && now - lastFrame <= settleTime ? fastFrames + 1 : 0;
			fFilterFrame = fastFrames < FAST_FRAMES;
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				shownDrawn[layer] = fences[layer] != 0 ? fences[layer] :
				    (surfaces[layer] != NULL ? __atomic_load_n(&surfaces[layer]->drawn, __ATOMIC_ACQUIRE) : 0);
			}
			show(swap, surfaces, fences, directPinned);
			lastFrame = mach_absolute_time();
		}
		unsettled = gFilter == 2 && !fFilterFrame && !fHwScaleEnabled;
		/*
		 * The surfaces are let go of as soon as their pixels are in the panel's memory, not when the next frame comes:
		 * held, they were in use to CoreAnimation, which had no surface to draw the next frame into while that one
		 * waited for its beat (up to a refresh) -- its swaps came 9.6 ms apart at the median, not 8.3 (3 November,
		 * touch_lat=1). The filtered frame once they stop (fb_filter=2) takes them again by their IDs.
		 */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		IOLockLock(fSwapLock);
		bool idle = (fSwapsWaiting == 0);
		IOLockUnlock(fSwapLock);
		if (idle) {
			MiniIOSurfaceClearKept();       /* only clear kept surfaces when no next frame is queued */
		}
	}
}

/*
 * The frame on the panel once more, filtered (fb_filter=2): the same layers from the same surfaces where show() put
 * them, nothing else (no turn to wait for, no swap to hand on, nothing counted). Its surfaces were held since.
 */
void
IOMobileFramebuffer::settle(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	int32_t src[4], dst[4];

	if (!fGraphics) {
		return;
	}
	IOLockLock(fLock);
	flipBegin();
	fSettling = true;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];

		if (s == NULL || s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		drawLayer(s, src, dst);
	}
	fSettling = false;
	flipCommit();
	fStatSettled++;
	IOLockUnlock(fLock);
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces, const uint32_t * fences, bool directPinned)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report;

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawnFence(surfaces[layer], fences[layer], SWAP_GPU_MS)) {
			IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
			    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	fBeamScan = (fBeamIntf != 0 && !fFlipEnabled) ? beamNextScan(began) : 0;
	if (fBeamIntf != 0) {
		/* (on the panel when that scan reads it: that is the beat now, kept by the panel) */
		fStatOnBeat++;
	} else if (gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* its turn has come: the swap after it may be handed over */
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
	IOLockLock(fLock);
	retireDirectPendingLocked(false);
	bool directFlip = false;
	MiniIOSurface * directSurf = NULL;
	uint32_t directAddr = 0;
	if (gDirectReady && fFlipEnabled && fHwScaleEnabled && fFlipSsppCount == 1) {
		uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
		if (sid0 != 0 && swapWord(swap, SWAP_SURFACE(1)) == 0 && swapWord(swap, SWAP_SURFACE(2)) == 0 &&
		    swapWord(swap, SWAP_SURFACE(3)) == 0 && surfaces[0] != NULL &&
		    (surfaces[0]->scanoutPhys != 0 || (gDpuSmmu.ready && surfaces[0]->pixels() != NULL)) &&
		    surfaces[0]->info.bytesPerElement == 4 && surfaces[0]->info.planeCount == 0 &&
		    surfaces[0]->info.width == fWidth && surfaces[0]->info.height == fHeight &&
		    (surfaces[0]->info.bytesPerRow & 63u) == 0 && (surfaces[0]->info.offset & 63u) == 0) {
			int32_t dsrc[4], ddst[4];
			memcpy(dsrc, swap + SWAP_SOURCE(0), sizeof(dsrc));
			memcpy(ddst, swap + SWAP_DEST(0), sizeof(ddst));
			if (dsrc[0] == 0 && dsrc[1] == 0 && dsrc[2] == (int32_t) fWidth && dsrc[3] == (int32_t) fHeight &&
			    ddst[0] == 0 && ddst[1] == 0 && ddst[2] == (int32_t) fWidth && ddst[3] == (int32_t) fHeight) {
				if (surfaces[0]->scanoutPhys != 0) {
					directAddr = surfaces[0]->scanoutPhys + surfaces[0]->info.offset;
				} else {
					const uint8_t * px = surfaces[0]->pixels() + surfaces[0]->info.offset;
					uint32_t bytes = (uint32_t)((uint64_t)(surfaces[0]->info.height - 1) * surfaces[0]->info.bytesPerRow +
					    (uint64_t)surfaces[0]->info.width * 4u);
					if (surfaces[0]->drawn == 0) {
						dpuSmmuClean(px, bytes);
					}
					uint64_t iova = dpuSmmuMap(px, bytes);
					if (iova != 0 && (iova >> 32) == 0) {
						directAddr = (uint32_t)iova;
					}
				}
				if (directAddr != 0) {
					directFlip = true;
					directSurf = surfaces[0];
				}
			}
		}
	}
	if (!directFlip) {
		__atomic_store_n(&fDirectPresentingSid, 0u, __ATOMIC_RELEASE);
		while (fDirectPending != NULL) {
			/* Ensure any pending direct flip latches at hardware VSYNC before switching to fallback buffer. */
			uint32_t waitFrame = fDirectFlipFrame;
			IOLockUnlock(fLock);
			uint64_t vwaitStart = mach_absolute_time();
			bool latched = waitDirectFlushUnlocked(waitFrame, 20000);
			uint64_t vwait = mach_absolute_time() - vwaitStart;
			IOLockLock(fLock);
			fStatBeatWait += vwait;
			began += vwait;
			retireDirectPendingLocked(!latched);
			if (!latched) {
				break;
			}
		}
		flipBegin();
	}
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	if (directFlip) {
		layers = 1;
		uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
		for (unsigned i = 0; sid0 != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid0) {
				fStatSurfaces[i] = sid0;
				if (i + 1 > __atomic_load_n(&fDirectActiveDsids, __ATOMIC_RELAXED)) {
					__atomic_store_n(&fDirectActiveDsids, i + 1, __ATOMIC_RELEASE);
				}
				break;
			}
		}
		if (!fGraphics) {
			fGraphics = true;
			PE_initialize_console(NULL, kPEGraphicsMode);
		}
		if (gDirectVsync) {
			/*
			 * Multi-buffered async VSYNC flip:
			 * - If an earlier flip is still waiting for VSYNC (GPU > 120 FPS), wait without holding fLock.
			 * - Guard against straddling VSYNC while programming SSPP + CTL_FLUSH and record postFrame after CTL_FLUSH.
			 * - Never force-release fDirectRetiring early if another thread promoted during the unlocked wait.
			 */
			while (fDirectPending != NULL) {
				uint32_t waitFrame = fDirectFlipFrame;
				IOLockUnlock(fLock);
				uint64_t vwaitStart = mach_absolute_time();
				bool latched = waitDirectFlushUnlocked(waitFrame, 20000);
				uint64_t vwait = mach_absolute_time() - vwaitStart;
				IOLockLock(fLock);
				fStatBeatWait += vwait;
				began += vwait;
				retireDirectPendingLocked(!latched);
				if (!latched) {
					break;
				}
			}
			if (fDirectCur == directSurf) {
				/* DPU is already scanning directSurf; do not re-arm a dangling CTL_FLUSH without fDirectPending. */
				fDirectCurSwapID = swapWord(swap, SWAP_ID);
				fDirectLatchedSwapID = fDirectCurSwapID;
				fStatDirectSameCur++;
				__atomic_store_n(&fDirectPresentingSid, 0u, __ATOMIC_RELEASE);
				if (directPinned) {
					MiniIOSurfaceUseCount(directSurf, -1);
					directPinned = false;
					if (fDirectInFlight > 0) {
						__atomic_sub_fetch(&fDirectInFlight, 1, __ATOMIC_RELEASE);
					}
					IOLockWakeup(fLock, &fDirectInFlight, false);
				}
			} else {
				/* Guard-band (~240 us before VSYNC): avoid splitting SSPP_SRC0_ADDR + CTL_FLUSH across VSYNC/VFP. */
				if (fBeamIntf != 0 && fBeamLines > 96) {
					uint32_t gLines = (gDirectGuardLines >= 16u && gDirectGuardLines <= 128u) ? gDirectGuardLines : 48u;
					uint32_t guardStart = fBeamLines - gLines;
					uint32_t curLine = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
					if (curLine >= guardStart) {
						uint32_t gFrame = *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT);
						for (unsigned gw = 0; gw < 40 &&
						    *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT) == gFrame; gw++) {
							IODelay(15);
						}
					}
				}
				__asm__ volatile ("dsb sy" ::: "memory");
				*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC_YSTRIDE0) = directSurf->info.bytesPerRow;
				*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC0_ADDR) = directAddr;
				__asm__ volatile ("dsb sy" ::: "memory");
				*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) = fFlipFlushBit;
				__asm__ volatile ("dsb sy" ::: "memory");
				fDirectFlipFrame = (fBeamIntf != 0) ? *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT) : 0;
				directSurf->retain();
				if (!directPinned) {
					MiniIOSurfaceUseCount(directSurf, +1);
					__atomic_add_fetch(&fDirectInFlight, 1, __ATOMIC_RELEASE);
				} else {
					directPinned = false;
				}
				fDirectPending = directSurf;
				__atomic_store_n(&fDirectPendingSid, directSurf->sid, __ATOMIC_RELEASE);
				__atomic_store_n(&fDirectPresentingSid, 0u, __ATOMIC_RELEASE);
				fDirectPendingSwapID = swapWord(swap, SWAP_ID);
				scheduleDirectRetireLocked();
			}
		} else {
			bool switching = (fDirectCur != directSurf);
			if (switching) {
				directSurf->retain();
			}
			__asm__ volatile ("dsb sy" ::: "memory");
			*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC_YSTRIDE0) = directSurf->info.bytesPerRow;
			*(volatile uint32_t *)(fFlipMdp + fFlipSsppOff[0] + SSPP_SRC0_ADDR) = directAddr;
			*(volatile uint32_t *)(fFlipMdp + fFlipCtlOff + CTL_FLUSH) = fFlipFlushBit;
			if (switching) {
				if (fDirectPrev != NULL) {
					fDirectPrev->release();
				}
				fDirectPrev = fDirectCur;
				fDirectCur = directSurf;
			}
			if (directPinned) {
				MiniIOSurfaceUseCount(directSurf, -1);
				directPinned = false;
			}
		}
		for (unsigned i = 0; sid0 != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid0) {
				fStatSurfaces[i] = sid0;
				break;
			}
		}
		recorded = directSurf;
		gShownSurface = sid0;
		fStatDirect++;
	} else for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				uint32_t clearH = fHwScaleEnabled ? fHeight : fPanelHeight;
				uint32_t clearW = fHwScaleEnabled ? fWidth : fPanelWidth;
				uint32_t clearStride = activeRowBytes();
				size_t clearWords = ((size_t) clearW * 4) / sizeof(uint64_t);
				size_t clearTail = ((size_t) clearW * 4) % sizeof(uint64_t);
				for (uint32_t y = 0; y < clearH; y++) {
					volatile uint64_t * zp = (volatile uint64_t *) (fBase + (size_t) y * clearStride);
					for (size_t wi = 0; wi < clearWords; wi++) {
						zp[wi] = 0;
					}
					if (clearTail != 0) {
						volatile uint8_t * tp = (volatile uint8_t *) (zp + clearWords);
						for (size_t ti = 0; ti < clearTail; ti++) {
							tp[ti] = 0;
						}
					}
				}
				if (fFlipBack < 3) {
					bzero(gBandValid[fFlipBack], sizeof(gBandValid[0]));
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			if (layer > 0 && fFlipBack < 3) {
				bzero(gBandValid[fFlipBack], sizeof(gBandValid[0]));
			}
			drawLayer(s, src, dst);
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
				gShownSurface = sid;
			}
		}
	}
	if (!directFlip) {
		flipCommit();
		if (gDirectVsync && fDirectCur != NULL) {
			uint32_t fbFrame = (fBeamIntf != 0) ? *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT) : 0;
			IOLockUnlock(fLock);
			bool latched = waitDirectFlushUnlocked(fbFrame, 20000);
			IOLockLock(fLock);
			releaseDirectRetiringLocked(!latched);
			if (fDirectCur != NULL) {
				if (latched && directDoubleRetireActive() && fBeamIntf != 0) {
					if (fDirectRetiring != NULL) {
						releaseDirectRetiringLocked(true);
					}
					fDirectRetiring = fDirectCur;
					__atomic_store_n(&fDirectRetiringSid, fDirectRetiring->sid, __ATOMIC_RELEASE);
					fDirectRetireFrame = *(volatile uint32_t *)(fBeamIntf + INTF_FRAME_COUNT);
					fDirectCur = NULL;
					__atomic_store_n(&fDirectCurSid, 0u, __ATOMIC_RELEASE);
					scheduleDirectRetireLocked();
				} else {
					MiniIOSurfaceUseCount(fDirectCur, -1);
					fDirectCur->release();
					fDirectCur = NULL;
					__atomic_store_n(&fDirectCurSid, 0u, __ATOMIC_RELEASE);
				}
			}
		}
		fDirectLatchedSwapID = swapWord(swap, SWAP_ID);
		if (directPinned && surfaces[0] != NULL) {
			MiniIOSurfaceUseCount(surfaces[0], -1);
			directPinned = false;
			if (fDirectInFlight > 0) {
				__atomic_sub_fetch(&fDirectInFlight, 1, __ATOMIC_RELEASE);
			}
			IOLockWakeup(fLock, &fDirectInFlight, false);
		}
	}
	drawn = mach_absolute_time();
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn));
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		uint64_t dskip = fStatDirtyTotal ? (fStatDirtySkip * 100 / fStatDirtyTotal) : 0;
		uint64_t gsyncNs = 0;
		absolutetime_to_nanoseconds(fStatDirectSyncTime, &gsyncNs);
		uint64_t gsyncAvg = fStatDirectSyncWaits ? (gsyncNs / fStatDirectSyncWaits / NSEC_PER_USEC) : 0;
		unsigned dsids = 0;
		for (; dsids < 8 && fStatSurfaces[dsids] != 0; dsids++) {}
		__atomic_store_n(&fDirectActiveDsids, dsids, __ATOMIC_RELEASE);
		uint32_t unkSids = __atomic_exchange_n(&fStatDirectUnknownSid, 0, __ATOMIC_RELAXED);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver (direct=%u, dsids=%u, dbl=%u, same=%u, gsync=%u/%lluus/to=%u, ch=%u/unk=%u/er=%u, smmu=%u/%u, dirty_skip=%llu%%), after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves; %u frames drawn again filtered; %u of %u too late for the next scan\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC, fStatDirect, dsids, directDoubleRetireActive() ? 1u : 0u, fStatDirectSameCur,
		    fStatDirectSyncWaits, gsyncAvg, fStatDirectSyncTimeout, fStatDirectCurHit, unkSids, fStatDirectRetireEarly, gDpuSmmu.ready ? 1u : 0u, gDpuSmmu.maps, dskip,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate, fStatSettled, fStatScansMissed, fStatScans);
		fStatDirect = 0;
		fStatDirectSameCur = 0;
		fStatDirectSyncWaits = 0;
		fStatDirectSyncTimeout = 0;
		fStatDirectCurHit = 0;
		fStatDirectRetireEarly = 0;
		fStatDirectSyncTime = 0;
		fStatDirtySkip = fStatDirtyTotal = 0;
		fStatScans = fStatScansMissed = 0;
		if (fBeamIntf != 0) {
			char shares[8 * 24] = "";
			size_t at = 0;

			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;

				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu/%u/%u", fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0,
				    fStatShareTorn[share], fStatShareClose[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = fStatShareTorn[share] = fStatShareClose[share] = 0;
			}
			IOLog("MiniIOMobileFramebuffer: shares of the rows, us each/torn/close:%s; %u not drawn again, their surface taken for the next frame\n", shares, fStatSettleReused);
			fStatSettleReused = 0;
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = fStatSettled = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();
	uint32_t hz = refreshHz();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / hz, &period);
	gVSyncPeriodUs = (uint32_t)(1000000u / (hz ? hz : 120u));
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	/*
	 * Phase-lock CADisplayLink VSYNC directly to hardware DPU INTF_LINE_COUNT (MDP_INTF_TE)
	 * so backboardd starts each frame right after TE and finishes inside the 8.33 ms window.
	 */
	if (gVSyncTE != 0 && fOwner != NULL && fOwner->fBeamIntf != 0 &&
	    fOwner->fBeamLines > 0 && fOwner->fBeamPeriod > 0) {
		uint32_t line = *(volatile uint32_t *)(fOwner->fBeamIntf + INTF_LINE_COUNT);
		uint64_t bp = fOwner->fBeamPeriod;
		uint64_t rem = (line < fOwner->fBeamLines) ?
		    (bp * (uint64_t)(fOwner->fBeamLines - line) / (uint64_t)fOwner->fBeamLines) : 0;
		uint64_t phaseTicks = 0;
		if (gVSyncPhaseUs > 0 && gVSyncPhaseUs < 8000) {
			nanoseconds_to_absolutetime((uint64_t)gVSyncPhaseUs * NSEC_PER_USEC, &phaseTicks);
		}
		rem += phaseTicks;
		if (rem >= bp + (bp >> 2)) {
			rem -= bp;
		}
		/* If TE+phase is imminent (< 25% of period), aim for the following TE so we never double-fire. */
		if (rem < (bp >> 2)) {
			rem += bp;
		}
		uint64_t hwNext = now + rem;
		/* Tight 75% PLL pull toward hwNext to lock phase within ~1-2 refreshes with minimal jitter. */
		if (hwNext > fVSyncTime) {
			uint64_t diff = hwNext - fVSyncTime;
			fVSyncTime += diff - (diff >> 2);
		} else {
			uint64_t diff = fVSyncTime - hwNext;
			fVSyncTime -= diff - (diff >> 2);
		}
		if (fVSyncTime <= now + (period >> 3)) {
			fVSyncTime = hwNext;
		}
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;

	if (fOwner != NULL) {
		fOwner->retireDirectPending();
	}
	IOLockLock(fLock);
	now = fVSyncTime;
	gVSyncLastUs = micros(now);
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
		 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
		 * (the send does not wait: a full queue drops the message)
		 */
		IOReturn sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
		if (gTouchLat) {
			/* "tl: y COUNT due US at US SENT": the refresh told to the window server, when it was due, when it went, and
			 * whether it went (0) or was dropped on a full queue -- for the window server's idle gaps (tools/frames.py) */
			hakios_tl("tl: y %llu due %llu at %llu %#x\n", fVSyncCount, micros(now), micros(mach_absolute_time()), sent);
		}
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* wait for in-flight direct-scanout flips to latch on DPU */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		if (fOwner != NULL && args->scalarInputCount >= 2 && (((uint32_t)in[1]) & 0x80000000u) != 0) {
			return fOwner->swapWaitPoll((uint32_t)in[0], (uint32_t)in[1]);
		}
		if (gDirectPerSurface == 0 && gDirectSwapWait && gDirectReady && gDirectVsync && fOwner != NULL) {
			fOwner->waitDirectFlipDone();
		}
		return kIOReturnSuccess;
	case kFBMethodWaitDirectSurface:                /* per-surface sync before GPU writes to a scanout IOSurface */
		if (args->scalarInputCount >= 1 && fOwner != NULL) {
			fOwner->waitDirectSurfaceReady((uint32_t) in[0]);
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;

		accelerator->setName("sgx");
		/*
		 * Boot-arg metal=1: say where Metal's device is (docs/metal-plan.md, step 1). Metal reads these two
		 * properties, opens /System/Library/Extensions/<name>.bundle and takes the class (userland/src/HakiosMetal.m).
		 * Never by default: with them a program that asks for Metal gets a device, and CoreAnimation would choose
		 * Metal for the screen; until that device can draw, a screen drawn without it is the working one.
		 */
		if (PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=1: the accelerator names HakiosMetal as its Metal plug-in\n");
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
