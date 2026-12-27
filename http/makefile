# A library for each thing that http/ needs, so that a program is built
# without those it does not use:
#   make            libnwhttp.a, the HTTP server, needs nothing more
#   make ws         libnwws.a, WebSocket, needs zlib; links -lnwhttp too
#   make httpclt    libnwhttpclt.a, the HTTP client, needs libcurl
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP
INCS    := -I ../base $(shell pkg-config --cflags libcurl 2>/dev/null)

.PHONY : all ws httpclt clean

HTTP    := libnwhttp.a
WS      := libnwws.a
HTTPCLT := libnwhttpclt.a

all : $(HTTP)

ws : $(HTTP) $(WS)

httpclt : $(HTTPCLT)

clean :
	rm -rf *.d *.o $(HTTP) $(WS) $(HTTPCLT)

$(HTTP) : nw_http.o nw_http_svr.o
	rm -f $@
	ar -rs $@ $^

$(WS) : nw_ws_svr.o nw_ws_clt.o
	rm -f $@
	ar -rs $@ $^

$(HTTPCLT) : nw_http_clt.o
	rm -f $@
	ar -rs $@ $^

.c.o :
	$(CC) $(CFLAGS) -c -o $@ $< $(INCS)

-include $(wildcard *.d)
