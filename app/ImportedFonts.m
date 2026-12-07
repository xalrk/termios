// See ImportedFonts.h.

#import "ImportedFonts.h"
#import <CoreText/CoreText.h>

static NSErrorDomain const ImportedFontErrorDomain = @"app.termios.imported-font";

static NSError *font_error(NSString *message) {
    return [NSError errorWithDomain:ImportedFontErrorDomain code:1 userInfo:@{NSLocalizedDescriptionKey: message}];
}

// --- Pure helpers ---

BOOL imported_font_extension_allowed(NSString *name) {
    NSString *extension = name.pathExtension.lowercaseString;
    return [extension isEqualToString:@"ttf"] || [extension isEqualToString:@"otf"] ||
            [extension isEqualToString:@"ttc"];
}

NSString *imported_font_family_problem(NSString *family) {
    if (family.length == 0)
        return @"The font has no family name.";
    if (family.length > IMPORTED_FONT_FAMILY_MAX)
        return [NSString stringWithFormat:@"The font's family name is longer than %d characters.",
                IMPORTED_FONT_FAMILY_MAX];
    NSMutableCharacterSet *refused = [NSMutableCharacterSet characterSetWithCharactersInString:@"\"'\\,;"];
    [refused formUnionWithCharacterSet:NSCharacterSet.controlCharacterSet];
    [refused formUnionWithCharacterSet:NSCharacterSet.newlineCharacterSet];
    if ([family rangeOfCharacterFromSet:refused].location != NSNotFound)
        return @"The font's family name holds quotes, a backslash, a comma, a semicolon or a control character, "
                "which the terminal cannot name.";
    if (![family isEqualToString:[family stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet]])
        return @"The font's family name starts or ends with a space.";
    NSArray<NSString *> *generic = @[@"serif", @"sans-serif", @"monospace", @"cursive", @"fantasy", @"system-ui",
            @"ui-serif", @"ui-sans-serif", @"ui-monospace", @"ui-rounded", @"emoji", @"math", @"fangsong",
            @"inherit", @"initial", @"unset", @"default"];
    if ([generic containsObject:family.lowercaseString])
        return [NSString stringWithFormat:@"The font's family name, %@, is a generic family name.", family];
    return nil;
}

NSString *imported_font_css_family(NSString *family) {
    return [NSString stringWithFormat:@"\"%@\", ui-monospace, monospace", family];
}

NSString *imported_font_first_family(NSString *family_list) {
    NSString *first = [family_list ?: @"" componentsSeparatedByString:@","].firstObject ?: @"";
    return [first stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" \"'"]];
}

NSString *imported_font_file_name(NSString *name, NSUInteger number) {
    NSString *extension = name.pathExtension.lowercaseString;
    NSString *base = name.lastPathComponent.stringByDeletingPathExtension;
    NSMutableCharacterSet *unsafe = [NSMutableCharacterSet characterSetWithCharactersInString:@"/:"];
    [unsafe formUnionWithCharacterSet:NSCharacterSet.controlCharacterSet];
    base = [[base componentsSeparatedByCharactersInSet:unsafe] componentsJoinedByString:@"_"];
    if ([base hasPrefix:@"."])
        base = [@"_" stringByAppendingString:[base substringFromIndex:1]];
    if (base.length > 100)
        base = [base substringToIndex:[base rangeOfComposedCharacterSequenceAtIndex:100].location];
    if (base.length == 0)
        base = @"font";
    if (number >= 2)
        base = [NSString stringWithFormat:@"%@-%lu", base, (unsigned long) number];
    return [base stringByAppendingPathExtension:extension.length > 0 ? extension : @"ttf"];
}

// --- Storage ---

@interface TermiosImportedFont ()
@property (readwrite, copy) NSString *family;
@property (readwrite, copy) NSString *postScriptName;
@property (readwrite) NSURL *url;
@end

@implementation TermiosImportedFont
- (NSString *)cssFamily {
    return imported_font_css_family(self.family);
}
@end

static NSURL *fonts_directory;
// The fonts in the directory, or nil until they are read again.
static NSArray<TermiosImportedFont *> *cached_fonts;
static NSMutableSet<NSString *> *registered_paths;

static NSObject *fonts_lock(void) {
    static NSObject *lock;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        lock = [NSObject new];
        registered_paths = [NSMutableSet set];
    });
    return lock;
}

NSURL *imported_fonts_directory(void) {
    @synchronized (fonts_lock()) {
        if (fonts_directory == nil) {
            NSURL *support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                                                                  inDomains:NSUserDomainMask].firstObject;
            fonts_directory = [support URLByAppendingPathComponent:@"Fonts" isDirectory:YES];
        }
        return fonts_directory;
    }
}

void imported_fonts_set_directory(NSURL *directory) {
    @synchronized (fonts_lock()) {
        fonts_directory = directory;
        cached_fonts = nil;
    }
}

// The file's first font, or nil when Core Text cannot read it as a font.
static TermiosImportedFont *read_font(NSURL *url) {
    CFArrayRef descriptors = CTFontManagerCreateFontDescriptorsFromURL((__bridge CFURLRef) url);
    if (descriptors == NULL)
        return nil;
    TermiosImportedFont *font = nil;
    if (CFArrayGetCount(descriptors) > 0) {
        CTFontDescriptorRef first = CFArrayGetValueAtIndex(descriptors, 0);
        NSString *family = CFBridgingRelease(CTFontDescriptorCopyAttribute(first, kCTFontFamilyNameAttribute));
        NSString *name = CFBridgingRelease(CTFontDescriptorCopyAttribute(first, kCTFontNameAttribute));
        if ([family isKindOfClass:NSString.class]) {
            font = [TermiosImportedFont new];
            font.family = family;
            font.postScriptName = [name isKindOfClass:NSString.class] ? name : family;
            font.url = url;
        }
    }
    CFRelease(descriptors);
    return font;
}

// With the lock held.
static NSArray<TermiosImportedFont *> *read_fonts_locked(void) {
    if (cached_fonts != nil)
        return cached_fonts;
    NSArray<NSURL *> *files = [NSFileManager.defaultManager contentsOfDirectoryAtURL:imported_fonts_directory()
            includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:nil];
    NSMutableArray<TermiosImportedFont *> *fonts = [NSMutableArray array];
    for (NSURL *file in files) {
        if (!imported_font_extension_allowed(file.lastPathComponent))
            continue;
        TermiosImportedFont *font = read_font(file);
        if (font != nil && imported_font_family_problem(font.family) == nil)
            [fonts addObject:font];
    }
    [fonts sortUsingComparator:^NSComparisonResult(TermiosImportedFont *a, TermiosImportedFont *b) {
        return [a.family localizedCaseInsensitiveCompare:b.family];
    }];
    cached_fonts = fonts;
    return fonts;
}

// The same file has one key however its URL was made (/var and
// /private/var, /tmp and /private/tmp).
static NSString *path_key(NSURL *url) {
    return url.URLByResolvingSymlinksInPath.path ?: url.path;
}

// With the lock held. NO and *message when Core Text refuses the file.
static BOOL register_locked(NSURL *url, NSString **message) {
    if ([registered_paths containsObject:path_key(url)])
        return YES;
    CFErrorRef error = NULL;
    if (!CTFontManagerRegisterFontsForURL((__bridge CFURLRef) url, kCTFontManagerScopeProcess, &error)) {
        NSError *failure = CFBridgingRelease(error);
        if (failure.code != kCTFontManagerErrorAlreadyRegistered) {
            if (message != NULL)
                *message = failure.localizedDescription ?: @"unknown error";
            return NO;
        }
    }
    [registered_paths addObject:path_key(url)];
    return YES;
}

void imported_fonts_register(void) {
    @synchronized (fonts_lock()) {
        for (TermiosImportedFont *font in read_fonts_locked()) {
            NSString *message = nil;
            if (!register_locked(font.url, &message))
                NSLog(@"imported font %@ not registered: %@", font.url.lastPathComponent, message);
        }
    }
}

NSArray<TermiosImportedFont *> *imported_fonts(void) {
    imported_fonts_register();
    @synchronized (fonts_lock()) {
        return read_fonts_locked();
    }
}

TermiosImportedFont *imported_font_for_css_family(NSString *family_list) {
    NSString *family = imported_font_first_family(family_list);
    if (family.length == 0)
        return nil;
    for (TermiosImportedFont *font in imported_fonts()) {
        if ([font.family isEqualToString:family])
            return font;
    }
    return nil;
}

TermiosImportedFont *imported_font_import(NSURL *source, NSError **error) {
    NSString *name = source.lastPathComponent;
    if (!imported_font_extension_allowed(name)) {
        *error = font_error(@"Only TrueType and OpenType fonts (.ttf, .otf and .ttc files) can be imported.");
        return nil;
    }
    NSFileManager *manager = NSFileManager.defaultManager;
    NSDictionary *attributes = [manager attributesOfItemAtPath:source.path error:nil];
    if (attributes == nil || ![attributes.fileType isEqualToString:NSFileTypeRegular]) {
        *error = font_error([NSString stringWithFormat:@"%@ cannot be read.", name]);
        return nil;
    }
    if (attributes.fileSize == 0 || attributes.fileSize > IMPORTED_FONT_MAX_BYTES) {
        *error = font_error(attributes.fileSize == 0 ? [NSString stringWithFormat:@"%@ is empty.", name] :
                [NSString stringWithFormat:@"%@ is larger than %d MB.", name, IMPORTED_FONT_MAX_BYTES >> 20]);
        return nil;
    }
    imported_fonts_register();
    @synchronized (fonts_lock()) {
        NSArray<TermiosImportedFont *> *existing = read_fonts_locked();
        if (existing.count >= IMPORTED_FONT_MAX_COUNT) {
            *error = font_error([NSString stringWithFormat:@"At most %d fonts can be imported; remove one first.",
                    IMPORTED_FONT_MAX_COUNT]);
            return nil;
        }
        NSURL *directory = imported_fonts_directory();
        [manager createDirectoryAtURL:directory withIntermediateDirectories:YES attributes:nil error:nil];
        NSURL *copy = nil;
        NSError *copyError = nil;
        for (NSUInteger number = 1; number < 1000; number++) {
            NSURL *candidate = [directory URLByAppendingPathComponent:imported_font_file_name(name, number)];
            if ([manager fileExistsAtPath:candidate.path])
                continue;
            if ([manager copyItemAtURL:source toURL:candidate error:&copyError])
                copy = candidate;
            break;
        }
        if (copy == nil) {
            *error = font_error([NSString stringWithFormat:@"%@ could not be copied: %@", name,
                    copyError.localizedDescription ?: @"no free name"]);
            return nil;
        }
        // The copy is what gets checked and kept; the source may have
        // changed since its size was read.
        NSString *problem = nil;
        NSDictionary *copied = [manager attributesOfItemAtPath:copy.path error:nil];
        TermiosImportedFont *font = nil;
        if (copied.fileSize == 0 || copied.fileSize > IMPORTED_FONT_MAX_BYTES) {
            problem = [NSString stringWithFormat:@"%@ is empty or larger than %d MB.", name,
                    IMPORTED_FONT_MAX_BYTES >> 20];
        } else if ((font = read_font(copy)) == nil) {
            problem = [NSString stringWithFormat:@"%@ is not a font that iOS can read.", name];
        } else {
            problem = imported_font_family_problem(font.family);
            for (TermiosImportedFont *other in problem == nil ? existing : @[]) {
                if ([other.family isEqualToString:font.family])
                    problem = [NSString stringWithFormat:@"A font of the family %@ is already imported; "
                            "remove it first.", font.family];
            }
        }
        NSString *message = nil;
        if (problem == nil && !register_locked(copy, &message))
            problem = [NSString stringWithFormat:@"%@ could not be registered as a font: %@", name, message];
        if (problem != nil) {
            [manager removeItemAtURL:copy error:nil];
            *error = font_error(problem);
            return nil;
        }
        cached_fonts = nil;
        return font;
    }
}

BOOL imported_font_remove(TermiosImportedFont *font, NSError **error) {
    @synchronized (fonts_lock()) {
        CTFontManagerUnregisterFontsForURL((__bridge CFURLRef) font.url, kCTFontManagerScopeProcess, NULL);
        [registered_paths removeObject:path_key(font.url)];
        cached_fonts = nil;
        return [NSFileManager.defaultManager removeItemAtURL:font.url error:error];
    }
}
