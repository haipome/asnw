SOURCE  := $(wildcard *.c)
OBJS    := $(patsubst %.c, %.o, $(SOURCE))
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP
INCS    := -I ../base $(shell pkg-config --cflags libcurl 2>/dev/null)

.PHONY : all clean

TARGET  := libnwhttp.a

all : $(TARGET)

clean :
	rm -rf *.d *.o $(TARGET)

$(TARGET) : $(OBJS)
	rm -f $@
	ar -rs $@ $^
.c.o :
	$(CC) $(CFLAGS) -c -o $@ $< $(INCS)

-include $(OBJS:.o=.d)
