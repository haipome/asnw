/*
 * Description: a command line to talk to a running server (telnet, nc)
 *     History: yang@haipo.me, 2026/12/01, create
 */

# include <stdio.h>
# include <stdlib.h>
# include <stdarg.h>
# include <string.h>
# include <ctype.h>

# include "nw_cli.h"

/* kept sorted by name: help lists them in order, and a lookup is a
 * binary search */
struct nw_cli_cmd {
    char *name;
    char *help;
    nw_cli_callback callback;
};

/* telnet, RFC 854. a telnet client puts commands of its own between
 * what is typed: when it connects to some ports, and for ctrl-c */
# define TELNET_IAC  255
# define TELNET_DONT 254
# define TELNET_DO   253
# define TELNET_WONT 252
# define TELNET_WILL 251
# define TELNET_SB   250
# define TELNET_SE   240
# define TELNET_TIMING_MARK 6

/* the size of the telnet command that s starts with, 0 if it is not all
 * there yet */
static size_t telnet_cmd_size(const unsigned char *s, size_t max)
{
    if (max < 2)
        return 0;
    if (s[1] >= TELNET_WILL && s[1] <= TELNET_DONT)
        return max >= 3 ? 3 : 0;
    if (s[1] != TELNET_SB)
        return 2;
    for (size_t i = 3; i < max; ++i) {
        if (s[i - 1] == TELNET_IAC && s[i] == TELNET_SE)
            return i + 1;
    }
    return 0;
}

static bool is_telnet_cmd(const unsigned char *s, size_t max)
{
    /* a doubled one is the byte 255 itself */
    return s[0] == TELNET_IAC && !(max >= 2 && s[1] == TELNET_IAC);
}

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    /* a telnet command in front of a line is a message of its own: it is
     * answered when it comes, not when the line after it is complete */
    if (is_telnet_cmd(data, max))
        return telnet_cmd_size(data, max);
    char *end = memchr(data, '\n', max);
    return end ? end - (char *)data + 1 : 0;
}

/* no option is taken up, which is what a client is told. the one that
 * needs an answer is the timing mark it asks for after ctrl-c: until it
 * has that, it shows nothing of what is sent to it */
static void on_telnet_cmd(nw_ses *ses, const unsigned char *s, size_t size)
{
    if (size != 3)
        return;
    unsigned char answer[3] = { TELNET_IAC, 0, s[2] };
    if (s[1] == TELNET_DO)
        answer[1] = s[2] == TELNET_TIMING_MARK ? TELNET_WILL : TELNET_WONT;
    else if (s[1] == TELNET_WILL)
        answer[1] = TELNET_DONT;
    else
        return;
    nw_ses_send(ses, answer, sizeof(answer));
}

/* take the telnet commands out of a line. return the size that is left */
static size_t strip_telnet(unsigned char *s, size_t size)
{
    size_t r = 0, w = 0;
    while (r < size) {
        if (s[r] != TELNET_IAC) {
            s[w++] = s[r++];
        } else if (!is_telnet_cmd(s + r, size - r)) {
            s[w++] = TELNET_IAC;
            r += 2;
        } else {
            size_t n = telnet_cmd_size(s + r, size - r);
            r = n ? r + n : size;
        }
    }
    return w;
}

/* split a line into arguments, where it lies: an argument never gets
 * longer than what was typed for it, and the blank after it (or the end
 * of the line, line[size], which must be writable) becomes its end.
 * return the number of arguments, -1 for a quote that is not closed, -2
 * for more than max */
static int split_args(char *line, size_t size, char *argv[], int max)
{
    char *r = line;
    char *w = line;
    char *end = line + size;
    int argc = 0;
    for (;;) {
        while (r < end && isspace((unsigned char)*r))
            r++;
        if (r == end)
            break;
        if (argc == max)
            return -2;
        argv[argc++] = w;
        char quote = 0;
        while (r < end) {
            char c = *r++;
            if (quote == 0) {
                if (isspace((unsigned char)c))
                    break;
                if (c == '"' || c == '\'')
                    quote = c;
                else if (c == '\\' && r < end)
                    *w++ = *r++;
                else
                    *w++ = c;
            } else if (c == quote) {
                quote = 0;
            } else if (quote == '"' && c == '\\' && r < end) {
                c = *r++;
                if (c == 'n')
                    c = '\n';
                else if (c == 't')
                    c = '\t';
                else if (c == 'r')
                    c = '\r';
                *w++ = c;
            } else {
                *w++ = c;
            }
        }
        if (quote != 0)
            return -1;
        *w++ = '\0';
    }
    argv[argc] = NULL;
    return argc;
}

static struct nw_cli_cmd *find_cmd(nw_cli *cli, const char *name, uint32_t *pos)
{
    uint32_t low = 0;
    uint32_t high = cli->cmd_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        int cmp = strcmp(name, cli->cmds[mid].name);
        if (cmp == 0)
            return &cli->cmds[mid];
        if (cmp < 0)
            high = mid;
        else
            low = mid + 1;
    }
    if (pos)
        *pos = low;
    return NULL;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    if (is_telnet_cmd(data, size)) {
        on_telnet_cmd(ses, data, size);
        return;
    }
    nw_cli *cli = nw_cli_of(ses);
    /* without its \n, which is where the last argument may end */
    size = strip_telnet(data, size - 1);
    char *argv[NW_CLI_MAX_ARGS + 1];
    int argc = split_args(data, size, argv, NW_CLI_MAX_ARGS);
    if (argc == 0)
        return;
    if (argc == -1) {
        nw_cli_printf(ses, "a quote is not closed\n");
        return;
    }
    if (argc == -2) {
        nw_cli_printf(ses, "too many arguments\n");
        return;
    }
    struct nw_cli_cmd *cmd = find_cmd(cli, argv[0], NULL);
    if (cmd == NULL) {
        nw_cli_printf(ses, "unknown command: %s (try help)\n", argv[0]);
        return;
    }
    /* the command may do anything, to this connection and to the list of
     * commands: nothing of either is used after it */
    cmd->callback(ses, argc, argv);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    nw_cli *cli = nw_cli_of(ses);
    if (cli->type.on_error_msg)
        cli->type.on_error_msg(ses, msg);
}

static void on_help(nw_ses *ses, int argc, char *argv[])
{
    nw_cli *cli = nw_cli_of(ses);
    int width = 0;
    for (uint32_t i = 0; i < cli->cmd_count; ++i) {
        int len = strlen(cli->cmds[i].name);
        if (len > width)
            width = len;
    }
    size_t size = 1;
    for (uint32_t i = 0; i < cli->cmd_count; ++i)
        size += width + 2 + (cli->cmds[i].help ? strlen(cli->cmds[i].help) : 0) + 1;
    /* as one piece: a failed send closes the connection, and the next
     * line would be sent to a session that is gone */
    char *text = malloc(size);
    if (text == NULL)
        return;
    size_t used = 0;
    for (uint32_t i = 0; i < cli->cmd_count; ++i) {
        if (cli->cmds[i].help)
            used += snprintf(text + used, size - used, "%-*s  %s\n", width, cli->cmds[i].name, cli->cmds[i].help);
        else
            used += snprintf(text + used, size - used, "%s\n", cli->cmds[i].name);
    }
    nw_ses_send(ses, text, used);
    free(text);
}

static void on_quit(nw_ses *ses, int argc, char *argv[])
{
    /* a datagram has no connection to close */
    if (ses->sock_type != SOCK_DGRAM)
        nw_svr_shutdown(nw_cli_of(ses)->raw_svr, ses);
}

nw_cli *nw_cli_create(nw_cli_cfg *cfg, nw_cli_type *type, void *privdata)
{
    nw_cli *cli = calloc(1, sizeof(nw_cli));
    if (cli == NULL)
        return NULL;
    cli->privdata = privdata;
    if (type)
        cli->type = *type;

    nw_svr_cfg raw_cfg;
    memset(&raw_cfg, 0, sizeof(raw_cfg));
    raw_cfg.bind_count = cfg->bind_count;
    raw_cfg.binds = cfg->binds;
    raw_cfg.max_pkg_size = cfg->max_line_size ? cfg->max_line_size : NW_CLI_DEFAULT_MAX_LINE_SIZE;

    nw_svr_type raw_type;
    memset(&raw_type, 0, sizeof(raw_type));
    raw_type.decode_pkg = decode_pkg;
    raw_type.on_recv_pkg = on_recv_pkg;
    raw_type.on_error_msg = on_error_msg;

    cli->raw_svr = nw_svr_create(&raw_cfg, &raw_type, cli);
    if (cli->raw_svr == NULL) {
        free(cli);
        return NULL;
    }
    if (nw_cli_add_cmd(cli, "help", "list the commands", on_help) < 0 ||
            nw_cli_add_cmd(cli, "quit", "close the connection", on_quit) < 0) {
        nw_cli_release(cli);
        return NULL;
    }

    return cli;
}

int nw_cli_add_cmd(nw_cli *cli, const char *name, const char *help, nw_cli_callback callback)
{
    if (callback == NULL || name[0] == '\0')
        return -1;
    /* a name that a line could not spell would never be found */
    for (const char *s = name; *s; ++s) {
        if (isspace((unsigned char)*s) || *s == '"' || *s == '\'' || *s == '\\')
            return -1;
    }

    char *help_copy = NULL;
    if (help) {
        help_copy = strdup(help);
        if (help_copy == NULL)
            return -1;
    }
    uint32_t pos = 0;
    struct nw_cli_cmd *cmd = find_cmd(cli, name, &pos);
    if (cmd) {
        free(cmd->help);
        cmd->help = help_copy;
        cmd->callback = callback;
        return 0;
    }

    char *name_copy = strdup(name);
    if (name_copy == NULL) {
        free(help_copy);
        return -1;
    }
    if (cli->cmd_count == cli->cmd_size) {
        uint32_t new_size = cli->cmd_size ? cli->cmd_size * 2 : 16;
        struct nw_cli_cmd *cmds = realloc(cli->cmds, new_size * sizeof(struct nw_cli_cmd));
        if (cmds == NULL) {
            free(name_copy);
            free(help_copy);
            return -1;
        }
        cli->cmds = cmds;
        cli->cmd_size = new_size;
    }
    memmove(&cli->cmds[pos + 1], &cli->cmds[pos], (cli->cmd_count - pos) * sizeof(struct nw_cli_cmd));
    cli->cmds[pos].name = name_copy;
    cli->cmds[pos].help = help_copy;
    cli->cmds[pos].callback = callback;
    cli->cmd_count++;
    return 0;
}

int nw_cli_start(nw_cli *cli)
{
    return nw_svr_start(cli->raw_svr);
}

int nw_cli_stop(nw_cli *cli)
{
    return nw_svr_stop(cli->raw_svr);
}

void nw_cli_release(nw_cli *cli)
{
    nw_svr_release(cli->raw_svr);
    for (uint32_t i = 0; i < cli->cmd_count; ++i) {
        free(cli->cmds[i].name);
        free(cli->cmds[i].help);
    }
    free(cli->cmds);
    free(cli);
}

nw_cli *nw_cli_of(nw_ses *ses)
{
    nw_svr *svr = ses->svr;
    return svr->privdata;
}

int nw_cli_printf(nw_ses *ses, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len < 0)
        return -1;
    if ((size_t)len < sizeof(buf))
        return nw_ses_send(ses, buf, len);

    char *text = malloc(len + 1);
    if (text == NULL)
        return -1;
    va_start(ap, fmt);
    vsnprintf(text, len + 1, fmt, ap);
    va_end(ap);
    int ret = nw_ses_send(ses, text, len);
    free(text);
    return ret;
}

