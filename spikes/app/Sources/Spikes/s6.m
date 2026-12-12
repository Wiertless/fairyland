// S6: Metal in an extension process, shown by the host. The extension makes an IOSurface, wraps it in an MTLTexture,
// sends the IOSurface to the host over the request's auxiliary XPC connection, then clears it to a new colour every
// frame (60 Hz). The host blits it into a CAMetalLayer on each display-link tick and counts how often pixel (0,0)
// changed, i.e. how many distinct extension frames it saw per second.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include "run.h"
#include "s5priv.h"
#include <mach/mach_time.h>

#define S6_W 512
#define S6_H 512
#define S6_SECONDS 10

static void note(NSString *s) { spike_note(s.UTF8String); }

static IOSurface *h_surf;
static id<MTLDevice> h_dev;
static id<MTLCommandQueue> h_queue;
static id<MTLTexture> h_tex;
static CAMetalLayer *h_layer;
static int h_ticks, h_changes, h_nodrawable;
static uint32_t h_last;
static CFTimeInterval h_t0;

@interface S6Ticker : NSObject
@end
@implementation S6Ticker
- (void)tick:(CADisplayLink *)link {
	h_ticks++;
	[h_surf lockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
	uint32_t px = *(const uint32_t *)h_surf.baseAddress;
	[h_surf unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
	if (px != h_last) { h_changes++; h_last = px; }
	id<CAMetalDrawable> d = [h_layer nextDrawable];
	if (d) {
		id<MTLCommandBuffer> cb = [h_queue commandBuffer];
		id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
		[b copyFromTexture:h_tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
		        sourceSize:MTLSizeMake(S6_W, S6_H, 1) toTexture:d.texture destinationSlice:0 destinationLevel:0
		 destinationOrigin:MTLOriginMake(0, 0, 0)];
		[b endEncoding];
		[cb presentDrawable:d];
		[cb commit];
	} else {
		h_nodrawable++;
	}
	CFTimeInterval dt = CACurrentMediaTime() - h_t0;
	if (dt >= S6_SECONDS) {
		[link invalidate];
		note([NSString stringWithFormat:@"S6 host: %.1f s, %d display ticks (%.1f Hz), %d distinct extension frames seen "
		                                @"(%.1f fps), %d ticks without drawable, last pixel 0x%08x",
		                                dt, h_ticks, h_ticks / dt, h_changes, h_changes / dt, h_nodrawable, h_last]);
		note(@"---- S6 done ----");
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			[h_layer removeFromSuperlayer];
		});
	}
}
@end

void s6_host_got_surface(IOSurface *surface) {
	dispatch_async(dispatch_get_main_queue(), ^{
		note([NSString stringWithFormat:@"S6 host: got IOSurface %dx%d id %u from the extension",
		                                (int)surface.width, (int)surface.height, IOSurfaceGetID((__bridge IOSurfaceRef)surface)]);
		h_surf = surface;
		h_dev = MTLCreateSystemDefaultDevice();
		h_queue = [h_dev newCommandQueue];
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		                                                                              width:S6_W height:S6_H mipmapped:NO];
		td.usage = MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		h_tex = [h_dev newTextureWithDescriptor:td iosurface:(__bridge IOSurfaceRef)surface plane:0];
		h_layer = [CAMetalLayer layer];
		h_layer.device = h_dev;
		h_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
		h_layer.framebufferOnly = NO;  // blit destination
		h_layer.drawableSize = CGSizeMake(S6_W, S6_H);
		h_layer.frame = CGRectMake(40, 160, 384, 384);
		UIWindow *win = nil;
		for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
			if ([sc isKindOfClass:UIWindowScene.class]) win = ((UIWindowScene *)sc).windows.firstObject;
		[win.layer addSublayer:h_layer];
		note([NSString stringWithFormat:@"S6 host: texture %@, layer in window %@", h_tex ? @"ok" : @"FAILED", win ? @"ok" : @"MISSING"]);
		h_t0 = CACurrentMediaTime();
		static S6Ticker *ticker;
		ticker = [S6Ticker new];
		CADisplayLink *link = [CADisplayLink displayLinkWithTarget:ticker selector:@selector(tick:)];
		link.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 60);
		[link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
	});
}

void spike_s6(const char *docs_dir) {
	note(@"S6: Metal in an extension -> IOSurface -> host CAMetalLayer");
	s6_mode = 1;
	s5_count = 1;
	spike_s5(docs_dir);
}

// Extension side.
void s6_ext_run(int idx, id<S5Host> host) {
	NSString *tag = [NSString stringWithFormat:@"[ext %d] S6", idx];
	IOSurface *s = [[IOSurface alloc] initWithProperties:@{
		IOSurfacePropertyKeyWidth: @S6_W, IOSurfacePropertyKeyHeight: @S6_H,
		IOSurfacePropertyKeyBytesPerElement: @4, IOSurfacePropertyKeyPixelFormat: @('BGRA')}];
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	note([NSString stringWithFormat:@"%@: IOSurface %@, MTLDevice %@", tag, s ? @"ok" : @"FAILED", dev.name ?: @"NONE"]);
	if (!s || !dev) return;
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                              width:S6_W height:S6_H mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:(__bridge IOSurfaceRef)s plane:0];
	id<MTLCommandQueue> q = [dev newCommandQueue];
	if (!tex || !q) { note([tag stringByAppendingString:@": texture/queue FAILED"]); return; }

	dispatch_semaphore_t acked = dispatch_semaphore_create(0);
	[host surface:s reply:^{ dispatch_semaphore_signal(acked); }];
	if (dispatch_semaphore_wait(acked, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
		note([tag stringByAppendingString:@": host did not ack the surface in 5 s"]); return;
	}
	note([tag stringByAppendingString:@": host acked the surface; rendering"]);

	mach_timebase_info_data_t tb; mach_timebase_info(&tb);
	uint64_t t0 = mach_absolute_time(), period = 16666667ull * tb.denom / tb.numer;
	int frames = 0, errors = 0;
	NSError *firstErr = nil;
	while (mach_absolute_time() - t0 < (uint64_t)(S6_SECONDS + 2) * 1000000000ull * tb.denom / tb.numer) {
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = tex;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake((frames & 0xff) / 255.0, ((frames >> 8) & 0xff) / 255.0, 0.6, 1);
		id<MTLCommandBuffer> cb = [q commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		if (cb.error) { errors++; if (!firstErr) firstErr = cb.error; }
		frames++;
		mach_wait_until(t0 + frames * period);
	}
	double secs = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e9;
	note([NSString stringWithFormat:@"%@: rendered %d frames in %.1f s (%.1f fps), %d GPU errors%@", tag, frames, secs,
	                                frames / secs, errors, firstErr ? [@", first: " stringByAppendingString:firstErr.description] : @""]);
}
