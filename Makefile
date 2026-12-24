# Development build for asnw. The per-directory makefiles still work on
# their own; this one adds out-of-tree builds, sanitizer variants and tests.
#
#   make                  library + http + rpc + examples + unit tests (debug)
#   make clients          the library and every client (libas_*.a), whose
#                         client libraries must all be installed
#   make as_redis         the library and one client: as_pgsql, as_mysql,
#                         as_http_clt, as_ws_clt, as_redis or as_kafka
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

CFLAGS_COMMON  := -std=gnu11 -g -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -MMD -MP -Iasnw -Ihttp -Irpc -Iclients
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
LDFLAGS := $(LDFLAGS_$(VARIANT))
LDLIBS  := -lev -lpthread -lz

LIB_SRC := $(wildcard asnw/*.c)
LIB_OBJ := $(patsubst %.c,$(B)/%.o,$(LIB_SRC))
LIB     := $(B)/libasnw.a

# HTTP and WebSocket, on top of the library, which uses nothing of it
HTTP_SRC := $(wildcard http/*.c)
HTTP_OBJ := $(patsubst %.c,$(B)/%.o,$(HTTP_SRC))
HTTP_LIB := $(B)/libnwhttp.a

RPC_SRC := rpc/ut_rpc.c rpc/ut_crc32.c rpc/ut_rpc_clt.c rpc/ut_rpc_svr.c
RPC_OBJ := $(patsubst %.c,$(B)/%.o,$(RPC_SRC))
RPC_LIB := $(B)/librpc.a

# the clients of other services, a library each, as each needs a client
# library of its own: libas_pgsql.a needs libpq
PGSQL_CFLAGS := $(shell pkg-config --cflags libpq 2>/dev/null || echo -I/usr/include/postgresql)
PGSQL_LIB  := $(B)/libas_pgsql.a
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)
MYSQL_LIB  := $(B)/libas_mysql.a
HTTP_CLT_CFLAGS := $(shell pkg-config --cflags libcurl 2>/dev/null)
HTTP_CLT_LIB := $(B)/libas_http_clt.a
# as_ws_clt needs nothing more than asnw and zlib
WS_CLT_LIB := $(B)/libas_ws_clt.a
REDIS_LIB := $(B)/libas_redis.a
KAFKA_LIB := $(B)/libas_kafka.a
CLIENT_LIBS := $(PGSQL_LIB) $(MYSQL_LIB) $(HTTP_CLT_LIB) $(WS_CLT_LIB) $(REDIS_LIB) $(KAFKA_LIB)

EXAMPLE_SRC := $(wildcard example/*.c) $(wildcard c1000k/*.c)
EXAMPLES    := $(patsubst %.c,$(B)/%,$(EXAMPLE_SRC))

UT_SRC := $(wildcard unittest/*.c)
UT_BIN := $(patsubst %.c,$(B)/%,$(UT_SRC))

.PHONY: all lib examples tests check check-asan check-tsan check-valgrind coverage lint clean check-shrink
.PHONY: clients as_pgsql as_mysql as_http_clt as_ws_clt as_redis as_kafka
.SECONDARY:

all: lib examples tests
lib: $(LIB) $(HTTP_LIB) $(RPC_LIB)
# a client, with the library it is used with: what a program that links it
# needs, and no client library it does not use
clients: $(LIB) $(CLIENT_LIBS)
as_pgsql: $(LIB) $(PGSQL_LIB)
as_mysql: $(LIB) $(MYSQL_LIB)
as_http_clt: $(LIB) $(HTTP_CLT_LIB)
as_ws_clt: $(LIB) $(WS_CLT_LIB)
as_redis: $(LIB) $(REDIS_LIB)
as_kafka: $(LIB) $(KAFKA_LIB)
examples: $(EXAMPLES)
tests: $(UT_BIN) $(B)/unittest/clock_jump.so $(B)/unittest/clock_boundary.so

$(B)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(LIB): $(LIB_OBJ)
	rm -f $@
	ar rcs $@ $^

$(HTTP_LIB): $(HTTP_OBJ)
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

$(HTTP_CLT_LIB): $(B)/clients/as_http_clt.o
	rm -f $@
	ar rcs $@ $^

$(WS_CLT_LIB): $(B)/clients/as_ws_clt.o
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
HTTP_CLT_USERS := $(B)/unittest/t_http_clt
$(B)/clients/as_http_clt.o $(patsubst %,%.o,$(HTTP_CLT_USERS)): CFLAGS += $(HTTP_CLT_CFLAGS)
$(HTTP_CLT_USERS): $(HTTP_CLT_LIB)
$(HTTP_CLT_USERS): LDLIBS := $(HTTP_CLT_LIB) $(LIB) -lcurl $(LDLIBS)
WS_CLT_USERS := $(B)/unittest/t_ws_clt
$(WS_CLT_USERS): $(WS_CLT_LIB)
$(WS_CLT_USERS): LDLIBS := $(WS_CLT_LIB) $(LIB) $(LDLIBS)
REDIS_USERS := $(B)/unittest/t_redis
$(REDIS_USERS): $(REDIS_LIB)
$(REDIS_USERS): LDLIBS := $(REDIS_LIB) $(LIB) -lhiredis $(LDLIBS)
KAFKA_USERS := $(B)/unittest/t_kafka $(B)/unittest/t_kafka_consumer $(B)/unittest/t_kafka_broadcast
$(KAFKA_USERS): $(KAFKA_LIB)
$(KAFKA_USERS): LDLIBS := $(KAFKA_LIB) $(LIB) -lrdkafka $(LDLIBS)
# both: from Kafka to PostgreSQL
$(B)/example/kafka_pgsql.o: CFLAGS += $(PGSQL_CFLAGS)
$(B)/example/kafka_pgsql: $(KAFKA_LIB) $(PGSQL_LIB)
$(B)/example/kafka_pgsql: LDLIBS := $(KAFKA_LIB) $(PGSQL_LIB) $(LIB) -lrdkafka -lpq $(LDLIBS)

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
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Iasnw -fsyntax-only $(LIB_SRC) $(HTTP_SRC)
	cppcheck --quiet --enable=warning,performance --std=c11 --inline-suppr asnw http rpc

clean:
	rm -rf build

-include $(shell find build -name '*.d' 2>/dev/null)
