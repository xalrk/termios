// Banners at the top of Termios's window for guest commands (GuestBanner.h),
// and termios toast.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#import "GuestBanner.h"
#import "GuestCommandsSupport.h"
#import "GuestConsent.h"

#define BANNER_MAX_WIDTH 560
#define BANNER_MARGIN 8
#define TOAST_SHORT_SECONDS 2.0
#define TOAST_LONG_SECONDS 3.5
#define TOAST_FADE_SECONDS 0.25

// The look of the notice for arriving files (InboundFiles.m): a rounded box
// in the secondary background colour with a hairline border and footnote
// text. A caption line names the source.
@interface TermiosBannerView : UIView
@property UILabel *caption;
@property UILabel *label;
@property UIButton *stopButton;
@property (copy) void (^stop)(void);
@end

@implementation TermiosBannerView

- (instancetype)initWithCaption:(NSString *)caption text:(NSString *)text stop:(void (^)(void))stop {
    if (self = [super initWithFrame:CGRectZero]) {
        self.backgroundColor = UIColor.secondarySystemBackgroundColor;
        self.layer.cornerRadius = 12;
        self.layer.borderWidth = 1;
        self.layer.borderColor = UIColor.separatorColor.CGColor;
        self.caption = [UILabel new];
        self.caption.font = [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1];
        self.caption.textColor = UIColor.secondaryLabelColor;
        self.caption.text = caption;
        [self addSubview:self.caption];
        self.label = [UILabel new];
        self.label.numberOfLines = 0;
        self.label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
        self.label.textColor = UIColor.labelColor;
        self.label.text = text;
        [self addSubview:self.label];
        if (stop != nil) {
            self.stop = stop;
            self.stopButton = [UIButton buttonWithType:UIButtonTypeSystem];
            [self.stopButton setTitle:@"Stop" forState:UIControlStateNormal];
            self.stopButton.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleHeadline];
            [self.stopButton setTitleColor:UIColor.systemRedColor forState:UIControlStateNormal];
            [self.stopButton addTarget:self action:@selector(stopTapped) forControlEvents:UIControlEventTouchUpInside];
            [self addSubview:self.stopButton];
        }
        self.isAccessibilityElement = NO;
        self.accessibilityElements = self.stopButton != nil ? @[self.caption, self.label, self.stopButton] :
                @[self.caption, self.label];
    }
    return self;
}

- (void)stopTapped {
    void (^stop)(void) = self.stop;
    self.stop = nil;
    self.stopButton.enabled = NO;
    if (stop != nil)
        stop();
}

// Lays the banner out at y in a window, and returns its height.
- (CGFloat)layoutInWindow:(UIWindow *)window y:(CGFloat)y {
    CGFloat width = MIN(window.bounds.size.width - 32, BANNER_MAX_WIDTH);
    CGFloat button = 0;
    if (self.stopButton != nil) {
        [self.stopButton sizeToFit];
        button = MAX(self.stopButton.bounds.size.width, 44) + 8;
    }
    CGFloat inner = width - 24 - button;
    CGSize caption = [self.caption sizeThatFits:CGSizeMake(inner, CGFLOAT_MAX)];
    CGSize text = [self.label sizeThatFits:CGSizeMake(inner, CGFLOAT_MAX)];
    CGFloat height = MAX(caption.height + 2 + text.height + 20, 44);
    self.frame = CGRectMake((window.bounds.size.width - width) / 2, y, width, height);
    self.caption.frame = CGRectMake(12, 10, inner, caption.height);
    self.label.frame = CGRectMake(12, 10 + caption.height + 2, inner, text.height);
    if (self.stopButton != nil)
        self.stopButton.frame = CGRectMake(width - 12 - button + 8, (height - 44) / 2, button - 8, 44);
    return height;
}

@end

// --- Standing banners (main thread) ---

static NSMutableDictionary<NSNumber *, TermiosBannerView *> *banners;

static void layout_banners(void) {
    NSArray<NSNumber *> *tokens = [banners.allKeys sortedArrayUsingSelector:@selector(compare:)];
    CGFloat y = -1;
    for (NSNumber *token in tokens) {
        TermiosBannerView *banner = banners[token];
        UIWindow *window = banner.window;
        if (window == nil)
            continue;
        if (y < 0)
            y = window.safeAreaInsets.top + BANNER_MARGIN;
        y += [banner layoutInWindow:window y:y] + BANNER_MARGIN;
        [window bringSubviewToFront:banner];
    }
}

double guest_banner_bottom(UIWindow *window, double top) {
    double bottom = top;
    for (TermiosBannerView *banner in banners.allValues) {
        if (banner.window == window)
            bottom = MAX(bottom, CGRectGetMaxY(banner.frame) + BANNER_MARGIN);
    }
    return bottom;
}

void guest_banners_to_front(void) {
    for (TermiosBannerView *banner in banners.allValues)
        [banner.superview bringSubviewToFront:banner];
}

long guest_banner_begin(NSString *text, void (^stop)(void)) {
    static long next;
    __block long token = 0;
    // A banner added after the wait gave up would have no token to end it.
    guest_on_main_or_never(5, ^{
        UIWindow *window = guest_presenter().view.window;
        if (window == nil)
            return;
        if (banners == nil)
            banners = [NSMutableDictionary dictionary];
        TermiosBannerView *banner = [[TermiosBannerView alloc] initWithCaption:@"Linux program" text:text stop:stop];
        token = ++next;
        banners[@(token)] = banner;
        [window addSubview:banner];
        layout_banners();
        UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, text);
    });
    return token;
}

void guest_banner_set_text(long token, NSString *text) {
    if (token == 0)
        return;
    NSString *copy = [text copy];
    dispatch_async(dispatch_get_main_queue(), ^{
        TermiosBannerView *banner = banners[@(token)];
        if (banner == nil)
            return;
        banner.label.text = copy;
        layout_banners();
    });
}

void guest_banner_end(long token) {
    if (token == 0)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        TermiosBannerView *banner = banners[@(token)];
        if (banner == nil)
            return;
        [banners removeObjectForKey:@(token)];
        banner.stop = nil;
        [banner removeFromSuperview];
        layout_banners();
    });
}

// --- termios toast ---

#define TOAST_USAGE "usage: %s [-s] [-b COLOR] [-c COLOR] [-g top|middle|bottom] [--] TEXT...\n"

enum toast_place { TOAST_TOP, TOAST_MIDDLE, TOAST_BOTTOM };

// Always opaque: a transparent box would show what lies under it as if it
// were part of the toast.
static UIColor *color_from_rgb(uint32_t rgb) {
    return [UIColor colorWithRed:((rgb >> 16) & 0xff) / 255.0 green:((rgb >> 8) & 0xff) / 255.0
            blue:(rgb & 0xff) / 255.0 alpha:1];
}

static uint32_t rgb_from_color(UIColor *color, UITraitCollection *traits) {
    CGFloat red = 0, green = 0, blue = 0, alpha = 0;
    [[color resolvedColorWithTraitCollection:traits] getRed:&red green:&green blue:&blue alpha:&alpha];
    uint32_t channels[3];
    CGFloat values[3] = {red, green, blue};
    for (int i = 0; i < 3; i++)
        channels[i] = (uint32_t) lround(MIN(MAX(values[i], 0), 1) * 255);
    return channels[0] << 16 | channels[1] << 8 | channels[2];
}

// Main thread: the newest toast replaces the one shown.
static TermiosBannerView *current_toast;

#define TOAST_CAPTION @"From a Linux program"

// The colours a program asked for (0xRRGGBB; has_* false for the default).
// Returns whether -c was set aside for too little contrast.
static bool show_toast(UIWindow *window, NSString *text, bool has_background, uint32_t background,
        bool has_foreground, uint32_t foreground, enum toast_place place, double seconds) {
    if (current_toast != nil)
        [current_toast removeFromSuperview];
    TermiosBannerView *toast = [[TermiosBannerView alloc] initWithCaption:TOAST_CAPTION text:text stop:nil];
    toast.userInteractionEnabled = NO;
    toast.clipsToBounds = YES;
    bool ignored = false;
    if (has_background || has_foreground) {
        uint32_t box = has_background ? background : rgb_from_color(toast.backgroundColor, window.traitCollection);
        if (has_background)
            toast.backgroundColor = color_from_rgb(box);
        toast.label.textColor = color_from_rgb(guest_toast_text_color(box, has_foreground, foreground, &ignored));
    }
    // The caption keeps the system's colours on a strip of its own, so no
    // choice of colours can hide where the text comes from.
    UIView *strip = [UIView new];
    strip.backgroundColor = UIColor.secondarySystemBackgroundColor;
    [toast insertSubview:strip atIndex:0];
    toast.caption.textColor = UIColor.secondaryLabelColor;
    CGFloat height = [toast layoutInWindow:window y:0];
    UIEdgeInsets safe = window.safeAreaInsets;
    // Never over a standing banner: the camera's or the microphone's must
    // stay in sight while it runs.
    CGFloat top = guest_banner_bottom(window, safe.top + BANNER_MARGIN);
    CGFloat y = place == TOAST_TOP ? top :
            place == TOAST_BOTTOM ? window.bounds.size.height - safe.bottom - BANNER_MARGIN - 48 - height :
            (window.bounds.size.height - height) / 2;
    [toast layoutInWindow:window y:MAX(y, top)];
    strip.frame = CGRectMake(0, 0, toast.bounds.size.width, CGRectGetMaxY(toast.caption.frame) + 1);
    toast.alpha = 0;
    [window addSubview:toast];
    guest_banners_to_front();
    current_toast = toast;
    [UIView animateWithDuration:TOAST_FADE_SECONDS animations:^{
        toast.alpha = 1;
    }];
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification,
            [NSString stringWithFormat:@"%@: %@", TOAST_CAPTION, text]);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [UIView animateWithDuration:TOAST_FADE_SECONDS animations:^{
            toast.alpha = 0;
        } completion:^(BOOL finished) {
            [toast removeFromSuperview];
            if (current_toast == toast)
                current_toast = nil;
        }];
    });
    return ignored;
}

int guest_toast_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, TOAST_USAGE
                "Shows TEXT for a moment in a banner inside Termios, marked as coming from a Linux\n"
                "program: %.1f s, or %.0f s with -s. Only while Termios is in front (else exit 3).\n"
                "  -b COLOR   background, -c COLOR text: #RRGGBB, #AARRGGBB or a name such as red,\n"
                "             always drawn opaque; any other value keeps the default, with a note,\n"
                "             and a text colour too close to the background gives way to black or white\n"
                "  -g WHERE   top, middle (the default) or bottom\n"
                "The text loses control characters and is cut to %d lines and %d characters.\n",
                name, TOAST_LONG_SECONDS, TOAST_SHORT_SECONDS, GUEST_TOAST_MAX_LINES, GUEST_TOAST_MAX_CHARS);
        return 0;
    }
    __block bool short_toast = false, bad_place = false;
    __block const char *background_text = NULL, *foreground_text = NULL;
    __block enum toast_place place = TOAST_MIDDLE;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "sb:c:g:", ^bool(char option, const char *value) {
        switch (option) {
            case 's': short_toast = true; return true;
            case 'b': background_text = value; return true;
            case 'c': foreground_text = value; return true;
            case 'g':
                if (strcmp(value, "top") == 0)
                    place = TOAST_TOP;
                else if (strcmp(value, "middle") == 0)
                    place = TOAST_MIDDLE;
                else if (strcmp(value, "bottom") == 0)
                    place = TOAST_BOTTOM;
                else
                    bad_place = true;
                return !bad_place;
        }
        return false;
    }, positional);
    if (count < 1) {
        guest_printf(stderr_fd, TOAST_USAGE, name);
        return GUEST_EXIT_USAGE;
    }
    NSMutableArray<NSString *> *words = [NSMutableArray array];
    for (int i = 0; i < count; i++)
        [words addObject:guest_string(positional[i])];
    NSString *text = guest_toast_text([words componentsJoinedByString:@" "]);
    if (text.length == 0) {
        guest_printf(stderr_fd, "%s: nothing to show\n", name);
        return GUEST_EXIT_USAGE;
    }
    bool has_background = false, has_foreground = false;
    uint32_t background = 0, foreground = 0;
    if (background_text != NULL) {
        if (guest_parse_color(background_text, &background))
            has_background = true;
        else
            guest_printf(stderr_fd, "%s: -b %s is not a colour; the default is used\n", name,
                    guest_clean_line(guest_string(background_text), 40).UTF8String);
    }
    if (foreground_text != NULL) {
        if (guest_parse_color(foreground_text, &foreground))
            has_foreground = true;
        else
            guest_printf(stderr_fd, "%s: -c %s is not a colour; the default is used\n", name,
                    guest_clean_line(guest_string(foreground_text), 40).UTF8String);
    }
    if (!guest_foreground(1)) {
        guest_printf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    // Never over a sheet, an alert or a prompt: a box there could hide
    // what the person is asked to confirm.
    if (guest_ui_busy() || guest_consent_showing()) {
        guest_printf(stderr_fd, "%s: another sheet or alert is showing\n", name);
        return GUEST_EXIT_BUSY;
    }
    __block bool shown = false, busy = false, ignored = false;
    double seconds = short_toast ? TOAST_SHORT_SECONDS : TOAST_LONG_SECONDS;
    // Shown late, after the command said it was not, the toast would
    // contradict its exit status.
    guest_on_main_or_never(5, ^{
        UIWindow *window = guest_presenter().view.window;
        if (window == nil)
            return;
        if (window.rootViewController.presentedViewController != nil || guest_consent_showing()) {
            busy = true;
            return;
        }
        ignored = show_toast(window, text, has_background, background & 0xffffff, has_foreground,
                foreground & 0xffffff, place, seconds);
        shown = true;
    });
    if (busy) {
        guest_printf(stderr_fd, "%s: another sheet or alert is showing\n", name);
        return GUEST_EXIT_BUSY;
    }
    if (ignored)
        guest_printf(stderr_fd, "%s: -c %s is too close to the background; black or white text is used\n", name,
                guest_clean_line(guest_string(foreground_text), 40).UTF8String);
    if (!shown) {
        guest_printf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    return 0;
}

#endif
