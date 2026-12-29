#ifndef LOCATION_KEEPALIVE_H
#define LOCATION_KEEPALIVE_H

#include <stdbool.h>

// Keeps location updates, and with them background execution, running without
// a guest process holding /dev/location open. Only the keep-alive enables
// background updates and the background session: a guest reader of
// /dev/location never keeps the app running by itself. Safe to call from any
// thread.
void location_keepalive_set(bool enabled);

// Accuracy while only the keep-alive holds the tracker: true for three
// kilometres (Apple's power-friendly suggestion for background updates), false
// for a hundred metres, for devices where reduced accuracy proves to let iOS
// suspend the app. A guest process reading /dev/location always gets the best
// accuracy while it has the device open.
void location_keepalive_set_reduced_accuracy(bool reduced);

// Shows the keep-alive's location permission prompt, only while the app is
// in the foreground: when-in-use permission when it is undetermined, and
// Always when the keep-alive has when-in-use permission and may have to start
// in the background (below). Reading the location never asks for Always.
// Safe to call from any thread.
void location_keepalive_request_permission(void);

// Whether the keep-alive may have to start location updates while the app is
// in the background, as at a launch in the background with persist on. iOS
// refuses such a start with when-in-use permission, so only then does the
// keep-alive ask for Always (once; iOS shows that prompt at most once).
// Safe to call from any thread.
void location_keepalive_set_background_start(bool needed);

// Location data for guest programs is a capability separate from the
// keep-alive: opening /dev/location fails with EACCES unless it is allowed,
// and it is off at every launch. Holding location updates to keep the app
// running never makes coordinates readable on its own.
void location_data_allow(bool allowed);
bool location_data_allowed(void);
// A permission broker may decide instead: when set, it is called (on the
// opening guest thread) at each open of /dev/location and its answer replaces
// the setting above.
extern bool (*location_data_permission)(void);
// Withdraws location data from programs that already have /dev/location open:
// their reads fail with EIO and they stop counting as readers. The same
// happens by itself when the permission ends (LocationAccess.h). Any thread.
void location_data_revoke(void);

struct location_keepalive_state {
    bool enabled;        // the keep-alive holds the tracker
    bool session;        // a CLBackgroundActivitySession is held (iOS 17 and later)
    double latest_age;   // seconds since the latest location update, or -1
    int authorization;   // CLAuthorizationStatus, or -1 when unknown
    bool updating;       // startUpdatingLocation is in effect
    bool paused;         // iOS reported paused updates
    bool session_waiting; // a session is wanted but needs the app in the foreground
    int readers;         // guest processes with /dev/location open
    double accuracy;     // desiredAccuracy in metres; negative for the best
    int last_error;      // CLError code of the latest failure, or 0
};
// Safe to call from any thread.
void location_keepalive_get(struct location_keepalive_state *state);

#endif
