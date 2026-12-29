//
//  TerminalCompose.m
//

#import "TerminalCompose.h"

static NSString *const kComposeSendsEnterKey = @"Compose Sends Enter";
static const NSUInteger kHistoryLimit = 30;
static const NSUInteger kHistoryEntryLimit = 16 * 1024;

@interface TerminalComposeView ()
@property UITextView *textView;
@property UIButton *historyButton;
@property UIButton *enterButton;
@property UIButton *sendButton;
@end

@implementation TerminalComposeView

- (instancetype)initWithFrame:(CGRect)frame {
    if (self = [super initWithFrame:frame]) {
        self.backgroundColor = UIColor.secondarySystemBackgroundColor;

        UITextView *textView = self.textView = [UITextView new];
        textView.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
        textView.adjustsFontForContentSizeCategory = YES;
        textView.backgroundColor = UIColor.systemBackgroundColor;
        textView.layer.cornerRadius = 8;
        textView.textContainerInset = UIEdgeInsetsMake(8, 4, 8, 4);
        textView.accessibilityLabel = @"Compose";
        // Normal text editing, unlike the terminal: autocorrect and prediction
        // follow the user's keyboard settings. Not so what would change a
        // command: curly quotes, long dashes, and capitals.
        textView.autocorrectionType = UITextAutocorrectionTypeDefault;
        textView.autocapitalizationType = UITextAutocapitalizationTypeNone;
        textView.smartQuotesType = UITextSmartQuotesTypeNo;
        textView.smartDashesType = UITextSmartDashesTypeNo;

        UIButton *close = [self buttonWithSymbol:@"xmark" label:@"Close Compose" action:@selector(close:)];
        self.historyButton = [self buttonWithSymbol:@"clock.arrow.circlepath" label:@"Recent Prompts" action:nil];
        self.historyButton.showsMenuAsPrimaryAction = YES;
        self.enterButton = [self buttonWithSymbol:@"return" label:@"Press Enter After Sending" action:@selector(toggleEnter:)];
        self.sendButton = [self buttonWithSymbol:@"arrow.up.circle.fill" label:@"Send" action:@selector(send:)];
        [self updateEnterButton];
        [self updateHistoryMenu];

        UIView *spacer = [UIView new];
        [spacer setContentHuggingPriority:UILayoutPriorityDefaultLow - 1 forAxis:UILayoutConstraintAxisHorizontal];
        UIStackView *tools = [[UIStackView alloc] initWithArrangedSubviews:@[close, self.historyButton, self.enterButton, spacer, self.sendButton]];
        tools.axis = UILayoutConstraintAxisHorizontal;
        tools.spacing = 12;
        tools.alignment = UIStackViewAlignmentCenter;

        UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[tools, textView]];
        stack.axis = UILayoutConstraintAxisVertical;
        stack.spacing = 6;
        stack.translatesAutoresizingMaskIntoConstraints = NO;
        [self addSubview:stack];
        UILayoutGuide *margins = self.layoutMarginsGuide;
        self.layoutMargins = UIEdgeInsetsMake(6, 8, 6, 8);
        [NSLayoutConstraint activateConstraints:@[
            [stack.leadingAnchor constraintEqualToAnchor:margins.leadingAnchor],
            [stack.trailingAnchor constraintEqualToAnchor:margins.trailingAnchor],
            [stack.topAnchor constraintEqualToAnchor:margins.topAnchor],
            [stack.bottomAnchor constraintEqualToAnchor:margins.bottomAnchor],
            [tools.heightAnchor constraintEqualToConstant:30],
            [textView.heightAnchor constraintGreaterThanOrEqualToConstant:72],
            [textView.heightAnchor constraintLessThanOrEqualToConstant:180],
        ]];
    }
    return self;
}

- (UIButton *)buttonWithSymbol:(NSString *)symbol label:(NSString *)label action:(nullable SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setImage:[UIImage systemImageNamed:symbol] forState:UIControlStateNormal];
    button.accessibilityLabel = label;
    if (action != NULL)
        [button addTarget:self action:action forControlEvents:UIControlEventPrimaryActionTriggered];
    [button.widthAnchor constraintGreaterThanOrEqualToConstant:30].active = YES;
    return button;
}

- (void)beginEditing {
    [self updateHistoryMenu];
    [self.textView becomeFirstResponder];
}

#pragma mark Actions

- (BOOL)sendsEnter {
    id value = [NSUserDefaults.standardUserDefaults objectForKey:kComposeSendsEnterKey];
    return value == nil ? YES : [value boolValue];
}

- (void)updateEnterButton {
    BOOL enter = self.sendsEnter;
    self.enterButton.selected = enter;
    self.enterButton.alpha = enter ? 1 : 0.4;
    self.enterButton.accessibilityValue = enter ? @"On" : @"Off";
}

- (void)toggleEnter:(id)sender {
    [NSUserDefaults.standardUserDefaults setBool:!self.sendsEnter forKey:kComposeSendsEnterKey];
    [self updateEnterButton];
}

- (void)send:(id)sender {
    NSString *text = self.textView.text;
    if (text.length == 0)
        return;
    [TerminalComposeView rememberText:text];
    self.textView.text = @"";
    [self updateHistoryMenu];
    [self.delegate compose:self sendText:text pressEnter:self.sendsEnter];
}

- (void)close:(id)sender {
    [self.delegate composeShouldClose:self];
}

- (void)updateHistoryMenu {
    NSArray<NSString *> *history = TerminalComposeView.history;
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray new];
    __weak TerminalComposeView *weakSelf = self;
    for (NSString *entry in history) {
        NSString *title = [[entry stringByReplacingOccurrencesOfString:@"\n" withString:@" "]
                           stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (title.length > 50)
            title = [[title substringToIndex:[title rangeOfComposedCharacterSequenceAtIndex:49].location] stringByAppendingString:@"…"];
        [items addObject:[UIAction actionWithTitle:title image:nil identifier:nil handler:^(UIAction *action) {
            weakSelf.textView.text = entry;
            [weakSelf.textView becomeFirstResponder];
        }]];
    }
    if (items.count > 0) {
        UIAction *clear = [UIAction actionWithTitle:@"Clear Recent Prompts" image:[UIImage systemImageNamed:@"trash"]
                                         identifier:nil handler:^(UIAction *action) {
            [TerminalComposeView writeHistory:@[]];
            [weakSelf updateHistoryMenu];
        }];
        clear.attributes = UIMenuElementAttributesDestructive;
        [items addObject:[UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline children:@[clear]]];
    }
    self.historyButton.enabled = items.count > 0;
    self.historyButton.menu = [UIMenu menuWithTitle:@"Recent" children:items];
}

#pragma mark Hardware keyboard

- (NSArray<UIKeyCommand *> *)keyCommands {
    UIKeyCommand *send = [UIKeyCommand commandWithTitle:@"Send" image:nil action:@selector(send:)
                                                  input:@"\r" modifierFlags:UIKeyModifierCommand propertyList:nil];
    UIKeyCommand *close = [UIKeyCommand commandWithTitle:@"Close Compose" image:nil action:@selector(close:)
                                                   input:UIKeyInputEscape modifierFlags:0 propertyList:nil];
    if (@available(iOS 15, *)) {
        send.wantsPriorityOverSystemBehavior = YES;
        close.wantsPriorityOverSystemBehavior = YES;
    }
    return @[send, close];
}

#pragma mark History

+ (NSURL *)historyURL {
    NSURL *support = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory
                                                          inDomain:NSUserDomainMask
                                                 appropriateForURL:nil
                                                            create:YES
                                                             error:nil];
    return [support URLByAppendingPathComponent:@"compose-history.plist"];
}

+ (NSArray<NSString *> *)history {
    NSArray *stored = [NSArray arrayWithContentsOfURL:self.historyURL];
    NSMutableArray<NSString *> *history = [NSMutableArray new];
    for (id entry in stored) {
        if ([entry isKindOfClass:NSString.class] && [entry length] > 0)
            [history addObject:entry];
    }
    return history;
}

+ (void)rememberText:(NSString *)text {
    if (text.length == 0 || text.length > kHistoryEntryLimit)
        return;
    NSMutableArray<NSString *> *history = [self.history mutableCopy];
    [history removeObject:text];
    [history insertObject:text atIndex:0];
    while (history.count > kHistoryLimit)
        [history removeLastObject];
    [self writeHistory:history];
}

// Prompts can hold private text: kept out of backups and readable only while
// the phone is unlocked.
+ (void)writeHistory:(NSArray<NSString *> *)history {
    NSURL *url = self.historyURL;
    if (url == nil)
        return;
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:history format:NSPropertyListBinaryFormat_v1_0
                                                             options:0 error:nil];
    [data writeToURL:url options:NSDataWritingAtomic | NSDataWritingFileProtectionComplete error:nil];
    [url setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
}

@end
