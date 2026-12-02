// Image and movie work for guest commands and shared files (see
// GuestImage.h).

#import "GuestImage.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <math.h>

// --- Opening ---

static NSArray<NSString *> *allowed_types(void) {
    return @[@"public.jpeg", @"public.png", @"public.heic", @"public.heif", @"com.compuserve.gif",
            @"org.webmproject.webp", @"public.tiff", @"com.microsoft.bmp"];
}

bool guest_image_type_allowed(CFStringRef type) {
    return type != NULL && [allowed_types() containsObject:(__bridge NSString *) type];
}

static CGImageSourceRef checked(CGImageSourceRef source, enum guest_image_origin origin, NSString **error) {
    if (source == NULL) {
        *error = @"not an image ImageIO can read";
        return NULL;
    }
    CFStringRef type = CGImageSourceGetType(source);
    bool ok = type != NULL && (origin == GUEST_IMAGE_FROM_USER || guest_image_type_allowed(type)) &&
            CGImageSourceGetCount(source) > 0;
    if (!ok) {
        *error = type != NULL ? [NSString stringWithFormat:@"images of type %@ are not opened", type] :
                @"not an image ImageIO can read";
        CFRelease(source);
        return NULL;
    }
    return source;
}

// The hint keeps ImageIO from trying other decoders on guest bytes.
static NSDictionary *open_options(NSString *hint) {
    NSMutableDictionary *options = [@{(__bridge id) kCGImageSourceShouldCache: @NO} mutableCopy];
    if (hint != nil)
        options[(__bridge id) kCGImageSourceTypeIdentifierHint] = hint;
    return options;
}

static NSString *type_for_magic(NSString *mime) {
    NSDictionary *types = @{@"image/png": @"public.png", @"image/jpeg": @"public.jpeg", @"image/gif": @"com.compuserve.gif",
            @"image/tiff": @"public.tiff", @"image/bmp": @"com.microsoft.bmp", @"image/webp": @"org.webmproject.webp",
            @"image/heic": @"public.heic"};
    return mime != nil ? types[mime] : nil;
}

CGImageSourceRef guest_image_open_data(NSData *data, enum guest_image_origin origin, NSString **error) {
    NSString *hint = nil;
    if (origin == GUEST_IMAGE_FROM_GUEST) {
        hint = type_for_magic(guest_image_magic(data.bytes, data.length));
        if (hint == nil) {
            *error = @"not a JPEG, PNG, HEIC, GIF, WebP, TIFF or BMP image";
            return NULL;
        }
    }
    return checked(CGImageSourceCreateWithData((__bridge CFDataRef) data, (__bridge CFDictionaryRef) open_options(hint)),
            origin, error);
}

CGImageSourceRef guest_image_open_file(NSURL *file, enum guest_image_origin origin, NSString **error) {
    if (origin == GUEST_IMAGE_FROM_GUEST) {
        NSData *data = [NSData dataWithContentsOfURL:file options:NSDataReadingMappedIfSafe error:nil];
        if (data == nil) {
            *error = @"cannot be read";
            return NULL;
        }
        return guest_image_open_data(data, origin, error);
    }
    return checked(CGImageSourceCreateWithURL((__bridge CFURLRef) file, (__bridge CFDictionaryRef) open_options(nil)),
            origin, error);
}

// --- One decode at a time ---

static bool (*cancel_check)(void);

void guest_image_set_cancel_check(bool (*check)(void)) {
    cancel_check = check;
}

static dispatch_semaphore_t decode_semaphore(void) {
    static dispatch_semaphore_t semaphore;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        semaphore = dispatch_semaphore_create(1);
    });
    return semaphore;
}

bool guest_image_decode_begin(void) {
    for (;;) {
        if (dispatch_semaphore_wait(decode_semaphore(), dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 10)) == 0)
            return true;
        if (cancel_check != NULL && cancel_check())
            return false;
    }
}

void guest_image_decode_end(void) {
    dispatch_semaphore_signal(decode_semaphore());
}

// --- Converting ---

static CFStringRef image_type_for(enum guest_image_format format) {
    return format == GUEST_IMAGE_PNG ? CFSTR("public.png") : CFSTR("public.jpeg");
}

static bool image_type_writable(CFStringRef type) {
    NSArray *types = CFBridgingRelease(CGImageDestinationCopyTypeIdentifiers());
    return type != NULL && [types containsObject:(__bridge NSString *) type];
}

NSArray<NSString *> *guest_image_removed_tags(void) {
    // IPTC place names (IIM City, Province-State, Country and Sub-location
    // are read as these XMP properties), the IPTC Extension location
    // structures, and the serial numbers and owner names of EXIF and XMP.
    return @[@"photoshop:City", @"photoshop:State", @"photoshop:Country", @"Iptc4xmpCore:Location",
            @"Iptc4xmpCore:CountryCode", @"Iptc4xmpExt:LocationCreated", @"Iptc4xmpExt:LocationShown",
            @"exifEX:BodySerialNumber", @"exifEX:LensSerialNumber", @"exifEX:CameraOwnerName", @"aux:SerialNumber",
            @"aux:LensSerialNumber", @"aux:OwnerName"];
}

static bool has_removed_metadata(CGImageSourceRef source) {
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    if (properties[(__bridge id) kCGImagePropertyGPSDictionary] != nil)
        return true;
    CGImageMetadataRef metadata = CGImageSourceCopyMetadataAtIndex(source, 0, NULL);
    if (metadata == NULL)
        return false;
    __block bool found = false;
    for (NSString *path in guest_image_removed_tags()) {
        CGImageMetadataTagRef tag = CGImageMetadataCopyTagWithPath(metadata, NULL, (__bridge CFStringRef) path);
        if (tag != NULL) {
            found = true;
            CFRelease(tag);
        }
    }
    // GPS in XMP (exif:GPSLatitude and the rest).
    CGImageMetadataEnumerateTagsUsingBlock(metadata, NULL, NULL, ^bool(CFStringRef path, CGImageMetadataTagRef tag) {
        if ([(__bridge NSString *) path rangeOfString:@":GPS"].location != NSNotFound)
            found = true;
        return !found;
    });
    CFRelease(metadata);
    return found;
}

// The file with the same pixels and metadata, less GPS and the removed tags;
// verified by reading the copy back. nil when ImageIO cannot do that for
// this format.
static NSData *lossless_without_location(CGImageSourceRef source, CFStringRef type, NSString **error) {
    NSMutableData *data = [NSMutableData data];
    CGImageMetadataRef existing = CGImageSourceCopyMetadataAtIndex(source, 0, NULL);
    CGMutableImageMetadataRef removal = CGImageMetadataCreateMutable();
    for (NSString *path in guest_image_removed_tags()) {
        CGImageMetadataTagRef tag = existing != NULL ?
                CGImageMetadataCopyTagWithPath(existing, NULL, (__bridge CFStringRef) path) : NULL;
        if (tag != NULL) {
            // With merging, a tag set to kCFNull is removed.
            CGImageMetadataSetValueWithPath(removal, NULL, (__bridge CFStringRef) path, kCFNull);
            CFRelease(tag);
        }
    }
    if (existing != NULL)
        CFRelease(existing);
    CGImageDestinationRef copy = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) data, type, 1, NULL);
    bool copied = copy != NULL && CGImageDestinationCopyImageSource(copy, source, (__bridge CFDictionaryRef) @{
        (__bridge id) kCGImageMetadataShouldExcludeGPS: @YES,
        (__bridge id) kCGImageDestinationMetadata: (__bridge id) removal,
        (__bridge id) kCGImageDestinationMergeMetadata: @YES,
    }, NULL);
    if (copy != NULL)
        CFRelease(copy);
    CFRelease(removal);
    if (copied) {
        CGImageSourceRef check = CGImageSourceCreateWithData((__bridge CFDataRef) data, NULL);
        copied = check != NULL && CGImageSourceGetCount(check) == CGImageSourceGetCount(source) &&
                !has_removed_metadata(check);
        if (check != NULL)
            CFRelease(check);
    }
    if (!copied) {
        *error = [NSString stringWithFormat:@"the location cannot be removed from %@ files without re-encoding them",
                (__bridge NSString *) type];
        return nil;
    }
    return data;
}

// An opaque copy on white, for JPEG.
static CGImageRef flattened(CGImageRef image) {
    CGImageAlphaInfo alpha = CGImageGetAlphaInfo(image);
    if (alpha == kCGImageAlphaNone || alpha == kCGImageAlphaNoneSkipLast || alpha == kCGImageAlphaNoneSkipFirst)
        return CGImageRetain(image);
    size_t width = CGImageGetWidth(image), height = CGImageGetHeight(image);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(NULL, width, height, 8, 0, space,
            (CGBitmapInfo) kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(space);
    if (context == NULL)
        return CGImageRetain(image);
    CGContextSetRGBFillColor(context, 1, 1, 1, 1);
    CGContextFillRect(context, CGRectMake(0, 0, width, height));
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
    CGImageRef result = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return result != NULL ? result : CGImageRetain(image);
}

NSData *guest_image_process(CGImageSourceRef source, const struct guest_image_options *options,
        enum guest_image_format *written, NSString **error) {
    *written = GUEST_IMAGE_KEEP;
    CFStringRef type = CGImageSourceGetType(source);
    size_t frames = CGImageSourceGetCount(source);
    if (type == NULL || frames == 0) {
        *error = @"not an image ImageIO can read";
        return nil;
    }
    bool strip_only = options->format == GUEST_IMAGE_KEEP && options->max_edge == 0;
    if (strip_only) {
        // Only the metadata changes, for any number of frames; a file
        // without any of the removed metadata is left as it is.
        if (!options->strip_location || !has_removed_metadata(source))
            return nil;
        if (!guest_image_decode_begin()) {
            *error = @"cancelled";
            return nil;
        }
        NSData *data = lossless_without_location(source, type, error);
        guest_image_decode_end();
        return data;
    }
    if (frames > 1) {
        *error = [NSString stringWithFormat:@"has %zu frames; only single images are converted", frames];
        return nil;
    }
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    double width = [properties[(__bridge id) kCGImagePropertyPixelWidth] doubleValue];
    double height = [properties[(__bridge id) kCGImagePropertyPixelHeight] doubleValue];
    if (!(width > 0 && height > 0)) {
        *error = @"the image has no size";
        return nil;
    }
    bool resize = options->max_edge > 0 && MAX(width, height) > options->max_edge;
    if (options->format == GUEST_IMAGE_KEEP && !resize) {
        // Already small enough: as if only the location were asked for.
        struct guest_image_options strip = {GUEST_IMAGE_KEEP, 0, options->strip_location};
        return guest_image_process(source, &strip, written, error);
    }
    if (width * height > GUEST_IMAGE_DECODE_PIXEL_LIMIT) {
        *error = [NSString stringWithFormat:@"%.0f x %.0f pixels is more than Termios decodes (%.0f MP)", width, height,
                GUEST_IMAGE_DECODE_PIXEL_LIMIT / 1e6];
        return nil;
    }
    CFStringRef target = options->format != GUEST_IMAGE_KEEP ? image_type_for(options->format) : type;
    enum guest_image_format format = options->format;
    if (!image_type_writable(target)) {
        target = image_type_for(GUEST_IMAGE_JPEG);
        format = GUEST_IMAGE_JPEG;
    }
    bool jpeg = CFEqual(target, CFSTR("public.jpeg"));
    double out_width, out_height;
    guest_image_scaled_size(width, height, options->max_edge, &out_width, &out_height);
    double edge = MAX(out_width, out_height);
    if (out_width * out_height > GUEST_IMAGE_OUTPUT_PIXEL_LIMIT)
        edge = floor(edge * sqrt(GUEST_IMAGE_OUTPUT_PIXEL_LIMIT / (out_width * out_height)));
    if (!guest_image_decode_begin()) {
        *error = @"cancelled";
        return nil;
    }
    NSMutableData *data = [NSMutableData data];
    bool ok = false;
    @autoreleasepool {
        // The thumbnail API applies the orientation (the pixels come out
        // upright) and decodes straight to the requested size.
        CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef) @{
            (__bridge id) kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge id) kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge id) kCGImageSourceShouldCacheImmediately: @YES,
            (__bridge id) kCGImageSourceThumbnailMaxPixelSize: @(edge),
        });
        if (image != NULL && jpeg) {
            CGImageRef opaque = flattened(image);
            CGImageRelease(image);
            image = opaque;
        }
        if (image != NULL) {
            NSMutableDictionary *metadata = [guest_image_safe_properties(properties, !options->strip_location)
                    mutableCopy];
            if (!CFEqual(target, CFSTR("public.png")))
                metadata[(__bridge id) kCGImageDestinationLossyCompressionQuality] = @(GUEST_IMAGE_QUALITY);
            CGImageDestinationRef destination = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) data,
                    target, 1, NULL);
            if (destination != NULL) {
                CGImageDestinationAddImage(destination, image, (__bridge CFDictionaryRef) metadata);
                ok = CGImageDestinationFinalize(destination);
                CFRelease(destination);
            }
            CGImageRelease(image);
        }
    }
    guest_image_decode_end();
    if (!ok) {
        *error = @"the image could not be converted";
        return nil;
    }
    *written = format;
    return data;
}

NSData *guest_image_process_file(NSURL *file, const struct guest_image_options *options,
        enum guest_image_format *written, NSString **error) {
    *written = GUEST_IMAGE_KEEP;
    CGImageSourceRef source = guest_image_open_file(file, GUEST_IMAGE_FROM_USER, error);
    if (source == NULL)
        return nil;
    NSData *data = guest_image_process(source, options, written, error);
    CFRelease(source);
    return data;
}

// --- Kinds of files ---

bool guest_image_is_still(NSURL *file) {
    UTType *type = file.pathExtension.length > 0 ? [UTType typeWithFilenameExtension:file.pathExtension] : nil;
    if (type != nil && [type conformsToType:UTTypeImage])
        return true;
    if (type != nil && ![type conformsToType:UTTypeData])
        return false;
    NSFileHandle *handle = [NSFileHandle fileHandleForReadingFromURL:file error:nil];
    NSData *head = [handle readDataOfLength:16];
    [handle closeFile];
    return head != nil && guest_image_magic(head.bytes, head.length) != nil;
}

bool guest_media_is_movie(NSURL *file) {
    UTType *type = file.pathExtension.length > 0 ? [UTType typeWithFilenameExtension:file.pathExtension] : nil;
    return type != nil && [type conformsToType:UTTypeMovie];
}

// The completion-handler forms of AVAssetExportSession are deprecated from
// iOS 18 but are the ones available on every supported version.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
bool guest_movie_strip_location(NSURL *input, NSURL *output, NSString **error) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:input options:nil];
    AVAssetExportSession *session = [[AVAssetExportSession alloc] initWithAsset:asset
                                                                     presetName:AVAssetExportPresetPassthrough];
    NSString *fileType = nil;
    NSString *extension = input.pathExtension.lowercaseString;
    if ([extension isEqualToString:@"mp4"])
        fileType = AVFileTypeMPEG4;
    else if ([extension isEqualToString:@"m4v"])
        fileType = AVFileTypeAppleM4V;
    else if ([extension isEqualToString:@"mov"] || [extension isEqualToString:@"qt"])
        fileType = AVFileTypeQuickTimeMovie;
    if (session == nil || fileType == nil || ![session.supportedFileTypes containsObject:fileType]) {
        *error = @"this kind of movie cannot be copied without re-encoding";
        return false;
    }
    session.outputURL = output;
    session.outputFileType = fileType;
    // Removes location and other identifying metadata; keeps what playback
    // needs.
    session.metadataItemFilter = [AVMetadataItemFilter metadataItemFilterForSharing];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [session exportAsynchronouslyWithCompletionHandler:^{
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (session.status != AVAssetExportSessionStatusCompleted) {
        *error = session.error.localizedDescription ?: @"the movie could not be copied";
        return false;
    }
    return true;
}
#pragma clang diagnostic pop

#endif
