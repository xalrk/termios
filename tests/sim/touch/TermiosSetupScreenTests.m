// The first-launch setup screen in the simulator: it comes up on a new Linux
// system, refuses root as the user name, and both Set Up (with a test user)
// and Skip lead to a terminal session. The setup state is given as pending
// for each launch through the argument domain. The class name sorts after
// TerminalTouchTests, so the sessions these launches leave behind come after
// the touch checks, which expect a freshly installed app.

#import <XCTest/XCTest.h>

@interface TermiosSetupScreenTests : XCTestCase
@property (nonatomic) XCUIApplication *app;
@end

@implementation TermiosSetupScreenTests

- (void)setUp {
    self.continueAfterFailure = NO;
    NSString *bundle = NSProcessInfo.processInfo.environment[@"TOUCH_BUNDLE_ID"] ?: @"io.github.xalrk.termios";
    self.app = [[XCUIApplication alloc] initWithBundleIdentifier:bundle];
    self.app.launchArguments = @[@"-Linux Setup State", @"{default = {state = pending;};}"];
}

- (void)tearDown {
    [self.app terminate];
}

- (XCUIElement *)waitFor:(NSString *)identifier seconds:(double)seconds {
    XCUIElement *element = [self.app descendantsMatchingType:XCUIElementTypeAny][identifier];
    XCTAssertTrue([element waitForExistenceWithTimeout:seconds], @"%@ did not appear", identifier);
    return element;
}

- (void)type:(NSString *)text into:(XCUIElement *)field {
    [field tap];
    [field typeText:text];
}

- (void)assertSessionStarted {
    XCUIElement *setup = [self.app descendantsMatchingType:XCUIElementTypeAny][@"setup.setup"];
    NSPredicate *gone = [NSPredicate predicateWithFormat:@"exists == NO"];
    XCTWaiterResult result = [XCTWaiter waitForExpectations:@[[[XCTNSPredicateExpectation alloc]
            initWithPredicate:gone object:setup]] timeout:15];
    XCTAssertEqual(result, XCTWaiterResultCompleted, @"the setup screen stayed");
    sleep(5);
    XCTAssertEqual(self.app.state, XCUIApplicationStateRunningForeground, @"the app stopped after the setup screen");
}

- (void)test1SetUpWithTestUser {
    [self.app launch];
    XCUIElement *user = [self waitFor:@"setup.user" seconds:60];
    XCTAssertEqualObjects(user.value, @"mobile");
    XCTAssertTrue([self waitFor:@"setup.skip" seconds:1].exists);
    XCTAssertTrue([self waitFor:@"setup.profile.agent-cli" seconds:1].exists);
    XCTAssertTrue([self waitFor:@"setup.profile.python" seconds:1].exists);
    XCTAssertTrue([self waitFor:@"setup.profile.node" seconds:1].exists);

    // root is refused.
    [user tap];
    [user pressForDuration:1.2];
    XCUIElement *selectAll = self.app.menuItems[@"Select All"];
    if ([selectAll waitForExistenceWithTimeout:3])
        [selectAll tap];
    [user typeText:XCUIKeyboardKeyDelete];
    [user typeText:@"root"];
    [self type:@"pw-for-tests" into:[self waitFor:@"setup.password" seconds:1]];
    [self type:@"pw-for-tests" into:[self waitFor:@"setup.confirm" seconds:1]];
    [[self waitFor:@"setup.setup" seconds:1] tap];
    XCUIElement *problem = [self waitFor:@"setup.problem" seconds:5];
    XCTAssertTrue([problem.label containsString:@"root"], @"no message for root: %@", problem.label);

    // A test user.
    [user tap];
    for (int i = 0; i < 4; i++)
        [user typeText:XCUIKeyboardKeyDelete];
    [user typeText:@"tester"];
    [self type:@"pw-for-tests" into:[self waitFor:@"setup.password" seconds:1]];
    [self type:@"pw-for-tests" into:[self waitFor:@"setup.confirm" seconds:1]];
    [[self waitFor:@"setup.setup" seconds:1] tap];
    [self assertSessionStarted];
    XCUIScreenshot *shot = XCUIScreen.mainScreen.screenshot;
    XCTAttachment *attachment = [XCTAttachment attachmentWithScreenshot:shot];
    attachment.name = @"after-set-up";
    attachment.lifetime = XCTAttachmentLifetimeKeepAlways;
    [self addAttachment:attachment];
}

- (void)test2Skip {
    [self.app launch];
    [[self waitFor:@"setup.skip" seconds:60] tap];
    [self assertSessionStarted];
}

@end
