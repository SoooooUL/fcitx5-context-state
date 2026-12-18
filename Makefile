CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
PKG_CONFIG ?= pkg-config
CFLAGS += $(shell $(PKG_CONFIG) --cflags libsystemd json-c)
LDLIBS += $(shell $(PKG_CONFIG) --libs libsystemd json-c)

PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin
UNITDIR ?= $(HOME)/.config/systemd/user

all: ime-context-state

ime-context-state: main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

install: ime-context-state
	install -Dm755 ime-context-state $(DESTDIR)$(BINDIR)/ime-context-state
	install -Dm644 fcitx5-context-state.service $(DESTDIR)$(UNITDIR)/fcitx5-context-state.service
	install -d $(HOME)/.config/fcitx5-context-state
	test -e $(HOME)/.config/fcitx5-context-state/config || install -m644 config.example $(HOME)/.config/fcitx5-context-state/config
	-systemctl --user daemon-reload
	-systemctl --user enable --now fcitx5-context-state.service
	-systemctl --user try-restart fcitx5-context-state.service

clean:
	rm -f ime-context-state fcitx5-context-state

.PHONY: all install clean
