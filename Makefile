CFLAGS ?= -O2
FLAGS = -std=gnu11 -Wall -Wextra -Wno-four-char-constants

build/unplugd: src/unplugd.c
	mkdir -p build
	$(CC) $(FLAGS) $(CFLAGS) -o $@ $< -framework IOKit -framework CoreFoundation

test: build/unplugd
	./test/fake.sh

clean:
	rm -rf build

.PHONY: test clean
