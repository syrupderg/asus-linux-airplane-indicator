VERSION = 1.1.0
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
SYSCONFDIR ?= /etc
UNITDIR ?= /etc/systemd/system
CFLAGS ?= -O2 -Wall -Wextra

airplane-led: airplane-led.c Makefile
	$(CC) -std=gnu11 -DVERSION='"$(VERSION)"' $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $<

# Needs no C library on the target system. With musl: make static CC=musl-gcc
static:
	$(MAKE) -B airplane-led LDFLAGS="$(LDFLAGS) -static"

install: airplane-led
	install -Dm755 airplane-led "$(DESTDIR)$(BINDIR)/airplane-led"
	[ -e "$(DESTDIR)$(SYSCONFDIR)/airplane-led.conf" ] || \
		install -Dm644 airplane-led.conf "$(DESTDIR)$(SYSCONFDIR)/airplane-led.conf"

# Each start-up file is written with the path the program was installed to.
define place
	mkdir -p "$(dir $(2))"
	sed 's#@BINDIR@#$(BINDIR)#' $(1) > "$(2)"
	chmod $(3) "$(2)"
endef

install-systemd: install
	$(call place,init/airplane-led.service,$(DESTDIR)$(UNITDIR)/airplane-led.service,644)

install-openrc: install
	$(call place,init/airplane-led.openrc,$(DESTDIR)$(SYSCONFDIR)/init.d/airplane-led,755)

install-runit: install
	$(call place,init/runit/run,$(DESTDIR)$(SYSCONFDIR)/sv/airplane-led/run,755)
	$(call place,init/runit/finish,$(DESTDIR)$(SYSCONFDIR)/sv/airplane-led/finish,755)

# Disable the service first. Settings are kept.
uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/airplane-led" \
		"$(DESTDIR)$(UNITDIR)/airplane-led.service" \
		"$(DESTDIR)$(SYSCONFDIR)/init.d/airplane-led" \
		"$(DESTDIR)$(SYSCONFDIR)/sv/airplane-led/run" \
		"$(DESTDIR)$(SYSCONFDIR)/sv/airplane-led/finish"
	rmdir "$(DESTDIR)$(SYSCONFDIR)/sv/airplane-led" 2>/dev/null || true

clean:
	rm -f airplane-led

.PHONY: static install install-systemd install-openrc install-runit uninstall clean
