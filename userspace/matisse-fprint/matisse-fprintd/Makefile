CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
LDFLAGS ?= -lsystemd -lpthread

all: matisse-fprintd

matisse-fprintd: matisse-fprintd.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

install: matisse-fprintd
	install -Dm755 matisse-fprintd /usr/local/sbin/matisse-fprintd
	install -Dm644 net.reactivated.Fprint.conf /usr/share/dbus-1/system.d/net.reactivated.Fprint.conf
	install -Dm644 net.reactivated.Fprint.service /usr/share/dbus-1/system-services/net.reactivated.Fprint.service
	install -Dm644 matisse-fprintd.service /etc/systemd/system/matisse-fprintd.service

clean:
	rm -f matisse-fprintd

.PHONY: all install clean
