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
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestImage.h"
#import "GuestPure.h"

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
                        enum guest_image_format format = GUEST_IMAGE_KEEP;
                        NSString *failure = nil;
                        // The user's own pick: the user slot, never behind
                        // Linux programs' image work.
                        enum guest_image_slot slot = guest_image_slot_take(GUEST_IMAGE_WORK_USER, 0);
                        NSData *data = nil;
                        if (slot == GUEST_IMAGE_SLOT_TAKEN) {
                            data = guest_image_process_file(file, &image, &format, &failure);
                            guest_image_slot_release(GUEST_IMAGE_WORK_USER);
                        } else {
                            failure = @(guest_image_slot_failure(slot));
                        }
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

// The cameras iOS reports, without asking for camera access.
static void print_cameras(int stdout_fd) {
    NSArray<AVCaptureDeviceType> *types = @[
        AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeBuiltInUltraWideCamera,
        AVCaptureDeviceTypeBuiltInTelephotoCamera, AVCaptureDeviceTypeBuiltInDualCamera,
        AVCaptureDeviceTypeBuiltInDualWideCamera, AVCaptureDeviceTypeBuiltInTripleCamera,
        AVCaptureDeviceTypeBuiltInTrueDepthCamera,
    ];
    AVCaptureDeviceDiscoverySession *session = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:types mediaType:AVMediaTypeVideo
            position:AVCaptureDevicePositionUnspecified];
    NSMutableArray *cameras = [NSMutableArray array];
    for (AVCaptureDevice *device in session.devices)
        [cameras addObject:guest_camera_entry(device.uniqueID, device.deviceType, (long) device.position,
                device.localizedName)];
    guest_print_json(stdout_fd, @{@"cameras": cameras});
}

static int camera_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    static const struct guest_long_option long_options[] = {
        {"front", "-f", false}, {"list", "-L", false}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "T:", long_options, mapped);
    __block bool code = false, front = false, list = false;
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "cT:fL", ^bool(char option, const char *value) {
        if (option == 'c')
            code = true;
        else if (option == 'f')
            front = true;
        else if (option == 'L')
            list = true;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, positional);
    if (list) {
        if (count != 0 || argc != 2) {
            dprintf(stderr_fd, "usage: %s --list\n", name);
            return GUEST_EXIT_USAGE;
        }
        @autoreleasepool {
            print_cameras(stdout_fd);
        }
        return 0;
    }
    if (count > 1 || count < 0 || (count == 0 && !code)) {
        dprintf(stderr_fd, "usage: %s [-c] [-f] [-T SECONDS] [FILE.jpg|FILE.png]\n       %s --list\n", name, name);
        return GUEST_EXIT_USAGE;
    }
    if (count == 1 && !output_directory_exists(positional[0])) {
        dprintf(stderr_fd, "%s: %s: no such directory for the photo\n", name, positional[0]);
        return GUEST_EXIT_USAGE;
    }
    __block BOOL available = NO;
    guest_on_main(5, ^{
        available = [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera] &&
                (!front || [UIImagePickerController isCameraDeviceAvailable:UIImagePickerControllerCameraDeviceFront]);
    });
    if (!available) {
        dprintf(stderr_fd, "%s: no %scamera is available\n", name, front ? "front " : "");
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
        if (front)
            picker.cameraDevice = UIImagePickerControllerCameraDeviceFront;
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

// A guest image file, or stdin for "-", for Vision: only the formats
// GuestImage.h opens for guest bytes, at most GUEST_IMAGE_INPUT_LIMIT bytes
// and GUEST_IMAGE_DECODE_PIXEL_LIMIT pixels, decoded upright and scaled to
// at most MEDIA_PIXEL_LIMIT. The caller holds the decode limiter.
static UIImage *guest_image(const char *path, int stdin_fd, NSString **error) {
    bool from_stdin = strcmp(path, "-") == 0;
    NSString *label = from_stdin ? @"standard input" : guest_string(path);
    NSData *data;
    if (from_stdin) {
        data = stdin_fd >= 0 ? guest_read_fd(stdin_fd, GUEST_IMAGE_INPUT_LIMIT) : nil;
        if (data == nil)
            *error = @"standard input is unreadable or larger than 32 MiB";
    } else {
        data = guest_read_file(path, GUEST_IMAGE_INPUT_LIMIT, error);
    }
    if (data == nil)
        return nil;
    NSString *failure = nil;
    CGImageSourceRef source = guest_image_open_data(data, GUEST_IMAGE_FROM_GUEST, &failure);
    if (source == NULL) {
        *error = [NSString stringWithFormat:@"%@: %@", label, failure];
        return nil;
    }
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    double width = [properties[(__bridge id) kCGImagePropertyPixelWidth] doubleValue];
    double height = [properties[(__bridge id) kCGImagePropertyPixelHeight] doubleValue];
    if (!(width > 0 && height > 0) || width * height > GUEST_IMAGE_DECODE_PIXEL_LIMIT) {
        CFRelease(source);
        *error = [NSString stringWithFormat:@"%@: %@", label, width > 0 && height > 0 ?
                @"too many pixels to decode" : @"the image has no size"];
        return nil;
    }
    double side = MAX(width, height);
    if (width * height > MEDIA_PIXEL_LIMIT)
        side *= sqrt(MEDIA_PIXEL_LIMIT / (width * height));
    CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef) @{
        (__bridge id) kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (__bridge id) kCGImageSourceCreateThumbnailWithTransform: @YES,
        (__bridge id) kCGImageSourceThumbnailMaxPixelSize: @(floor(side)),
    });
    CFRelease(source);
    if (image == NULL) {
        *error = [NSString stringWithFormat:@"%@: the image cannot be decoded", label];
        return nil;
    }
    UIImage *result = [UIImage imageWithCGImage:image];
    CGImageRelease(image);
    return result;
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

#define OCR_USAGE "usage: %s [--json] [--fast] [--lang LANGUAGE[,LANGUAGE...]] IMAGE | -\n"
#define OCR_LANGUAGES_MAX 16

struct ocr_options {
    bool fast, json, barcode;
};

static int ocr_run(const char *path, struct ocr_options options, NSArray<NSString *> *languages, int stdin_fd,
        int stdout_fd, int stderr_fd, const char *name);

static int ocr_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd, const char *name,
        bool barcode) {
    static const struct guest_long_option long_options[] = {
        {"json", "-j", false}, {"fast", "-f", false}, {"lang", "-l", true}, {NULL, NULL, false},
    };
    char *mapped[2 * (argc > 0 ? argc : 1) + 1];
    argc = guest_map_long_options(argc, argv, barcode ? "" : "l:", barcode ? long_options + 3 : long_options,
            mapped);
    __block struct ocr_options options = {.barcode = barcode};
    NSMutableArray<NSString *> *languages = [NSMutableArray array];
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, barcode ? "" : "fjl:", ^bool(char option, const char *value) {
        if (option == 'f') {
            options.fast = true;
        } else if (option == 'j') {
            options.json = true;
        } else {
            for (NSString *language in [guest_string(value) componentsSeparatedByString:@","]) {
                NSString *trimmed = [language stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                if (trimmed.length == 0 || languages.count >= OCR_LANGUAGES_MAX)
                    return false;
                [languages addObject:trimmed];
            }
        }
        return true;
    }, positional);
    if (count != 1) {
        dprintf(stderr_fd, barcode ? "usage: %s IMAGE | -\n" : OCR_USAGE, name);
        return GUEST_EXIT_USAGE;
    }
    // Reading, decoding and recognition hold the guest image slot: the
    // decoded image is in memory until recognition ends, so releasing the
    // slot earlier would let decoded images pile up. The user's own imports
    // have a slot of their own and never wait for this.
    enum guest_image_slot slot = guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 0);
    if (slot != GUEST_IMAGE_SLOT_TAKEN) {
        dprintf(stderr_fd, "%s: %s\n", name, guest_image_slot_failure(slot));
        return slot == GUEST_IMAGE_SLOT_BUSY ? GUEST_EXIT_BUSY : 1;
    }
    int status = ocr_run(positional[0], options, languages, stdin_fd, stdout_fd, stderr_fd, name);
    guest_image_slot_release(GUEST_IMAGE_WORK_GUEST);
    return status;
}

static int ocr_run(const char *path, struct ocr_options options, NSArray<NSString *> *languages, int stdin_fd,
        int stdout_fd, int stderr_fd, const char *name) {
    @autoreleasepool {
        // The languages are checked before any input is read.
        VNRecognizeTextRequest *request = [VNRecognizeTextRequest new];
        request.recognitionLevel = options.fast ? VNRequestTextRecognitionLevelFast :
                VNRequestTextRecognitionLevelAccurate;
        request.usesLanguageCorrection = !options.fast;
        if (!options.barcode && languages.count > 0) {
            NSArray<NSString *> *supported = [request supportedRecognitionLanguagesAndReturnError:nil] ?: @[];
            for (NSString *language in languages) {
                if (![supported containsObject:language]) {
                    dprintf(stderr_fd, "%s: %s is not a recognition language%s; these are: %s\n", name,
                            guest_clean_line(language, 40).UTF8String, options.fast ? " with --fast" : "",
                            [supported componentsJoinedByString:@", "].UTF8String);
                    return GUEST_EXIT_USAGE;
                }
            }
            request.recognitionLanguages = languages;
        }
        NSString *error = nil;
        UIImage *image = guest_image(path, stdin_fd, &error);
        if (image == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        CGImagePropertyOrientation orientation = image_orientation(image.imageOrientation);
        if (options.barcode) {
            NSArray *codes = barcodes_in(image.CGImage, orientation, &error);
            if (codes == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                return 1;
            }
            guest_print_json(stdout_fd, @{@"codes": codes});
            return 0;
        }
        // On-device text recognition.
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
        if (options.json) {
            guest_print_json(stdout_fd, @{@"text": [texts componentsJoinedByString:@"\n"], @"lines": lines,
                    @"width": @(image.size.width), @"height": @(image.size.height)});
            return 0;
        }
        // Plain text: one recognised line per line, nothing for no text.
        NSData *text = [[texts componentsJoinedByString:@""] length] == 0 ? [NSData data] :
                [[[texts componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"]
                        dataUsingEncoding:NSUTF8StringEncoding];
        const char *bytes = text.bytes;
        size_t remaining = text.length;
        while (remaining > 0) {
            ssize_t written = write(stdout_fd, bytes, remaining);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                return 1;
            bytes += written;
            remaining -= (size_t) written;
        }
        return 0;
    }
}

// --- termios convert-image ---

#define CONVERT_USAGE "usage: %s [--jpeg | --png] [--max-edge PIXELS] [--strip-location] INPUT OUTPUT\n"

static int convert_image_run(char **positional, bool from_name, enum guest_image_format named,
        struct guest_image_options *options_in, int stderr_fd, const char *name);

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
    bool from_name = options.format == GUEST_IMAGE_KEEP && named != GUEST_IMAGE_KEEP;
    if (options.format == GUEST_IMAGE_KEEP)
        options.format = named;
    else if (named != GUEST_IMAGE_KEEP && named != options.format) {
        dprintf(stderr_fd, "%s: %s does not end in .%s\n", name, positional[1],
                options.format == GUEST_IMAGE_JPEG ? "jpg" : "png");
        return GUEST_EXIT_USAGE;
    }
    // The slot is taken before the input is read, so waiting callers hold
    // no image bytes.
    enum guest_image_slot slot = guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 0);
    if (slot != GUEST_IMAGE_SLOT_TAKEN) {
        dprintf(stderr_fd, "%s: %s\n", name, guest_image_slot_failure(slot));
        return slot == GUEST_IMAGE_SLOT_BUSY ? GUEST_EXIT_BUSY : 1;
    }
    int status = convert_image_run(positional, from_name, named, &options, stderr_fd, name);
    guest_image_slot_release(GUEST_IMAGE_WORK_GUEST);
    return status;
}

static int convert_image_run(char **positional, bool from_name, enum guest_image_format named,
        struct guest_image_options *options_in, int stderr_fd, const char *name) {
    struct guest_image_options options = *options_in;
    NSString *error = nil, *failure = nil;
    @autoreleasepool {
        NSData *input = guest_read_file(positional[0], GUEST_IMAGE_INPUT_LIMIT, &error);
        if (input == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        CGImageSourceRef source = guest_image_open_data(input, GUEST_IMAGE_FROM_GUEST, &failure);
        if (source == NULL) {
            dprintf(stderr_fd, "%s: %s: %s\n", name, positional[0], failure.UTF8String);
            return 1;
        }
        // An OUTPUT named like the input's own format is no conversion.
        CFStringRef type = CGImageSourceGetType(source);
        if (from_name && type != NULL && CFEqual(type, named == GUEST_IMAGE_PNG ? CFSTR("public.png") : CFSTR("public.jpeg")))
            options.format = GUEST_IMAGE_KEEP;
        enum guest_image_format written;
        NSData *output = guest_image_process(source, &options, &written, &failure);
        CFRelease(source);
        if (output == nil && failure != nil) {
            dprintf(stderr_fd, "%s: %s: %s\n", name, positional[0], failure.UTF8String);
            return 1;
        }
        // Nothing asked for that changes the image: OUTPUT is a copy.
        if (output == nil)
            output = input;
        if (options.format == GUEST_IMAGE_KEEP && written != GUEST_IMAGE_KEEP)
            dprintf(stderr_fd, "%s: this format cannot be written; wrote JPEG\n", name);
        // Written beside OUTPUT and renamed over it, so a failed write
        // (a full disk) leaves OUTPUT as it was, even when it is INPUT.
        if (!guest_replace_file(positional[1], output, &error)) {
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
        dprintf(stdout_fd, "usage: %s [-c] [-f] [-T SECONDS] [FILE.jpg|FILE.png]\n       %s --list\n"
                "Takes a photo; -c also reports barcodes and QR codes in it; -f (--front) opens\n"
                "the front camera. --list prints the cameras (id, position, type, name).\n", name, name);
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
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, OCR_USAGE
                "Recognises text in an image (JPEG, PNG, HEIC, GIF or WebP; - reads stdin), on the device,\n"
                "and prints it one line per recognised line.\n"
                "  --json             print each line with its confidence and bounding box as JSON\n"
                "  --fast             the fast recognition level instead of the accurate one\n"
                "  --lang LANGUAGES   recognition languages in order, such as en-US,de-DE\n"
                "-f and -l are the short forms of --fast and --lang.\n", name);
        return 0;
    }
    return ocr_main(argc, argv, stdin_fd, stdout_fd, stderr_fd, name, false);
}

int guest_convert_image_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, CONVERT_USAGE
                "Converts an image file (JPEG, PNG, HEIC, GIF, WebP, TIFF or BMP) on the device.\n"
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
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s IMAGE | -\nReports barcodes and QR codes in an image (- reads stdin).\n", name);
        return 0;
    }
    return ocr_main(argc, argv, stdin_fd, stdout_fd, stderr_fd, name, true);
}

#endif
