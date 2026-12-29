#ifndef HOSTBUS_APP_H
#define HOSTBUS_APP_H

// The app side of the host bus (docs/HOST_BUS.md): creates /dev/termios-bus,
// installs a policy that asks the permission broker (docs/GUEST_POLICY.md)
// for each (service, method) without blocking the bus thread, sends audit
// records to the activity log, tells providers about suspension in step with
// the keep-alive coordinator, and registers the clipboard and SSH agent
// providers.

#include <stdbool.h>
#include "kernel/hostbus.h"

// In -boot, where the other devices are registered: after the root is
// mounted and guest_policy_init has run, before the first guest thread.
void host_bus_app_init(void);

#ifdef __OBJC__
#import <Foundation/Foundation.h>

// "PROGRAM (pid N)" from kernel-supplied caller fields, escaped for display.
NSString *host_bus_caller_text(const struct hostbus_caller *caller);

// A provider describes a request for the consent prompt. Runs on the bus
// thread and must not block for long. Returns labelled rows ("Name: value",
// joined by GUEST_POLICY_ROW, values without that separator) for the prompt,
// or nil; sets *refused when the provider would refuse the request anyway
// (malformed, an unknown key, data it never signs, a server key that does
// not match its pinned name), so no prompt is shown. Not called while the
// capability is off. The describer may set *admitted, run only if the
// request is admitted to wait for its decision (so a refused burst leaves
// nothing behind), and *declined, run when an admitted request's decision
// is not to allow or it is dropped.
typedef NSString *(^host_bus_describer)(const struct hostbus_policy_request *request, bool *refused,
        dispatch_block_t *admitted, dispatch_block_t *declined);
void host_bus_set_describer(const char *service, host_bus_describer describer);

// Records a host-bus event in the activity log.
void host_bus_record(NSString *what, NSString *target, NSString *decision, const struct hostbus_caller *caller,
        BOOL allowed);
#endif

// Providers (HostBusClipboard.m, HostBusAgent.m).
int host_bus_clipboard_register(void);
int host_bus_agent_register(void);

#endif
