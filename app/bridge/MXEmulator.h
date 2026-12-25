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

// The layer that guest swap chains and the graphics self-test draw to. Set it before running a
// guest.
@property(nonatomic, nullable) CAMetalLayer* viewportLayer;
// Whether the guest has a swap chain in the viewport.
@property(nonatomic, readonly, getter=isGuestPresenting) BOOL guestPresenting;

// Loads an unencrypted x86-64 PE32+ executable, paused at its entry point.
- (BOOL)loadExecutableAtURL:(NSURL*)url error:(NSError**)error;
- (BOOL)resetAndReturnError:(NSError**)error;
- (void)run;
- (void)pause;
- (void)step;

- (NSArray<MXLogEntry*>*)drainLog;

// Keyboard and mouse input for the guest's window. Presses, moves and scrolling only count while
// the guest runs; releases always do. MXViewportView calls these.
//
// Key codes are NSEvent's. Positions go from 0 to 1 across the viewport, from its top left.
- (BOOL)pressKey:(unsigned short)keyCode characters:(nullable NSString*)characters; // NO: ignored
- (void)releaseKey:(unsigned short)keyCode;
- (void)changeModifierKey:(unsigned short)keyCode flags:(NSUInteger)modifierFlags;
- (void)moveMouseTo:(CGPoint)position;
- (void)pressMouseButton:(NSInteger)button at:(CGPoint)position; // Left, right, middle, 4th, 5th
- (void)releaseMouseButton:(NSInteger)button at:(CGPoint)position;
- (void)scrollBy:(CGVector)lines at:(CGPoint)position; // In AppKit's directions
- (void)releaseAllInput;

// Host-side self-tests of the graphics and audio paths. They do not involve the guest, and the
// graphics test stops when the guest needs the viewport.
@property(nonatomic, readonly, getter=isRenderingTestScene) BOOL renderingTestScene;
- (BOOL)startTestSceneAndReturnError:(NSError**)error;
- (void)stopTestScene;
- (BOOL)playTestToneAndReturnError:(NSError**)error;

@end

NS_ASSUME_NONNULL_END
