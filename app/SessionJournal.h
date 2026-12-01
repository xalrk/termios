#ifndef SESSION_JOURNAL_H
#define SESSION_JOURNAL_H

// The session journal records how each run of the app goes and ends, so the
// next launch can say why the previous one stopped, and publishes status files
// for guest programs under /run/termios:
//
//   last-exit.json  how and when the previous run ended, as far as known
//   journal.json    the current run: state, keep-alive, busy jobs, heartbeat
//   events.log      one line per event: suspension gaps, memory pressure,
//                   foreground and background, background task launches
//   gaps.log        each stretch of time the app was frozen
//   memory.json     the app's memory budget and the latest pressure level
//   memory.log      one line per memory warning
//   keepalive.json  the keep-alive status, as termios-keepalive status --json
//   metrickit/      MetricKit payloads delivered by the system
//   notify/         questions and answers of termios-notify --ask
//
// The functions are declared in KeepAliveInternal.h.

#import "KeepAliveInternal.h"

#endif
