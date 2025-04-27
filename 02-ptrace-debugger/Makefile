CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -m32 -fPIE -g
LDFLAGS ?= -m32 -pie

.PHONY: all run clean

all: dbg target

dbg: dbg.c
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@

target: examples/target.c
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@

run: all
	./dbg ./target

clean:
	rm -f dbg target
