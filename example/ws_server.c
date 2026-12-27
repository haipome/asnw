/*
 * Example: a websocket server, a chat room.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "nw_ws_svr.h"

/*
 * every text message is sent to everybody who is connected.
 *
 * try it with:
 *   ./ws_server 'tcp@127.0.0.1:8081'
 * and in the console of two browser tabs:
 *   ws = new WebSocket("ws://127.0.0.1:8081/room?name=alice");
 *   ws.onmessage = e => console.log(e.data);
 *   ws.send("hello");
 *
 * with a number in front of the addresses it runs on that many threads:
 *   ./ws_server 4 'tcp@127.0.0.1:8081'
 * the code is the same either way: it keeps nothing but per connection
 * data, and a broadcast reaches the connections of every thread.
 */

struct user {
    char name[32];
};

static void *on_privdata_alloc(void *svr)
{
    return calloc(1, sizeof(struct user));
}

static void on_privdata_free(void *svr, void *privdata)
{
    free(privdata);
}

/* key=... in a query string, the whole key at the start or after a '&':
 * its value is copied to value, cut to size. false if there is none */
static bool query_value(const char *query, const char *key, char *value, size_t size)
{
    size_t key_len = strlen(key);
    const char *p = query;
    while (p != NULL) {
        if (strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            const char *v = p + key_len + 1;
            snprintf(value, size, "%.*s", (int)strcspn(v, "&"), v);
            return true;
        }
        /* on to the next key */
        p = strchr(p, '&');
        if (p != NULL)
            p++;
    }
    return false;
}

/* a name goes into the text everybody gets: letters, digits and the like,
 * nothing that is not ascii, nothing that breaks a line */
static bool name_ok(const char *name)
{
    if (name[0] == '\0')
        return false;
    for (const char *p = name; *p; ++p) {
        if (*p < 0x20 || *p > 0x7e)
            return false;
    }
    return true;
}

/* the request is only valid here: take the name out of the query string
 * and keep it in the connection's own data */
static int on_upgrade(nw_ses *ses, nw_http_request *req)
{
    struct user *user = nw_ws_privdata(ses);
    if (!query_value(req->query, "name", user->name, sizeof(user->name))) {
        snprintf(user->name, sizeof(user->name), "anonymous");
    }
    if (!name_ok(user->name)) {
        return -1;
    }
    printf("upgrade: %s %s from %s as %s\n", req->method, req->path, nw_sock_human_addr(&ses->peer_addr), user->name);
    return 0;
}

static void on_open(nw_ses *ses)
{
    struct user *user = nw_ws_privdata(ses);
    char text[128];
    snprintf(text, sizeof(text), "* %s joined", user->name);
    nw_ws_broadcast_text(nw_ws_svr_of(ses), text);
}

/* RFC 3629: no overlong form, no surrogate, nothing beyond U+10FFFF */
static bool utf8_valid(const unsigned char *s, size_t len)
{
    static const uint32_t smallest[] = { 0, 0x80, 0x800, 0x10000 };
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        size_t more;
        uint32_t cp;
        if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xe0) == 0xc0) {
            more = 1;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            more = 2;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            more = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (len - i <= more)
            return false;
        for (size_t k = 1; k <= more; ++k) {
            if ((s[i + k] & 0xc0) != 0x80)
                return false;
            cp = cp << 6 | (s[i + k] & 0x3f);
        }
        if (cp < smallest[more] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
        i += more + 1;
    }
    return true;
}

/* at most max bytes of valid UTF-8, cut before a character, never in it */
static size_t utf8_cut(const unsigned char *s, size_t len, size_t max)
{
    if (len <= max)
        return len;
    while (max > 0 && (s[max] & 0xc0) == 0x80)
        max--;
    return max;
}

/* the text goes to every browser in the room, and a browser drops the
 * connection on text that is not UTF-8: so what is not is refused here
 * (nw_ws_svr leaves that check to the application), and a long one is cut
 * between two characters */
static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    struct user *user = nw_ws_privdata(ses);
    if (binary) {
        nw_ws_close(ses, NW_WS_CLOSE_UNSUPPORTED, "text only");
        return;
    }
    if (!utf8_valid(data, size)) {
        nw_ws_close(ses, NW_WS_CLOSE_INVALID_DATA, "not utf-8");
        return;
    }
    char text[1024];
    int prefix = snprintf(text, sizeof(text), "%s: ", user->name);
    size_t len = utf8_cut(data, size, sizeof(text) - 1 - prefix);
    memcpy(text + prefix, data, len);
    text[prefix + len] = '\0';
    nw_ws_broadcast_text(nw_ws_svr_of(ses), text);
    printf("%s\n", text);
}

/* the connection that is closing is already out of the server, so the
 * broadcast reaches everybody else */
static void on_close(nw_ses *ses)
{
    struct user *user = nw_ws_privdata(ses);
    char text[128];
    snprintf(text, sizeof(text), "* %s left", user->name);
    nw_ws_broadcast_text(nw_ws_svr_of(ses), text);
    printf("close: %s, code %d\n", user->name, nw_ws_close_code(ses));
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

int main(int argc, char *argv[])
{
    uint32_t thread_count = 0;
    if (argc >= 2 && strspn(argv[1], "0123456789") == strlen(argv[1])) {
        thread_count = atoi(argv[1]);
        argc--;
        argv++;
    }
    if (argc < 2) {
        printf("usage: %s [threads] bind...\n", argv[0]);
        exit(0);
    }

    int bind_count = argc - 1;
    nw_svr_bind *binds = calloc(bind_count, sizeof(nw_svr_bind));
    if (binds == NULL) {
        printf("malloc fail\n");
        exit(1);
    }
    for (int i = 0; i < bind_count; ++i) {
        int ret = nw_sock_addr_parse(argv[i + 1], &binds[i].addr, &binds[i].sock_type);
        if (ret < 0) {
            printf("parse bind: %s fail: %d\n", argv[i + 1], ret);
            exit(1);
        }
    }

    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.thread_count = thread_count;
    cfg.bind_count = bind_count;
    cfg.binds = binds;
    cfg.buf_limit = 16;
    cfg.idle_timeout = 60;
    cfg.ping_interval = 20;

    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_upgrade = on_upgrade;
    type.on_open = on_open;
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    type.on_privdata_alloc = on_privdata_alloc;
    type.on_privdata_free = on_privdata_free;

    nw_ws_svr *svr = nw_ws_svr_create(&cfg, &type, NULL);
    if (svr == NULL) {
        printf("nw_ws_svr_create fail\n");
        exit(1);
    }
    if (nw_ws_svr_start(svr) < 0) {
        printf("nw_ws_svr_start fail\n");
        exit(1);
    }

    printf("websocket server start\n");
    nw_loop_run();
    printf("websocket server stop\n");

    return 0;
}
