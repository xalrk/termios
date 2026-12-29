#ifndef KEEPALIVE_H
#define KEEPALIVE_H

// Background keep-alive coordinator: chooses and combines the mechanisms that
// keep Termios running in the background (location, audio, iOS 26 continued
// processing, short background tasks), tracks busy jobs, records suspensions
// and terminations, and reports memory pressure to the guest. Its files are
// visible to the guest under /run/termios. See docs/BACKGROUND.md.

#include <stdbool.h>

// At startup in -boot, with the root mounted and before guest_commands_init:
// mounts /run/termios, reads why the previous run ended, starts the gap
// detector and registers termios-keepalive and termios-notify (these replace
// the older handlers of the same names, which then fail to register) and
// installs termios-busy, termios-wake-lock and termios-wake-unlock as scripts.
void keepalive_boot(void);

// First thing in application:willFinishLaunchingWithOptions:, before the
// recovery-mode check: counts launches that never finished. After three in a
// row it turns on the app's recovery mode (and keeps the keep-alive from
// coming back on) and returns true.
bool keepalive_launch_guard(void);

#ifdef __OBJC__
#import <Foundation/Foundation.h>
// In application:didFinishLaunchingWithOptions:, before it returns: sets the
// notification delegate, registers background tasks and MetricKit, and
// restores the keep-alive when the user asked for that.
void keepalive_did_finish_launching(NSDictionary *launchOptions);
#endif

// Command handlers with the legacy native offload signature, for the termios
// SUBCOMMAND dispatcher.
int keepalive_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int notify_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

// True when any mechanism is holding the app alive (for termios info and
// facts). Any thread.
bool keepalive_held(void);

// Turns every keep-alive mechanism off and keeps it off, for safe mode, until
// called with false. While disabled, `termios keepalive on` fails, busy jobs
// hold nothing, and location data for programs is withdrawn (it stays off
// after re-enabling). The user's settings are kept. Any thread.
void keepalive_set_disabled(bool disabled);
bool keepalive_disabled(void);

#ifdef __OBJC__
// The app has one shared AVAudioSession. Code that speaks or records calls
// begin before using it and end afterwards, instead of setting the category
// and activating or deactivating the session itself, so it neither stops the
// keep-alive's silent audio nor interrupts the user's music. Main thread.
// begin returns false and sets *error when the session cannot be activated;
// call end only after a successful begin.
typedef NS_ENUM(NSInteger, KeepAliveAudioUse) {
    KeepAliveAudioUseSpeech,    // playback of speech
    KeepAliveAudioUseRecording, // microphone input (with playback to the speaker)
};
bool keepalive_audio_session_begin_use(KeepAliveAudioUse use, NSString **error);
void keepalive_audio_session_end_use(void);
#endif

#endif
