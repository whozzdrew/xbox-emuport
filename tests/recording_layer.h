// A CAMetalLayer that remembers the last drawable it gave out, so tests can read what was shown.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cstdint>
#include <cstring>
#include <vector>

@interface MXRecordingLayer : CAMetalLayer
@property(strong) id<CAMetalDrawable> lastDrawable;
@end

@implementation MXRecordingLayer
- (id<CAMetalDrawable>)nextDrawable {
    const id<CAMetalDrawable> drawable = [super nextDrawable];
    if (drawable != nil) {
        self.lastDrawable = drawable;
    }
    return drawable;
}
@end

// The texels of a 32-bit texture, row by row. Work that draws to it must have finished.
inline std::vector<uint8_t> MXReadBack(id<MTLTexture> texture) {
    if (texture == nil) {
        return {};
    }
    const NSUInteger rowBytes = texture.width * 4;
    const NSUInteger size = rowBytes * texture.height;
    const id<MTLBuffer> buffer = [texture.device newBufferWithLength:size
                                                             options:MTLResourceStorageModeShared];
    const id<MTLCommandBuffer> commands = [[texture.device newCommandQueue] commandBuffer];
    const id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(texture.width, texture.height, 1)
                        toBuffer:buffer
               destinationOffset:0
          destinationBytesPerRow:rowBytes
        destinationBytesPerImage:size];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    std::vector<uint8_t> pixels(size);
    std::memcpy(pixels.data(), buffer.contents, size);
    return pixels;
}
