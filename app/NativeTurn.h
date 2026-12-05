// The turn of native programs: descriptors 0-2 are the app's, so one native
// program runs at a time. The caller holds its own lock around every call.
//
// Exec decides in two steps: before it commits, the command is accepted (or
// declined, and the guest's own program runs instead); after it commits, the
// run starts. A command that is accepted reserves the turn for its task, so
// that no other command can take it between the two steps: two commands of
// one pipeline accepted together would otherwise both pass the first step,
// and the second could only wait, without a way back to the guest's program,
// for the first, which waits for its input. An exec that fails after the
// first step never starts its run, so a reservation lapses after
// NATIVE_TURN_LEASE_MS.
//
// Header-only and portable, so that tests/policy/native-turn.c runs the same
// code as the app on Linux.

#ifndef NATIVE_TURN_H
#define NATIVE_TURN_H

#include <stdbool.h>
#include <stddef.h>

#define NATIVE_TURN_LEASE_MS 2000

struct native_turn {
    bool running;             // a run owns the turn, until its thread has been joined
    const void *reserved_by;  // the task whose command was accepted, or NULL
    long long reserved_until; // the end of the reservation, in the caller's milliseconds
};

// Whether task may take the turn now: no run owns it, and no other task's
// reservation is in force.
static inline bool native_turn_free_for(const struct native_turn *turn, const void *task, long long now) {
    return !turn->running && (turn->reserved_by == NULL || turn->reserved_by == task || now >= turn->reserved_until);
}

// Reserves the turn for task's accepted command. Only when free for it.
static inline bool native_turn_reserve(struct native_turn *turn, const void *task, long long now) {
    if (!native_turn_free_for(turn, task, now))
        return false;
    turn->reserved_by = task;
    turn->reserved_until = now + NATIVE_TURN_LEASE_MS;
    return true;
}

// Starts task's run: its reservation becomes the turn. Only when free for it.
static inline bool native_turn_start(struct native_turn *turn, const void *task, long long now) {
    if (!native_turn_free_for(turn, task, now))
        return false;
    turn->running = true;
    turn->reserved_by = NULL;
    return true;
}

// Gives back task's reservation without a run (refused, or interrupted).
static inline void native_turn_unreserve(struct native_turn *turn, const void *task) {
    if (turn->reserved_by == task)
        turn->reserved_by = NULL;
}

// The run has ended and its thread has been joined: the turn is free.
static inline void native_turn_end(struct native_turn *turn) {
    turn->running = false;
}

#endif
