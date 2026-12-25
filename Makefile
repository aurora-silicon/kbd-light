PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
UNITDIR ?= $(PREFIX)/lib/systemd/system
USERUNITDIR ?= $(PREFIX)/lib/systemd/user
INITCPIODIR ?= $(PREFIX)/lib/initcpio
MKINITCPIOCONFDIR ?= /etc/mkinitcpio.conf.d
POLKITDIR ?= $(PREFIX)/share/polkit-1/actions
DRACUTDIR ?= $(PREFIX)/lib/dracut/modules.d/95aurora-kbd-light
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -std=gnu11
SYSTEMD_LIBS ?= $(shell pkg-config --libs libsystemd 2>/dev/null || echo -lsystemd)

DL = display-light
DL_MODEL = $(DL)/model.c $(DL)/settings.c $(DL)/plasma.c
DL_HEADERS = $(DL)/model.h $(DL)/settings.h $(DL)/panel.h $(DL)/plasma.h $(DL)/profiles.h

KBD = aurora-kbd-light.c kbd-config.c
POLICY = org.aurorasilicon.kbd-light.policy

all: aurora-kbd-light aurora-display-light $(POLICY)

# The path polkit's action names: pkexec runs the installed program.
aurora-kbd-light: $(KBD) kbd-config.h
	$(CC) $(CPPFLAGS) -DKBD_LIGHT_BIN='"$(BINDIR)/aurora-kbd-light"' $(CFLAGS) $(LDFLAGS) \
		-o $@ $(KBD) -lm

$(POLICY): $(POLICY).in
	sed 's|@BINDIR@|$(BINDIR)|g' $< > $@

kbd-light-test: kbd-light-test.c kbd-config.c kbd-config.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ kbd-light-test.c kbd-config.c -lm

aurora-display-light: $(DL)/main.c $(DL)/panel.c $(DL_MODEL) $(DL_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(DL)/main.c $(DL)/panel.c $(DL_MODEL) \
		$(SYSTEMD_LIBS) -lm

display-light-test: $(DL)/test.c $(DL_MODEL) $(DL_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(DL)/test.c $(DL_MODEL) -lm

check: display-light-test kbd-light-test
	bash initcpio/test-hook.sh
	./display-light-test $(DL)/fixtures
	./kbd-light-test

display-light-bus-test: $(DL)/bus-test.c $(DL)/panel.c $(DL)/plasma.c $(DL_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(DL)/bus-test.c $(DL)/panel.c $(DL)/plasma.c $(SYSTEMD_LIBS) -lm

# Needs dbus-daemon and user namespaces, which package builds may lack, so not part of check.
check-bus: display-light-bus-test aurora-display-light
	./display-light-bus-test ./aurora-display-light

install-core: all
	install -Dm0755 aurora-kbd-light $(DESTDIR)$(BINDIR)/aurora-kbd-light
	install -Dm0644 aurora-kbd-light.service $(DESTDIR)$(UNITDIR)/aurora-kbd-light.service
	install -Dm0644 $(POLICY) $(DESTDIR)$(POLKITDIR)/$(POLICY)
	install -Dm0755 aurora-display-light $(DESTDIR)$(BINDIR)/aurora-display-light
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
	rm -f aurora-kbd-light aurora-display-light display-light-test display-light-bus-test kbd-light-test $(POLICY)

.PHONY: all check check-bus install install-core install-mkinitcpio install-dracut clean
