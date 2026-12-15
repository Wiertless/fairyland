// Private API + XPC protocol shared by s5.m and s6.m (linked into both the app and the extension).
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceObjC.h>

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
// S6: the extension hands the host an IOSurface it renders into with Metal.
- (void)surface:(IOSurface *)surface reply:(void (^)(void))reply;
@optional
// lxk processes (lxproc.m). A job travels as one socket: its fds come over it with SCM_RIGHTS (XPC rejected
// replies carrying arrays of NSFileHandle: error 4101).
- (void)lxFetchJob:(int)job reply:(void (^)(NSFileHandle *sock))reply;
- (void)lxSpare:(int)step pid:(int)pid reply:(void (^)(int job))reply;  // 0: hello (answered at once); 1: wait for a job
- (void)lxSpawn:(NSFileHandle *)sock fresh:(int)fresh reply:(void (^)(int pid))reply;
// A new connection to the lxk kernel server (in the app). Asked for directly: a kernel socket passed inside the
// job socket arrived disconnected (recv 0) in some children.
- (void)lxKernelConn:(int)job reply:(void (^)(NSFileHandle *sock))reply;  // also: job's fds received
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

void s6_host_got_surface(IOSurface *surface);
void s6_ext_run(int idx, id<S5Host> host);
extern int s5_count, s6_mode, s9_mode, s11_mode;
