
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <errno.h>

#if defined(__WINDOWS__)
#include <windows.h>
#endif

#include "watchdog.h"

#include "medusa/error.h"
#include "medusa/timer.h"
#include "medusa/monitor.h"

/*
 * a timer changed from another timer's callback must not fire on its old
 * deadline.
 *
 * timer a and timer b are armed, then both deadlines pass, so one
 * monitor_check_timer pass finds both due. a is earlier, so it is visited
 * first and its callback postpones or stops b.
 *
 * postpone: the change is only queued, the pqueue walk still holds b with
 * the old deadline.
 * stop: b becomes invalid, medusa_monitor_mod_unlocked deletes it from the
 * pqueue at once, so it must not fire.
 */

#define TIMER_A_INTERVAL        0.10
#define TIMER_B_INTERVAL        0.20
#define TIMER_POSTPONE          1.00
#define TIMER_TOLERANCE         0.10
#define TIMER_STOP_WAIT         0.50

enum {
        ACTION_POSTPONE,
        ACTION_STOP
};

static const unsigned int g_polls[] = {
        MEDUSA_MONITOR_POLL_DEFAULT,
#if defined(__LINUX__)
        MEDUSA_MONITOR_POLL_EPOLL,
        MEDUSA_MONITOR_POLL_POLL,
#endif
#if defined(__APPLE__)
        MEDUSA_MONITOR_POLL_KQUEUE,
        MEDUSA_MONITOR_POLL_POLL,
#endif
        MEDUSA_MONITOR_POLL_SELECT,
#if defined(__WINDOWS__)
        MEDUSA_MONITOR_POLL_WSAPOLL,
        MEDUSA_MONITOR_POLL_IOCP
#endif
};

static const unsigned int g_timers[] = {
        MEDUSA_MONITOR_TIMER_DEFAULT,
        MEDUSA_MONITOR_TIMER_MONOTONIC,
};

static const char *g_actions[] = {
        "postpone",
        "stop"
};

struct test {
        unsigned int action;
        struct medusa_timer *a;
        struct medusa_timer *b;
        int changed;
        double changed_at;
        int b_fired;
        double b_fired_after;
};

static double now_seconds (void)
{
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int timer_a_onevent (struct medusa_timer *timer, unsigned int events, void *context, void *param)
{
        int rc;
        struct test *test = context;
        (void) timer;
        (void) param;
        if (events & MEDUSA_TIMER_EVENT_TIMEOUT) {
                if (test->changed) {
                        return 0;
                }
                if (test->b_fired) {
                        fprintf(stderr, "  a: b already fired, visit order is not a then b\n");
                        return -1;
                }
                if (test->action == ACTION_POSTPONE) {
                        rc = medusa_timer_set_interval(test->b, TIMER_POSTPONE);
                } else {
                        rc = medusa_timer_set_enabled(test->b, 0);
                }
                if (rc < 0) {
                        fprintf(stderr, "  a: can not change b\n");
                        return rc;
                }
                test->changed = 1;
                test->changed_at = now_seconds();
                fprintf(stderr, "  a: %s b\n", g_actions[test->action]);
        }
        return 0;
}

static int timer_b_onevent (struct medusa_timer *timer, unsigned int events, void *context, void *param)
{
        struct test *test = context;
        (void) timer;
        (void) param;
        if (events & MEDUSA_TIMER_EVENT_TIMEOUT) {
                if (test->b_fired) {
                        return 0;
                }
                test->b_fired = 1;
                test->b_fired_after = (test->changed) ? now_seconds() - test->changed_at : -1;
                fprintf(stderr, "  b: fired %.3f after change\n", test->b_fired_after);
        }
        return 0;
}

static int test_poll (unsigned int poll, unsigned int timer, unsigned int action)
{
        int rc;
        double wait;
        double started;
        struct test test;
        struct medusa_monitor *monitor;
        struct medusa_monitor_init_options options;

        memset(&test, 0, sizeof(struct test));
        test.action = action;

        medusa_monitor_init_options_default(&options);
        options.poll.type = poll;
        options.timer.type = timer;

        monitor = medusa_monitor_create_with_options(&options);
        if (MEDUSA_IS_ERR_OR_NULL(monitor)) {
                fprintf(stderr, "medusa_monitor_create failed\n");
                monitor = NULL;
                goto bail;
        }

        test.a = medusa_timer_create(monitor, timer_a_onevent, &test);
        if (MEDUSA_IS_ERR_OR_NULL(test.a)) {
                fprintf(stderr, "medusa_timer_create failed\n");
                goto bail;
        }
        /*
         * a is periodic on purpose: a singleshot a disables itself when it
         * fires, which deletes it from the pqueue in the middle of the
         * search and moves b to the already visited root, hiding the bug.
         */
        rc  = medusa_timer_set_interval(test.a, TIMER_A_INTERVAL);
        rc |= medusa_timer_set_enabled(test.a, 1);
        if (rc < 0) {
                fprintf(stderr, "medusa_timer_set_enabled failed\n");
                goto bail;
        }

        test.b = medusa_timer_create(monitor, timer_b_onevent, &test);
        if (MEDUSA_IS_ERR_OR_NULL(test.b)) {
                fprintf(stderr, "medusa_timer_create failed\n");
                goto bail;
        }
        rc  = medusa_timer_set_interval(test.b, TIMER_B_INTERVAL);
        rc |= medusa_timer_set_enabled(test.b, 1);
        if (rc < 0) {
                fprintf(stderr, "medusa_timer_set_enabled failed\n");
                goto bail;
        }

        /* arm both timers: a = now + TIMER_A_INTERVAL, b = now + TIMER_B_INTERVAL */
        rc = medusa_monitor_run_timeout(monitor, 0);
        if (rc < 0) {
                fprintf(stderr, "medusa_monitor_run_timeout failed\n");
                goto bail;
        }
        if (test.changed || test.b_fired) {
                fprintf(stderr, "unexpected event while arming\n");
                goto bail;
        }

        /* let both deadlines pass, so one check finds both due */
        usleep((TIMER_B_INTERVAL + 0.10) * 1e6);

        wait = (action == ACTION_POSTPONE) ? TIMER_POSTPONE + 0.50 : TIMER_STOP_WAIT;
        started = now_seconds();
        while (!test.b_fired) {
                if (test.changed && now_seconds() - test.changed_at >= wait) {
                        break;
                }
                if (now_seconds() - started >= wait + 1.00) {
                        break;
                }
                rc = medusa_monitor_run_timeout(monitor, 0.05);
                if (rc < 0) {
                        fprintf(stderr, "medusa_monitor_run_timeout failed\n");
                        goto bail;
                }
        }

        if (!test.changed) {
                fprintf(stderr, "timer a did not fire\n");
                goto bail;
        }
        if (action == ACTION_POSTPONE) {
                if (!test.b_fired) {
                        fprintf(stderr, "timer b did not fire after postpone\n");
                        goto bail;
                }
                if (test.b_fired_after < TIMER_POSTPONE - TIMER_TOLERANCE) {
                        fprintf(stderr, "timer b fired on its old deadline, %.3f after postpone, expected >= %.2f\n", test.b_fired_after, TIMER_POSTPONE);
                        goto bail;
                }
        } else {
                if (test.b_fired) {
                        fprintf(stderr, "timer b fired %.3f after stop\n", test.b_fired_after);
                        goto bail;
                }
        }

        medusa_monitor_destroy(monitor);
        return 0;
bail:   if (monitor != NULL) {
                medusa_monitor_destroy(monitor);
        }
        return -1;
}

int main (int argc, char *argv[])
{
        int rc;
        int failed;
        unsigned int i;
        unsigned int j;
        unsigned int k;

        (void) argc;
        (void) argv;

#if defined(__WINDOWS__)
        WSADATA wsaData;
        WSAStartup(MAKEWORD(2,2), &wsaData);
#endif

        failed = 0;
        for (i = 0; i < sizeof(g_polls) / sizeof(g_polls[0]); i++) {
                for (j = 0; j < sizeof(g_timers) / sizeof(g_timers[0]); j++) {
                        for (k = 0; k < sizeof(g_actions) / sizeof(g_actions[0]); k++) {
                                watchdog_arm(5, NULL);
                                fprintf(stderr, "testing poll: %d, timer: %d, action: %s\n", g_polls[i], g_timers[j], g_actions[k]);
                                rc = test_poll(g_polls[i], g_timers[j], k);
                                if (rc != 0) {
                                        fprintf(stderr, "  failed\n");
                                        failed = 1;
                                }
                        }
                }
        }
        watchdog_arm(0, NULL);
        return failed ? -1 : 0;
}
