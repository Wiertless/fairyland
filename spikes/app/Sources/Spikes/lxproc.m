// lxk process backend on iOS (cfg->spawn): every guest process after the first is an app-extension process.
// Only the app starts extensions (NSExtension, as S5). A spawn from the app is direct; a spawn from inside an
// extension goes to the app over the request's auxiliary XPC connection. The new extension then fetches its job
// from the app over its own auxiliary connection and runs lxk_fork_child. A job = one AF_UNIX socket handed over
// XPC; the image fd, status pipe and guest fds come through it with SCM_RIGHTS.
// Linked into both the app and the extension.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <signal.h>
#include "lxk.h"
#include "run.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "s5priv.h"

static int is_ext;                 // this process is an extension (guest child)
static NSString *ext_id;           // app side: our extension's bundle id
static NSData *lib_bookmark, *docs_bookmark;
static NSString *lib_path, *docs_path;
static id<S5Host> app_proxy;       // extension side: the app's service on our auxiliary connection

// ---- job wire format: messages of {int32 count, int32 guest_fd[count]} + count fds; first message carries
// img, status and kernel connection as guest fds -1, -2, -3; a message with count 0 ends the job ----
#define CHUNK 64
static int send_fds(int s, const int32_t *at, const int *fds, int n) {
	struct { int32_t n; int32_t at[CHUNK]; } m = {n};
	memcpy(m.at, at, sizeof(int32_t) * (size_t)n);
	struct iovec iov = {&m, sizeof(int32_t) * (size_t)(n + 1)};
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * CHUNK)]; } u;
	struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
	if (n) {
		msg.msg_control = u.buf;
		msg.msg_controllen = (socklen_t)CMSG_SPACE(sizeof(int) * (size_t)n);
		struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
		cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = (socklen_t)CMSG_LEN(sizeof(int) * (size_t)n);
		memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)n);
	}
	return sendmsg(s, &msg, 0) == (ssize_t)iov.iov_len ? 0 : -1;
}

static int send_job(int s, int img, int st, int kfd, const int *fds, int nfds) {
	(void)kfd;  // the child gets its kernel connection from the app over XPC (lxKernelConn)
	int32_t at[CHUNK] = {-1, -2};
	int f[CHUNK] = {img, st}, n = 2;
	for (int i = 0; i < nfds; i++) {
		if (fds[i] < 0) continue;
		if (n == CHUNK) { if (send_fds(s, at, f, n)) return -1; n = 0; }
		at[n] = i; f[n++] = fds[i];
	}
	if (n && send_fds(s, at, f, n)) return -1;
	return send_fds(s, at, f, 0);
}

static int recv_job(int s, int *img, int *st, int *kfd, int *fds, int *nfds) {
	*img = *st = *kfd = -1;
	*nfds = 0;
	for (int i = 0; i < LX_MAXFD; i++) fds[i] = -1;
	for (;;) {
		struct { int32_t n; int32_t at[CHUNK]; } m;
		struct iovec iov = {&m, sizeof m};
		union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * CHUNK)]; } u;
		struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf};
		ssize_t k = recvmsg(s, &msg, 0);
		if (k < 4) return -1;
		if (m.n == 0) return *img >= 0 && *st >= 0 ? 0 : -1;
		struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
		if (!cm || cm->cmsg_type != SCM_RIGHTS || m.n > CHUNK) return -1;
		const int *got = (const int *)CMSG_DATA(cm);
		for (int i = 0; i < m.n; i++) {
			int g = m.at[i], fd = got[i];
			fcntl(fd, F_SETFD, FD_CLOEXEC);
			if (g == -1) *img = fd;
			else if (g == -2) *st = fd;
			else if (g == -3) *kfd = fd;
			else if (g >= 0 && g < LX_MAXFD) { fds[g] = fd; if (g + 1 > *nfds) *nfds = g + 1; }
			else close(fd);
		}
	}
}

// A socket with the job already queued in it (the fds stay in flight until the receiver takes them).
static NSFileHandle *job_socket(int img, int st, int kfd, const int *fds, int nfds) {
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return nil;  // datagrams: one recvmsg per message
	// every message is queued before anyone reads: room for all 1024 slots (the default holds a few messages)
	int room = 64 << 10;
	setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
	int e = send_job(sv[0], img, st, kfd, fds, nfds);
	close(sv[0]);
	if (e) { close(sv[1]); return nil; }
	return [[NSFileHandle alloc] initWithFileDescriptor:sv[1] closeOnDealloc:YES];
}

// ---- app side ----
@interface LXHostService : NSObject <S5Host>
@end

static NSMutableDictionary<NSNumber *, NSFileHandle *> *jobs;
// Dups of a job's guest fds, held by the app until the child has taken the job. iOS: a TCP socket whose last
// process reference closes while the only other one is in flight (SCM_RIGHTS) loses its connection (the parent of a
// fork closes its copy at once: dropbear, inetd) [VERIFY: mechanism; seen on iPadOS 27 as RST + dropped data].
static NSMutableDictionary<NSNumber *, NSArray<NSFileHandle *> *> *held;
static NSArray<NSFileHandle *> *hold_fds(const int *fds, int n) {
	NSMutableArray *a = [NSMutableArray array];
	for (int i = 0; i < n; i++) {
		if (fds[i] < 0) continue;
		int d = fcntl(fds[i], F_DUPFD_CLOEXEC, 3);
		if (d >= 0) [a addObject:[[NSFileHandle alloc] initWithFileDescriptor:d closeOnDealloc:YES]];
	}
	return a;
}
static LXHostService *service;
static dispatch_queue_t launchq;

// Starts one extension process for job `job` (-1: a spare, which asks for its job later). Call on launchq.
static int start_ext(int job) {
	__block int pid = -38;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	dispatch_async(dispatch_get_main_queue(), ^{
		NSError *e = nil;
		NSExtension *ext = [NSClassFromString(@"NSExtension") extensionWithIdentifier:ext_id error:&e];
		if (!ext) { spike_note([NSString stringWithFormat:@"[lxproc] extension: %@", e].UTF8String); dispatch_semaphore_signal(done); return; }
		ext.preferredLanguages = @[];
		NSExtensionItem *item = [NSExtensionItem new];
		item.userInfo = @{@"lxjob": @(job), @"lib": lib_bookmark ?: NSData.data, @"libPath": lib_path,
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

// Spare extension processes waiting for a job: one started ahead, plus processes whose guest exited and that
// lxk could reset (lxk_child_recycle). A fork that finds one costs no process launch (~90 ms on an iPad M1).
// Guarded by @synchronized (jobs).
#define MAXSPARE 4
static struct spare { int pid, used; void (^waiter)(int job); } spares[MAXSPARE];  // used: recycled (lxk.h)
static int nspare, spare_starting;
static void start_spare(void) {
	@synchronized (jobs) {
		for (int i = 0; i < nspare; i++) if (!spares[i].used) return;
		if (spare_starting) return;
		spare_starting = 1;
	}
	dispatch_async(launchq, ^{
		start_ext(-1);  // it registers itself (lxSpare:) once running
		@synchronized (jobs) { spare_starting = 0; }
	});
}
// Caller holds @synchronized (jobs). Recycled spares first (the fresh one is kept for jobs they hand back: a
// recycled process takes a job only if its layout fits, lxk_image_fits); `fresh`: a handed-back job.
static void (^take_spare(int exec, int fresh))(int) {
	(void)exec;
	for (int i = nspare - 1; i >= 0; i--) {
		if (spares[i].used && fresh) continue;
		if (!spares[i].used && !fresh) for (int k = 0; k < nspare; k++) if (spares[k].used) { i = k; break; }
		struct spare s = spares[i];
		spares[i] = spares[--nspare];
		spares[nspare].waiter = nil;
		if (kill(s.pid, 0) == 0 || errno != ESRCH) return s.waiter;  // EPERM (sandbox) still means alive
		i = nspare;  // dead: look again
	}
	return nil;
}

static int launch(NSFileHandle *sock, NSArray<NSFileHandle *> *hold, int exec, int fresh) {
	static int next_job;
	if (NSThread.isMainThread) { spike_note("[lxproc] spawn from the main thread: refused (would deadlock)"); return -11; }
	if (!sock) return -24;
	__block int pid = -38;
	dispatch_sync(launchq, ^{  // one start at a time: concurrent starts shared one process (S5 run 6)
		int job;
		void (^w)(int) = nil;
		@synchronized (jobs) {
			job = ++next_job;
			jobs[@(job)] = sock;
			if (hold) held[@(job)] = hold;
			w = take_spare(exec, fresh);
		}
		if (w) { w(job); pid = 1; }  // shortcut: the host pid only has to be > 0 for lxk
		else pid = start_ext(job);
		if (pid <= 0) spike_note([NSString stringWithFormat:@"[lxproc] job %d: launch failed (%d)", job, pid].UTF8String);
		if (pid <= 0) @synchronized (jobs) { [jobs removeObjectForKey:@(job)]; [held removeObjectForKey:@(job)]; }
		else dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
			// a child that never fetched its job: closing the socket closes the fds in flight in it, among them
			// the status pipe's write end, so the parent's wait ends instead of hanging
			@synchronized (jobs) { [jobs removeObjectForKey:@(job)]; [held removeObjectForKey:@(job)]; }
		});
	});
	start_spare();
	return pid;
}

@implementation LXHostService
- (void)hello:(int)idx reply:(void (^)(NSFileHandle *))reply { reply(nil); }
- (void)surface:(IOSurface *)surface reply:(void (^)(void))reply { reply(); }
- (void)lxFetchJob:(int)job reply:(void (^)(NSFileHandle *))reply {
	// Not removed here: the extension gives up on a slow reply and asks again (a busy device), and the job's
	// messages stay unread in the socket until someone receives them. Jobs expire 60 s after launch instead.
	NSFileHandle *h;
	@synchronized (jobs) { h = jobs[@(job)]; }
	if (!h) spike_note([NSString stringWithFormat:@"[lxproc] fetch of unknown job %d", job].UTF8String);
	reply(h);
	// normally released at once by the child's lxKernelConn; this is the fallback (a child that died meanwhile)
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		@synchronized (jobs) { [held removeObjectForKey:@(job)]; }
	});
}
- (void)lxSpare:(int)step pid:(int)pid reply:(void (^)(int))reply {
	if (step == 0) { reply(0); return; }  // hello: the spare knows our service is attached
	@synchronized (jobs) {
		if (nspare < MAXSPARE) { spares[nspare++] = (struct spare){pid, step == 2, reply}; return; }  // answered by launch()
	}
	reply(-1);  // enough spares: that process ends
}
- (void)lxKernelConn:(int)job reply:(void (^)(NSFileHandle *))reply {
	@synchronized (jobs) { [held removeObjectForKey:@(job)]; }  // the child has its fds now
	int fd = lk_newconn();
	reply(fd >= 0 ? [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES] : nil);
}
- (void)lxSpawn:(NSFileHandle *)sock fresh:(int)fresh reply:(void (^)(int))reply {
	int fd = fcntl(sock.fileDescriptor, F_DUPFD_CLOEXEC, 3);
	dispatch_async(dispatch_get_global_queue(0, 0), ^{
		// re-queue the job in a socket of our own: the requester's socket end goes away with this message
		int img, st, kfd, n, fds[LX_MAXFD];
		int ok = !recv_job(fd, &img, &st, &kfd, fds, &n);
		close(fd);
		NSFileHandle *own = ok ? job_socket(img, st, kfd, fds, n) : nil;
		NSArray *hold = ok ? hold_fds(fds, n) : nil;
		int exec = ok && lxk_image_is_exec(img);
		if (ok) { close(img); close(st); if (kfd >= 0) close(kfd); for (int i = 0; i < n; i++) if (fds[i] >= 0) close(fds[i]); }
		reply(own ? launch(own, hold, exec, fresh) : -5);
	});
}
@end
void lxproc_host_init(const char *lib, const char *docs) {
	if (service) return;
	service = [LXHostService new];
	jobs = [NSMutableDictionary dictionary];
	held = [NSMutableDictionary dictionary];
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

// ---- cfg->spawn, both sides ----
int lxproc_spawn(const struct lxk_config *cfg, int img, const int *fds, int nfds, int swfd, int kfd) {
	(void)cfg;
	NSFileHandle *sock = job_socket(img, swfd, kfd, fds, nfds);
	if (!sock) return -24;
	if (!is_ext) return ext_id ? launch(sock, hold_fds(fds, nfds), lxk_image_is_exec(img), 0) : -38;
	__block int pid = -11;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	[app_proxy lxSpawn:sock fresh:0 reply:^(int p) {
		pid = p;
		dispatch_semaphore_signal(done);
	}];
	dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
	return pid;
}

// ---- extension side ----
// Fetches job `job` from the app. Retries: the app attaches its service to our auxiliary connection only once
// the request has started, and a message that arrives before that is never answered.
int lxproc_ext_fetch(void *context, int job, int *img, int *status, int *kfd, int *fds, int *nfds) {
	is_ext = 1;
	NSXPCConnection *aux = nil;
	for (int i = 0; i < 100 && !(aux = [(__bridge NSExtensionContext *)context _auxiliaryConnection]); i++)
		usleep(50000);  // [VERIFY] seen missing at first under quick successive starts (11th spawn of a burst)
	if (!aux) return -1;
	app_proxy = [aux remoteObjectProxyWithErrorHandler:^(NSError *e) {
		spike_note([NSString stringWithFormat:@"[lxproc] aux XPC error: %@", e].UTF8String);
	}];
	int recycled = job == -2;
wait_job:
	if (recycled) job = -2;
	if (job < 0) {  // a spare: wait (for good) until the app has a job for us
		int acked = 0;
		for (int tries = 0; tries < 100 && !acked; tries++) {
			dispatch_semaphore_t ok = dispatch_semaphore_create(0);
			[app_proxy lxSpare:0 pid:getpid() reply:^(int r) { (void)r; dispatch_semaphore_signal(ok); }];
			acked = !dispatch_semaphore_wait(ok, dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC));
		}
		if (!acked) return -6;
		__block int got = -1;
		dispatch_semaphore_t gs = dispatch_semaphore_create(0);
		[app_proxy lxSpare:job == -1 ? 1 : 2 pid:getpid() reply:^(int j) { got = j; dispatch_semaphore_signal(gs); }];
		dispatch_semaphore_wait(gs, DISPATCH_TIME_FOREVER);
		if (got < 0) return -7;  // not needed
		job = got;
	}
	for (int tries = 0; tries < 50; tries++) {
		__block int fd = -2;
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		[app_proxy lxFetchJob:job reply:^(NSFileHandle *h) {
			fd = h ? fcntl(h.fileDescriptor, F_DUPFD_CLOEXEC, 3) : -1;
			dispatch_semaphore_signal(done);
		}];
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC))) continue;
		if (fd < 0) return -2;  // the app does not know the job
		int r = recv_job(fd, img, status, kfd, fds, nfds);
		close(fd);
		if (r) return -3;
		if (recycled ? !lxk_image_fits(*img) : !lxk_image_place(*img)) {  // hand it back for a fresh process
			spike_note([NSString stringWithFormat:@"[lxproc pid %d] hand back job %d", getpid(), job].UTF8String);
			NSFileHandle *again = job_socket(*img, *status, -1, fds, *nfds);
			dispatch_semaphore_t sd = dispatch_semaphore_create(0);
			if (again) [app_proxy lxSpawn:again fresh:1 reply:^(int p) { (void)p; dispatch_semaphore_signal(sd); }];
			if (again) dispatch_semaphore_wait(sd, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
			close(*img); close(*status);
			for (int i = 0; i < *nfds; i++) if (fds[i] >= 0) close(fds[i]);
			// release the app's held copies for the old job now (they include pipe write ends: a reader in the
			// parent would wait for EOF until the 10 s fallback); the connection it returns is not used
			dispatch_semaphore_t rd = dispatch_semaphore_create(0);
			[app_proxy lxKernelConn:job reply:^(NSFileHandle *h) { (void)h; dispatch_semaphore_signal(rd); }];
			dispatch_semaphore_wait(rd, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
			if (!again) return -3;
			if (!recycled) return -8;  // no room for any fork of this guest here: this process ends
			goto wait_job;  // the next one may fit
		}
		__block int k = -1;
		dispatch_semaphore_t kd = dispatch_semaphore_create(0);
		[app_proxy lxKernelConn:job reply:^(NSFileHandle *h) {
			k = h ? fcntl(h.fileDescriptor, F_DUPFD_CLOEXEC, 3) : -1;
			dispatch_semaphore_signal(kd);
		}];
		dispatch_semaphore_wait(kd, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
		*kfd = k;
		return k >= 0 ? 0 : -4;
	}
	return -5;  // no reply at all
}
