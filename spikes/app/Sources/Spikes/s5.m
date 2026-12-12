// S5 host side: start app-extension processes through the private NSExtension API (the mechanism LiveContainer's
// LiveProcess uses; reimplemented here, no code copied: LiveContainer is AGPL-3.0) and give them shared memory and
// an AF_UNIX socket that passes a file descriptor. The extension side is Sources/FairySpikesS5.
#import <Foundation/Foundation.h>
#include "run.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

@interface NSExtension : NSObject
@property (nonatomic, strong) NSArray *preferredLanguages;
+ (instancetype)extensionWithIdentifier:(NSString *)identifier error:(NSError **)error;
- (void)beginExtensionRequestWithInputItems:(NSArray *)items completion:(void (^)(NSUUID *))callback;
- (int)pidForRequestIdentifier:(NSUUID *)identifier;
- (void)_kill:(int)sig;
- (id)_extensionContextForUUID:(NSUUID *)uuid;
@end

// FD passing over XPC (LiveContainer passes an NSXPCListenerEndpoint in userInfo the same way).
@protocol S5Host
- (void)hello:(int)idx reply:(void (^)(NSFileHandle *pipeWriteEnd))reply;
@end

@interface S5HostService : NSObject <S5Host, NSXPCListenerDelegate>
@end

// Auxiliary XPC connection that ExtensionFoundation sets up next to each request. Named as NSExtensionContextClass
// and NSExtensionContextHostClass in S5-Info.plist; this file is linked into both the app and the extension.
@interface NSExtensionContext (S5Private)
- (NSXPCConnection *)_auxiliaryConnection;
@end
@protocol S5Vendor
- (void)ping:(void (^)(void))reply;
@end
@interface S5Context : NSExtensionContext <S5Host, S5Vendor>
@end

#define S5_N 16
#define SHM_SIZE 0x4000
static uint32_t *shm;           // shm[0] = magic from host, shm[1 + i] = reply from extension i
static int pipe_fds[2] = {-1, -1};
static int listen_fd = -1;
static volatile int fds_sent;

static void *serve_fds(void *arg) {
	(void)arg;
	for (;;) {
		int c = accept(listen_fd, NULL, NULL);
		if (c < 0) return NULL;
		char dummy = 'F';
		struct iovec iov = {&dummy, 1};
		union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
		struct msghdr m = {0};
		m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = u.buf; m.msg_controllen = sizeof u.buf;
		struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
		cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &pipe_fds[1], sizeof(int));  // the write end of our pipe
		if (sendmsg(c, &m, 0) == 1) fds_sent++;
		close(c);
	}
}

static void note(NSString *s) { spike_note(s.UTF8String); }
static volatile int xpc_hellos;

@implementation S5HostService
- (BOOL)listener:(NSXPCListener *)l shouldAcceptNewConnection:(NSXPCConnection *)c {
	c.exportedInterface = [NSXPCInterface interfaceWithProtocol:@protocol(S5Host)];
	c.exportedObject = self;
	[c resume];
	return YES;
}
- (void)hello:(int)idx reply:(void (^)(NSFileHandle *))reply {
	xpc_hellos++;
	reply([[NSFileHandle alloc] initWithFileDescriptor:pipe_fds[1] closeOnDealloc:NO]);
}
@end

@implementation S5Context
+ (NSXPCInterface *)_extensionAuxiliaryHostProtocol { return [NSXPCInterface interfaceWithProtocol:@protocol(S5Host)]; }
// Run 12: with only a host protocol the framework made no aux listener (endpoint null). Try declaring a vendor side too.
+ (NSXPCInterface *)_extensionAuxiliaryVendorProtocol { return [NSXPCInterface interfaceWithProtocol:@protocol(S5Vendor)]; }
- (void)ping:(void (^)(void))reply { reply(); }
- (void)hello:(int)idx reply:(void (^)(NSFileHandle *))reply {  // runs in the host
	xpc_hellos++;
	reply([[NSFileHandle alloc] initWithFileDescriptor:pipe_fds[1] closeOnDealloc:NO]);
}
@end

static void s5_ext_aux(int idx, NSExtensionContext *ctx) {
	NSString *tag = [NSString stringWithFormat:@"[ext %d] aux XPC (context class %@)", idx, NSStringFromClass(ctx.class)];
	if (![ctx respondsToSelector:@selector(_auxiliaryConnection)] || !ctx._auxiliaryConnection) {
		note([tag stringByAppendingString:@": no _auxiliaryConnection"]); return;
	}
	usleep(1000 * 1000);  // let the host swap in its exported object first
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	id<S5Host> host = [ctx._auxiliaryConnection remoteObjectProxyWithErrorHandler:^(NSError *e) {
		note([NSString stringWithFormat:@"%@: error %@", tag, e]);
		dispatch_semaphore_signal(done);
	}];
	[host hello:idx reply:^(NSFileHandle *fh) {
		char msg[64]; int n = snprintf(msg, sizeof msg, "hello from ext %d\n", idx);
		ssize_t w = write(fh.fileDescriptor, msg, n);
		note([NSString stringWithFormat:@"%@: got fd %d from host as NSFileHandle, wrote %zd bytes", tag, fh.fileDescriptor, w]);
		dispatch_semaphore_signal(done);
	}];
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) note([tag stringByAppendingString:@": no reply in 5 s"]);
}

void spike_s5_ext_aux(int idx, void *context) { s5_ext_aux(idx, (__bridge NSExtensionContext *)context); }

void spike_s5_ext_xpc(int idx, void *endpointPtr) {
	NSXPCListenerEndpoint *ep = (__bridge NSXPCListenerEndpoint *)endpointPtr;
	if (!ep) { note([NSString stringWithFormat:@"[ext %d] XPC: no endpoint in userInfo", idx]); return; }
	NSXPCConnection *c = [[NSXPCConnection alloc] initWithListenerEndpoint:ep];
	c.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(S5Host)];
	[c resume];
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	id<S5Host> host = [c remoteObjectProxyWithErrorHandler:^(NSError *e) {
		note([NSString stringWithFormat:@"[ext %d] XPC error: %@", idx, e]);
		dispatch_semaphore_signal(done);
	}];
	[host hello:idx reply:^(NSFileHandle *fh) {
		char msg[64]; int n = snprintf(msg, sizeof msg, "hello from ext %d\n", idx);
		ssize_t w = write(fh.fileDescriptor, msg, n);
		note([NSString stringWithFormat:@"[ext %d] XPC: got fd %d from host as NSFileHandle, wrote %zd bytes", idx,
		                                fh.fileDescriptor, w]);
		dispatch_semaphore_signal(done);
	}];
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)))
		note([NSString stringWithFormat:@"[ext %d] XPC: no reply in 5 s", idx]);
	[c invalidate];
}

void spike_s5(const char *docs_dir) {
	note(@"S5: app-extension processes (start 16, shared memory, fd passing, memory, signed code)");
	NSString *docs = @(docs_dir);

	// Shared memory: a MAP_SHARED file in our Documents; extensions open it through the bookmark.
	NSString *shmPath = [docs stringByAppendingPathComponent:@"s5.shm"];
	int fd = open(shmPath.fileSystemRepresentation, O_RDWR | O_CREAT | O_TRUNC, 0644);
	ftruncate(fd, SHM_SIZE);
	shm = mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (shm == MAP_FAILED) { note([NSString stringWithFormat:@"  host mmap shm failed: %s", strerror(errno)]); return; }
	memset(shm, 0, SHM_SIZE);
	shm[0] = 0x5a5a0005;

	// FD passing: AF_UNIX listener in Documents; each extension connects and receives our pipe's write end.
	pipe(pipe_fds);
	fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK);
	NSString *sockPath = [docs stringByAppendingPathComponent:@"s5.sock"];
	unlink(sockPath.fileSystemRepresentation);
	struct sockaddr_un sa = {.sun_family = AF_UNIX};
	if (strlen(sockPath.fileSystemRepresentation) >= sizeof sa.sun_path) {
		note([NSString stringWithFormat:@"  socket path too long (%zu bytes)", strlen(sockPath.fileSystemRepresentation)]);
	} else {
		strcpy(sa.sun_path, sockPath.fileSystemRepresentation);
		listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
		int r = bind(listen_fd, (struct sockaddr *)&sa, sizeof sa);
		if (r == 0) r = listen(listen_fd, S5_N);
		note([NSString stringWithFormat:@"  host AF_UNIX listen at Documents/s5.sock -> %d %s", r, r ? strerror(errno) : "ok"]);
		pthread_t t; pthread_create(&t, NULL, serve_fds, NULL); pthread_detach(t);
	}

	// Find our extension bundle (xtool rewrites bundle IDs, so read it at runtime).
	NSString *plugins = NSBundle.mainBundle.builtInPlugInsPath;
	NSString *extID = nil;
	for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:plugins error:nil])
		if ([name hasSuffix:@".appex"]) extID = [NSBundle bundleWithPath:[plugins stringByAppendingPathComponent:name]].bundleIdentifier;
	note([NSString stringWithFormat:@"  extension bundle id: %@", extID]);
	if (!extID) return;

	NSError *err = nil;
	// 1 << 11: security-scoped bookmark, so the extension process can reach our Documents.
	NSData *bm = [[NSURL fileURLWithPath:docs] bookmarkDataWithOptions:(1 << 11) includingResourceValuesForKeys:nil
	                                                    relativeToURL:nil error:&err];
	if (!bm) note([NSString stringWithFormat:@"  bookmark failed: %@", err]);

	static S5HostService *service;
	static NSXPCListener *listener;
	service = [S5HostService new];
	listener = [NSXPCListener anonymousListener];
	listener.delegate = service;
	[listener resume];

	// One NSExtension object per process: one object reuses a single process for all its requests (run 6).
	static NSMutableArray *requests, *exts;
	requests = [NSMutableArray array];
	exts = [NSMutableArray array];
	// Sequential: start request i+1 only after request i has a pid. Concurrent starts all shared one process (run 6).
	// No NSXPCListenerEndpoint in userInfo: the extension's decoder drops the whole request (runs 7, 8).
	static void (^launch)(int);
	launch = ^(int i) {
		if (i == S5_N) return;
		NSError *e = nil;
		NSExtension *ext = [NSClassFromString(@"NSExtension") extensionWithIdentifier:extID error:&e];
		if (!ext) { note([NSString stringWithFormat:@"  FAIL extensionWithIdentifier: %@", e]); return; }
		ext.preferredLanguages = @[];  // as LiveContainer does
		[exts addObject:ext];
		NSExtensionItem *item = [NSExtensionItem new];
		NSMutableDictionary *ui = [@{@"idx": @(i), @"docs": bm ?: NSData.data, @"docsPath": docs,
		                             @"appExecutable": NSBundle.mainBundle.executablePath} mutableCopy];
		// No NSXPCListenerEndpoint here: the extension's decoder drops any request carrying one (runs 7, 8, 11).
		(void)listener;
		item.userInfo = ui;
		[ext beginExtensionRequestWithInputItems:@[item] completion:^(NSUUID *uuid) {
			int pid = uuid ? [ext pidForRequestIdentifier:uuid] : -1;
			note([NSString stringWithFormat:@"  request %d -> %@ pid %d", i, uuid ? @"started" : @"FAILED", pid]);
			if (uuid) @synchronized (requests) { [requests addObject:@[ext, uuid]]; }
			if (uuid) {
				NSExtensionContext *hc = [ext _extensionContextForUUID:uuid];
				NSXPCConnection *aux = [hc respondsToSelector:@selector(_auxiliaryConnection)] ? hc._auxiliaryConnection : nil;
				// Run 14: the framework exports its EXExtensionContextImplementation, which does not forward to us.
				aux.exportedObject = service;
				if (i < 2) note([NSString stringWithFormat:@"  host context %@, aux %@, exported %@ / %@", NSStringFromClass([hc class]),
				                                aux, aux.exportedInterface.protocol ? NSStringFromProtocol(aux.exportedInterface.protocol) : @"-",
				                                aux.exportedObject]);
			}
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ launch(i + 1); });
		}];
	};
	launch(0);

	// Summarize while the extensions are still alive (they stay ~20 s). Needs the app in the foreground.
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		NSMutableSet *pids = [NSMutableSet set];
		@synchronized (requests) { for (NSArray *r in requests) [pids addObject:@([r[0] pidForRequestIdentifier:r[1]])]; }
		int replies = 0;
		for (int i = 0; i < S5_N; i++) replies += shm[1 + i] == 0x5e000000u + (uint32_t)i;
		char buf[1024] = ""; ssize_t n = read(pipe_fds[0], buf, sizeof buf - 1);
		int msgs = 0;
		for (ssize_t k = 0; k < n; k++) msgs += buf[k] == '\n';
		note([NSString stringWithFormat:@"S5 summary: %lu requests started, %lu distinct pids %@, shm replies %d/%d, "
		                                @"unix fds sent %d, XPC hellos %d, pipe messages %d",
		                                (unsigned long)requests.count, (unsigned long)pids.count,
		                                [pids.allObjects componentsJoinedByString:@","], replies, S5_N, fds_sent,
		                                xpc_hellos, msgs]);
		@synchronized (requests) {
			for (NSArray *r in requests) { int p = [r[0] pidForRequestIdentifier:r[1]]; if (p > 0) kill(p, SIGKILL); }
		}
		note(@"---- S5 done ----");
	});
}
