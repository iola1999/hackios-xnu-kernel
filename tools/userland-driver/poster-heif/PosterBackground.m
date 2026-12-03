#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>

/* PhotosFormats on 23G90. The driver checks the entry point signatures and
 * loads this helper only in PhotosPosterProvider. */
@protocol K90PhotoStack
- (id<K90PhotoStack>)portraitLayerStack;
- (id<K90PhotoStack>)landscapeLayerStack;
- (NSArray *)layers;
- (id<K90PhotoStack>)layout;
- (CGSize)imageSize;
- (BOOL)isBackground;
- (CGRect)frame;
- (double)zPosition;
- (id)identifier;
- (CVPixelBufferRef)image;
- (instancetype)initWithImage:(CVPixelBufferRef)image frame:(CGRect)frame
                    zPosition:(double)position identifier:(id)identifier;
- (id)layerStackByUpdatingLayers:(NSArray *)layers imageSize:(CGSize)size;
- (instancetype)initWithPortraitLayerStack:(id)portrait landscapeLayerStack:(id)landscape;
@end

static void backgroundError(NSError **error, NSString *message) {
    if (error) *error = [NSError errorWithDomain:@"Annibale.PosterBackground" code:1
                                        userInfo:@{NSLocalizedDescriptionKey:message}];
}

static BOOL clearAlpha(const uint8_t *base, size_t width, size_t height,
                      size_t stride, size_t step) {
    for (size_t y = 0; y < height; y++) {
        const uint8_t *row = base + y * stride;
        for (size_t x = 0; x < width; x++) {
            if (row[x * step]) return NO;
        }
    }
    return YES;
}

/* A single visible pixel, including an opaque black pixel, rules out repair. */
static BOOL transparent(CVPixelBufferRef buffer) {
    size_t width = CVPixelBufferGetWidth(buffer), height = CVPixelBufferGetHeight(buffer);
    OSType format = CVPixelBufferGetPixelFormatType(buffer);
    if (format == kCVPixelFormatType_32BGRA || format == kCVPixelFormatType_32RGBA ||
        format == kCVPixelFormatType_32ARGB || format == kCVPixelFormatType_32ABGR) {
        if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly)) return NO;
        const uint8_t *base = CVPixelBufferGetBaseAddress(buffer);
        size_t offset = (format == kCVPixelFormatType_32ARGB || format == kCVPixelFormatType_32ABGR) ? 0 : 3;
        size_t stride = CVPixelBufferGetBytesPerRow(buffer);
        BOOL clear = base && stride >= width * 4 && clearAlpha(base + offset, width, height, stride, 4);
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        return clear;
    }
    CGImageRef image = NULL;
    if (VTCreateCGImageFromCVPixelBuffer(buffer, NULL, &image) || !image) return NO;
    CGContextRef alpha = CGBitmapContextCreate(NULL, width, height, 8, 0, NULL, (CGBitmapInfo)kCGImageAlphaOnly);
    BOOL clear = NO;
    if (alpha) {
        CGRect rect = CGRectMake(0, 0, width, height);
        CGContextClearRect(alpha, rect);
        CGContextSetBlendMode(alpha, kCGBlendModeCopy);
        CGContextDrawImage(alpha, rect, image);
        clear = clearAlpha(CGBitmapContextGetData(alpha), width, height, CGBitmapContextGetBytesPerRow(alpha), 1);
        CGContextRelease(alpha);
    }
    CGImageRelease(image);
    return clear;
}

/* The archive proxy has already been edited by Photos. ImageIO applies EXIF
 * orientation before its extent is mapped into the bottom-left layout space. */
static CGImageRef copyProxy(NSURL *url) {
    CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
    if (!source) return NULL;
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    NSInteger w = [properties[(__bridge NSString *)kCGImagePropertyPixelWidth] integerValue];
    NSInteger h = [properties[(__bridge NSString *)kCGImagePropertyPixelHeight] integerValue];
    NSInteger orientation = [properties[(__bridge NSString *)kCGImagePropertyOrientation] integerValue];
    CGImageRef image = NULL;
    if (w > 0 && h > 0 && (double)w * h <= 64 * 1024 * 1024) {
        if (orientation == 0 || orientation == 1) {
            image = CGImageSourceCreateImageAtIndex(source, 0, NULL);
        } else if (orientation >= 2 && orientation <= 8) {
            NSDictionary *options = @{
                (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways:@YES,
                (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform:@YES,
                (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize:@(MAX(w, h))
            };
            image = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef)options);
        }
    }
    CFRelease(source);
    return image;
}

CVPixelBufferRef K90CopyStaticPhotoBackground(CVPixelBufferRef rendered, NSURL *proxy,
                                            CGRect frame, CGSize layout, NSError **error) {
    if (!rendered || !proxy.isFileURL) return NULL;
    size_t width = CVPixelBufferGetWidth(rendered), height = CVPixelBufferGetHeight(rendered);
    if (!width || !height || (double)width * height > 32 * 1024 * 1024 || !transparent(rendered)) return NULL;
    if (!isfinite(frame.origin.x) || !isfinite(frame.origin.y) || !isfinite(frame.size.width) ||
        !isfinite(frame.size.height) || !isfinite(layout.width) || !isfinite(layout.height) ||
        frame.size.width <= 0 || frame.size.height <= 0 || layout.width <= 0 || layout.height <= 0 ||
        !CGRectIntersectsRect(frame, (CGRect){.size=layout})) {
        backgroundError(error, @"The photo background has no valid crop");
        return NULL;
    }
    CGImageRef image = copyProxy(proxy);
    if (!image) {
        backgroundError(error, @"Could not decode the photo archive proxy");
        return NULL;
    }
    size_t sw = CGImageGetWidth(image), sh = CGImageGetHeight(image);
    CGColorSpaceRef source = CGImageGetColorSpace(image);
    if (fabs((double)sw * layout.height - (double)sh * layout.width) > MAX(layout.width, layout.height) ||
        (source && CGColorSpaceIsHDR(source)) || CGImageGetContentHeadroom(image) > 1.001f) {
        CGImageRelease(image);
        backgroundError(error, @"The photo proxy does not match the SDR layout");
        return NULL;
    }
    CGColorSpaceRef color = CGColorSpaceCreateWithName(source && CGColorSpaceIsWideGamutRGB(source) ?
                                                       kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
    NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    CVPixelBufferRef result = NULL;
    BOOL drawn = NO;
    if (color && !CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_32BGRA,
                                      (__bridge CFDictionaryRef)attributes, &result) &&
        !CVPixelBufferLockBaseAddress(result, 0)) {
        CGContextRef raster = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(result), width, height, 8,
                           CVPixelBufferGetBytesPerRow(result), color, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
        if (raster) {
            CGContextClearRect(raster, CGRectMake(0, 0, width, height));
            CGContextSetBlendMode(raster, kCGBlendModeCopy);
            CGContextSetInterpolationQuality(raster, kCGInterpolationHigh);
            CGContextScaleCTM(raster, width / frame.size.width, height / frame.size.height);
            CGContextTranslateCTM(raster, -frame.origin.x, -frame.origin.y);
            CGContextDrawImage(raster, (CGRect){.size=layout}, image);
            CGContextRelease(raster);
            CVBufferSetAttachment(result, kCVImageBufferCGColorSpaceKey, color, kCVAttachmentMode_ShouldPropagate);
            drawn = YES;
        }
        CVPixelBufferUnlockBaseAddress(result, 0);
    }
    CGImageRelease(image);
    if (color) CGColorSpaceRelease(color);
    if (drawn && !transparent(result)) return result;
    if (result) CVPixelBufferRelease(result);
    backgroundError(error, @"The photo proxy produced no visible pixels in the saved crop");
    return NULL;
}

/* Replace only the sole static portrait background. Preserve the layer identity,
 * extent, stacking order, layout, and landscape stack. A read always starts
 * with the result returned by the system archive reader. */
id K90RecoverPhotoStack(id<K90PhotoStack> compound, NSURL *url, NSError **error) {
    if (!compound || !url.isFileURL || ![url.lastPathComponent isEqual:@"output.layerStack"]) return compound;
    id<K90PhotoStack> portrait = [compound portraitLayerStack];
    NSArray *layers = [portrait layers];
    if (layers.count != 1) return compound;
    id original = layers.firstObject;
    if (![original isMemberOfClass:NSClassFromString(@"PFParallaxImageLayer")] ||
        ![(id<K90PhotoStack>)original isBackground]) return compound;
    id<K90PhotoStack> layer = original;
    CGSize size = [[portrait layout] imageSize];
    CGRect frame = [layer frame];
    NSURL *proxy = [[url URLByDeletingLastPathComponent] URLByAppendingPathComponent:@"input.segmentation/asset.resource/proxy.heic"];
    CVPixelBufferRef pixels = K90CopyStaticPhotoBackground([layer image], proxy, frame, size, error);
    if (!pixels) return compound;
    id<K90PhotoStack> replacement = [(id<K90PhotoStack>)[[original class] alloc] initWithImage:pixels
                                                 frame:frame zPosition:[layer zPosition] identifier:[layer identifier]];
    CVPixelBufferRelease(pixels);
    if (!replacement) return compound;
    id stack = [portrait layerStackByUpdatingLayers:@[replacement] imageSize:size];
    if (!stack) return compound;
    id result = [(id<K90PhotoStack>)[[(id)compound class] alloc] initWithPortraitLayerStack:stack
                                                          landscapeLayerStack:[compound landscapeLayerStack]];
    return result ?: compound;
}
