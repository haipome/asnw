all:
	gcc server.c -I ../core/ -L ../core/ -lasnw -lev -lpthread -std=gnu99 -Wall -g -o server
	gcc client.c -I ../core/ -L ../core/ -lasnw -lev -lpthread -std=gnu99 -Wall -g -o client

clean:
	rm server client
