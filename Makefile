PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
CFLAGS ?= -O2 -pipe
PKG_CONFIG ?= pkg-config

PROGRAMS = tinyhat-play tinyhat-games tinyhat-retro
SCRIPTS = tinyhat-emulate tinyhat-getgame

all: $(PROGRAMS)

tinyhat-play: tinyhat-play.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags gtk4 libcurl libarchive) -o $@ tinyhat-play.c $(LDFLAGS) $$($(PKG_CONFIG) --libs gtk4 libcurl libarchive)

tinyhat-games: tinyhat-games.c
	$(CC) -std=gnu23 $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags gtk4) -o $@ tinyhat-games.c $(LDFLAGS) $$($(PKG_CONFIG) --libs gtk4)

tinyhat-retro: tinyhat-retro.c libretro.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -I. $$($(PKG_CONFIG) --cflags sdl3) -o $@ tinyhat-retro.c $(LDFLAGS) $$($(PKG_CONFIG) --libs sdl3)

install: all
	install -Dm755 -t "$(DESTDIR)$(BINDIR)" $(PROGRAMS) $(SCRIPTS)
	install -Dm644 -t "$(DESTDIR)$(DATADIR)/applications" system/tinyhat-play.desktop system/tinyhat-games.desktop
	install -Dm644 games.tsv "$(DESTDIR)$(DATADIR)/tinyhat/games.tsv"
	install -Dm644 -t "$(DESTDIR)$(DATADIR)/tinyhat/platforms" img/*.png
	install -Dm644 LICENSE "$(DESTDIR)$(DATADIR)/licenses/tinyhat-play/LICENSE"

clean:
	rm -f $(PROGRAMS)

.PHONY: all install clean
