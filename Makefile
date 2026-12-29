CC ?= gcc
CFLAGS ?= -std=gnu11 -O0 -g -Wall -Wextra

all: mkfs validator journal

mkfs: provided/mkfs.c
	$(CC) $(CFLAGS) -o $@ $<

validator: provided/validator.c
	$(CC) $(CFLAGS) -o $@ $<

journal: src/journal.c
	$(CC) $(CFLAGS) -o $@ $<

test: all
	bash tests/run_tests.sh

clean:
	rm -f mkfs validator journal vsfs.img

.PHONY: all test clean
