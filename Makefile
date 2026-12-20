# NanoVM — native C11, libc/POSIX/Linux only for the core.
# Optional: OpenSSL (auto-detected) for the proxy TLS MITM; WITH_OPENSSL=0 disables.
CC      ?= cc
# -Wno-format-truncation: path buffers are snprintf-sized and names are
# length-validated (<=64 chars); GCC's worst-case heuristic is pure noise here.
CFLAGS  ?= -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-format-truncation
LDFLAGS ?=
PREFIX  ?= $(HOME)/.local
DESTDIR ?=
# Guest agents honor extra flags (e.g. hardening) via CPPFLAGS/LDFLAGS.
GUEST_CFLAGS ?= -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-format-truncation
# Separate from LDFLAGS on purpose: LDFLAGS may carry -lssl (proxy MITM),
# which guest agents must never link.
GUEST_LDFLAGS ?=

SRC := src/main.c src/util.c src/preset.c src/fc.c src/vm.c src/proxy.c src/tui.c src/agents.c
HDR := src/util.h src/preset.h src/fc.h src/vm.h src/proxy.h src/tui.h src/agents.h

# Optional TLS MITM for the proxy (HTTPS token swap for agent APIs).
# Compiled only when OpenSSL headers are present; WITH_OPENSSL=0 disables.
# Without it the proxy still enforces allowlists + CONNECT port policy,
# but tokens inside TLS tunnels cannot be swapped (see README).
WITH_OPENSSL ?= 1
ifeq ($(WITH_OPENSSL),1)
  ifneq ($(wildcard /usr/include/openssl/ssl.h),)
    CFLAGS += -DHAVE_OPENSSL
    LDFLAGS += -lssl -lcrypto
    $(info NanoVM: OpenSSL found - building proxy TLS MITM support)
  else
    $(info NanoVM: OpenSSL headers not found - proxy HTTPS token swap DISABLED)
  endif
endif
OBJ := $(SRC:.c=.o)

all: nanovm guest/nanovm-bridge guest/nanovm-share

nanovm: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS)

# Guest-side agents (injected into vsock-mode VM rootfs files):
# nanovm-bridge (TCP loopback -> vsock host proxy) and nanovm-share
# (on-demand host<->guest file transfer). Static if libc supports it.
guest/nanovm-bridge: guest/nanovm-bridge.c
	$(CC) $(GUEST_CFLAGS) $(CPPFLAGS) -static -o $@ $< $(GUEST_LDFLAGS) 2>/dev/null || \
	$(CC) $(GUEST_CFLAGS) $(CPPFLAGS) -o $@ $< $(GUEST_LDFLAGS)

guest/nanovm-share: guest/nanovm-share.c
	$(CC) $(GUEST_CFLAGS) $(CPPFLAGS) -static -o $@ $< $(GUEST_LDFLAGS) 2>/dev/null || \
	$(CC) $(GUEST_CFLAGS) $(CPPFLAGS) -o $@ $< $(GUEST_LDFLAGS)

%.o: %.c $(HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

install: all
	mkdir -p "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 nanovm "$(DESTDIR)$(PREFIX)/bin/nanovm"
	install -m 0755 guest/nanovm-bridge "$(DESTDIR)$(PREFIX)/bin/nanovm-bridge"
	install -m 0755 guest/nanovm-share "$(DESTDIR)$(PREFIX)/bin/nanovm-share"
	mkdir -p "$(DESTDIR)$(PREFIX)/share/nanovm/scripts"
	install -m 0755 scripts/fetch-agent-cli.sh "$(DESTDIR)$(PREFIX)/share/nanovm/scripts/fetch-agent-cli.sh"
	@echo "Installed to $(DESTDIR)$(PREFIX)/bin/nanovm (+ guest bridge/share agents)"

# Remove the installed binaries only. VM/image/config data is KEPT
# (reinstalling NanoVM later resumes the same permanent VMs).
# Erase data too with: make purge   (or: nanovm wipe --all --yes)
uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/nanovm" "$(DESTDIR)$(PREFIX)/bin/nanovm-bridge" \
	      "$(DESTDIR)$(PREFIX)/bin/nanovm-share" \
	      "$(DESTDIR)$(PREFIX)/share/nanovm/scripts/fetch-agent-cli.sh"
	@echo "Uninstalled NanoVM binaries from $(DESTDIR)$(PREFIX)/bin"
	@echo "Data kept in $${NANOVM_HOME:-$$HOME/.local/share/nanovm} and $${NANOVM_CONFIG:-$$HOME/.config/nanovm}"
	@echo "Erase it with: make purge   (or: nanovm wipe --all --yes, before uninstalling)"

# Binaries + ALL data (stops VMs/proxy, secure-erases disks/snapshots/
# images/secrets). Goes through scripts/uninstall.sh, which honors
# NANOVM_HOME/NANOVM_CONFIG from the environment.
purge:
	./scripts/uninstall.sh --prefix "$(PREFIX)" --with-data --yes

test: all
	./tests/run_tests.sh

release:
	./scripts/release.sh

dist-clean:
	rm -rf dist

clean:
	rm -f $(OBJ) nanovm guest/nanovm-bridge guest/nanovm-share

.PHONY: all install uninstall purge test release dist-clean clean
