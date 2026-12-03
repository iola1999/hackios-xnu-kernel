#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#include <stdio.h>
#include <unistd.h>

extern CVPixelBufferRef K90CopyStaticPhotoBackground(CVPixelBufferRef, NSURL *, CGRect, CGSize, NSError **);
extern BOOL K90WriteSDRLayer(CVPixelBufferRef, NSURL *, NSError **);

static void fill(CGContextRef ctx, CGRect r, double red, double green, double blue, double alpha) {
    CGContextSetRGBFillColor(ctx, red, green, blue, alpha);
    CGContextFillRect(ctx, r);
}

static BOOL checkSamples(const uint8_t *base, size_t stride, BOOL bgra) {
    const int samples[][6] = {
        {10, 8, 255, 0, 0, 255}, {76, 8, 0, 0, 128, 128},
        {10, 56, 0, 255, 0, 255}, {76, 56, 255, 255, 0, 255}
    };
    for (size_t i = 0; i < sizeof(samples)/sizeof(samples[0]); i++) {
        const int *s = samples[i];
        const uint8_t *p = base + stride * s[1] + 4 * s[0];
        int rgba[] = {p[bgra ? 2 : 0], p[1], p[bgra ? 0 : 2], p[3]};
        for (int c = 0; c < 4; c++)
            if (abs(rgba[c] - s[2 + c]) > 8) {
                printf("Mismatch at %d,%d got %d,%d,%d,%d\n", s[0], s[1], rgba[0],rgba[1],rgba[2],rgba[3]);
                return NO;
            }
    }
    return YES;
}

static BOOL test(NSURL *dir) {
    CGSize layout = CGSizeMake(192,128);
    CGRect crop = CGRectMake(8,48,88,64);
    NSURL *proxy = [dir URLByAppendingPathComponent:@"proxy.png"];
    NSURL *out = [dir URLByAppendingPathComponent:@"background.HEIC"];
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGBitmapInfo format = kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast;
    CGContextRef source = CGBitmapContextCreate(NULL,192,128,8,0,color,format);
    CGContextSetBlendMode(source,kCGBlendModeCopy);
    fill(source, (CGRect){.size=layout}, 1,0,1,1);
    fill(source, CGRectMake(0,64,64,64), 1,0,0,1);
    fill(source, CGRectMake(64,64,64,64), 0,0,1,.5);
    fill(source, CGRectMake(0,0,64,64), 0,1,0,1);
    fill(source, CGRectMake(64,0,64,64), 1,1,0,1);
    CGImageRef image = CGBitmapContextCreateImage(source);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)proxy, CFSTR("public.png"),1,NULL);
    CGImageDestinationAddImage(dest,image,NULL);
    BOOL ok = CGImageDestinationFinalize(dest);
    CFRelease(dest); CGImageRelease(image); CGContextRelease(source);
    CVPixelBufferRef blank = NULL;
    CVPixelBufferCreate(NULL,88,64,kCVPixelFormatType_32BGRA,NULL,&blank);
    CVPixelBufferLockBaseAddress(blank,0);
    memset(CVPixelBufferGetBaseAddress(blank),0,CVPixelBufferGetBytesPerRow(blank)*64);
    CVPixelBufferUnlockBaseAddress(blank,0);
    NSError *error = nil;
    CVPixelBufferRef fixed = K90CopyStaticPhotoBackground(blank, proxy, crop, layout, &error);
    if (fixed) {
        CVPixelBufferLockBaseAddress(fixed,kCVPixelBufferLock_ReadOnly);
        ok = ok && checkSamples(CVPixelBufferGetBaseAddress(fixed), CVPixelBufferGetBytesPerRow(fixed), YES);
        CVPixelBufferUnlockBaseAddress(fixed,kCVPixelBufferLock_ReadOnly);
        ok = ok && K90WriteSDRLayer(fixed,out,&error);
        CVPixelBufferRelease(fixed);
    } else ok = NO;
    CGImageSourceRef encoded = CGImageSourceCreateWithURL((__bridge CFURLRef)out,NULL);
    CGImageRef decoded = encoded ? CGImageSourceCreateImageAtIndex(encoded,0,NULL) : NULL;
    if (decoded) {
        CGContextRef cg = CGBitmapContextCreate(NULL,88,64,8,0,color,format);
        CGContextSetBlendMode(cg,kCGBlendModeCopy);
        CGContextDrawImage(cg,CGRectMake(0,0,88,64),decoded);
        ok = ok && checkSamples(CGBitmapContextGetData(cg),CGBitmapContextGetBytesPerRow(cg),NO);
        CGContextRelease(cg); CGImageRelease(decoded);
    } else ok = NO;
    if (encoded) CFRelease(encoded);
    CVPixelBufferLockBaseAddress(blank,0);
    ((uint8_t *)CVPixelBufferGetBaseAddress(blank))[63*CVPixelBufferGetBytesPerRow(blank) + 87*4 + 3] = 255;
    CVPixelBufferUnlockBaseAddress(blank,0);
    CVPixelBufferRef preserved = K90CopyStaticPhotoBackground(blank,proxy,crop,layout,NULL);
    ok = ok && preserved == NULL;
    if (preserved) CVPixelBufferRelease(preserved);
    CVPixelBufferRelease(blank); CGColorSpaceRelease(color);
    printf("Off-centre photo crop, four RGBA samples, HEIF round trip, single visible pixel preservation: %s %s\n",
           ok ? "PASS" : "FAIL",error.localizedDescription.UTF8String ?: "");
    return ok;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2) {
            FILE *report = fopen(argv[1],"wx");
            if (!report || dup2(fileno(report),STDOUT_FILENO) < 0) return 2;
        } else if (argc != 1) return 2;
        NSURL *dir = [[NSURL fileURLWithPath:NSTemporaryDirectory() isDirectory:YES] URLByAppendingPathComponent:NSUUID.UUID.UUIDString isDirectory:YES];
        if (![NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:NO attributes:nil error:NULL]) return 3;
        BOOL ok = test(dir);
        [NSFileManager.defaultManager removeItemAtURL:dir error:NULL];
        return ok ? 0 : 1;
    }
}
