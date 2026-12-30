# Userspace stack for the FPC1540 fingerprint TA on mainline Linux (xaga).
#
# Built and installed natively on the device (aarch64).
#
# Targets:
#   make            build the host helpers (ta_host + fpc1540ta-cli)
#   make install    install helpers + trustlet + systemd unit
#   make uninstall  remove what install placed
#
# Install layout (PREFIX defaults to /opt/fpc1540ta):
#
#   $(PREFIX)/bin/ta_host            helper daemon
#   $(PREFIX)/bin/fpc1540ta-cli      socket client
#   $(PREFIX)/ta/fpc1540.ta          the vendor trustlet
#   /etc/systemd/system/tahelper.service
#   /var/lib/fpc1540ta/              runtime state (wrapped DB, hmac.key)
#
# The helper maps the trustlet's PT_LOAD segments with MAP_FIXED at 0x400000,
# so it is linked at 0x10000000.

CC      ?= cc
CFLAGS  ?= -static -O2 -g
LDFLAGS ?=
PREFIX  ?= /opt/fpc1540ta
DESTDIR ?=

TA_HOST_LDFLAGS = -Wl,-Ttext-segment=0x10000000

TOOLS = ta_host fpc1540ta-cli

all: $(TOOLS)

ta_host: src/ta_host.c
	$(CC) $(CFLAGS) $(TA_HOST_LDFLAGS) -DFPC1540TA_PREFIX='"$(PREFIX)"' -o $@ $< $(LDFLAGS)

fpc1540ta-cli: src/fpc1540ta-cli.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

install: $(TOOLS)
	install -d $(DESTDIR)$(PREFIX)/bin
	install -d $(DESTDIR)$(PREFIX)/ta
	install -m755 ta_host $(DESTDIR)$(PREFIX)/bin/
	install -m755 fpc1540ta-cli $(DESTDIR)$(PREFIX)/bin/
	install -m644 bin/fpc1540.ta $(DESTDIR)$(PREFIX)/ta/
	install -d $(DESTDIR)/etc/systemd/system
	sed 's|@PREFIX@|$(PREFIX)|g' systemd/tahelper.service \
	  > $(DESTDIR)/etc/systemd/system/tahelper.service
	chmod 644 $(DESTDIR)/etc/systemd/system/tahelper.service
	install -d $(DESTDIR)/var/lib/fpc1540ta

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/ta_host
	rm -f $(DESTDIR)$(PREFIX)/bin/fpc1540ta-cli
	rm -f $(DESTDIR)$(PREFIX)/ta/fpc1540.ta
	rm -f $(DESTDIR)/etc/systemd/system/tahelper.service
	-rmdir $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/ta $(DESTDIR)$(PREFIX) 2>/dev/null

clean:
	rm -f $(TOOLS)

.PHONY: all install uninstall clean
