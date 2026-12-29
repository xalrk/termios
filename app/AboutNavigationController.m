//
//  AboutNavigationController.m
//  iSH
//
//  Created by Theodore Dubois on 10/6/19.
//

#import "AboutNavigationController.h"
#import "UserPreferences.h"
#import "NSObject+SaneKVO.h"

@interface AboutNavigationController ()

@end

@implementation AboutNavigationController

- (void)viewDidLoad {
    [super viewDidLoad];
    if (@available(iOS 13, *)) {
        self.overrideUserInterfaceStyle = UserPreferences.shared.userInterfaceStyle;
        self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    }
    // Settings take the accent as their tint (the ink when it is monochrome).
    self.view.tintColor = UserPreferences.shared.tintColor;
    [UserPreferences.shared observe:@[@"colorScheme", @"theme", @"accent"] options:NSKeyValueObservingOptionInitial
                              owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (@available(iOS 13, *)) {
                self.overrideUserInterfaceStyle = UserPreferences.shared.userInterfaceStyle;
                self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
            }
            self.view.tintColor = UserPreferences.shared.tintColor;
        });
    }];
}

@end
