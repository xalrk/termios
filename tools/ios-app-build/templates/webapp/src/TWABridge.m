#import "TWABridge.h"
#include <stdio.h>
#include <stdlib.h>

@implementation TWABridge

+ (NSString *)pageScript {
    return @"window.Termios = Object.freeze({"
           @"  haptic: (style) => window.webkit.messageHandlers.termios.postMessage({type: 'haptic', style: String(style || 'light')}),"
           @"  share: (item) => window.webkit.messageHandlers.termios.postMessage({type: 'share', text: String((item && item.text) || ''), url: String((item && item.url) || '')})"
           @"});";
}

- (void)writeTestLine:(NSString *)line {
    const char *home = getenv("HOME");
    if (!home)
        return;
    char path[1024];
    snprintf(path, sizeof path, "%s/Documents/launch.txt", home);
    FILE *file = fopen(path, "a");
    if (!file)
        return;
    fprintf(file, "%s\n", [line UTF8String]);
    fclose(file);
}

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    id body = [message body];
    if ([[message name] isEqualToString:@"test"]) {
        if (self.testMode && [body isKindOfClass:[NSString class]])
            [self writeTestLine:body];
        return;
    }
    if (![body isKindOfClass:[NSDictionary class]])
        return;
    NSString *type = body[@"type"];
    if ([type isEqualToString:@"haptic"]) {
        NSString *style = body[@"style"];
        UIImpactFeedbackStyle level = UIImpactFeedbackStyleLight;
        if ([style isEqualToString:@"medium"])
            level = UIImpactFeedbackStyleMedium;
        else if ([style isEqualToString:@"heavy"])
            level = UIImpactFeedbackStyleHeavy;
        [[[UIImpactFeedbackGenerator alloc] initWithStyle:level] impactOccurred];
        if (self.testMode)
            [self writeTestLine:[NSString stringWithFormat:@"bridge=haptic %@", style]];
    } else if ([type isEqualToString:@"share"]) {
        NSMutableArray *items = [NSMutableArray array];
        NSString *text = body[@"text"];
        NSString *link = body[@"url"];
        if ([text length])
            [items addObject:text];
        if ([link length] && [NSURL URLWithString:link])
            [items addObject:[NSURL URLWithString:link]];
        UIViewController *presenter = self.presenter;
        if (![items count] || !presenter)
            return;
        UIActivityViewController *sheet = [[UIActivityViewController alloc] initWithActivityItems:items
                                                                            applicationActivities:nil];
        UIPopoverPresentationController *popover = [sheet popoverPresentationController];
        if (popover) {
            CGRect bounds = [[presenter view] bounds];
            [popover setSourceView:[presenter view]];
            [popover setSourceRect:CGRectMake(bounds.size.width / 2, bounds.size.height / 2, 1, 1)];
        }
        [presenter presentViewController:sheet animated:YES completion:nil];
    }
}

@end
