// Image and movie work for guest commands and shared files (see
// GuestImage.h).

#import "GuestImage.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreGraphics/CoreGraphics.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <math.h>
#include <pthread.h>
#include <sys/time.h>
#include <time.h>

// --- Opening ---

static NSArray<NSString *> *allowed_types(void) {
    return @[@"public.jpeg", @"public.png", @"public.heic", @"public.heif", @"com.compuserve.gif",
            @"org.webmproject.webp"];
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
            @"image/webp": @"org.webmproject.webp", @"image/heic": @"public.heic"};
    return mime != nil ? types[mime] : nil;
}

CGImageSourceRef guest_image_open_data(NSData *data, enum guest_image_origin origin, NSString **error) {
    NSString *hint = nil;
    if (origin == GUEST_IMAGE_FROM_GUEST) {
        hint = type_for_magic(guest_image_magic(data.bytes, data.length));
        if (hint == nil) {
            *error = @"not a JPEG, PNG, HEIC, GIF or WebP image";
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

// --- The slots ---

static bool (*cancel_check)(void);
static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t slot_changed = PTHREAD_COND_INITIALIZER;
static struct guest_image_queue slots[2];

void guest_image_set_cancel_check(bool (*check)(void)) {
    cancel_check = check;
}

enum guest_image_slot guest_image_slot_take(enum guest_image_work work, double seconds) {
    struct guest_image_queue *queue = &slots[work];
    unsigned long ticket;
    pthread_mutex_lock(&slot_lock);
    if (!guest_image_queue_join(queue, work == GUEST_IMAGE_WORK_GUEST ? GUEST_IMAGE_GUEST_WAITERS :
            GUEST_IMAGE_USER_WAITERS, &ticket)) {
        pthread_mutex_unlock(&slot_lock);
        return GUEST_IMAGE_SLOT_BUSY;
    }
    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);
    enum guest_image_slot result = GUEST_IMAGE_SLOT_TAKEN;
    while (!guest_image_queue_take(queue, ticket)) {
        struct timeval now;
        gettimeofday(&now, NULL);
        long long nanoseconds = (long long) now.tv_usec * 1000 + 100000000LL;
        struct timespec until = {now.tv_sec + nanoseconds / 1000000000LL, (long) (nanoseconds % 1000000000LL)};
        pthread_cond_timedwait(&slot_changed, &slot_lock, &until);
        struct timespec current;
        clock_gettime(CLOCK_MONOTONIC, &current);
        double waited = (double) (current.tv_sec - started.tv_sec) + (current.tv_nsec - started.tv_nsec) / 1e9;
        bool cancelled = false;
        if (cancel_check != NULL) {
            pthread_mutex_unlock(&slot_lock);
            cancelled = cancel_check();
            pthread_mutex_lock(&slot_lock);
        }
        if (cancelled || (seconds > 0 && waited >= seconds)) {
            // Another waiter may take the slot now.
            if (guest_image_queue_take(queue, ticket))
                break;
            guest_image_queue_leave(queue, ticket);
            pthread_cond_broadcast(&slot_changed);
            result = cancelled ? GUEST_IMAGE_SLOT_CANCELLED : GUEST_IMAGE_SLOT_TIMEOUT;
            break;
        }
    }
    pthread_mutex_unlock(&slot_lock);
    return result;
}

void guest_image_slot_release(enum guest_image_work work) {
    pthread_mutex_lock(&slot_lock);
    guest_image_queue_release(&slots[work]);
    pthread_cond_broadcast(&slot_changed);
    pthread_mutex_unlock(&slot_lock);
}

const char *guest_image_slot_failure(enum guest_image_slot result) {
    switch (result) {
        case GUEST_IMAGE_SLOT_BUSY: return "too many image jobs are waiting; try again when they are done";
        case GUEST_IMAGE_SLOT_TIMEOUT: return "another image job took too long";
        case GUEST_IMAGE_SLOT_CANCELLED: return "cancelled";
        default: return "";
    }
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

// The first removed item the image still carries, or nil.
static NSString *removed_metadata_left(CGImageSourceRef source) {
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    if (properties[(__bridge id) kCGImagePropertyGPSDictionary] != nil)
        return @"{GPS}";
    CGImageMetadataRef metadata = CGImageSourceCopyMetadataAtIndex(source, 0, NULL);
    if (metadata == NULL)
        return nil;
    __block NSString *found = nil;
    for (NSString *path in guest_image_removed_tags()) {
        CGImageMetadataTagRef tag = CGImageMetadataCopyTagWithPath(metadata, NULL, (__bridge CFStringRef) path);
        if (tag != NULL) {
            found = found ?: path;
            CFRelease(tag);
        }
    }
    // GPS in XMP (exif:GPSLatitude and the rest).
    // GPS anywhere, nested structures included (the IPTC Extension
    // locations carry their own).
    NSDictionary *recursive = @{(__bridge id) kCGImageMetadataEnumerateRecursively: @YES};
    CGImageMetadataEnumerateTagsUsingBlock(metadata, NULL, (__bridge CFDictionaryRef) recursive,
            ^bool(CFStringRef path, CGImageMetadataTagRef tag) {
        if (found == nil && [(__bridge NSString *) path rangeOfString:@":GPS"].location != NSNotFound)
            found = [(__bridge NSString *) path copy];
        return found == nil;
    });
    CFRelease(metadata);
    return found;
}

static bool has_removed_metadata(CGImageSourceRef source) {
    return removed_metadata_left(source) != nil;
}

// One lossless copy: CGImageDestinationCopyImageSource with options, then
// read back. nil, with *left the item still there, when it did not work.
static NSData *copy_and_check(CGImageSourceRef source, CFStringRef type, NSDictionary *options, NSString **left) {
    NSMutableData *data = [NSMutableData data];
    CGImageDestinationRef copy = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) data, type, 1, NULL);
    bool copied = copy != NULL && CGImageDestinationCopyImageSource(copy, source, (__bridge CFDictionaryRef) options,
            NULL);
    if (copy != NULL)
        CFRelease(copy);
    *left = nil;
    if (!copied)
        return nil;
    CGImageSourceRef check = CGImageSourceCreateWithData((__bridge CFDataRef) data, NULL);
    copied = check != NULL && CGImageSourceGetCount(check) == CGImageSourceGetCount(source);
    *left = copied ? removed_metadata_left(check) : @"an unreadable copy";
    if (check != NULL)
        CFRelease(check);
    return copied && *left == nil ? data : nil;
}

// The file with the same pixels and metadata, less GPS and the removed tags,
// checked by reading the copy back. Two ways, as formats differ in what
// ImageIO supports: merging the removals into the existing metadata (keeps
// everything else, maker notes included), then replacing the metadata with
// a copy that lacks them. nil when neither works for this format.
static NSData *lossless_without_location(CGImageSourceRef source, CFStringRef type, NSString **error) {
    CGImageMetadataRef existing = CGImageSourceCopyMetadataAtIndex(source, 0, NULL);
    CGMutableImageMetadataRef removal = CGImageMetadataCreateMutable();
    CGMutableImageMetadataRef reduced = existing != NULL ? CGImageMetadataCreateMutableCopy(existing) :
            CGImageMetadataCreateMutable();
    for (NSString *path in guest_image_removed_tags()) {
        CGImageMetadataTagRef tag = existing != NULL ?
                CGImageMetadataCopyTagWithPath(existing, NULL, (__bridge CFStringRef) path) : NULL;
        if (tag != NULL) {
            // With merging, a tag set to kCFNull is removed.
            CGImageMetadataSetValueWithPath(removal, NULL, (__bridge CFStringRef) path, kCFNull);
            CGImageMetadataRemoveTagWithPath(reduced, NULL, (__bridge CFStringRef) path);
            CFRelease(tag);
        }
    }
    if (existing != NULL) {
        NSMutableArray<NSString *> *gps = [NSMutableArray array];
        CGImageMetadataEnumerateTagsUsingBlock(existing, NULL, NULL, ^bool(CFStringRef path, CGImageMetadataTagRef tag) {
            if ([(__bridge NSString *) path rangeOfString:@":GPS"].location != NSNotFound)
                [gps addObject:[(__bridge NSString *) path copy]];
            return true;
        });
        for (NSString *path in gps)
            CGImageMetadataRemoveTagWithPath(reduced, NULL, (__bridge CFStringRef) path);
        CFRelease(existing);
    }
    NSString *left = nil;
    NSData *data = copy_and_check(source, type, @{
        (__bridge id) kCGImageMetadataShouldExcludeGPS: @YES,
        (__bridge id) kCGImageDestinationMetadata: (__bridge id) removal,
        (__bridge id) kCGImageDestinationMergeMetadata: @YES,
    }, &left);
    if (data == nil)
        data = copy_and_check(source, type, @{
            (__bridge id) kCGImageMetadataShouldExcludeGPS: @YES,
            (__bridge id) kCGImageDestinationMetadata: (__bridge id) reduced,
        }, &left);
    CFRelease(removal);
    CFRelease(reduced);
    if (data == nil)
        *error = left == nil ? [NSString stringWithFormat:@"ImageIO cannot copy %@ files without re-encoding them, so "
                "the location stays", (__bridge NSString *) type] :
                [NSString stringWithFormat:@"%@ cannot be removed from %@ files without re-encoding them, so the file "
                "is left as it is", left, (__bridge NSString *) type];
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
        return lossless_without_location(source, type, error);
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
    if (guest_movie_has_location(output)) {
        [NSFileManager.defaultManager removeItemAtURL:output error:nil];
        *error = @"the copy still carries a location";
        return false;
    }
    return true;
}

static bool location_item(AVMetadataItem *item) {
    NSString *identifier = item.identifier ?: @"";
    NSString *key = [item.key isKindOfClass:NSString.class] ? (NSString *) item.key : @"";
    NSString *all = [NSString stringWithFormat:@"%@ %@", identifier, key].lowercaseString;
    // ISO 6709 locations (QuickTime metadata and user data), the 3GPP
    // location, and the user-data key "\xa9xyz" (shown as %A9xyz).
    return [all containsString:@"location"] || [all containsString:@"iso6709"] || [all containsString:@"xyz"] ||
            [all containsString:@"gps"];
}

static bool items_have_location(NSArray<AVMetadataItem *> *items) {
    for (AVMetadataItem *item in items) {
        if (location_item(item))
            return true;
    }
    return false;
}

bool guest_movie_has_location(NSURL *movie) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:movie options:nil];
    if (items_have_location(asset.metadata))
        return true;
    for (AVMetadataFormat format in asset.availableMetadataFormats) {
        if (items_have_location([asset metadataForFormat:format]))
            return true;
    }
    for (AVAssetTrack *track in asset.tracks) {
        if (items_have_location(track.metadata))
            return true;
        for (AVMetadataFormat format in track.availableMetadataFormats) {
            if (items_have_location([track metadataForFormat:format]))
                return true;
        }
        // Timed metadata (a location track, as some cameras write).
        if ([track.mediaType isEqualToString:AVMediaTypeMetadata]) {
            for (id description in track.formatDescriptions) {
                NSArray *identifiers = (__bridge NSArray *) CMMetadataFormatDescriptionGetIdentifiers(
                        (__bridge CMMetadataFormatDescriptionRef) description);
                for (NSString *identifier in identifiers) {
                    NSString *lower = identifier.lowercaseString;
                    if ([lower containsString:@"location"] || [lower containsString:@"iso6709"] ||
                            [lower containsString:@"gps"])
                        return true;
                }
            }
        }
    }
    return false;
}
#pragma clang diagnostic pop

#endif
