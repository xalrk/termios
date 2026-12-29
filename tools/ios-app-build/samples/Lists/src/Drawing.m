#import "Drawing.h"

UIImage *DrawBadge(NSInteger index, CGFloat size) {
    CGFloat shade = (CGFloat)(index % 5) / 5.0;
    UIColor *disc = [UIColor colorWithRed:0.2 + 0.6 * shade green:0.45 blue:0.9 - 0.6 * shade alpha:1.0];
    UIColor *inner = [UIColor whiteColor];
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(size, size)];
    return [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
        (void)context;
        [disc setFill];
        [[UIBezierPath bezierPathWithOvalInRect:CGRectMake(0, 0, size, size)] fill];
        [inner setFill];
        CGFloat edge = size * 0.4;
        CGRect square = CGRectMake((size - edge) / 2, (size - edge) / 2, edge, edge);
        [[UIBezierPath bezierPathWithRoundedRect:square cornerRadius:edge * 0.2] fill];
    }];
}
