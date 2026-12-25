#import "MXViewportView.h"

#import "MXEmulator.h"

#import <QuartzCore/CAMetalLayer.h>

#if !__has_feature(objc_arc)
#error "MXViewportView.mm requires ARC (-fobjc-arc)"
#endif

@implementation MXViewportView {
    MXEmulator* _emulator;
    NSTrackingArea* _trackingArea;
}

- (instancetype)initWithEmulator:(MXEmulator*)emulator {
    if ((self = [super initWithFrame:CGRectZero device:emulator.metalDevice])) {
        _emulator = emulator;
        // The emulator draws from its own thread, so MTKView's draw loop stays off. The view only
        // keeps the drawable sized to the window.
        self.paused = YES;
        self.enableSetNeedsDisplay = NO;
        self.autoResizeDrawable = YES;
        self.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        self.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        emulator.viewportLayer = (CAMetalLayer*)self.layer;
    }
    return self;
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

// --- Focus

- (BOOL)acceptsFirstResponder {
    return YES;
}

- (BOOL)resignFirstResponder {
    [_emulator releaseAllInput]; // Releases go elsewhere from here on.
    return [super resignFirstResponder];
}

- (void)viewWillMoveToWindow:(NSWindow*)window {
    [super viewWillMoveToWindow:window];
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    [center removeObserver:self name:NSWindowDidResignKeyNotification object:nil];
    if (window != nil) {
        [center addObserver:self
                   selector:@selector(windowDidResignKey:)
                       name:NSWindowDidResignKeyNotification
                     object:window];
    }
}

- (void)windowDidResignKey:(NSNotification*)notification {
    [_emulator releaseAllInput];
}

// --- Keyboard

- (void)keyDown:(NSEvent*)event {
    const BOOL shortcut = (event.modifierFlags & NSEventModifierFlagCommand) != 0;
    if (shortcut || ![_emulator pressKey:event.keyCode characters:event.characters]) {
        [super keyDown:event];
    }
}

- (void)keyUp:(NSEvent*)event {
    [_emulator releaseKey:event.keyCode];
}

- (void)flagsChanged:(NSEvent*)event {
    if ((event.modifierFlags & NSEventModifierFlagCommand) != 0) {
        [_emulator releaseAllInput]; // AppKit does not report keys released while Command is down.
        return;
    }
    [_emulator changeModifierKey:event.keyCode flags:event.modifierFlags];
}

// --- Mouse

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea == nil) {
        _trackingArea = [[NSTrackingArea alloc]
            initWithRect:NSZeroRect
                 options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow |
                         NSTrackingInVisibleRect
                   owner:self
                userInfo:nil];
        [self addTrackingArea:_trackingArea];
    }
}

// From 0 to 1, with the origin at the top left.
- (CGPoint)positionOf:(NSEvent*)event {
    const NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    const NSSize size = self.bounds.size;
    if (size.width <= 0 || size.height <= 0) {
        return CGPointZero;
    }
    const CGFloat y = point.y / size.height;
    return CGPointMake(point.x / size.width, self.flipped ? y : 1 - y);
}

- (void)mouseMoved:(NSEvent*)event {
    [_emulator moveMouseTo:[self positionOf:event]];
}
- (void)mouseDragged:(NSEvent*)event {
    [_emulator moveMouseTo:[self positionOf:event]];
}
- (void)rightMouseDragged:(NSEvent*)event {
    [_emulator moveMouseTo:[self positionOf:event]];
}
- (void)otherMouseDragged:(NSEvent*)event {
    [_emulator moveMouseTo:[self positionOf:event]];
}
- (void)mouseDown:(NSEvent*)event {
    [_emulator pressMouseButton:0 at:[self positionOf:event]];
}
- (void)mouseUp:(NSEvent*)event {
    [_emulator releaseMouseButton:0 at:[self positionOf:event]];
}
- (void)rightMouseDown:(NSEvent*)event {
    [_emulator pressMouseButton:1 at:[self positionOf:event]];
}
- (void)rightMouseUp:(NSEvent*)event {
    [_emulator releaseMouseButton:1 at:[self positionOf:event]];
}
- (void)otherMouseDown:(NSEvent*)event {
    [_emulator pressMouseButton:event.buttonNumber at:[self positionOf:event]];
}
- (void)otherMouseUp:(NSEvent*)event {
    [_emulator releaseMouseButton:event.buttonNumber at:[self positionOf:event]];
}

- (void)scrollWheel:(NSEvent*)event {
    // A trackpad reports points and a wheel reports lines. AppKit's default line is 10 points.
    const CGFloat lines = event.hasPreciseScrollingDeltas ? 0.1 : 1;
    [_emulator scrollBy:CGVectorMake(event.scrollingDeltaX * lines, event.scrollingDeltaY * lines)
                     at:[self positionOf:event]];
}

@end
