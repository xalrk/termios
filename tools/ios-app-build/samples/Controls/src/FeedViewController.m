// Loads a JSON feed with NSURLSession, shows it in a collection view and
// keeps the last response in Documents/feed.json for offline launches.
#import "FeedViewController.h"
#import "Marker.h"
#import "Options.h"

@interface FeedCell : UICollectionViewCell
@property (nonatomic, strong) UILabel *label;
@end

@implementation FeedCell

- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        [[self contentView] setBackgroundColor:[UIColor secondarySystemBackgroundColor]];
        [[[self contentView] layer] setCornerRadius:10];
        _label = [[UILabel alloc] initWithFrame:CGRectMake(12, 0, frame.size.width - 24, frame.size.height)];
        [_label setNumberOfLines:2];
        [_label setFont:[UIFont preferredFontForTextStyle:UIFontTextStyleBody]];
        [[self contentView] addSubview:_label];
    }
    return self;
}

@end

@implementation FeedViewController {
    UICollectionView *_collection;
    NSArray *_items;
}

- (NSURL *)cacheURL {
    NSURL *documents = [[[NSFileManager defaultManager] URLsForDirectory:NSDocumentDirectory
                                                               inDomains:NSUserDomainMask] firstObject];
    return [documents URLByAppendingPathComponent:@"feed.json"];
}

- (void)loadView {
    CGRect bounds = [[UIScreen mainScreen] bounds];
    UICollectionViewFlowLayout *layout = [[UICollectionViewFlowLayout alloc] init];
    [layout setItemSize:CGSizeMake(bounds.size.width - 32, 64)];
    [layout setMinimumLineSpacing:10];
    [layout setSectionInset:UIEdgeInsetsMake(16, 16, 16, 16)];
    _collection = [[UICollectionView alloc] initWithFrame:bounds collectionViewLayout:layout];
    [_collection setBackgroundColor:[UIColor systemBackgroundColor]];
    [_collection registerClass:[FeedCell class] forCellWithReuseIdentifier:@"cell"];
    [_collection setDataSource:self];
    [self setView:_collection];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self setTitle:@"Feed"];
    _items = @[];
    __weak FeedViewController *weakSelf = self;
    NSURLSessionDataTask *task = [[NSURLSession sharedSession]
          dataTaskWithURL:[Options feedURL]
        completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf receivedData:data error:error];
            });
        }];
    [task resume];
}

- (NSArray *)itemsFromData:(NSData *)data {
    if (!data)
        return nil;
    id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![json isKindOfClass:[NSDictionary class]])
        return nil;
    id items = json[@"items"];
    return [items isKindOfClass:[NSArray class]] ? items : nil;
}

- (void)receivedData:(NSData *)data error:(NSError *)error {
    NSArray *items = [self itemsFromData:data];
    if (items) {
        BOOL saved = [data writeToURL:[self cacheURL] atomically:YES];
        marker_add("feed=network items=%lu saved=%d", (unsigned long)[items count], saved ? 1 : 0);
    } else {
        items = [self itemsFromData:[NSData dataWithContentsOfURL:[self cacheURL]]];
        if (items)
            marker_add("feed=cache items=%lu", (unsigned long)[items count]);
        else
            marker_add("feed=none error=%s", error ? [[error localizedDescription] UTF8String] : "bad data");
    }
    _items = items ? items : @[];
    [_collection reloadData];
}

- (NSInteger)collectionView:(UICollectionView *)collectionView numberOfItemsInSection:(NSInteger)section {
    return (NSInteger)[_items count];
}

- (UICollectionViewCell *)collectionView:(UICollectionView *)collectionView cellForItemAtIndexPath:(NSIndexPath *)indexPath {
    FeedCell *cell = (FeedCell *)[collectionView dequeueReusableCellWithReuseIdentifier:@"cell" forIndexPath:indexPath];
    NSDictionary *item = _items[(NSUInteger)[indexPath item]];
    [[cell label] setText:[NSString stringWithFormat:@"%@\n%@", item[@"title"], item[@"detail"]]];
    return cell;
}

@end
