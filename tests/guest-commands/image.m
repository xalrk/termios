// Tests for app/GuestImage.m with the real ImageIO and AVFoundation of
// macOS, which share their image and movie code with iOS: what removing the
// location keeps and removes for each format, conversions, the checks on
// guest-supplied bytes, the pixel limit and the image slots. Built and
// run on a Mac by .github/workflows/guest-commands-tests.yml:
//   clang -fobjc-arc -DGUEST_ARM64=1 -Iapp app/GuestImage.m app/GuestPure.m app/GuestPolicyCore.c \
//       tests/guest-commands/image.m -framework Foundation -framework ImageIO -framework CoreGraphics \
//       -framework UniformTypeIdentifiers -framework AVFoundation -framework CoreMedia -framework CoreVideo \
//       -o image && ./image

#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#include <stdio.h>
#include <unistd.h>
#import <CoreMedia/CoreMedia.h>
#import "GuestImage.h"

static int failures, checks;

static void check(bool ok, const char *name) {
    checks++;
    if (!ok)
        failures++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
}

static void note(const char *text) {
    printf("NOTE %s\n", text);
}

// A width x height test image: a gradient, and with alpha a transparent
// left half.
static CGImageRef make_image(size_t width, size_t height, bool alpha) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(NULL, width, height, 8, 0, space,
            (CGBitmapInfo) (alpha ? kCGImageAlphaPremultipliedLast : kCGImageAlphaNoneSkipLast));
    CGColorSpaceRelease(space);
    for (size_t x = 0; x < width; x += 4) {
        CGContextSetRGBFillColor(context, (double) x / width, 0.4, 0.8, 1);
        CGContextFillRect(context, CGRectMake(x, 0, 4, height));
    }
    if (alpha)
        CGContextClearRect(context, CGRectMake(0, 0, width / 2, height));
    CGImageRef image = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return image;
}

// Location, place names, serial numbers and the owner, as a camera or a
// photo app writes them.
static NSDictionary *identifying_properties(int orientation) {
    return @{
        (id) kCGImagePropertyOrientation: @(orientation),
        (id) kCGImagePropertyGPSDictionary: @{(id) kCGImagePropertyGPSLatitude: @48.1, (id) kCGImagePropertyGPSLatitudeRef: @"N",
                (id) kCGImagePropertyGPSLongitude: @11.5, (id) kCGImagePropertyGPSLongitudeRef: @"E"},
        (id) kCGImagePropertyExifDictionary: @{(id) kCGImagePropertyExifDateTimeOriginal: @"2026:01:02 03:04:05",
                (id) kCGImagePropertyExifBodySerialNumber: @"BODY123", (id) kCGImagePropertyExifCameraOwnerName: @"Owner Name",
                (id) kCGImagePropertyExifLensSerialNumber: @"LENS456"},
        (id) kCGImagePropertyIPTCDictionary: @{(id) kCGImagePropertyIPTCCity: @"Munich",
                (id) kCGImagePropertyIPTCCountryPrimaryLocationName: @"Germany",
                (id) kCGImagePropertyIPTCSubLocation: @"Marienplatz", (id) kCGImagePropertyIPTCKeywords: @[@"kept"]},
        (id) kCGImagePropertyTIFFDictionary: @{(id) kCGImagePropertyTIFFMake: @"Maker", (id) kCGImagePropertyTIFFOrientation: @(orientation)},
    };
}

static NSData *encode(CGImageRef image, CFStringRef type, NSDictionary *properties) {
    NSMutableData *data = [NSMutableData data];
    CGImageDestinationRef destination = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) data, type, 1, NULL);
    if (destination == NULL)
        return nil;
    CGImageDestinationAddImage(destination, image, (__bridge CFDictionaryRef) properties);
    bool ok = CGImageDestinationFinalize(destination);
    CFRelease(destination);
    return ok ? data : nil;
}

static NSDictionary *properties_of(NSData *data) {
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef) data, NULL);
    if (source == NULL)
        return nil;
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    CFRelease(source);
    return properties;
}

static NSString *type_of(NSData *data) {
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef) data, NULL);
    NSString *type = source != NULL ? [(__bridge NSString *) CGImageSourceGetType(source) copy] : nil;
    if (source != NULL)
        CFRelease(source);
    return type;
}

static bool has_identifying(NSDictionary *p) {
    NSDictionary *exif = p[(id) kCGImagePropertyExifDictionary], *iptc = p[(id) kCGImagePropertyIPTCDictionary];
    return p[(id) kCGImagePropertyGPSDictionary] != nil || exif[(id) kCGImagePropertyExifBodySerialNumber] != nil ||
            exif[(id) kCGImagePropertyExifCameraOwnerName] != nil || exif[(id) kCGImagePropertyExifLensSerialNumber] != nil ||
            iptc[(id) kCGImagePropertyIPTCCity] != nil || iptc[(id) kCGImagePropertyIPTCCountryPrimaryLocationName] != nil ||
            iptc[(id) kCGImagePropertyIPTCSubLocation] != nil;
}

static NSData *process(NSData *input, enum guest_image_origin origin, struct guest_image_options options,
        enum guest_image_format *written, NSString **error) {
    CGImageSourceRef source = guest_image_open_data(input, origin, error);
    if (source == NULL)
        return nil;
    NSData *out = guest_image_process(source, &options, written, error);
    CFRelease(source);
    return out;
}

// --- Removing the location without re-encoding ---

static void test_strip(CFStringRef type, const char *label, bool must_work) {
    char name[160];
    CGImageRef image = make_image(64, 48, false);
    NSData *original = encode(image, type, identifying_properties(6));
    CGImageRelease(image);
    if (original == nil) {
        snprintf(name, sizeof(name), "%s: this Mac cannot write the format; not tested", label);
        note(name);
        return;
    }
    NSDictionary *before = properties_of(original);
    struct guest_image_options strip = {GUEST_IMAGE_KEEP, 0, true};
    enum guest_image_format written;
    NSString *error = nil;
    NSData *out = process(original, GUEST_IMAGE_FROM_USER, strip, &written, &error);
    if (out == nil) {
        snprintf(name, sizeof(name), "%s: refused without re-encoding (%s)%s", label, error.UTF8String ?: "no error",
                has_identifying(before) ? "" : "; the source kept no identifying metadata");
        if (must_work)
            check(false, name);
        else
            note(name);
        // Never a re-encoded file instead.
        check(error != nil || !has_identifying(before), "strip: a refusal says why");
        return;
    }
    NSDictionary *after = properties_of(out);
    snprintf(name, sizeof(name), "%s: location, place names, serials and owner removed losslessly", label);
    check(!has_identifying(after) && [type_of(out) isEqualToString:(__bridge NSString *) type] && written == GUEST_IMAGE_KEEP,
            name);
    snprintf(name, sizeof(name), "%s: size, orientation and capture time unchanged", label);
    check([after[(id) kCGImagePropertyPixelWidth] isEqual:before[(id) kCGImagePropertyPixelWidth]] &&
            [after[(id) kCGImagePropertyOrientation] isEqual:before[(id) kCGImagePropertyOrientation]] &&
            [after[(id) kCGImagePropertyExifDictionary][(id) kCGImagePropertyExifDateTimeOriginal]
                    isEqual:before[(id) kCGImagePropertyExifDictionary][(id) kCGImagePropertyExifDateTimeOriginal]],
            name);
    // Lossless: the same decoded pixels.
    CGImageSourceRef a = CGImageSourceCreateWithData((__bridge CFDataRef) original, NULL);
    CGImageSourceRef b = CGImageSourceCreateWithData((__bridge CFDataRef) out, NULL);
    CGImageRef ia = CGImageSourceCreateImageAtIndex(a, 0, NULL), ib = CGImageSourceCreateImageAtIndex(b, 0, NULL);
    CFDataRef pa = CGDataProviderCopyData(CGImageGetDataProvider(ia)), pb = CGDataProviderCopyData(CGImageGetDataProvider(ib));
    snprintf(name, sizeof(name), "%s: pixels not re-encoded", label);
    check(pa != NULL && pb != NULL && CFEqual(pa, pb), name);
    CFRelease(pa);
    CFRelease(pb);
    CGImageRelease(ia);
    CGImageRelease(ib);
    CFRelease(a);
    CFRelease(b);
}

static void test_strip_formats(void) {
    test_strip(CFSTR("public.jpeg"), "JPEG", true);
    test_strip(CFSTR("public.png"), "PNG", false);
    test_strip(CFSTR("public.tiff"), "TIFF", false);
    test_strip(CFSTR("public.heic"), "HEIC", true);
    // Nothing to remove: nothing is done, and nothing is reported.
    CGImageRef image = make_image(32, 32, false);
    NSData *plain = encode(image, CFSTR("public.jpeg"), @{});
    CGImageRelease(image);
    enum guest_image_format written;
    NSString *error = nil;
    struct guest_image_options strip = {GUEST_IMAGE_KEEP, 0, true};
    check(process(plain, GUEST_IMAGE_FROM_USER, strip, &written, &error) == nil && error == nil,
            "strip: a file without identifying metadata is left as it is");
    // An animated GIF: several frames, no location; left alone.
    NSMutableData *gif = [NSMutableData data];
    CGImageDestinationRef destination = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) gif,
            CFSTR("com.compuserve.gif"), 2, NULL);
    CGImageRef frame = make_image(16, 16, false);
    CGImageDestinationAddImage(destination, frame, NULL);
    CGImageDestinationAddImage(destination, frame, NULL);
    CGImageDestinationFinalize(destination);
    CFRelease(destination);
    CGImageRelease(frame);
    error = nil;
    check(process(gif, GUEST_IMAGE_FROM_USER, strip, &written, &error) == nil && error == nil,
            "strip: an animated GIF without location is left as it is, without a notice");
}

// --- Conversions ---

static void test_convert(void) {
    CGImageRef image = make_image(400, 300, false);
    NSData *jpeg = encode(image, CFSTR("public.jpeg"), identifying_properties(6));
    CGImageRelease(image);
    enum guest_image_format written;
    NSString *error = nil;
    struct guest_image_options png = {GUEST_IMAGE_PNG, 100, true};
    NSData *out = process(jpeg, GUEST_IMAGE_FROM_GUEST, png, &written, &error);
    NSDictionary *p = properties_of(out);
    // Orientation 6 is a quarter turn: 400 x 300 stored is 300 x 400 upright.
    check(out != nil && written == GUEST_IMAGE_PNG && [type_of(out) isEqualToString:@"public.png"] &&
            [p[(id) kCGImagePropertyPixelWidth] intValue] == 75 && [p[(id) kCGImagePropertyPixelHeight] intValue] == 100,
            "convert: PNG, upright, scaled to the longer edge");
    check(!has_identifying(p) && ([p[(id) kCGImagePropertyOrientation] intValue] <= 1),
            "convert: no location, serials or owner; orientation applied");

    CGImageRef transparent = make_image(20, 20, true);
    NSData *alpha = encode(transparent, CFSTR("public.png"), @{});
    CGImageRelease(transparent);
    struct guest_image_options to_jpeg = {GUEST_IMAGE_JPEG, 0, false};
    out = process(alpha, GUEST_IMAGE_FROM_GUEST, to_jpeg, &written, &error);
    CGImageSourceRef source = out != nil ? CGImageSourceCreateWithData((__bridge CFDataRef) out, NULL) : NULL;
    CGImageRef decoded = source != NULL ? CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
    unsigned char pixel[4] = {0};
    if (decoded != NULL) {
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef context = CGBitmapContextCreate(pixel, 1, 1, 8, 4, space, (CGBitmapInfo) kCGImageAlphaNoneSkipLast);
        CGContextDrawImage(context, CGRectMake(0, 0, 20, 20), decoded);
        CGContextRelease(context);
        CGColorSpaceRelease(space);
        CGImageRelease(decoded);
    }
    if (source != NULL)
        CFRelease(source);
    check(pixel[0] > 240 && pixel[1] > 240 && pixel[2] > 240, "convert: transparency becomes white in a JPEG");
}

// --- Bytes from a Linux program ---

static void test_guest_bytes(void) {
    NSString *error = nil;
    check(guest_image_open_data([@"%PDF-1.7 not an image" dataUsingEncoding:NSUTF8StringEncoding], GUEST_IMAGE_FROM_GUEST,
            &error) == NULL && error != nil, "guest bytes: a PDF is not opened");
    error = nil;
    check(guest_image_open_data([NSData data], GUEST_IMAGE_FROM_GUEST, &error) == NULL && error != nil,
            "guest bytes: empty input is not opened");
    // A TIFF container that ImageIO reads as another type is refused by type.
    check(guest_image_type_allowed(CFSTR("public.jpeg")) && !guest_image_type_allowed(CFSTR("com.adobe.raw-image")) &&
            !guest_image_type_allowed(CFSTR("public.tiff")) && !guest_image_type_allowed(CFSTR("com.microsoft.bmp")) &&
            !guest_image_type_allowed(CFSTR("com.adobe.photoshop-image")) && !guest_image_type_allowed(NULL),
            "guest bytes: only the listed types");
    // 9000 x 8000 (72 MP), one flat grey: a small PNG that would take
    // hundreds of MB to decode. Refused before decoding.
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGContextRef context = CGBitmapContextCreate(NULL, 9000, 8000, 8, 0, gray, (CGBitmapInfo) kCGImageAlphaNone);
    CGColorSpaceRelease(gray);
    CGContextSetGrayFillColor(context, 0.5, 1);
    CGContextFillRect(context, CGRectMake(0, 0, 9000, 8000));
    CGImageRef flat = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    NSData *huge = encode(flat, CFSTR("public.png"), @{});
    CGImageRelease(flat);
    error = nil;
    CGImageSourceRef source = huge != nil ? guest_image_open_data(huge, GUEST_IMAGE_FROM_GUEST, &error) : NULL;
    struct guest_image_options png = {GUEST_IMAGE_PNG, 0, false};
    enum guest_image_format written;
    NSData *out = source != NULL ? guest_image_process(source, &png, &written, &error) : nil;
    if (source != NULL)
        CFRelease(source);
    check(source != NULL && out == nil && [error containsString:@"more than Termios decodes"],
            "guest bytes: a 72 MP image is opened but not decoded");
}

// --- The image slots ---

static void test_slots(void) {
    check(guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 0) == GUEST_IMAGE_SLOT_TAKEN, "slots: the guest slot is free");
    // The user's own work never waits for guest work.
    check(guest_image_slot_take(GUEST_IMAGE_WORK_USER, 0.5) == GUEST_IMAGE_SLOT_TAKEN,
            "slots: the user slot is separate");
    guest_image_slot_release(GUEST_IMAGE_WORK_USER);
    check(guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 0.3) == GUEST_IMAGE_SLOT_TIMEOUT,
            "slots: a guest waiter gives up after its time");
    // Fill the line; the next caller is refused at once.
    __block int granted = 0;
    dispatch_group_t group = dispatch_group_create();
    for (int i = 0; i < GUEST_IMAGE_GUEST_WAITERS; i++) {
        dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            if (guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 10) == GUEST_IMAGE_SLOT_TAKEN) {
                @synchronized (group) {
                    granted++;
                }
                guest_image_slot_release(GUEST_IMAGE_WORK_GUEST);
            }
        });
    }
    usleep(300000);
    check(guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 5) == GUEST_IMAGE_SLOT_BUSY,
            "slots: more guest waiters than the limit are refused");
    check(granted == 0, "slots: waiters wait while the slot is held");
    guest_image_slot_release(GUEST_IMAGE_WORK_GUEST);
    dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    check(granted == GUEST_IMAGE_GUEST_WAITERS, "slots: every waiter in line gets its turn");
}

// --- Movies ---

static NSURL *make_movie(NSURL *url) {
    AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeQuickTimeMovie error:nil];
    AVMutableMetadataItem *location = [AVMutableMetadataItem metadataItem];
    location.identifier = AVMetadataIdentifierQuickTimeMetadataLocationISO6709;
    location.value = @"+48.1000+011.5000/";
    location.dataType = (__bridge NSString *) kCMMetadataBaseDataType_UTF8;
    writer.metadata = @[location];
    AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
        AVVideoCodecKey: AVVideoCodecTypeH264, AVVideoWidthKey: @64, AVVideoHeightKey: @64,
    }];
    AVAssetWriterInputPixelBufferAdaptor *adaptor = [AVAssetWriterInputPixelBufferAdaptor
            assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input sourcePixelBufferAttributes:@{
        (id) kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id) kCVPixelBufferWidthKey: @64,
        (id) kCVPixelBufferHeightKey: @64}];
    [writer addInput:input];
    if (![writer startWriting])
        return nil;
    [writer startSessionAtSourceTime:kCMTimeZero];
    for (int i = 0; i < 10; i++) {
        while (!input.readyForMoreMediaData)
            usleep(1000);
        CVPixelBufferRef buffer = NULL;
        CVPixelBufferPoolCreatePixelBuffer(NULL, adaptor.pixelBufferPool, &buffer);
        if (buffer == NULL)
            return nil;
        CVPixelBufferLockBaseAddress(buffer, 0);
        memset(CVPixelBufferGetBaseAddress(buffer), i * 20, CVPixelBufferGetDataSize(buffer));
        CVPixelBufferUnlockBaseAddress(buffer, 0);
        [adaptor appendPixelBuffer:buffer withPresentationTime:CMTimeMake(i, 10)];
        CVPixelBufferRelease(buffer);
    }
    [input markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return writer.status == AVAssetWriterStatusCompleted ? url : nil;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static bool movie_has_location(NSURL *url) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    for (AVMetadataItem *item in asset.metadata) {
        if ([item.identifier isEqualToString:AVMetadataIdentifierQuickTimeMetadataLocationISO6709] ||
                [item.identifier isEqualToString:AVMetadataIdentifierQuickTimeUserDataLocationISO6709])
            return true;
    }
    return false;
}
#pragma clang diagnostic pop

static void test_movie(void) {
    NSURL *folder = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    [NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:nil];
    NSURL *movie = make_movie([folder URLByAppendingPathComponent:@"clip.mov"]);
    if (movie == nil) {
        note("this Mac cannot write a test movie; movies not tested");
    } else {
        check(movie_has_location(movie) && guest_movie_has_location(movie), "movie: the test movie has a location");
        NSURL *out = [folder URLByAppendingPathComponent:@"clean.mov"];
        NSString *error = nil;
        bool ok = guest_movie_strip_location(movie, out, &error);
        check(ok && !movie_has_location(out) && !guest_movie_has_location(out),
                "movie: copied without its location, checked by reading it back");
        check(guest_media_is_movie(movie) && !guest_media_is_movie([NSURL fileURLWithPath:@"/x/a.jpg"]),
                "movie: recognised by extension");
    }
    [NSFileManager.defaultManager removeItemAtURL:folder error:nil];
}

static void test_kinds(void) {
    NSURL *folder = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    [NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:nil];
    CGImageRef image = make_image(8, 8, false);
    NSData *jpeg = encode(image, CFSTR("public.jpeg"), @{});
    CGImageRelease(image);
    NSURL *named = [folder URLByAppendingPathComponent:@"photo.jpg"], *bare = [folder URLByAppendingPathComponent:@"photo"],
          *text = [folder URLByAppendingPathComponent:@"notes"];
    [jpeg writeToURL:named atomically:NO];
    [jpeg writeToURL:bare atomically:NO];
    [@"hello" writeToURL:text atomically:NO encoding:NSUTF8StringEncoding error:nil];
    check(guest_image_is_still(named) && guest_image_is_still(bare) && !guest_image_is_still(text),
            "kinds: an image without an extension is found by its first bytes");
    [NSFileManager.defaultManager removeItemAtURL:folder error:nil];
}

int main(void) {
    @autoreleasepool {
        test_strip_formats();
        test_convert();
        test_guest_bytes();
        test_slots();
        test_kinds();
        test_movie();
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
