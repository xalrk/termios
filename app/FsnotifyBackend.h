#ifndef FSNOTIFY_BACKEND_H
#define FSNOTIFY_BACKEND_H

// Host-watch backend for inotify (kernel/fsnotify.h): reports changes that
// other apps make to mounted Files folders, so that guest watchers see them.
//
// Each watched host directory or file gets a dispatch vnode source on the
// core's event-only descriptor. Folders in iCloud Drive or a file provider
// also get an NSFilePresenter, because those providers do not always change
// the local files (and so raise vnode events) when an item changes remotely.
// All callbacks run on one private serial queue, never on the main thread.
// While the app is in the background without a keep-alive, sources are
// suspended and presenters removed; on return to the foreground the core
// compares every watched folder once.

#include <stdbool.h>

// At boot, before the first guest process: installs the backend and sets the
// host watch cap from the app's descriptor limit.
void fsnotify_backend_install(void);

// What the lifecycle observers call on iOS; exposed for tests on macOS.
// Entering the background suspends reporting unless keep_alive is true.
void fsnotify_backend_set_background(bool background, bool keep_alive);

#endif
