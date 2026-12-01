#import "ListViewController.h"
#import "DetailViewController.h"
#import "Marker.h"

static NSString *const kCell = @"cell";

@implementation ListViewController {
    UITableView *_table;
    NSArray *_names;
    NSInteger _rows;
}

- (void)loadView {
    _table = [[UITableView alloc] initWithFrame:[[UIScreen mainScreen] bounds] style:UITableViewStyleInsetGrouped];
    [_table registerClass:[UITableViewCell class] forCellReuseIdentifier:kCell];
    [_table setDataSource:self];
    [_table setDelegate:self];
    [self setView:_table];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self setTitle:@"Lists"];
    _names = @[ @"Apples", @"Pears", @"Plums", @"Cherries" ];
    _rows = [[NSUserDefaults standardUserDefaults] integerForKey:@"rows"];
    if (_rows < 3)
        _rows = 3;
    UIBarButtonItem *add = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd
                                                                         target:self
                                                                         action:@selector(addRow)];
    [[self navigationItem] setRightBarButtonItem:add];
    marker_add("rows=%ld", (long)_rows);
}

- (void)addRow {
    _rows += 1;
    [[NSUserDefaults standardUserDefaults] setInteger:_rows forKey:@"rows"];
    [_table reloadData];
}

- (void)openRow:(NSInteger)row animated:(BOOL)animated {
    DetailViewController *detail = [[DetailViewController alloc] initWithRow:row];
    [[self navigationController] pushViewController:detail animated:animated];
}

// UITableViewDataSource and UITableViewDelegate methods. The protocols are not
// declared in the mini-SDK; UIKit looks the methods up by selector.
- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return _rows;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:kCell forIndexPath:indexPath];
    NSInteger row = [indexPath row];
    NSString *name = _names[(NSUInteger)row % [_names count]];
    [[cell textLabel] setText:[NSString stringWithFormat:@"Item %ld: %@", (long)row + 1, name]];
    [cell setAccessoryType:UITableViewCellAccessoryDisclosureIndicator];
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    [self openRow:[indexPath row] animated:YES];
}

@end
