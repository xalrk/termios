// Guest commands for media: picking photos, the camera, contacts, document
// scanning, and on-device text and barcode recognition of image files.
// Pickers run out of process and return only what the user chooses, so they
// need no library or contacts permission; the camera asks for camera access.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <PhotosUI/PhotosUI.h>
#import <ContactsUI/ContactsUI.h>
#import <Vision/Vision.h>
#import <VisionKit/VisionKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <AVFoundation/AVFoundation.h>
#import <ImageIO/ImageIO.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

#define MEDIA_IMAGE_LIMIT ((size_t) 64 << 20)
#define MEDIA_PICK_LIMIT 50
// Larger images are decoded scaled down to this many pixels.
#define MEDIA_PIXEL_LIMIT 50e6
// Scanned pages are laid out this many points wide (US Letter and A4 are close).
#define MEDIA_PAGE_WIDTH 612.0

// Each command's delegate is kept alive by the command itself, which holds it
// until its UI has finished or timed out.

// Checked before any UI, so a photo or scan is never taken only to fail on
// its file name afterwards.
static bool output_directory_exists(const char *path) {
    NSString *parent = guest_string(path).stringByDeletingLastPathComponent;
    return guest_is_directory(parent.length > 0 ? parent.UTF8String : ".");
}

static NSString *join_path(const char *directory, NSString *name) {
    NSString *base = guest_string(directory);
    return [base hasSuffix:@"/"] ? [base stringByAppendingString:name] : [NSString stringWithFormat:@"%@/%@", base, name];
}

// A name not yet used in the guest directory.
static NSString *unique_name(const char *directory, NSString *name) {
    NSString *stem = name.stringByDeletingPathExtension, *extension = name.pathExtension;
    NSString *candidate = name;
    for (int i = 2; i < 1000; i++) {
        if (!guest_exists(join_path(directory, candidate).UTF8String))
            return candidate;
        candidate = extension.length > 0 ? [NSString stringWithFormat:@"%@-%d.%@", stem, i, extension] :
                [NSString stringWithFormat:@"%@-%d", stem, i];
    }
    return [NSString stringWithFormat:@"%@-%@", NSUUID.UUID.UUIDString, name];
}

// --- Image conversion (termios pick, termios convert-image, shared photos) ---

static CFStringRef image_type_for(enum guest_image_format format) {
    return format == GUEST_IMAGE_PNG ? (__bridge CFStringRef) UTTypePNG.identifier :
            (__bridge CFStringRef) UTTypeJPEG.identifier;
}

static bool image_type_writable(CFStringRef type) {
    NSArray *types = CFBridgingRelease(CGImageDestinationCopyTypeIdentifiers());
    return type != NULL && [types containsObject:(__bridge NSString *) type];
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
    bool reencode = options->format != GUEST_IMAGE_KEEP || resize;
    NSMutableData *data = [NSMutableData data];
    if (!reencode) {
        if (!options->strip_location)
            return nil;  // nothing to do
        // Without a conversion the pixels and the rest of the metadata stay
        // as they are; only GPS (in Exif and XMP) goes.
        CGImageDestinationRef copy = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) data, type, 1, NULL);
        bool copied = copy != NULL && CGImageDestinationCopyImageSource(copy, source, (__bridge CFDictionaryRef) @{
            (__bridge id) kCGImageMetadataShouldExcludeGPS: @YES,
        }, NULL);
        if (copy != NULL)
            CFRelease(copy);
        if (copied)
            return data;
        // Formats ImageIO cannot copy losslessly are written again below.
        [data setLength:0];
    }
    CFStringRef target = options->format != GUEST_IMAGE_KEEP ? image_type_for(options->format) : type;
    enum guest_image_format format = options->format;
    if (!image_type_writable(target)) {
        target = image_type_for(GUEST_IMAGE_JPEG);
        format = GUEST_IMAGE_JPEG;
    }
    double out_width, out_height;
    guest_image_scaled_size(width, height, options->max_edge, &out_width, &out_height);
    double edge = MAX(out_width, out_height);
    if (out_width * out_height > MEDIA_PIXEL_LIMIT)
        edge = floor(edge * sqrt(MEDIA_PIXEL_LIMIT / (out_width * out_height)));
    // The thumbnail API applies the orientation (the pixels come out
    // upright) and decodes straight to the requested size.
    CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef) @{
        (__bridge id) kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (__bridge id) kCGImageSourceCreateThumbnailWithTransform: @YES,
        (__bridge id) kCGImageSourceShouldCacheImmediately: @YES,
        (__bridge id) kCGImageSourceThumbnailMaxPixelSize: @(edge),
    });
    if (image == NULL) {
        *error = @"the image could not be decoded";
        return nil;
    }
    NSMutableDictionary *metadata = [guest_image_safe_properties(properties, !options->strip_location) mutableCopy];
    if (!CFEqual(target, (__bridge CFStringRef) UTTypePNG.identifier))
        metadata[(__bridge id) kCGImageDestinationLossyCompressionQuality] = @(GUEST_IMAGE_QUALITY);
    CGImageDestinationRef destination = CGImageDestinationCreateWithData((__bridge CFMutableDataRef) data, target, 1,
            NULL);
    bool ok = destination != NULL;
    if (ok) {
        CGImageDestinationAddImage(destination, image, (__bridge CFDictionaryRef) metadata);
        ok = CGImageDestinationFinalize(destination);
        CFRelease(destination);
    }
    CGImageRelease(image);
    if (!ok) {
        *error = @"the image could not be written";
        return nil;
    }
    *written = format;
    return data;
}

NSData *guest_image_process_file(NSURL *file, const struct guest_image_options *options,
        enum guest_image_format *written, NSString **error) {
    CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef) file, (__bridge CFDictionaryRef) @{
        (__bridge id) kCGImageSourceShouldCache: @NO,
    });
    if (source == NULL) {
        *written = GUEST_IMAGE_KEEP;
        *error = @"not an image ImageIO can read";
        return nil;
    }
    NSData *data = guest_image_process(source, options, written, error);
    CFRelease(source);
    return data;
}

bool guest_image_is_still(NSURL *file) {
    UTType *type = [UTType typeWithFilenameExtension:file.pathExtension];
    return type != nil && [type conformsToType:UTTypeImage];
}

// --- termios pick ---

API_AVAILABLE(ios(14.0))
@interface TermiosPickerDelegate : NSObject <PHPickerViewControllerDelegate>
@property (copy) void (^finish)(int);
@property NSMutableArray<NSURL *> *files;
@property NSString *directory;
@property (atomic) NSUInteger selected;
@property (atomic) NSUInteger failed;
@end

@implementation TermiosPickerDelegate

- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
    [picker.presentingViewController dismissViewControllerAnimated:YES completion:nil];
    if (results.count == 0) {
        self.finish(1);
        return;
    }
    // The provider's file only exists during the callback; copy it out.
    self.selected = results.count;
    dispatch_group_t group = dispatch_group_create();
    NSMutableArray<NSURL *> *files = self.files;
    NSString *directory = self.directory;
    for (PHPickerResult *result in results) {
        NSItemProvider *provider = result.itemProvider;
        NSString *type = nil;
        for (NSString *candidate in provider.registeredTypeIdentifiers) {
            UTType *uttype = [UTType typeWithIdentifier:candidate];
            if ([uttype conformsToType:UTTypeImage] || [uttype conformsToType:UTTypeMovie]) {
                type = candidate;
                break;
            }
        }
        if (type == nil) {
            self.failed++;
            continue;
        }
        dispatch_group_enter(group);
        [provider loadFileRepresentationForTypeIdentifier:type completionHandler:^(NSURL *url, NSError *error) {
            if (url != nil) {
                NSString *name = provider.suggestedName.length > 0 ?
                        [provider.suggestedName stringByAppendingPathExtension:url.pathExtension] : url.lastPathComponent;
                NSURL *copy = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:
                        [NSString stringWithFormat:@"%@-%@", NSUUID.UUID.UUIDString, name]]];
                if ([NSFileManager.defaultManager copyItemAtURL:url toURL:copy error:nil]) {
                    @synchronized (files) {
                        [files addObject:copy];
                    }
                } else {
                    self.failed++;
                }
            } else {
                self.failed++;
            }
            dispatch_group_leave(group);
        }];
    }
    dispatch_group_notify(group, dispatch_get_main_queue(), ^{
        self.finish(0);
    });
}

@end

#define PICK_USAGE "usage: %s [-v | -a] [-n COUNT] [-T SECONDS] [--jpeg | --png] [--max-edge PIXELS]\n" \
        "       [--strip-location] DIRECTORY\n"

static int pick_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    struct guest_image_options image = {0};
    NSString *image_error = nil;
    argc = guest_image_take_options(argc, argv, "van:T:", &image, &image_error);
    if (argc < 0) {
        dprintf(stderr_fd, "%s: %s\n" PICK_USAGE, name, image_error.UTF8String, name);
        return GUEST_EXIT_USAGE;
    }
    __block bool videos = false, any = false;
    __block long limit = 1;
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "van:T:", ^bool(char option, const char *value) {
        switch (option) {
            case 'v': videos = true; return true;
            case 'a': any = true; return true;
            case 'n': limit = strtol(value, NULL, 10); return limit >= 1 && limit <= MEDIA_PICK_LIMIT;
            case 'T': return guest_parse_timeout(value, &timeout);
        }
        return false;
    }, positional);
    if (count != 1 || (videos && any)) {
        dprintf(stderr_fd, PICK_USAGE, name);
        return GUEST_EXIT_USAGE;
    }
    const char *directory = positional[0];
    if (!guest_is_directory(directory)) {
        dprintf(stderr_fd, "%s: %s: not a directory\n", name, directory);
        return GUEST_EXIT_USAGE;
    }
    if (@available(iOS 14.0, *)) {
        NSString *temporary = [NSTemporaryDirectory() stringByAppendingPathComponent:
                [@"termios-" stringByAppendingString:NSUUID.UUID.UUIDString]];
        [NSFileManager.defaultManager createDirectoryAtPath:temporary withIntermediateDirectories:YES attributes:nil
                                                      error:nil];
        TermiosPickerDelegate *delegate = [TermiosPickerDelegate new];
        delegate.files = [NSMutableArray array];
        delegate.directory = temporary;
        int status = guest_run_ui(timeout, stderr_fd, name,
                ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            PHPickerConfiguration *configuration = [PHPickerConfiguration new];
            configuration.selectionLimit = limit;
            configuration.filter = any ? nil : videos ? PHPickerFilter.videosFilter : PHPickerFilter.imagesFilter;
            configuration.preferredAssetRepresentationMode = PHPickerConfigurationAssetRepresentationModeCurrent;
            PHPickerViewController *picker = [[PHPickerViewController alloc] initWithConfiguration:configuration];
            delegate.finish = finish;
            picker.delegate = delegate;
            [presenter presentViewController:picker animated:YES completion:nil];
            return picker;
        }, NULL);
        NSMutableArray *written = [NSMutableArray array];
        NSMutableArray *unconverted = [NSMutableArray array];
        NSString *error = nil;
        bool convert = guest_image_options_active(&image);
        if (status == 0) {
            NSArray<NSURL *> *files;
            @synchronized (delegate.files) {
                files = [delegate.files copy];
            }
            for (NSURL *file in files) {
                NSString *original = [file.lastPathComponent substringFromIndex:MIN(37u, file.lastPathComponent.length)];
                if (original.length == 0)
                    original = @"item";
                NSURL *source = file;
                // Still images are converted when asked; videos never are.
                if (convert && guest_image_is_still(file)) {
                    @autoreleasepool {
                        enum guest_image_format format;
                        NSString *failure = nil;
                        NSData *data = guest_image_process_file(file, &image, &format, &failure);
                        NSURL *converted = [file.URLByDeletingLastPathComponent URLByAppendingPathComponent:
                                [@"converted-" stringByAppendingString:guest_image_output_name(original, format)]];
                        if (data != nil && [data writeToURL:converted atomically:NO]) {
                            source = converted;
                            original = guest_image_output_name(original, format);
                        } else if (failure != nil || data != nil) {
                            [unconverted addObject:@{@"name": original,
                                    @"reason": failure ?: @"the converted copy could not be saved"}];
                        }
                    }
                }
                NSString *target = join_path(directory, unique_name(directory, original));
                if (!guest_copy_into_guest(source, target.UTF8String, &error))
                    break;
                [written addObject:target];
            }
        }
        [NSFileManager.defaultManager removeItemAtPath:temporary error:nil];
        if (error != nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return 1;
        }
        if (status == 0) {
            NSMutableDictionary *result = [@{@"files": written, @"failed": @(delegate.failed)} mutableCopy];
            if (convert)
                result[@"unconverted"] = unconverted;
            guest_print_json(stdout_fd, result);
            if (written.count == 0 && delegate.selected > 0) {
                dprintf(stderr_fd, "%s: none of the picked items could be copied\n", name);
                return 1;
            }
        }
        return status;
    }
    dprintf(stderr_fd, "%s: needs iOS 14 or later\n", name);
    return 1;
}

// --- termios camera ---

@interface TermiosCameraDelegate : NSObject <UIImagePickerControllerDelegate, UINavigationControllerDelegate>
@property (copy) void (^finish)(int);
@property UIImage *image;
@end

@implementation TermiosCameraDelegate

- (void)imagePickerController:(UIImagePickerController *)picker
        didFinishPickingMediaWithInfo:(NSDictionary<UIImagePickerControllerInfoKey, id> *)info {
    self.image = info[UIImagePickerControllerOriginalImage];
    void (^finish)(int) = self.finish;
    [picker.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(0);
    }];
}

- (void)imagePickerControllerDidCancel:(UIImagePickerController *)picker {
    void (^finish)(int) = self.finish;
    [picker.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(1);
    }];
}

@end

static NSArray *barcodes_in(CGImageRef image, CGImagePropertyOrientation orientation, NSString **error);

static CGImagePropertyOrientation image_orientation(UIImageOrientation orientation) {
    switch (orientation) {
        case UIImageOrientationUp: return kCGImagePropertyOrientationUp;
        case UIImageOrientationDown: return kCGImagePropertyOrientationDown;
        case UIImageOrientationLeft: return kCGImagePropertyOrientationLeft;
        case UIImageOrientationRight: return kCGImagePropertyOrientationRight;
        case UIImageOrientationUpMirrored: return kCGImagePropertyOrientationUpMirrored;
        case UIImageOrientationDownMirrored: return kCGImagePropertyOrientationDownMirrored;
        case UIImageOrientationLeftMirrored: return kCGImagePropertyOrientationLeftMirrored;
        case UIImageOrientationRightMirrored: return kCGImagePropertyOrientationRightMirrored;
    }
    return kCGImagePropertyOrientationUp;
}

static bool camera_allowed(void) {
    AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (status == AVAuthorizationStatusAuthorized)
        return true;
    if (status != AVAuthorizationStatusNotDetermined)
        return false;
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block BOOL granted = NO;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL ok) {
        granted = ok;
        dispatch_semaphore_signal(answered);
    }];
    return guest_wait(answered, 120) && granted;
}

// PNG keeps no orientation flag, so the pixels are redrawn upright first.
static UIImage *upright(UIImage *image) {
    if (image.imageOrientation == UIImageOrientationUp)
        return image;
    UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
    format.scale = image.scale;
    return [[[UIGraphicsImageRenderer alloc] initWithSize:image.size format:format]
            imageWithActions:^(UIGraphicsImageRendererContext *context) {
        [image drawInRect:CGRectMake(0, 0, image.size.width, image.size.height)];
    }];
}

static int camera_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    __block bool code = false;
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "cT:", ^bool(char option, const char *value) {
        if (option == 'c')
            code = true;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, positional);
    if (count > 1 || (count == 0 && !code)) {
        dprintf(stderr_fd, "usage: %s [-c] [-T SECONDS] [FILE.jpg|FILE.png]\n", name);
        return GUEST_EXIT_USAGE;
    }
    if (count == 1 && !output_directory_exists(positional[0])) {
        dprintf(stderr_fd, "%s: %s: no such directory for the photo\n", name, positional[0]);
        return GUEST_EXIT_USAGE;
    }
    __block BOOL available = NO;
    guest_on_main(5, ^{
        available = [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera];
    });
    if (!available) {
        dprintf(stderr_fd, "%s: no camera is available\n", name);
        return 1;
    }
    // Without access the camera view shows only black, so ask (or refuse)
    // before showing it.
    if (!camera_allowed()) {
        dprintf(stderr_fd, "%s: camera access is not allowed; enable it in Settings\n", name);
        return 1;
    }
    TermiosCameraDelegate *delegate = [TermiosCameraDelegate new];
    int status = guest_run_ui(timeout, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        UIImagePickerController *picker = [UIImagePickerController new];
        picker.sourceType = UIImagePickerControllerSourceTypeCamera;
        picker.delegate = delegate;
        delegate.finish = finish;
        [presenter presentViewController:picker animated:YES completion:nil];
        return picker;
    }, NULL);
    if (status != 0 || delegate.image == nil)
        return status != 0 ? status : 1;
    @autoreleasepool {
        NSMutableDictionary *output = [NSMutableDictionary dictionary];
        if (count == 1) {
            NSString *path = guest_string(positional[0]);
            bool png = [path.pathExtension.lowercaseString isEqualToString:@"png"];
            NSData *data = png ? UIImagePNGRepresentation(upright(delegate.image)) :
                    UIImageJPEGRepresentation(delegate.image, 0.9);
            NSString *error = nil;
            if (data == nil || !guest_write_file(positional[0], data, &error)) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String ?: "cannot encode the photo");
                return 1;
            }
            output[@"file"] = path;
            output[@"bytes"] = @(data.length);
        }
        if (code) {
            NSString *error = nil;
            NSArray *codes = barcodes_in(delegate.image.CGImage, image_orientation(delegate.image.imageOrientation),
                    &error);
            output[@"codes"] = codes ?: @[];
            if (error != nil)
                output[@"code_error"] = error;
        }
        output[@"width"] = @(delegate.image.size.width);
        output[@"height"] = @(delegate.image.size.height);
        guest_print_json(stdout_fd, output);
    }
    return 0;
}

// --- termios contacts ---

@interface TermiosContactDelegate : NSObject <CNContactPickerDelegate>
@property (copy) void (^finish)(int);
@property NSArray<CNContact *> *contacts;
@property BOOL multiple;
@end

@implementation TermiosContactDelegate

- (void)contactPicker:(CNContactPickerViewController *)picker didSelectContact:(CNContact *)contact {
    self.contacts = @[contact];
    self.finish(0);
}

- (void)contactPicker:(CNContactPickerViewController *)picker didSelectContacts:(NSArray<CNContact *> *)contacts {
    self.contacts = contacts;
    self.finish(0);
}

- (void)contactPickerDidCancel:(CNContactPickerViewController *)picker {
    self.finish(1);
}

// Only the protocol method that matches the mode may be implemented, since
// its presence decides whether the picker allows several contacts.
- (BOOL)respondsToSelector:(SEL)selector {
    if (selector == @selector(contactPicker:didSelectContacts:))
        return self.multiple;
    if (selector == @selector(contactPicker:didSelectContact:))
        return !self.multiple;
    return [super respondsToSelector:selector];
}

@end

static NSDictionary *contact_json(CNContact *contact) {
    NSMutableArray *phones = [NSMutableArray array], *emails = [NSMutableArray array];
    if ([contact isKeyAvailable:CNContactPhoneNumbersKey])
        for (CNLabeledValue<CNPhoneNumber *> *phone in contact.phoneNumbers)
            [phones addObject:@{@"label": [CNLabeledValue localizedStringForLabel:phone.label ?: @""] ?: @"",
                    @"number": phone.value.stringValue ?: @""}];
    if ([contact isKeyAvailable:CNContactEmailAddressesKey])
        for (CNLabeledValue<NSString *> *email in contact.emailAddresses)
            [emails addObject:@{@"label": [CNLabeledValue localizedStringForLabel:email.label ?: @""] ?: @"",
                    @"address": email.value ?: @""}];
    return @{
        @"given_name": [contact isKeyAvailable:CNContactGivenNameKey] ? contact.givenName : @"",
        @"family_name": [contact isKeyAvailable:CNContactFamilyNameKey] ? contact.familyName : @"",
        @"organization": [contact isKeyAvailable:CNContactOrganizationNameKey] ? contact.organizationName : @"",
        @"phones": phones,
        @"emails": emails,
    };
}

static int contacts_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    __block bool multiple = false;
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "mT:", ^bool(char option, const char *value) {
        if (option == 'm')
            multiple = true;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, positional);
    if (count != 0) {
        dprintf(stderr_fd, "usage: %s [-m] [-T SECONDS]\n", name);
        return GUEST_EXIT_USAGE;
    }
    TermiosContactDelegate *delegate = [TermiosContactDelegate new];
    delegate.multiple = multiple;
    int status = guest_run_ui(timeout, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        CNContactPickerViewController *picker = [CNContactPickerViewController new];
        delegate.finish = finish;
        picker.delegate = delegate;
        [presenter presentViewController:picker animated:YES completion:nil];
        return picker;
    }, NULL);
    if (status != 0)
        return status;
    NSMutableArray *contacts = [NSMutableArray array];
    for (CNContact *contact in delegate.contacts)
        [contacts addObject:contact_json(contact)];
    guest_print_json(stdout_fd, @{@"contacts": contacts});
    return 0;
}

// --- termios scan ---

@interface TermiosScanDelegate : NSObject <VNDocumentCameraViewControllerDelegate>
@property (copy) void (^finish)(int);
@property VNDocumentCameraScan *scan;
@end

@implementation TermiosScanDelegate

- (void)documentCameraViewController:(VNDocumentCameraViewController *)controller
        didFinishWithScan:(VNDocumentCameraScan *)scan {
    // The PDF is made later, on the guest thread.
    self.scan = scan;
    void (^finish)(int) = self.finish;
    [controller.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(0);
    }];
}

- (void)documentCameraViewControllerDidCancel:(VNDocumentCameraViewController *)controller {
    void (^finish)(int) = self.finish;
    [controller.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(1);
    }];
}

- (void)documentCameraViewController:(VNDocumentCameraViewController *)controller didFailWithError:(NSError *)error {
    [self documentCameraViewControllerDidCancel:controller];
}

@end

static int scan_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "T:", ^bool(char option, const char *value) {
        return guest_parse_timeout(value, &timeout);
    }, positional);
    if (count != 1) {
        dprintf(stderr_fd, "usage: %s [-T SECONDS] FILE.pdf\n", name);
        return GUEST_EXIT_USAGE;
    }
    if (!output_directory_exists(positional[0])) {
        dprintf(stderr_fd, "%s: %s: no such directory for the PDF\n", name, positional[0]);
        return GUEST_EXIT_USAGE;
    }
    __block BOOL supported = NO;
    guest_on_main(5, ^{
        supported = VNDocumentCameraViewController.isSupported;
    });
    if (!supported) {
        dprintf(stderr_fd, "%s: document scanning is not supported on this device\n", name);
        return 1;
    }
    TermiosScanDelegate *delegate = [TermiosScanDelegate new];
    int status = guest_run_ui(timeout, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        VNDocumentCameraViewController *scanner = [VNDocumentCameraViewController new];
        delegate.finish = finish;
        scanner.delegate = delegate;
        [presenter presentViewController:scanner animated:YES completion:nil];
        return scanner;
    }, NULL);
    if (status != 0)
        return status;
    // One page at a time, each scaled to a page MEDIA_PAGE_WIDTH points wide.
    VNDocumentCameraScan *scan = delegate.scan;
    NSUInteger pages = scan.pageCount;
    NSData *pdf = pages == 0 ? nil : [[[UIGraphicsPDFRenderer alloc] initWithBounds:CGRectMake(0, 0, 612, 792)
            format:[UIGraphicsPDFRendererFormat defaultFormat]] PDFDataWithActions:^(UIGraphicsPDFRendererContext *context) {
        for (NSUInteger i = 0; i < pages; i++) {
            @autoreleasepool {
                UIImage *image = [scan imageOfPageAtIndex:i];
                if (image.size.width <= 0)
                    continue;
                CGFloat height = image.size.height * MEDIA_PAGE_WIDTH / image.size.width;
                CGRect page = CGRectMake(0, 0, MEDIA_PAGE_WIDTH, height);
                [context beginPageWithBounds:page pageInfo:@{}];
                [image drawInRect:page];
            }
        }
    }];
    NSString *error = nil;
    if (pdf == nil || !guest_write_file(positional[0], pdf, &error)) {
        dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String ?: "the scan produced no pages");
        return 1;
    }
    guest_print_json(stdout_fd, @{@"file": guest_string(positional[0]), @"pages": @(pages), @"bytes": @(pdf.length)});
    return 0;
}

// --- termios ocr, termios barcode ---

// Images above MEDIA_PIXEL_LIMIT (a small file can describe a huge image)
// are decoded as an upright thumbnail of about that many pixels instead.
static UIImage *guest_image(const char *path, NSString **error) {
    NSData *data = guest_read_file(path, MEDIA_IMAGE_LIMIT, error);
    if (data == nil)
        return nil;
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef) data, NULL);
    NSDictionary *properties = source != NULL ?
            CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL)) : nil;
    double width = [properties[(__bridge id) kCGImagePropertyPixelWidth] doubleValue];
    double height = [properties[(__bridge id) kCGImagePropertyPixelHeight] doubleValue];
    if (source != NULL && width * height > MEDIA_PIXEL_LIMIT) {
        double side = MAX(width, height) * sqrt(MEDIA_PIXEL_LIMIT / (width * height));
        CGImageRef thumbnail = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef) @{
            (__bridge id) kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge id) kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge id) kCGImageSourceThumbnailMaxPixelSize: @(floor(side)),
        });
        CFRelease(source);
        if (thumbnail == NULL) {
            *error = [NSString stringWithFormat:@"%@: the image is too large to decode", guest_string(path)];
            return nil;
        }
        UIImage *scaled = [UIImage imageWithCGImage:thumbnail];
        CGImageRelease(thumbnail);
        return scaled;
    }
    if (source != NULL)
        CFRelease(source);
    UIImage *image = [UIImage imageWithData:data];
    if (image == nil || image.CGImage == NULL)
        *error = [NSString stringWithFormat:@"%@: not an image", guest_string(path)];
    return image.CGImage != NULL ? image : nil;
}

static NSDictionary *box_json(CGRect box) {
    // Vision boxes are normalised with the origin at the bottom left; report
    // them with the origin at the top left, as fractions of the image.
    return @{@"x": @(box.origin.x), @"y": @(1 - box.origin.y - box.size.height), @"width": @(box.size.width),
            @"height": @(box.size.height)};
}

static NSArray *barcodes_in(CGImageRef image, CGImagePropertyOrientation orientation, NSString **error) {
    VNDetectBarcodesRequest *request = [VNDetectBarcodesRequest new];
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image orientation:orientation
                                                                            options:@{}];
    NSError *failure = nil;
    if (![handler performRequests:@[request] error:&failure]) {
        *error = failure.localizedDescription;
        return nil;
    }
    NSMutableArray *codes = [NSMutableArray array];
    for (VNBarcodeObservation *code in request.results)
        [codes addObject:@{@"symbology": code.symbology ?: @"", @"payload": code.payloadStringValue ?: [NSNull null],
                @"confidence": @(code.confidence), @"box": box_json(code.boundingBox)}];
    return codes;
}

static int ocr_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name, bool barcode) {
    __block bool fast = false;
    __block NSString *language = nil;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, barcode ? "" : "fl:", ^bool(char option, const char *value) {
        if (option == 'f')
            fast = true;
        else
            language = guest_string(value);
        return true;
    }, positional);
    if (count != 1) {
        dprintf(stderr_fd, barcode ? "usage: %s IMAGE\n" : "usage: %s [-f] [-l LANGUAGE] IMAGE\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSString *error = nil;
        UIImage *image = guest_image(positional[0], &error);
        if (image == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        CGImagePropertyOrientation orientation = image_orientation(image.imageOrientation);
        if (barcode) {
            NSArray *codes = barcodes_in(image.CGImage, orientation, &error);
            if (codes == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                return 1;
            }
            guest_print_json(stdout_fd, @{@"codes": codes});
            return 0;
        }
        // On-device text recognition.
        VNRecognizeTextRequest *request = [VNRecognizeTextRequest new];
        request.recognitionLevel = fast ? VNRequestTextRecognitionLevelFast : VNRequestTextRecognitionLevelAccurate;
        request.usesLanguageCorrection = !fast;
        if (language != nil)
            request.recognitionLanguages = @[language];
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image.CGImage
                                                                            orientation:orientation options:@{}];
        NSError *failure = nil;
        if (![handler performRequests:@[request] error:&failure]) {
            dprintf(stderr_fd, "%s: %s\n", name, failure.localizedDescription.UTF8String);
            return 1;
        }
        NSMutableArray *lines = [NSMutableArray array];
        NSMutableArray<NSString *> *texts = [NSMutableArray array];
        for (VNRecognizedTextObservation *observation in request.results) {
            VNRecognizedText *best = [observation topCandidates:1].firstObject;
            if (best == nil)
                continue;
            [texts addObject:best.string];
            [lines addObject:@{@"text": best.string, @"confidence": @(best.confidence),
                    @"box": box_json(observation.boundingBox)}];
        }
        guest_print_json(stdout_fd, @{@"text": [texts componentsJoinedByString:@"\n"], @"lines": lines,
                @"width": @(image.size.width), @"height": @(image.size.height)});
        return 0;
    }
}

// --- termios convert-image ---

#define CONVERT_USAGE "usage: %s [--jpeg | --png] [--max-edge PIXELS] [--strip-location] INPUT OUTPUT\n"

static int convert_image_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    struct guest_image_options options = {0};
    NSString *error = nil;
    argc = guest_image_take_options(argc, argv, "", &options, &error);
    char *positional[argc > 0 ? argc : 1];
    int count = argc < 0 ? -1 : guest_parse_options(argc, argv, "", ^bool(char option, const char *value) {
        return false;
    }, positional);
    if (count != 2) {
        if (error != nil)
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
        dprintf(stderr_fd, CONVERT_USAGE, name);
        return GUEST_EXIT_USAGE;
    }
    // The output's extension names the format when no option does.
    enum guest_image_format named = guest_image_format_for_name(guest_string(positional[1]));
    if (options.format == GUEST_IMAGE_KEEP)
        options.format = named;
    else if (named != GUEST_IMAGE_KEEP && named != options.format) {
        dprintf(stderr_fd, "%s: %s does not end in .%s\n", name, positional[1],
                options.format == GUEST_IMAGE_JPEG ? "jpg" : "png");
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSData *input = guest_read_file(positional[0], MEDIA_IMAGE_LIMIT, &error);
        if (input == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef) input, (__bridge CFDictionaryRef) @{
            (__bridge id) kCGImageSourceShouldCache: @NO,
        });
        if (source == NULL) {
            dprintf(stderr_fd, "%s: %s: not an image\n", name, positional[0]);
            return 1;
        }
        enum guest_image_format written;
        NSData *output = guest_image_process(source, &options, &written, &error);
        CFRelease(source);
        if (output == nil && error != nil) {
            dprintf(stderr_fd, "%s: %s: %s\n", name, positional[0], error.UTF8String);
            return 1;
        }
        // Nothing asked for that changes the image: OUTPUT is a copy.
        if (output == nil)
            output = input;
        if (options.format == GUEST_IMAGE_KEEP && written != GUEST_IMAGE_KEEP)
            dprintf(stderr_fd, "%s: this format cannot be written; wrote JPEG\n", name);
        if (!guest_write_file(positional[1], output, &error)) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return 1;
        }
    }
    return 0;
}

// --- Entry points ---

int guest_pick_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, PICK_USAGE
                "Copies photos (or videos with -v, either with -a) the user picks into DIRECTORY.\n"
                "  --jpeg, --png      convert each still image to JPEG or PNG, upright\n"
                "  --max-edge PIXELS  scale images down so the longer edge is at most PIXELS\n"
                "  --strip-location   remove the location (GPS) from images\n"
                "Without these options the files arrive exactly as stored, with all metadata.\n", name);
        return 0;
    }
    return pick_main(argc, argv, stdout_fd, stderr_fd, name);
}

int guest_camera_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-c] [-T SECONDS] [FILE.jpg|FILE.png]\n"
                "Takes a photo; -c also reports barcodes and QR codes in it.\n", name);
        return 0;
    }
    return camera_main(argc, argv, stdout_fd, stderr_fd, name);
}

int guest_contacts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-m] [-T SECONDS]\nPrints the contact (or, with -m, contacts) the user picks.\n",
                name);
        return 0;
    }
    return contacts_main(argc, argv, stdout_fd, stderr_fd, name);
}

int guest_scan_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-T SECONDS] FILE.pdf\nScans a document with the camera into a PDF.\n", name);
        return 0;
    }
    return scan_main(argc, argv, stdout_fd, stderr_fd, name);
}

int guest_ocr_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-f] [-l LANGUAGE] IMAGE\nRecognises text in an image, on the device.\n", name);
        return 0;
    }
    return ocr_main(argc, argv, stdout_fd, stderr_fd, name, false);
}

int guest_convert_image_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, CONVERT_USAGE
                "Converts an image file (HEIC, JPEG, PNG and others ImageIO reads) on the device.\n"
                "  --jpeg, --png      write JPEG or PNG; otherwise OUTPUT's extension decides,\n"
                "                     and other names keep the input's format\n"
                "  --max-edge PIXELS  scale down so the longer edge is at most PIXELS\n"
                "  --strip-location   remove the location (GPS)\n"
                "A converted image is upright and keeps only capture time and camera settings.\n", name);
        return 0;
    }
    return convert_image_main(argc, argv, stdout_fd, stderr_fd, name);
}

int guest_barcode_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s IMAGE\nReports barcodes and QR codes in an image.\n", name);
        return 0;
    }
    return ocr_main(argc, argv, stdout_fd, stderr_fd, name, true);
}

#endif
