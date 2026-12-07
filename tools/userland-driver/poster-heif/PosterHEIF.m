#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <libheif/heif.h>
#include <limits.h>

static BOOL encodingError(NSError **output, NSString *message)
{
    if (output) *output = [NSError errorWithDomain:@"Annibale.PosterHEIF" code:1 userInfo:@{NSLocalizedDescriptionKey:message}];
    return NO;
}

static heif_error appendBytes(heif_context *context, const void *data, size_t size, void *output)
{
    [(__bridge NSMutableData *)output appendBytes:data length:size];
    return (heif_error){ heif_error_Ok, heif_suberror_Unspecified, "OK" };
}

static BOOL fillPixelPlane(heif_image *plane, CGImageRef input, BOOL *hasAlpha, NSError **error)
{
    size_t width=CGImageGetWidth(input), height=CGImageGetHeight(input);
    int stride=0;
    uint8_t *rgba=heif_image_get_plane(plane,heif_channel_interleaved,&stride);
    if (!rgba || stride<0 || (size_t)stride<4*width) return encodingError(error,@"Cannot allocate the RGBA plane");
    CGColorSpaceRef source=CGImageGetColorSpace(input);
    if ((source && CGColorSpaceIsHDR(source)) || CGImageGetContentHeadroom(input)>1.001f)
        return encodingError(error,@"This HEIF writer supports SDR layers");
    CGColorSpaceRef color=CGColorSpaceCreateWithName(source && CGColorSpaceIsWideGamutRGB(source) ? kCGColorSpaceDisplayP3:kCGColorSpaceSRGB);
    if (!color) return encodingError(error,@"Cannot create the RGB color space");
    CFDataRef icc=CGColorSpaceCopyICCData(color);
    CGContextRef raster=CGBitmapContextCreate(rgba,width,height,8,(size_t)stride,color,kCGBitmapByteOrder32Big|kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(color);
    if (!raster || !icc) {
        if (raster) CGContextRelease(raster);
        if (icc) CFRelease(icc);
        return encodingError(error,@"Cannot create the color-managed bitmap");
    }
    CGContextSetBlendMode(raster,kCGBlendModeCopy);
    CGContextDrawImage(raster,CGRectMake(0,0,width,height),input);
    CGContextRelease(raster);
    heif_error profile=heif_image_set_raw_color_profile(plane,"prof",CFDataGetBytePtr(icc),(size_t)CFDataGetLength(icc));
    CFRelease(icc);
    if (profile.code!=heif_error_Ok) return encodingError(error,@"Could not store the output ICC profile");
    BOOL alpha=NO;
    for (size_t y=0;y<height;y++) {
        uint8_t *p=rgba+y*(size_t)stride;
        for (size_t x=0;x<width;x++,p+=4) {
            const unsigned a=p[3];
            if (a==255) continue;
            alpha=YES;
            for (unsigned c=0;c<3;c++) p[c]=a ? (uint8_t)MIN(255U,(p[c]*255U+a/2)/a) : 0;
        }
    }
    *hasAlpha=alpha;
    heif_image_set_premultiplied_alpha(plane,0);
    return YES;
}

BOOL K90WriteSDRLayer(CVPixelBufferRef pixels, NSURL *url, NSError **error)
{
    if (!pixels || !url.isFileURL) return encodingError(error,@"Invalid layer or output file");
    CGImageRef input=NULL;
    OSStatus conversion=VTCreateCGImageFromCVPixelBuffer(pixels,NULL,&input);
    if (conversion || !input) return encodingError(error,[NSString stringWithFormat:@"Pixel buffer conversion failed (%d)",(int)conversion]);
    heif_image *plane=NULL;
    heif_context *context=NULL;
    heif_encoder *encoder=NULL;
    heif_encoding_options *options=NULL;
    heif_error status={heif_error_Ok,heif_suberror_Unspecified,"OK"};
    BOOL saved=NO, alpha=NO;
    NSMutableData *data=[NSMutableData data];
    size_t width=CGImageGetWidth(input), height=CGImageGetHeight(input);
    if (!width || !height || width>INT_MAX/4 || height>INT_MAX) { encodingError(error,@"Unsupported layer dimensions"); goto done; }
    status=heif_image_create((int)width,(int)height,heif_colorspace_RGB,heif_chroma_interleaved_RGBA,&plane);
    if (status.code) goto done;
    status=heif_image_add_plane(plane,heif_channel_interleaved,(int)width,(int)height,8);
    if (status.code || !fillPixelPlane(plane,input,&alpha,error)) goto done;
    CGImageRelease(input); input=NULL;
    context=heif_context_alloc(); options=heif_encoding_options_alloc();
    if (!context || !options) { encodingError(error,@"HEIF allocation failed"); goto done; }
    options->save_alpha_channel=alpha;
    status=heif_context_get_encoder_for_format(context,heif_compression_HEVC,&encoder);
    if (status.code) goto done;
    status=heif_encoder_set_lossy_quality(encoder,90);
    if (status.code) goto done;
    status=heif_context_encode_image(context,plane,encoder,options,NULL);
    if (status.code) goto done;
    heif_writer writer={.writer_api_version=1,.write=appendBytes};
    status=heif_context_write(context,&writer,(__bridge void *)data);
    if (!status.code && data.length) saved=[data writeToURL:url options:NSDataWritingAtomic error:error];
    else if (!status.code) encodingError(error,@"HEIF encoder returned no data");
done:
    if (status.code) encodingError(error,[NSString stringWithFormat:@"HEIF encoding failed (%d/%d): %s",status.code,status.subcode,status.message?:"unknown"]);
    if (options) heif_encoding_options_free(options);
    if (encoder) heif_encoder_release(encoder);
    if (context) heif_context_free(context);
    if (plane) heif_image_release(plane);
    if (input) CGImageRelease(input);
    return saved;
}
