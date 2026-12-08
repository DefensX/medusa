
#if defined(__WINDOWS__)

#include <stdio.h>

int main (int argc, char *argv[])
{
        (void) argc;
        (void) argv;
        fprintf(stderr, "skipping on windows, needs pipes\n");
        return 0;
}

#else

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <errno.h>

#include "watchdog.h"

#include "medusa/error.h"
#include "medusa/io.h"
#include "medusa/timer.h"
#include "medusa/monitor.h"

/*
 * a timer postponed from an io callback must not fire on its old deadline.
 *
 * the timer is armed, then the old deadline passes while the io is pending,
 * so one poll returns with both. the io callback postpones the timer with
 * set_interval, which only queues a change; monitor_check_timer runs after
 * the poll in the same iteration, before the change is processed.
 */

#define TIMER_INTERVAL          0.20
#define TIMER_POSTPONE          1.00
#define TIMER_TOLERANCE         0.10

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
};

static const unsigned int g_timers[] = {
        MEDUSA_MONITOR_TIMER_DEFAULT,
        MEDUSA_MONITOR_TIMER_MONOTONIC,
};

struct test {
        struct medusa_monitor *monitor;
        struct medusa_timer *timer;
        int postponed;
        double postponed_at;
        double fired_after;
        int fired;
};

static double now_seconds (void)
{
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int io_onevent (struct medusa_io *io, unsigned int events, void *context, void *param)
{
        int rc;
        char c;
        struct test *test = context;
        (void) param;
        if (events & MEDUSA_IO_EVENT_IN) {
                rc = read(medusa_io_get_fd(io), &c, 1);
                if (rc != 1) {
                        fprintf(stderr, "can not read fd\n");
                        return -1;
                }
                rc = medusa_timer_set_interval(test->timer, TIMER_POSTPONE);
                if (rc < 0) {
                        fprintf(stderr, "medusa_timer_set_interval failed\n");
                        return rc;
                }
                test->postponed = 1;
                test->postponed_at = now_seconds();
                fprintf(stderr, "  io: postponed timer by %.2f\n", TIMER_POSTPONE);
        }
        return 0;
}

static int timer_onevent (struct medusa_timer *timer, unsigned int events, void *context, void *param)
{
        struct test *test = context;
        (void) timer;
        (void) param;
        if (events & MEDUSA_TIMER_EVENT_TIMEOUT) {
                test->fired = 1;
                test->fired_after = (test->postponed) ? now_seconds() - test->postponed_at : -1;
                fprintf(stderr, "  timer: fired %.3f after postpone\n", test->fired_after);
                return medusa_monitor_break(test->monitor);
        }
        return 0;
}

static int test_poll (unsigned int poll, unsigned int timer)
{
        int rc;
        int fds[2];
        struct test test;
        struct medusa_io *io;
        struct medusa_monitor_init_options options;

        fds[0] = -1;
        fds[1] = -1;
        memset(&test, 0, sizeof(struct test));

        medusa_monitor_init_options_default(&options);
        options.poll.type = poll;
        options.timer.type = timer;

        test.monitor = medusa_monitor_create_with_options(&options);
        if (MEDUSA_IS_ERR_OR_NULL(test.monitor)) {
                fprintf(stderr, "medusa_monitor_create failed\n");
                test.monitor = NULL;
                goto bail;
        }

        rc = pipe(fds);
        if (rc != 0) {
                fprintf(stderr, "pipe failed\n");
                goto bail;
        }
        io = medusa_io_create(test.monitor, fds[0], io_onevent, &test);
        if (MEDUSA_IS_ERR_OR_NULL(io)) {
                fprintf(stderr, "medusa_io_create failed\n");
                goto bail;
        }
        rc  = medusa_io_set_events(io, MEDUSA_IO_EVENT_IN);
        rc |= medusa_io_set_enabled(io, 1);
        if (rc < 0) {
                fprintf(stderr, "medusa_io_set_enabled failed\n");
                goto bail;
        }

        test.timer = medusa_timer_create(test.monitor, timer_onevent, &test);
        if (MEDUSA_IS_ERR_OR_NULL(test.timer)) {
                fprintf(stderr, "medusa_timer_create failed\n");
                goto bail;
        }
        rc  = medusa_timer_set_interval(test.timer, TIMER_INTERVAL);
        rc |= medusa_timer_set_enabled(test.timer, 1);
        if (rc < 0) {
                fprintf(stderr, "medusa_timer_set_enabled failed\n");
                goto bail;
        }

        /* arm the timer: deadline = now + TIMER_INTERVAL */
        rc = medusa_monitor_run_timeout(test.monitor, 0);
        if (rc < 0) {
                fprintf(stderr, "medusa_monitor_run_timeout failed\n");
                goto bail;
        }
        if (test.fired || test.postponed) {
                fprintf(stderr, "unexpected event while arming\n");
                goto bail;
        }

        /* make the io pending, then let the old deadline pass */
        rc = write(fds[1], "x", 1);
        if (rc != 1) {
                fprintf(stderr, "write failed\n");
                goto bail;
        }
        usleep((TIMER_INTERVAL + 0.10) * 1e6);

        rc = medusa_monitor_run(test.monitor);
        if (rc != 0) {
                fprintf(stderr, "medusa_monitor_run failed\n");
                goto bail;
        }

        if (!test.postponed) {
                fprintf(stderr, "io callback did not run\n");
                goto bail;
        }
        if (!test.fired) {
                fprintf(stderr, "timer did not fire\n");
                goto bail;
        }
        if (test.fired_after < TIMER_POSTPONE - TIMER_TOLERANCE) {
                fprintf(stderr, "timer fired on its old deadline, %.3f after postpone, expected >= %.2f\n", test.fired_after, TIMER_POSTPONE);
                goto bail;
        }

        medusa_monitor_destroy(test.monitor);
        close(fds[0]);
        close(fds[1]);
        return 0;
bail:   if (test.monitor != NULL) {
                medusa_monitor_destroy(test.monitor);
        }
        if (fds[0] >= 0) {
                close(fds[0]);
        }
        if (fds[1] >= 0) {
                close(fds[1]);
        }
        return -1;
}

int main (int argc, char *argv[])
{
        int rc;
        int failed;
        unsigned int i;
        unsigned int j;

        (void) argc;
        (void) argv;

        failed = 0;
        for (i = 0; i < sizeof(g_polls) / sizeof(g_polls[0]); i++) {
                for (j = 0; j < sizeof(g_timers) / sizeof(g_timers[0]); j++) {
                        watchdog_arm(5, NULL);
                        fprintf(stderr, "testing poll: %d, timer: %d\n", g_polls[i], g_timers[j]);
                        rc = test_poll(g_polls[i], g_timers[j]);
                        if (rc != 0) {
                                fprintf(stderr, "  failed\n");
                                failed = 1;
                        }
                }
        }
        watchdog_arm(0, NULL);
        return failed ? -1 : 0;
}

#endif
