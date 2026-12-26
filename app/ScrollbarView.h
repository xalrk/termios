//
//  ScrollbarView.h
//  iSH
//
//  Created by Theodore Dubois on 9/2/19.
//

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

@interface ScrollbarView : UIScrollView

@property (nonatomic, nullable) UIView *contentView;
// YES while UIKit moves the offset itself because the view's size or the
// content height changed (a keyboard showing or hiding), not the user.
@property (nonatomic, readonly) BOOL adjustingLayout;
// Makes the content view this much taller than this view, which then no
// longer clips it, while this view and its scrolling stay as they are. The
// taller page has fewer rows to scroll, so it stops at contentMaximumTop
// (none until set) while the offset is still beyond that.
@property (nonatomic) CGFloat contentExtension;
@property (nonatomic) CGFloat contentMaximumTop;

@end

NS_ASSUME_NONNULL_END
