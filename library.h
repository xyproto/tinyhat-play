#ifndef TINYHAT_LIBRARY_H
#define TINYHAT_LIBRARY_H

#include <glib.h>
#include <sqlite3.h>

typedef struct {
  char *id, *name, *exe, *args, *desktop, *runner, *catalog, *platform;
  gboolean cnc, network, sandbox, favorite;
  gint64 last_played, play_seconds;
} library_entry;

typedef struct {
  char *path, *root, *platform, *title, *sort, *version;
  int rank;
  gint64 last_played, play_seconds;
  gboolean favorite;
} library_rom;

sqlite3 *library_open(void);
void library_close(void);

gboolean library_entry_save(const library_entry *e);
library_entry *library_entry_load(const char *id);
GPtrArray *library_entry_ids(void);
void library_entry_remove(const char *id);
void library_entry_free(library_entry *e);

char *library_search_find(const char *key, gboolean (*usable)(const char *));
void library_search_add(const char *key, const char *path);
void library_search_each(void (*each)(const char *key, const char *path,
                                      gpointer data),
                         gpointer data);

void library_played(const char *path, gint64 when, gint64 seconds);
gint64 library_last_played(const char *path);
void library_played_each(void (*each)(const char *path, gint64 last,
                                      gpointer data),
                         gpointer data);

void library_rom_free(library_rom *r);
gboolean library_roms_replace(const char *root, GPtrArray *roms);
GPtrArray *library_roms(const char *const *roots);
void library_rom_played(const char *path, gint64 when, gint64 seconds);
void library_rom_favorite(const char *path, gboolean favorite);

#endif
