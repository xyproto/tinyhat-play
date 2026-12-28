#include "library.h"
#include <string.h>
#include <sys/stat.h>

#define SCHEMA                                                                 \
  "CREATE TABLE IF NOT EXISTS entries("                                        \
  " id TEXT PRIMARY KEY, name TEXT NOT NULL, exe TEXT, args TEXT,"             \
  " desktop TEXT, runner TEXT, catalog TEXT, platform TEXT,"                   \
  " cnc INTEGER, network INTEGER, sandbox INTEGER, favorite INTEGER,"          \
  " last_played INTEGER, play_seconds INTEGER) WITHOUT ROWID;"                 \
  "CREATE TABLE IF NOT EXISTS searches("                                       \
  " n INTEGER PRIMARY KEY, key TEXT NOT NULL, path TEXT NOT NULL,"             \
  " UNIQUE(key, path));"                                                       \
  "CREATE TABLE IF NOT EXISTS plays("                                          \
  " path TEXT PRIMARY KEY, last_played INTEGER NOT NULL DEFAULT 0,"            \
  " play_seconds INTEGER NOT NULL DEFAULT 0,"                                  \
  " favorite INTEGER NOT NULL DEFAULT 0) WITHOUT ROWID;"                       \
  "CREATE TABLE IF NOT EXISTS roms("                                           \
  " path TEXT PRIMARY KEY, root TEXT NOT NULL, platform TEXT NOT NULL,"        \
  " title TEXT NOT NULL, sort TEXT NOT NULL, version TEXT NOT NULL,"           \
  " rank INTEGER NOT NULL) WITHOUT ROWID;"                                     \
  "CREATE INDEX IF NOT EXISTS roms_by_platform ON roms(platform, sort);"

static sqlite3 *db;

static void complain(const char *what) {
  g_printerr("library: %s: %s\n", what, db ? sqlite3_errmsg(db) : "no memory");
}

static sqlite3_stmt *prepare(const char *sql) {
  sqlite3_stmt *s = NULL;
  if (!library_open())
    return NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK)
    complain(sql);
  return s;
}

static void bind(sqlite3_stmt *s, int i, const char *text) {
  sqlite3_bind_text(s, i, text, -1, SQLITE_TRANSIENT);
}

static char *column(sqlite3_stmt *s, int i) {
  const char *t = (const char *)sqlite3_column_text(s, i);
  return t && *t ? g_strdup(t) : NULL;
}

static gboolean finish(sqlite3_stmt *s) {
  int rc = sqlite3_step(s);
  if (rc != SQLITE_DONE && rc != SQLITE_ROW)
    complain("could not save");
  sqlite3_finalize(s);
  return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

static void each_line(char *path, void (*each)(char *line)) {
  char *text = NULL;
  if (g_file_get_contents(path, &text, NULL, NULL)) {
    char **lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++)
      each(*l);
    g_strfreev(lines);
  }
  g_free(text);
  g_free(path);
}

static void import_search(char *line) {
  char *tab = strchr(line, '\t');
  if (!tab)
    return;
  *tab = '\0';
  library_search_add(line, tab + 1);
}

static void import_play(char *line) {
  char *path = NULL;
  gint64 when = g_ascii_strtoll(line, &path, 10);
  if (when > 0 && *path++ == '\t')
    library_played(path, when, 0);
}

static int version(void) {
  int v = 0;
  sqlite3_stmt *s = prepare("PRAGMA user_version");
  if (s && sqlite3_step(s) == SQLITE_ROW)
    v = sqlite3_column_int(s, 0);
  sqlite3_finalize(s);
  return v;
}

sqlite3 *library_open(void) {
  if (db)
    return db;
  char *dir = g_build_filename(g_get_user_data_dir(), "tinyhat", NULL);
  char *path = g_build_filename(dir, "library.db", NULL);
  g_mkdir_with_parents(dir, 0755);
  if (sqlite3_open_v2(path, &db,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      NULL) != SQLITE_OK) {
    complain(path);
    library_close();
  }
  g_free(path);
  g_free(dir);
  if (!db)
    return NULL;
  sqlite3_busy_timeout(db, 5000);
  sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", NULL,
               NULL, NULL);
  if (sqlite3_exec(db, SCHEMA, NULL, NULL, NULL) != SQLITE_OK) {
    complain("could not set up the tables");
    library_close();
    return NULL;
  }
  if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    return db;
  if (version() < 1) {
    each_line(
        g_build_filename(g_get_user_cache_dir(), "tinyhat-play", "index", NULL),
        import_search);
    each_line(g_build_filename(g_get_user_data_dir(), "tinyhat",
                               "homebrew-played", NULL),
              import_play);
    sqlite3_exec(db, "PRAGMA user_version=1", NULL, NULL, NULL);
  }
  sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
  return db;
}

void library_close(void) {
  sqlite3_close(db);
  db = NULL;
}

gboolean library_entry_save(const library_entry *e) {
  sqlite3_stmt *s = prepare(
      "INSERT OR REPLACE INTO entries(id, name, exe, args, desktop, runner,"
      " catalog, platform, cnc, network, sandbox, favorite, last_played,"
      " play_seconds) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
  if (!s)
    return FALSE;
  const char *texts[] = {e->id,      e->name,   e->exe,     e->args,
                         e->desktop, e->runner, e->catalog, e->platform};
  for (int i = 0; i < 8; i++)
    bind(s, i + 1, texts[i]);
  sqlite3_bind_int(s, 9, e->cnc);
  sqlite3_bind_int(s, 10, e->network);
  sqlite3_bind_int(s, 11, e->sandbox);
  sqlite3_bind_int(s, 12, e->favorite);
  sqlite3_bind_int64(s, 13, e->last_played);
  sqlite3_bind_int64(s, 14, e->play_seconds);
  return finish(s);
}

library_entry *library_entry_load(const char *id) {
  library_entry *e = NULL;
  sqlite3_stmt *s =
      prepare("SELECT name, exe, args, desktop, runner, catalog, platform, cnc,"
              " network, sandbox, favorite, last_played, play_seconds"
              " FROM entries WHERE id = ?");
  if (!s)
    return NULL;
  bind(s, 1, id);
  if (sqlite3_step(s) == SQLITE_ROW) {
    e = g_new0(library_entry, 1);
    char **texts[] = {&e->name,   &e->exe,     &e->args,    &e->desktop,
                      &e->runner, &e->catalog, &e->platform};
    e->id = g_strdup(id);
    for (int i = 0; i < 7; i++)
      *texts[i] = column(s, i);
    e->cnc = sqlite3_column_int(s, 7);
    e->network = sqlite3_column_int(s, 8);
    e->sandbox = sqlite3_column_int(s, 9);
    e->favorite = sqlite3_column_int(s, 10);
    e->last_played = sqlite3_column_int64(s, 11);
    e->play_seconds = sqlite3_column_int64(s, 12);
  }
  sqlite3_finalize(s);
  return e;
}

GPtrArray *library_entry_ids(void) {
  GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
  sqlite3_stmt *s = prepare("SELECT id FROM entries");
  while (s && sqlite3_step(s) == SQLITE_ROW)
    g_ptr_array_add(ids, column(s, 0));
  sqlite3_finalize(s);
  return ids;
}

void library_entry_remove(const char *id) {
  sqlite3_stmt *s = prepare("DELETE FROM entries WHERE id = ?");
  if (!s)
    return;
  bind(s, 1, id);
  finish(s);
}

void library_entry_free(library_entry *e) {
  if (!e)
    return;
  g_free(e->id);
  g_free(e->name);
  g_free(e->exe);
  g_free(e->args);
  g_free(e->desktop);
  g_free(e->runner);
  g_free(e->catalog);
  g_free(e->platform);
  g_free(e);
}

char *library_search_find(const char *key, gboolean (*usable)(const char *)) {
  char *found = NULL;
  sqlite3_stmt *s =
      prepare("SELECT path FROM searches WHERE key = ? ORDER BY n");
  if (!s)
    return NULL;
  bind(s, 1, key);
  while (!found && sqlite3_step(s) == SQLITE_ROW) {
    found = column(s, 0);
    if (found && !usable(found))
      g_clear_pointer(&found, g_free);
  }
  sqlite3_finalize(s);
  return found;
}

void library_search_add(const char *key, const char *path) {
  sqlite3_stmt *s =
      prepare("INSERT OR IGNORE INTO searches(key, path) VALUES(?, ?)");
  if (!s)
    return;
  bind(s, 1, key);
  bind(s, 2, path);
  finish(s);
}

void library_search_each(void (*each)(const char *key, const char *path,
                                      gpointer data),
                         gpointer data) {
  sqlite3_stmt *s = prepare("SELECT key, path FROM searches ORDER BY n");
  while (s && sqlite3_step(s) == SQLITE_ROW)
    each((const char *)sqlite3_column_text(s, 0),
         (const char *)sqlite3_column_text(s, 1), data);
  sqlite3_finalize(s);
}

void library_played(const char *path, gint64 when, gint64 seconds) {
  sqlite3_stmt *s = prepare(
      "INSERT INTO plays(path, last_played, play_seconds) VALUES(?1, ?2, ?3)"
      " ON CONFLICT(path) DO UPDATE SET"
      " last_played = max(last_played, ?2),"
      " play_seconds = play_seconds + ?3");
  if (!s)
    return;
  bind(s, 1, path);
  sqlite3_bind_int64(s, 2, when);
  sqlite3_bind_int64(s, 3, seconds);
  finish(s);
}

gint64 library_last_played(const char *path) {
  gint64 last = 0;
  sqlite3_stmt *s = prepare("SELECT last_played FROM plays WHERE path = ?");
  if (!s)
    return 0;
  bind(s, 1, path);
  if (sqlite3_step(s) == SQLITE_ROW)
    last = sqlite3_column_int64(s, 0);
  sqlite3_finalize(s);
  return last;
}

void library_played_each(void (*each)(const char *path, gint64 last,
                                      gpointer data),
                         gpointer data) {
  sqlite3_stmt *s =
      prepare("SELECT path, last_played FROM plays WHERE last_played > 0");
  while (s && sqlite3_step(s) == SQLITE_ROW)
    each((const char *)sqlite3_column_text(s, 0), sqlite3_column_int64(s, 1),
         data);
  sqlite3_finalize(s);
}

void library_rom_free(library_rom *r) {
  g_free(r->path);
  g_free(r->root);
  g_free(r->platform);
  g_free(r->title);
  g_free(r->sort);
  g_free(r->version);
  g_free(r);
}

gboolean library_roms_replace(const char *root, GPtrArray *roms) {
  if (!library_open() ||
      sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
    complain("could not save the list of games");
    return FALSE;
  }
  sqlite3_stmt *s = prepare("DELETE FROM roms WHERE root = ?");
  gboolean ok = s != NULL;
  if (s) {
    bind(s, 1, root);
    ok = finish(s);
  }
  s = ok ? prepare("INSERT OR REPLACE INTO roms(path, root, platform, title,"
                   " sort, version, rank) VALUES(?,?,?,?,?,?,?)")
         : NULL;
  ok = s != NULL;
  for (guint i = 0; ok && i < roms->len; i++) {
    const library_rom *r = g_ptr_array_index(roms, i);
    const char *texts[] = {r->path,  root,    r->platform,
                           r->title, r->sort, r->version};
    for (int t = 0; t < 6; t++)
      bind(s, t + 1, texts[t]);
    sqlite3_bind_int(s, 7, r->rank);
    ok = sqlite3_step(s) == SQLITE_DONE;
    sqlite3_reset(s);
  }
  if (!ok)
    complain("could not save the list of games");
  sqlite3_finalize(s);
  sqlite3_exec(db, ok ? "COMMIT" : "ROLLBACK", NULL, NULL, NULL);
  return ok;
}

GPtrArray *library_roms(const char *const *roots) {
  GPtrArray *roms =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_rom_free);
  sqlite3_stmt *s = prepare(
      "WITH known AS (SELECT exe, max(last_played) AS last,"
      " max(play_seconds) AS seconds, max(favorite) AS favorite"
      " FROM entries WHERE runner = 'rom' GROUP BY exe)"
      " SELECT r.path, r.root, r.platform, r.title, r.sort, r.version, r.rank,"
      " max(coalesce(p.last_played, 0), coalesce(k.last, 0)),"
      " max(coalesce(p.play_seconds, 0), coalesce(k.seconds, 0)),"
      " max(coalesce(p.favorite, 0), coalesce(k.favorite, 0))"
      " FROM roms r LEFT JOIN plays p ON p.path = r.path"
      " LEFT JOIN known k ON k.exe = r.path"
      " WHERE r.root = ? ORDER BY r.platform, r.sort, r.rank, r.path");
  for (guint i = 0; s && roots[i]; i++) {
    bind(s, 1, roots[i]);
    while (sqlite3_step(s) == SQLITE_ROW) {
      library_rom *r = g_new0(library_rom, 1);
      char **texts[] = {&r->path,  &r->root, &r->platform,
                        &r->title, &r->sort, &r->version};
      for (int t = 0; t < 6; t++) {
        *texts[t] = column(s, t);
        if (!*texts[t])
          *texts[t] = g_strdup("");
      }
      r->rank = sqlite3_column_int(s, 6);
      r->last_played = sqlite3_column_int64(s, 7);
      r->play_seconds = sqlite3_column_int64(s, 8);
      r->favorite = sqlite3_column_int(s, 9);
      g_ptr_array_add(roms, r);
    }
    sqlite3_reset(s);
  }
  sqlite3_finalize(s);
  return roms;
}

void library_rom_played(const char *path, gint64 when, gint64 seconds) {
  library_played(path, when, seconds);
  sqlite3_stmt *s =
      prepare("UPDATE entries SET last_played = max(last_played, ?2),"
              " play_seconds = play_seconds + ?3"
              " WHERE exe = ?1 AND runner = 'rom'");
  if (!s)
    return;
  bind(s, 1, path);
  sqlite3_bind_int64(s, 2, when);
  sqlite3_bind_int64(s, 3, seconds);
  finish(s);
}

void library_rom_favorite(const char *path, gboolean favorite) {
  sqlite3_stmt *s = prepare("INSERT INTO plays(path, favorite) VALUES(?1, ?2)"
                            " ON CONFLICT(path) DO UPDATE SET favorite = ?2");
  if (s) {
    bind(s, 1, path);
    sqlite3_bind_int(s, 2, favorite);
    finish(s);
  }
  s = prepare("UPDATE entries SET favorite = ?2"
              " WHERE exe = ?1 AND runner = 'rom'");
  if (s) {
    bind(s, 1, path);
    sqlite3_bind_int(s, 2, favorite);
    finish(s);
  }
}
