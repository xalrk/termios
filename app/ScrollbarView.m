//
//  ScrollbarView.m
//  iSH
//
//  Created by Theodore Dubois on 9/2/19.
//

#import "ScrollbarView.h"

@class ScrollbarViewDelegate;

@interface ScrollbarView ()

@property CGPoint contentViewOrigin;
@property ScrollbarViewDelegate *outerDelegate;
@property (nonatomic, readwrite) BOOL adjustingLayout;
@property (nonatomic, readonly) CGRect contentViewFrame;

@end

@interface ScrollbarViewDelegate : NSObject <UIScrollViewDelegate>
@property (weak) id<UIScrollViewDelegate> innerDelegate;
@end
@implementation ScrollbarViewDelegate

- (void)scrollViewDidScroll:(ScrollbarView *)scrollView {
    CGRect frame = scrollView.contentView.frame;
    frame.origin = scrollView.contentViewFrame.origin;
    scrollView.contentView.frame = frame;
    [self.innerDelegate scrollViewDidScroll:scrollView];
}

- (id)forwardingTargetForSelector:(SEL)aSelector {
    if ([self.innerDelegate respondsToSelector:aSelector])
        return self.innerDelegate;
    return [super forwardingTargetForSelector:aSelector];
}

@end

@implementation ScrollbarView

- (instancetype)initWithFrame:(CGRect)frame {
    if (self = [super initWithFrame:frame]) {
        _contentMaximumTop = INFINITY;
        self.outerDelegate = [ScrollbarViewDelegate new];
        super.delegate = self.outerDelegate;
    }
    return self;
}

- (void)setContentView:(UIView *)contentView {
    _contentView = contentView;
    self.contentViewOrigin = contentView.frame.origin;
}

// A larger view (the keyboard hiding) makes UIKit pull the offset back
// within the old content height before the terminal has refitted; the
// terminal keeps its own position then and reports the new one itself.
- (void)setFrame:(CGRect)frame {
    BOOL adjusting = self.adjustingLayout;
    self.adjustingLayout = YES;
    [super setFrame:frame];
    self.adjustingLayout = adjusting;
}

- (void)setContentSize:(CGSize)contentSize {
    BOOL adjusting = self.adjustingLayout;
    self.adjustingLayout = YES;
    [super setContentSize:contentSize];
    self.adjustingLayout = adjusting;
}

- (void)setContentExtension:(CGFloat)extension {
    _contentExtension = extension;
    _contentMaximumTop = INFINITY;
    self.clipsToBounds = extension == 0;
    [self setNeedsLayout];
}

- (void)setContentMaximumTop:(CGFloat)top {
    _contentMaximumTop = top;
    [self setNeedsLayout];
}

- (CGRect)contentViewFrame {
    CGSize size = self.bounds.size;
    CGFloat top = self.contentOffset.y;
    if (self.contentExtension > 0) {
        size.height += self.contentExtension;
        top = MIN(top, self.contentMaximumTop);
    }
    return (CGRect) {
        .origin = CGPointMake(self.contentOffset.x + self.contentViewOrigin.x, top + self.contentViewOrigin.y),
        .size = size,
    };
}

- (void)layoutSubviews {
    BOOL adjusting = self.adjustingLayout;
    self.adjustingLayout = YES;
    [super layoutSubviews];
    self.adjustingLayout = adjusting;
    // The terminal renders its own scrollback. Keep its web view at the
    // visible viewport size, including while the keyboard resizes this view.
    // The new size is set at once, outside the keyboard's animation: a web
    // view whose frame is animated shows its old page stretched and then
    // redraws, which flashes. This view clips, so the terminal's last rows
    // come into view as the keyboard moves away, and go under it as it rises.
    CGRect frame = self.contentViewFrame;
    if (self.contentView == nil || CGRectEqualToRect(self.contentView.frame, frame))
        return;
    [UIView performWithoutAnimation:^{
        self.contentView.frame = frame;
    }];
}

- (id<UIScrollViewDelegate>)delegate {
    return self.outerDelegate.innerDelegate;
}

- (void)setDelegate:(id<UIScrollViewDelegate>)delegate {
    self.outerDelegate.innerDelegate = delegate;
}

@end
