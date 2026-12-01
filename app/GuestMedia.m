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
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

#define MEDIA_IMAGE_LIMIT ((size_t) 64 << 20)
#define MEDIA_PICK_LIMIT 50

// Strong references for delegates while their UI is up; main thread only.
static NSMutableSet *media_delegates;

static void keep(id object) {
    if (media_delegates == nil)
        media_delegates = [NSMutableSet set];
    [media_delegates addObject:object];
}

static void release_delegate(id object) {
    [media_delegates removeObject:object];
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
@end

@implementation TermiosPickerDelegate

- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
    [picker.presentingViewController dismissViewControllerAnimated:YES completion:nil];
    if (results.count == 0) {
        self.finish(1);
        release_delegate(self);
        return;
    }
    // The provider's file only exists during the callback; copy it out.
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
        if (type == nil)
            continue;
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
                }
            }
            dispatch_group_leave(group);
        }];
    }
    dispatch_group_notify(group, dispatch_get_main_queue(), ^{
        self.finish(0);
        release_delegate(self);
    });
}

@end

static int pick_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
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
        dprintf(stderr_fd, "usage: %s [-v | -a] [-n COUNT] [-T SECONDS] DIRECTORY\n", name);
        return GUEST_EXIT_USAGE;
    }
    const char *directory = positional[0];
    if (!guest_is_directory(directory)) {
        dprintf(stderr_fd, "%s: %s: not a directory\n", name, directory);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "pick", target the guest directory,
    // after parsing and before the picker is shown.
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
            keep(delegate);
            [presenter presentViewController:picker animated:YES completion:nil];
            return picker;
        }, NULL);
        NSMutableArray *written = [NSMutableArray array];
        NSString *error = nil;
        if (status == 0) {
            NSArray<NSURL *> *files;
            @synchronized (delegate.files) {
                files = [delegate.files copy];
            }
            for (NSURL *file in files) {
                NSString *original = [file.lastPathComponent substringFromIndex:MIN(37u, file.lastPathComponent.length)];
                NSString *target = join_path(directory, unique_name(directory, original.length > 0 ? original : @"item"));
                if (!guest_copy_into_guest(file, target.UTF8String, &error))
                    break;
                [written addObject:target];
            }
        }
        [NSFileManager.defaultManager removeItemAtPath:temporary error:nil];
        if (error != nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return 1;
        }
        if (status == 0)
            guest_print_json(stdout_fd, @{@"files": written});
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
    release_delegate(self);
}

- (void)imagePickerControllerDidCancel:(UIImagePickerController *)picker {
    void (^finish)(int) = self.finish;
    [picker.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(1);
    }];
    release_delegate(self);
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
    // Permission check point: capability "camera", target the output file
    // (or "code"), after parsing and before the camera is shown.
    __block BOOL available = NO;
    guest_on_main(5, ^{
        available = [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera];
    });
    if (!available) {
        dprintf(stderr_fd, "%s: no camera is available\n", name);
        return 1;
    }
    TermiosCameraDelegate *delegate = [TermiosCameraDelegate new];
    int status = guest_run_ui(timeout, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        UIImagePickerController *picker = [UIImagePickerController new];
        picker.sourceType = UIImagePickerControllerSourceTypeCamera;
        picker.delegate = delegate;
        delegate.finish = finish;
        keep(delegate);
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
            NSData *data = png ? UIImagePNGRepresentation(delegate.image) : UIImageJPEGRepresentation(delegate.image, 0.9);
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
    release_delegate(self);
}

- (void)contactPicker:(CNContactPickerViewController *)picker didSelectContacts:(NSArray<CNContact *> *)contacts {
    self.contacts = contacts;
    self.finish(0);
    release_delegate(self);
}

- (void)contactPickerDidCancel:(CNContactPickerViewController *)picker {
    self.finish(1);
    release_delegate(self);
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
    // Permission check point: capability "contacts", target "picker", after
    // parsing and before the picker is shown.
    TermiosContactDelegate *delegate = [TermiosContactDelegate new];
    delegate.multiple = multiple;
    int status = guest_run_ui(timeout, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        CNContactPickerViewController *picker = [CNContactPickerViewController new];
        delegate.finish = finish;
        picker.delegate = delegate;
        keep(delegate);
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
@property NSData *pdf;
@property NSUInteger pages;
@end

@implementation TermiosScanDelegate

- (void)documentCameraViewController:(VNDocumentCameraViewController *)controller
        didFinishWithScan:(VNDocumentCameraScan *)scan {
    NSMutableArray<UIImage *> *images = [NSMutableArray array];
    for (NSUInteger i = 0; i < scan.pageCount; i++)
        [images addObject:[scan imageOfPageAtIndex:i]];
    UIGraphicsPDFRenderer *renderer = [[UIGraphicsPDFRenderer alloc]
            initWithBounds:CGRectMake(0, 0, 612, 792) format:[UIGraphicsPDFRendererFormat defaultFormat]];
    self.pdf = [renderer PDFDataWithActions:^(UIGraphicsPDFRendererContext *context) {
        for (UIImage *image in images) {
            CGRect page = CGRectMake(0, 0, image.size.width, image.size.height);
            [context beginPageWithBounds:page pageInfo:@{}];
            [image drawInRect:page];
        }
    }];
    self.pages = images.count;
    void (^finish)(int) = self.finish;
    [controller.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(0);
    }];
    release_delegate(self);
}

- (void)documentCameraViewControllerDidCancel:(VNDocumentCameraViewController *)controller {
    void (^finish)(int) = self.finish;
    [controller.presentingViewController dismissViewControllerAnimated:YES completion:^{
        finish(1);
    }];
    release_delegate(self);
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
    // Permission check point: capability "camera", target the output file,
    // after parsing and before the scanner is shown.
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
        keep(delegate);
        [presenter presentViewController:scanner animated:YES completion:nil];
        return scanner;
    }, NULL);
    if (status != 0)
        return status;
    NSString *error = nil;
    if (delegate.pdf == nil || !guest_write_file(positional[0], delegate.pdf, &error)) {
        dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String ?: "the scan produced no pages");
        return 1;
    }
    guest_print_json(stdout_fd, @{@"file": guest_string(positional[0]), @"pages": @(delegate.pages),
            @"bytes": @(delegate.pdf.length)});
    return 0;
}

// --- termios ocr, termios barcode ---

static UIImage *guest_image(const char *path, NSString **error) {
    NSData *data = guest_read_file(path, MEDIA_IMAGE_LIMIT, error);
    if (data == nil)
        return nil;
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
    // Permission check point: capability "vision", target the image file,
    // after parsing and before the file is read.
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

// --- Entry points ---

int guest_pick_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-v | -a] [-n COUNT] [-T SECONDS] DIRECTORY\n"
                "Copies photos (or videos with -v, either with -a) the user picks into DIRECTORY.\n", name);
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
