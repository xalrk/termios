#ifndef LOCATION_KEEPALIVE_H
#define LOCATION_KEEPALIVE_H

#include <stdbool.h>

// Keeps location updates, and with them background execution, running without
// a guest process holding /dev/location open. Call from a guest thread, never
// from the main thread.
void location_keepalive_set(bool enabled);

struct location_keepalive_state {
    bool enabled;
    bool session;        // a CLBackgroundActivitySession is held (iOS 17 and later)
    double latest_age;   // seconds since the latest location update, or -1
    int authorization;   // CLAuthorizationStatus, or -1 when unknown
};
void location_keepalive_get(struct location_keepalive_state *state);

#endif
