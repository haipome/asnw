/*
 * nw_cli: a line that is typed becomes a command and its arguments.
 *
 * - how a line is split: blanks, "..." with its escapes, '...', a
 *   backslash outside quotes, \r\n, and the errors (a quote left open, too
 *   many arguments)
 * - lines that arrive together or in pieces
 * - help (sorted, with the texts) and quit (what was sent before it still
 *   arrives), and a command of the program in their place
 * - what a telnet client adds is taken out
 * - a line that is too long closes the connection and is reported
 * - a long answer, a unix socket, a datagram
 */
# include <sys/socket.h>
# include <sys/un.h>
# include "common.h"
# include "nw_cli.h"

static nw_cli *cli;
static int privdata_tag;
static int error_count;
static uint64_t later_id;

/* answers with what it was given, one argument in each pair of brackets */
static void on_args(nw_ses *ses, int argc, char *argv[])
{
    CHECK(argv[argc] == NULL);
    CHECK(nw_cli_of(ses) == cli);
    CHECK(nw_cli_of(ses)->privdata == &privdata_tag);
    char line[4096];
    int len = snprintf(line, sizeof(line), "%d", argc);
    for (int i = 0; i < argc; ++i)
        len += snprintf(line + len, sizeof(line) - len, "[%s]", argv[i]);
    nw_cli_printf(ses, "%s\n", line);
}

/* more than the buffer on the stack of nw_cli_printf holds */
static void on_big(nw_ses *ses, int argc, char *argv[])
{
    static char text[5000];
    memset(text, 'x', sizeof(text) - 1);
    nw_cli_printf(ses, "%s\n", text);
}

static void on_silent(nw_ses *ses, int argc, char *argv[])
{
}

static void on_three(nw_ses *ses, int argc, char *argv[])
{
    nw_cli_printf(ses, "one\n");
    nw_cli_printf(ses, "two\n");
    nw_cli_printf(ses, "three\n");
}

static void on_my_help(nw_ses *ses, int argc, char *argv[])
{
    nw_cli_printf(ses, "my help\n");
}

/* answers later, by id */
static void on_later(nw_ses *ses, int argc, char *argv[])
{
    later_id = ses->id;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    error_count++;
}

static int connect_tcp(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    in.sin_port = htons(port);
    CHECK_EQ(connect(fd, (struct sockaddr *)&in, sizeof(in)), 0);
    return fd;
}

/* what the server has sent by now. -1: nothing, and the connection is
 * closed */
static int answer(int fd, char *out, size_t size)
{
    size_t used = 0;
    bool closed = false;
    for (int i = 0; i < 10; ++i) {
        ut_run_for(0.01);
        for (;;) {
            ssize_t n = recv(fd, out + used, size - 1 - used, MSG_DONTWAIT);
            if (n > 0) {
                used += n;
                continue;
            }
            if (n == 0)
                closed = true;
            break;
        }
        if (closed)
            break;
    }
    out[used] = '\0';
    return (used == 0 && closed) ? -1 : (int)used;
}

static char reply[16384];

/* send bytes, and check the answer */
# define ASK_N(fd, data, size, want) do { \
    CHECK_EQ(send(fd, data, size, 0), (ssize_t)(size)); \
    answer(fd, reply, sizeof(reply)); \
    if (strcmp(reply, want) != 0) { \
        fprintf(stderr, "%s:%d: got \"%s\", want \"%s\"\n", __FILE__, __LINE__, reply, want); \
        exit(1); \
    } \
} while (0)

# define ASK(fd, line, want) ASK_N(fd, line, strlen(line), want)

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    char unix_addr[128];
    ut_unix_cfg(unix_addr, sizeof(unix_addr), "stream", "cli.sock");
    nw_svr_bind binds[3];
    memset(binds, 0, sizeof(binds));
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &binds[0].addr, &binds[0].sock_type), 0);
    CHECK_EQ(nw_sock_addr_parse(unix_addr, &binds[1].addr, &binds[1].sock_type), 0);
    CHECK_EQ(nw_sock_addr_parse("udp@127.0.0.1:0", &binds[2].addr, &binds[2].sock_type), 0);
    nw_cli_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 3;
    cfg.binds = binds;
    cfg.max_line_size = 512;
    nw_cli_type type;
    memset(&type, 0, sizeof(type));
    type.on_error_msg = on_error_msg;
    cli = nw_cli_create(&cfg, &type, &privdata_tag);
    CHECK(cli != NULL);

    CHECK_EQ(nw_cli_add_cmd(cli, "args", "show the arguments", on_args), 0);
    CHECK_EQ(nw_cli_add_cmd(cli, "big", NULL, on_big), 0);
    CHECK_EQ(nw_cli_add_cmd(cli, "zz-silent", "says nothing", on_silent), 0);
    CHECK_EQ(nw_cli_add_cmd(cli, "three", "three lines", on_three), 0);
    CHECK_EQ(nw_cli_add_cmd(cli, "later", "answers later", on_later), 0);
    /* names that no line could spell, and a command that is none */
    CHECK_EQ(nw_cli_add_cmd(cli, "", "x", on_args), -1);
    CHECK_EQ(nw_cli_add_cmd(cli, "a b", "x", on_args), -1);
    CHECK_EQ(nw_cli_add_cmd(cli, "a\"b", "x", on_args), -1);
    CHECK_EQ(nw_cli_add_cmd(cli, "a'b", "x", on_args), -1);
    CHECK_EQ(nw_cli_add_cmd(cli, "a\\b", "x", on_args), -1);
    CHECK_EQ(nw_cli_add_cmd(cli, "none", "x", NULL), -1);

    CHECK_EQ(nw_cli_start(cli), 0);
    int port = ut_svr_port(cli->raw_svr, 0);
    int fd = connect_tcp(port);

    /* help: in order, the texts in one column */
    ASK(fd, "help\n",
        "args       show the arguments\n"
        "big\n"
        "help       list the commands\n"
        "later      answers later\n"
        "quit       close the connection\n"
        "three      three lines\n"
        "zz-silent  says nothing\n");

    /* blanks */
    ASK(fd, "args\n", "1[args]\n");
    ASK(fd, "args a b c\n", "4[args][a][b][c]\n");
    ASK(fd, "  args \t a   b\t\n", "3[args][a][b]\n");
    ASK(fd, "args a b\r\n", "3[args][a][b]\n");
    ASK(fd, "\n", "");
    ASK(fd, "   \r\n", "");
    /* quotes */
    ASK(fd, "args \"a b\" 'c d'\n", "3[args][a b][c d]\n");
    ASK(fd, "args \"\" ''\n", "3[args][][]\n");
    ASK(fd, "args \"it's\" '\"'\n", "3[args][it's][\"]\n");
    ASK(fd, "args a\"b c\"d'e f'\n", "2[args][ab cde f]\n");
    ASK(fd, "args \"a\\\"b\" \"a\\\\b\" \"a\\tb\" \"a\\qb\"\n", "5[args][a\"b][a\\b][a\tb][aqb]\n");
    ASK(fd, "args \"a\\nb\"\n", "2[args][a\nb]\n");
    ASK(fd, "args 'a\\nb'\n", "2[args][a\\nb]\n");
    /* a backslash outside quotes */
    ASK(fd, "args a\\ b \\\"c \\\\\n", "4[args][a b][\"c][\\]\n");
    ASK(fd, "args a\\\n", "2[args][a\\]\n");
    ASK(fd, "\"args\" x\n", "2[args][x]\n");
    /* the errors */
    ASK(fd, "args \"a b\n", "a quote is not closed\n");
    ASK(fd, "args 'a\n", "a quote is not closed\n");
    ASK(fd, "nosuch a b\n", "unknown command: nosuch (try help)\n");
    ASK(fd, "ARGS\n", "unknown command: ARGS (try help)\n");

    /* exactly as many arguments as there may be, and one more */
    char line[1024];
    int len = snprintf(line, sizeof(line), "zz-silent");
    for (int i = 1; i < NW_CLI_MAX_ARGS; ++i)
        len += snprintf(line + len, sizeof(line) - len, " %d", i);
    snprintf(line + len, sizeof(line) - len, "\n");
    ASK(fd, line, "");
    snprintf(line + len, sizeof(line) - len, " more\n");
    ASK(fd, line, "too many arguments\n");

    /* several lines at once, and one line in pieces */
    ASK(fd, "args 1\nargs 2\r\nthree\n", "2[args][1]\n2[args][2]\none\ntwo\nthree\n");
    ASK(fd, "ar", "");
    ASK(fd, "gs \"a", "");
    ASK(fd, " b\"\n", "2[args][a b]\n");

    /* a long answer */
    CHECK_EQ(send(fd, "big\n", 4, 0), 4);
    CHECK_EQ(answer(fd, reply, sizeof(reply)), 5000);
    CHECK(reply[0] == 'x' && reply[4998] == 'x' && reply[4999] == '\n');

    /* a telnet client. ctrl-c is IAC IP, IAC DO TIMING-MARK: the mark is
     * what it waits for, and it gets it at once, without a line */
    ASK_N(fd, "\xff\xf4\xff\xfd\x06", 5, "\xff\xfb\x06");
    ASK(fd, "args a\n", "2[args][a]\n");
    /* in pieces */
    ASK_N(fd, "\xff", 1, "");
    ASK_N(fd, "\xfd", 1, "");
    ASK_N(fd, "\x06" "args b\n", 8, "\xff\xfb\x06" "2[args][b]\n");
    /* the options it offers or asks for are turned down, what it turns
     * down itself needs no answer, and what it sends about an option (a
     * subnegotiation) is passed over */
    ASK_N(fd, "\xff\xfb\x1f" "\xff\xfd\x01" "\xff\xfc\x18" "\xff\xfe\x03", 12, "\xff\xfe\x1f" "\xff\xfc\x01");
    ASK_N(fd, "\xff\xfa\x1f\x00\x50\x00\x18\xff\xf0" "args c\r\n", 17, "2[args][c]\n");
    /* inside a line they are taken out */
    ASK_N(fd, "args \xff\xf4" "d\xff\xfd\x06 e\xff\xfa\x1f\x00\xff\xf0" "f\xff\n", 22, "3[args][d][ef]\n");
    /* a doubled 255 is the byte itself, in a line and in front of one */
    ASK_N(fd, "args a\xff\xff" "b\n", 10, "2[args][a\xff" "b]\n");
    ASK_N(fd, "\xff\xff" "x\n", 4, "unknown command: \xff" "x (try help)\n");

    /* an answer that comes later: the id leads back to the session */
    ASK(fd, "later\n", "");
    nw_ses *ses = nw_svr_get(cli->raw_svr, later_id);
    CHECK(ses != NULL);
    nw_cli_printf(ses, "here %d\n", 7);
    CHECK_EQ(answer(fd, reply, sizeof(reply)), 7);
    CHECK(strcmp(reply, "here 7\n") == 0);

    /* a command of the program in the place of help, with its text */
    CHECK_EQ(nw_cli_add_cmd(cli, "help", "mine", on_my_help), 0);
    ASK(fd, "help\n", "my help\n");
    CHECK_EQ(cli->raw_svr->ses_count, 1);

    /* quit: what was sent before it still arrives, then the connection is
     * closed, and a line after it is not run */
    CHECK_EQ(send(fd, "three\nquit\nargs x\n", 18, 0), 18);
    answer(fd, reply, sizeof(reply));
    CHECK(strcmp(reply, "one\ntwo\nthree\n") == 0);
    CHECK_EQ(answer(fd, reply, sizeof(reply)), -1);
    close(fd);
    ut_run_for(0.02);
    CHECK_EQ(cli->raw_svr->ses_count, 0);

    /* a line that is longer than a line may be: closed, and reported */
    fd = connect_tcp(port);
    char longline[600];
    memset(longline, 'a', sizeof(longline));
    CHECK_EQ(error_count, 0);
    CHECK_EQ(send(fd, longline, sizeof(longline), 0), (ssize_t)sizeof(longline));
    CHECK_EQ(answer(fd, reply, sizeof(reply)), -1);
    CHECK_EQ(error_count, 1);
    close(fd);

    /* a unix socket */
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", strchr(unix_addr, '@') + 1);
    CHECK_EQ(connect(fd, (struct sockaddr *)&un, sizeof(un)), 0);
    ASK(fd, "args over unix\n", "3[args][over][unix]\n");
    close(fd);

    /* a datagram is a line, the answer goes to who sent it, and quit has
     * nothing to close */
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    in.sin_port = htons(ut_svr_port(cli->raw_svr, 2));
    CHECK_EQ(connect(fd, (struct sockaddr *)&in, sizeof(in)), 0);
    ASK(fd, "args by udp\n", "3[args][by][udp]\n");
    ASK(fd, "quit\n", "");
    ASK(fd, "args still here\n", "3[args][still][here]\n");
    close(fd);

    /* stop: a new connection is not served any more, the one that was
     * open is. then release with both there */
    fd = connect_tcp(port);
    ASK(fd, "args open\n", "2[args][open]\n");
    CHECK_EQ(nw_cli_stop(cli), 0);
    int fd2 = connect_tcp(port);
    ASK(fd2, "args new\n", "");
    ASK(fd, "args on\n", "2[args][on]\n");
    CHECK_EQ(cli->raw_svr->ses_count, 1);
    close(fd2);
    nw_cli_release(cli);
    close(fd);

    nw_loop_release();
    return 0;
}
