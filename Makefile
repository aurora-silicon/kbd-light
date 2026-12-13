PREFIX ?= /usr
UNITDIR ?= $(PREFIX)/lib/systemd/system
USERUNITDIR ?= $(PREFIX)/lib/systemd/user
INITCPIODIR ?= $(PREFIX)/lib/initcpio
MKINITCPIOCONFDIR ?= /etc/mkinitcpio.conf.d
DRACUTDIR ?= $(PREFIX)/lib/dracut/modules.d/95aurora-kbd-light
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -std=gnu11
SYSTEMD_LIBS ?= $(shell pkg-config --libs libsystemd 2>/dev/null || echo -lsystemd)

DL = display-light
DL_MODEL = $(DL)/model.c $(DL)/settings.c $(DL)/plasma.c
DL_HEADERS = $(DL)/model.h $(DL)/settings.h $(DL)/panel.h $(DL)/plasma.h $(DL)/profiles.h

all: aurora-kbd-light aurora-display-light

aurora-kbd-light: aurora-kbd-light.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< -lm

aurora-display-light: $(DL)/main.c $(DL)/panel.c $(DL_MODEL) $(DL_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(DL)/main.c $(DL)/panel.c $(DL_MODEL) \
		$(SYSTEMD_LIBS) -lm

display-light-test: $(DL)/test.c $(DL_MODEL) $(DL_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(DL)/test.c $(DL_MODEL) -lm

check: display-light-test
	./display-light-test $(DL)/fixtures

install-core: all
	install -Dm0755 aurora-kbd-light $(DESTDIR)$(PREFIX)/bin/aurora-kbd-light
	install -Dm0644 aurora-kbd-light.service $(DESTDIR)$(UNITDIR)/aurora-kbd-light.service
	install -Dm0755 aurora-display-light $(DESTDIR)$(PREFIX)/bin/aurora-display-light
	install -Dm0644 $(DL)/aurora-display-light.service \
		$(DESTDIR)$(USERUNITDIR)/aurora-display-light.service
	install -Dm0755 initcpio/unlock-light $(DESTDIR)$(PREFIX)/lib/aurora-kbd-light/unlock-light

install-mkinitcpio:
	install -Dm0644 initcpio/aurora-kbd-light $(DESTDIR)$(INITCPIODIR)/install/aurora-kbd-light
	install -Dm0644 initcpio/95-aurora-kbd-light.conf \
		$(DESTDIR)$(MKINITCPIOCONFDIR)/95-aurora-kbd-light.conf

install-dracut:
	install -Dm0755 dracut/module-setup.sh $(DESTDIR)$(DRACUTDIR)/module-setup.sh

install: install-core install-mkinitcpio

clean:
	rm -f aurora-kbd-light aurora-display-light display-light-test

.PHONY: all check install install-core install-mkinitcpio install-dracut clean
