/*
 * Description: a command line to talk to a running server (telnet, nc)
 *     History: yang@haipo.me, 2026/12/01, create
 */

# ifndef _NW_CLI_H_
# define _NW_CLI_H_

# include <stdint.h>

# include "nw_svr.h"

/*
 * nw_cli gives a running program a command line: it listens on an address
 * of its own, a person connects with telnet or nc, types a line, and the
 * command of that name answers. it is for the people who run the program:
 * to look at its state, to change a setting, to close a connection.
 *
 *   $ telnet 127.0.0.1 7000
 *   help
 *   help    list the commands
 *   quit    close the connection
 *   status  connections and messages so far
 *   status
 *   connections: 3, messages: 1024
 *
 * a line is a command name and its arguments, separated by blanks. an
 * argument with blanks in it is put in quotes: "..." (where \" \\ \n \t
 * \r are understood) or '...' (taken as it is); outside quotes a
 * backslash takes the next character as it is. both \n and \r\n end a
 * line.
 *
 * two commands exist from the start: help lists all of them, quit closes
 * the connection. a command of yours with the same name replaces them.
 *
 * everything runs on the loop of the thread that created the nw_cli, the
 * commands too: they can use whatever lives on that thread, without a
 * lock, and must not block.
 *
 * a command may answer later, when it has what it was asked for. in a
 * program on a nw_hub that is the rule: the command line is on the hub
 * thread and the connections are on the workers, so a command asks them
 * with nw_hub_run and answers in its on_finish (example/hub_server.c).
 * release the hub before the nw_cli then: nw_hub_release still calls the
 * on_finish of what was asked.
 * one thing to know then: a connection is closed when its peer has
 * finished sending, so `echo stat | nc -q1 ...` is gone before a later
 * answer comes. a script keeps it open for a moment:
 * `(echo stat; sleep 1) | nc -q0 ...`. a person at a telnet is there
 * anyway.
 *
 * THERE IS NO PASSWORD. whoever can connect can run every command: listen
 * on 127.0.0.1 or on a unix socket, never on an address that others
 * reach.
 */

/* the most arguments of a line, the command name included */
# define NW_CLI_MAX_ARGS 64
# define NW_CLI_DEFAULT_MAX_LINE_SIZE 4096

typedef struct nw_cli_cfg {
    /* the addresses to listen on, see nw_svr_cfg. stream ones for a
     * person (tcp@127.0.0.1:7000, stream@/run/app.cli); a datagram one
     * takes one command per datagram and answers its sender */
    uint32_t bind_count;
    nw_svr_bind *binds;
    /* max bytes of a line. 0 for the default, 4096. a connection that
     * sends a longer one is closed */
    uint32_t max_line_size;
} nw_cli_cfg;

typedef struct nw_cli_type {
    /* optional, see nw_svr_type */
    void (*on_error_msg)(nw_ses *ses, const char *msg);
} nw_cli_type;

/* a command. argv[0] is its name, argv[1] .. argv[argc - 1] the arguments
 * and argv[argc] is NULL, as for main. the arguments are only valid
 * during the call.
 *
 * answer with nw_cli_printf, as often as needed, or not at all. to answer
 * later, keep ses->id, not ses: nw_svr_get(nw_cli_of(ses)->raw_svr, id)
 * gives the session back if the connection is still there */
typedef void (*nw_cli_callback)(nw_ses *ses, int argc, char *argv[]);

typedef struct nw_cli {
    /* the server underneath: for ses_count, the iterator, nw_svr_get */
    nw_svr *raw_svr;
    /* the privdata given to nw_cli_create */
    void *privdata;
    /* the rest is private */
    nw_cli_type type;
    struct nw_cli_cmd *cmds;
    uint32_t cmd_count;
    uint32_t cmd_size;
} nw_cli;

/* create a command line. cfg is copied, type may be NULL. return NULL if
 * the nw_svr underneath can't be created (see nw_svr_create) */
nw_cli *nw_cli_create(nw_cli_cfg *cfg, nw_cli_type *type, void *privdata);

/* add a command, or replace the one of that name. help is one line that
 * says what it does, for the list of the help command; it may be NULL.
 * name and help are copied. commands can be added at any time.
 * return 0, or -1 if the name is empty or has a blank or a quote in it,
 * if callback is NULL, or out of memory */
int nw_cli_add_cmd(nw_cli *cli, const char *name, const char *help, nw_cli_callback callback);

/* bind and start accepting. return 0 or -1, see nw_svr_start */
int nw_cli_start(nw_cli *cli);

/* stop accepting new connections. existing ones are served on */
int nw_cli_stop(nw_cli *cli);

/* close every connection and free everything. don't call it from a
 * command */
void nw_cli_release(nw_cli *cli);

/* the command line a session belongs to, for use in a command */
nw_cli *nw_cli_of(nw_ses *ses);

/* send formatted text to the one who typed the command. nothing is added:
 * end a line with \n yourself. nw_ses_send does the same for bytes that
 * are ready. return as nw_ses_send: 0, or -1 if it could not be sent, and
 * then don't use ses any more */
int nw_cli_printf(nw_ses *ses, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

# endif

