// The view that guest swap chains draw to. Sends the keyboard and mouse to the guest's window.
#import <MetalKit/MetalKit.h>

@class MXEmulator;

NS_ASSUME_NONNULL_BEGIN

// Has the emulator draw to its layer. Menu shortcuts keep working: keys pressed together with
// Command are not sent to the guest.
@interface MXViewportView : MTKView
- (instancetype)initWithEmulator:(MXEmulator*)emulator NS_DESIGNATED_INITIALIZER;
- (instancetype)initWithFrame:(CGRect)frame device:(nullable id<MTLDevice>)device NS_UNAVAILABLE;
- (instancetype)initWithCoder:(NSCoder*)coder NS_UNAVAILABLE;
@end

NS_ASSUME_NONNULL_END
