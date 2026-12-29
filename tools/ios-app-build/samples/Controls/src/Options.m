#import "Options.h"

static NSString *argumentAfter(NSString *flag) {
    NSArray *arguments = [[NSProcessInfo processInfo] arguments];
    for (NSUInteger i = 0; i + 1 < [arguments count]; i++) {
        if ([arguments[i] isEqualToString:flag])
            return arguments[i + 1];
    }
    return nil;
}

@implementation Options

+ (NSInteger)tab {
    return [argumentAfter(@"-tab") integerValue];
}

+ (BOOL)showAlert {
    return [[[NSProcessInfo processInfo] arguments] containsObject:@"-alert"];
}

+ (NSURL *)feedURL {
    NSString *text = argumentAfter(@"-feed-url");
    return [NSURL URLWithString:text ? text : @"http://127.0.0.1:8765/feed.json"];
}

@end
