/*
 * nw_loop_signal: the callback runs on the loop of the thread that watches
 * the signal, whichever thread the signal is delivered to. a signal is
 * watched by one thread at a time, a second gets -1 instead of libev
 * aborting. a watched signal keeps nw_loop_run from returning by itself.
 * nw_loop_release and nw_loop_signal_stop give the signal up, so that
 * another loop can take it: without that libev keeps it bound to the old
 * loop and aborts when another one asks for it.
 */
# include <pthread.h>
# include "common.h"

static pthread_t main_thread;
static int tag;
static int count_a, count_b;

static void on_a(int signum, void *privdata)
{
    CHECK(pthread_equal(pthread_self(), main_thread));
    CHECK_EQ(signum, SIGUSR1);
    CHECK(privdata == &tag);
    count_a++;
    nw_loop_break();
}

static void on_b(int signum, void *privdata)
{
    CHECK(pthread_equal(pthread_self(), main_thread));
    count_b++;
    nw_loop_break();
}

static void on_other(int signum, void *privdata)
{
}

/* a thread of the application, signals not blocked: the signal may well
 * be delivered here, the callback still runs on the main thread */
static void *send_later(void *arg)
{
    usleep(100000);
    kill(getpid(), SIGUSR1);
    return NULL;
}

static void *other_loop(void *arg)
{
    nw_loop_init();
    /* the main thread has it */
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_other, NULL), -1);
    /* not this thread's: nothing happens */
    nw_loop_signal_stop(SIGUSR1);
    CHECK_EQ(nw_loop_signal(SIGUSR2, on_other, NULL), 0);
    /* gives SIGUSR2 up */
    nw_loop_release();
    return NULL;
}

static void *other_after_stop(void *arg)
{
    nw_loop_init();
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_other, NULL), 0);
    nw_loop_signal_stop(SIGUSR1);
    nw_loop_release();
    return NULL;
}

static bool is_default(int signum)
{
    struct sigaction sa;
    CHECK_EQ(sigaction(signum, NULL, &sa), 0);
    return sa.sa_handler == SIG_DFL;
}

int main(void)
{
    main_thread = pthread_self();

    CHECK_EQ(nw_loop_signal(0, on_a, NULL), -1);
    CHECK_EQ(nw_loop_signal(NSIG, on_a, NULL), -1);
    CHECK_EQ(nw_loop_signal(SIGKILL, on_a, NULL), -1);
    CHECK_EQ(nw_loop_signal(SIGSTOP, on_a, NULL), -1);
    CHECK_EQ(nw_loop_signal(SIGUSR1, NULL, NULL), -1);

    /* nothing but the signal to wait for: the loop waits for it */
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_a, &tag), 0);
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, send_later, NULL), 0);
    nw_loop_run();
    pthread_join(thread, NULL);
    CHECK_EQ(count_a, 1);

    /* one thread at a time; a released loop gives its signals up */
    CHECK_EQ(pthread_create(&thread, NULL, other_loop, NULL), 0);
    pthread_join(thread, NULL);
    CHECK_EQ(nw_loop_signal(SIGUSR2, on_other, NULL), 0);
    nw_loop_signal_stop(SIGUSR2);
    CHECK(is_default(SIGUSR2));

    /* again on the same thread: fn and privdata replaced */
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_b, NULL), 0);
    raise(SIGUSR1);
    ut_run_for(2);
    CHECK_EQ(count_a, 1);
    CHECK_EQ(count_b, 1);

    /* stopped: default action again, and another thread can have it */
    nw_loop_signal_stop(SIGUSR1);
    CHECK(is_default(SIGUSR1));
    CHECK_EQ(pthread_create(&thread, NULL, other_after_stop, NULL), 0);
    pthread_join(thread, NULL);

    /* the main loop released while it watches: a new loop takes it again */
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_a, &tag), 0);
    nw_loop_release();
    CHECK(is_default(SIGUSR1));
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_a, &tag), 0);
    raise(SIGUSR1);
    ut_run_for(2);
    CHECK_EQ(count_a, 2);

    nw_loop_release();
    return 0;
}
