//
//  main.m
//  iSH
//
//  Created by Theodore Dubois on 10/17/17.
//

#import <UIKit/UIKit.h>
#include <sys/resource.h>
#include <sys/syslimits.h>
#import "AppDelegate.h"
#import "ExceptionExfiltrator.h"

// Every guest file, pipe and socket, every fsnotify watch and the files of
// native programs share the app's descriptor table. Its soft limit starts
// low (256 on Darwin), so raise it once to OPEN_MAX (10240), the most the
// kernel accepts for a process, or to the hard limit when that is lower. No
// code in the app uses select(), so descriptors past FD_SETSIZE are safe.
static void raise_open_file_limit(void) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
        return;
    rlim_t want = OPEN_MAX;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < want)
        want = limit.rlim_max;
    if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < want) {
        limit.rlim_cur = want;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
}

int main(int argc, char * argv[]) {
    raise_open_file_limit();
    NSSetUncaughtExceptionHandler(iSHExceptionHandler);
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
