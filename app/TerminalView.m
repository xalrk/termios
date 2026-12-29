//
//  TerminalView.m
//  iSH
//
//  Created by Theodore Dubois on 11/3/17.
//

#import "ScrollbarView.h"
#import "TerminalView.h"
#import "TerminalKeys.h"
#import "TerminalGeometry.h"
#import "TerminalPaste.h"
#import <CoreText/CoreText.h>
#import "UserPreferences.h"
#import "UIApplication+OpenURL.h"
#import "NSObject+SaneKVO.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestCommandsSupport.h"
#import "GuestConsent.h"
#import "ImportedFonts.h"
#import "InboundFiles.h"
#define HAVE_IMPORTED_FONTS 1
#endif

#include <math.h>

#ifdef HAVE_IMPORTED_FONTS
#define IMPORTED_FONT_SCHEME @"termios-font"
#define IMPORTED_FONT_HOST @"imported"

// The page's URL of an imported font: its file name in the app's storage.
static NSURL *imported_font_page_url(TermiosImportedFont *font) {
    NSString *name = [font.url.lastPathComponent
            stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.URLPathAllowedCharacterSet];
    if (name.length == 0)
        return nil;
    return [NSURL URLWithString:[NSString stringWithFormat:@"%@://%@/%@", IMPORTED_FONT_SCHEME, IMPORTED_FONT_HOST, name]];
}

// Serves the imported fonts to the terminal pages, mapped from their files,
// instead of a base64 copy in every page's script. Only the files of the
// fonts imported in the font picker are served, found by file name.
@interface ImportedFontServer : NSObject <WKURLSchemeHandler>
@end

@implementation ImportedFontServer

- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSURL *url = task.request.URL;
    NSData *body = nil;
    NSString *type = @"font/ttf";
    if ([url.host isEqualToString:IMPORTED_FONT_HOST] && url.pathComponents.count == 2) {
        for (TermiosImportedFont *font in imported_fonts()) {
            if (![font.url.lastPathComponent isEqualToString:url.lastPathComponent])
                continue;
            body = [NSData dataWithContentsOfURL:font.url options:NSDataReadingMappedIfSafe error:nil];
            NSString *extension = font.url.pathExtension.lowercaseString;
            type = [extension isEqualToString:@"otf"] ? @"font/otf" :
                    [extension isEqualToString:@"ttc"] ? @"font/collection" : @"font/ttf";
            break;
        }
    }
    if (body == nil) {
        [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorFileDoesNotExist
                userInfo:@{NSLocalizedDescriptionKey: @"no imported font of that name"}]];
        return;
    }
    NSDictionary *headers = @{
        @"Content-Type": type,
        @"Content-Length": [NSString stringWithFormat:@"%lu", (unsigned long) body.length],
        // A font is fetched in CORS mode; the bundled page is a file URL.
        @"Access-Control-Allow-Origin": @"*",
        @"X-Content-Type-Options": @"nosniff",
        @"Cache-Control": @"no-store",
    };
    [task didReceiveResponse:[[NSHTTPURLResponse alloc] initWithURL:url statusCode:200 HTTPVersion:@"HTTP/1.1"
            headerFields:headers]];
    [task didReceiveData:body];
    [task didFinish];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task {
}

@end
#endif

void terminal_fonts_configure(WKWebViewConfiguration *configuration) {
#ifdef HAVE_IMPORTED_FONTS
    static ImportedFontServer *server;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        server = [ImportedFontServer new];
    });
    [configuration setURLSchemeHandler:server forURLScheme:IMPORTED_FONT_SCHEME];
#endif
}

struct rowcol {
    int row;
    int col;
};

@interface WeakScriptMessageHandler : NSObject <WKScriptMessageHandler>
@property (weak) id <WKScriptMessageHandler> handler;
@end
@implementation WeakScriptMessageHandler
- (instancetype)initWithHandler:(id <WKScriptMessageHandler>)handler {
    if (self = [super init]) {
        self.handler = handler;
    }
    return self;
}
- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    [self.handler userContentController:userContentController didReceiveScriptMessage:message];
}
@end

// The line and dot at one end of a selection, in a view large enough for a
// finger. It covers only the outer side of its end, so that both handles of
// a short word can be taken.
@interface TerminalSelectionHandle : UIView
@property (nonatomic, readonly) BOOL start;
@end
@implementation TerminalSelectionHandle {
    CALayer *_line;
    CALayer *_dot;
}

static const CGFloat kHandleReach = 33, kHandleOverlap = 9, kHandleDot = 11;

- (instancetype)initWithStart:(BOOL)start {
    if (self = [super initWithFrame:CGRectZero]) {
        _start = start;
        _line = [CALayer layer];
        _dot = [CALayer layer];
        _dot.cornerRadius = kHandleDot / 2;
        [self.layer addSublayer:_line];
        [self.layer addSublayer:_dot];
        self.hidden = YES;
        self.isAccessibilityElement = YES;
        self.accessibilityLabel = start ? @"Selection Start" : @"Selection End";
    }
    return self;
}

// The end is a cell edge at x, on the row between top and bottom. The dot is
// above the start and below the end, or on the other side at the edge of
// the terminal.
- (void)placeAtX:(CGFloat)x top:(CGFloat)top bottom:(CGFloat)bottom within:(CGRect)bounds {
    BOOL above = self.start ? top - kHandleDot >= CGRectGetMinY(bounds) : bottom + kHandleDot > CGRectGetMaxY(bounds);
    CGFloat middle = (top + bottom) / 2;
    CGFloat y = above ? top - kHandleReach : middle;
    CGFloat height = above ? middle - y : bottom + kHandleReach - y;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.frame = CGRectMake(self.start ? x - kHandleReach : x - kHandleOverlap, y, kHandleReach + kHandleOverlap, height);
    CGPoint origin = self.frame.origin;
    _line.frame = CGRectMake(x - 1 - origin.x, top - origin.y, 2, bottom - top);
    // Whole at the edges of the screen, too.
    CGFloat dotX = MAX(CGRectGetMinX(bounds), MIN(x - kHandleDot / 2, CGRectGetMaxX(bounds) - kHandleDot));
    _dot.frame = CGRectMake(dotX - origin.x, (above ? top - kHandleDot : bottom) - origin.y, kHandleDot, kHandleDot);
    [CATransaction commit];
}

- (void)setColor:(UIColor *)color {
    _line.backgroundColor = _dot.backgroundColor = color.CGColor;
}
@end

@class TerminalTextRange;

@interface TerminalView () <UIEditMenuInteractionDelegate, UIGestureRecognizerDelegate>

@property (nonatomic) NSMutableArray<UIKeyCommand *> *keyCommands;
@property ScrollbarView *scrollbarView;
@property UIPanGestureRecognizer *applicationScrollRecognizer;
@property CADisplayLink *momentumLink;
@property double momentumVelocity;
@property CGPoint momentumLocation;
@property (nonatomic) BOOL terminalFocused;
@property (nonatomic) BOOL updatingTerminalScroll;
@property UIEditMenuInteraction *terminalEditMenu API_AVAILABLE(ios(16.0));
@property UILongPressGestureRecognizer *selectionRecognizer;
@property TerminalSelectionHandle *startHandle;
@property TerminalSelectionHandle *endHandle;
// Where the page says the selection is ("selectionEnds"), in its own
// coordinates; nil without a selection made by touch.
@property (nullable) NSArray<NSNumber *> *selectionEnds;
// From the finger to the middle of the cell it moves, while on a handle.
@property CGPoint handleOffset;
@property (nullable) NSString *linkAtPress;
@property NSUInteger linkLookup;
@property BOOL capsLockHeld;
@property UIView *findBar;
@property UITextField *findField;
@property UILabel *findCount;
@property UIButton *findCase;
@property CGFloat pinchStartFontSize;
// The keyboard's frame in screen coordinates from its last notification
// (CGRectNull once it has hidden), for termios doctor terminal.
@property CGRect lastKeyboardFrame;
@property (copy) NSString *appliedTerminalSettings;

@property (nullable) NSString *markedText;
@property (nullable) NSString *selectedText;
@property UITextRange *markedRange;
@property UITextRange *selectedRange;
// A row of deletes without other typing: how many, when the last one came,
// and the part of the stand-in text the keyboard has selected.
@property NSUInteger deletesInRow;
@property NSTimeInterval lastDelete;
@property (nullable) TerminalTextRange *heldDeleteRange;

@property struct rowcol floatingCursor;
@property CGSize floatingCursorSensitivity;
@property CGSize actualFloatingCursorSensitivity;

@end

// Closes on Escape and moves between matches with Command+G.
@interface TerminalFindBar : UIView
@end

// --- Holding Delete ---
//
// The keyboard repeats a held Delete by characters at first and by words
// after a while, more slowly: it asks for the word before the caret, selects
// it and deletes the selection. The view does not know the text the program
// edits, so while Delete repeats it answers with a stand-in text, words of
// one length with the caret always at the end, and sends one Backspace for
// each character of the word selected. Without an answer the keyboard
// deletes one character for each of its slow steps.

#define HELD_DELETE_WORD 8      // characters, with the space before the word
#define HELD_DELETE_LENGTH (8 * HELD_DELETE_WORD)
#define HELD_DELETE_MINIMUM 6   // deletes in a row before the text is there
#define HELD_DELETE_GAP 0.8     // seconds without a delete that end the row

@interface TerminalTextPosition : UITextPosition
@property (nonatomic) NSInteger offset;
@end
@implementation TerminalTextPosition
+ (instancetype)at:(NSInteger)offset {
    if (offset < 0 || offset > HELD_DELETE_LENGTH)
        return nil;
    TerminalTextPosition *position = [self new];
    position.offset = offset;
    return position;
}
- (BOOL)isEqual:(id)other {
    return [other isKindOfClass:TerminalTextPosition.class] && ((TerminalTextPosition *) other).offset == self.offset;
}
- (NSUInteger)hash {
    return (NSUInteger) self.offset;
}
@end

@interface TerminalTextRange : UITextRange
@property (nonatomic) NSRange range;
@end
@implementation TerminalTextRange
+ (instancetype)from:(NSInteger)a to:(NSInteger)b {
    TerminalTextRange *range = [self new];
    range.range = NSMakeRange((NSUInteger) MIN(a, b), (NSUInteger) labs(b - a));
    return range;
}
- (UITextPosition *)start {
    return [TerminalTextPosition at:(NSInteger) self.range.location];
}
- (UITextPosition *)end {
    return [TerminalTextPosition at:(NSInteger) NSMaxRange(self.range)];
}
- (BOOL)isEmpty {
    return self.range.length == 0;
}
@end

static BOOL textOffset(UITextPosition *position, NSInteger *offset) {
    if (![position isKindOfClass:TerminalTextPosition.class])
        return NO;
    *offset = ((TerminalTextPosition *) position).offset;
    return YES;
}

static BOOL towardsStart(NSInteger direction) {
    return direction == UITextStorageDirectionBackward || direction == UITextLayoutDirectionLeft ||
        direction == UITextLayoutDirectionUp;
}

// The words of the stand-in text; nothing for any other position.
@interface TerminalTokenizer : UITextInputStringTokenizer
@end
@implementation TerminalTokenizer
- (BOOL)isPosition:(UITextPosition *)position atBoundary:(UITextGranularity)granularity inDirection:(UITextDirection)direction {
    NSInteger offset;
    return textOffset(position, &offset) && (granularity == UITextGranularityCharacter || offset % HELD_DELETE_WORD == 0);
}
- (BOOL)isPosition:(UITextPosition *)position withinTextUnit:(UITextGranularity)granularity inDirection:(UITextDirection)direction {
    NSInteger offset;
    return textOffset(position, &offset) && (towardsStart(direction) ? offset > 0 : offset < HELD_DELETE_LENGTH);
}
- (UITextPosition *)positionFromPosition:(UITextPosition *)position toBoundary:(UITextGranularity)granularity inDirection:(UITextDirection)direction {
    NSInteger offset, unit = granularity == UITextGranularityCharacter ? 1 : HELD_DELETE_WORD;
    if (!textOffset(position, &offset))
        return nil;
    return [TerminalTextPosition at:towardsStart(direction) ? (offset + unit - 1) / unit * unit - unit : (offset / unit + 1) * unit];
}
- (UITextRange *)rangeEnclosingPosition:(UITextPosition *)position withGranularity:(UITextGranularity)granularity inDirection:(UITextDirection)direction {
    NSInteger offset, unit = granularity == UITextGranularityCharacter ? 1 : HELD_DELETE_WORD;
    if (![self isPosition:position withinTextUnit:granularity inDirection:direction] || !textOffset(position, &offset))
        return nil;
    NSInteger start = (towardsStart(direction) ? offset - 1 : offset) / unit * unit;
    return [TerminalTextRange from:start to:start + unit];
}
@end

@implementation TerminalFindBar
- (NSArray<UIKeyCommand *> *)keyCommands {
    UIKeyCommand *close = [UIKeyCommand commandWithTitle:@"Close Find" image:nil action:@selector(closeFind:)
                                                   input:UIKeyInputEscape modifierFlags:0 propertyList:nil];
    if (@available(iOS 15, *))
        close.wantsPriorityOverSystemBehavior = YES;
    return @[close];
}
- (void)closeFind:(id)sender {
    for (UIView *view = self.superview; view != nil; view = view.superview) {
        if ([view isKindOfClass:TerminalView.class]) {
            [(TerminalView *) view hideFindBar];
            return;
        }
    }
}
@end

@implementation TerminalView {
    TerminalTokenizer *_heldDeleteTokenizer;
}
@synthesize inputDelegate;
@synthesize canBecomeFirstResponder;

- (void)awakeFromNib {
    [super awakeFromNib];
    self.inputAssistantItem.leadingBarButtonGroups = @[];
    self.inputAssistantItem.trailingBarButtonGroups = @[];

    ScrollbarView *scrollbarView = self.scrollbarView = [[ScrollbarView alloc] initWithFrame:self.bounds];
    scrollbarView.delegate = self;
    scrollbarView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    // Dragging down onto the keyboard hides it, as in Messages. The web view
    // stays in place whatever the offset (ScrollbarView), so bouncing shows
    // only on the scroll indicator; it lets the drag start, and so hide the
    // keyboard, when there is no scrollback yet.
    scrollbarView.keyboardDismissMode = [self dragKeyboardDismissMode];
    scrollbarView.alwaysBounceVertical = YES;
    scrollbarView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    self.clipsToBounds = YES;
    [self addSubview:scrollbarView];

    // Takes over from the scroll view's pan when the program handles
    // scrolling itself. Touch only: pointer and trackpad scrolling already
    // reach xterm.js as wheel events.
    [scrollbarView.panGestureRecognizer addTarget:self action:@selector(terminalPanChanged:)];

    UIPanGestureRecognizer *applicationScrollRecognizer = self.applicationScrollRecognizer =
        [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handleApplicationScroll:)];
    applicationScrollRecognizer.enabled = NO;
    [scrollbarView addGestureRecognizer:applicationScrollRecognizer];
#if USE_XTERM_RENDERER
    UILongPressGestureRecognizer *selectionGesture = self.selectionRecognizer =
        [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(selectTerminalText:)];
    selectionGesture.delegate = self;
    [self addGestureRecognizer:selectionGesture];
    self.startHandle = [self addSelectionHandle:YES];
    self.endHandle = [self addSelectionHandle:NO];
    UIPinchGestureRecognizer *pinch = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(pinchFontSize:)];
    [self addGestureRecognizer:pinch];
    if (@available(iOS 16.0, *)) {
        self.terminalEditMenu = [[UIEditMenuInteraction alloc] initWithDelegate:self];
        [self addInteraction:self.terminalEditMenu];
    }
#endif

    UserPreferences *prefs = UserPreferences.shared;
    [prefs observe:@[@"capsLockMapping", @"optionMapping", @"backtickMapEscape", @"overrideControlSpace"]
           options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_keyCommands = nil;
        });
    }];
    [prefs observe:@[@"colorScheme", @"fontFamily", @"theme", @"cursorStyle", @"blinkCursor", @"accent"]
           options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateStyle];
        });
    }];
    // A size chosen in Settings applies to every window, also to one whose
    // size was pinched before; it would seem to do nothing there otherwise.
    [prefs observe:@[@"fontSize"] options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.overrideFontSize = 0;
        });
    }];

    // Terminal settings that live outside UserPreferences.
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(terminalDefaultsChanged:)
                                               name:NSUserDefaultsDidChangeNotification object:nil];
    self.appliedTerminalSettings = [self terminalSettingsSignature];

    self.markedRange = [UITextRange new];
    self.selectedRange = [UITextRange new];

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self
               selector:@selector(applicationDidBecomeActive:)
                   name:UIApplicationDidBecomeActiveNotification
                 object:UIApplication.sharedApplication];
    // In the background WebKit soon stops the page, so the shown terminal
    // counts as hidden there and its program never waits for the page.
    [center addObserver:self selector:@selector(sceneDidEnterBackground:)
                   name:UISceneDidEnterBackgroundNotification object:nil];
    [center addObserver:self selector:@selector(voiceOverStatusChanged:)
                   name:UIAccessibilityVoiceOverStatusDidChangeNotification object:nil];
    [center addObserver:self selector:@selector(sceneWillEnterForeground:)
                   name:UISceneWillEnterForegroundNotification object:nil];
    [center addObserver:self
               selector:@selector(applicationWillResignActive:)
                   name:UIApplicationWillResignActiveNotification
                 object:UIApplication.sharedApplication];
    self.lastKeyboardFrame = CGRectNull;
    [center addObserver:self selector:@selector(keyboardFrameChanged:)
                   name:UIKeyboardDidChangeFrameNotification object:nil];
    [center addObserver:self selector:@selector(keyboardFrameChanged:)
                   name:UIKeyboardDidHideNotification object:nil];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
    self.terminal = nil;
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary<NSKeyValueChangeKey,id> *)change context:(void *)context {
    if (object == _terminal && [keyPath isEqualToString:@"applicationScroll"]) {
        [self updateApplicationScroll];
    } else if (object == _terminal) {
        if (_terminal.loaded) {
            [self installTerminalView];
            [self _updateStyle];
        } else {
            // A page that is loading again has nothing selected.
            self.selectedText = nil;
            self.selectionEnds = nil;
            [self placeSelectionHandles];
        }
    }
}

static NSString *const HANDLERS[] = {@"syncFocus", @"focus", @"newScrollHeight", @"newScrollTop", @"openLink", @"selectionChanged", @"selectionEnds", @"searchResults", @"terminalReport"};

- (void)setTerminal:(Terminal *)terminal {
    if (_terminal) {
        // Ends in the page it began in.
        if (_terminal != terminal)
            self.extensionBelow = 0;
        // The session left behind loses focus (a focus-out report, an
        // unfocused cursor).
        if (_terminal != terminal && _terminal.loaded && self.terminalInstalled)
            [_terminal.webView evaluateJavaScript:@"exports.setFocused(false); exports.clearSelection?.()" completionHandler:nil];
        [_terminal removeObserver:self forKeyPath:@"loaded"];
        [_terminal removeObserver:self forKeyPath:@"applicationScroll"];
        [self uninstallTerminalView];
    }

    _terminal = terminal;
    self.selectedText = nil;
    self.selectionEnds = nil;
    [self placeSelectionHandles];
    if (_terminal == nil) {
        [self updateApplicationScroll];
        return;
    }
    [self _updateStyle];
    [_terminal addObserver:self forKeyPath:@"loaded" options:NSKeyValueObservingOptionInitial context:nil];
    [_terminal addObserver:self forKeyPath:@"applicationScroll" options:NSKeyValueObservingOptionInitial context:nil];
    [self installTerminalView];
    // The page was told it lost the focus when it was left; a page that is
    // still loading asks once it is ready.
    if (_terminal.loaded)
        [self syncTerminalRenderFocus];
}

- (void)installTerminalView {
    UIView *superview = self.terminal.webView.superview;
    if (superview == self.scrollbarView)
        return;
    // A page has one place. A console terminal chosen in a second window
    // moves there; without this both windows would stay blank.
    for (UIView *view = superview; view != nil; view = view.superview) {
        if ([view isKindOfClass:TerminalView.class]) {
            TerminalView *other = (TerminalView *) view;
            other.terminal = nil;
            if (other.terminalTaken != nil)
                other.terminalTaken();
            break;
        }
    }

    WKWebView *webView = _terminal.webView;
    if (_terminal.loaded)
        _terminal.enableVoiceOverAnnounce = UIAccessibilityIsVoiceOverRunning();
    webView.scrollView.scrollEnabled = NO;
    webView.scrollView.delaysContentTouches = NO;
    webView.scrollView.canCancelContentTouches = NO;
    webView.scrollView.panGestureRecognizer.enabled = NO;
    id <WKScriptMessageHandler> handler = [[WeakScriptMessageHandler alloc] initWithHandler:self];
    for (int i = 0; i < sizeof(HANDLERS)/sizeof(HANDLERS[0]); i++) {
        [webView.configuration.userContentController addScriptMessageHandler:handler name:HANDLERS[i]];
    }
    webView.frame = self.bounds;
    self.opaque = webView.opaque = NO;
    webView.backgroundColor = UIColor.clearColor;
    webView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;

    self.scrollbarView.contentView = webView;
    [self.scrollbarView addSubview:webView];
    // A session can be put on screen while the app is in the background, when
    // the one before it ended. WebKit stops its page there, so its program
    // must not wait for it; sceneWillEnterForeground: marks it shown.
    UIWindowScene *scene = self.window.windowScene;
    _terminal.onScreen = scene != nil ? scene.activationState != UISceneActivationStateBackground :
        UIApplication.sharedApplication.applicationState != UIApplicationStateBackground;
}

- (void)uninstallTerminalView {
    // remove old terminal
    UIView *superview = _terminal.webView.superview;
    if (superview != self.scrollbarView)
        return;

    [_terminal.webView removeFromSuperview];
    _terminal.onScreen = NO;
    self.scrollbarView.contentView = nil;
    for (int i = 0; i < sizeof(HANDLERS)/sizeof(HANDLERS[0]); i++) {
        [_terminal.webView.configuration.userContentController removeScriptMessageHandlerForName:HANDLERS[i]];
    }
    _terminal.enableVoiceOverAnnounce = NO;
}

#pragma mark Styling

- (void)_updateStyle {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    UserPreferences *prefs = [UserPreferences shared];
    Palette *palette = prefs.palette;
    if (self.overrideAppearance != OverrideAppearanceNone) {
        palette = self.overrideAppearance == OverrideAppearanceLight ? prefs.theme.lightPalette : prefs.theme.darkPalette;
    }
    UIColor *backgroundColor = [[UIColor alloc] ish_initWithHexString:palette.backgroundColor];
    self.backgroundColor = backgroundColor;
    self.scrollbarView.backgroundColor = backgroundColor;
    if (_overrideFontSize == prefs.fontSize.doubleValue)
        _overrideFontSize = 0;
    NSMutableDictionary<NSString *, id> *themeInfo = [@{
        @"fontFamily": prefs.fontFamily,
        @"fontSize": @(self.effectiveFontSize),
        @"foregroundColor": palette.foregroundColor,
        @"backgroundColor": palette.backgroundColor,
        @"blinkCursor": @(prefs.blinkCursor),
        @"cursorShape": prefs.htermCursorShape,
        @"renderer": [NSUserDefaults.standardUserDefaults boolForKey:@"Use WebGL Renderer"] ? @"webgl" : @"canvas",
        @"inlineImages": @([NSUserDefaults.standardUserDefaults boolForKey:@"Show Inline Images"]),
        @"wrapAtWords": @([([NSUserDefaults.standardUserDefaults objectForKey:@"Wrap at Words"] ?: @YES) boolValue]),
    } mutableCopy];
    if (palette.colorPaletteOverrides) {
        themeInfo[@"colorPaletteOverrides"] = palette.colorPaletteOverrides;
    }
    [themeInfo addEntriesFromDictionary:[prefs terminalColorsForPalette:palette]];
    NSString *json = [[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:themeInfo options:0 error:nil] encoding:NSUTF8StringEncoding];
    self.terminal.bootstrapStyleJSON = json;
    if (!self.terminal.loaded)
        return;
    WKWebView *webView = self.terminal.webView;
    void (^update)(void) = ^{
        [webView evaluateJavaScript:[NSString stringWithFormat:@"exports.updateStyle(%@)", json] completionHandler:^(id result, NSError *error){
            [self updateFloatingCursorSensitivity];
        }];
    };
#ifdef HAVE_IMPORTED_FONTS
    // An imported font: the page loads it from the termios-font scheme once
    // per load, before the style that names it (the page's process cannot see
    // the app's fonts, and its bytes never pass through a script string).
    TermiosImportedFont *imported = imported_font_for_css_family(prefs.fontFamily);
    NSURL *fontURL = imported != nil ? imported_font_page_url(imported) : nil;
    NSData *argumentsJSON = fontURL != nil ?
            [NSJSONSerialization dataWithJSONObject:@[imported.family, fontURL.absoluteString] options:0 error:nil] : nil;
    if (argumentsJSON != nil) {
        NSString *arguments = [[NSString alloc] initWithData:argumentsJSON encoding:NSUTF8StringEncoding];
        arguments = [arguments substringWithRange:NSMakeRange(1, arguments.length - 2)];
        [webView evaluateJavaScript:[NSString stringWithFormat:@"exports.addFontFace ? exports.addFontFace(%@) : true",
                arguments] completionHandler:^(id result, NSError *error) {
            update();
        }];
        return;
    }
#endif
    update();
}

// Pinch to change the font size for this window, in whole points so the
// terminal is refitted only a few times per pinch. Command+0 resets it.
- (void)pinchFontSize:(UIPinchGestureRecognizer *)pinch {
    if (pinch.state == UIGestureRecognizerStateBegan) {
        self.pinchStartFontSize = self.effectiveFontSize;
        return;
    }
    if (pinch.state != UIGestureRecognizerStateChanged || self.pinchStartFontSize <= 0)
        return;
    CGFloat size = round(MIN(36, MAX(6, self.pinchStartFontSize * pinch.scale)));
    if (size != round(self.effectiveFontSize))
        self.overrideFontSize = size;
}

- (NSString *)terminalSettingsSignature {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    return [NSString stringWithFormat:@"%d%d%@", [defaults boolForKey:@"Use WebGL Renderer"], [defaults boolForKey:@"Show Inline Images"],
            [defaults objectForKey:@"Wrap at Words"] ?: @YES];
}

- (void)terminalDefaultsChanged:(NSNotification *)notification {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSString *signature = [self terminalSettingsSignature];
        if (![signature isEqualToString:self.appliedTerminalSettings]) {
            self.appliedTerminalSettings = signature;
            [self _updateStyle];
        }
    });
}

- (void)setOverrideFontSize:(CGFloat)overrideFontSize {
    _overrideFontSize = overrideFontSize;
    [self _updateStyle];
}

- (void)setOverrideAppearance:(enum OverrideAppearance)overrideAppearance {
    _overrideAppearance = overrideAppearance;
    [self _updateStyle];
}

- (CGFloat)effectiveFontSize {
    CGFloat size = self.overrideFontSize != 0 ? self.overrideFontSize : UserPreferences.shared.fontSize.doubleValue;
    return MIN(72, MAX(6, isfinite(size) ? size : 12));
}

#pragma mark Grid estimate

// The first family in the CSS font list, as a CoreText font. The bundled
// web fonts are loaded from their files; they are not registered with UIKit.
static CTFontRef createTerminalFont(NSString *familyList, CGFloat size) {
    NSString *family = [familyList componentsSeparatedByString:@","].firstObject ?: @"";
    family = [family stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" \"'"]];
    NSDictionary<NSString *, NSString *> *bundled = @{
        @"JetBrainsMono Nerd Font Mono": @"JetBrainsMonoNerdFontMono-Regular",
        @"FiraCode Nerd Font Mono": @"FiraCodeNerdFontMono-Regular",
    };
    NSURL *url = bundled[family] ? [NSBundle.mainBundle URLForResource:bundled[family] withExtension:@"ttf"] : nil;
#ifdef HAVE_IMPORTED_FONTS
    // Imported fonts are registered with the process.
    TermiosImportedFont *imported = url == nil ? imported_font_for_css_family(familyList) : nil;
    if (imported != nil)
        return CTFontCreateWithName((__bridge CFStringRef) imported.postScriptName, size, NULL);
#endif
    if (url != nil) {
        CGDataProviderRef provider = CGDataProviderCreateWithURL((__bridge CFURLRef) url);
        CGFontRef graphicsFont = provider ? CGFontCreateWithDataProvider(provider) : NULL;
        CTFontRef font = graphicsFont ? CTFontCreateWithGraphicsFont(graphicsFont, size, NULL, NULL) : NULL;
        if (graphicsFont)
            CGFontRelease(graphicsFont);
        if (provider)
            CGDataProviderRelease(provider);
        if (font)
            return font;
    }
    UIFont *font = [UIFont fontWithName:family size:size] ?: [UIFont monospacedSystemFontOfSize:size weight:UIFontWeightRegular];
    return CTFontCreateWithName((__bridge CFStringRef) font.fontName, size, NULL);
}

+ (BOOL)estimateGridForSize:(CGSize)size scale:(CGFloat)scale fontSize:(CGFloat)fontSize
                    columns:(int *)columns rows:(int *)rows {
    CTFontRef font = createTerminalFont(UserPreferences.shared.fontFamily, fontSize);
    if (font == NULL)
        return NO;
    UniChar character = 'W';
    CGGlyph glyph = 0;
    double advance = 0;
    if (CTFontGetGlyphsForCharacters(font, &character, &glyph, 1))
        advance = CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, NULL, 1);
    double height = CTFontGetAscent(font) + CTFontGetDescent(font);
    CFRelease(font);
    return terminal_grid_size(size.width, size.height, advance, height, scale, columns, rows);
}

#pragma mark Focus and scrolling

- (BOOL)terminalShouldRenderFocused {
    if (self.window == nil)
        return NO;
    if (@available(iOS 13.0, *))
        return self.window.windowScene.activationState == UISceneActivationStateForegroundActive;
    return UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
}

- (void)syncTerminalRenderFocus {
    self.terminalFocused = self.terminalShouldRenderFocused;
}

- (void)setTerminalFocused:(BOOL)terminalFocused {
    _terminalFocused = terminalFocused;
    NSString *script = terminalFocused ? @"exports.setFocused(true)" : @"exports.setFocused(false)";
    [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
}

- (BOOL)becomeFirstResponder {
    [self syncTerminalRenderFocus];
    [self reloadInputViews];
    return [super becomeFirstResponder];
}
- (BOOL)resignFirstResponder {
    // The key's release goes to whatever has the keyboard then.
    self.capsLockHeld = NO;
    [self syncTerminalRenderFocus];
    return [super resignFirstResponder];
}
- (void)windowDidBecomeKey:(NSNotification *)notif {
    [self syncTerminalRenderFocus];
}
- (void)windowDidResignKey:(NSNotification *)notif {
    [self syncTerminalRenderFocus];
}
// New output is announced only while VoiceOver runs; it costs work.
- (void)voiceOverStatusChanged:(NSNotification *)notification {
    if (self.terminalInstalled && self.terminal.loaded)
        self.terminal.enableVoiceOverAnnounce = UIAccessibilityIsVoiceOverRunning();
}

- (BOOL)terminalInstalled {
    return self.terminal != nil && self.terminal.webView.superview == self.scrollbarView;
}

- (void)sceneDidEnterBackground:(NSNotification *)notification {
    if (notification.object == self.window.windowScene && self.terminalInstalled)
        self.terminal.onScreen = NO;
}

- (void)sceneWillEnterForeground:(NSNotification *)notification {
    if (notification.object == self.window.windowScene && self.terminalInstalled)
        self.terminal.onScreen = YES;
}

- (void)applicationDidBecomeActive:(NSNotification *)notif {
    [self syncTerminalRenderFocus];
}
- (void)applicationWillResignActive:(NSNotification *)notif {
    self.capsLockHeld = NO;
    self.terminalFocused = NO;
}

- (IBAction)loseFocus:(id)sender {
    [self resignFirstResponder];
}

- (void)willMoveToWindow:(UIWindow *)newWindow {
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    if (self.window != nil) {
        [center removeObserver:self
                          name:UIWindowDidBecomeKeyNotification
                        object:self.window];
        [center removeObserver:self
                          name:UIWindowDidResignKeyNotification
                        object:self.window];
    }
    if (newWindow != nil) {
        [center addObserver:self
                   selector:@selector(windowDidBecomeKey:)
                       name:UIWindowDidBecomeKeyNotification
                     object:newWindow];
        [center addObserver:self
                   selector:@selector(windowDidResignKey:)
                       name:UIWindowDidResignKeyNotification
                     object:newWindow];
    }
}

- (void)didMoveToWindow {
    [super didMoveToWindow];
    // Installed before there was a window, the terminal went by the app's
    // state; now the window's own is known.
    UIWindowScene *scene = self.window.windowScene;
    if (scene != nil && self.terminalInstalled)
        self.terminal.onScreen = scene.activationState != UISceneActivationStateBackground;
}

- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    if ([message.name isEqualToString:@"syncFocus"]) {
        [self syncTerminalRenderFocus];
    } else if ([message.name isEqualToString:@"focus"]) {
        if (!self.isFirstResponder) {
            [self becomeFirstResponder];
        }
    } else if ([message.name isEqualToString:@"newScrollHeight"]) {
        if (![message.body isKindOfClass:NSNumber.class])
            return;
        CGFloat newHeight = [message.body doubleValue];
        if (!isfinite(newHeight) || newHeight < 0)
            return;
        self.updatingTerminalScroll = YES;
        self.scrollbarView.contentSize = CGSizeMake(0, newHeight);
        self.updatingTerminalScroll = NO;
    } else if ([message.name isEqualToString:@"newScrollTop"]) {
        if (![message.body isKindOfClass:NSNumber.class])
            return;
        CGFloat newOffset = [message.body doubleValue];
        if (!isfinite(newOffset) || newOffset < 0)
            return;
        if (self.extensionBelow > 0) {
            // With its extra rows the page ends sooner than the drag's
            // scroll position; it stays there until the drag gets to it.
            self.scrollbarView.contentMaximumTop = newOffset;
            return;
        }
        newOffset = MIN(newOffset, MAX(0, self.scrollbarView.contentSize.height - self.scrollbarView.bounds.size.height));
        if (self.scrollbarView.contentOffset.y == newOffset)
            return;
        self.updatingTerminalScroll = YES;
        [self.scrollbarView setContentOffset:CGPointMake(0, newOffset) animated:NO];
        self.updatingTerminalScroll = NO;
    } else if ([message.name isEqualToString:@"openLink"]) {
        // A tapped link: shown in full before anything opens.
        if ([message.body isKindOfClass:NSString.class])
            [self confirmOpenLink:message.body];
    } else if ([message.name isEqualToString:@"selectionChanged"]) {
        if ([message.body isKindOfClass:NSString.class])
            self.selectedText = message.body;
    } else if ([message.name isEqualToString:@"selectionEnds"]) {
        NSArray *ends = [message.body isKindOfClass:NSArray.class] && [message.body count] == 6 ? message.body : nil;
        for (id value in ends) {
            if (![value isKindOfClass:NSNumber.class] || !isfinite([value doubleValue]))
                return;
        }
        self.selectionEnds = ends;
        [self placeSelectionHandles];
        if (@available(iOS 16.0, *)) {
            if (ends != nil)
                [self.terminalEditMenu updateVisibleMenuPositionAnimated:NO];
        }
    }
    if ([message.name isEqualToString:@"terminalReport"]) {
        if ([message.body isKindOfClass:NSDictionary.class])
            [self answerTerminalReport:message.body];
        return;
    }
    if ([message.name isEqualToString:@"searchResults"]) {
        NSArray *body = [message.body isKindOfClass:NSArray.class] ? message.body : nil;
        if (body.count == 2 && [body[0] isKindOfClass:NSNumber.class] && [body[1] isKindOfClass:NSNumber.class])
            [self showFindIndex:[body[0] integerValue] count:[body[1] integerValue]];
    }
}

- (void)scrollViewDidScroll:(UIScrollView *)scrollView {
    // Terminal output updates the indicator, not the user's scroll position;
    // neither does UIKit keeping the offset in range while the view resizes.
    if (self.updatingTerminalScroll || self.scrollbarView.adjustingLayout)
        return;
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.newScrollTop(%f)", scrollView.contentOffset.y] completionHandler:nil];
}

- (void)terminalPanChanged:(UIPanGestureRecognizer *)recognizer {
    switch (recognizer.state) {
        case UIGestureRecognizerStateBegan:
            if (self.dragChanged)
                self.dragChanged(YES);
            break;
        case UIGestureRecognizerStateChanged:
            if (self.dragMoved)
                self.dragMoved([recognizer locationInView:nil]);
            break;
        case UIGestureRecognizerStateEnded:
        case UIGestureRecognizerStateCancelled:
        case UIGestureRecognizerStateFailed:
            if (self.dragChanged)
                self.dragChanged(NO);
            break;
        default:
            break;
    }
}

- (void)placeMask {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.layer.mask.frame = CGRectMake(0, 0, self.bounds.size.width, self.bounds.size.height + self.extensionBelow);
    [CATransaction commit];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    if (self.layer.mask != nil)
        [self placeMask];
}

- (void)setExtensionBelow:(CGFloat)extension {
    if (extension == _extensionBelow)
        return;
    BOOL starts = _extensionBelow == 0;
    _extensionBelow = extension;
    // The page keeps the row at the top through both resizes.
    if (starts)
        [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.holdTop?.(%f)", MAX(0, self.scrollbarView.contentOffset.y)]
                                completionHandler:nil];
    else if (extension == 0)
        [self.terminal.webView evaluateJavaScript:@"exports.releaseTop?.()" completionHandler:nil];
    // Open at the bottom only: the page can stick out at the top as well.
    self.clipsToBounds = extension == 0;
    if (extension > 0) {
        CALayer *mask = [CALayer layer];
        mask.backgroundColor = UIColor.blackColor.CGColor;
        self.layer.mask = mask;
        [self placeMask];
    } else {
        self.layer.mask = nil;
    }
    self.scrollbarView.contentExtension = extension;
    [self.scrollbarView layoutIfNeeded];
}

// Since iOS 16 the plain interactive mode hides only the keyboard: the key
// bar (the input accessory view) stays docked at the bottom of the screen
// and the terminal keeps the keyboard focus, as with a hardware keyboard.
// The accessory mode takes the key bar down with the keyboard and ends the
// focus, so a drag leaves no half-hidden keyboard behind.
- (UIScrollViewKeyboardDismissMode)dragKeyboardDismissMode {
    if (@available(iOS 16.0, *))
        return UIScrollViewKeyboardDismissModeInteractiveWithAccessory;
    return UIScrollViewKeyboardDismissModeInteractive;
}

- (void)updateApplicationScroll {
    BOOL applicationScroll = self.terminal.applicationScroll;
    self.scrollbarView.scrollEnabled = !applicationScroll;
    // A program that takes the swipes keeps the keyboard where it is.
    self.scrollbarView.keyboardDismissMode = applicationScroll ?
        UIScrollViewKeyboardDismissModeNone : [self dragKeyboardDismissMode];
    self.applicationScrollRecognizer.enabled = applicationScroll;
    if (!applicationScroll)
        [self stopMomentum];
}

- (void)handleApplicationScroll:(UIPanGestureRecognizer *)recognizer {
    WKWebView *webView = self.terminal.webView;
    switch (recognizer.state) {
        case UIGestureRecognizerStateBegan:
            [self stopMomentum];
            return;
        case UIGestureRecognizerStateChanged:
            break;
        case UIGestureRecognizerStateEnded:
            // Dragging the content up scrolls down, as in the scroll view.
            [self startMomentumWithVelocity:-[recognizer velocityInView:webView].y
                                   location:[recognizer locationInView:webView]];
            return;
        default:
            [self stopMomentum];
            return;
    }
    CGPoint translation = [recognizer translationInView:webView];
    [recognizer setTranslation:CGPointZero inView:webView];
    [self sendApplicationScroll:-translation.y location:[recognizer locationInView:webView]];
}

- (void)sendApplicationScroll:(double)deltaY location:(CGPoint)location {
    if (!self.terminal.loaded)
        return;
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.applicationScroll?.(%f, %f, %f)",
                                               deltaY, location.x, location.y]
                            completionHandler:nil];
}

// Keeps scrolling after a flick, slowing down like a scroll view.
- (void)startMomentumWithVelocity:(double)velocity location:(CGPoint)location {
    [self stopMomentum];
    self.momentumVelocity = velocity;
    self.momentumLocation = location;
    // No gliding when the user asked for less motion.
    if (fabs(velocity) < 100 || UIAccessibilityIsReduceMotionEnabled())
        return;
    self.momentumLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(momentumFrame:)];
    [self.momentumLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)momentumFrame:(CADisplayLink *)link {
    double velocity = self.momentumVelocity;
    double distance = terminal_momentum_step(&velocity, link.targetTimestamp - link.timestamp);
    self.momentumVelocity = velocity;
    if (distance != 0)
        [self sendApplicationScroll:distance location:self.momentumLocation];
    if (velocity == 0)
        [self stopMomentum];
}

- (void)stopMomentum {
    [self.momentumLink invalidate];
    self.momentumLink = nil;
    self.momentumVelocity = 0;
}

- (void)setKeyboardAppearance:(UIKeyboardAppearance)keyboardAppearance {
    BOOL needsFirstResponderDance = self.isFirstResponder && _keyboardAppearance != keyboardAppearance;
    if (needsFirstResponderDance) {
        [self resignFirstResponder];
    }
    _keyboardAppearance = keyboardAppearance;
    if (needsFirstResponderDance) {
        [self becomeFirstResponder];
    }
    if (keyboardAppearance == UIKeyboardAppearanceLight) {
        self.scrollbarView.indicatorStyle = UIScrollViewIndicatorStyleBlack;
    } else {
        self.scrollbarView.indicatorStyle = UIScrollViewIndicatorStyleWhite;
    }
}

#pragma mark Layout report

- (void)keyboardFrameChanged:(NSNotification *)notification {
    if ([notification.name isEqualToString:UIKeyboardDidHideNotification])
        self.lastKeyboardFrame = CGRectNull;
    else
        self.lastKeyboardFrame = [notification.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
}

static NSString *reportRect(CGRect rect) {
    if (CGRectIsNull(rect))
        return @"none";
    return [NSString stringWithFormat:@"x %.1f y %.1f, %.1f x %.1f (bottom %.1f)", rect.origin.x, rect.origin.y,
            rect.size.width, rect.size.height, CGRectGetMaxY(rect)];
}

static NSString *reportValue(id value) {
    if (value == nil || value == NSNull.null)
        return @"none";
    if ([value isKindOfClass:NSArray.class]) {
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        for (id item in value)
            [parts addObject:reportValue(item)];
        return [parts componentsJoinedByString:@", "];
    }
    if ([value isKindOfClass:NSNumber.class])
        return [NSString stringWithFormat:@"%g", [value doubleValue]];
    if ([value isKindOfClass:NSString.class]) {
        NSString *text = value;
        return [[text componentsSeparatedByCharactersInSet:NSCharacterSet.controlCharacterSet] componentsJoinedByString:@" "];
    }
    return @"?";
}

// A view's frame in its window's coordinates; for a view in another window
// (the key bar is in the keyboard's), through the screen's.
- (CGRect)windowFrameOf:(UIView *)view {
    UIWindow *window = self.window;
    if (view == nil || view.window == nil || window == nil)
        return CGRectNull;
    if (view.window == window)
        return [view convertRect:view.bounds toView:nil];
    UIScreen *screen = window.screen;
    CGRect onScreen = [view convertRect:view.bounds toCoordinateSpace:screen.coordinateSpace];
    return [window convertRect:onScreen fromCoordinateSpace:screen.coordinateSpace];
}

// The answer to the page's OSC 6973 query: device, views, keyboard and the
// page's own sizes, in the window's points. No names, nothing typed.
- (void)answerTerminalReport:(NSDictionary *)page {
    NSMutableArray<NSString *> *lines = [NSMutableArray arrayWithObject:@"Termios terminal report 1"];
    UIDevice *device = UIDevice.currentDevice;
    NSString *idiom = device.userInterfaceIdiom == UIUserInterfaceIdiomPad ? @"iPad" :
            device.userInterfaceIdiom == UIUserInterfaceIdiomPhone ? @"iPhone" : @"other";
    [lines addObject:[NSString stringWithFormat:@"system: iOS %@ on an %@", device.systemVersion, idiom]];
    UIWindow *window = self.window;
    UIScreen *screen = window.screen ?: UIScreen.mainScreen;
    UIEdgeInsets safe = window.safeAreaInsets;
    [lines addObject:[NSString stringWithFormat:@"screen: %.1f x %.1f at %gx; window %@; safe area top %.1f bottom %.1f",
            screen.bounds.size.width, screen.bounds.size.height, screen.scale, reportRect(window.frame), safe.top, safe.bottom]];
    UITextInputMode *mode = self.textInputMode;
    NSString *modeClass = mode != nil ? NSStringFromClass(mode.class) : @"none";
    NSString *kind = mode == nil ? @"none" : [modeClass containsString:@"Extension"] ? @"third-party" : @"system";
    [lines addObject:[NSString stringWithFormat:@"keyboard focus: %@; input mode class %@ (%@)",
            self.isFirstResponder ? @"terminal" : @"elsewhere", modeClass, kind]];
    CGRect keyboard = self.lastKeyboardFrame;
    if (!CGRectIsNull(keyboard) && window != nil)
        keyboard = [window convertRect:keyboard fromCoordinateSpace:screen.coordinateSpace];
    [lines addObject:[NSString stringWithFormat:@"keyboard (last notification): %@", reportRect(keyboard)]];
    [lines addObject:[NSString stringWithFormat:@"key bar: %@", reportRect([self windowFrameOf:self.inputAccessoryView])]];
    for (UIResponder *responder = self.nextResponder; responder != nil; responder = responder.nextResponder) {
        if ([responder conformsToProtocol:@protocol(TerminalLayoutReporting)]) {
            [lines addObjectsFromArray:[(id<TerminalLayoutReporting>) responder terminalLayoutReportLines]];
            break;
        }
    }
    [lines addObject:[NSString stringWithFormat:@"terminal view: %@", reportRect([self windowFrameOf:self])]];
    ScrollbarView *scroll = self.scrollbarView;
    [lines addObject:[NSString stringWithFormat:@"scrolling: %@; content height %.1f, offset %.1f of at most %.1f; "
            "swipe down hides the keyboard: %@; full-screen program scrolling: %@",
            scroll.scrollEnabled ? @"on" : @"off", scroll.contentSize.height, scroll.contentOffset.y,
            MAX(0, scroll.contentSize.height - scroll.bounds.size.height),
            scroll.keyboardDismissMode == UIScrollViewKeyboardDismissModeNone ? @"no" :
                scroll.keyboardDismissMode == UIScrollViewKeyboardDismissModeInteractive ? @"yes, keyboard only" :
                @"yes, with the key bar",
            self.applicationScrollRecognizer.enabled ? @"on" : @"off"]];
    WKWebView *webView = self.terminal.webView;
    [lines addObject:[NSString stringWithFormat:@"web view: %@; its own offset %.1f, inset bottom %.1f",
            reportRect([self windowFrameOf:webView]), webView.scrollView.contentOffset.y,
            webView.scrollView.adjustedContentInset.bottom]];
    for (NSString *key in [page.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        if ([key isKindOfClass:NSString.class])
            [lines addObject:[NSString stringWithFormat:@"page %@: %@", reportValue(key), reportValue(page[key])]];
    }
    NSData *text = [[[lines componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    NSString *reply = [NSString stringWithFormat:@"\033]6973;%@\a", [text base64EncodedStringWithOptions:0]];
    [self.terminal sendInput:[reply dataUsingEncoding:NSUTF8StringEncoding]];
}

#pragma mark Keyboard Input

// implementing these makes a keyboard pop up when this view is first responder

static BOOL consumeStickyKey(UIButton *key) {
    if (key == nil)
        return NO;
    if (key.highlighted)
        key.selected = YES;
    if (!key.selected)
        return NO;
    if (!key.highlighted)
        key.selected = NO;
    return YES;
}

- (unsigned)consumeStickyModifiers {
    unsigned modifiers = 0;
    if (consumeStickyKey(self.controlKey))
        modifiers |= TerminalModControl;
    if (consumeStickyKey(self.altKey))
        modifiers |= TerminalModAlt;
    return modifiers;
}

- (void)sendKey:(TerminalKey)key modifiers:(unsigned)modifiers {
    NSString *sequence = [self sequenceForKey:key modifiers:modifiers];
    if (sequence != nil)
        [self sendString:sequence];
}

// Keyboards insert whole texts too: a clipboard panel, scanned text, a text
// replacement. One with line breaks is a paste like any other.
- (void)insertText:(NSString *)text {
    NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (terminal_insertion_is_paste(utf8.bytes, utf8.length)) {
        self.markedText = nil;
        self.deletesInRow = 0;
        self.heldDeleteRange = nil;
        [self pasteText:text];
        return;
    }
    [self insertConfirmedText:text];
}

- (void)insertConfirmedText:(NSString *)text {
    self.markedText = nil;
    self.deletesInRow = 0;
    self.heldDeleteRange = nil;
    if (text.length == 0)
        return;

    unsigned modifiers = [self consumeStickyModifiers];
    if ((modifiers & (TerminalModControl | TerminalModAlt)) && [self sendCharacter:text modifiers:modifiers])
        return;

    text = [text stringByReplacingOccurrencesOfString:@"\n" withString:@"\r"];
    if (modifiers & TerminalModAlt)
        text = [@"\x1b" stringByAppendingString:text];
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    [self sendUserInput:data];
}

// Typed input brings a terminal that was scrolled back to its last line, as
// terminals do. Answers the app sends for the page do not come this way.
- (void)sendUserInput:(NSData *)data {
    ScrollbarView *scroll = self.scrollbarView;
    if (scroll.scrollEnabled && scroll.contentOffset.y < scroll.contentSize.height - scroll.bounds.size.height - 0.5)
        [self.terminal.webView evaluateJavaScript:@"exports.scrollToBottom()" completionHandler:nil];
    if (self.terminal.endedInput != nil) {
        self.terminal.endedInput(data);
        return;
    }
    self.terminal.userTyped = YES;
    [self.terminal sendInput:data];
}

// Sends one character typed with modifiers, encoded for the keyboard
// protocol the program asked for. Returns NO if text is not one character.
- (BOOL)sendCharacter:(NSString *)text modifiers:(unsigned)modifiers {
    NSData *utf32 = [text dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
    if (utf32.length != 4)
        return NO;
    uint32_t character;
    memcpy(&character, utf32.bytes, sizeof(character));
    switch (character) {
        case '\r': case '\n': [self sendKey:TerminalKeyEnter modifiers:modifiers]; return YES;
        case '\t': [self sendKey:TerminalKeyTab modifiers:modifiers]; return YES;
        case 0x7f: [self sendKey:TerminalKeyBackspace modifiers:modifiers]; return YES;
        case 0x1b: [self sendKey:TerminalKeyEscape modifiers:modifiers]; return YES;
    }
    uint32_t base = character, shifted = 0;
    if (character >= 'A' && character <= 'Z') {
        base = character - 'A' + 'a';
        shifted = character;
        modifiers |= TerminalModShift;
    } else if (character >= 'a' && character <= 'z') {
        shifted = character - 'a' + 'A';
    }
    TerminalKeyMode mode = [self keyMode];
    char bytes[TERMINAL_KEY_BUFFER];
    size_t length = terminal_encode_text_key(base, shifted, modifiers, &mode, bytes, sizeof(bytes));
    if (length > 0)
        [self sendUserInput:[NSData dataWithBytes:bytes length:length]];
    return YES;
}

- (TerminalKeyMode)keyMode {
    TerminalKeyMode mode = {
        .applicationCursor = self.terminal.applicationCursor,
        .kittyFlags = self.terminal.kittyKeyboardFlags,
        .modifyOtherKeys = self.terminal.modifyOtherKeys,
    };
    return mode;
}

- (void)deleteBackward {
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    NSUInteger count = self.deleteIsHeld ? self.heldDeleteRange.range.length : 0;
    NSUInteger row = now - self.lastDelete < HELD_DELETE_GAP ? self.deletesInRow + 1 : 1;
    [self insertText:@"\x7f"];
    if (count > 1)
        [self sendUserInput:[[@"" stringByPaddingToLength:count - 1 withString:@"\x7f" startingAtIndex:0]
                dataUsingEncoding:NSUTF8StringEncoding]];
    self.deletesInRow = row;
    self.lastDelete = now;
}

- (BOOL)deleteIsHeld {
    return self.deletesInRow >= HELD_DELETE_MINIMUM &&
        NSProcessInfo.processInfo.systemUptime - self.lastDelete < HELD_DELETE_GAP;
}

// Only while Delete is held; otherwise there is no text to find words in.
- (id<UITextInputTokenizer>)tokenizer {
    if (!self.deleteIsHeld)
        return nil;
    if (_heldDeleteTokenizer == nil)
        _heldDeleteTokenizer = [[TerminalTokenizer alloc] initWithTextInput:self];
    return _heldDeleteTokenizer;
}

- (BOOL)hasText {
    return YES; // it's always ok to send a "delete"
}

#pragma mark IME Input and Selection

- (void)setMarkedText:(nullable NSString *)markedText selectedRange:(NSRange)selectedRange {
    // An emptied composition is over.
    self.markedText = markedText.length > 0 ? markedText : nil;
}

// Sends text still being composed as it stands, and tells the keyboard that
// the composition is over: a key of the key bar or a paste comes after it.
- (void)commitMarkedText {
    NSString *text = self.markedText;
    if (text == nil)
        return;
    [self.inputDelegate textWillChange:self];
    self.markedText = nil;
    [self.inputDelegate textDidChange:self];
    NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (terminal_insertion_is_paste(utf8.bytes, utf8.length))
        [self pasteText:text];
    else
        [self sendUserInput:utf8];
}

- (void)unmarkText {
    [self insertText:self.markedText];
}

- (UITextRange *)markedTextRange {
    if (self.markedText != nil)
        return self.markedRange;
    return nil;
}

// The only reason to have this selected range is to prevent the "speak selection" context action from failing to get the current selection and falling back on calling copy:. It doesn't even have to work, it seems...

- (UITextRange *)selectedTextRange {
    if (self.deleteIsHeld)
        return self.heldDeleteRange ?: [TerminalTextRange from:HELD_DELETE_LENGTH to:HELD_DELETE_LENGTH];
    return self.selectedRange;
}

- (NSString *)textInRange:(UITextRange *)range {
    if (range == self.markedRange)
        return self.markedText;
    if (range == self.selectedRange)
        return @"";
    if ([range isKindOfClass:TerminalTextRange.class]) {
        NSString *text = [@"" stringByPaddingToLength:HELD_DELETE_LENGTH withString:@" wwwwwww" startingAtIndex:0];
        return [text substringWithRange:((TerminalTextRange *) range).range];
    }
    return nil;
}

- (id)insertDictationResultPlaceholder {
    return @"";
}
- (void)removeDictationResultPlaceholder:(id)placeholder willInsertResult:(BOOL)willInsertResult {
}

#pragma mark Keyboard Actions

- (void)paste:(id)sender {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    // Asked without reading the clipboard, so iOS shows no question of its own.
    if (!UIPasteboard.generalPasteboard.hasStrings && !UIPasteboard.generalPasteboard.hasURLs) {
        inbound_files_show_notice(@"The clipboard holds no text");
        return;
    }
#endif
    [self pasteText:UIPasteboard.generalPasteboard.string];
}

// Pastes text that did not come from the clipboard (a drop, for example)
// with the same safeguards as a paste; the clipboard is not touched.
- (void)pasteText:(NSString *)string {
    if (string.length == 0)
        return;
    [self pasteText:string into:self.terminal bracketed:self.terminal.bracketedPaste];
}

- (void)pasteText:(NSString *)string into:(Terminal *)terminal bracketed:(BOOL)bracketed {
    // A program without bracketed paste takes line breaks as Enter, so a
    // multi-line paste could run commands; ask first unless turned off.
    NSData *utf8 = [string dataUsingEncoding:NSUTF8StringEncoding];
    id confirm = [NSUserDefaults.standardUserDefaults objectForKey:@"Confirm Multi-line Paste"];
    // In bracketed mode escape characters are removed from the paste; text
    // that holds them is unusual enough to show first.
    BOOL risky = bracketed ? terminal_paste_has_escapes(utf8.bytes, utf8.length)
                           : terminal_paste_needs_confirmation(utf8.bytes, utf8.length);
    if ((confirm == nil || [confirm boolValue]) && risky) {
        [self confirmPaste:string utf8:utf8 into:terminal bracketed:bracketed];
        return;
    }
    [self deliverPaste:string into:terminal bracketed:bracketed];
}

- (void)confirmPaste:(NSString *)string utf8:(NSData *)utf8 into:(Terminal *)terminal bracketed:(BOOL)bracketed {
    const size_t previewChars = 300;
    NSMutableData *preview = [NSMutableData dataWithLength:4 * previewChars + 4];
    size_t previewLength = terminal_paste_preview(utf8.bytes, utf8.length, previewChars, preview.mutableBytes);
    preview.length = previewLength;
    NSString *previewText = [[NSString alloc] initWithData:preview encoding:NSUTF8StringEncoding] ?: @"";
    size_t lines = terminal_paste_lines(utf8.bytes, utf8.length);
    NSString *title = bracketed ? @"Paste Escape Characters?" :
        lines > 1 ? [NSString stringWithFormat:@"Paste %zu Lines?", lines] :
        lines == 1 ? @"Paste 1 Line?" : @"Paste Control Characters?";
    NSString *message = [NSString stringWithFormat:@"%@\n\n%@", bracketed ?
                         @"The text holds escape characters, which could act as terminal commands; they will be left out." :
                         @"The program has not asked for pasted text, so line breaks act as Enter and may run commands.",
                         previewText];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message
                                                            preferredStyle:UIAlertControllerStyleAlert];
    __weak TerminalView *weakSelf = self;
    [alert addAction:[UIAlertAction actionWithTitle:@"Paste" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        [weakSelf deliverPaste:string into:terminal bracketed:bracketed];
    }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Paste as One Line" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        NSMutableData *line = [NSMutableData dataWithLength:utf8.length];
        line.length = terminal_paste_one_line(utf8.bytes, utf8.length, line.mutableBytes);
        NSString *oneLine = [[NSString alloc] initWithData:line encoding:NSUTF8StringEncoding];
        if (oneLine.length > 0)
            [weakSelf deliverPaste:oneLine into:terminal bracketed:bracketed];
    }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [self presentAlert:alert];
}

// Into the terminal the paste was meant for, in the mode the question went
// by. Another session can be on screen by now, when that one ended.
- (void)deliverPaste:(NSString *)string into:(Terminal *)terminal bracketed:(BOOL)bracketed {
    if (terminal != self.terminal) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
        inbound_files_show_notice(@"Not pasted: the session it was meant for is no longer on screen");
#endif
        return;
    }
    if (terminal.endedInput != nil)
        return;
    terminal.userTyped = YES;
    // The web view knows the program's mode at this moment.
    NSData *json = terminal.loaded ? [NSJSONSerialization dataWithJSONObject:@[string, @(bracketed)] options:0 error:nil] : nil;
    if (json == nil) {
        [self sendPastedText:string into:terminal bracketed:bracketed];
        return;
    }
    NSString *args = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    __weak TerminalView *weakSelf = self;
    [terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.paste.apply(null, %@)", args]
                       completionHandler:^(id result, NSError *error) {
        // The mode changed since the question was decided: decide it again.
        if ([result isEqual:@"mode"])
            [weakSelf pasteText:string into:terminal bracketed:!bracketed];
        else if (error != nil || ![result isKindOfClass:NSNumber.class] || ![result boolValue])
            [weakSelf sendPastedText:string into:terminal bracketed:bracketed];
    }];
}

- (void)sendPastedText:(NSString *)string into:(Terminal *)terminal bracketed:(BOOL)bracketed {
    NSData *utf8 = [string dataUsingEncoding:NSUTF8StringEncoding];
    NSMutableData *data = [NSMutableData dataWithLength:utf8.length + 2 * TERMINAL_PASTE_MARKER_LENGTH];
    data.length = terminal_prepare_paste(utf8.bytes, utf8.length, bracketed, data.mutableBytes);
    [terminal sendInput:data];
}

- (void)copy:(id)sender {
    [self copySelectionThen:nil];
}

- (void)copySelectionThen:(void (^)(void))copied {
    [self.terminal.webView evaluateJavaScript:@"exports.copy()" completionHandler:^(id result, NSError *error) {
        if (error != nil || ![result isKindOfClass:NSString.class] || [result length] == 0)
            return;
        UIPasteboard.generalPasteboard.string = result;
        if (copied)
            copied();
    }];
}

- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
#if USE_XTERM_RENDERER
    if (action == @selector(copy:))
        return self.selectedText.length > 0;
    if (action == @selector(selectAll:))
        return self.terminal.loaded;
#endif
    return [super canPerformAction:action withSender:sender];
}

- (void)selectAll:(id)sender {
    [self.terminal.webView evaluateJavaScript:@"exports.selectAll?.()" completionHandler:nil];
}

- (void)selectTerminalText:(UILongPressGestureRecognizer *)gesture {
    if (!self.terminal.loaded) {
        // The page went away under the finger; scrolling must come back.
        [self updateApplicationScroll];
        return;
    }
    CGPoint point = [gesture locationInView:self.terminal.webView];
    if (gesture.state == UIGestureRecognizerStateBegan || gesture.state == UIGestureRecognizerStateChanged) {
        self.scrollbarView.scrollEnabled = NO;
        if (gesture.state == UIGestureRecognizerStateBegan) {
            [self stopMomentum];
            [self findLinkAtPoint:point];
        }
        NSString *method = gesture.state == UIGestureRecognizerStateBegan ? @"beginSelection" : @"extendSelection";
        NSString *script = [NSString stringWithFormat:@"exports.%@(%f,%f)", method, point.x, point.y];
        [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
    } else if (gesture.state == UIGestureRecognizerStateEnded) {
        [self updateApplicationScroll];
        [self showEditMenuAtPoint:[gesture locationInView:self]];
    } else if (gesture.state == UIGestureRecognizerStateCancelled || gesture.state == UIGestureRecognizerStateFailed) {
        [self updateApplicationScroll];
    }
}

- (void)showEditMenuAtPoint:(CGPoint)point {
    if (@available(iOS 16.0, *)) {
        // This menu needs no keyboard focus, so selecting with the keyboard
        // hidden leaves it hidden.
        [self.terminalEditMenu presentEditMenuWithConfiguration:[UIEditMenuConfiguration configurationWithIdentifier:nil sourcePoint:point]];
    } else {
        [self becomeFirstResponder];
        [UIMenuController.sharedMenuController showMenuFromView:self rect:CGRectMake(point.x, point.y, 1, 1)];
    }
}

- (BOOL)touchIsOnTerminal:(UITouch *)touch {
    return [touch.view isDescendantOfView:self.scrollbarView];
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer shouldReceiveTouch:(UITouch *)touch {
    return gestureRecognizer != self.selectionRecognizer || [self touchIsOnTerminal:touch];
}

#pragma mark Selection handles

- (TerminalSelectionHandle *)addSelectionHandle:(BOOL)start {
    TerminalSelectionHandle *handle = [[TerminalSelectionHandle alloc] initWithStart:start];
    [self addSubview:handle];
    // Takes hold at once, so that no other gesture gets the touch first.
    UILongPressGestureRecognizer *drag = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(dragSelectionHandle:)];
    drag.minimumPressDuration = 0;
    [handle addGestureRecognizer:drag];
    return handle;
}

- (void)placeSelectionHandles {
    NSArray<NSNumber *> *ends = self.selectionEnds;
    WKWebView *webView = self.terminal.webView;
    CGRect bounds = self.bounds;
    CGFloat height = ends != nil ? ends[5].doubleValue : 0;
    UIColor *color = [UserPreferences.shared accentColorOnDarkBackground:UserPreferences.shared.keyboardAppearance != UIKeyboardAppearanceLight] ?: UIColor.systemBlueColor;
    for (TerminalSelectionHandle *handle in @[self.startHandle, self.endHandle]) {
        // A hidden view would end the drag that moves it; an end that has
        // scrolled away stays where it was while a finger holds it.
        BOOL held = handle.gestureRecognizers.firstObject.state == UIGestureRecognizerStateChanged;
        if (ends == nil || webView.superview == nil) {
            handle.hidden = YES;
            continue;
        }
        NSUInteger at = handle.start ? 0 : 2;
        CGPoint top = [self convertPoint:CGPointMake(ends[at].doubleValue, ends[at + 1].doubleValue) fromView:webView];
        BOOL visible = top.y + height / 2 > CGRectGetMinY(bounds) && top.y + height / 2 < CGRectGetMaxY(bounds);
        handle.hidden = !visible && !held;
        if (!visible)
            continue;
        [handle setColor:color];
        [handle placeAtX:top.x top:top.y bottom:top.y + height within:bounds];
    }
}

- (void)dragSelectionHandle:(UILongPressGestureRecognizer *)gesture {
    TerminalSelectionHandle *handle = (TerminalSelectionHandle *) gesture.view;
    WKWebView *webView = self.terminal.webView;
    CGPoint point = [gesture locationInView:webView];
    if (gesture.state == UIGestureRecognizerStateBegan) {
        NSArray<NSNumber *> *ends = self.selectionEnds;
        if (ends == nil)
            return;
        [self stopMomentum];
        if (@available(iOS 16.0, *))
            [self.terminalEditMenu dismissMenu];
        double halfCell = ends[4].doubleValue / 2;
        CGPoint cell = handle.start ? CGPointMake(ends[0].doubleValue + halfCell, ends[1].doubleValue)
                                    : CGPointMake(ends[2].doubleValue - halfCell, ends[3].doubleValue);
        self.handleOffset = CGPointMake(cell.x - point.x, cell.y + ends[5].doubleValue / 2 - point.y);
        [webView evaluateJavaScript:[NSString stringWithFormat:@"exports.grabSelection?.(%@)", handle.start ? @"true" : @"false"]
                  completionHandler:nil];
    } else if (gesture.state == UIGestureRecognizerStateChanged) {
        [webView evaluateJavaScript:[NSString stringWithFormat:@"exports.extendSelection(%f,%f)",
                                     point.x + self.handleOffset.x, point.y + self.handleOffset.y]
                  completionHandler:nil];
    } else if (gesture.state == UIGestureRecognizerStateEnded && self.selectionEnds != nil) {
        [self showEditMenuAtPoint:[gesture locationInView:self]];
    }
}

// The menu keeps clear of the selected text.
- (CGRect)editMenuInteraction:(UIEditMenuInteraction *)interaction targetRectForConfiguration:(UIEditMenuConfiguration *)configuration API_AVAILABLE(ios(16.0)) {
    NSArray<NSNumber *> *ends = self.selectionEnds;
    CGRect fallback = {configuration.sourcePoint, CGSizeZero};
    if (ends == nil)
        return fallback;
    CGFloat startX = ends[0].doubleValue, startY = ends[1].doubleValue, endX = ends[2].doubleValue;
    CGFloat bottom = ends[3].doubleValue + ends[5].doubleValue;
    BOOL oneRow = ends[1].doubleValue == ends[3].doubleValue;
    CGRect rect = [self convertRect:CGRectMake(oneRow ? startX : 0, startY, oneRow ? endX - startX : self.bounds.size.width, bottom - startY)
                           fromView:self.terminal.webView];
    rect = CGRectIntersection(CGRectInset(rect, 0, -kHandleDot), self.bounds);
    return CGRectIsEmpty(rect) ? fallback : rect;
}

// Whether a link from terminal output may be opened; nil if so, otherwise
// the reason. Uses the app's shared URL policy for guest URLs where it is
// built (the guest-command targets); elsewhere the same rule: http and https
// with a host only.
static NSString *terminalLinkRefusal(NSURL *url) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    return guest_url_refusal(url, false);
#else
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || scheme.length == 0)
        return @"not a URL";
    if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])
        return url.host.length > 0 ? nil : @"no host in the URL";
    return @"only http and https URLs can be opened";
#endif
}

- (void)findLinkAtPoint:(CGPoint)point {
    self.linkAtPress = nil;
    // Only the answer for the latest press counts.
    NSUInteger press = ++self.linkLookup;
    __weak TerminalView *weakSelf = self;
    NSString *script = [NSString stringWithFormat:@"exports.linkAt?.(%f,%f) ?? null", point.x, point.y];
    [self.terminal.webView evaluateJavaScript:script completionHandler:^(id result, NSError *error) {
        if (error != nil || ![result isKindOfClass:NSString.class] || weakSelf.linkLookup != press)
            return;
        if (terminalLinkRefusal([NSURL URLWithString:result]) == nil)
            weakSelf.linkAtPress = result;
    }];
}

- (UIMenu *)editMenuInteraction:(UIEditMenuInteraction *)interaction menuForConfiguration:(UIEditMenuConfiguration *)configuration suggestedActions:(NSArray<UIMenuElement *> *)suggestedActions API_AVAILABLE(ios(16.0)) {
    __weak TerminalView *view = self;
    UIAction *copy = [UIAction actionWithTitle:@"Copy" image:[UIImage systemImageNamed:@"doc.on.doc"] identifier:nil handler:^(UIAction *action) {
        // Letting go of the selection shows that the text was taken.
        [view copySelectionThen:^{ [view clearTerminalSelection]; }];
    }];
    UIAction *selectAll = [UIAction actionWithTitle:@"Select All" image:nil identifier:nil handler:^(UIAction *action) {
        [view selectAll:nil];
        // The menu closes on its own; back again with Copy for the whole text.
        CGPoint middle = CGPointMake(CGRectGetMidX(view.bounds), CGRectGetMidY(view.bounds));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.35 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [view showEditMenuAtPoint:middle];
        });
    }];
    UIAction *find = [UIAction actionWithTitle:@"Find" image:[UIImage systemImageNamed:@"magnifyingglass"] identifier:nil handler:^(UIAction *action) {
        [view showFindBar];
    }];
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray arrayWithObjects:copy, selectAll, find, nil];
    if (self.terminal.hasPromptMarks) {
        Terminal *terminal = self.terminal;
        [items addObject:[UIAction actionWithTitle:@"Copy Last Output" image:[UIImage systemImageNamed:@"text.append"] identifier:nil handler:^(UIAction *action) {
            [terminal lastCommandOutputSelecting:YES completion:^(NSString *output) {
                if (output.length > 0)
                    UIPasteboard.generalPasteboard.string = output;
            }];
        }]];
        [items addObject:[UIAction actionWithTitle:@"Previous Prompt" image:[UIImage systemImageNamed:@"arrow.up.to.line"] identifier:nil handler:^(UIAction *action) {
            [terminal jumpToPrompt:-1];
        }]];
        [items addObject:[UIAction actionWithTitle:@"Next Prompt" image:[UIImage systemImageNamed:@"arrow.down.to.line"] identifier:nil handler:^(UIAction *action) {
            [terminal jumpToPrompt:1];
        }]];
    }
    NSString *link = self.linkAtPress;
    if (link == nil)
        return [UIMenu menuWithChildren:items];
    UIAction *open = [UIAction actionWithTitle:@"Open Link…" image:[UIImage systemImageNamed:@"safari"] identifier:nil handler:^(UIAction *action) {
        [view clearTerminalSelection];
        [view confirmOpenLink:link];
    }];
    [items insertObject:open atIndex:0];
    return [UIMenu menuWithChildren:items];
}

// Terminal output chooses link text and targets (an OSC 8 link can show one
// address and point to another), so the full address, with its host on a
// line of its own, is shown before it opens; https links may open another
// app (universal links), which happens only after this.
- (void)confirmOpenLink:(NSString *)text {
    NSURL *url = [NSURL URLWithString:text];
    if (terminalLinkRefusal(url) != nil)
        return;
    NSString *address = url.absoluteString;
    NSCharacterSet *controls = [NSCharacterSet controlCharacterSet];
    address = [[address componentsSeparatedByCharactersInSet:controls] componentsJoinedByString:@""];
    if (address.length > 600)
        address = [[address substringToIndex:[address rangeOfComposedCharacterSequenceAtIndex:599].location] stringByAppendingString:@"…"];
    NSString *host = [[url.host ?: @"" componentsSeparatedByCharactersInSet:controls] componentsJoinedByString:@""];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:[NSString stringWithFormat:@"Open %@?", host]
                                                                   message:[NSString stringWithFormat:@"%@%@\n\n%@",
                                                                            [url.scheme.lowercaseString isEqualToString:@"http"] ? @"Not encrypted (http). " : @"",
                                                                            @"A program printed this link:", address]
                                                            preferredStyle:UIAlertControllerStyleAlert];
    UIAlertAction *open = [UIAlertAction actionWithTitle:@"Open" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
        // The open.web policy still applies (safe mode, Off, blocked hosts),
        // and the canonical URL is what opens.
        guest_policy_open_link(text);
#else
        [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
#endif
    }];
    // A page can ask for this alert at any moment, under a finger already
    // moving: Open takes no tap until 0.6 s after the alert has appeared.
    open.enabled = NO;
    [alert addAction:open];
    [alert addAction:[UIAlertAction actionWithTitle:@"Copy Link" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        UIPasteboard.generalPasteboard.URL = url;
    }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    __weak UIAlertAction *weakOpen = open;
    [self presentAlert:alert completion:^{
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            weakOpen.enabled = YES;
        });
    }];
}

- (void)presentAlert:(UIAlertController *)alert {
    [self presentAlert:alert completion:nil];
}

- (void)presentAlert:(UIAlertController *)alert completion:(void (^)(void))completion {
    UIViewController *presenter = nil;
    for (UIResponder *responder = self; responder != nil; responder = responder.nextResponder) {
        if ([responder isKindOfClass:UIViewController.class]) {
            presenter = (UIViewController *) responder;
            break;
        }
    }
    while (presenter.presentedViewController != nil)
        presenter = presenter.presentedViewController;
    [presenter presentViewController:alert animated:YES completion:completion];
}

- (void)clearTerminalSelection {
    [self.terminal.webView evaluateJavaScript:@"exports.clearSelection?.()" completionHandler:nil];
}

- (void)clearScrollback:(UIKeyCommand *)command {
    [self.terminal.webView evaluateJavaScript:@"exports.clearScrollback()" completionHandler:nil];
}

#pragma mark Find

- (UIButton *)findButtonWithSymbol:(NSString *)symbol label:(NSString *)label action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setImage:[UIImage systemImageNamed:symbol] forState:UIControlStateNormal];
    button.accessibilityLabel = label;
    [button addTarget:self action:action forControlEvents:UIControlEventPrimaryActionTriggered];
    [button.widthAnchor constraintEqualToConstant:32].active = YES;
    return button;
}

- (void)showFindBar {
    if (self.findBar == nil) {
        UIView *bar = self.findBar = [TerminalFindBar new];
        bar.backgroundColor = UIColor.secondarySystemBackgroundColor;
        bar.translatesAutoresizingMaskIntoConstraints = NO;
        UITextField *field = self.findField = [UITextField new];
        field.placeholder = @"Find";
        field.accessibilityLabel = @"Find in Scrollback";
        field.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
        field.adjustsFontForContentSizeCategory = YES;
        field.borderStyle = UITextBorderStyleRoundedRect;
        field.autocapitalizationType = UITextAutocapitalizationTypeNone;
        field.autocorrectionType = UITextAutocorrectionTypeNo;
        field.spellCheckingType = UITextSpellCheckingTypeNo;
        field.returnKeyType = UIReturnKeySearch;
        field.clearButtonMode = UITextFieldViewModeWhileEditing;
        [field addTarget:self action:@selector(findQueryChanged:) forControlEvents:UIControlEventEditingChanged];
        [field addTarget:self action:@selector(findNextFromField:) forControlEvents:UIControlEventEditingDidEndOnExit];
        UILabel *count = self.findCount = [UILabel new];
        count.font = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote]
                      scaledFontForFont:[UIFont monospacedDigitSystemFontOfSize:13 weight:UIFontWeightRegular]];
        count.adjustsFontForContentSizeCategory = YES;
        count.textColor = UIColor.secondaryLabelColor;
        [count setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
        UIButton *matchCase = self.findCase = [UIButton buttonWithType:UIButtonTypeSystem];
        [matchCase setTitle:@"Aa" forState:UIControlStateNormal];
        matchCase.accessibilityLabel = @"Match Case";
        [matchCase addTarget:self action:@selector(toggleFindCase:) forControlEvents:UIControlEventPrimaryActionTriggered];
        [matchCase.widthAnchor constraintEqualToConstant:32].active = YES;
        [self updateFindCaseButton];
        UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[
            matchCase, field, count,
            [self findButtonWithSymbol:@"chevron.up" label:@"Previous Match" action:@selector(findPreviousMatch:)],
            [self findButtonWithSymbol:@"chevron.down" label:@"Next Match" action:@selector(findNextMatch:)],
            [self findButtonWithSymbol:@"xmark" label:@"Close Find" action:@selector(hideFindBar)],
        ]];
        row.spacing = 6;
        row.alignment = UIStackViewAlignmentCenter;
        row.translatesAutoresizingMaskIntoConstraints = NO;
        [bar addSubview:row];
        [NSLayoutConstraint activateConstraints:@[
            [row.leadingAnchor constraintEqualToAnchor:bar.safeAreaLayoutGuide.leadingAnchor constant:8],
            [row.trailingAnchor constraintEqualToAnchor:bar.safeAreaLayoutGuide.trailingAnchor constant:-8],
            [row.topAnchor constraintEqualToAnchor:bar.topAnchor constant:6],
            [row.bottomAnchor constraintEqualToAnchor:bar.bottomAnchor constant:-6],
        ]];
    }
    if (self.findBar.superview == nil) {
        [self addSubview:self.findBar];
        [NSLayoutConstraint activateConstraints:@[
            [self.findBar.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
            [self.findBar.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
            [self.findBar.topAnchor constraintEqualToAnchor:self.topAnchor],
        ]];
    }
    self.findCount.text = @"";
    [self.findField becomeFirstResponder];
    [self.findField selectAll:nil];
}

- (void)hideFindBar {
    [self.findBar removeFromSuperview];
    [self.terminal.webView evaluateJavaScript:@"exports.clearSearch?.()" completionHandler:nil];
    [self becomeFirstResponder];
}

- (BOOL)findCaseSensitive {
    return [NSUserDefaults.standardUserDefaults boolForKey:@"Find Matches Case"];
}

- (void)updateFindCaseButton {
    self.findCase.alpha = self.findCaseSensitive ? 1 : 0.4;
    self.findCase.accessibilityValue = self.findCaseSensitive ? @"On" : @"Off";
}

- (void)toggleFindCase:(id)sender {
    [NSUserDefaults.standardUserDefaults setBool:!self.findCaseSensitive forKey:@"Find Matches Case"];
    [self updateFindCaseButton];
    [self findNext:YES];
}

- (void)findQueryChanged:(id)sender {
    // Typing refines the current match instead of moving to the next one.
    [self findNext:YES incremental:YES];
}

- (void)findNextFromField:(id)sender {
    [self findNext:YES];
    [self.findField becomeFirstResponder];
}

- (void)findNextMatch:(id)sender {
    [self findNext:YES];
}

- (void)findPreviousMatch:(id)sender {
    [self findNext:NO];
}

- (void)findNext:(BOOL)forward {
    [self findNext:forward incremental:NO];
}

- (void)findNext:(BOOL)forward incremental:(BOOL)incremental {
    NSString *query = self.findField.text;
    if (self.findBar.superview == nil || query.length == 0) {
        self.findCount.text = @"";
        [self.terminal.webView evaluateJavaScript:@"exports.clearSearch?.()" completionHandler:nil];
        return;
    }
    NSData *json = [NSJSONSerialization dataWithJSONObject:@[query] options:0 error:nil];
    if (json == nil)
        return;
    NSString *argument = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    NSString *script = [NSString stringWithFormat:@"exports.search?.(%@[0], %@, %d, %@) ?? false", argument,
                        self.findCaseSensitive ? @"true" : @"false", forward ? 1 : -1, incremental ? @"true" : @"false"];
    __weak TerminalView *weakSelf = self;
    [self.terminal.webView evaluateJavaScript:script completionHandler:^(id result, NSError *error) {
        if (![result boolValue])
            weakSelf.findCount.text = @"No results";
    }];
}

- (void)showFindIndex:(NSInteger)index count:(NSInteger)count {
    if (self.findBar.superview == nil)
        return;
    if (count <= 0)
        self.findCount.text = @"No results";
    else if (index < 0)
        self.findCount.text = [NSString stringWithFormat:@"%ld", (long) count];
    else
        self.findCount.text = [NSString stringWithFormat:@"%ld of %ld", (long) index + 1, (long) count];
    if (UIAccessibilityIsVoiceOverRunning())
        UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, self.findCount.text);
}

#pragma mark Floating cursor

- (void)updateFloatingCursorSensitivity {
    [self.terminal.webView evaluateJavaScript:@"exports.getCharacterSize()" completionHandler:^(NSArray *charSizeRaw, NSError *error) {
        if (error != nil) {
            NSLog(@"error getting character size: %@", error);
            return;
        }
        if (![charSizeRaw isKindOfClass:NSArray.class] || charSizeRaw.count < 2 ||
            ![charSizeRaw[0] isKindOfClass:NSNumber.class] || ![charSizeRaw[1] isKindOfClass:NSNumber.class])
            return;
        CGSize charSize = CGSizeMake([charSizeRaw[0] doubleValue], [charSizeRaw[1] doubleValue]);
        if (!isfinite(charSize.width) || !isfinite(charSize.height) || charSize.width <= 0 || charSize.height <= 0)
            return;
        double sensitivity = 0.5;
        self.floatingCursorSensitivity = CGSizeMake(charSize.width / sensitivity, charSize.height / sensitivity);
    }];
}

- (struct rowcol)rowcolFromPoint:(CGPoint)point {
    CGSize sensitivity = self.actualFloatingCursorSensitivity;
    // Not known until the page has loaded and told the size of a character.
    if (sensitivity.width <= 0 || sensitivity.height <= 0 || !isfinite(point.x) || !isfinite(point.y))
        return (struct rowcol) {};
    return (struct rowcol) {
        .row = (int) (-point.y / sensitivity.height),
        .col = (int) (point.x / sensitivity.width),
    };
}

- (void)beginFloatingCursorAtPoint:(CGPoint)point {
    self.actualFloatingCursorSensitivity = self.floatingCursorSensitivity;
    self.floatingCursor = [self rowcolFromPoint:point];
}

- (void)updateFloatingCursorAtPoint:(CGPoint)point {
    struct rowcol newPos = [self rowcolFromPoint:point];
    int rowDiff = newPos.row - self.floatingCursor.row;
    int colDiff = newPos.col - self.floatingCursor.col;
    NSMutableString *arrows = [NSMutableString string];
    for (int i = 0; i < abs(rowDiff); i++) {
        [arrows appendString:[self.terminal arrow:rowDiff > 0 ? 'A': 'B']];
    }
    for (int i = 0; i < abs(colDiff); i++) {
        [arrows appendString:[self.terminal arrow:colDiff > 0 ? 'C': 'D']];
    }
    // Not as typed text, which would take a latched Alt or Control.
    if (arrows.length > 0)
        [self sendString:arrows];
    self.floatingCursor = newPos;
}

- (void)endFloatingCursor {
    self.floatingCursor = (struct rowcol) {};
}

#pragma mark Keyboard Traits

- (UITextSmartDashesType)smartDashesType API_AVAILABLE(ios(11)) {
    return UITextSmartDashesTypeNo;
}
- (UITextSmartQuotesType)smartQuotesType API_AVAILABLE(ios(11)) {
    return UITextSmartQuotesTypeNo;
}
- (UITextSmartInsertDeleteType)smartInsertDeleteType API_AVAILABLE(ios(11)) {
    return UITextSmartInsertDeleteTypeNo;
}
- (UITextAutocapitalizationType)autocapitalizationType {
    return UITextAutocapitalizationTypeNone;
}
- (UITextAutocorrectionType)autocorrectionType {
    return UITextAutocorrectionTypeNo;
}
// Apparently required on iOS 15+: https://stackoverflow.com/a/72359764
- (UITextSpellCheckingType)spellCheckingType {
    return UITextSpellCheckingTypeNo;
}

#pragma mark Hardware Keyboard

static TerminalKey terminalKeyForInput(NSString *input) {
    static NSDictionary<NSString *, NSNumber *> *keys;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        keys = @{
            UIKeyInputUpArrow: @(TerminalKeyUp),
            UIKeyInputDownArrow: @(TerminalKeyDown),
            UIKeyInputRightArrow: @(TerminalKeyRight),
            UIKeyInputLeftArrow: @(TerminalKeyLeft),
            UIKeyInputHome: @(TerminalKeyHome),
            UIKeyInputEnd: @(TerminalKeyEnd),
            UIKeyInputPageUp: @(TerminalKeyPageUp),
            UIKeyInputPageDown: @(TerminalKeyPageDown),
            UIKeyInputF1: @(TerminalKeyF1),
            UIKeyInputF2: @(TerminalKeyF2),
            UIKeyInputF3: @(TerminalKeyF3),
            UIKeyInputF4: @(TerminalKeyF4),
            UIKeyInputF5: @(TerminalKeyF5),
            UIKeyInputF6: @(TerminalKeyF6),
            UIKeyInputF7: @(TerminalKeyF7),
            UIKeyInputF8: @(TerminalKeyF8),
            UIKeyInputF9: @(TerminalKeyF9),
            UIKeyInputF10: @(TerminalKeyF10),
            UIKeyInputF11: @(TerminalKeyF11),
            UIKeyInputF12: @(TerminalKeyF12),
            @"\t": @(TerminalKeyTab),
            @"\r": @(TerminalKeyEnter),
            @"\b": @(TerminalKeyBackspace),
            UIKeyInputEscape: @(TerminalKeyEscape),
        };
    });
    if (input == nil)
        return TerminalKeyNone;
    return (TerminalKey) keys[input].intValue;
}

static unsigned terminalModifiers(UIKeyModifierFlags flags) {
    unsigned mods = 0;
    if (flags & UIKeyModifierShift)
        mods |= TerminalModShift;
    if (flags & UIKeyModifierAlternate)
        mods |= TerminalModAlt;
    if (flags & UIKeyModifierControl)
        mods |= TerminalModControl;
    return mods;
}

- (NSString *)sequenceForKey:(TerminalKey)key modifiers:(unsigned)modifiers {
    TerminalKeyMode mode = [self keyMode];
    char sequence[TERMINAL_KEY_BUFFER];
    size_t length = terminal_encode_key(key, modifiers, &mode, sequence, sizeof(sequence));
    if (length == 0)
        return nil;
    return [[NSString alloc] initWithBytes:sequence length:length encoding:NSASCIIStringEncoding];
}

// Sends bytes as they are, without the sticky modifiers and newline
// translation insertText: applies to typed text.
- (void)sendString:(NSString *)string {
    [self commitMarkedText];
    NSData *data = [string dataUsingEncoding:NSUTF8StringEncoding];
    if (data.length > 0)
        [self sendUserInput:data];
}

- (void)handleKeyCommand:(UIKeyCommand *)command {
    NSString *key = command.input;
    unsigned modifiers = terminalModifiers(command.modifierFlags);
    TerminalKey special = terminalKeyForInput(key);
    if (modifiers == 0 && [key isEqualToString:@"`"] && UserPreferences.shared.backtickMapEscape)
        special = TerminalKeyEscape;
    if (special != TerminalKeyNone) {
        // The bar's sticky keys still apply to a plain hardware Tab or Esc.
        if (modifiers == 0 && (special == TerminalKeyTab || special == TerminalKeyEscape))
            modifiers = [self consumeStickyModifiers];
        [self sendKey:special modifiers:modifiers];
        return;
    }
    if (key.length == 0)
        return;
    if (modifiers & (TerminalModControl | TerminalModAlt))
        [self sendCharacter:key modifiers:modifiers];
    else
        [self insertText:key];
}

static const char *alphabet = "abcdefghijklmnopqrstuvwxyz";
// Control with 3, 4, 5, 7 and 8 gives ESC, FS, GS, US and DEL as on xterm.
static const char *controlKeys = "abcdefghijklmnopqrstuvwxyz@^26-/[]\\ 34578";
static const char *metaKeys = "abcdefghijklmnopqrstuvwxyz0123456789-=[]\\;',./";

- (NSArray<UIKeyCommand *> *)keyCommands {
    // While another view in this one has the keyboard (the find field),
    // terminal keys must not take its arrows, Tab or Control keys; only the
    // Command shortcuts stay.
    // So it is while text is being composed (Chinese, Japanese, accents): the
    // arrows, Tab, Return, and Escape belong to the list of candidates.
    if (!self.isFirstResponder || self.markedText.length > 0) {
        NSMutableArray<UIKeyCommand *> *commands = [NSMutableArray new];
        for (UIKeyCommand *command in [self allKeyCommands]) {
            if (command.modifierFlags & UIKeyModifierCommand)
                [commands addObject:command];
        }
        return commands;
    }
    return [self allKeyCommands];
}

- (NSArray<UIKeyCommand *> *)allKeyCommands {
    if (_keyCommands != nil)
        return _keyCommands;
    _keyCommands = [NSMutableArray new];
    [self addKeys:controlKeys withModifiers:UIKeyModifierControl];
    [self addKeys:alphabet withModifiers:UIKeyModifierControl | UIKeyModifierShift];
    for (NSString *specialKey in @[UIKeyInputEscape, @"\t"]) {
        [self addKey:specialKey withModifiers:0];
    }
    // Escape, Tab, Return and Backspace with modifiers. Plain Return and
    // Backspace keep going through insertText: and deleteBackward.
    for (NSString *specialKey in @[UIKeyInputEscape, @"\t", @"\r", @"\b"]) {
        for (unsigned combination = 1; combination < 8; combination++) {
            UIKeyModifierFlags flags = 0;
            if (combination & 1)
                flags |= UIKeyModifierShift;
            if (combination & 2)
                flags |= UIKeyModifierAlternate;
            if (combination & 4)
                flags |= UIKeyModifierControl;
            [self addKey:specialKey withModifiers:flags];
        }
    }
    // Navigation and function keys with every Shift/Alt/Control combination,
    // so that e.g. Control+Right reaches the program as CSI 1;5C instead of
    // being taken by the system. UIKeyInputDelete is left out on purpose: it
    // matches Backspace, which must keep going through deleteBackward.
    NSArray<NSString *> *navigationKeys = @[
        UIKeyInputUpArrow, UIKeyInputDownArrow, UIKeyInputLeftArrow, UIKeyInputRightArrow,
        UIKeyInputHome, UIKeyInputEnd, UIKeyInputPageUp, UIKeyInputPageDown,
        UIKeyInputF1, UIKeyInputF2, UIKeyInputF3, UIKeyInputF4, UIKeyInputF5, UIKeyInputF6,
        UIKeyInputF7, UIKeyInputF8, UIKeyInputF9, UIKeyInputF10, UIKeyInputF11, UIKeyInputF12,
    ];
    for (NSString *navigationKey in navigationKeys) {
        for (unsigned combination = 0; combination < 8; combination++) {
            UIKeyModifierFlags flags = 0;
            if (combination & 1)
                flags |= UIKeyModifierShift;
            if (combination & 2)
                flags |= UIKeyModifierAlternate;
            if (combination & 4)
                flags |= UIKeyModifierControl;
            [self addKey:navigationKey withModifiers:flags];
        }
    }
    if (UserPreferences.shared.optionMapping == OptionMapEsc) {
        [self addKeys:metaKeys withModifiers:UIKeyModifierAlternate];
    }
    if (UserPreferences.shared.backtickMapEscape) {
        [self addKey:@"`" withModifiers:0];
    }
    [_keyCommands addObject:[UIKeyCommand commandWithTitle:@"Clear Scrollback" image:nil action:@selector(clearScrollback:) input:@"k" modifierFlags:UIKeyModifierCommand propertyList:nil]];
    [_keyCommands addObject:[UIKeyCommand commandWithTitle:@"Clear Scrollback" image:nil action:@selector(clearScrollback:) input:@"k" modifierFlags:UIKeyModifierCommand|UIKeyModifierShift propertyList:nil]];
    return _keyCommands;
}

- (void)addKeys:(const char *)keys withModifiers:(UIKeyModifierFlags)modifiers {
    for (size_t i = 0; keys[i] != '\0'; i++) {
        [self addKey:[NSString stringWithFormat:@"%c", keys[i]] withModifiers:modifiers];
    }
}

- (void)addKey:(NSString *)key withModifiers:(UIKeyModifierFlags)modifiers {
    UIKeyCommand *command = [UIKeyCommand keyCommandWithInput:key
                                                modifierFlags:modifiers
                                                       action:@selector(handleKeyCommand:)];
    if (@available(iOS 15, *)) {
        command.wantsPriorityOverSystemBehavior = YES;
    }
    [_keyCommands addObject:command];
}

// Keys no UIKeyCommand can match: Forward Delete, Control+Space when the
// preference asks for it, and Caps Lock remapped to Escape or Control.
- (BOOL)handlePress:(UIPress *)press API_AVAILABLE(ios(13.4)) {
    UIKey *key = press.key;
    if (key == nil)
        return NO;
    UIKeyModifierFlags flags = key.modifierFlags;
    unsigned modifiers = terminalModifiers(flags);
    if (flags & UIKeyModifierCommand)
        return NO;
    if (UserPreferences.shared.overrideControlSpace &&
        key.keyCode == UIKeyboardHIDUsageKeyboardSpacebar && (flags & UIKeyModifierControl)) {
        [self sendCharacter:@" " modifiers:modifiers];
        return YES;
    }
    if (key.keyCode == UIKeyboardHIDUsageKeyboardDeleteForward) {
        [self sendKey:TerminalKeyDelete modifiers:modifiers];
        return YES;
    }

    CapsLockMapping mapping = UserPreferences.shared.capsLockMapping;
    if (mapping == CapsLockMapNone)
        return NO;
    if (key.keyCode == UIKeyboardHIDUsageKeyboardCapsLock) {
        if (mapping == CapsLockMapEscape)
            [self sendKey:TerminalKeyEscape modifiers:modifiers];
        else
            self.capsLockHeld = YES;
        return YES;
    }
    NSString *characters = key.charactersIgnoringModifiers.lowercaseString;
    if (characters.length == 0)
        return NO;
    if (self.capsLockHeld) {
        TerminalKey special = terminalKeyForInput(characters);
        if (special != TerminalKeyNone)
            [self sendKey:special modifiers:modifiers | TerminalModControl];
        else
            [self sendCharacter:characters modifiers:modifiers | TerminalModControl];
        return YES;
    }
    // The system may still toggle the Caps Lock state; with Caps Lock
    // remapped, letters ignore it.
    if ((flags & UIKeyModifierAlphaShift) && !(modifiers & (TerminalModControl | TerminalModAlt)) &&
        characters.length == 1 && [characters characterAtIndex:0] >= 'a' && [characters characterAtIndex:0] <= 'z') {
        [self insertText:(modifiers & TerminalModShift) ? characters.uppercaseString : characters];
        return YES;
    }
    return NO;
}

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    if (@available(iOS 13.4, *)) {
        NSMutableSet<UIPress *> *unhandled = [NSMutableSet new];
        for (UIPress *press in presses) {
            if (![self handlePress:press])
                [unhandled addObject:press];
        }
        if (unhandled.count == 0)
            return;
        presses = unhandled;
    }
    [super pressesBegan:presses withEvent:event];
}

- (void)releaseCapsLockInPresses:(NSSet<UIPress *> *)presses {
    if (@available(iOS 13.4, *)) {
        for (UIPress *press in presses) {
            if (press.key.keyCode == UIKeyboardHIDUsageKeyboardCapsLock)
                self.capsLockHeld = NO;
        }
    }
}

- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self releaseCapsLockInPresses:presses];
    [super pressesEnded:presses withEvent:event];
}

- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self releaseCapsLockInPresses:presses];
    [super pressesCancelled:presses withEvent:event];
}

#pragma mark UITextInput stubs

#if 0
#define LogStub() NSLog(@"%s", __func__)
#else
#define LogStub()
#endif

- (NSWritingDirection)baseWritingDirectionForPosition:(nonnull UITextPosition *)position inDirection:(UITextStorageDirection)direction { LogStub(); return NSWritingDirectionLeftToRight; }
- (void)setBaseWritingDirection:(NSWritingDirection)writingDirection forRange:(nonnull UITextRange *)range { LogStub(); }
- (UITextPosition *)beginningOfDocument { LogStub(); return self.deleteIsHeld ? [TerminalTextPosition at:0] : nil; }
- (CGRect)caretRectForPosition:(nonnull UITextPosition *)position { LogStub(); return CGRectZero; }
- (nullable UITextRange *)characterRangeAtPoint:(CGPoint)point { LogStub(); return nil; }
- (nullable UITextRange *)characterRangeByExtendingPosition:(nonnull UITextPosition *)position inDirection:(UITextLayoutDirection)direction { LogStub(); return nil; }
- (nullable UITextPosition *)closestPositionToPoint:(CGPoint)point { LogStub(); return nil; }
- (nullable UITextPosition *)closestPositionToPoint:(CGPoint)point withinRange:(nonnull UITextRange *)range { LogStub(); return nil; }
- (NSComparisonResult)comparePosition:(nonnull UITextPosition *)position toPosition:(nonnull UITextPosition *)other {
    LogStub();
    NSInteger a, b;
    if (!textOffset(position, &a) || !textOffset(other, &b) || a == b)
        return NSOrderedSame;
    return a < b ? NSOrderedAscending : NSOrderedDescending;
}
- (UITextPosition *)endOfDocument { LogStub(); return self.deleteIsHeld ? [TerminalTextPosition at:HELD_DELETE_LENGTH] : nil; }
- (CGRect)firstRectForRange:(nonnull UITextRange *)range { LogStub(); return CGRectZero; }
- (NSDictionary<NSAttributedStringKey,id> *)markedTextStyle { LogStub(); return nil; }
- (void)setMarkedTextStyle:(NSDictionary<NSAttributedStringKey,id> *)markedTextStyle { LogStub(); }
- (NSInteger)offsetFromPosition:(nonnull UITextPosition *)from toPosition:(nonnull UITextPosition *)toPosition {
    LogStub();
    NSInteger a, b;
    return textOffset(from, &a) && textOffset(toPosition, &b) ? b - a : 0;
}
- (nullable UITextPosition *)positionFromPosition:(nonnull UITextPosition *)position inDirection:(UITextLayoutDirection)direction offset:(NSInteger)offset {
    LogStub();
    return [self positionFromPosition:position offset:towardsStart(direction) ? -offset : offset];
}
- (nullable UITextPosition *)positionFromPosition:(nonnull UITextPosition *)position offset:(NSInteger)offset {
    LogStub();
    NSInteger from;
    return textOffset(position, &from) ? [TerminalTextPosition at:from + offset] : nil;
}
- (nullable UITextPosition *)positionWithinRange:(nonnull UITextRange *)range farthestInDirection:(UITextLayoutDirection)direction { LogStub(); return nil; }
- (void)replaceRange:(nonnull UITextRange *)range withText:(nonnull NSString *)text {
    LogStub();
    if (text.length > 0 || !self.deleteIsHeld || ![range isKindOfClass:TerminalTextRange.class] || range.empty)
        return;
    self.heldDeleteRange = (TerminalTextRange *) range;
    [self deleteBackward];
}
- (void)setSelectedTextRange:(UITextRange *)selectedTextRange {
    LogStub();
    self.heldDeleteRange = self.deleteIsHeld && [selectedTextRange isKindOfClass:TerminalTextRange.class] ?
        (TerminalTextRange *) selectedTextRange : nil;
}
- (nonnull NSArray<UITextSelectionRect *> *)selectionRectsForRange:(nonnull UITextRange *)range { LogStub(); return @[]; }
- (nullable UITextRange *)textRangeFromPosition:(nonnull UITextPosition *)fromPosition toPosition:(nonnull UITextPosition *)toPosition {
    LogStub();
    NSInteger a, b;
    return textOffset(fromPosition, &a) && textOffset(toPosition, &b) ? [TerminalTextRange from:a to:b] : nil;
}

// conforming to UITextInput makes this view default to being an accessibility element, which blocks selecting anything in it
- (BOOL)isAccessibilityElement { return NO; }

@end
