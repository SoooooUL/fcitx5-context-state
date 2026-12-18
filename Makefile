CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
PKG_CONFIG ?= pkg-config
CFLAGS += $(shell $(PKG_CONFIG) --cflags libsystemd json-c)
LDLIBS += $(shell $(PKG_CONFIG) --libs libsystemd json-c)

PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin
UNITDIR ?= $(HOME)/.config/systemd/user

all: fcitx5-context-state

fcitx5-context-state: main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

install: fcitx5-context-state
	install -Dm755 fcitx5-context-state $(DESTDIR)$(BINDIR)/fcitx5-context-state
	install -Dm644 fcitx5-context-state.service $(DESTDIR)$(UNITDIR)/fcitx5-context-state.service
	-systemctl --user daemon-reload
	-systemctl --user enable --now fcitx5-context-state.service
	-systemctl --user try-restart fcitx5-context-state.service

clean:
	rm -f fcitx5-context-state

.PHONY: all install clean
