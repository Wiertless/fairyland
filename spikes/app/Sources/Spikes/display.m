// Linux display: frames from lxk's DRM emulation (cfg->present, kernel server = this app) are the flipped dumb
// buffer's own pages as a Metal texture (lx_mtl_scanout_texture: no-copy MTLBuffer over the shared file, cached per
// buffer, so a flip is a texture swap), blitted by the GPU into a full-window CAMetalLayer on display-link ticks.
// Fallback when Metal cannot wrap the file: the frame is copied into an IOSurface (the old path). Hardware keyboard
// and pointer go back as evdev events (lxk_input_event: 0 keyboard, 1 absolute pointer: trackpad/mouse, 2 multitouch
// touchscreen: fingers and Pencil, protocol B, one slot per UITouch). The view appears with the
// first frame; its corner button switches between it and the rest of the app.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include "lxk.h"
#include "run.h"
#include <pthread.h>
#include <sys/mman.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static IOSurfaceRef surf;  // latest frame, copy fallback (guarded by lock)
static void *scan;         // latest frame, zero-copy: retained id<MTLTexture> over the buffer (wins over surf)
static int dirty;

static id<MTLDevice> gpu(void) {
	static id<MTLDevice> d;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ d = MTLCreateSystemDefaultDevice(); });
	return d;
}

// HID usage (page 7) -> Linux keycode.
static int linux_key(long hid) {
	static const unsigned char letters[26] = {30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
	                                          49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
	if (hid >= 0x04 && hid <= 0x1d) return letters[hid - 0x04];
	if (hid >= 0x1e && hid <= 0x27) return (int)(hid - 0x1e) + 2;  // 1..9, 0
	if (hid >= 0x3a && hid <= 0x43) return (int)(hid - 0x3a) + 59;  // F1..F10
	switch (hid) {
	case 0x28: return 28; case 0x29: return 1; case 0x2a: return 14; case 0x2b: return 15; case 0x2c: return 57;
	case 0x2d: return 12; case 0x2e: return 13; case 0x2f: return 26; case 0x30: return 27; case 0x31: return 43;
	case 0x33: return 39; case 0x34: return 40; case 0x35: return 41; case 0x36: return 51; case 0x37: return 52;
	case 0x38: return 53; case 0x39: return 58; case 0x44: return 87; case 0x45: return 88; case 0x64: return 86;
	case 0x49: return 110; case 0x4a: return 102; case 0x4b: return 104; case 0x4c: return 111; case 0x4d: return 107;
	case 0x4e: return 109; case 0x4f: return 106; case 0x50: return 105; case 0x51: return 108; case 0x52: return 103;
	case 0xe0: return 29; case 0xe1: return 42; case 0xe2: return 56; case 0xe3: return 125;
	case 0xe4: return 97; case 0xe5: return 54; case 0xe6: return 100; case 0xe7: return 126;
	}
	return 0;
}

@interface LXDisplayView : UIView
@property(nonatomic) CAMetalLayer *metal;
@property(nonatomic) id<MTLCommandQueue> queue;
@property(nonatomic) uint32_t buttons;
@property(nonatomic) CALayer *cover;
@end

@implementation LXDisplayView
+ (Class)layerClass { return CAMetalLayer.class; }
- (BOOL)canBecomeFirstResponder { return YES; }

- (void)tick:(CADisplayLink *)link {
	pthread_mutex_lock(&lock);
	id<MTLTexture> tex = nil;
	IOSurfaceRef s = NULL;
	if (dirty && scan) tex = (__bridge id<MTLTexture>)scan;
	else if (dirty && surf) s = (IOSurfaceRef)CFRetain(surf);
	dirty = 0;
	pthread_mutex_unlock(&lock);
	// shortcut: the GPU reads the scanout buffer after the flip returned (next display-link tick), not before the
	// guest's flip-complete event: a guest that flips again and reuses this buffer within that window shows a torn
	// frame (wlroots renders into the *other* buffers until the next flip completes, so only >1 flip per tick
	// races). Upgrade: hold FLIP_COMPLETE (drm.c ticker) until this command buffer has completed.
	if (s) {
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
		                                                                              width:IOSurfaceGetWidth(s)
		                                                                             height:IOSurfaceGetHeight(s)
		                                                                          mipmapped:NO];
		td.storageMode = MTLStorageModeShared;
		tex = [gpu() newTextureWithDescriptor:td iosurface:s plane:0];
		CFRelease(s);
	}
	if (!tex) return;
	size_t w = tex.width, h = tex.height;
	if (!CGSizeEqualToSize(self.metal.drawableSize, CGSizeMake(w, h))) self.metal.drawableSize = CGSizeMake(w, h);
	id<CAMetalDrawable> d = [self.metal nextDrawable];
	if (!d || !tex) return;
	id<MTLCommandBuffer> cb = [self.queue commandBuffer];
	id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
	[b copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
	         toTexture:d.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
	[b endEncoding];
	[cb presentDrawable:d];
	[cb commit];
}

// ---- input ----
- (void)key:(NSSet<UIPress *> *)presses down:(int)down {
	for (UIPress *p in presses) {
		int k = p.key ? linux_key(p.key.keyCode) : 0;
		if (!k) continue;
		lxk_input_event(0, 1, k, down);
		lxk_input_event(0, 0, 0, 0);
	}
}
- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self key:presses down:1]; }
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self key:presses down:0]; }
- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self key:presses down:0]; }

- (void)pointerAt:(CGPoint)p {
	CGSize s = self.bounds.size;
	if (s.width <= 0 || s.height <= 0) return;
	lxk_input_event(1, 3, 0, (int)(fmin(fmax(p.x / s.width, 0), 1) * 32767));
	lxk_input_event(1, 3, 1, (int)(fmin(fmax(p.y / s.height, 0), 1) * 32767));
}
- (void)buttonsTo:(uint32_t)now {
	static const int codes[3] = {0x110, 0x111, 0x112};  // BTN_LEFT, RIGHT, MIDDLE
	for (int i = 0; i < 3; i++)
		if ((now ^ self.buttons) >> i & 1) lxk_input_event(1, 1, codes[i], (int)(now >> i & 1));
	self.buttons = now;
}
static uint32_t mask_of(UIEvent *e) {
	UIEventButtonMask m = e.buttonMask;
	return (m & UIEventButtonMaskPrimary ? 1 : 0) | (m & UIEventButtonMaskSecondary ? 2 : 0) | (m & 4 ? 4 : 0);
}
static UITouch *pointer_of(NSSet<UITouch *> *touches) {  // the trackpad / mouse touch, if any
	for (UITouch *t in touches)
		if (t.type == UITouchTypeIndirectPointer) return t;
	return nil;
}
// Fingers: device 2, multitouch protocol B. Slots hold the UITouch (stable for its lifetime; compared, not retained).
#define NSLOT 10  // input.c: ABS_MT_SLOT 0..9
static void *slots[NSLOT];
static int next_tracking, touching;
- (void)fingers:(NSSet<UITouch *> *)touches phase:(int)ph {  // 0 began, 1 moved, 2 ended
	CGSize s = self.bounds.size;
	int sent = 0;
	for (UITouch *t in touches) {
		if (t.type == UITouchTypeIndirectPointer) continue;
		int i = 0;
		void *key = (__bridge void *)t;
		if (ph == 0) while (i < NSLOT && slots[i]) i++;
		else while (i < NSLOT && slots[i] != key) i++;
		if (i == NSLOT) continue;  // an 11th finger, or one that began before the view existed
		lxk_input_event(2, 3, 0x2f, i);  // ABS_MT_SLOT
		if (ph == 2) {
			lxk_input_event(2, 3, 0x39, -1);  // ABS_MT_TRACKING_ID: lifted
			slots[i] = NULL;
		} else {
			if (ph == 0) { slots[i] = key; lxk_input_event(2, 3, 0x39, next_tracking++ & 0xffff); }
			CGPoint p = [t locationInView:self];
			if (s.width > 0 && s.height > 0) {
				lxk_input_event(2, 3, 0x35, (int)(fmin(fmax(p.x / s.width, 0), 1) * 32767));   // ABS_MT_POSITION_X
				lxk_input_event(2, 3, 0x36, (int)(fmin(fmax(p.y / s.height, 0), 1) * 32767));  // ABS_MT_POSITION_Y
			}
		}
		sent = 1;
	}
	if (!sent) return;
	int any = 0;
	for (int i = 0; i < NSLOT; i++) any |= slots[i] != NULL;
	if (any != touching) lxk_input_event(2, 1, 0x14a, any);  // BTN_TOUCH
	touching = any;
	lxk_input_event(2, 0, 0, 0);
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self becomeFirstResponder];
	[self fingers:touches phase:0];
	UITouch *t = pointer_of(touches);
	if (!t) return;
	[self pointerAt:[t locationInView:self]];
	[self buttonsTo:mask_of(event) ?: 1];
	lxk_input_event(1, 0, 0, 0);
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self fingers:touches phase:1];
	UITouch *t = pointer_of(touches);
	if (!t) return;
	[self pointerAt:[t locationInView:self]];
	lxk_input_event(1, 0, 0, 0);
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self fingers:touches phase:2];
	UITouch *t = pointer_of(touches);
	if (!t) return;
	[self pointerAt:[t locationInView:self]];
	[self buttonsTo:0];
	lxk_input_event(1, 0, 0, 0);
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self touchesEnded:touches withEvent:event]; }
- (void)hover:(UIHoverGestureRecognizer *)g {
	[self pointerAt:[g locationInView:self]];
	lxk_input_event(1, 0, 0, 0);
}
- (void)scroll:(UIPanGestureRecognizer *)g {
	CGPoint d = [g translationInView:self];
	int dy = (int)(d.y / 20), dx = (int)(d.x / 20);  // shortcut: one wheel step per 20 points, no hi-res wheel
	if (!dy && !dx) return;
	if (dy) lxk_input_event(1, 2, 8, dy);   // REL_WHEEL: positive = up (natural scrolling: content follows)
	if (dx) lxk_input_event(1, 2, 6, -dx);  // REL_HWHEEL
	lxk_input_event(1, 0, 0, 0);
	[g setTranslation:CGPointMake(d.x - dx * 20, d.y - dy * 20) inView:self];
}
- (UIPointerStyle *)pointerInteraction:(UIPointerInteraction *)i styleForRegion:(UIPointerRegion *)r {
	return [UIPointerStyle hiddenPointerStyle];  // the guest draws its own cursor
}
@end

static LXDisplayView *view;
static UIButton *toggle;

static void show_view(void) {  // main thread
	if (view) return;
	UIWindow *win = nil;
	for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
		if ([sc isKindOfClass:UIWindowScene.class]) win = ((UIWindowScene *)sc).windows.firstObject;
	if (!win) return;
	view = [[LXDisplayView alloc] initWithFrame:win.bounds];
	view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	view.metal = (CAMetalLayer *)view.layer;
	view.metal.device = gpu();  // the scanout textures' device
	view.metal.pixelFormat = MTLPixelFormatBGRA8Unorm;
	view.metal.framebufferOnly = NO;
	view.metal.contentsGravity = kCAGravityResizeAspect;
	view.queue = [view.metal.device newCommandQueue];
	view.backgroundColor = UIColor.blackColor;
	view.cover = [CALayer layer];  // spike_display_present: shown while the guest's screen is off
	view.cover.backgroundColor = UIColor.blackColor.CGColor;
	view.cover.frame = CGRectMake(0, 0, 8192, 8192);
	view.cover.hidden = YES;
	[view.layer addSublayer:view.cover];
	view.multipleTouchEnabled = YES;  // fingers are touchscreen slots
	[view addGestureRecognizer:[[UIHoverGestureRecognizer alloc] initWithTarget:view action:@selector(hover:)]];
	UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:view action:@selector(scroll:)];
	pan.allowedScrollTypesMask = UIScrollTypeMaskAll;
	pan.allowedTouchTypes = @[];  // trackpad / mouse wheel scrolling only; fingers are touches (touches*)
	[view addGestureRecognizer:pan];
	[view addInteraction:[[UIPointerInteraction alloc] initWithDelegate:(id<UIPointerInteractionDelegate>)view]];
	[win addSubview:view];
	CADisplayLink *link = [CADisplayLink displayLinkWithTarget:view selector:@selector(tick:)];
	link.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 60);
	[link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
	[view becomeFirstResponder];
	toggle = [UIButton buttonWithType:UIButtonTypeSystem];
	[toggle setTitle:@"⇄" forState:UIControlStateNormal];
	toggle.titleLabel.font = [UIFont systemFontOfSize:22];
	toggle.backgroundColor = [UIColor colorWithWhite:0.2 alpha:0.6];
	toggle.layer.cornerRadius = 8;
	toggle.frame = CGRectMake(win.bounds.size.width - 52, win.safeAreaInsets.top + 4, 44, 36);
	toggle.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin;
	[toggle addAction:[UIAction actionWithHandler:^(UIAction *a) {
		view.hidden = !view.hidden;
		if (!view.hidden) [view becomeFirstResponder];
	}] forControlEvents:UIControlEventTouchUpInside];
	[win addSubview:toggle];
}

// cfg->present (kernel server: any thread). Zero-copy: the buffer's texture becomes the latest frame. Else copies
// the frame into an IOSurface of its size.
void spike_display_present(const struct lxk_config *cfg, int fd, uint32_t w, uint32_t h, uint32_t pitch,
                           uint32_t format, uint32_t offset) {
	(void)cfg;  // XR24/AR24: BGRA bytes, as the layer wants (alpha ignored: opaque layer)
	static _Atomic int off;  // the guest switched its screen off (idle): black, touches still reach it
	if (off != !w) {
		int o = off = !w;
		dispatch_async(dispatch_get_main_queue(), ^{ view.cover.hidden = !o; });
	}
	if (!w || !h || w > 16384 || h > 16384 || pitch < w * 4) return;
	// [VERIFY on iPad: no-copy MTLBuffer over a MAP_SHARED mapping of a file made by the extension process, in the
	// app process; NULL here = copy fallback, logged once]
	void *t = lx_mtl_scanout_texture((__bridge void *)gpu(), fd, w, h, pitch, format, offset);
	static int logged;
	if (!logged && (logged = 1)) LOG("[display] present %ux%u: %s", w, h, t ? "zero-copy texture" : "copy fallback (IOSurface)");
	pthread_mutex_lock(&lock);
	lx_mtl_release(scan);
	scan = t;
	dirty |= t != NULL;
	pthread_mutex_unlock(&lock);
	if (t) {
		if (!view) dispatch_async(dispatch_get_main_queue(), ^{ show_view(); });
		return;
	}
	size_t len = (size_t)offset + (size_t)pitch * h;
	void *m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) return;
	pthread_mutex_lock(&lock);
	if (!surf || IOSurfaceGetWidth(surf) != w || IOSurfaceGetHeight(surf) != h) {
		if (surf) CFRelease(surf);
		surf = (IOSurfaceRef)CFBridgingRetain([[IOSurface alloc] initWithProperties:@{
		    IOSurfacePropertyKeyWidth: @(w), IOSurfacePropertyKeyHeight: @(h),
		    IOSurfacePropertyKeyBytesPerElement: @4, IOSurfacePropertyKeyPixelFormat: @((int)'BGRA')}]);
	}
	if (surf) {
		IOSurfaceLock(surf, 0, NULL);
		uint8_t *dst = IOSurfaceGetBaseAddress(surf);
		size_t dp = IOSurfaceGetBytesPerRow(surf);
		const uint8_t *src = (const uint8_t *)m + offset;
		if (dp == pitch) memcpy(dst, src, pitch * h);
		else for (uint32_t y = 0; y < h; y++) memcpy(dst + dp * y, src + (size_t)pitch * y, (size_t)w * 4);
		IOSurfaceUnlock(surf, 0, NULL);
		dirty = 1;
	}
	pthread_mutex_unlock(&lock);
	munmap(m, len);
	if (!view) dispatch_async(dispatch_get_main_queue(), ^{ show_view(); });
}

// Updates /sys/class/power_supply/{BAT0,AC} from UIDevice battery state (for upower / Phosh battery icon).
static void battery_sync(void) {
	UIDevice *dev = UIDevice.currentDevice;
	float lvl = dev.batteryLevel;
	if (lvl < 0) return;
	int cap = (int)(lvl * 100.0f + 0.5f);
	UIDeviceBatteryState s = dev.batteryState;
	int st = s == UIDeviceBatteryStateCharging ? 1 : s == UIDeviceBatteryStateUnplugged ? 2 : s == UIDeviceBatteryStateFull ? 3 : 0;
	lxk_battery_update(cap, st);
}

// Screen brightness <-> /sys/class/backlight/apple-panel (0..255). [VERIFY on iPad]
static UIScreen *screen_(void) {
	for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
		if ([sc isKindOfClass:UIWindowScene.class]) return ((UIWindowScene *)sc).screen;
	return nil;
}
void lx_brightness_hook(int level) {
	dispatch_async(dispatch_get_main_queue(), ^{ screen_().brightness = level / 255.0; });
}
static void brightness_sync(void) {
	UIScreen *s = screen_();
	if (s) lxk_brightness_update((int)(s.brightness * 255.0 + 0.5));
}

// The display size the guest's DRM reports: the window in pixels (landscape or portrait as it is now).
void spike_display_init(void) {
	__block CGSize px = CGSizeZero;
	void (^get)(void) = ^{
		for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
			if ([sc isKindOfClass:UIWindowScene.class]) {
				UIWindow *w = ((UIWindowScene *)sc).windows.firstObject;
				CGFloat s = w.screen.scale;
				px = CGSizeMake(w.bounds.size.width * s, w.bounds.size.height * s);
			}
		static dispatch_once_t bat_once;
		dispatch_once(&bat_once, ^{
			UIDevice.currentDevice.batteryMonitoringEnabled = YES;
			NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
			[nc addObserverForName:UIDeviceBatteryLevelDidChangeNotification object:nil queue:nil usingBlock:^(NSNotification *n){ (void)n; battery_sync(); }];
			[nc addObserverForName:UIDeviceBatteryStateDidChangeNotification object:nil queue:nil usingBlock:^(NSNotification *n){ (void)n; battery_sync(); }];
			[nc addObserverForName:UIScreenBrightnessDidChangeNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n){ (void)n; brightness_sync(); }];
		});
		battery_sync();
		brightness_sync();
	};
	if (NSThread.isMainThread) get(); else dispatch_sync(dispatch_get_main_queue(), get);
	if (px.width > 0) lx_drm_set_size((uint32_t)px.width & ~7u, (uint32_t)px.height & ~1u);
}
