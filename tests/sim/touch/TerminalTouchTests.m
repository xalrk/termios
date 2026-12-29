// Touch and keyboard checks for the terminal, run by tests/sim/touch/run.sh
// in the iOS Simulator with the software keyboard and real (synthesized)
// touches. The app's first session runs tests/sim/touch/guest.sh, whose
// prompt starts with a magenta block; the checks find it, and the other
// coloured blocks guest.sh prints, in screenshots, so they need nothing from
// the app beyond what a person would see.
//
// Each check prints one line "CHECK PASS|FAIL name: detail" to results.txt
// in TOUCH_OUT, next to a screenshot of each step.

#import <XCTest/XCTest.h>
#import <UIKit/UIKit.h>
#include <limits.h>
#include <stdlib.h>

typedef BOOL (*ColorTest)(int r, int g, int b);

static BOOL isMagenta(int r, int g, int b) { return r > 150 && b > 150 && g < 110; }
static BOOL isBlue(int r, int g, int b) { return b > 170 && r < 90 && g > 90 && g < 215; }
static BOOL isGreen(int r, int g, int b) { return g > 150 && r < 90 && b > 40 && b < 140; }
static BOOL isBlack(int r, int g, int b) { return r < 3 && g < 3 && b < 3; }

@interface TouchShot : NSObject
@property NSMutableData *pixels;
@property size_t width;
@property size_t height;
@property CGFloat scale;
@end
@implementation TouchShot
@end

@interface TerminalTouchTests : XCTestCase
@property XCUIApplication *app;
@property NSString *outDir;
@property NSUInteger step;
@property NSUInteger failures;
// While a check fails on purpose, or XCUITest may fail in a known way.
@property BOOL issueExpected;
@end

@implementation TerminalTouchTests

- (void)setUp {
    self.continueAfterFailure = YES;
    NSDictionary *env = NSProcessInfo.processInfo.environment;
    self.outDir = env[@"TOUCH_OUT"] ?: NSTemporaryDirectory();
    [NSFileManager.defaultManager createDirectoryAtPath:self.outDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *bundle = env[@"TOUCH_BUNDLE_ID"] ?: @"io.github.xalrk.termios";
    self.app = [[XCUIApplication alloc] initWithBundleIdentifier:bundle];
    NSString *payload = env[@"TOUCH_GUEST_PAYLOAD"] ?: @"";
    NSString *command = [NSString stringWithFormat:
            @"(\"/bin/sh\", \"-c\", \"echo %@ | base64 -d | gunzip > /root/.touch.sh; exec /bin/sh /root/.touch.sh\")", payload];
    self.app.launchArguments = @[@"-Init Command", command];
}

#pragma mark Results

- (void)log:(NSString *)line {
    fprintf(stderr, "%s\n", line.UTF8String);
    NSString *path = [self.outDir stringByAppendingPathComponent:@"results.txt"];
    NSFileHandle *file = [NSFileHandle fileHandleForWritingAtPath:path];
    if (file == nil) {
        [NSData.data writeToFile:path atomically:NO];
        file = [NSFileHandle fileHandleForWritingAtPath:path];
    }
    [file seekToEndOfFile];
    [file writeData:[[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]];
    [file closeFile];
}

- (BOOL)check:(NSString *)name ok:(BOOL)ok detail:(NSString *)detail {
    [self log:[NSString stringWithFormat:@"CHECK %@ %@: %@", ok ? @"PASS" : @"FAIL", name, detail]];
    if (!ok) {
        self.failures++;
        self.issueExpected = YES;
        XCTFail(@"%@: %@", name, detail);
        self.issueExpected = NO;
    }
    return ok;
}

// Any other failure, such as XCUITest timing out on a query because the app
// stopped answering, is a failed check too; it also ends the test, so the
// SUMMARY line is missing.
- (void)recordIssue:(XCTIssue *)issue {
    if (!self.issueExpected) {
        self.failures++;
        NSString *detail = [issue.compactDescription stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
        [self log:[NSString stringWithFormat:@"CHECK FAIL test-framework: %@", detail]];
    }
    [super recordIssue:issue];
}

- (void)info:(NSString *)name detail:(NSString *)detail {
    [self log:[NSString stringWithFormat:@"CHECK INFO %@: %@", name, detail]];
}

#pragma mark Screenshots

- (TouchShot *)shot:(NSString *)name {
    XCUIScreenshot *screenshot = XCUIScreen.mainScreen.screenshot;
    if (name != nil) {
        self.step++;
        NSString *file = [NSString stringWithFormat:@"%02lu-%@.png", (unsigned long) self.step, name];
        [screenshot.PNGRepresentation writeToFile:[self.outDir stringByAppendingPathComponent:file] atomically:YES];
    }
    return [self pixelsOf:screenshot.image];
}

- (TouchShot *)pixelsOf:(UIImage *)image {
    CGImageRef cg = image.CGImage;
    TouchShot *shot = [TouchShot new];
    shot.width = CGImageGetWidth(cg);
    shot.height = CGImageGetHeight(cg);
    shot.scale = image.size.width > 0 ? shot.width / image.size.width : 1;
    shot.pixels = [NSMutableData dataWithLength:shot.width * shot.height * 4];
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(shot.pixels.mutableBytes, shot.width, shot.height, 8, shot.width * 4,
            space, (CGBitmapInfo) kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGContextDrawImage(context, CGRectMake(0, 0, shot.width, shot.height), cg);
    CGContextRelease(context);
    CGColorSpaceRelease(space);
    return shot;
}

// The bounding box, in screen points, of the pixels in rect that pass test;
// CGRectNull when there are fewer than 40.
- (CGRect)find:(ColorTest)test in:(TouchShot *)shot rect:(CGRect)rect {
    const uint8_t *p = shot.pixels.bytes;
    long x0 = MAX(0, (long) floor(CGRectGetMinX(rect) * shot.scale));
    long x1 = MIN((long) shot.width, (long) ceil(CGRectGetMaxX(rect) * shot.scale));
    long y0 = MAX(0, (long) floor(CGRectGetMinY(rect) * shot.scale));
    long y1 = MIN((long) shot.height, (long) ceil(CGRectGetMaxY(rect) * shot.scale));
    long minX = LONG_MAX, minY = LONG_MAX, maxX = -1, maxY = -1, count = 0;
    for (long y = y0; y < y1; y++) {
        for (long x = x0; x < x1; x++) {
            const uint8_t *px = p + (y * shot.width + x) * 4;
            if (!test(px[0], px[1], px[2]))
                continue;
            count++;
            minX = MIN(minX, x); maxX = MAX(maxX, x);
            minY = MIN(minY, y); maxY = MAX(maxY, y);
        }
    }
    if (count < 40)
        return CGRectNull;
    return CGRectMake(minX / shot.scale, minY / shot.scale, (maxX - minX + 1) / shot.scale, (maxY - minY + 1) / shot.scale);
}

// The share of pixel rows in rect that differ between two screenshots.
- (double)changedRowsFrom:(TouchShot *)a to:(TouchShot *)b rect:(CGRect)rect {
    if (a.width != b.width || a.height != b.height)
        return 1;
    const uint8_t *p = a.pixels.bytes, *q = b.pixels.bytes;
    long x0 = MAX(0, (long) floor(CGRectGetMinX(rect) * a.scale));
    long x1 = MIN((long) a.width, (long) ceil(CGRectGetMaxX(rect) * a.scale));
    long y0 = MAX(0, (long) floor(CGRectGetMinY(rect) * a.scale));
    long y1 = MIN((long) a.height, (long) ceil(CGRectGetMaxY(rect) * a.scale));
    long rows = 0, changed = 0;
    for (long y = y0; y < y1; y++) {
        rows++;
        long differing = 0;
        for (long x = x0; x < x1; x++) {
            const uint8_t *u = p + (y * a.width + x) * 4, *v = q + (y * a.width + x) * 4;
            if (abs(u[0] - v[0]) + abs(u[1] - v[1]) + abs(u[2] - v[2]) > 60)
                differing++;
        }
        if (differing > 2)
            changed++;
    }
    return rows > 0 ? (double) changed / rows : 0;
}

static NSString *rectText(CGRect r) {
    if (CGRectIsNull(r))
        return @"none";
    return [NSString stringWithFormat:@"y %.1f-%.1f x %.1f-%.1f", CGRectGetMinY(r), CGRectGetMaxY(r),
            CGRectGetMinX(r), CGRectGetMaxX(r)];
}

#pragma mark App state

- (XCUIElement *)webView {
    return self.app.webViews.firstMatch;
}

- (BOOL)keyboardShown {
    return self.app.keyboards.firstMatch.exists;
}

- (BOOL)waitUntil:(BOOL (^)(void))condition timeout:(NSTimeInterval)timeout {
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:timeout];
    while (YES) {
        if (condition())
            return YES;
        if (end.timeIntervalSinceNow < 0)
            return NO;
        [NSThread sleepForTimeInterval:0.5];
    }
}

// Waits until the terminal's frame has stopped changing (keyboard
// animations, a refit), at most 6 s.
- (void)settle {
    [NSThread sleepForTimeInterval:1.0];
    CGRect last = self.webView.frame;
    for (int i = 0; i < 10; i++) {
        [NSThread sleepForTimeInterval:0.5];
        CGRect now = self.webView.frame;
        if (CGRectEqualToRect(now, last))
            return;
        last = now;
    }
}

// The app's own account of the layout (termios doctor terminal), saved in
// the guest for the workflow to print. Needs the keyboard, to type it.
- (void)doctor:(NSString *)name {
    if (!self.keyboardShown)
        return;
    [self type:[NSString stringWithFormat:@"termios doctor terminal > /root/touch-doctor-%@.txt 2>&1\n", name]];
    [NSThread sleepForTimeInterval:8];
}

// The keyboard's first-use sheet ("Speed up your typing...").
- (void)dismissKeyboardTips {
    for (XCUIApplication *app in @[self.app, [[XCUIApplication alloc] initWithBundleIdentifier:@"com.apple.springboard"]]) {
        XCUIElement *button = app.buttons[@"Continue"];
        if (button.exists && button.isHittable) {
            [self info:@"keyboard-tips" detail:@"dismissed the keyboard's first-use sheet"];
            [button tap];
            [self settle];
        }
    }
}

// The top of whatever covers the bottom of the screen: the key bar's
// buttons and the keyboard (CGFLOAT_MAX when neither is shown).
- (CGFloat)coverTop {
    CGFloat top = CGFLOAT_MAX;
    XCUIElement *settings = self.app.buttons[@"Settings"];
    if (settings.exists && !CGRectIsEmpty(settings.frame))
        top = MIN(top, CGRectGetMinY(settings.frame));
    if (self.keyboardShown)
        top = MIN(top, CGRectGetMinY(self.app.keyboards.firstMatch.frame));
    return top;
}

- (CGRect)promptBox:(TouchShot *)shot {
    return [self find:isMagenta in:shot rect:self.webView.frame];
}

- (void)tapTerminal {
    [[self.webView coordinateWithNormalizedOffset:CGVectorMake(0.5, 0.3)] tap];
}

- (void)showKeyboard {
    if (!self.keyboardShown)
        [self tapTerminal];
    [self waitUntil:^BOOL { return self.keyboardShown; } timeout:8];
    [self dismissKeyboardTips];
    [self settle];
}

- (void)hideKeyboardWithButton {
    XCUIElement *hide = self.app.buttons[@"Hide Keyboard"];
    if (hide.exists)
        [hide tap];
    [self waitUntil:^BOOL { return !self.keyboardShown; } timeout:8];
    [self settle];
}

// A two-finger double tap on the terminal; NO when XCUITest could not make
// it. XCUITest puts the two touches 5 points inside the top and bottom edges
// of the element tapped: on the window they land on the status bar and the
// home indicator, and on the web view it finds no element (the page is in
// another process). The view that holds the web view (the innermost element
// around it) is tapped instead, when it covers no more than the terminal.
- (BOOL)twoFingerDoubleTap {
    XCUIElementQuery *holders = [self.app.otherElements containingType:XCUIElementTypeWebView identifier:nil];
    NSUInteger count = holders.count;
    XCUIElement *holder = count ? [holders elementBoundByIndex:count - 1] : nil;
    CGRect web = self.webView.frame;
    CGRect frame = holder.exists ? holder.frame : CGRectNull;
    if (CGRectIsNull(frame) || CGRectGetMinY(frame) < CGRectGetMinY(web) - 4 || CGRectGetMaxY(frame) > CGRectGetMaxY(web) + 4) {
        [self info:@"two-finger-double-tap-full-screen" detail:[NSString stringWithFormat:
                @"no element on the terminal alone to tap (innermost around the web view %@, terminal %@)",
                rectText(frame), rectText(web)]];
        return NO;
    }
    __block BOOL failed = NO;
    XCTExpectedFailureOptions *options = [XCTExpectedFailureOptions nonStrictOptions];
    options.issueMatcher = ^BOOL(XCTIssue *issue) {
        if (!failed)
            [self info:@"two-finger-double-tap-full-screen" detail:@"XCUITest could not make the two-finger tap"];
        failed = YES;
        return YES;
    };
    self.issueExpected = YES;
    XCTExpectFailureWithOptionsInBlock(@"XCUITest may not synthesize a two-finger tap", options, ^{
        [holder tapWithNumberOfTaps:2 numberOfTouches:2];
    });
    self.issueExpected = NO;
    return !failed;
}

- (void)type:(NSString *)text {
    [self.app typeText:text];
}

// Runs a command that fills the screen, and waits for the prompt after it.
- (void)typeForLongOutput:(NSString *)command {
    [self type:command];
    [NSThread sleepForTimeInterval:2];
    [self waitUntil:^BOOL {
        CGRect box = [self promptBox:[self shot:nil]];
        return !CGRectIsNull(box) && CGRectGetMaxY(box) >= MIN(CGRectGetMaxY(self.webView.frame), self.coverTop) - 2.5 * CGRectGetHeight(box);
    } timeout:40];
    [NSThread sleepForTimeInterval:1];
}

// A slow drag in the terminal that ends with the finger held still, so
// nothing glides on afterwards.
- (void)dragFrom:(CGFloat)y by:(CGFloat)dy {
    XCUICoordinate *start = [self.webView coordinateWithNormalizedOffset:CGVectorMake(0.5, y)];
    XCUICoordinate *end = [start coordinateWithOffset:CGVectorMake(0, dy)];
    [start pressForDuration:0.05 thenDragToCoordinate:end withVelocity:500 thenHoldForDuration:0.3];
}

// A quick sideways swipe across the terminal.
- (void)swipeSideways:(CGFloat)dx {
    XCUICoordinate *start = [self.webView coordinateWithNormalizedOffset:CGVectorMake(dx < 0 ? 0.85 : 0.15, 0.4)];
    [start pressForDuration:0.05 thenDragToCoordinate:[start coordinateWithOffset:CGVectorMake(dx, 12)]
                withVelocity:900 thenHoldForDuration:0];
    [self settle];
}

// The left edge of the active session's tab; -1 without the tab strip.
- (CGFloat)activeTab {
    CGFloat top = CGRectGetMinY(self.webView.frame);
    for (XCUIElement *tab in [self.app.buttons matchingPredicate:[NSPredicate predicateWithFormat:@"selected == YES"]].allElementsBoundByIndex) {
        if (CGRectGetMaxY(tab.frame) <= top + 1)
            return CGRectGetMinX(tab.frame);
    }
    return -1;
}

// The text continues where the keyboard was while a finger still drags it.
// The host takes the pictures (run.sh), as XCUITest waits for the gesture.
- (void)checkTextUnderDraggedKeyboard {
    [self showKeyboard];
    [self typeForLongOutput:@"clear; sh t\n"];
    CGFloat bottom = CGRectGetMaxY(self.webView.frame);
    CGRect keyboard = self.app.keyboards.firstMatch.frame;
    CGFloat finger = CGRectGetMinY(keyboard) + CGRectGetHeight(keyboard) * 0.6;
    NSString *capture = [self.outDir stringByAppendingPathComponent:@"capture"];
    [NSData.data writeToFile:capture atomically:NO];
    XCUICoordinate *start = [self.webView coordinateWithNormalizedOffset:CGVectorMake(0.5, 0.3)];
    XCUICoordinate *end = [[self.app coordinateWithNormalizedOffset:CGVectorMake(0, 0)]
            coordinateWithOffset:CGVectorMake(CGRectGetMidX(self.app.frame), finger)];
    [start pressForDuration:0.05 thenDragToCoordinate:end withVelocity:400 thenHoldForDuration:8];
    [NSFileManager.defaultManager removeItemAtPath:capture error:nil];
    [self settle];
    // The most text seen in the uncovered part of any picture.
    CGRect uncovered = CGRectMake(0, bottom + 4, 24, finger - 24 - bottom);
    double most = 0;
    int pictures = 0;
    for (int n = 1; n < 100; n++) {
        NSString *path = [self.outDir stringByAppendingPathComponent:[NSString stringWithFormat:@"during-%02d.png", n]];
        NSData *data = [NSData dataWithContentsOfFile:path];
        if (data == nil)
            break;
        UIImage *image = [UIImage imageWithData:data scale:UIScreen.mainScreen.scale];
        // The last one may not be complete.
        if (image == nil)
            continue;
        pictures++;
        TouchShot *shot = [self pixelsOf:image];
        most = MAX(most, [self textRowsIn:shot rect:uncovered]);
    }
    [self check:@"text-under-dragged-keyboard" ok:most > 0.35 detail:[NSString stringWithFormat:
            @"%.0f%% of the pixel rows from y %.0f to %.0f had text, in %d pictures", most * 100,
            CGRectGetMinY(uncovered), CGRectGetMaxY(uncovered), pictures]];
    [self check:@"long-drag-hides-keyboard" ok:!self.keyboardShown detail:self.layoutText];
    [self shot:@"after-long-drag"];
}

// The share of pixel rows in rect with text in strong contrast to the row's
// first pixel, on a light or dark theme. Numbered lines fill about half; the
// keyboard's few letters at the left edge far less.
- (double)textRowsIn:(TouchShot *)shot rect:(CGRect)rect {
    const uint8_t *p = shot.pixels.bytes;
    long y0 = (long) (CGRectGetMinY(rect) * shot.scale), y1 = MIN((long) shot.height, (long) (CGRectGetMaxY(rect) * shot.scale));
    long x1 = MIN((long) shot.width, (long) (CGRectGetMaxX(rect) * shot.scale)), rows = 0;
    for (long y = y0; y < y1; y++) {
        for (long x = 0; x < x1; x++) {
            const uint8_t *px = p + (y * shot.width + x) * 4;
            const uint8_t *edge = p + y * shot.width * 4;
            if (abs(px[0] - edge[0]) + abs(px[1] - edge[1]) + abs(px[2] - edge[2]) > 300) {
                rows++;
                break;
            }
        }
    }
    return y1 > y0 ? (double) rows / (y1 - y0) : 0;
}

// Copying what a long press selected, with its handles: a word, then more
// rows; pasted into a command that looks at it.
- (void)checkCopy {
    [self showKeyboard];
    [self typeForLongOutput:@"clear; sh t\n"];
    NSInteger before = UIPasteboard.generalPasteboard.changeCount;
    XCUICoordinate *number = [[self.webView coordinateWithNormalizedOffset:CGVectorMake(0, 0.4)] coordinateWithOffset:CGVectorMake(10, 0)];
    [number pressForDuration:1.0];
    XCUIElement *start = self.app.otherElements[@"Selection Start"], *end = self.app.otherElements[@"Selection End"];
    BOOL handles = [self waitUntil:^BOOL { return start.exists && end.exists; } timeout:4];
    [self shot:@"selection"];
    [self check:@"selection-has-handles" ok:handles detail:[NSString stringWithFormat:@"start %@, end %@",
            handles ? rectText(start.frame) : @"none", handles ? rectText(end.frame) : @"none"]];
    [self tapCopy];
    [self settle];
    NSInteger after = UIPasteboard.generalPasteboard.changeCount;
    [self check:@"copy-fills-clipboard" ok:after != before detail:[NSString stringWithFormat:@"change count %ld, then %ld", (long) before, (long) after]];
    [self type:@"clear; sh c "];
    [self.app.buttons[@"Paste"] tap];
    [self settle];
    [self type:@"\n"];
    __block CGRect green = CGRectNull;
    [self waitUntil:^BOOL {
        green = [self find:isGreen in:[self shot:nil] rect:self.webView.frame];
        return !CGRectIsNull(green);
    } timeout:8];
    [self shot:@"copied-word"];
    [self check:@"copied-word-is-the-number" ok:!CGRectIsNull(green) detail:[NSString stringWithFormat:@"green block %@", rectText(green)]];

    // The end handle, four rows down.
    [self typeForLongOutput:@"clear; sh t\n"];
    [number pressForDuration:1.0];
    handles = [self waitUntil:^BOOL { return end.exists; } timeout:4];
    if (handles) {
        CGFloat y = CGRectGetMidY(end.frame);
        XCUICoordinate *grip = [end coordinateWithNormalizedOffset:CGVectorMake(0.5, 0.7)];
        [grip pressForDuration:0.1 thenDragToCoordinate:[grip coordinateWithOffset:CGVectorMake(20, 60)] withVelocity:300 thenHoldForDuration:0.3];
        [self settle];
        CGFloat moved = end.exists ? CGRectGetMidY(end.frame) - y : 0;
        [self shot:@"handle-dragged"];
        [self check:@"handle-extends-selection" ok:moved > 30 detail:[NSString stringWithFormat:@"the end moved %.0f pt down", moved]];
        before = UIPasteboard.generalPasteboard.changeCount;
        [self tapCopy];
        [self settle];
        [self check:@"copy-after-handle" ok:UIPasteboard.generalPasteboard.changeCount != before && !end.exists
             detail:@"the clipboard changed and the selection is gone"];
    }
}

- (void)tapCopy {
    XCUIElement *item = self.app.menuItems[@"Copy"], *button = self.app.buttons[@"Copy"];
    [self waitUntil:^BOOL { return item.exists || button.exists; } timeout:4];
    if (item.exists)
        [item tap];
    else if (button.exists)
        [button tap];
}

- (void)checkKeyBarOrder {
    [self showKeyboard];
    CGFloat last = -1;
    BOOL ordered = YES;
    NSMutableArray<NSString *> *places = [NSMutableArray new];
    for (NSString *name in @[@"Escape", @"Tab", @"Control", @"Paste", @"Settings", @"Hide Keyboard"]) {
        // Control is a toggle, which XCUITest may list as a switch.
        XCUIElement *key = [[self.app descendantsMatchingType:XCUIElementTypeAny]
                matchingPredicate:[NSPredicate predicateWithFormat:@"label == %@", name]].firstMatch;
        CGFloat x = key.exists ? CGRectGetMinX(key.frame) : -1;
        ordered = ordered && x > last;
        last = x;
        [places addObject:[NSString stringWithFormat:@"%@ %.0f", name, x]];
    }
    [self check:@"key-bar-order" ok:ordered detail:[places componentsJoinedByString:@", "]];
}

// Holding Delete gets faster, not slower: guest.sh counts the Backspaces of a
// short and a long hold.
- (void)holdDelete:(double)seconds {
    [self type:[NSString stringWithFormat:@"clear; sh d %.0f\n", seconds + 6]];
    [NSThread sleepForTimeInterval:2];
    XCUIElement *key = [[self.app.keyboards descendantsMatchingType:XCUIElementTypeAny]
            matchingPredicate:[NSPredicate predicateWithFormat:@"label ==[c] 'delete'"]].firstMatch;
    [key pressForDuration:seconds];
    [NSThread sleepForTimeInterval:6];
}

- (void)checkHeldDelete {
    [self showKeyboard];
    [self holdDelete:2.5];
    [self holdDelete:7];
    __block CGRect green = CGRectNull;
    [self waitUntil:^BOOL {
        green = [self find:isGreen in:[self shot:nil] rect:self.webView.frame];
        return !CGRectIsNull(green);
    } timeout:5];
    [self shot:@"held-delete"];
    [self check:@"held-delete-gets-faster" ok:!CGRectIsNull(green)
         detail:[NSString stringWithFormat:@"green block %@", rectText(green)]];
}

- (void)checkSessionSwipes {
    [self showKeyboard];
    [self typeForLongOutput:@"clear; sh t\n"];
    // One session: a swipe to the right does nothing, one to the left opens
    // a second.
    TouchShot *one = [self shot:nil];
    [self swipeSideways:220];
    double changed = [self changedRowsFrom:one to:[self shot:nil] rect:self.webView.frame];
    [self check:@"swipe-with-one-session" ok:changed < 0.1 detail:[NSString stringWithFormat:@"%.0f%% of the pixel rows changed", changed * 100]];
    [self swipeSideways:-220];
    BOOL opened = [self waitUntil:^BOOL { return self.activeTab > 40; } timeout:10];
    [self check:@"swipe-past-last-opens-session" ok:opened detail:[NSString stringWithFormat:@"active tab at x %.0f", self.activeTab]];
    if (!opened)
        return;
    [NSThread sleepForTimeInterval:3];
    [self shot:@"second-session"];
    CGFloat second = self.activeTab;
    [self swipeSideways:220];
    CGFloat first = self.activeTab;
    [self shot:@"swiped-to-first"];
    [self check:@"swipe-between-sessions" ok:second > 0 && first >= 0 && first < second
         detail:[NSString stringWithFormat:@"active tab at x %.0f; %.0f after a swipe back", second, first]];
    [self check:@"session-swipe-keeps-keyboard" ok:self.keyboardShown detail:self.layoutText];
    [self hideKeyboardWithButton];
    TouchShot *before = [self shot:nil];
    [self dragFrom:0.3 by:200];
    [self settle];
    changed = [self changedRowsFrom:before to:[self shot:nil] rect:self.webView.frame];
    [self check:@"scroll-with-two-sessions" ok:changed > 0.3 && self.activeTab == first
         detail:[NSString stringWithFormat:@"%.0f%% of the pixel rows changed", changed * 100]];
    [self swipeSideways:-220];
    [self check:@"session-swipe-keeps-keyboard-hidden" ok:!self.keyboardShown && self.activeTab == second detail:self.layoutText];
    [self swipeSideways:220];
}

// A command typed now runs, and its green block shows in the terminal.
- (BOOL)commandRuns {
    [self showKeyboard];
    [self type:@"clear; sh c 5\n"];
    return [self waitUntil:^BOOL {
        return !CGRectIsNull([self find:isGreen in:[self shot:nil] rect:self.webView.frame]);
    } timeout:15];
}

// With two sessions open: a program's title reaches the session's tab, and
// both the background and a rotation leave the sessions as they were, with
// the terminal its old size and taking input.
- (void)checkSessionsStay {
    [self showKeyboard];
    [self type:@"printf '\\033]0;touch-title\\007'\n"];
    XCUIElement *titled = [self.app.buttons matchingPredicate:
            [NSPredicate predicateWithFormat:@"label CONTAINS 'touch-title'"]].firstMatch;
    BOOL named = [titled waitForExistenceWithTimeout:10];
    [self shot:@"titled-tab"];
    [self check:@"title-reaches-tab" ok:named && titled.selected
         detail:named ? rectText(titled.frame) : @"no tab has the title"];

    CGFloat tab = self.activeTab;
    CGRect before = self.webView.frame;
    [XCUIDevice.sharedDevice pressButton:XCUIDeviceButtonHome];
    (void) [self.app waitForState:XCUIApplicationStateRunningBackground timeout:10];
    [NSThread sleepForTimeInterval:3];
    [self.app activate];
    (void) [self.app waitForState:XCUIApplicationStateRunningForeground timeout:10];
    [self settle];
    BOOL runs = [self commandRuns];
    [self shot:@"after-background"];
    [self check:@"input-after-background" ok:runs detail:@"a command typed after coming back runs"];
    [self check:@"layout-after-background" ok:self.activeTab == tab && CGRectEqualToRect(self.webView.frame, before)
         detail:[NSString stringWithFormat:@"active tab at x %.0f, then %.0f; terminal %@, then %@", tab, self.activeTab,
                 rectText(before), rectText(self.webView.frame)]];

    XCUIDevice.sharedDevice.orientation = UIDeviceOrientationLandscapeLeft;
    BOOL turned = [self waitUntil:^BOOL { return CGRectGetWidth(self.app.frame) > CGRectGetHeight(self.app.frame); } timeout:10];
    [self settle];
    CGRect wide = self.webView.frame;
    [self shot:@"landscape"];
    [self check:@"terminal-fits-landscape" ok:turned && CGRectGetWidth(wide) > CGRectGetWidth(before) &&
            CGRectGetHeight(wide) > 0 && CGRectGetMaxY(wide) <= self.coverTop + 0.5
         detail:self.layoutText];
    XCUIDevice.sharedDevice.orientation = UIDeviceOrientationPortrait;
    [self waitUntil:^BOOL { return CGRectGetWidth(self.app.frame) < CGRectGetHeight(self.app.frame); } timeout:10];
    [self settle];
    runs = [self commandRuns];
    [self shot:@"after-rotation"];
    [self check:@"input-after-rotation" ok:runs detail:@"a command typed after turning back runs"];
    [self check:@"layout-after-rotation" ok:self.activeTab == tab && CGRectEqualToRect(self.webView.frame, before)
         detail:[NSString stringWithFormat:@"active tab at x %.0f, then %.0f; terminal %@, then %@", tab, self.activeTab,
                 rectText(before), rectText(self.webView.frame)]];
}

// A drag from the terminal down to three quarters of the way into the
// keyboard: far enough that it hides, and clear of the home indicator at the
// screen's bottom edge, where a touch can reach the system's own gestures.
- (void)dragDownOntoKeyboard {
    CGRect screen = self.app.frame;
    CGFloat y = CGRectGetMaxY(screen) - 120;
    if (self.keyboardShown) {
        CGRect keyboard = self.app.keyboards.firstMatch.frame;
        y = MIN(y, CGRectGetMinY(keyboard) + CGRectGetHeight(keyboard) * 0.75);
    }
    XCUICoordinate *start = [self.webView coordinateWithNormalizedOffset:CGVectorMake(0.5, 0.3)];
    XCUICoordinate *origin = [self.app coordinateWithNormalizedOffset:CGVectorMake(0, 0)];
    XCUICoordinate *end = [origin coordinateWithOffset:CGVectorMake(CGRectGetMidX(screen), y)];
    [start pressForDuration:0.05 thenDragToCoordinate:end withVelocity:600 thenHoldForDuration:0.1];
}

// After the keyboard hides, nothing of it is left: the key bar went down
// with it (its Settings button is gone from the screen) and the terminal
// reaches down to the home indicator.
- (void)checkKeyboardAllTheWayDown:(NSString *)name {
    XCUIElement *settings = self.app.buttons[@"Settings"];
    BOOL bar = settings.exists && !CGRectIsEmpty(settings.frame) &&
        CGRectGetMinY(settings.frame) < CGRectGetMaxY(self.app.frame);
    CGFloat gap = CGRectGetMaxY(self.app.frame) - CGRectGetMaxY(self.webView.frame);
    [self check:name ok:!self.keyboardShown && !bar && gap <= 40 detail:[NSString stringWithFormat:
            @"%.1f pt between the terminal and the screen's bottom; %@", gap, self.layoutText]];
    // Under the last row the terminal shows its background (light in these
    // checks), not a black band across its width.
    CGRect web = self.webView.frame;
    CGRect strip = CGRectMake(CGRectGetMinX(web), CGRectGetMaxY(web) - 24, CGRectGetWidth(web), 24);
    CGRect black = [self find:isBlack in:[self shot:nil] rect:strip];
    BOOL band = !CGRectIsNull(black) && CGRectGetWidth(black) >= CGRectGetWidth(web) * 0.9;
    [self check:[name stringByAppendingString:@"-no-black-band"] ok:!band detail:[NSString stringWithFormat:
            @"black pixels in the terminal's last 24 pt: %@", CGRectIsNull(black) ? @"none" : rectText(black)]];
}

// A tap after a hide brings back the keyboard with the key bar on it.
- (void)checkTapBringsKeyboardBack:(NSString *)name {
    [self tapTerminal];
    BOOL back = [self waitUntil:^BOOL { return self.keyboardShown; } timeout:8];
    [self settle];
    XCUIElement *settings = self.app.buttons[@"Settings"];
    BOOL bar = settings.exists && settings.isHittable;
    [self check:name ok:back && bar detail:self.layoutText];
}

// A slow drag from the terminal that ends a share of the way into the
// keyboard, released without a flick. Afterwards the keyboard is either all
// the way up, with the terminal above the key bar, or all the way down,
// with the terminal at the bottom: never stopped partway.
- (void)checkSlowDragInto:(CGFloat)share name:(NSString *)name {
    [self showKeyboard];
    CGRect keyboard = self.app.keyboards.firstMatch.frame;
    CGFloat y = CGRectGetMinY(keyboard) + CGRectGetHeight(keyboard) * share;
    XCUICoordinate *start = [self.webView coordinateWithNormalizedOffset:CGVectorMake(0.5, 0.3)];
    XCUICoordinate *origin = [self.app coordinateWithNormalizedOffset:CGVectorMake(0, 0)];
    XCUICoordinate *end = [origin coordinateWithOffset:CGVectorMake(CGRectGetMidX(self.app.frame), y)];
    [start pressForDuration:0.05 thenDragToCoordinate:end withVelocity:60 thenHoldForDuration:1.0];
    [self settle];
    [NSThread sleepForTimeInterval:1];
    CGRect web = self.webView.frame;
    CGFloat screenBottom = CGRectGetMaxY(self.app.frame);
    BOOL ok;
    if (self.keyboardShown) {
        CGRect now = self.app.keyboards.firstMatch.frame;
        XCUIElement *settings = self.app.buttons[@"Settings"];
        ok = fabs(CGRectGetMaxY(now) - screenBottom) < 1 && settings.exists &&
            CGRectGetMaxY(web) <= CGRectGetMinY(settings.frame) + 0.5;
    } else {
        ok = screenBottom - CGRectGetMaxY(web) <= 40;
    }
    [self check:name ok:ok detail:[NSString stringWithFormat:@"released %.0f%% into the keyboard; %@",
            share * 100, self.layoutText]];
    [self shot:name];
}

#pragma mark Permission prompts

// The buttons of the permission prompt (app/GuestConsent.m), by identifier.
- (XCUIElement *)consentButton:(NSString *)name {
    return self.app.buttons[[@"consent." stringByAppendingString:name]];
}

- (NSString *)consentButtonIds {
    NSPredicate *ours = [NSPredicate predicateWithFormat:@"identifier BEGINSWITH 'consent.'"];
    NSMutableArray<NSString *> *ids = [NSMutableArray array];
    for (XCUIElement *button in [self.app.buttons matchingPredicate:ours].allElementsBoundByIndex)
        [ids addObject:[button.identifier substringFromIndex:8]];
    return [[ids sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" "];
}

// A text of the prompt on screen that contains text (the command sudo shows,
// which tells the sudo prompts apart).
- (XCUIElement *)consentText:(NSString *)text {
    return [self.app.staticTexts matchingPredicate:[NSPredicate predicateWithFormat:@"label CONTAINS %@", text]]
            .firstMatch;
}

// Taps Deny once the buttons are live and waits until the prompt showing
// text has closed.
- (BOOL)denyConsentShowing:(NSString *)text {
    XCUIElement *deny = [self consentButton:@"deny"];
    XCUIElement *shown = [self consentText:text];
    [NSThread sleepForTimeInterval:2.5];
    if (!deny.exists || !shown.exists)
        return NO;
    [deny tap];
    return [self waitUntil:^BOOL { return !shown.exists; } timeout:6];
}

// The first snapshot of element within timeout seconds, or nil.
- (id<XCUIElementSnapshot>)firstSnapshot:(XCUIElement *)element timeout:(double)timeout {
    id<XCUIElementSnapshot> snapshot = nil;
    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    while (snapshot == nil && CFAbsoluteTimeGetCurrent() - start < timeout) {
        NSError *error = nil;
        snapshot = [element snapshotWithError:&error];
    }
    return snapshot;
}

// sh s (guest.sh) runs, as an ordinary user, sudo id -u, at once sudo echo
// with a long text, 5 s later sudo id -g, then reads the clipboard: four
// prompts. sudo's has only Deny and Confirm; every prompt's buttons sit in
// the same slots whatever the text; a prompt right after another says so and
// takes no tap for 2 s; a Deny of sudo leaves no cooldown; a touch that began
// before a prompt appeared does not count; the clipboard prompt offers Always
// Allow in a slot of its own.
- (void)checkConsentPrompts {
    [self showKeyboard];
    [self type:@"clear; sh s\n"];

    // The first prompt. The snapshot that finds it shows whether Deny is
    // still inert; one that comes after the first 600 ms only sees it live.
    XCUIElement *deny = [self consentButton:@"deny"];
    XCUIElement *confirm = [self consentButton:@"confirm"];
    id<XCUIElementSnapshot> snapshot = [self firstSnapshot:deny timeout:25];
    if (![self check:@"consent-sudo-shown" ok:snapshot != nil detail:@"the sudo prompt appeared"])
        return;
    if (!snapshot.enabled)
        [self check:@"consent-buttons-inert-at-first" ok:YES detail:@"Deny was inert when the prompt was first seen"];
    else
        [self info:@"consent-buttons-inert-at-first" detail:@"the prompt was first seen after its inert period"];
    [NSThread sleepForTimeInterval:1.0];
    [self shot:@"consent-sudo"];
    [self check:@"consent-sudo-first-command" ok:[self consentText:@"id -u"].exists
         detail:@"the prompt names sudo /usr/bin/id -u"];
    NSString *ids = self.consentButtonIds;
    [self check:@"consent-sudo-only-deny-and-confirm" ok:[ids isEqualToString:@"confirm deny"] detail:ids];
    [self check:@"consent-sudo-buttons-live" ok:deny.isEnabled && confirm.isEnabled
         detail:@"Deny and Confirm take taps after the first moments"];
    CGRect denyFrame = deny.frame, confirmFrame = confirm.frame;
    // sudo's two buttons sit next to each other: Confirm in the slot right
    // above Deny (right of it in landscape), with no blank slot between.
    [self check:@"consent-sudo-adjacent" ok:!CGRectIsEmpty(denyFrame) && !CGRectIsEmpty(confirmFrame) &&
            (fabs(CGRectGetMinY(denyFrame) - CGRectGetMaxY(confirmFrame)) <= 12 ||
             fabs(CGRectGetMinX(confirmFrame) - CGRectGetMaxX(denyFrame)) <= 12)
         detail:[NSString stringWithFormat:@"Deny %@, Confirm %@", rectText(denyFrame), rectText(confirmFrame)]];

    // The second prompt follows at once, with a much longer command. Every
    // time below is counted from before the tap that closed the first, so
    // before the second appeared: within 2 s its buttons must take no tap.
    [NSThread sleepForTimeInterval:1.0];
    CFAbsoluteTime closing = CFAbsoluteTimeGetCurrent();
    [deny tap];
    id<XCUIElementSnapshot> notice = [self firstSnapshot:[self consentText:@"right after the last one"] timeout:10];
    [self check:@"consent-back-to-back-said" ok:notice != nil
         detail:@"the prompt that followed at once says it came right after the last one"];
    if (notice != nil) {
        id<XCUIElementSnapshot> second = [self firstSnapshot:deny timeout:2];
        double seen = CFAbsoluteTimeGetCurrent() - closing;
        id<XCUIElementSnapshot> secondConfirm = [self firstSnapshot:confirm timeout:2];
        if (second != nil && seen < 2.0)
            [self check:@"consent-back-to-back-inert" ok:!second.enabled
                 detail:[NSString stringWithFormat:@"Deny %@ %.2f s after the last prompt closed",
                         second.enabled ? @"live" : @"inert", seen]];
        else
            [self info:@"consent-back-to-back-inert" detail:[NSString stringWithFormat:@"seen too late (%.2f s)", seen]];
        if (second != nil && secondConfirm != nil)
            [self check:@"consent-slots-fixed" ok:CGRectEqualToRect(second.frame, denyFrame) &&
                    CGRectEqualToRect(secondConfirm.frame, confirmFrame)
                 detail:[NSString stringWithFormat:@"short command: Deny %@, Confirm %@; long: Deny %@, Confirm %@",
                         rectText(denyFrame), rectText(confirmFrame), rectText(second.frame),
                         rectText(secondConfirm.frame)]];
        if (second != nil) {
            CGRect frame = second.frame;
            XCUICoordinate *origin = [self.app coordinateWithNormalizedOffset:CGVectorMake(0, 0)];
            [[origin coordinateWithOffset:CGVectorMake(CGRectGetMidX(frame), CGRectGetMidY(frame))] tap];
            double tapped = CFAbsoluteTimeGetCurrent() - closing;
            [NSThread sleepForTimeInterval:0.5];
            BOOL survived = [self consentText:@"right after the last one"].exists;
            NSString *detail = [NSString stringWithFormat:@"a tap on Deny %.2f s after the last prompt closed %@",
                    tapped, survived ? @"was ignored" : @"denied"];
            if (tapped < 2.0)
                [self check:@"consent-back-to-back-tap-ignored" ok:survived detail:detail];
            else
                [self info:@"consent-back-to-back-tap-ignored" detail:[@"not measurable: " stringByAppendingString:detail]];
        }
    }
    if ([self consentText:@"jumps over"].exists) {
        [self shot:@"consent-sudo-long"];
        [self check:@"consent-sudo-long-denied" ok:[self denyConsentShowing:@"jumps over"] detail:@"Deny closed it"];
    }

    // A press on the place of Deny that begins before the next prompt
    // appears (sh s waits 5 s) and ends after its buttons are live: it must
    // not deny.
    XCUICoordinate *origin = [self.app coordinateWithNormalizedOffset:CGVectorMake(0, 0)];
    XCUIElement *third = [self consentText:@"id -g"];
    BOOL before = !third.exists;
    [[origin coordinateWithOffset:CGVectorMake(CGRectGetMidX(denyFrame), CGRectGetMidY(denyFrame))]
            pressForDuration:9.0];
    BOOL again = [third waitForExistenceWithTimeout:10];
    [self check:@"consent-sudo-asks-again" ok:again detail:@"another sudo seconds after a Deny shows a prompt"];
    if (before)
        [self check:@"consent-touch-from-before-ignored" ok:again
             detail:@"a press that began before the prompt and ended on Deny did not deny"];
    else
        [self info:@"consent-touch-from-before-ignored" detail:@"the prompt was up before the press began"];
    if (again) {
        [self shot:@"consent-sudo-again"];
        ids = self.consentButtonIds;
        [self check:@"consent-sudo-again-only-deny-and-confirm" ok:[ids isEqualToString:@"confirm deny"] detail:ids];
        [self check:@"consent-sudo-again-denied" ok:[self denyConsentShowing:@"id -g"] detail:@"Deny closed the prompt"];
    }

    // Reading the clipboard, which Settings can set to Always: Deny in the
    // same slot as for sudo, Allow Once in Confirm's, Always Allow in neither.
    BOOL clipboard = [[self consentButton:@"allow-once"] waitForExistenceWithTimeout:25];
    if ([self check:@"consent-clipboard-shown" ok:clipboard detail:@"the clipboard prompt appeared"]) {
        [self shot:@"consent-clipboard"];
        ids = self.consentButtonIds;
        XCUIElement *always = [self consentButton:@"always-allow"];
        [self check:@"consent-always-allow-offered" ok:always.exists detail:ids];
        CGRect alwaysFrame = always.exists ? always.frame : CGRectNull;
        CGRect onceFrame = [self consentButton:@"allow-once"].frame;
        [self check:@"consent-slots-shared" ok:CGRectEqualToRect(deny.frame, denyFrame) &&
                CGRectEqualToRect(onceFrame, confirmFrame) && !CGRectIntersectsRect(alwaysFrame, denyFrame) &&
                !CGRectIntersectsRect(alwaysFrame, confirmFrame)
             detail:[NSString stringWithFormat:@"Deny %@, Allow Once %@, Always Allow %@", rectText(deny.frame),
                     rectText(onceFrame), rectText(alwaysFrame)]];
        [self check:@"consent-clipboard-denied" ok:[self denyConsentShowing:@"clipboard"]
             detail:@"Deny closed the prompt"];
    }
    [NSThread sleepForTimeInterval:2];
    [self showKeyboard];
    [self type:@"clear; cat /root/touch-sudo.txt /root/touch-clipboard.txt\n"];
    [NSThread sleepForTimeInterval:3];
    [self shot:@"consent-messages"];
}

- (NSString *)layoutText {
    CGRect web = self.webView.frame;
    NSString *keyboard = self.keyboardShown ? rectText(self.app.keyboards.firstMatch.frame) : @"hidden";
    XCUIElement *settings = self.app.buttons[@"Settings"];
    return [NSString stringWithFormat:@"terminal %@, key bar buttons %@, keyboard %@", rectText(web),
            settings.exists ? rectText(settings.frame) : @"none", keyboard];
}

// After output, the prompt's magenta block must be on screen, above the key
// bar and keyboard, and in the terminal's last rows.
- (void)checkPromptAtBottom:(NSString *)name shot:(TouchShot *)shot {
    CGRect box = [self promptBox:shot];
    CGFloat cover = self.coverTop;
    CGRect web = self.webView.frame;
    BOOL visible = !CGRectIsNull(box) && CGRectGetMaxY(box) <= cover + 0.5;
    BOOL bottom = !CGRectIsNull(box) && CGRectGetMaxY(box) >= MIN(CGRectGetMaxY(web), cover) - 2.5 * CGRectGetHeight(box);
    [self check:name ok:visible && bottom detail:[NSString stringWithFormat:
            @"prompt block %@; covered from y %.1f; %@", rectText(box), cover == CGFLOAT_MAX ? -1 : cover, self.layoutText]];
}

#pragma mark The checks

- (void)testTerminalTouch {
    [self.app launch];
    BOOL loaded = [self.webView waitForExistenceWithTimeout:90];
    [self check:@"terminal-shown" ok:loaded detail:@"the terminal's web view exists"];
    if (!loaded) {
        [self shot:@"no-terminal"];
        [self log:self.app.debugDescription];
        return;
    }
    BOOL prompt = [self waitUntil:^BOOL { return !CGRectIsNull([self promptBox:[self shot:nil]]); } timeout:90];
    [self check:@"prompt-shown" ok:prompt detail:@"the test shell's prompt is on screen"];
    [self shot:@"start"];

    // 1. The keyboard comes up with the session; the terminal ends at the
    // key bar above it.
    [self showKeyboard];
    BOOL keyboard = self.keyboardShown;
    [self check:@"software-keyboard" ok:keyboard detail:@"the software keyboard is shown (no hardware keyboard)"];
    [self shot:@"keyboard"];
    CGRect web = self.webView.frame;
    XCUIElement *settings = self.app.buttons[@"Settings"];
    CGFloat barButtons = settings.exists ? CGRectGetMinY(settings.frame) : -1;
    [self check:@"terminal-ends-above-key-bar" ok:settings.exists && CGRectGetMaxY(web) <= barButtons + 0.5
         detail:self.layoutText];
    if (keyboard) {
        CGFloat keys = CGRectGetMinY(self.app.keyboards.firstMatch.frame);
        [self check:@"terminal-ends-above-keyboard" ok:CGRectGetMaxY(web) <= keys + 0.5 detail:self.layoutText];
    }

    // 1. Long output with the keyboard up: the last line (the prompt) stays
    // above the key bar.
    [self typeForLongOutput:@"sh t\n"];
    [self checkPromptAtBottom:@"last-line-above-keyboard" shot:[self shot:@"long-output-keyboard"]];
    [self doctor:@"1-keyboard-up"];

    // 5. The hide-keyboard button: the terminal grows and stays at the bottom.
    [self hideKeyboardWithButton];
    [self check:@"hide-button-hides-keyboard" ok:!self.keyboardShown detail:self.layoutText];
    [self checkKeyboardAllTheWayDown:@"hide-button-takes-key-bar-down"];
    [self checkPromptAtBottom:@"hide-keeps-bottom" shot:[self shot:@"after-hide-button"]];

    // A tap brings the keyboard back; the terminal shrinks and stays at the
    // bottom.
    [self tapTerminal];
    BOOL back = [self waitUntil:^BOOL { return self.keyboardShown; } timeout:8];
    [self settle];
    [self check:@"tap-shows-keyboard" ok:back detail:self.layoutText];
    [self checkPromptAtBottom:@"show-keeps-bottom" shot:[self shot:@"after-tap"]];

    // 2. A swipe with the keyboard up moves the scrollback.
    TouchShot *before = [self shot:nil];
    [self dragFrom:0.2 by:220];
    [self settle];
    TouchShot *after = [self shot:@"swipe-keyboard-up"];
    web = self.webView.frame;
    CGRect visible = CGRectMake(web.origin.x, web.origin.y, web.size.width, MIN(CGRectGetMaxY(web), self.coverTop) - web.origin.y);
    double changed = [self changedRowsFrom:before to:after rect:visible];
    [self check:@"swipe-scrolls-keyboard-up" ok:changed > 0.3 detail:[NSString stringWithFormat:
            @"%.0f%% of the terminal's pixel rows changed after a 220 pt drag; keyboard %@", changed * 100,
            self.keyboardShown ? @"shown" : @"hidden"]];
    [self doctor:@"2-after-swipe-keyboard-up"];

    // 2 and 4. With the keyboard hidden: a swipe scrolls, and its end does
    // not bring the keyboard up.
    [self hideKeyboardWithButton];
    before = [self shot:nil];
    [self dragFrom:0.2 by:250];
    [self settle];
    after = [self shot:@"swipe-keyboard-hidden"];
    web = self.webView.frame;
    changed = [self changedRowsFrom:before to:after rect:web];
    [self check:@"swipe-scrolls-keyboard-hidden" ok:changed > 0.3 detail:[NSString stringWithFormat:
            @"%.0f%% of the terminal's pixel rows changed after a 250 pt drag", changed * 100]];
    [self check:@"swipe-keeps-keyboard-hidden" ok:!self.keyboardShown detail:@"after a downward drag"];
    [self dragFrom:0.8 by:-250];
    [self settle];
    [self check:@"swipe-up-keeps-keyboard-hidden" ok:!self.keyboardShown detail:@"after an upward drag"];
    [self shot:@"after-swipes-keyboard-hidden"];

    // 3. Dragging down onto the keyboard hides it, at the bottom of a long
    // scrollback and with no scrollback at all.
    [self showKeyboard];
    [self typeForLongOutput:@"printf '\\033[3J'; clear; sh t\n"];
    [self shot:@"before-drag-to-keyboard"];
    [self dragDownOntoKeyboard];
    [self waitUntil:^BOOL { return !self.keyboardShown; } timeout:4];
    [self settle];
    [self check:@"drag-down-hides-keyboard" ok:!self.keyboardShown detail:@"a drag from the terminal into the keyboard"];
    [self shot:@"after-drag-to-keyboard"];
    [self checkKeyboardAllTheWayDown:@"drag-down-takes-key-bar-down"];
    [self checkTapBringsKeyboardBack:@"tap-after-drag-shows-keyboard"];

    [self showKeyboard];
    [self type:@"printf '\\033[3J'; clear\n"];
    [NSThread sleepForTimeInterval:2];
    [self dragDownOntoKeyboard];
    [self waitUntil:^BOOL { return !self.keyboardShown; } timeout:4];
    [self settle];
    [self check:@"drag-down-hides-keyboard-no-scrollback" ok:!self.keyboardShown
         detail:@"the same drag in a terminal with no scrollback"];
    [self shot:@"after-drag-no-scrollback"];
    [self checkKeyboardAllTheWayDown:@"drag-down-takes-key-bar-down-no-scrollback"];

    // Slow drags that stop partway into the keyboard.
    [self checkSlowDragInto:0.35 name:@"slow-drag-into-keyboard-settles"];
    [self checkSlowDragInto:0.8 name:@"slow-drag-deep-into-keyboard-settles"];
    if (!self.keyboardShown)
        [self checkTapBringsKeyboardBack:@"tap-after-slow-drag-shows-keyboard"];

    // A full-screen program on the alternate screen gets the swipe as arrow
    // keys.
    [self showKeyboard];
    [self type:@"sh a\n"];
    // It has started when the shell's prompt is off the screen.
    [self waitUntil:^BOOL { return CGRectIsNull([self promptBox:[self shot:nil]]); } timeout:30];
    [NSThread sleepForTimeInterval:3];
    [self dragFrom:0.3 by:150];
    __block CGRect blue = CGRectNull;
    [self waitUntil:^BOOL {
        blue = [self find:isBlue in:[self shot:nil] rect:self.webView.frame];
        return !CGRectIsNull(blue);
    } timeout:5];
    [self shot:@"full-screen-program"];
    [self check:@"full-screen-program-gets-swipe" ok:!CGRectIsNull(blue)
         detail:[NSString stringWithFormat:@"blue block %@", rectText(blue)]];
    [self check:@"full-screen-swipe-keeps-keyboard" ok:self.keyboardShown detail:@"a drag above the keyboard"];
    [NSThread sleepForTimeInterval:10];

    // The other gestures on the terminal still work: long-press selection,
    // pinch for the font size, the two-finger double tap for full screen.
    [self type:@"clear; sh t\n"];
    [self settle];
    [self.webView pressForDuration:1.2];
    XCUIElement *copy = self.app.menuItems[@"Copy"];
    XCUIElement *copyButton = self.app.buttons[@"Copy"];
    BOOL menu = [self waitUntil:^BOOL { return copy.exists || copyButton.exists; } timeout:4];
    [self shot:@"long-press"];
    [self check:@"long-press-selects" ok:menu detail:@"the edit menu with Copy after a long press"];
    [self tapTerminal];
    [self settle];

    TouchShot *beforePinch = [self shot:nil];
    [self.webView pinchWithScale:1.8 velocity:1.5];
    [self settle];
    double pinched = [self changedRowsFrom:beforePinch to:[self shot:@"pinch"] rect:self.webView.frame];
    [self check:@"pinch-changes-font-size" ok:pinched > 0.3
         detail:[NSString stringWithFormat:@"%.0f%% of the terminal's pixel rows changed", pinched * 100]];
    [self.webView pinchWithScale:0.55 velocity:-1.5];
    [self settle];

    // Wrap at Words: long lines of command output wrap at words on a
    // phone-wide terminal (termios doctor terminal counts them; guest.sh
    // then shows a green block). The screenshot shows the rows.
    [self showKeyboard];
    [self type:@"clear; sh w\n"];
    __block CGRect green = CGRectNull;
    [self waitUntil:^BOOL {
        green = [self find:isGreen in:[self shot:nil] rect:self.webView.frame];
        return !CGRectIsNull(green);
    } timeout:20];
    [self shot:@"wrap-at-words"];
    [self check:@"wrap-at-words" ok:!CGRectIsNull(green)
         detail:[NSString stringWithFormat:@"green block %@", rectText(green)]];

    [self checkTextUnderDraggedKeyboard];
    [self checkKeyBarOrder];
    [self checkCopy];
    [self checkHeldDelete];
    [self checkSessionSwipes];
    [self checkSessionsStay];

    // Permission prompts.
    [self checkConsentPrompts];

    // The terminal diagnostic, for the record (absent before it existed).
    [self showKeyboard];
    [self type:@"termios doctor terminal > /root/touch-doctor-3-end.txt 2>&1; termios doctor terminal\n"];
    [NSThread sleepForTimeInterval:6];
    [self shot:@"doctor"];
    [self hideKeyboardWithButton];
    [self shot:@"doctor-keyboard-hidden"];

    // A tap XCUITest could not make on the terminal is reported, not
    // failed; a tap made there without full screen fails. Last, since an
    // XCUITest error ends the test.
    BOOL tapped = [self twoFingerDoubleTap];
    XCUIElement *hint = self.app.staticTexts[@"Full screen. Two-finger double tap to leave."];
    BOOL fullScreen = tapped && [self waitUntil:^BOOL { return hint.exists; } timeout:4];
    [self shot:@"two-finger-double-tap"];
    if (tapped)
        [self check:@"two-finger-double-tap-full-screen" ok:fullScreen detail:@"the full screen hint"];
    if (fullScreen) {
        [self settle];
        [self twoFingerDoubleTap];
        [self waitUntil:^BOOL { return self.app.staticTexts[@"Full screen off."].exists; } timeout:4];
        [self settle];
    }
    [self log:[NSString stringWithFormat:@"SUMMARY %lu failed", (unsigned long) self.failures]];
}

@end
