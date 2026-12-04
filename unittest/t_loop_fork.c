/*
 * A loop that exists when the process forks: the child gets a kernel state
 * of its own for it (nw_loop calls ev_loop_fork on the forking thread, the
 * one that is left in the child), so parent and child both run their loop
 * and each serves its own server, side by side. Before the fork the loop
 * holds a timer, and no socket: what was open is shared by the two
 * processes, which no loop can undo.
 *
 * That they serve is not proof enough, as libev mends a shared epoll on
 * its own when it sees events it did not ask for. So the test looks into
 * /proc: no epoll of the child may watch the listening socket of the
 * parent, while the parent's own does.
 */
# include <dirent.h>
# include <signal.h>
# include <sys/stat.h>
# include <sys/socket.h>
# include <sys/wait.h>
# include <netinet/in.h>
# include "common.h"

# define ROUNDS 30

static int served;

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    served++;
    nw_ses_send(ses, data, size);
}

static nw_svr *echo_server(int port)
{
    char addr[64];
    snprintf(addr, sizeof(addr), "tcp@127.0.0.1:%d", port);
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse(addr, &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    nw_svr *svr = nw_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_svr_start(svr), 0);
    return svr;
}

static void on_tick(nw_timer *timer, void *privdata)
{
}

/* whether an epoll of process pid watches the file of inode ino, and how
 * many epolls it has */
static bool epoll_watches(pid_t pid, unsigned long ino, int *epolls)
{
    char dir[64];
    snprintf(dir, sizeof(dir), "/proc/%d/fd", pid);
    DIR *d = opendir(dir);
    CHECK(d != NULL);
    bool found = false;
    *epolls = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char link[512], target[64];
        snprintf(link, sizeof(link), "%s/%s", dir, e->d_name);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n <= 0)
            continue;
        target[n] = '\0';
        if (strcmp(target, "anon_inode:[eventpoll]") != 0)
            continue;
        (*epolls)++;
        char info[512];
        snprintf(info, sizeof(info), "/proc/%d/fdinfo/%s", pid, e->d_name);
        FILE *f = fopen(info, "r");
        CHECK(f != NULL);
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *at = strstr(line, " ino:");
            if (at && strtoul(at + 5, NULL, 16) == ino)
                found = true;
        }
        fclose(f);
    }
    closedir(d);
    return found;
}

static int connect_to(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int i = 0; i < 100; ++i) {
        if (connect(fd, (struct sockaddr *)&in, sizeof(in)) == 0)
            return fd;
        /* the child may not listen yet */
        ut_run_for(0.02);
    }
    CHECK(false);
    return -1;
}

/* send a line and wait for it to come back, running the loop meanwhile */
static bool echo(int fd, int n)
{
    char line[32], back[32];
    int len = snprintf(line, sizeof(line), "line %d\n", n);
    if (send(fd, line, len, MSG_NOSIGNAL) != len)
        return false;
    int got = 0;
    for (int i = 0; i < 100 && got < len; ++i) {
        ut_run_for(0.01);
        ssize_t r = recv(fd, back + got, sizeof(back) - got, MSG_DONTWAIT);
        if (r > 0)
            got += r;
    }
    return got == len && memcmp(line, back, len) == 0;
}

int main(void)
{
    int child_port = ut_free_port(SOCK_STREAM);
    int parent_port = ut_free_port(SOCK_STREAM);
    CHECK(child_port != parent_port);

    /* the loop is there before the fork */
    nw_timer timer;
    nw_timer_set(&timer, 0.05, true, on_tick, NULL);
    nw_timer_start(&timer);
    ut_run_for(0.1);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* the child serves until it is told to stop */
        signal(SIGTERM, SIG_DFL);
        echo_server(child_port);
        for (;;)
            ut_run_for(1.0);
    }

    nw_svr *svr = echo_server(parent_port);
    int to_child = connect_to(child_port);
    int to_parent = connect_to(parent_port);
    int child_ok = 0, parent_ok = 0;
    for (int n = 0; n < ROUNDS; ++n) {
        if (echo(to_child, n))
            child_ok++;
        if (echo(to_parent, n))
            parent_ok++;
    }
    fprintf(stderr, "%d rounds: the child answered %d, the parent %d\n", ROUNDS, child_ok, parent_ok);
    CHECK_EQ(child_ok, ROUNDS);
    CHECK_EQ(parent_ok, ROUNDS);
    CHECK_EQ(served, ROUNDS);

    /* the listening socket of the parent is watched by the epoll of the
     * parent, and by none of the child */
    struct stat st;
    CHECK_EQ(fstat(svr->binds[0].sockfd, &st), 0);
    int epolls;
    CHECK(epoll_watches(getpid(), st.st_ino, &epolls));
    CHECK(epolls >= 1);
    CHECK(!epoll_watches(pid, st.st_ino, &epolls));
    CHECK(epolls >= 1);

    close(to_child);
    close(to_parent);
    kill(pid, SIGTERM);
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    nw_timer_stop(&timer);
    nw_svr_release(svr);
    return 0;
}
