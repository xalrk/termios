#import "GameView.h"

@implementation GameView {
    CADisplayLink *_link;
    CFTimeInterval _last;
    CGPoint _ball;
    CGPoint _velocity;
    CGFloat _paddle;
    BOOL _dragging;
    BOOL _paused;
    NSInteger _frames;
    NSInteger _bounces;
    UILabel *_score;
}

- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        [self setBackgroundColor:[UIColor systemBackgroundColor]];
        _ball = CGPointMake(frame.size.width / 2, frame.size.height / 3);
        _velocity = CGPointMake(220, 300);
        _paddle = frame.size.width / 2;
        _score = [[UILabel alloc] initWithFrame:CGRectMake(0, 60, frame.size.width, 40)];
        [_score setTextAlignment:NSTextAlignmentCenter];
        [_score setFont:[UIFont boldSystemFontOfSize:28]];
        [self addSubview:_score];
        [self addGestureRecognizer:[[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(drag:)]];
        [self addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tap:)]];
    }
    return self;
}

- (void)start {
    _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(step:)];
    [_link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    _last = CACurrentMediaTime();
}

- (void)drag:(UIPanGestureRecognizer *)gesture {
    _dragging = [gesture state] != UIGestureRecognizerStateEnded;
    _paddle = [gesture locationInView:self].x;
}

- (void)tap:(UITapGestureRecognizer *)gesture {
    _paused = !_paused;
}

- (void)step:(CADisplayLink *)link {
    CFTimeInterval now = [link timestamp];
    CGFloat dt = (CGFloat)(now - _last);
    _last = now;
    if (dt > 0.05)
        dt = 0.05;
    _frames += 1;
    if (_paused)
        return;
    CGSize size = [self bounds].size;
    CGFloat paddleY = size.height - 120;
    if (!_dragging)
        _paddle += (_ball.x - _paddle) * 0.12;  // the computer plays until touched
    _ball.x += _velocity.x * dt;
    _ball.y += _velocity.y * dt;
    if (_ball.x < 12 || _ball.x > size.width - 12)
        _velocity.x = -_velocity.x;
    if (_ball.y < 100)
        _velocity.y = (CGFloat)__builtin_fabs(_velocity.y);
    if (_ball.y > paddleY - 12 && _ball.y < paddleY && __builtin_fabs(_ball.x - _paddle) < 60 && _velocity.y > 0) {
        _velocity.y = -_velocity.y;
        _bounces += 1;
    }
    if (_ball.y > size.height) {
        _ball = CGPointMake(size.width / 2, size.height / 3);
        _bounces = 0;
    }
    [_score setText:[NSString stringWithFormat:@"%ld", (long)_bounces]];
    [self setNeedsDisplay];
}

- (void)drawRect:(CGRect)rect {
    CGSize size = [self bounds].size;
    [[UIColor systemBlueColor] setFill];
    [[UIBezierPath bezierPathWithOvalInRect:CGRectMake(_ball.x - 12, _ball.y - 12, 24, 24)] fill];
    [[UIColor labelColor] setFill];
    [[UIBezierPath bezierPathWithRoundedRect:CGRectMake(_paddle - 60, size.height - 120, 120, 14) cornerRadius:7] fill];
    UIBezierPath *frame = [UIBezierPath bezierPathWithRect:CGRectMake(6, 96, size.width - 12, size.height - 102)];
    [frame setLineWidth:2];
    [[UIColor secondaryLabelColor] setStroke];
    [frame stroke];
}

@end
