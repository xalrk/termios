#ifndef IMPORTED_FONTS_H
#define IMPORTED_FONTS_H

// Fonts imported in the font picker (Import Font…): TrueType and OpenType
// files and collections, copied into the app's own storage (Application
// Support/Fonts, which guest programs cannot reach) and registered for the
// app's process with CTFontManagerRegisterFontsForURL at each launch, the
// first time any function here other than the pure helpers is called. The
// terminal draws in a web view whose process does not see fonts registered in
// the app's process, so TerminalView serves the file to the page from the
// termios-font scheme, once per page load (exports.addFontFace in
// app/terminal). Foundation and Core
// Text only, so tests/guest-commands/app-extras.m tests it on macOS.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

#define IMPORTED_FONT_MAX_BYTES (20 * 1024 * 1024)
// Imported fonts kept at once; Import Font… is refused beyond this.
#define IMPORTED_FONT_MAX_COUNT 50
// The longest family name used as a CSS family.
#define IMPORTED_FONT_FAMILY_MAX 100

@interface TermiosImportedFont : NSObject
// The family of the file's first font, as CSS and the font picker name it.
@property (readonly, copy) NSString *family;
// The PostScript name of that font, for previews.
@property (readonly, copy) NSString *postScriptName;
@property (readonly) NSURL *url;
// The value of the font family setting that selects it.
@property (readonly, copy) NSString *cssFamily;
@end

// The imported fonts, sorted by family. Registers them first (once).
NSArray<TermiosImportedFont *> *imported_fonts(void);
// Registers the imported fonts for the process; later calls do nothing.
void imported_fonts_register(void);
// Checks and copies source (a file the user picked) into the app's storage,
// registers it, and returns it; or nil with *error saying why, and then
// nothing of it is kept: a file that iOS cannot read as a font or that does
// not register is deleted.
TermiosImportedFont *_Nullable imported_font_import(NSURL *source, NSError **error);
// Unregisters the font and deletes its file.
BOOL imported_font_remove(TermiosImportedFont *font, NSError **error);
// The imported font whose family is the first one in a CSS family list
// (the font family setting), or nil.
TermiosImportedFont *_Nullable imported_font_for_css_family(NSString *_Nullable family_list);

// The folder of imported fonts; tests point it elsewhere first.
NSURL *imported_fonts_directory(void);
void imported_fonts_set_directory(NSURL *directory);

// --- Pure helpers ---

// Whether a file name ends in .ttf, .otf or .ttc (any case).
BOOL imported_font_extension_allowed(NSString *name);
// Why a family name cannot be used as a CSS family in the setting (quotes,
// backslashes, commas, semicolons, control characters, empty, too long, or a
// generic family such as monospace that it would hide), or nil when it can.
NSString *_Nullable imported_font_family_problem(NSString *family);
// "\"FAMILY\", ui-monospace, monospace"
NSString *imported_font_css_family(NSString *family);
// The first family of a CSS family list, without quotes or spaces around it.
NSString *imported_font_first_family(NSString *_Nullable family_list);
// A file name for the copy: the picked name with "/" and control characters
// replaced, at most 100 characters before the extension, and number added
// before the extension from 2 on.
NSString *imported_font_file_name(NSString *name, NSUInteger number);

NS_ASSUME_NONNULL_END

#endif
