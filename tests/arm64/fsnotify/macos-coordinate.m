// A coordinated in-place write, as the Files app and document-based editors
// make them: presenters of the folder are told, although the folder's entry
// list does not change.
#import <Foundation/Foundation.h>

int coordinated_append(const char *path, const char *text) {
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:@(path)];
        NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
        __block BOOL ok = NO;
        NSError *error = nil;
        [coordinator coordinateWritingItemAtURL:url options:0 error:&error byAccessor:^(NSURL *target) {
            NSFileHandle *handle = [NSFileHandle fileHandleForWritingToURL:target error:nil];
            [handle seekToEndOfFile];
            [handle writeData:[@(text) dataUsingEncoding:NSUTF8StringEncoding]];
            [handle closeFile];
            ok = YES;
        }];
        return ok ? 0 : -1;
    }
}
