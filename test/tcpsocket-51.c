
/*
 * medusa_tcpsocket_close: the peer gets the pending reply, then a fin (a
 * close_notify first on tls). its own close_notify or data sent after that
 * is not answered with a reset. the user gets no event but destroy after
 * close, writes fail with -EPIPE, and the socket is destroyed when the peer
 * closes or, at the latest, when the timeout expires even if the peer keeps
 * sending.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
#include <openssl/ssl.h>
#include <openssl/err.h>
#endif

#include "watchdog.h"

#include "medusa/error.h"
#include "medusa/buffer.h"
#include "medusa/timer.h"
#include "medusa/tcpsocket.h"
#include "medusa/monitor.h"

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
        MEDUSA_MONITOR_POLL_SELECT
};

struct test {
        int ssl;
        int peer_closes;
        double timeout;
        unsigned short port;
        int client_done;
        int client_failed;
        int client_reset;
        int destroyed;
        int events_after_close;
        int write_after_close;
        double close_time;
        double destroy_time;
};

static double now (void)
{
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int client_write (int fd, void *ssl, const void *data, int length)
{
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        if (ssl != NULL) {
                return SSL_write(ssl, data, length);
        }
#endif
        (void) ssl;
        return send(fd, data, length, MSG_NOSIGNAL);
}

static int client_read (int fd, void *ssl, void *data, int length)
{
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        if (ssl != NULL) {
                return SSL_read(ssl, data, length);
        }
#endif
        (void) ssl;
        return recv(fd, data, length, 0);
}

static void * client_thread (void *arg)
{
        int rc;
        int fd;
        int got;
        int error;
        socklen_t errorlen;
        char buffer[16];
        double end;
        struct timeval tv;
        struct sockaddr_in sin;
        struct test *test = arg;
        void *ssl = NULL;
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        SSL_CTX *ctx = NULL;
#endif

        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
                goto bail;
        }
        tv.tv_sec  = 3;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        memset(&sin, 0, sizeof(sin));
        sin.sin_family      = AF_INET;
        sin.sin_port        = htons(test->port);
        sin.sin_addr.s_addr = inet_addr("127.0.0.1");
        if (connect(fd, (struct sockaddr *) &sin, sizeof(sin)) != 0) {
                goto bail;
        }
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        if (test->ssl) {
                ctx = SSL_CTX_new(TLS_client_method());
                ssl = SSL_new(ctx);
                SSL_set_fd(ssl, fd);
                if (SSL_connect(ssl) != 1) {
                        fprintf(stderr, "  client: SSL_connect failed\n");
                        goto bail;
                }
        }
#endif

        if (client_write(fd, ssl, "ping", 4) != 4) {
                goto bail;
        }
        for (got = 0; got < 4; got += rc) {
                rc = client_read(fd, ssl, buffer + got, 4 - got);
                if (rc <= 0) {
                        fprintf(stderr, "  client: reply read failed\n");
                        goto bail;
                }
        }
        if (memcmp(buffer, "pong", 4) != 0) {
                goto bail;
        }
        rc = client_read(fd, ssl, buffer, sizeof(buffer));
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        if (ssl != NULL && (rc > 0 || SSL_get_error(ssl, rc) != SSL_ERROR_ZERO_RETURN)) {
                fprintf(stderr, "  client: no close_notify, rc: %d\n", rc);
                goto bail;
        }
#endif
        if (ssl == NULL && rc != 0) {
                fprintf(stderr, "  client: no fin, rc: %d\n", rc);
                goto bail;
        }

        if (test->peer_closes) {
                /* what dot clients do after the server closes: close_notify (or any data) back */
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
                if (ssl != NULL) {
                        SSL_shutdown(ssl);
                } else
#endif
                send(fd, "late", 4, MSG_NOSIGNAL);
                usleep(200000);
                /* recv keeps returning 0 after the fin, a reset only shows up in so_error */
                error = 0;
                errorlen = sizeof(error);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &errorlen);
                if (error != 0) {
                        fprintf(stderr, "  client: reset after close, error: %d, %s\n", error, strerror(error));
                        test->client_reset = 1;
                }
        } else {
                end = now() + test->timeout + 0.5;
                while (now() < end) {
                        client_write(fd, ssl, "x", 1);
                        usleep(50000);
                }
        }
        close(fd);
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        if (ssl != NULL) {
                SSL_free(ssl);
        }
        if (ctx != NULL) {
                SSL_CTX_free(ctx);
        }
#endif
        __atomic_store_n(&test->client_done, 1, __ATOMIC_SEQ_CST);
        return NULL;
bail:   test->client_failed = 1;
        if (fd >= 0) {
                close(fd);
        }
        __atomic_store_n(&test->client_done, 1, __ATOMIC_SEQ_CST);
        return NULL;
}

static int server_onevent (struct medusa_tcpsocket *tcpsocket, unsigned int events, void *context, void *param)
{
        struct medusa_buffer *rbuffer;
        struct test *test = context;
        (void) param;
        fprintf(stderr, "  server   events: 0x%08x, %s\n", events, medusa_tcpsocket_event_string(events));
        if (events & MEDUSA_TCPSOCKET_EVENT_DESTROY) {
                test->destroyed    = 1;
                test->destroy_time = now();
                return 0;
        }
        if (test->close_time != 0) {
                test->events_after_close += 1;
                return 0;
        }
        if (events & MEDUSA_TCPSOCKET_EVENT_BUFFERED_READ) {
                rbuffer = medusa_tcpsocket_get_read_buffer(tcpsocket);
                if (medusa_buffer_get_length(rbuffer) < 4) {
                        return 0;
                }
                /* reply is still in the write buffer when close is called */
                medusa_tcpsocket_write(tcpsocket, "pong", 4);
                test->close_time = now();
                medusa_tcpsocket_close(tcpsocket, test->timeout);
                test->write_after_close = medusa_tcpsocket_write(tcpsocket, "x", 1);
        }
        return 0;
}

static int listener_onevent (struct medusa_tcpsocket *tcpsocket, unsigned int events, void *context, void *param)
{
        struct medusa_tcpsocket *accepted;
        struct medusa_tcpsocket_accept_options accept_options;
        (void) param;
        if (events & MEDUSA_TCPSOCKET_EVENT_CONNECTION) {
                medusa_tcpsocket_accept_options_default(&accept_options);
                accept_options.onevent     = server_onevent;
                accept_options.context     = context;
                accept_options.nonblocking = 1;
                accept_options.buffered    = 1;
                accept_options.enabled     = 1;
                accepted = medusa_tcpsocket_accept_with_options(tcpsocket, &accept_options);
                if (MEDUSA_IS_ERR_OR_NULL(accepted)) {
                        return MEDUSA_PTR_ERR(accepted);
                }
        }
        return 0;
}

static int check_onevent (struct medusa_timer *timer, unsigned int events, void *context, void *param)
{
        struct test *test = context;
        (void) param;
        if (events & MEDUSA_TIMER_EVENT_TIMEOUT) {
                if (__atomic_load_n(&test->client_done, __ATOMIC_SEQ_CST) && test->destroyed) {
                        return medusa_monitor_break(medusa_timer_get_monitor(timer));
                }
        }
        return 0;
}

static int test_case (unsigned int poll, int ssl, int peer_closes)
{
        int rc;
        double elapsed;
        pthread_t thread;
        struct test test;
        struct medusa_monitor *monitor;
        struct medusa_monitor_init_options monitor_init_options;
        struct medusa_tcpsocket *listener;
        struct medusa_tcpsocket_bind_options bind_options;
        struct medusa_timer *timer;

        fprintf(stderr, "poll: %d, ssl: %d, peer_closes: %d\n", poll, ssl, peer_closes);

        memset(&test, 0, sizeof(test));
        test.ssl         = ssl;
        test.peer_closes = peer_closes;
        test.timeout     = peer_closes ? 1.0 : 0.5;

        medusa_monitor_init_options_default(&monitor_init_options);
        monitor_init_options.poll.type = poll;
        monitor = medusa_monitor_create_with_options(&monitor_init_options);
        if (monitor == NULL) {
                return -1;
        }

        for (test.port = 12345; test.port < 65535; test.port++) {
                medusa_tcpsocket_bind_options_default(&bind_options);
                bind_options.monitor     = monitor;
                bind_options.onevent     = listener_onevent;
                bind_options.context     = &test;
                bind_options.protocol    = MEDUSA_TCPSOCKET_PROTOCOL_IPV4;
                bind_options.address     = "127.0.0.1";
                bind_options.port        = test.port;
                bind_options.reuseaddr   = 1;
                bind_options.backlog     = 128;
                bind_options.nonblocking = 1;
                bind_options.buffered    = 1;
                bind_options.enabled     = 1;
                listener = medusa_tcpsocket_bind_with_options(&bind_options);
                if (MEDUSA_IS_ERR_OR_NULL(listener)) {
                        goto bail;
                }
                if (medusa_tcpsocket_get_state(listener) != MEDUSA_TCPSOCKET_STATE_ERROR) {
                        break;
                }
                medusa_tcpsocket_destroy(listener);
        }
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        if (ssl) {
                if (medusa_tcpsocket_set_ssl_certificate_file(listener, "tcpsocket-ssl.crt") < 0 ||
                    medusa_tcpsocket_set_ssl_privatekey_file(listener, "tcpsocket-ssl.key") < 0 ||
                    medusa_tcpsocket_set_ssl(listener, 1) < 0) {
                        goto bail;
                }
        }
#endif

        timer = medusa_timer_create(monitor, check_onevent, &test);
        if (MEDUSA_IS_ERR_OR_NULL(timer) ||
            medusa_timer_set_interval(timer, 0.02) < 0 ||
            medusa_timer_set_enabled(timer, 1) < 0) {
                goto bail;
        }

        if (pthread_create(&thread, NULL, client_thread, &test) != 0) {
                goto bail;
        }
        rc = medusa_monitor_run(monitor);
        pthread_join(thread, NULL);
        if (rc != 0) {
                goto bail;
        }

        elapsed = test.destroy_time - test.close_time;
        fprintf(stderr, "  client_failed: %d, client_reset: %d, destroyed: %d, events_after_close: %d, write_after_close: %d, elapsed: %.3f\n",
                test.client_failed, test.client_reset, test.destroyed, test.events_after_close, test.write_after_close, elapsed);
        if (test.client_failed || test.client_reset || !test.destroyed ||
            test.events_after_close != 0 || test.write_after_close != -EPIPE) {
                goto bail;
        }
        if (peer_closes && elapsed >= test.timeout) {
                fprintf(stderr, "  destroy waited for the timeout although the peer closed\n");
                goto bail;
        }
        if (!peer_closes && (elapsed < test.timeout - 0.05 || elapsed > test.timeout + 0.3)) {
                fprintf(stderr, "  timeout not enforced while the peer keeps sending\n");
                goto bail;
        }

        medusa_monitor_destroy(monitor);
        return 0;
bail:   medusa_monitor_destroy(monitor);
        return -1;
}

static void sigint_handler (int sig)
{
        (void) sig;
        abort();
}

int main (int argc, char *argv[])
{
        int ssl;
        int peer_closes;
        unsigned int i;

        (void) argc;
        (void) argv;

        signal(SIGINT, sigint_handler);
        signal(SIGPIPE, SIG_IGN);

#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
        SSL_library_init();
        SSL_load_error_strings();
#endif

        for (i = 0; i < sizeof(g_polls) / sizeof(g_polls[0]); i++) {
#if defined(MEDUSA_TCPSOCKET_OPENSSL_ENABLE) && (MEDUSA_TCPSOCKET_OPENSSL_ENABLE == 1)
                for (ssl = 0; ssl <= 1; ssl++) {
#else
                for (ssl = 0; ssl <= 0; ssl++) {
#endif
                        for (peer_closes = 1; peer_closes >= 0; peer_closes--) {
                                watchdog_arm(5, NULL);
                                if (test_case(g_polls[i], ssl, peer_closes) != 0) {
                                        fprintf(stderr, "  failed\n");
                                        return -1;
                                }
                        }
                }
        }
        watchdog_arm(0, NULL);
        fprintf(stderr, "success\n");
        return 0;
}
