#ifndef INBOUND_FILES_H
#define INBOUND_FILES_H

// Files that come into the guest from iOS: documents opened in Termios from
// another app ("Open in", "Copy to Termios") and files dropped on the terminal
// are copied into the default user's ~/Inbox, and a notice shows where they
// landed; dropped text is pasted. termios files uses the same copy routine.

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdbool.h>

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

// Copies a host file or folder into the guest directory guest_dir (an
// absolute guest path) through the guest filesystem as the current task, under
// a name not yet used there, derived from name or else from the source's own
// name. Folders are copied recursively and symbolic links are recreated.
// coordinate reads the source under file coordination. Everything created
// belongs to the current task's user; no owner is changed afterwards. It has
// its name only once it is complete: until then it is a hidden file beside it.
// cancelled, if not nil, is polled between chunks. Returns the new guest
// path, or nil and sets *error. Call on a thread whose current task may use
// the guest filesystem.
NSString *inbound_copy_into_guest(NSURL *source, NSString *guest_dir, NSString *name, bool coordinate,
        bool (^cancelled)(void), NSString **error);

// The user the terminal logs in as ("login -f USER" in the launch command,
// or root), with uid, gid and home from the guest's /etc/passwd. Call with a
// current task that may use the guest filesystem.
void inbound_default_user(int *uid, int *gid, NSString **home, NSString **name);
// Shows text in the notice at the top of the window in front, as the notice
// after an import (the Inbox hook's result). Main thread.
void inbound_files_show_notice(NSString *text);
// Self-test mode only (app/SelfTest.m): imports a file the app made into
// ~/Inbox as a file sent from another app is, the Inbox hook included, and
// deletes it once imported.
void inbound_files_import_for_self_test(NSURL *url);
// Scene delegate hooks: files the scene was opened with or is later asked to
// open. Connecting a scene also lets files be dropped on its terminal.
void inbound_files_scene_connected(UIScene *scene, NSSet<UIOpenURLContext *> *contexts) API_AVAILABLE(ios(13.0));
void inbound_files_open_url_contexts(NSSet<UIOpenURLContext *> *contexts) API_AVAILABLE(ios(13.0));

#else

static inline void inbound_files_scene_connected(UIScene *scene, NSSet<UIOpenURLContext *> *contexts)
        API_AVAILABLE(ios(13.0)) {}
static inline void inbound_files_open_url_contexts(NSSet<UIOpenURLContext *> *contexts) API_AVAILABLE(ios(13.0)) {}

#endif

#endif
