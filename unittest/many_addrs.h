/*
 * For the tests of the clients: the name "many.test" has three addresses. A
 * connect to the first two fails at once (network unreachable, as an IPv6
 * address does on a machine without IPv6), the third is 127.0.0.1. The other
 * names go to the system.
 */
# ifndef _UT_MANY_ADDRS_H_
# define _UT_MANY_ADDRS_H_

# include <dlfcn.h>
# include <netdb.h>

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **) =
        dlsym(RTLD_NEXT, "getaddrinfo");
    if (node == NULL || strcmp(node, "many.test") != 0)
        return real(node, service, hints, res);
    /* a broadcast and a multicast address: no tcp to those, says the kernel.
     * one list of three, which freeaddrinfo takes as it is */
    const char *addrs[] = { "255.255.255.255", "224.0.0.1", "127.0.0.1" };
    struct addrinfo one;
    memset(&one, 0, sizeof(one));
    one.ai_family = AF_INET;
    one.ai_socktype = SOCK_STREAM;
    struct addrinfo **end = res;
    for (int i = 0; i < 3; ++i) {
        CHECK_EQ(real(addrs[i], service, &one, end), 0);
        end = &(*end)->ai_next;
    }
    return 0;
}

/* a socket that listens on 127.0.0.1, its port in *port */
static int listen_on_third(int *port)
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(fd >= 0);
    CHECK_EQ(bind(fd, (struct sockaddr *)&addr, len), 0);
    CHECK_EQ(listen(fd, 16), 0);
    CHECK_EQ(getsockname(fd, (struct sockaddr *)&addr, &len), 0);
    *port = ntohs(addr.sin_port);
    return fd;
}

# endif
