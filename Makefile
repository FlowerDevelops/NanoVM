# NanoVM — native C11, libc/POSIX/Linux only. No external libraries.
CC      ?= cc
# -Wno-format-truncation: path buffers are snprintf-sized and names are
# length-validated (<=64 chars); GCC's worst-case heuristic is pure noise here.
CFLAGS  ?= -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-format-truncation
LDFLAGS ?=
PREFIX  ?= $(HOME)/.local

SRC := src/main.c src/util.c src/preset.c src/fc.c src/vm.c src/proxy.c src/tui.c
HDR := src/util.h src/preset.h src/fc.h src/vm.h src/proxy.h src/tui.h
OBJ := $(SRC:.c=.o)

all: nanovm guest/nanovm-bridge guest/nanovm-share

nanovm: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS)

# Guest-side agents (injected into vsock-mode VM rootfs files):
# nanovm-bridge (TCP loopback -> vsock host proxy) and nanovm-share
# (on-demand host<->guest file transfer). Static if libc supports it.
guest/nanovm-bridge: guest/nanovm-bridge.c
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-format-truncation -static -o $@ $< 2>/dev/null || \
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-format-truncation -o $@ $<

guest/nanovm-share: guest/nanovm-share.c
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-format-truncation -static -o $@ $< 2>/dev/null || \
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-format-truncation -o $@ $<

%.o: %.c $(HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

install: all
	mkdir -p $(PREFIX)/bin
	install -m 0755 nanovm $(PREFIX)/bin/nanovm
	install -m 0755 guest/nanovm-bridge $(PREFIX)/bin/nanovm-bridge
	install -m 0755 guest/nanovm-share $(PREFIX)/bin/nanovm-share
	@echo "Installed to $(PREFIX)/bin/nanovm (+ guest bridge/share agents)"

test: all
	./tests/run_tests.sh

release:
	./scripts/release.sh

dist-clean:
	rm -rf dist

clean:
	rm -f $(OBJ) nanovm guest/nanovm-bridge guest/nanovm-share

.PHONY: all install test release dist-clean clean
