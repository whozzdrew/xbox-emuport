// Objective-C facade over the C++ emulator, imported by the SwiftUI app as MacXBridge.
#import <Foundation/Foundation.h>

@class CAMetalLayer;
@protocol MTLDevice;

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, MXRunState) {
    MXRunStateEmpty,
    MXRunStatePaused,
    MXRunStateRunning,
    MXRunStateFinished,
};

typedef NS_ENUM(NSInteger, MXLogChannel) {
    MXLogChannelLoader,
    MXLogChannelCpu,
    MXLogChannelHle,
    MXLogChannelGpu,
    MXLogChannelInput,
    MXLogChannelAudio,
    MXLogChannelGuest,
};

typedef NS_ENUM(NSInteger, MXLogLevel) {
    MXLogLevelDebug,
    MXLogLevelInfo,
    MXLogLevelWarning,
    MXLogLevelError,
};

NS_SWIFT_SENDABLE
@interface MXLogEntry : NSObject
@property(nonatomic, readonly) uint64_t sequence;
@property(nonatomic, readonly) MXLogChannel channel;
@property(nonatomic, readonly) MXLogLevel level;
@property(nonatomic, readonly, copy) NSString* text;
- (instancetype)init NS_UNAVAILABLE;
@end

NS_SWIFT_SENDABLE
@interface MXSnapshot : NSObject
@property(nonatomic, readonly) MXRunState state;
@property(nonatomic, readonly) uint64_t instructionCount;
@property(nonatomic, readonly, copy) NSString* status;
@property(nonatomic, readonly, copy) NSString* nextInstruction;
@property(nonatomic, readonly) uint64_t rip;
@property(nonatomic, readonly) uint64_t rflags;
// RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8 to R15.
- (uint64_t)generalRegisterAtIndex:(NSInteger)index;
- (instancetype)init NS_UNAVAILABLE;
@end

// Use from the main thread. Emulation itself runs on a thread of its own.
@interface MXEmulator : NSObject

@property(nonatomic, readonly) MXSnapshot* snapshot;
@property(nonatomic) BOOL tracesCpu;
@property(nonatomic) BOOL logsGpuCommands;

// Nil if this Mac's GPU is unsupported; the reason is in the log.
@property(nonatomic, readonly, nullable) id<MTLDevice> metalDevice;

// Loads an unencrypted x86-64 PE32+ executable, paused at its entry point.
- (BOOL)loadExecutableAtURL:(NSURL*)url error:(NSError**)error;
- (BOOL)resetAndReturnError:(NSError**)error;
- (void)run;
- (void)pause;
- (void)step;

- (NSArray<MXLogEntry*>*)drainLog;

// Host-side self-tests of the graphics and audio paths. They do not involve the guest.
@property(nonatomic, readonly, getter=isRenderingTestScene) BOOL renderingTestScene;
- (BOOL)startTestSceneInLayer:(CAMetalLayer*)layer error:(NSError**)error;
- (void)stopTestScene;
- (BOOL)playTestToneAndReturnError:(NSError**)error;

@end

NS_ASSUME_NONNULL_END
