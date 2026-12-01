#import "AppDelegate.h"
#include <string.h>

static NSInteger parse_number(const char *text) {
    NSInteger value = 0;
    for (; *text >= '0' && *text <= '9'; text++)
        value = value * 10 + (*text - '0');
    return value;
}

int main(int argc, char *argv[]) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "-open-row") == 0)
            gOpenRow = parse_number(argv[i + 1]);
        else if (strcmp(argv[i], "-tap") == 0)
            gAutoTaps = parse_number(argv[i + 1]);
    }
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
