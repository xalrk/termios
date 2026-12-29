#include <stdlib.h>
#include <time.h>
#include "util/timer.h"
#include "misc.h"

struct timer *timer_new(clockid_t clockid, timer_callback_t callback, void *data) {
//    assert(clockid == CLOCK_MONOTONIC || clockid == CLOCK_REALTIME);
    struct timer *timer = malloc(sizeof(struct timer));
    timer->clockid = clockid;
    timer->callback = callback;
    timer->data = data;
    timer->active = false;
    timer->thread_running = false;
    lock_init(&timer->lock);
    cond_init(&timer->cond);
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

static void *timer_thread(void *param) {
    struct timer *timer = param;
    lock(&timer->lock);
    while (true) {
        struct timespec remaining = timespec_subtract(timer->end, timespec_now(timer->clockid));
        // Waits on timer->cond, which timer_set and timer_free signal with
        // timer->lock held: a change made between the look at the time left
        // and the wait cannot be missed. (A nanosleep outside the lock, ended
        // by a SIGUSR1, missed a signal sent just before the sleep began, and
        // the timer then slept to its old deadline.)
        while (timer->active && timespec_positive(remaining)) {
            if (remaining.tv_sec >= TIMER_WAIT_MAX_SEC)
                remaining = (struct timespec) {TIMER_WAIT_MAX_SEC, 0};
            wait_for_ignore_signals(&timer->cond, &timer->lock, &remaining);
            remaining = timespec_subtract(timer->end, timespec_now(timer->clockid));
        }
        if (timer->active)
            timer->callback(timer->data);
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
    if (timer->thread_running) {
        notify(&timer->cond);
    } else if (timer->active) {
        timer->thread_running = true;
        pthread_create(&timer->thread, NULL, timer_thread, timer);
        pthread_detach(timer->thread);
    }
    return 0;
}
