// lxk's host processes on iOS (lxk_config.start): each is an app-extension process, which only the app can start
// (NSExtension, as S5). It gets one socket, by asking the app for it over the request's auxiliary XPC connection, and
// runs lxk_host with it: which guest processes it runs, and everything else, comes through that socket.
// Linked into both the app and the extension.
#import <Foundation/Foundation.h>
#include <errno.h>
#include "lxk.h"
#include "run.h"
#include <fcntl.h>
#include <unistd.h>

#include "s5priv.h"

// ---- the app ----
static NSString *ext_id;  // our extension's bundle id
static NSData *lib_bookmark, *docs_bookmark;
static NSString *lib_path, *docs_path;

@interface LXHostService : NSObject <S5Host>
@end
static LXHostService *service;
static dispatch_queue_t launchq;
// Sockets of extensions on their way. The app's copy must go once the extension has it (lxGot:): the kernel server
// takes the end of the connection for the end of the process.
static NSMutableDictionary<NSNumber *, NSFileHandle *> *socks;
static void drop(int id) { @synchronized (socks) { [socks removeObjectForKey:@(id)]; } }

@implementation LXHostService
- (void)hello:(int)idx reply:(void (^)(NSFileHandle *))reply { reply(nil); }
- (void)surface:(IOSurface *)surface reply:(void (^)(void))reply { reply(); }
- (void)lxFetch:(int)id reply:(void (^)(NSFileHandle *))reply {
	NSFileHandle *h;
	@synchronized (socks) { h = socks[@(id)]; }
	reply(h);
}
- (void)lxGot:(int)id { drop(id); }
@end

// Starts one extension process, which will ask for socket `id`. -> its pid. Call on launchq.
static int start_ext(int id) {
	__block int pid = -38;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	dispatch_async(dispatch_get_main_queue(), ^{
		NSError *e = nil;
		NSExtension *ext = [NSClassFromString(@"NSExtension") extensionWithIdentifier:ext_id error:&e];
		if (!ext) { spike_note([NSString stringWithFormat:@"[lxproc] extension: %@", e].UTF8String); dispatch_semaphore_signal(done); return; }
		ext.preferredLanguages = @[];
		NSExtensionItem *item = [NSExtensionItem new];
		item.userInfo = @{@"lxhost": @(id), @"lib": lib_bookmark ?: NSData.data, @"libPath": lib_path,
		                  @"docs": docs_bookmark ?: NSData.data, @"docsPath": docs_path,
		                  @"appExecutable": NSBundle.mainBundle.executablePath};
		static NSMutableArray *keep;  // shortcut: NSExtension objects are kept forever (one per process started)
		if (!keep) keep = [NSMutableArray array];
		[keep addObject:ext];
		[ext beginExtensionRequestWithInputItems:@[item] completion:^(NSUUID *uuid) {
			if (uuid) {
				pid = [ext pidForRequestIdentifier:uuid];
				NSExtensionContext *hc = [ext _extensionContextForUUID:uuid];
				hc._auxiliaryConnection.exportedObject = service;
			}
			dispatch_semaphore_signal(done);
		}];
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) pid = -11;
	return pid;
}

int lxproc_start(const struct lxk_config *cfg, int sock) {
	(void)cfg;
	static int next;
	if (!ext_id) return -38;
	int d = fcntl(sock, F_DUPFD_CLOEXEC, 3), id;
	if (d < 0) return -24;
	@synchronized (socks) { socks[@(id = ++next)] = [[NSFileHandle alloc] initWithFileDescriptor:d closeOnDealloc:YES]; }
	dispatch_async(launchq, ^{  // one start at a time: concurrent starts shared one process (S5 run 6)
		int pid = start_ext(id);
		if (pid > 0) {  // one that never asks for its socket has failed too
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{ drop(id); });
			return;
		}
		spike_note([NSString stringWithFormat:@"[lxproc] host process %d: launch failed (%d)", id, pid].UTF8String);
		drop(id);
	});
	return 0;
}

void lxproc_host_init(const char *lib, const char *docs) {
	if (service) return;
	service = [LXHostService new];
	socks = [NSMutableDictionary dictionary];
	launchq = dispatch_queue_create("lxproc.launch", DISPATCH_QUEUE_SERIAL);
	lib_path = @(lib);
	docs_path = @(docs);
	NSError *e = nil;
	// 1 << 11: security-scoped bookmark, so extension processes can reach the rootfs and cache (as S5 Documents)
	// Library/fairyland, not Library: a bookmark of a standard container directory resolves to the extension's own
	lib_bookmark = [[NSURL fileURLWithPath:[lib_path stringByAppendingPathComponent:@"fairyland"]] bookmarkDataWithOptions:(1 << 11) includingResourceValuesForKeys:nil
	                                                         relativeToURL:nil error:&e];
	if (!lib_bookmark) spike_note([NSString stringWithFormat:@"[lxproc] Library bookmark: %@", e].UTF8String);
	docs_bookmark = [[NSURL fileURLWithPath:docs_path] bookmarkDataWithOptions:(1 << 11) includingResourceValuesForKeys:nil
	                                                           relativeToURL:nil error:nil];
	NSString *plugins = NSBundle.mainBundle.builtInPlugInsPath;
	for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:plugins error:nil])
		if ([name hasSuffix:@".appex"]) ext_id = [NSBundle bundleWithPath:[plugins stringByAppendingPathComponent:name]].bundleIdentifier;
}

// ---- the extension ----
// Its socket `id`. Retries: the app attaches its service to our auxiliary connection only once the request has started,
// and a message that arrives before that is never answered.
int lxproc_ext_sock(void *context, int id) {
	NSXPCConnection *aux = nil;
	for (int i = 0; i < 500 && !(aux = [(__bridge NSExtensionContext *)context _auxiliaryConnection]); i++)
		usleep(10000);  // [VERIFY] seen missing at first under quick successive starts (11th spawn of a burst)
	if (!aux) return -1;
	id<S5Host> app = [aux remoteObjectProxyWithErrorHandler:^(NSError *e) {
		spike_note([NSString stringWithFormat:@"[lxproc] aux XPC error: %@", e].UTF8String);
	}];
	for (int tries = 0; tries < 50; tries++) {
		__block int fd = -2;
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		[app lxFetch:id reply:^(NSFileHandle *h) {
			fd = h ? fcntl(h.fileDescriptor, F_DUPFD_CLOEXEC, 3) : -1;
			dispatch_semaphore_signal(done);
		}];
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC))) continue;
		if (fd >= 0) [app lxGot:id];
		return fd;
	}
	return -5;  // no reply at all
}
