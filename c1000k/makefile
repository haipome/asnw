all:
	gcc server.c -I ../base/ -L ../base/ -lasnw -lev -lpthread -std=gnu99 -Wall -g -o server
	gcc client.c -I ../base/ -L ../base/ -lasnw -lev -lpthread -std=gnu99 -Wall -g -o client

clean:
	rm server client
