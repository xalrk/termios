#ifndef GUEST_BANNER_H
#define GUEST_BANNER_H

// Banners at the top of Termios's window, in the look of the notice for
// arriving files (InboundFiles.m). A standing banner stays for as long as a
// guest command uses the camera or the microphone without a sheet of its
// own, names the program and offers Stop; termios toast shows short ones.
// Nothing shown in them is logged.

#import <Foundation/Foundation.h>

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

// Guest thread: shows a standing banner in the window in front. stop, if
// not nil, runs on the main thread when the user taps Stop. Returns a token
// for the calls below, or 0 when Termios has no window in front (the banner
// was not shown).
long guest_banner_begin(NSString *text, void (^stop)(void));
// Any thread: replaces the banner's text.
void guest_banner_set_text(long token, NSString *text);
// Any thread: removes the banner; a token of 0 is ignored.
void guest_banner_end(long token);

#endif

#endif
