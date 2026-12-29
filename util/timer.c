#include <stdlib.h>
#include <time.h>
#include "util/timer.h"
#include "misc.h"
#include "kernel/errno.h"

struct timer *timer_new(clockid_t clockid, timer_callback_t callback, void *data) {
//    assert(clockid == CLOCK_MONOTONIC || clockid == CLOCK_REALTIME);
    struct timer *timer = malloc(sizeof(struct timer));
    timer->clockid = clockid;
    timer->callback = callback;
    timer->data = data;
    timer->active = false;
    timer->thread_running = false;
    // Read before the first set: the guest saw what the memory held.
    timer->start = timer->end = timer->interval = (struct timespec) {0};
    lock_init(&timer->lock);
    cond_init(&timer->cond);
    timer->expirations = 0;
    timer->sets = 0;
    timer->dead = false;
    return timer;
}

static void timer_destroy(struct timer *timer) {
    cond_destroy(&timer->cond);
    pthread_mutex_destroy(&timer->lock.m);
    free(timer);
}

void timer_free(struct timer *timer) {
    lock(&timer->lock);
    timer->active = false;
    if (timer->thread_running) {
        timer->dead = true;
        notify(&timer->cond);
        unlock(&timer->lock);
    } else {
        unlock(&timer->lock);
        timer_destroy(timer);
    }
}

void timer_retarget(struct timer *timer, void *from, void *to) {
    lock(&timer->lock);
    if (timer->data == from)
        timer->data = to;
    unlock(&timer->lock);
}

// The longest single wait: the time left is measured again after it, so a
// change of the wall clock is seen within this for a CLOCK_REALTIME timer.
#define TIMER_WAIT_MAX_SEC 60

// The shortest time between two callbacks of an interval timer. Periods
// shorter than this are counted, not called back for one by one.
#define TIMER_PAUSE_NS 50000

static struct timespec timer_remaining(struct timer *timer, struct timespec pause_end) {
    struct timespec now = timespec_now(timer->clockid);
    struct timespec remaining = timespec_subtract(timer->end, now);
    struct timespec pause = timespec_subtract(pause_end, now);
    // A clock set back does not make the pause longer.
    if (timespec_positive(pause) && pause.tv_sec == 0 && pause.tv_nsec <= TIMER_PAUSE_NS &&
            timespec_ns(remaining) < timespec_ns(pause))
        return pause;
    return remaining;
}

static void *timer_thread(void *param) {
    struct timer *timer = param;
    struct timespec pause_end = {0};
    lock(&timer->lock);
    while (true) {
        struct timespec remaining = timer_remaining(timer, pause_end);
        // Waits on timer->cond, which timer_set and timer_free signal with
        // timer->lock held: a change made between the look at the time left
        // and the wait cannot be missed. (A nanosleep outside the lock, ended
        // by a SIGUSR1, missed a signal sent just before the sleep began, and
        // the timer then slept to its old deadline.)
        while (timer->active && timespec_positive(remaining)) {
            if (remaining.tv_sec >= TIMER_WAIT_MAX_SEC)
                remaining = (struct timespec) {TIMER_WAIT_MAX_SEC, 0};
            wait_for_ignore_signals(&timer->cond, &timer->lock, &remaining);
            remaining = timer_remaining(timer, pause_end);
        }
        unsigned sets = timer->sets;
        if (timer->active) {
            struct timespec now = timespec_now(timer->clockid);
            timer->expirations = 1;
            if (timespec_positive(timer->interval)) {
                __int128 interval = timespec_ns(timer->interval);
                __int128 late = timespec_ns(now) - timespec_ns(timer->end);
                __int128 missed = late > 0 ? late / interval : 0;
                timer->expirations += missed;
                timer->end = timespec_from_ns(timespec_ns(timer->end) + missed * interval);
            }
            timer->callback(timer->data);
            pause_end = timespec_add(now, (struct timespec) {0, TIMER_PAUSE_NS});
        }
        if (timer->active && timer->sets != sets)
            continue; // the callback set it again
        if (timer->active && timespec_positive(timer->interval)) {
            timer->start = timer->end;
            timer->end = timespec_add_capped(timer->start, timer->interval);
        } else {
            break;
        }
    }
    timer->thread_running = false;
    bool dead = timer->dead;
    unlock(&timer->lock);
    // Freed meanwhile: nothing else refers to it any more.
    if (dead)
        timer_destroy(timer);
    return NULL;
}

int timer_set(struct timer *timer, struct timer_spec spec, struct timer_spec *oldspec) {
    lock(&timer->lock);
    int err = timer_set_locked(timer, spec, oldspec);
    unlock(&timer->lock);
    return err;
}

static struct timer_spec timer_get_locked(struct timer *timer, struct timespec now) {
    struct timer_spec spec = {.interval = timer->interval};
    struct timespec remaining = timespec_subtract(timer->end, now);
    // A one-shot timer that has fired stays active with its end passed.
    if (timer->active && timespec_positive(remaining))
        spec.value = remaining;
    else if (timer->active && timespec_positive(spec.interval)) {
        // Its thread is about to run: the time to the next period.
        __int128 interval = timespec_ns(spec.interval);
        spec.value = timespec_from_ns(interval - -timespec_ns(remaining) % interval);
    }
    return spec;
}

struct timer_spec timer_get(struct timer *timer) {
    lock(&timer->lock);
    struct timer_spec spec = timer_get_locked(timer, timespec_now(timer->clockid));
    unlock(&timer->lock);
    return spec;
}

int timer_set_locked(struct timer *timer, struct timer_spec spec, struct timer_spec *oldspec) {
    struct timespec now = timespec_now(timer->clockid);
    // (The time left was end - now even for a timer that had run out or was
    // not set: alarm() then gave a huge number of seconds.)
    if (oldspec != NULL)
        *oldspec = timer_get_locked(timer, now);

    timer->start = now;
    // A huge value overflowed the end, and the timer fired at once.
    timer->end = timespec_add_capped(timer->start, spec.value);
    timer->interval = spec.interval;
    timer->active = !timespec_is_zero(spec.value);
    timer->sets++;
    if (timer->thread_running) {
        notify(&timer->cond);
    } else if (timer->active) {
        // A Darwin process has only a few thousand threads. A timer taken for
        // a running one without a thread never fired and was never freed.
        if (pthread_create(&timer->thread, NULL, timer_thread, timer) != 0) {
            timer->active = false;
            return _EAGAIN;
        }
        timer->thread_running = true;
        pthread_detach(timer->thread);
    }
    return 0;
}
