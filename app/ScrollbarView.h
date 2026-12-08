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

@end

NS_ASSUME_NONNULL_END
