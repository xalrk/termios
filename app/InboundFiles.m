// Files that come into the guest from iOS (see InboundFiles.h).

#import "InboundFiles.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#import "UserPreferences.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"

#define INBOUND_CHUNK 65536
#define INBOUND_NAME_ATTEMPTS 1000
#define INBOUND_MAX_DEPTH 64
#define INBOUND_NAME_BYTES 200
#define INBOUND_PASSWD_LIMIT ((size_t) 1 << 20)
#define INBOUND_NOTICE_SECONDS 6

// --- Copying into the guest ---

static NSString *guest_errno_text(NSString *path, int err) {
    return [NSString stringWithFormat:@"%@: %s", path, strerror(-err)];
}

static NSString *join_guest_path(NSString *dir, NSString *name) {
    return [dir isEqualToString:@"/"] ? [@"/" stringByAppendingString:name] :
            [NSString stringWithFormat:@"%@/%@", dir, name];
}

// A name that is valid as one guest path component.
static NSString *usable_name(NSString *name) {
    name = [name stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    if (name.length == 0 || [name isEqualToString:@"."] || [name isEqualToString:@".."])
        return @"file";
    if ([name lengthOfBytesUsingEncoding:NSUTF8StringEncoding] <= INBOUND_NAME_BYTES)
        return name;
    NSString *extension = name.pathExtension;
    NSString *base = name.stringByDeletingPathExtension;
    while (base.length > 1 && [base lengthOfBytesUsingEncoding:NSUTF8StringEncoding] + extension.length + 1 > INBOUND_NAME_BYTES)
        base = [base substringToIndex:[base rangeOfComposedCharacterSequenceAtIndex:base.length - 1].location];
    return extension.length > 0 ? [base stringByAppendingPathExtension:extension] : base;
}

// name, name-2, name-3, ...; the number goes before the extension, and
// before ".tar" in "x.tar.gz".
static NSString *numbered_name(NSString *name, NSUInteger number) {
    if (number < 2)
        return name;
    NSString *extension = name.pathExtension;
    NSString *base = name.stringByDeletingPathExtension;
    if (base.length == 0 || extension.length == 0)
        return [NSString stringWithFormat:@"%@-%lu", name, (unsigned long) number];
    if ([base.pathExtension isEqualToString:@"tar"]) {
        extension = [@"tar." stringByAppendingString:extension];
        base = base.stringByDeletingPathExtension;
    }
    return [NSString stringWithFormat:@"%@-%lu.%@", base, (unsigned long) number, extension];
}

struct copy_context {
    int uid;
    int gid;
    // Retained by the caller for the whole copy.
    __unsafe_unretained bool (^cancelled)(void);
};

static void apply_owner_and_times(NSString *guest, const struct stat *st, const struct copy_context *context) {
    const char *path = guest.UTF8String;
    if (context->uid >= 0)
        generic_setattrat(AT_PWD, path, make_attr(uid, (uid_t_) context->uid), false);
    if (context->gid >= 0)
        generic_setattrat(AT_PWD, path, make_attr(gid, (uid_t_) context->gid), false);
    if (!S_ISLNK(st->st_mode))
        generic_utime(AT_PWD, path, st->st_atimespec, st->st_mtimespec, true);
}

static int copy_file(const char *host, NSString *guest, const struct stat *st, const struct copy_context *context) {
    int in = open(host, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return err_map(errno);
    struct fd *out = generic_open(guest.UTF8String, O_WRONLY_ | O_CREAT_ | O_EXCL_, (st->st_mode & 0111) ? 0755 : 0644);
    if (IS_ERR(out)) {
        close(in);
        return (int) PTR_ERR(out);
    }
    char *buffer = malloc(INBOUND_CHUNK);
    int err = buffer == NULL ? _ENOMEM : out->ops->write == NULL ? _EINVAL : 0;
    while (err == 0) {
        if (context->cancelled != nil && context->cancelled()) {
            err = _EINTR;
            break;
        }
        ssize_t n = read(in, buffer, INBOUND_CHUNK);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            err = err_map(errno);
        if (n <= 0)
            break;
        for (ssize_t done = 0; done < n && err == 0;) {
            ssize_t written = out->ops->write(out, buffer + done, (size_t) (n - done));
            if (written <= 0)
                err = written < 0 ? (int) written : _EIO;
            else
                done += written;
        }
    }
    free(buffer);
    close(in);
    fd_close(out);
    if (err != 0)
        generic_unlinkat(AT_PWD, guest.UTF8String);
    return err;
}

// Copies one item. *created is set once the item itself exists in the guest,
// so the caller can tell a name collision from a later failure.
static int copy_tree(NSString *host, NSString *guest, int depth, const struct copy_context *context,
        bool *created, NSString **failure) {
    *created = false;
    struct stat st;
    if (lstat(host.fileSystemRepresentation, &st) < 0) {
        int err = err_map(errno);
        *failure = guest_errno_text(host.lastPathComponent, err);
        return err;
    }
    int err = 0;
    if (S_ISREG(st.st_mode)) {
        err = copy_file(host.fileSystemRepresentation, guest, &st, context);
    } else if (S_ISLNK(st.st_mode)) {
        char target[MAX_PATH];
        ssize_t length = readlink(host.fileSystemRepresentation, target, sizeof(target) - 1);
        if (length < 0) {
            err = err_map(errno);
        } else {
            target[length] = '\0';
            err = generic_symlinkat(target, AT_PWD, guest.UTF8String);
        }
    } else if (S_ISDIR(st.st_mode)) {
        if (depth >= INBOUND_MAX_DEPTH) {
            *failure = [NSString stringWithFormat:@"%@: folders are nested too deeply", host.lastPathComponent];
            return _ELOOP;
        }
        err = generic_mkdirat(AT_PWD, guest.UTF8String, 0755);
    } else {
        // Sockets, pipes and devices have no content to copy.
        return 0;
    }
    if (err < 0) {
        if (err != _EEXIST || depth > 0)
            *failure = guest_errno_text(guest, err);
        return err;
    }
    *created = true;
    if (S_ISDIR(st.st_mode)) {
        NSError *listError = nil;
        NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:host error:&listError];
        if (names == nil) {
            *failure = [NSString stringWithFormat:@"%@: %@", host.lastPathComponent, listError.localizedDescription];
            return _EIO;
        }
        for (NSString *child in names) {
            bool child_created;
            err = copy_tree([host stringByAppendingPathComponent:child], join_guest_path(guest, child),
                    depth + 1, context, &child_created, failure);
            if (err < 0)
                return err;
        }
    }
    apply_owner_and_times(guest, &st, context);
    return 0;
}

static NSString *copy_into_guest(NSURL *source, NSString *guest_dir, NSString *name,
        const struct copy_context *context, NSString **error) {
    name = usable_name(name.length > 0 ? name : source.lastPathComponent);
    for (NSUInteger number = 1; number < INBOUND_NAME_ATTEMPTS; number++) {
        NSString *guest = join_guest_path(guest_dir, numbered_name(name, number));
        bool created = false;
        NSString *failure = nil;
        int err = copy_tree(source.path, guest, 0, context, &created, &failure);
        if (err == 0)
            return guest;
        if (err != _EEXIST || created) {
            *error = err == _EINTR ? @"cancelled" : failure ?: guest_errno_text(guest, err);
            return nil;
        }
    }
    *error = [NSString stringWithFormat:@"%@: no free name in %@", name, guest_dir];
    return nil;
}

NSString *inbound_copy_into_guest(NSURL *source, NSString *guest_dir, NSString *name, bool coordinate,
        int uid, int gid, bool (^cancelled)(void), NSString **error) {
    struct copy_context context = {.uid = uid, .gid = gid, .cancelled = cancelled};
    if (!coordinate)
        return copy_into_guest(source, guest_dir, name, &context, error);
    // Reading under coordination waits for other writers and makes file
    // providers download the item first.
    __block NSString *result = nil;
    __block NSString *failure = nil;
    NSError *coordinationError = nil;
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    [coordinator coordinateReadingItemAtURL:source
                                    options:NSFileCoordinatorReadingWithoutChanges
                                      error:&coordinationError
                                 byAccessor:^(NSURL *url) {
        NSString *copyError = nil;
        result = copy_into_guest(url, guest_dir, name.length > 0 ? name : source.lastPathComponent, &context, &copyError);
        failure = copyError;
    }];
    if (result == nil)
        *error = failure ?: [NSString stringWithFormat:@"%@: %@", source.lastPathComponent,
                coordinationError.localizedDescription ?: @"cannot be read"];
    return result;
}

// --- Destination: the default user's ~/Inbox ---

static NSData *read_guest_file(const char *path, size_t limit) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd))
        return nil;
    NSMutableData *data = [NSMutableData data];
    char buffer[4096];
    ssize_t n;
    while (fd->ops->read != NULL && (n = fd->ops->read(fd, buffer, sizeof(buffer))) > 0 && data.length + (size_t) n <= limit)
        [data appendBytes:buffer length:(NSUInteger) n];
    fd_close(fd);
    return data;
}

// The user the terminal logs in as: "login -f USER" in the launch command, or
// root. Its uid, gid and home come from the guest's /etc/passwd.
static void find_default_user(NSString *user, int *uid, int *gid, NSString **home) {
    *uid = 0;
    *gid = 0;
    *home = @"/root";
    NSData *data = read_guest_file("/etc/passwd", INBOUND_PASSWD_LIMIT);
    NSString *passwd = data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    for (NSString *line in [passwd componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@":"];
        if (fields.count < 7 || ![fields[0] isEqualToString:user])
            continue;
        *uid = fields[2].intValue;
        *gid = fields[3].intValue;
        if ([fields[5] hasPrefix:@"/"])
            *home = fields[5];
        return;
    }
}

static NSString *login_user(NSArray<NSString *> *command) {
    NSUInteger flag = [command indexOfObject:@"-f"];
    if (command.count > 0 && [command[0].lastPathComponent isEqualToString:@"login"] &&
            flag != NSNotFound && flag + 1 < command.count)
        return command[flag + 1];
    return @"root";
}

// Makes the inbox directory, owned by the user, if it is missing.
static int ensure_inbox(NSString *inbox, int uid, int gid) {
    struct statbuf info;
    if (generic_statat(AT_PWD, inbox.UTF8String, &info, true) == 0)
        return (info.mode & S_IFMT) == S_IFDIR ? 0 : _ENOTDIR;
    int err = generic_mkdirat(AT_PWD, inbox.UTF8String, 0755);
    if (err < 0)
        return err;
    generic_setattrat(AT_PWD, inbox.UTF8String, make_attr(uid, (uid_t_) uid), false);
    generic_setattrat(AT_PWD, inbox.UTF8String, make_attr(gid, (uid_t_) gid), false);
    return 0;
}

// Imports run on their own serial queue, with init as the current task: its
// root directory and credentials are the guest filesystem context. Files are
// then given to the default user.
static dispatch_queue_t inbound_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("app.termios.inbound", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

@interface TermiosInboundItem : NSObject
@property NSURL *url;
@property NSString *name;
@property BOOL securityScoped;
// The copy belongs to the app (Documents/Inbox or a temporary directory) and
// is deleted once imported.
@property BOOL owned;
@end

@implementation TermiosInboundItem
@end

static void show_notice(NSArray<NSString *> *landed, NSArray<NSString *> *failures);

static void import_items(NSArray<TermiosInboundItem *> *items) {
    if (items.count == 0)
        return;
    NSString *user = login_user(UserPreferences.shared.launchCommand);
    dispatch_async(inbound_queue(), ^{
        NSMutableArray<NSString *> *landed = [NSMutableArray array];
        NSMutableArray<NSString *> *failures = [NSMutableArray array];
        lock(&pids_lock);
        struct task *init = pid_get_task(1);
        unlock(&pids_lock);
        if (init == NULL) {
            [failures addObject:@"Linux is not running, so nothing was imported."];
        } else {
            struct task *saved = current;
            current = init;
            int uid, gid;
            NSString *home;
            find_default_user(user, &uid, &gid, &home);
            NSString *inbox = join_guest_path(home, @"Inbox");
            int err = ensure_inbox(inbox, uid, gid);
            if (err < 0) {
                [failures addObject:guest_errno_text(inbox, err)];
            } else {
                for (TermiosInboundItem *item in items) {
                    BOOL accessing = item.securityScoped && [item.url startAccessingSecurityScopedResource];
                    NSString *error = nil;
                    NSString *path = inbound_copy_into_guest(item.url, inbox, item.name, item.securityScoped,
                            uid, gid, nil, &error);
                    if (accessing)
                        [item.url stopAccessingSecurityScopedResource];
                    if (path != nil) {
                        [landed addObject:path];
                        if (item.owned)
                            [NSFileManager.defaultManager removeItemAtURL:item.url error:nil];
                    } else {
                        [failures addObject:error];
                    }
                }
            }
            current = saved;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            show_notice(landed, failures);
        });
    });
}

// Files iOS copied for the app are in its own container; only those are
// deleted after import.
static BOOL url_is_in_app_container(NSURL *url) {
    NSString *path = url.URLByResolvingSymlinksInPath.path;
    NSString *home = [NSURL fileURLWithPath:NSHomeDirectory()].URLByResolvingSymlinksInPath.path;
    return home.length > 1 && [path hasPrefix:[home stringByAppendingString:@"/"]];
}

void inbound_files_open_url_contexts(NSSet<UIOpenURLContext *> *contexts) {
    NSMutableArray<TermiosInboundItem *> *items = [NSMutableArray array];
    for (UIOpenURLContext *context in contexts) {
        // termios:// URLs are callbacks for guest commands and never carry
        // content; only file URLs, which iOS hands over after the user chose
        // TermiOS, are imported.
        if (!context.URL.isFileURL)
            continue;
        TermiosInboundItem *item = [TermiosInboundItem new];
        item.url = context.URL;
        item.securityScoped = context.options.openInPlace;
        item.owned = !item.securityScoped && url_is_in_app_container(context.URL);
        [items addObject:item];
    }
    import_items(items);
}

// --- Notice ---

static UIWindow *foreground_window(void) {
    UIWindow *found = nil;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (scene.activationState != UISceneActivationStateForegroundActive ||
                ![scene isKindOfClass:UIWindowScene.class])
            continue;
        for (UIWindow *window in ((UIWindowScene *) scene).windows) {
            if (window.isKeyWindow || found == nil)
                found = window;
        }
    }
    return found;
}

@interface TermiosNoticeView : UIView
@property UILabel *label;
@property NSString *copyText;
@end

@implementation TermiosNoticeView

- (instancetype)initWithText:(NSString *)text copyText:(NSString *)copyText {
    if (self = [super initWithFrame:CGRectZero]) {
        self.copyText = copyText;
        self.backgroundColor = UIColor.secondarySystemBackgroundColor;
        self.layer.cornerRadius = 12;
        self.layer.borderWidth = 1;
        self.layer.borderColor = UIColor.separatorColor.CGColor;
        self.label = [UILabel new];
        self.label.numberOfLines = 0;
        self.label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
        self.label.textColor = UIColor.labelColor;
        self.label.text = text;
        [self addSubview:self.label];
        self.isAccessibilityElement = YES;
        self.accessibilityLabel = text;
        if (copyText != nil) {
            self.accessibilityHint = @"Copies the path.";
            [self addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(copyPath)]];
        }
    }
    return self;
}

- (void)copyPath {
    UIPasteboard.generalPasteboard.string = self.copyText;
    self.label.text = [NSString stringWithFormat:@"Copied %@", self.copyText];
}

- (void)layoutInWindow:(UIWindow *)window {
    CGFloat width = MIN(window.bounds.size.width - 32, 560);
    CGSize size = [self.label sizeThatFits:CGSizeMake(width - 24, CGFLOAT_MAX)];
    self.frame = CGRectMake((window.bounds.size.width - width) / 2, window.safeAreaInsets.top + 8, width, size.height + 20);
    self.label.frame = CGRectMake(12, 10, width - 24, size.height);
}

@end

static void show_notice(NSArray<NSString *> *landed, NSArray<NSString *> *failures) {
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    NSString *copyText = nil;
    if (landed.count == 1) {
        copyText = landed[0];
        [lines addObject:[NSString stringWithFormat:@"Saved to %@ (tap to copy the path)", copyText]];
    } else if (landed.count > 1) {
        copyText = landed[0].stringByDeletingLastPathComponent;
        [lines addObject:[NSString stringWithFormat:@"Saved %lu files to %@ (tap to copy the path)",
                (unsigned long) landed.count, copyText]];
    }
    for (NSString *failure in failures)
        [lines addObject:[NSString stringWithFormat:@"Not imported: %@", failure]];
    NSString *text = [lines componentsJoinedByString:@"\n"];
    NSLog(@"inbound files: %@", text);
    UIWindow *window = foreground_window();
    if (window == nil || text.length == 0)
        return;
    TermiosNoticeView *notice = [[TermiosNoticeView alloc] initWithText:text copyText:copyText];
    [notice layoutInWindow:window];
    notice.alpha = 0;
    [window addSubview:notice];
    [UIView animateWithDuration:0.25 animations:^{
        notice.alpha = 1;
    }];
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, text);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (INBOUND_NOTICE_SECONDS * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        [UIView animateWithDuration:0.25 animations:^{
            notice.alpha = 0;
        } completion:^(BOOL finished) {
            [notice removeFromSuperview];
        }];
    });
}

void inbound_files_scene_connected(UIScene *scene, NSSet<UIOpenURLContext *> *contexts) {
    inbound_files_open_url_contexts(contexts);
}

#endif
