#ifndef SESSION_JOURNAL_H
#define SESSION_JOURNAL_H

// The session journal records how each run of the app goes and ends, so the
// next launch can say why the previous one stopped. Its records are kept in
// the app's private state directory, which the guest cannot reach. Guest
// programs read copies through read-only device nodes under /run/termios
// (a snapshot is taken at each open; nothing the guest writes there reaches
// the app):
//
//   last-exit.json  how and when the previous run ended, as far as known
//   journal.json    the current run: state, keep-alive, busy jobs, heartbeat
//   events.log      one line per event: suspension gaps, memory pressure,
//                   foreground and background, background task launches
//   gaps.log        each stretch of time the app was frozen
//   memory.json     the app's memory budget and the latest pressure level
//   memory.log      one line per memory warning
//   keepalive.json  the keep-alive status, as termios keepalive status --json
//   exit-counts.json  MetricKit termination counts
//   launch-id         one line that changes at each app launch
//   metrickit.json  the latest MetricKit payloads, as a JSON array
//
// Questions and answers of termios notify --ask stay private; guest programs
// reach them only through termios notify.
//
// The functions are declared in KeepAliveInternal.h.

#import "KeepAliveInternal.h"

#endif
