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
// first step never starts its run: it gives the reservation back
// (native_turn_unreserve), and a reservation lapses after
// NATIVE_TURN_LEASE_MS in any case. Between the two steps exec resolves every
// path argument with host calls, which in a mounted folder of a file provider
// can take seconds: the lease is long enough for that, since every failure
// after the first step gives the reservation back at once and the lease is
// only the backstop.
//
// A run keeps the turn after it has ended until its entry thread has been
// joined (the thread still executes the image, which the next run's
// keep_data_fresh rewrites). That thread may never end (the program called
// exit on another thread while its entry thread waits for it for good), so
// an ended run gives the turn up at the latest after a time limit
// (native_turn_ending), and a late join must not end a later run's turn:
// each run has a generation.
//
// A cancelled run (native_turn_abandon) also keeps the turn until it ends,
// which may take long (a search that writes nothing, so never finds its
// output gone): a command that waits for such a run gives up after a short
// grace (native_turn_abandoned_ms) and runs the guest's own program instead.
//
// Header-only and portable, so that tests/policy/native-turn.c runs the same
// code as the app on Linux.

#ifndef NATIVE_TURN_H
#define NATIVE_TURN_H

#include <stdbool.h>
#include <stddef.h>

#define NATIVE_TURN_LEASE_MS 10000

struct native_turn {
    bool running;             // a run owns the turn, until its thread has been joined
    unsigned long generation; // of the latest run started
    long long ending_until;   // the run has ended: the turn passes at this time at the latest (0: no limit)
    const void *reserved_by;  // the task whose command was accepted, or NULL
    long long reserved_until; // the end of the reservation, in the caller's milliseconds
    bool abandoned;           // the run was cancelled and has not ended
    long long abandoned_at;   // since when
};

static inline bool native_turn_run_holds(const struct native_turn *turn, long long now) {
    return turn->running && (turn->ending_until == 0 || now < turn->ending_until);
}

// Whether task may take the turn now: no run holds it, and no other task's
// reservation is in force.
static inline bool native_turn_free_for(const struct native_turn *turn, const void *task, long long now) {
    return !native_turn_run_holds(turn, now) &&
        (turn->reserved_by == NULL || turn->reserved_by == task || now >= turn->reserved_until);
}

// Reserves the turn for task's accepted command. Only when free for it.
static inline bool native_turn_reserve(struct native_turn *turn, const void *task, long long now) {
    if (!native_turn_free_for(turn, task, now))
        return false;
    turn->reserved_by = task;
    turn->reserved_until = now + NATIVE_TURN_LEASE_MS;
    return true;
}

// Starts task's run: its reservation becomes the turn. Only when free for
// it. Sets *generation to the run's; *overdue tells that an ended run whose
// thread was not joined in time was passed over.
static inline bool native_turn_start(struct native_turn *turn, const void *task, long long now,
        unsigned long *generation, bool *overdue) {
    if (!native_turn_free_for(turn, task, now))
        return false;
    *overdue = turn->running;
    turn->running = true;
    turn->generation++;
    turn->ending_until = 0;
    turn->reserved_by = NULL;
    turn->abandoned = false;
    *generation = turn->generation;
    return true;
}

// The run of this generation has ended and its thread is being joined: the
// turn passes when it has been (native_turn_end), or after limit_ms.
static inline void native_turn_ending(struct native_turn *turn, unsigned long generation, long long now,
        long long limit_ms) {
    if (turn->running && turn->generation == generation)
        turn->ending_until = now + limit_ms;
}

// The run of this generation was cancelled and goes on until it ends.
static inline void native_turn_abandon(struct native_turn *turn, unsigned long generation, long long now) {
    if (turn->running && turn->generation == generation && turn->ending_until == 0) {
        turn->abandoned = true;
        turn->abandoned_at = now;
    }
}

// How long the run holding the turn has been cancelled without ending, or -1
// when the turn is not held by such a run (an ended one being joined is not).
static inline long long native_turn_abandoned_ms(const struct native_turn *turn, long long now) {
    if (!turn->running || !turn->abandoned || turn->ending_until != 0)
        return -1;
    return now > turn->abandoned_at ? now - turn->abandoned_at : 0;
}

// Gives back task's reservation without a run (refused, or interrupted).
static inline void native_turn_unreserve(struct native_turn *turn, const void *task) {
    if (turn->reserved_by == task)
        turn->reserved_by = NULL;
}

// The run of this generation has ended and its thread has been joined: the
// turn is free, unless a later run has it already.
static inline void native_turn_end(struct native_turn *turn, unsigned long generation) {
    if (turn->generation == generation) {
        turn->running = false;
        turn->ending_until = 0;
        turn->abandoned = false;
    }
}

#endif
