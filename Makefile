PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
CFLAGS ?= -O2 -pipe
PKG_CONFIG ?= pkg-config

PROGRAMS = tinyhat-play tinyhat-games tinyhat-roms tinyhat-retro
SCRIPTS = tinyhat-emulate tinyhat-getgame

all: $(PROGRAMS)

tinyhat-play: tinyhat-play.c programs.c programs.h library.c library.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags gtk4 libcurl libarchive sqlite3) -o $@ tinyhat-play.c programs.c library.c $(LDFLAGS) $$($(PKG_CONFIG) --libs gtk4 libcurl libarchive sqlite3)

tinyhat-games: tinyhat-games.c library.c library.h
	$(CC) -std=gnu23 $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags gtk4 sqlite3) -o $@ tinyhat-games.c library.c $(LDFLAGS) $$($(PKG_CONFIG) --libs gtk4 sqlite3)

tinyhat-roms: tinyhat-roms.c romnames.c romnames.h programs.c programs.h library.c library.h
	$(CC) -std=gnu23 $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags gtk4 gio-unix-2.0 sqlite3) -o $@ tinyhat-roms.c romnames.c programs.c library.c $(LDFLAGS) $$($(PKG_CONFIG) --libs gtk4 gio-unix-2.0 sqlite3)

tinyhat-retro: tinyhat-retro.c libretro.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -I. $$($(PKG_CONFIG) --cflags sdl3) -o $@ tinyhat-retro.c $(LDFLAGS) $$($(PKG_CONFIG) --libs sdl3)

install: all
	install -Dm755 -t "$(DESTDIR)$(BINDIR)" $(PROGRAMS) $(SCRIPTS)
	install -Dm644 -t "$(DESTDIR)$(DATADIR)/applications" system/tinyhat-play.desktop system/tinyhat-games.desktop system/tinyhat-roms.desktop
	install -Dm644 games.tsv "$(DESTDIR)$(DATADIR)/tinyhat/games.tsv"
	install -Dm644 -t "$(DESTDIR)$(DATADIR)/tinyhat/platforms" img/*.png
	install -Dm644 LICENSE "$(DESTDIR)$(DATADIR)/licenses/tinyhat-play/LICENSE"

clean:
	rm -f $(PROGRAMS)

.PHONY: all install clean
