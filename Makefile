# Development build for asnw. The per-directory makefiles still work on
# their own; this one adds out-of-tree builds, sanitizer variants and tests.
#
#   make                  everything: libraries, examples, unit tests (debug)
#   make lib              what needs libev only: the library, the HTTP server
#                         and rpc
#   make ws               the library and WebSocket, needs zlib
#   make httpclt          the library and the HTTP client, needs libcurl
#   make clients          the library and every client (libas_*.a), whose
#                         client libraries must all be installed
#   make as_redis         the library and one client: as_pgsql, as_mysql,
#                         as_redis or as_kafka
#   make check            run unit tests (debug build)
#   make check-asan       same under AddressSanitizer + UBSan, plus the
#                         reproducers for open bugs (unittest/kb_*.c), if any
#   make check-tsan       unit tests under ThreadSanitizer
#   make check-valgrind   unit tests under valgrind memcheck
#   make check-shrink     unit tests under AddressSanitizer, with servers
#                         that give their free bufs and sessions back every
#                         millisecond, all of them, instead of once a minute
#   make coverage         run the tests in a coverage build, print line
#                         coverage per source file
#   make lint             gcc -Wextra and cppcheck over the library
#   make VARIANT=release  optimized build in build/release
#   make clean
#
# One test only:  make check-asan T=t_echo

VARIANT ?= debug
CC      ?= gcc
B       := build/$(VARIANT)

CFLAGS_COMMON  := -std=gnu11 -g -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -MMD -MP -Ibase -Ihttp -Irpc -Iclients
CFLAGS_debug   := -O0
CFLAGS_release := -O2
CFLAGS_asan    := -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
CFLAGS_tsan    := -O1 -fno-omit-frame-pointer -fsanitize=thread
CFLAGS_cov     := -O0 --coverage
# what a server does once a minute, done all the time and without a floor:
# memory that is given back and still used somewhere does not stay hidden
CFLAGS_shrink  := $(CFLAGS_asan) -DNW_SVR_SHRINK_INTERVAL=0.001 -DNW_BUF_POOL_MIN_FREE=0 -DNW_CACHE_MIN_FREE=0
LDFLAGS_asan   := -fsanitize=address,undefined
LDFLAGS_tsan   := -fsanitize=thread
LDFLAGS_cov    := --coverage
LDFLAGS_shrink := $(LDFLAGS_asan)

CFLAGS  := $(CFLAGS_COMMON) $(CFLAGS_$(VARIANT))
# for the test of the headers in C++, all else is C
CXXFLAGS := $(patsubst -std=%,-std=c++11,$(CFLAGS))
LDFLAGS := $(LDFLAGS_$(VARIANT))
LDLIBS  := -lev -lpthread

LIB_SRC := $(wildcard base/*.c)
LIB_OBJ := $(patsubst %.c,$(B)/%.o,$(LIB_SRC))
LIB     := $(B)/libasnw.a

# HTTP and WebSocket, a server and a client each, on top of the library,
# which uses nothing of it. a library for each thing they need: the HTTP
# server nothing more, WebSocket zlib (and libnwhttp.a), the HTTP client
# libcurl
HTTP_CFLAGS := $(shell pkg-config --cflags libcurl 2>/dev/null)
HTTP_SRC := $(wildcard http/*.c)
HTTP_LIB := $(B)/libnwhttp.a
WS_LIB   := $(B)/libnwws.a
HTTPCLT_LIB := $(B)/libnwhttpclt.a

RPC_SRC := rpc/rpc_pkg.c rpc/rpc_clt.c rpc/rpc_pool.c rpc/rpc_svr.c
RPC_OBJ := $(patsubst %.c,$(B)/%.o,$(RPC_SRC))
RPC_LIB := $(B)/librpc.a

# the clients of other services, a library each, as each needs a client
# library of its own: libas_pgsql.a needs libpq
PGSQL_CFLAGS := $(shell pkg-config --cflags libpq 2>/dev/null || echo -I/usr/include/postgresql)
PGSQL_LIB  := $(B)/libas_pgsql.a
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)
MYSQL_LIB  := $(B)/libas_mysql.a
REDIS_LIB := $(B)/libas_redis.a
KAFKA_LIB := $(B)/libas_kafka.a
CLIENT_LIBS := $(PGSQL_LIB) $(MYSQL_LIB) $(REDIS_LIB) $(KAFKA_LIB)

EXAMPLE_SRC := $(wildcard example/*.c) $(wildcard c1000k/*.c)
EXAMPLES    := $(patsubst %.c,$(B)/%,$(EXAMPLE_SRC))

UT_SRC := $(wildcard unittest/*.c) $(wildcard unittest/*.cpp)
UT_BIN := $(addprefix $(B)/,$(basename $(UT_SRC)))

.PHONY: all lib examples tests check check-asan check-tsan check-valgrind coverage lint clean check-shrink
.PHONY: ws httpclt clients as_pgsql as_mysql as_redis as_kafka
.SECONDARY:

all: lib ws httpclt examples tests
lib: $(LIB) $(HTTP_LIB) $(RPC_LIB)
ws: $(LIB) $(HTTP_LIB) $(WS_LIB)
httpclt: $(LIB) $(HTTPCLT_LIB)
# a client, with the library it is used with: what a program that links it
# needs, and no client library it does not use
clients: $(LIB) $(CLIENT_LIBS)
as_pgsql: $(LIB) $(PGSQL_LIB)
as_mysql: $(LIB) $(MYSQL_LIB)
as_redis: $(LIB) $(REDIS_LIB)
as_kafka: $(LIB) $(KAFKA_LIB)
examples: $(EXAMPLES)
tests: $(UT_BIN) $(B)/unittest/clock_jump.so $(B)/unittest/clock_boundary.so

$(B)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(B)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(LIB): $(LIB_OBJ)
	rm -f $@
	ar rcs $@ $^

$(HTTP_LIB): $(B)/http/nw_http.o $(B)/http/nw_http_svr.o
	rm -f $@
	ar rcs $@ $^

$(WS_LIB): $(B)/http/nw_ws_svr.o $(B)/http/nw_ws_clt.o
	rm -f $@
	ar rcs $@ $^

$(HTTPCLT_LIB): $(B)/http/nw_http_clt.o
	rm -f $@
	ar rcs $@ $^

$(RPC_LIB): $(RPC_OBJ)
	rm -f $@
	ar rcs $@ $^

$(PGSQL_LIB): $(B)/clients/as_pgsql.o
	rm -f $@
	ar rcs $@ $^

$(MYSQL_LIB): $(B)/clients/as_mysql.o
	rm -f $@
	ar rcs $@ $^

$(REDIS_LIB): $(B)/clients/as_redis.o
	rm -f $@
	ar rcs $@ $^

$(KAFKA_LIB): $(B)/clients/as_kafka.o
	rm -f $@
	ar rcs $@ $^

$(B)/%: $(B)/%.o $(RPC_LIB) $(HTTP_LIB) $(LIB)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/example/shortlink: LDLIBS += -lsqlite3
# what uses as_pgsql: libasnw.a again after it, which it needs
PGSQL_USERS := $(B)/example/pgsql_async $(B)/unittest/t_pgsql
$(B)/clients/as_pgsql.o $(patsubst %,%.o,$(PGSQL_USERS)): CFLAGS += $(PGSQL_CFLAGS)
$(PGSQL_USERS): $(PGSQL_LIB)
$(PGSQL_USERS): LDLIBS := $(PGSQL_LIB) $(LIB) -lpq $(LDLIBS)
MYSQL_USERS := $(B)/unittest/t_mysql
$(B)/clients/as_mysql.o $(patsubst %,%.o,$(MYSQL_USERS)): CFLAGS += $(MYSQL_CFLAGS)
$(MYSQL_USERS): $(MYSQL_LIB)
$(MYSQL_USERS): LDLIBS := $(MYSQL_LIB) $(LIB) -lmariadb $(LDLIBS)
# what uses WebSocket
WS_USERS := $(patsubst %.c,$(B)/%,$(shell grep -l '"nw_ws_' example/*.c unittest/*.c))
$(WS_USERS): $(WS_LIB)
$(WS_USERS): LDLIBS := $(WS_LIB) $(HTTP_LIB) $(LIB) -lz $(LDLIBS)
HTTPCLT_USERS := $(B)/unittest/t_http_clt
$(B)/http/nw_http_clt.o $(patsubst %,%.o,$(HTTPCLT_USERS)): CFLAGS += $(HTTP_CFLAGS)
$(HTTPCLT_USERS): $(HTTPCLT_LIB)
$(HTTPCLT_USERS): LDLIBS := $(HTTPCLT_LIB) $(LIB) -lcurl $(LDLIBS)
REDIS_USERS := $(B)/unittest/t_redis
$(REDIS_USERS): $(REDIS_LIB)
$(REDIS_USERS): LDLIBS := $(REDIS_LIB) $(LIB) -lhiredis $(LDLIBS)
KAFKA_USERS := $(B)/unittest/t_kafka $(B)/unittest/t_kafka_consumer $(B)/unittest/t_kafka_broadcast \
	$(B)/unittest/t_kafka_pause
$(KAFKA_USERS): $(KAFKA_LIB)
$(KAFKA_USERS): LDLIBS := $(KAFKA_LIB) $(LIB) -lrdkafka $(LDLIBS)
# both: from Kafka to PostgreSQL
$(B)/example/kafka_pgsql.o: CFLAGS += $(PGSQL_CFLAGS)
$(B)/example/kafka_pgsql: $(KAFKA_LIB) $(PGSQL_LIB)
$(B)/example/kafka_pgsql: LDLIBS := $(KAFKA_LIB) $(PGSQL_LIB) $(LIB) -lrdkafka -lpq $(LDLIBS)
# every header, and so every library
$(B)/unittest/t_cpp.o: CXXFLAGS += $(PGSQL_CFLAGS) $(MYSQL_CFLAGS) $(HTTP_CFLAGS)
$(B)/unittest/t_cpp: $(CLIENT_LIBS) $(WS_LIB) $(HTTPCLT_LIB)
$(B)/unittest/t_cpp: LDLIBS := $(CLIENT_LIBS) $(WS_LIB) $(HTTPCLT_LIB) $(HTTP_LIB) $(LIB) \
	-lpq -lmariadb -lhiredis -lrdkafka -lcurl -lz $(LDLIBS) -lstdc++

# the memcached and redis_list examples run on jemalloc, but not under a
# sanitizer, which brings its own malloc
ifeq ($(filter asan tsan shrink,$(VARIANT)),)
$(B)/example/memcached: LDLIBS += -ljemalloc
$(B)/example/redis_list: LDLIBS += -ljemalloc
endif

# a preload library for t_clock_jump, built without the flags of the
# variant: it is loaded into the test, not linked with it
$(B)/unittest/clock_jump.so: unittest/preload/clock_jump.c
	@mkdir -p $(dir $@)
	$(CC) -shared -fPIC -O1 -o $@ $< -ldl
# and for t_log_rotate
$(B)/unittest/clock_boundary.so: unittest/preload/clock_boundary.c
	@mkdir -p $(dir $@)
	$(CC) -shared -fPIC -O1 -o $@ $< -ldl

check: tests
	@unittest/run.sh $(B) $(VARIANT) $(T)

check-asan:
	@$(MAKE) --no-print-directory VARIANT=asan check

check-tsan:
	@$(MAKE) --no-print-directory VARIANT=tsan check

check-valgrind: tests
	@unittest/run.sh $(B) valgrind $(T)

check-shrink:
	@$(MAKE) --no-print-directory VARIANT=shrink check

coverage:
	@find build/cov -name '*.gcda' -delete 2>/dev/null || true
	@$(MAKE) --no-print-directory VARIANT=cov check
	@unittest/coverage.sh build/cov

lint:
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Ibase $(HTTP_CFLAGS) -fsyntax-only $(LIB_SRC) $(HTTP_SRC)
	cppcheck --quiet --enable=warning,performance --std=c11 --inline-suppr base http rpc

clean:
	rm -rf build

-include $(shell find build -name '*.d' 2>/dev/null)
