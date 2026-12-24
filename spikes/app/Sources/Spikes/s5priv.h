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
// lxk's host processes (lxproc.m): the socket of the one started with this id, and that it has arrived
- (void)lxFetch:(int)id reply:(void (^)(NSFileHandle *sock))reply;
- (void)lxGot:(int)id;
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
