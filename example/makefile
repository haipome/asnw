all:
	gcc echo_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o echo_server
	gcc ping_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o ping_clt
	gcc listener_worker.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o listener_worker
	gcc http_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o http_server
	gcc ws_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o ws_server
	gcc hub_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o hub_server
	gcc req_get.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o req_get
	gcc tcp_proxy.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o tcp_proxy
	gcc reuse_port_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o reuse_port_server
	gcc cli_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o cli_server
	gcc exe_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o exe_server
	gcc push_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o push_server
	gcc rpc_server.c ../rpc/ut_rpc_svr.c ../rpc/ut_rpc.c ../rpc/ut_crc32.c -I ../asnw/ -I ../rpc/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o rpc_server
	gcc rpc_clt.c ../rpc/ut_rpc_clt.c ../rpc/ut_rpc.c ../rpc/ut_crc32.c -I ../asnw/ -I ../rpc/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o rpc_clt
	gcc state.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o state
	gcc timer.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o timer
	gcc tcp_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o tcp_clt
	gcc udp_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o udp_clt
	gcc unix_dgram_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o unix_dgram_clt
	gcc unix_fd_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o unix_fd_clt
	gcc unix_seqpacket_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o unix_seqpacket_clt
	gcc unix_stream_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -std=gnu11 -g -o unix_stream_clt
	gcc memcached.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -ljemalloc -std=gnu11 -g -o memcached
	gcc redis_list.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -ljemalloc -std=gnu11 -g -o redis_list
	gcc shortlink.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -lz -lsqlite3 -std=gnu11 -g -o shortlink
	gcc pgsql_async.c ../clients/ut_pgsql.c -I ../asnw/ -I ../clients/ -I /usr/include/postgresql -L ../asnw/ -lasnw -lev -lpthread -lz -lpq -std=gnu11 -g -o pgsql_async

clean:
	rm -rf echo_server ping_clt listener_worker http_server ws_server hub_server req_get tcp_proxy reuse_port_server cli_server exe_server push_server rpc_server rpc_clt state timer tcp_clt udp_clt unix_dgram_clt unix_fd_clt unix_seqpacket_clt unix_stream_clt memcached redis_list shortlink pgsql_async
