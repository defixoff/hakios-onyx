/*
 * Metal over Vulkan on the phone, the smallest whole round: UniXNU's AdrenoMetal frontend and its metal2vulkan runtime
 * (tools/mk-m2v.sh) over Turnip (tools/mk-turnip.sh), linked into this program and opened as the plug-in would open it
 * (native_bridge_metal_open), with no window server in between. A buffer filled by a blit, a texture cleared by a render
 * pass and read back, each checked; then the clear a hundred times, timed. RC_JOBS=rc.jobs.m2vtest runs it (an image
 * built with TURNIP=1 M2V=1).
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <string.h>

id native_bridge_metal_open(const char *loader, const char *cache, uint64_t registryID, void (*missing)(const char *, const char *));
size_t native_bridge_metal_status(char *out, size_t size);
uint64_t native_bridge_metal_first_problem(char *out, size_t size);

struct NmbSelftest {
	uint32_t stage;
	uint32_t compute_bad;
	uint32_t render_bad;
	uint32_t import_bad;
	uint32_t qc_functions;
	uint32_t qc_kernels_ok, qc_kernels_failed;
	uint32_t qc_pairs_ok, qc_pairs_failed;
	uint32_t reserved;
	char message[96];
};
uint32_t nmb_selftest(const char *loader, const char *cache_dir, const uint8_t *quartzcore, size_t quartzcore_bytes,
    void (*mark)(uint32_t), struct NmbSelftest *out);

static void
mark_step(uint32_t m)
{
	printf("m2v_test:   mark %#x\n", m);
}

static int
run_forked(const char *label, int (^body)(void))
{
	pid_t pid = fork();
	if (pid == 0) {
		int rc = body();
		fflush(stdout);
		_exit(rc);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	printf("m2v_test: [%s] exit=%d\n", label, rc);
	return rc;
}

static int
test_selftest_mode(const char *tag, const char *tu_debug)
{
	if (tu_debug != NULL)
		setenv("TU_DEBUG", tu_debug, 1);
	struct NmbSelftest st = {0};
	uint32_t rc = nmb_selftest("/redwood/lib/libvulkan_freedreno.dylib", "/private/var/tmp/m2v", NULL, 0, mark_step, &st);
	printf("m2v_test: selftest(%s): rc=%#x stage=%#x compute_bad=%u render_bad=%u import_bad=%u msg=\"%s\"\n",
	    tag, rc, st.stage, st.compute_bad, st.render_bad, st.import_bad, st.message);
	return (rc != 0 || st.compute_bad || st.render_bad || st.import_bad) ? 1 : 0;
}

struct QCVertex {
	float pos[4];
	float uv[2];
	float unusedColor[4];
};

static int
test_ca_surface_draw(const char *tag, const char *tu_debug)
{
	if (tu_debug != NULL)
		setenv("TU_DEBUG", tu_debug, 1);
	@autoreleasepool {
		id<MTLDevice> device = native_bridge_metal_open("/redwood/lib/libvulkan_freedreno.dylib", "/private/var/tmp/m2v", 0, NULL);
		if (!device) {
			printf("m2v_test: ca_draw(%s): no device\n", tag);
			return 1;
		}
		NSError *err = nil;
		NSURL *url = [NSURL fileURLWithPath:@"/redwood/share/ca-share/QuartzCore-default.metallib"];
		id<MTLLibrary> lib = [device newLibraryWithURL:url error:&err];
		if (!lib) {
			printf("m2v_test: ca_draw(%s): no metallib: %s\n", tag, err.localizedDescription.UTF8String);
			return 1;
		}
		id<MTLFunction> vf = [lib newFunctionWithName:@"downsample_blur_vert_lph"];
		id<MTLFunction> ff = [lib newFunctionWithName:@"inplace_copy_lph"];
		if (!vf || !ff) {
			printf("m2v_test: ca_draw(%s): missing functions vf=%p ff=%p\n", tag, vf, ff);
			return 1;
		}
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = vf;
		pd.fragmentFunction = ff;
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
		const unsigned idx[3] = {0, 1, 3}, off[3] = {0, 16, 24};
		const MTLVertexFormat fmts[3] = {MTLVertexFormatFloat4, MTLVertexFormatFloat2, MTLVertexFormatFloat4};
		for (int i = 0; i < 3; i++) {
			vd.attributes[idx[i]].format = fmts[i];
			vd.attributes[idx[i]].offset = off[i];
			vd.attributes[idx[i]].bufferIndex = 0;
		}
		vd.layouts[0].stride = sizeof(struct QCVertex);
		pd.vertexDescriptor = vd;
		id<MTLRenderPipelineState> rpState = [device newRenderPipelineStateWithDescriptor:pd error:&err];
		if (!rpState) {
			printf("m2v_test: ca_draw(%s): pipeline failed: %s\n", tag, err.localizedDescription.UTF8String);
			return 1;
		}

		/* 256x256 BGRA source IOSurface filled with 0xff118844 (A=0xff, R=0x11, G=0x88, B=0x44) */
		const NSUInteger sw = 256, sh = 256;
		IOSurfaceRef srcSurf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
			(id)kIOSurfaceWidth: @(sw), (id)kIOSurfaceHeight: @(sh),
			(id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
		});
		IOSurfaceLock(srcSurf, 0, NULL);
		size_t srow = IOSurfaceGetBytesPerRow(srcSurf);
		for (NSUInteger y = 0; y < sh; y++)
			for (NSUInteger x = 0; x < sw; x++)
				((uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(srcSurf) + y * srow))[x] = 0xff118844;
		IOSurfaceUnlock(srcSurf, 0, NULL);
		MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		    width:sw height:sh mipmapped:NO];
		sd.usage = MTLTextureUsageShaderRead;
		sd.storageMode = MTLStorageModeShared;
		id<MTLTexture> srcTex = [device newTextureWithDescriptor:sd iosurface:srcSurf plane:0];

		/* 1125x2436 BGRA target IOSurface (exact backboardd dimensions!) */
		const NSUInteger dw = 1125, dh = 2436;
		IOSurfaceRef dstSurf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
			(id)kIOSurfaceWidth: @(dw), (id)kIOSurfaceHeight: @(dh),
			(id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
		});
		size_t drow = IOSurfaceGetBytesPerRow(dstSurf);
		MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		    width:dw height:dh mipmapped:NO];
		dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		dd.storageMode = MTLStorageModeShared;
		id<MTLTexture> dstTex = [device newTextureWithDescriptor:dd iosurface:dstSurf plane:0];

		/* Draw top-left quarter [-1..0, 0..1] over a known blue clear (0xff0000cc) */
		static const struct QCVertex verts[6] = {
			{{-1, 1, 0, 1}, {0, 0}, {0}}, {{0, 1, 0, 1}, {1, 0}, {0}}, {{-1, 0, 0, 1}, {0, 1}, {0}},
			{{ 0, 1, 0, 1}, {1, 0}, {0}}, {{0, 0, 0, 1}, {1, 1}, {0}}, {{-1, 0, 0, 1}, {0, 1}, {0}},
		};
		static const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
		static const float texmat[4] = {1, 1, 0, 0};

		MTLSamplerDescriptor *smpd = [MTLSamplerDescriptor new];
		smpd.minFilter = MTLSamplerMinMagFilterNearest;
		smpd.magFilter = MTLSamplerMinMagFilterNearest;
		id<MTLSamplerState> smp = [device newSamplerStateWithDescriptor:smpd];

		id<MTLCommandQueue> q = [device newCommandQueue];
		id<MTLCommandBuffer> cb = [q commandBuffer];
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = dstTex;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.8, 1.0);
		id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
		[enc setRenderPipelineState:rpState];
		[enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
		[enc setVertexBytes:identity length:sizeof(identity) atIndex:2];
		[enc setVertexBytes:texmat length:sizeof(texmat) atIndex:3];
		[enc setFragmentTexture:srcTex atIndex:3];
		[enc setFragmentSamplerState:smp atIndex:0];
		[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];

		IOSurfaceLock(dstSurf, kIOSurfaceLockReadOnly, NULL);
		const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(dstSurf);
		uint32_t p_in1 = *(const uint32_t *)(base + 100 * drow + 100 * 4);
		uint32_t p_in2 = *(const uint32_t *)(base + 500 * drow + 200 * 4);
		uint32_t p_out1 = *(const uint32_t *)(base + 100 * drow + 900 * 4);
		uint32_t p_out2 = *(const uint32_t *)(base + 2000 * drow + 800 * 4);
		printf("m2v_test: ca_draw(%s): bpr=%zu st=%ld in(100,100)=%#x in(200,500)=%#x out(900,100)=%#x out(800,2000)=%#x\n",
		    tag, drow, (long)cb.status, p_in1, p_in2, p_out1, p_out2);
		IOSurfaceUnlock(dstSurf, kIOSurfaceLockReadOnly, NULL);
		bool ok = (p_in1 == 0xff118844 && p_in2 == 0xff118844 && (p_out1 & 0xffffff00) == 0xff000000);
		return ok ? 0 : 1;
	}
}

id native_bridge_metal_open(const char *loader, const char *cache, uint64_t registryID, void (*missing)(const char *, const char *));
size_t native_bridge_metal_status(char *out, size_t size);
uint64_t native_bridge_metal_first_problem(char *out, size_t size);

#define TURNIP "/redwood/lib/libvulkan_freedreno.dylib"
#define CACHE "/private/var/tmp/m2v"

static double
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void
missing(const char *class, const char *selector)
{
	printf("m2v_test: missing -[%s %s]\n", class, selector);
}

static void
where(const char *what, uintptr_t a)
{
	Dl_info info;

	if (dladdr((void *)a, &info) && info.dli_fname != NULL)
		printf("m2v_test:   %s %#lx = %s+%#lx (%s)\n", what, (unsigned long)a, info.dli_fname,
		    (unsigned long)(a - (uintptr_t)info.dli_fbase), info.dli_sname ? info.dli_sname : "?");
	else
		printf("m2v_test:   %s %#lx\n", what, (unsigned long)a);
}

static void
crashed(int sig, siginfo_t *si, void *context)
{
	ucontext_t *uc = context;

	printf("m2v_test: signal %d at address %p\n", sig, si->si_addr);
	where("pc", (uintptr_t)uc->uc_mcontext->__ss.__pc);
	where("lr", (uintptr_t)uc->uc_mcontext->__ss.__lr);
	uintptr_t fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
	for (int i = 0; i < 16 && fp != 0 && (fp & 7) == 0; i++) {
		where("frame", ((uintptr_t *)fp)[1]);
		fp = ((uintptr_t *)fp)[0];
	}
	_exit(128 + sig);
}

static int
status(int failed)
{
	char line[512] = "", problem[256] = "";

	native_bridge_metal_status(line, sizeof line);
	printf("m2v_test: status %s\n", line);
	if (native_bridge_metal_first_problem(problem, sizeof problem))
		printf("m2v_test: first problem: %s\n", problem);
	printf("m2v_test: %s\n", failed ? "FAIL" : "PASS");
	return failed;
}

int
main(void)
{
	struct sigaction sa = { .sa_sigaction = crashed, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	setvbuf(stdout, NULL, _IONBF, 0);
	dup2(1, 2);                     /* the runtime's and Turnip's messages (stderr) beside ours */
	setenv("TU_DEBUG", "startup", 0);
	mkdir("/private/var/tmp", 0777);
	mkdir(CACHE, 0700);

	int child_failed = 0;
	child_failed |= run_forked("selftest-default", ^{ return test_selftest_mode("default", NULL); });
	child_failed |= run_forked("selftest-sysmem-noubwc", ^{ return test_selftest_mode("sysmem+noubwc", "startup,sysmem,noubwc"); });
	child_failed |= run_forked("ca-draw-default", ^{ return test_ca_surface_draw("default", NULL); });
	child_failed |= run_forked("ca-draw-sysmem-noubwc", ^{ return test_ca_surface_draw("sysmem+noubwc", "startup,sysmem,noubwc"); });

	@autoreleasepool {
		double t0 = now_ms();
		id<MTLDevice> device = native_bridge_metal_open(TURNIP, CACHE, 0, missing);
		if (device == nil) {
			printf("m2v_test: no device\n");
			return status(1);
		}
		printf("m2v_test: device \"%s\" (class %s) in %.1f ms\n", device.name.UTF8String,
		    object_getClassName(device), now_ms() - t0);

		id<MTLCommandQueue> queue = [device newCommandQueue];
		const NSUInteger words = 1u << 20;
		id<MTLBuffer> buffer = [device newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];
		memset(buffer.contents, 0, words * 4);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
		[blit fillBuffer:buffer range:NSMakeRange(0, words * 4) value:0x5a];
		[blit endEncoding];
		t0 = now_ms();
		[cb commit];
		[cb waitUntilCompleted];
		const uint32_t *w = buffer.contents;
		NSUInteger right = 0;
		for (NSUInteger i = 0; i < words; i++)
			right += w[i] == 0x5a5a5a5a;
		printf("m2v_test: blit fill: %lu of %lu words right in %.2f ms (status %ld)%s\n", (unsigned long)right,
		    (unsigned long)words, now_ms() - t0, (long)cb.status, right == words ? "" : " -- WRONG");
		if (right != words)
			return status(1);

		const NSUInteger width = 1080, height = 2400;
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		    width:width height:height mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> texture = [device newTextureWithDescriptor:td];
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = texture;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.5, 0.0, 1.0);
		cb = [queue commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
		t0 = now_ms();
		[cb commit];
		[cb waitUntilCompleted];
		double first = now_ms() - t0;
		uint32_t *pixels = malloc(width * height * 4);
		[texture getBytes:pixels bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
		NSUInteger good = 0;
		for (NSUInteger i = 0; i < width * height; i++)
			good += (pixels[i] & 0xffffff) == 0xff8000 || (pixels[i] & 0xffffff) == 0xff7f00;
		printf("m2v_test: clear of %lux%lu: %lu of %lu pixels orange in %.2f ms (first pixel %#x)%s\n", (unsigned long)width,
		    (unsigned long)height, (unsigned long)good, (unsigned long)(width * height), first, pixels[0],
		    good == width * height ? "" : " -- WRONG");

		double best = 1e9, sum = 0;
		for (int i = 0; i < 100; i++) {
			cb = [queue commandBuffer];
			[[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
			double a = now_ms();
			[cb commit];
			[cb waitUntilCompleted];
			double d = now_ms() - a;
			sum += d;
			if (d < best)
				best = d;
		}
		printf("m2v_test: 100 full-screen clears, each committed and waited for: %.3f ms on average, %.3f at best\n",
		    sum / 100, best);
		int failed = good != width * height;

		/* what the window server reads: an IOSurface written by the CPU, and pages of a program's own (no-copy), as textures */
		const NSUInteger side = 256;
		MTLTextureDescriptor *small = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		    width:side height:side mipmapped:NO];
		small.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
		small.storageMode = MTLStorageModeShared;
		id<MTLTexture> into = [device newTextureWithDescriptor:small];
		uint32_t *back = malloc(side * side * 4);
		uint32_t (^copied)(id<MTLTexture>, uint32_t) = ^uint32_t(id<MTLTexture> from, uint32_t want) {
			memset(back, 0, side * side * 4);
			id<MTLCommandBuffer> c = [queue commandBuffer];
			id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
			[b copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
			    sourceSize:MTLSizeMake(side, side, 1) toTexture:into destinationSlice:0 destinationLevel:0
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
			[b endEncoding];
			[c commit];
			[c waitUntilCompleted];
			[into getBytes:back bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0];
			uint32_t right = 0;
			for (NSUInteger i = 0; i < side * side; i++)
				right += back[i] == want;
			printf("m2v_test:   status %ld, first pixel %#x, last %#x\n", (long)c.status, back[0], back[side * side - 1]);
			return right;
		};

		NSDictionary *props = @{ (id)kIOSurfaceWidth: @(side), (id)kIOSurfaceHeight: @(side), (id)kIOSurfaceBytesPerElement: @4,
		    (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
		IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
		IOSurfaceLock(surface, 0, NULL);
		size_t row = IOSurfaceGetBytesPerRow(surface);
		for (NSUInteger y = 0; y < side; y++)
			for (NSUInteger x = 0; x < side; x++)
				((uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(surface) + y * row))[x] = 0xff00ff00;
		IOSurfaceUnlock(surface, 0, NULL);
		id<MTLTexture> onSurface = [device newTextureWithDescriptor:small iosurface:surface plane:0];
		right = onSurface ? copied(onSurface, 0xff00ff00) : 0;
		printf("m2v_test: IOSurface written by the CPU, copied by the GPU: %lu of %lu pixels green%s\n", (unsigned long)right,
		    (unsigned long)(side * side), right == side * side ? "" : " -- WRONG");
		failed |= right != side * side;

		vm_address_t pages = 0;
		vm_allocate(mach_task_self(), &pages, side * side * 4, VM_FLAGS_ANYWHERE);
		for (NSUInteger i = 0; i < side * side; i++)
			((uint32_t *)pages)[i] = 0xffff0000;
		id<MTLBuffer> noCopy = [device newBufferWithBytesNoCopy:(void *)pages length:side * side * 4
		    options:MTLResourceStorageModeShared deallocator:nil];
		id<MTLTexture> onPages = [noCopy newTextureWithDescriptor:small offset:0 bytesPerRow:side * 4];
		right = onPages ? copied(onPages, 0xffff0000) : 0;
		printf("m2v_test: own pages (no-copy buffer %s, texture %s) copied by the GPU: %lu of %lu pixels red%s\n",
		    noCopy ? "made" : "REFUSED", onPages ? "made" : "REFUSED", right, (unsigned long)(side * side),
		    right == side * side ? "" : " -- WRONG");
		failed |= right != side * side;

		/* and the other way: the GPU clears the IOSurface, the CPU reads it */
		MTLRenderPassDescriptor *toSurface = [MTLRenderPassDescriptor renderPassDescriptor];
		toSurface.colorAttachments[0].texture = onSurface;
		toSurface.colorAttachments[0].loadAction = MTLLoadActionClear;
		toSurface.colorAttachments[0].storeAction = MTLStoreActionStore;
		toSurface.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
		cb = [queue commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:toSurface] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
		right = 0;
		for (NSUInteger y = 0; y < side; y++)
			for (NSUInteger x = 0; x < side; x++)
				right += ((uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(surface) + y * row))[x] == 0xff0000ff;
		printf("m2v_test: IOSurface cleared by the GPU, read by the CPU: %lu of %lu pixels blue (first %#x)%s\n", right,
		    (unsigned long)(side * side), *(uint32_t *)IOSurfaceGetBaseAddress(surface), right == side * side ? "" : " -- WRONG");
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		failed |= right != side * side;
		return status(failed | child_failed);
	}
}
