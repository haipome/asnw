all:
	gcc echo_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o echo_server
	gcc ping_clt.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o ping_clt
	gcc listener_worker.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o listener_worker
	gcc http_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o http_server
	gcc ws_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o ws_server
	gcc hub_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o hub_server
	gcc req_get.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o req_get
	gcc tcp_proxy.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o tcp_proxy
	gcc reuse_port_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o reuse_port_server
	gcc cli_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o cli_server
	gcc exe_server.c -I ../asnw/ -L ../asnw/ -lasnw -lev -lpthread -std=gnu11 -g -o exe_server

clean:
	rm -rf echo_server ping_clt listener_worker http_server ws_server hub_server req_get tcp_proxy reuse_port_server cli_server exe_server
