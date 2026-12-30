#include "library.h"
#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define UA "Mozilla/5.0 (X11; Linux) TinySurf/1.1"
#define MAX_PAGE (4 * 1024 * 1024)
#define MAX_RESULTS 10
#define MB (1024 * 1024)
#define ARCHIVE_MAX (160 * MB)

static GtkWidget *win, *entry, *button, *statuslbl, *setup_check, *turbo_check,
    *ignore_cache_check;
static gboolean turbo_on = TRUE;
#define DOS_SLOW_CYCLES "cycles=fixed 240"
static gboolean busy = FALSE;
static gboolean headless = FALSE;
static gboolean headless_one = FALSE;
static int host_is(const char *host, const char *domain);
static int play_ok = 0;
static gboolean ddg_blocked = FALSE;
static GHashTable *host_last = NULL;
static GHashTable *host_limited = NULL;
static GMutex host_lock;
static GHashTable *prefetched = NULL;
static long long too_large = 0, too_large_lim = 0;
static const char *too_large_plat = NULL;
static CURLSH *share = NULL;
static GMutex share_lock[CURL_LOCK_DATA_LAST];

static char *url_host(const char *url);

static char *url_site(const char *url) {
  char *host = url_host(url), *site;
  const char *p;
  if (!host)
    return NULL;
  p = host + strlen(host);
  for (int dots = 0; p > host; p--)
    if (p[-1] == '.' && ++dots == 2)
      break;
  site = g_strdup(p);
  g_free(host);
  return site;
}

static const char *archive_exts = " zip 7z rar gz tgz bz2 xz ";

typedef struct {
  const char *name;
  const char *dir;
  const char *romdir;
  const char *search;
  const char *exts;
  const char *keywords;
  const char *launcher;
  gsize max;
} Platform;

static const Platform platforms[] = {
    {"SNES", "snes", "roms/SNES", "snes rom", " sfc smc fig swc ",
     "\\b(snes|super nintendo|super famicom|sfc)\\b", "tinyhat-emulate",
     64 * MB},
    {"GBA", "gba", "roms/gba", "gba rom", " gba ",
     "\\b(gba|game ?boy advance)\\b", "tinyhat-emulate", 64 * MB},
    {"Sega Genesis", "genesis", "roms/genesis", "sega genesis rom",
     " md gen smd bin ", "\\b(genesis|mega ?drive)\\b", "tinyhat-emulate",
     32 * MB},
    {"C64", "c64", "roms/c64", "c64 game",
     " d64 d71 d81 g64 prg t64 tap crt p00 ", "\\b(commodore ?64|c64)\\b",
     "tinyhat-emulate", 16 * MB},
    {"DOS", "dos", "roms/DOS", "DOS download", " exe com bat iso img ",
     "\\b(dos|ms-?dos)\\b", "tinyhat-dosbox", 700 * MB},
    {"TIC-80", "tic80", "roms/tic80", "tic-80 game", " tic tic80 ",
     "\\b(tic-?80)\\b", "tic80", 16 * MB},
    {"NES", "nes", "roms/NES", "nes rom", " nes fds unf unif ",
     "\\b(nes|famicom|nintendo entertainment system)\\b", "tinyhat-emulate",
     8 * MB},
    {"Sega Master System", "sms", "roms/sms", "sega master system rom",
     " sms gg ", "\\b(master ?system|sms|game ?gear)\\b", "tinyhat-emulate",
     8 * MB},
    {"CHIP-8", "chip8", "roms/chip8", "chip-8 rom", " ch8 c8 sc8 xo8 ",
     "\\b(chip-?8|super-?chip|xo-?chip|octo)\\b", "octo-run", MB},
    {"ZX Spectrum", "zx", "roms/zx", "zx spectrum game",
     " tap tzx z80 sna szx dsk trd scl ", "\\b(zx ?spectrum|speccy)\\b",
     "tinyhat-emulate", 16 * MB},
    {"Win32", "win32", "roms/win32", "windows game download", " exe ",
     "\\b(windows|win32|wine)\\b", "wine", (gsize)2048 * MB},
    {"Win64", "win64", "roms/win64", "64-bit windows game download", " exe ",
     "\\b(windows|win64|x64|64-?bit)\\b", "wine", (gsize)2048 * MB},
    {"Win16", "win16", "roms/win16", "windows 3.1 game download", " exe ",
     "\\b(windows 3(\\.[01x])?|win ?3\\.?[01x]?|win16|16-?bit)\\b", "wine",
     512 * MB},
};

static const int radio_order[] = {3, 4, 1, 6, 2, 7, 0, 5, 8, 9, 12, 10, 11};
static GtkWidget *radios[G_N_ELEMENTS(platforms)];

static const Platform *plat = &platforms[0];

typedef struct {
  char *url;
  char *page;
  char *name;
  int score;
  int direct;
  int edition;
  curl_off_t size;
} Candidate;

enum { COMPLETE, SHAREWARE, DEMO };
static int edition = COMPLETE;
static char *held_demo = NULL, *held_game = NULL;
static gboolean accept_demo = FALSE;
static gint64 held_until = 0;

static const char *home(void) {
  const char *h = g_get_home_dir();
  return h && *h ? h : "/tmp";
}

static gboolean is_windows(const Platform *p) {
  return !strcmp(p->launcher, "wine");
}

static int win_kind(void) { return strcmp(plat->dir, "win16") ? 1 : 2; }

static gboolean available(const Platform *p) {
  char *found;
  struct utsname u;
  if (!is_windows(p))
    return TRUE;
  if (!strcmp(p->dir, "win64") && (uname(&u) || strcmp(u.machine, "x86_64")))
    return FALSE;
  if (!strcmp(p->dir, "win16") &&
      (uname(&u) || (strcmp(u.machine, "x86_64") &&
                     !(u.machine[0] == 'i' && strstr(u.machine, "86")))))
    return FALSE;
  found = g_find_program_in_path("wine");
  g_free(found);
  return found != NULL;
}

static gboolean online(void);

static char *rom_dir_for(const Platform *p) {
  return g_build_filename(home(), p->romdir, NULL);
}

static char *rom_dir(void) { return rom_dir_for(plat); }

static char *cache_dir(void) {
  return g_build_filename(g_get_user_cache_dir(), "tinyhat-play", NULL);
}

static void norm(const char *in, char *out, size_t n) {
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 1 < n; i++)
    if (isalnum((unsigned char)in[i]))
      out[j++] = (char)tolower((unsigned char)in[i]);
  out[j] = '\0';
}

static char *stem(const char *name) {
  char *b = g_path_get_basename(name);
  char *dot = strrchr(b, '.');
  if (dot && dot != b)
    *dot = '\0';
  return b;
}

static int ext_in(const char *name, const char *bag) {
  const char *dot = strrchr(name, '.');
  char e[16], hit[20];
  size_t j = 0;
  if (!dot || !dot[1])
    return 0;
  for (size_t i = 1; dot[i] && j + 1 < sizeof(e); i++)
    e[j++] = (char)tolower((unsigned char)dot[i]);
  e[j] = '\0';
  snprintf(hit, sizeof(hit), " %s ", e);
  return strstr(bag, hit) != NULL;
}

static void norm_ends(const char *in, char *out, unsigned char *ends,
                      size_t n) {
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 1 < n; i++) {
    unsigned char c = (unsigned char)in[i], next = (unsigned char)in[i + 1];
    if (!isalnum(c))
      continue;
    out[j] = (char)tolower(c);
    ends[++j] = !isalnum(next) || (isalpha(c) && isdigit(next));
  }
  out[j] = '\0';
  ends[j] = 1;
}

static int find_word(const char *hay, const unsigned char *ends,
                     const char *w) {
  size_t len = strlen(w);
  for (const char *at = strstr(hay, w); at; at = strstr(at + 1, w))
    if (ends[(size_t)(at - hay) + len])
      return 1;
  return 0;
}

static int filler_word(const char *w) {
  static const char *const fillers[] = {"the", "of", "a", "an", "and", NULL};
  for (int i = 0; fillers[i]; i++)
    if (!strcmp(w, fillers[i]))
      return 1;
  return 0;
}

static int archive_name(const char *name) {
  return ext_in(name, archive_exts) ||
         (is_windows(plat) && ext_in(name, " iso "));
}

static int match_score(const char *query, const char *name) {
  char nq[256], nn[512];
  unsigned char ends[512] = {0};
  char *s = stem(name);
  char **words = g_regex_split_simple("[^A-Za-z0-9]+", query, 0, 0);
  int total = 0, hits = 0;
  norm(query, nq, sizeof(nq));
  norm_ends(s, nn, ends, sizeof(nn));
  g_free(s);
  if (!nq[0] || !nn[0]) {
    g_strfreev(words);
    return 0;
  }
  if (!strcmp(nq, nn)) {
    g_strfreev(words);
    return 1000;
  }
  for (int i = 0; words[i]; i++) {
    char w[128];
    norm(words[i], w, sizeof(w));
    if (strlen(w) < 2 || filler_word(w))
      continue;
    total++;
    if (find_word(nn, ends, w))
      hits++;
  }
  g_strfreev(words);
  if (find_word(nn, ends, nq))
    return 500 - (int)(strlen(nn) - strlen(nq));
  if (total && hits == total)
    return 100 + hits;
  return 0;
}

static char *index_key(const char *query, const Platform *p) {
  char nq[256];
  norm(query, nq, sizeof(nq));
  return g_strdup_printf("%s/%s", p->dir, nq);
}

static int dos_file_ok(const char *path);
static int name_affinity(const char *a, const char *b);
static void dos_scan(const char *dir, int depth, const char *game,
                     const char *query, char **best, int *best_rank,
                     int *best_depth);

static gboolean regular_file(const char *path) {
  return g_file_test(path, G_FILE_TEST_IS_REGULAR);
}

static gboolean dos_program(const char *path) {
  return regular_file(path) && !ext_in(path, " img ") && dos_file_ok(path);
}

static char *index_lookup(const char *query, const Platform *p) {
  char *key = index_key(query, p);
  char *found = library_search_find(key, strcmp(p->dir, "dos") ? regular_file
                                                               : dos_program);
  g_free(key);
  return found;
}

static void index_add(const char *query, const char *rom, const Platform *p) {
  char *key = index_key(query, p);
  library_search_add(key, rom);
  g_free(key);
}

static void search_cache_save(const char *query, GPtrArray *results);

typedef struct {
  char *rom;
  char *query;
  gboolean run_setup;
  GPtrArray *search_results;
} Launch;

static char *find_cached(const char *query, const Platform **found_plat) {
  char *best_path = NULL;
  int best_score = 0;
  const Platform *best_plat = NULL;
  for (size_t i = 0; i < G_N_ELEMENTS(platforms); i++) {
    const Platform *p = &platforms[i];
    char *hit, *dir;
    DIR *d;
    struct dirent *e;
    if (((!headless || headless_one) && p != plat) || !available(p))
      continue;
    hit = index_lookup(query, p);
    if (hit) {
      if (found_plat)
        *found_plat = p;
      return hit;
    }
    dir = rom_dir_for(p);
    d = opendir(dir);
    if (d) {
      while ((e = readdir(d))) {
        int s;
        if (e->d_name[0] == '.')
          continue;
        if (!strcmp(p->dir, "dos")) {
          char *sub = g_build_filename(dir, e->d_name, NULL), *exe = NULL,
               ns[64], *st;
          const Platform *saved = plat;
          int rank = 0, depth = 0;
          if (!g_file_test(sub, G_FILE_TEST_IS_DIR) ||
              g_file_test(sub, G_FILE_TEST_IS_SYMLINK)) {
            g_free(sub);
            continue;
          }
          plat = p;
          dos_scan(sub, 0, NULL, query, &exe, &rank, &depth);
          plat = saved;
          g_free(sub);
          if (!exe)
            continue;
          st = stem(exe);
          norm(st, ns, sizeof(ns));
          g_free(st);
          s = MAX(match_score(query, e->d_name), match_score(query, exe));
          if (!s)
            s = name_affinity(ns, query) * 150;
          if (s > best_score) {
            g_free(best_path);
            best_path = exe;
            best_score = s;
            best_plat = p;
          } else {
            g_free(exe);
          }
          continue;
        }
        if (!ext_in(e->d_name, p->exts))
          continue;
        s = match_score(query, e->d_name);
        if (s > best_score) {
          char *path = g_build_filename(dir, e->d_name, NULL);
          g_free(best_path);
          best_path = path;
          best_score = s;
          best_plat = p;
        }
      }
      closedir(d);
    }
    g_free(dir);
  }
  if (best_path && found_plat)
    *found_plat = best_plat;
  return best_path;
}

static gboolean status_idle(gpointer data) {
  gtk_label_set_text(GTK_LABEL(statuslbl), data);
  g_free(data);
  return G_SOURCE_REMOVE;
}

static void status(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (headless) {
    char *m = g_strdup_vprintf(fmt, ap);
    puts(m);
    g_free(m);
  } else {
    g_idle_add(status_idle, g_strdup_vprintf(fmt, ap));
  }
  va_end(ap);
}

static void set_controls(gboolean active) {
  busy = !active;
  if (headless)
    return;
  if (!active)
    gtk_window_set_focus(GTK_WINDOW(win), NULL);
  gtk_widget_set_sensitive(button, active);
  gtk_widget_set_sensitive(entry, active);
  if (setup_check)
    gtk_widget_set_sensitive(setup_check, active);
  if (turbo_check)
    gtk_widget_set_sensitive(turbo_check, active);
  if (ignore_cache_check)
    gtk_widget_set_sensitive(ignore_cache_check, active);
  for (size_t i = 0; i < G_N_ELEMENTS(radios); i++)
    if (radios[i])
      gtk_widget_set_sensitive(radios[i], active);
  if (active)
    gtk_widget_grab_focus(entry);
}

static char *find_dos_setup(const char *rom) {
  char *dir = g_path_get_dirname(rom);
  GDir *d = g_dir_open(dir, 0, NULL);
  const char *n;
  char *found = NULL;
  size_t found_rank = 0;
  static const char *names[] = {"setup", "setsound", "sndsetup", "sound",
                                "config"};
  if (!d) {
    g_free(dir);
    return NULL;
  }
  while ((n = g_dir_read_name(d))) {
    char *p, *st, ns[64];
    if (!ext_in(n, " exe com bat "))
      continue;
    st = stem(n);
    norm(st, ns, sizeof(ns));
    g_free(st);
    for (size_t i = 0; i < G_N_ELEMENTS(names) && (!found || i < found_rank);
         i++) {
      if (strcmp(ns, names[i]))
        continue;
      p = g_build_filename(dir, n, NULL);
      if (dos_file_ok(p)) {
        g_free(found);
        found = p;
        found_rank = i;
      } else {
        g_free(p);
      }
      break;
    }
  }
  g_dir_close(d);
  g_free(dir);
  return found;
}

typedef struct {
  char *exe;
  char *args;
} BatStep;

static void bat_step_free(gpointer p) {
  BatStep *s = p;
  g_free(s->exe);
  g_free(s->args);
  g_free(s);
}

static char *dos_resolve_cmd(const char *dir, const char *cmd) {
  static const char *exts[] = {"", ".com", ".exe", ".bat"};
  char *clean = g_strdup(cmd);
  char *slash;
  for (char *p = clean; *p; p++)
    if (*p == '\\')
      *p = '/';
  slash = strrchr(clean, '/');
  const char *base = slash ? slash + 1 : clean;
  char *sub = slash ? g_strndup(clean, (gsize)(slash - clean)) : NULL;
  char *search_dir = (sub && sub[0] && sub[1] != ':')
                         ? g_build_filename(dir, sub, NULL)
                         : g_strdup(dir);
  GDir *d = g_dir_open(search_dir, 0, NULL);
  char *found = NULL;
  if (d) {
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    const char *n;
    while ((n = g_dir_read_name(d)))
      g_ptr_array_add(names, g_strdup(n));
    g_dir_close(d);
    for (size_t e = 0; e < G_N_ELEMENTS(exts) && !found; e++) {
      char *target = g_strconcat(base, exts[e], NULL);
      for (guint i = 0; i < names->len; i++) {
        const char *fn = names->pdata[i];
        if (!g_ascii_strcasecmp(fn, target)) {
          char *full = g_build_filename(search_dir, fn, NULL);
          if (g_file_test(full, G_FILE_TEST_IS_REGULAR)) {
            found = full;
            break;
          }
          g_free(full);
        }
      }
      g_free(target);
    }
    g_ptr_array_free(names, TRUE);
  }
  g_free(search_dir);
  g_free(sub);
  g_free(clean);
  return found;
}

static char *bat_expand_vars(const char *line, GHashTable *vars) {
  GString *out = g_string_new(NULL);
  for (const char *p = line; *p;) {
    if (*p == '%' && isdigit((unsigned char)p[1])) {
      p += 2;
    } else if (*p == '%' && p[1] == '%') {
      g_string_append_c(out, '%');
      p += 2;
    } else if (*p == '%') {
      const char *end = strchr(p + 1, '%');
      if (end && end > p + 1) {
        char *key = g_ascii_strup(p + 1, (gssize)(end - (p + 1)));
        const char *val = g_hash_table_lookup(vars, key);
        if (val)
          g_string_append(out, val);
        g_free(key);
        p = end + 1;
        continue;
      }
      g_string_append_c(out, *p++);
    } else {
      g_string_append_c(out, *p++);
    }
  }
  return g_string_free(out, FALSE);
}

static void expand_bat_rec(const char *bat_path, GPtrArray *steps,
                           GHashTable *vars, GHashTable *visited, int depth) {
  char *data = NULL;
  char *dir;
  char **lines;
  if (depth > 8 || g_hash_table_contains(visited, bat_path))
    return;
  g_hash_table_add(visited, g_strdup(bat_path));
  if (!g_file_get_contents(bat_path, &data, NULL, NULL))
    return;
  dir = g_path_get_dirname(bat_path);
  lines = g_strsplit(data, "\n", -1);
  for (int i = 0; lines[i]; i++) {
    char *raw = g_strstrip(lines[i]);
    while (*raw == '@')
      raw++;
    while (isspace((unsigned char)*raw))
      raw++;
    if (!*raw || *raw == ':' ||
        (!g_ascii_strncasecmp(raw, "rem", 3) &&
         (!raw[3] || isspace((unsigned char)raw[3]))))
      continue;
    char *line = g_strstrip(bat_expand_vars(raw, vars));
    if (!*line) {
      g_free(line);
      continue;
    }
    char *sp = line;
    while (*sp && !isspace((unsigned char)*sp) && *sp != '=')
      sp++;
    char *kw = g_ascii_strdown(line, (gssize)(sp - line));
    char *rest = sp;
    while (isspace((unsigned char)*rest))
      rest++;
    if (!strcmp(kw, "echo") || !strcmp(kw, "cls") || !strcmp(kw, "pause") ||
        !strcmp(kw, "verify") || !strcmp(kw, "break") ||
        !strcmp(kw, "prompt") || !strcmp(kw, "path") || !strcmp(kw, "goto")) {
      g_free(kw);
      g_free(line);
      continue;
    }
    if (!strcmp(kw, "set")) {
      char *eq = strchr(rest, '=');
      if (eq && eq > rest) {
        char *k = g_ascii_strup(rest, (gssize)(eq - rest));
        g_hash_table_replace(vars, g_strstrip(k), g_strdup(eq + 1));
      }
      g_free(kw);
      g_free(line);
      continue;
    }
    if (!strcmp(kw, "cd") || !strcmp(kw, "chdir")) {
      if (*rest && strcmp(rest, ".") && strcmp(rest, "\\")) {
        char *sub = g_strdup(rest);
        for (char *p = sub; *p; p++)
          if (*p == '\\')
            *p = '/';
        char *next_dir = g_build_filename(dir, sub, NULL);
        if (g_file_test(next_dir, G_FILE_TEST_IS_DIR)) {
          g_free(dir);
          dir = next_dir;
        } else {
          g_free(next_dir);
        }
        g_free(sub);
      }
      g_free(kw);
      g_free(line);
      continue;
    }
    char *cmd_line =
        (!strcmp(kw, "call") || !strcmp(kw, "lh") || !strcmp(kw, "loadhigh"))
            ? rest
            : line;
    g_free(kw);
    if (!*cmd_line) {
      g_free(line);
      continue;
    }
    char *end_tok = cmd_line;
    while (*end_tok && !isspace((unsigned char)*end_tok))
      end_tok++;
    char *cmd = g_strndup(cmd_line, (gsize)(end_tok - cmd_line));
    char *args = g_strstrip(g_strdup(end_tok));
    char *resolved = dos_resolve_cmd(dir, cmd);
    if (resolved) {
      if (ext_in(resolved, " bat ")) {
        expand_bat_rec(resolved, steps, vars, visited, depth + 1);
        g_free(resolved);
        g_free(args);
      } else {
        BatStep *s = g_new0(BatStep, 1);
        s->exe = resolved;
        s->args = *args ? args : NULL;
        if (!s->args)
          g_free(args);
        g_ptr_array_add(steps, s);
      }
    } else {
      g_free(args);
    }
    g_free(cmd);
    g_free(line);
  }
  g_strfreev(lines);
  g_free(dir);
  g_free(data);
}

static GPtrArray *expand_bat(const char *target) {
  GPtrArray *steps = g_ptr_array_new_with_free_func(bat_step_free);
  if (ext_in(target, " bat ")) {
    GHashTable *vars =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GHashTable *visited =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    expand_bat_rec(target, steps, vars, visited, 0);
    g_hash_table_destroy(visited);
    g_hash_table_destroy(vars);
  }
  if (!steps->len && !ext_in(target, " bat ")) {
    BatStep *s = g_new0(BatStep, 1);
    s->exe = g_strdup(target);
    g_ptr_array_add(steps, s);
  }
  return steps;
}

static void close_window(GtkWindow *w) {
  gtk_window_set_focus(w, NULL);
  gtk_window_destroy(w);
}

static char *dosbox_dir(void) {
  char *d = g_build_filename(g_get_user_cache_dir(), "dosbox-x_drive", NULL);
  g_mkdir_with_parents(d, 0755);
  return d;
}

static char *dos_mount_cmd(const char *dir) {
  return strchr(dir, ' ') ? g_strdup_printf("mount c \"%s\"", dir)
                          : g_strdup_printf("mount c %s", dir);
}

static void args_add(GPtrArray *av, ...) {
  va_list ap;
  const char *arg;
  va_start(ap, av);
  while ((arg = va_arg(ap, const char *)))
    g_ptr_array_add(av, g_strdup(arg));
  va_end(ap);
}

static gboolean have_dos_helper(void) {
  char *found = g_find_program_in_path("tinyhat-dosbox");
  g_free(found);
  return found != NULL;
}

static GPtrArray *dosbox_args(const char *dir, gboolean slow) {
  GPtrArray *av = g_ptr_array_new_with_free_func(g_free);
  char *ddir = dosbox_dir(), *mnt = dos_mount_cmd(dir);
  args_add(av, "dosbox-x", "-noautoexec", "-fastlaunch", "-nopromptfolder",
           "-defaultdir", ddir, "-set", "quit warning=false", NULL);
  if (slow)
    args_add(av, "-set", DOS_SLOW_CYCLES, NULL);
  args_add(av, "-c", mnt, "-c", "c:", NULL);
  g_free(mnt);
  g_free(ddir);
  return av;
}

static GPtrArray *dos_program_args(const char *path, gboolean slow) {
  GPtrArray *av;
  char *dir, *base;
  if (have_dos_helper()) {
    av = g_ptr_array_new_with_free_func(g_free);
    args_add(av, "tinyhat-dosbox", path, NULL);
    if (slow)
      args_add(av, "-set", DOS_SLOW_CYCLES, NULL);
    return av;
  }
  dir = g_path_get_dirname(path);
  base = g_path_get_basename(path);
  av = dosbox_args(dir, slow);
  args_add(av, "-c", base, NULL);
  g_free(base);
  g_free(dir);
  return av;
}

static GPtrArray *dos_setup_args(const char *setup) {
  GPtrArray *av = dos_program_args(setup, FALSE);
  if (!have_dos_helper())
    args_add(av, "-c", "exit", NULL);
  return av;
}

static GPtrArray *dos_prompt_args(const char *dir) {
  GPtrArray *av;
  if (!have_dos_helper())
    return dosbox_args(dir, FALSE);
  av = g_ptr_array_new_with_free_func(g_free);
  args_add(av, "tinyhat-dosbox", dir, NULL);
  return av;
}

static GPtrArray *dos_game_args(const char *rom) {
  GPtrArray *av, *steps;
  char *text = NULL;
  gboolean mounts;
  if (have_dos_helper())
    return dos_program_args(rom, !turbo_on);
  mounts = ext_in(rom, " bat ") &&
           g_file_get_contents(rom, &text, NULL, NULL) &&
           strstr(text, "imgmount ");
  g_free(text);
  if (mounts)
    return dos_program_args(rom, !turbo_on);
  steps = expand_bat(rom);
  if (!steps->len) {
    g_ptr_array_free(steps, TRUE);
    return dos_program_args(rom, !turbo_on);
  }
  char *dir = g_path_get_dirname(((BatStep *)steps->pdata[0])->exe);
  av = dosbox_args(dir, !turbo_on);
  g_free(dir);
  for (guint i = 0; i < steps->len; i++) {
    BatStep *step = steps->pdata[i];
    char *base = g_path_get_basename(step->exe);
    char *line = step->args ? g_strdup_printf("%s %s", base, step->args)
                            : g_strdup(base);
    args_add(av, "-c", line, NULL);
    g_free(line);
    g_free(base);
  }
  args_add(av, "-c", "exit", NULL);
  g_ptr_array_free(steps, TRUE);
  return av;
}

static gboolean spawn_dos(GPtrArray *av, const char *dir, GPid *pid,
                          GError **err) {
  char **env = g_get_environ();
  gboolean ok;
  if (pid)
    env = g_environ_setenv(env, "TINYHAT_DOS_ASK", "1", TRUE);
  g_ptr_array_add(av, NULL);
  ok =
      g_spawn_async(dir, (char **)av->pdata, env,
                    G_SPAWN_SEARCH_PATH | (pid ? G_SPAWN_DO_NOT_REAP_CHILD : 0),
                    NULL, NULL, pid, err);
  g_strfreev(env);
  g_ptr_array_free(av, TRUE);
  return ok;
}

static char *dos_setup_for(const char *rom) {
  char *setup = find_dos_setup(rom);
  if (setup && !strcmp(setup, rom))
    g_clear_pointer(&setup, g_free);
  return setup;
}

static gboolean spawn_game_run(const char *rom, gboolean run_setup,
                               GError **err) {
  char *argv[6];
  if (!rom)
    return FALSE;
  if (!strcmp(plat->launcher, "tinyhat-emulate")) {
    argv[0] = "tinyhat-emulate";
    argv[1] = (char *)plat->dir;
    argv[2] = (char *)rom;
    argv[3] = NULL;
  } else if (!strcmp(plat->launcher, "wine")) {
    char *dir = g_path_get_dirname(rom);
    gboolean ok;
    argv[0] = "wine";
    argv[1] = (char *)rom;
    argv[2] = NULL;
    ok = g_spawn_async(dir, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
                       err);
    g_free(dir);
    return ok;
  } else if (!strcmp(plat->launcher, "tinyhat-dosbox")) {
    char *dir = g_path_get_dirname(rom);
    char *setup = run_setup ? dos_setup_for(rom) : NULL;
    gboolean ok;
    if (setup) {
      GPtrArray *av = dos_setup_args(setup);
      g_ptr_array_add(av, NULL);
      g_spawn_sync(dir, (char **)av->pdata, NULL, G_SPAWN_SEARCH_PATH, NULL,
                   NULL, NULL, NULL, NULL, NULL);
      g_ptr_array_free(av, TRUE);
      g_free(setup);
    }
    ok = spawn_dos(dos_game_args(rom), dir, NULL, err);
    g_free(dir);
    return ok;
  } else {
    argv[0] = (char *)plat->launcher;
    argv[1] = (char *)rom;
    argv[2] = NULL;
  }
  return g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
                       err);
}

static void note_played(const char *rom) {
  library_played(rom, g_get_real_time() / G_USEC_PER_SEC, 0);
}

static gboolean spawn_game(const char *rom, gboolean run_setup, GError **err) {
  if (!spawn_game_run(rom, run_setup, err))
    return FALSE;
  note_played(rom);
  return TRUE;
}

static void notify(const char *summary, const char *body) {
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  GVariant *r;
  if (!bus)
    return;
  r = g_dbus_connection_call_sync(
      bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
      "org.freedesktop.Notifications", "Notify",
      g_variant_new("(susss^as@a{sv}i)", "Homebrew Search", 0, "", summary,
                    body, (const char *const[]){NULL},
                    g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0), 8000),
      NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
  if (r)
    g_variant_unref(r);
  g_object_unref(bus);
}

#define DOS_QUICK_SECONDS 5
#define DOS_WATCH_SECONDS 40
#define DOS_QUIT_AT_ONCE 3

typedef struct {
  char *rom, *dir, *name;
  gint64 started;
  guint hide, watch;
} DosRun;

static void dos_run(DosRun *r, gboolean run_setup);

static void dos_run_free(DosRun *r) {
  g_free(r->rom);
  g_free(r->dir);
  g_free(r->name);
  g_free(r);
}

static void dos_failed(DosRun *r, GError *err) {
  char *m = g_strdup_printf("Could not start DOSBox-X: %s", err->message);
  gtk_label_set_text(GTK_LABEL(statuslbl), m);
  g_free(m);
  g_error_free(err);
  dos_run_free(r);
  gtk_widget_set_visible(win, TRUE);
  set_controls(TRUE);
}

static gboolean dos_hide(gpointer data) {
  DosRun *r = data;
  r->hide = 0;
  gtk_widget_set_visible(win, FALSE);
  return G_SOURCE_REMOVE;
}

static gboolean dos_keeps_running(gpointer data) {
  DosRun *r = data;
  r->watch = 0;
  close_window(GTK_WINDOW(win));
  return G_SOURCE_REMOVE;
}

typedef enum { DOS_CLOSE, DOS_AGAIN, DOS_PROMPT } DosChoice;

static void dos_choose(GtkWidget *dlg, DosChoice choice) {
  DosRun *r = g_object_steal_data(G_OBJECT(dlg), "run");
  GError *err = NULL;
  if (!r)
    return;
  close_window(GTK_WINDOW(dlg));
  if (choice == DOS_PROMPT) {
    if (!spawn_dos(dos_prompt_args(r->dir), r->dir, NULL, &err)) {
      dos_failed(r, err);
      return;
    }
    dos_run_free(r);
    close_window(GTK_WINDOW(win));
    return;
  }
  gtk_window_present(GTK_WINDOW(win));
  if (choice == DOS_AGAIN) {
    dos_run(r, TRUE);
    return;
  }
  dos_run_free(r);
  set_controls(TRUE);
}

static void on_dos_button(GtkButton *b, gpointer choice) {
  dos_choose(GTK_WIDGET(gtk_widget_get_root(GTK_WIDGET(b))),
             GPOINTER_TO_INT(choice));
}

static gboolean on_dos_close(GtkWindow *dlg, gpointer data) {
  (void)data;
  dos_choose(GTK_WIDGET(dlg), DOS_CLOSE);
  return TRUE;
}

static gboolean on_dos_key(GtkEventControllerKey *k, guint keyval, guint code,
                           GdkModifierType state, gpointer dlg) {
  (void)k;
  (void)code;
  (void)state;
  if (keyval != GDK_KEY_Escape)
    return FALSE;
  dos_choose(dlg, DOS_CLOSE);
  return TRUE;
}

static GtkWidget *dos_button(GtkWidget *box, const char *label,
                             DosChoice choice) {
  GtkWidget *b = gtk_button_new_with_label(label);
  g_signal_connect(b, "clicked", G_CALLBACK(on_dos_button),
                   GINT_TO_POINTER(choice));
  gtk_box_append(GTK_BOX(box), b);
  return b;
}

static void dos_ask(DosRun *r) {
  char *setup = dos_setup_for(r->rom);
  char *m = g_strdup_printf("%s did not keep running", r->name);
  char *text = g_strdup_printf(
      "%s.\n\n%s", m,
      setup ? "Other sound or graphics settings may help, or there may be "
              "another program in the same folder that starts the game."
            : "There may be another program in the same folder that starts the "
              "game.");
  GtkWidget *dlg = gtk_window_new();
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  GtkWidget *label = gtk_label_new(text), *again;
  GtkEventController *keys = gtk_event_controller_key_new();
  gtk_window_set_title(GTK_WINDOW(dlg), "Homebrew Search");
  gtk_window_set_resizable(GTK_WINDOW(dlg), FALSE);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(label), 40);
  gtk_label_set_xalign(GTK_LABEL(label), 0);
  gtk_widget_set_margin_bottom(label, 8);
  gtk_box_append(GTK_BOX(box), label);
  again = dos_button(box,
                     setup ? "Try running the setup + game again" : "Try again",
                     DOS_AGAIN);
  dos_button(box, "DOS Prompt", DOS_PROMPT);
  dos_button(box, "Close", DOS_CLOSE);
  gtk_window_set_child(GTK_WINDOW(dlg), box);
  gtk_window_set_default_widget(GTK_WINDOW(dlg), again);
  gtk_window_set_focus(GTK_WINDOW(dlg), again);
  g_object_set_data(G_OBJECT(dlg), "run", r);
  g_signal_connect(dlg, "close-request", G_CALLBACK(on_dos_close), NULL);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_dos_key), dlg);
  gtk_widget_add_controller(dlg, keys);
  gtk_label_set_text(GTK_LABEL(statuslbl), m);
  gtk_widget_set_visible(win, FALSE);
  gtk_window_present(GTK_WINDOW(dlg));
  g_free(text);
  g_free(m);
  g_free(setup);
}

static void dos_game_exited(GPid pid, int status, gpointer data) {
  DosRun *r = data;
  gboolean quick =
      have_dos_helper()
          ? WIFEXITED(status) && WEXITSTATUS(status) == DOS_QUIT_AT_ONCE
          : g_get_monotonic_time() - r->started <
                DOS_QUICK_SECONDS * G_USEC_PER_SEC;
  g_spawn_close_pid(pid);
  g_clear_handle_id(&r->hide, g_source_remove);
  g_clear_handle_id(&r->watch, g_source_remove);
  if (quick) {
    dos_ask(r);
    return;
  }
  dos_run_free(r);
  close_window(GTK_WINDOW(win));
}

static void dos_start(DosRun *r, gboolean after_setup) {
  GError *err = NULL;
  GPid pid;
  char *m = g_strdup_printf(
      after_setup ? "Setup is done, starting %s" : "Starting %s", r->name);
  gtk_label_set_text(GTK_LABEL(statuslbl), m);
  notify(m, "DOS game");
  g_free(m);
  if (!spawn_dos(dos_game_args(r->rom), r->dir, &pid, &err)) {
    dos_failed(r, err);
    return;
  }
  note_played(r->rom);
  r->started = g_get_monotonic_time();
  r->hide = g_timeout_add(after_setup ? 2000 : 0, dos_hide, r);
  r->watch = g_timeout_add_seconds(DOS_WATCH_SECONDS, dos_keeps_running, r);
  g_child_watch_add(pid, dos_game_exited, r);
}

static void dos_setup_exited(GPid pid, int status, gpointer data) {
  (void)status;
  g_spawn_close_pid(pid);
  dos_start(data, TRUE);
}

static void dos_run(DosRun *r, gboolean run_setup) {
  char *setup = run_setup ? dos_setup_for(r->rom) : NULL;
  GError *err = NULL;
  GPid pid;
  set_controls(FALSE);
  if (!setup) {
    dos_start(r, FALSE);
    return;
  }
  char *base = g_path_get_basename(setup);
  char *m = g_strdup_printf("Running %s, the game starts afterwards", base);
  gtk_label_set_text(GTK_LABEL(statuslbl), m);
  g_free(m);
  g_free(base);
  if (spawn_dos(dos_setup_args(setup), r->dir, &pid, &err))
    g_child_watch_add(pid, dos_setup_exited, r);
  else
    dos_failed(r, err);
  g_free(setup);
}

static void launch_free(Launch *l) {
  if (!l)
    return;
  g_free(l->rom);
  g_free(l->query);
  if (l->search_results)
    g_ptr_array_free(l->search_results, TRUE);
  g_free(l);
}

static gboolean launch_idle(gpointer data) {
  Launch *l = data;
  GError *err = NULL;
  if (!l || !l->rom) {
    launch_free(l);
    set_controls(TRUE);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(plat->launcher, "tinyhat-dosbox")) {
    DosRun *r = g_new0(DosRun, 1);
    r->rom = g_strdup(l->rom);
    r->dir = g_path_get_dirname(l->rom);
    r->name = g_path_get_basename(l->rom);
    if (l->query)
      index_add(l->query, l->rom, plat);
    if (l->query && l->search_results && l->search_results->len)
      search_cache_save(l->query, l->search_results);
    dos_run(r, l->run_setup);
    launch_free(l);
    return G_SOURCE_REMOVE;
  }
  if (spawn_game(l->rom, l->run_setup, &err)) {
    char *b = g_path_get_basename(l->rom);
    char *summary = g_strdup_printf("Starting %s", b);
    char *body = g_strdup_printf("%s game", plat->name);
    if (l->query)
      index_add(l->query, l->rom, plat);
    if (l->query && l->search_results && l->search_results->len)
      search_cache_save(l->query, l->search_results);
    notify(summary, body);
    g_free(summary);
    g_free(body);
    g_free(b);
    launch_free(l);
    close_window(GTK_WINDOW(win));
    return G_SOURCE_REMOVE;
  }
  {
    char *m = g_strdup_printf("Could not start the emulator: %s", err->message);
    gtk_label_set_text(GTK_LABEL(statuslbl), m);
    g_free(m);
    g_error_free(err);
  }
  launch_free(l);
  set_controls(TRUE);
  return G_SOURCE_REMOVE;
}

static void finish(char *rom, const char *query, gboolean run_setup,
                   GPtrArray *search_results) {
  Launch *l = g_new0(Launch, 1);
  l->rom = rom;
  l->query = g_strdup(query);
  l->run_setup = run_setup;
  l->search_results = search_results;
  if (headless) {
    GError *err = NULL;
    play_ok = rom && spawn_game(rom, run_setup, &err);
    if (rom && !play_ok) {
      fprintf(stderr, "tinyhat-play: could not start the emulator: %s\n",
              err->message);
      g_error_free(err);
    } else if (play_ok) {
      if (query)
        index_add(query, rom, plat);
      if (query && search_results && search_results->len)
        search_cache_save(query, search_results);
    }
    launch_free(l);
  } else {
    g_idle_add(launch_idle, l);
  }
}

typedef struct {
  GString *buf;
  FILE *fp;
  size_t got, max;
} Sink;

static size_t sink_write(char *ptr, size_t size, size_t nmemb, void *ud) {
  Sink *s = ud;
  size_t n = size * nmemb;
  if (s->got + n > s->max || (s->buf && memchr(ptr, 0, n)))
    return 0;
  s->got += n;
  if (s->buf)
    g_string_append_len(s->buf, ptr, (gssize)n);
  else if (fwrite(ptr, 1, n, s->fp) != n)
    return 0;
  return n;
}

static void share_lock_cb(CURL *c, curl_lock_data data, curl_lock_access access,
                          void *ud) {
  (void)c;
  (void)access;
  (void)ud;
  g_mutex_lock(&share_lock[data]);
}

static void share_unlock_cb(CURL *c, curl_lock_data data, void *ud) {
  (void)c;
  (void)ud;
  g_mutex_unlock(&share_lock[data]);
}

static void sink_reset(Sink *s) {
  s->got = 0;
  if (s->buf) {
    g_string_truncate(s->buf, 0);
  } else if (s->fp) {
    fflush(s->fp);
    rewind(s->fp);
    if (ftruncate(fileno(s->fp), 0) != 0)
      s->got = s->max;
  }
}

static void setup_handle(CURL *c) {
  curl_easy_setopt(c, CURLOPT_USERAGENT, UA);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 512L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
  curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sink_write);
  curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");
  if (share)
    curl_easy_setopt(c, CURLOPT_SHARE, share);
}

static CURL *new_handle(void) {
  CURL *c = curl_easy_init();
  if (c)
    setup_handle(c);
  return c;
}

static CURL *thread_handle(void) {
  static GPrivate handle = G_PRIVATE_INIT(curl_easy_cleanup);
  CURL *c = g_private_get(&handle);
  if (!c) {
    c = curl_easy_init();
    if (!c)
      return NULL;
    g_private_set(&handle, c);
  }
  curl_easy_reset(c);
  setup_handle(c);
  return c;
}

static int host_busy;

static int fetch_with(CURL *c, const char *url, const char *post,
                      struct curl_slist *hdr, Sink *s, char **effective) {
  long code = 0;
  CURLcode rc;
  char *eff = NULL, *host = url_site(url);
  struct curl_slist *all = NULL, *it;
  gint64 wait = 0;
  g_mutex_lock(&host_lock);
  gboolean limited =
      host && host_limited && g_hash_table_contains(host_limited, host);
  if (host && host_last && !limited) {
    gint64 *last = g_hash_table_lookup(host_last, host);
    gint64 gap = host_is(host, "duckduckgo.com") ? 4000000 : 500000;
    gint64 now = g_get_monotonic_time(), *start = g_new(gint64, 1);
    wait = last ? MAX(0, *last + gap - now) : 0;
    *start = now + wait;
    g_hash_table_replace(host_last, g_strdup(host), start);
  }
  g_mutex_unlock(&host_lock);
  if (limited) {
    g_free(host);
    return 0;
  }
  if (wait > 0)
    g_usleep((gulong)wait);
  for (it = hdr; it; it = it->next)
    all = curl_slist_append(all, it->data);
  all = curl_slist_append(all, "Pragma:");
  all = curl_slist_append(all, "Expect:");
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, s);
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, all);
  if (post)
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, post);
  else
    curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
  rc = curl_easy_perform(c);
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  if (code == 429 || code == 503) {
    g_usleep(1500000);
    sink_reset(s);
    if (s->got == 0) {
      rc = curl_easy_perform(c);
      curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    }
  }
  curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
  g_mutex_lock(&host_lock);
  if (host && host_last) {
    gint64 *last = g_hash_table_lookup(host_last, host);
    if (last)
      *last = MAX(*last, g_get_monotonic_time());
    if (code == 429 || (code == 503 && ++host_busy >= 4))
      g_hash_table_add(host_limited, g_strdup(host));
  }
  g_mutex_unlock(&host_lock);
  g_free(host);
  if (effective)
    *effective = g_strdup(eff ? eff : url);
  curl_slist_free_all(all);
  return rc == CURLE_OK && code >= 200 && code < 300;
}

static int fetch(const char *url, const char *post, Sink *s, char **effective) {
  CURL *c = thread_handle();
  return c ? fetch_with(c, url, post, NULL, s, effective) : 0;
}

static curl_off_t remote_size(const char *url) {
  CURL *c = new_handle();
  curl_off_t len = -1;
  CURLcode rc;
  if (!c)
    return -1;
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
  rc = curl_easy_perform(c);
  if (rc == CURLE_OK)
    curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &len);
  curl_easy_cleanup(c);
  return len;
}

static int fetch_limited(const char *url, Sink *s, curl_off_t max) {
  CURL *c = new_handle();
  int ok;
  if (!c)
    return 0;
  curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, max);
  if (held_demo)
    curl_easy_setopt(
        c, CURLOPT_TIMEOUT,
        (long)MAX(1, (held_until - g_get_monotonic_time()) / G_USEC_PER_SEC));
  ok = fetch_with(c, url, NULL, NULL, s, NULL);
  curl_easy_cleanup(c);
  return ok;
}

typedef struct {
  GString *page;
  char *effective;
} Prefetched;

static void prefetched_free(gpointer p) {
  Prefetched *f = p;
  if (f->page)
    g_string_free(f->page, TRUE);
  g_free(f->effective);
  g_free(f);
}

static GString *fetch_page(const char *url, const char *post,
                           char **effective) {
  Prefetched *f = NULL;
  gpointer key = NULL;
  if (!post && prefetched &&
      g_hash_table_steal_extended(prefetched, url, &key, (gpointer *)&f)) {
    GString *page = g_steal_pointer(&f->page);
    if (effective)
      *effective = page ? g_steal_pointer(&f->effective) : NULL;
    g_free(key);
    prefetched_free(f);
    return page;
  }
  Sink s = {g_string_new(NULL), NULL, 0, MAX_PAGE};
  if (fetch(url, post, &s, effective))
    return s.buf;
  g_string_free(s.buf, TRUE);
  if (effective) {
    g_free(*effective);
    *effective = NULL;
  }
  return NULL;
}

static char *html_unescape(const char *s) {
  GString *o = g_string_new(NULL);
  while (*s) {
    if (!strncmp(s, "&amp;", 5)) {
      g_string_append_c(o, '&');
      s += 5;
    } else if (!strncmp(s, "&#x2F;", 6) || !strncmp(s, "&#47;", 5)) {
      g_string_append_c(o, '/');
      s += s[2] == 'x' ? 6 : 5;
    } else if (!strncmp(s, "&quot;", 6)) {
      g_string_append_c(o, '"');
      s += 6;
    } else {
      g_string_append_c(o, *s++);
    }
  }
  return g_string_free(o, FALSE);
}

static char *resolve(const char *base, const char *href) {
  GUri *b, *r;
  char *out;
  if (!href[0] || href[0] == '#' ||
      !g_ascii_strncasecmp(href, "javascript:", 11) ||
      !g_ascii_strncasecmp(href, "mailto:", 7))
    return NULL;
  b = g_uri_parse(base, G_URI_FLAGS_ENCODED, NULL);
  if (!b)
    return NULL;
  r = g_uri_parse_relative(b, href, G_URI_FLAGS_ENCODED, NULL);
  g_uri_unref(b);
  if (!r)
    return NULL;
  if (g_strcmp0(g_uri_get_scheme(r), "http") &&
      g_strcmp0(g_uri_get_scheme(r), "https")) {
    g_uri_unref(r);
    return NULL;
  }
  out = g_uri_to_string(r);
  g_uri_unref(r);
  return out;
}

static char *url_host(const char *url) {
  GUri *u = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
  char *h = NULL;
  if (u) {
    h = g_ascii_strdown(g_uri_get_host(u) ? g_uri_get_host(u) : "", -1);
    g_uri_unref(u);
  }
  return h;
}

static int host_is(const char *host, const char *domain) {
  size_t hl = strlen(host), dl = strlen(domain);
  return hl >= dl && !strcmp(host + hl - dl, domain) &&
         (hl == dl || host[hl - dl - 1] == '.');
}

static int skip_host(const char *url) {
  char *h = url_host(url);
  int skip = !h || !h[0] || host_is(h, "duckduckgo.com") ||
             host_is(h, "bsky.app");
  g_free(h);
  return skip;
}

static char *url_filename(const char *url) {
  GUri *u = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
  char *name = NULL;
  if (u) {
    char *path = g_uri_unescape_string(g_uri_get_path(u), NULL);
    if (path) {
      name = g_path_get_basename(path);
      g_free(path);
    }
    g_uri_unref(u);
  }
  return name;
}

static char *github_raw(const char *url) {
  char *h = url_host(url), *out = NULL;
  const char *blob;
  if (h && !strcmp(h, "github.com") && (blob = strstr(url, "/blob/"))) {
    out = g_strdup_printf("%.*s/raw/%s", (int)(blob - url), url, blob + 6);
  }
  g_free(h);
  return out ? out : g_strdup(url);
}

static char *json_string(const char **pp) {
  GString *o = g_string_new(NULL);
  const char *p = *pp + 1;
  while (*p && *p != '"') {
    if (*p == '\\' && p[1]) {
      p++;
      switch (*p) {
      case 'n':
        g_string_append_c(o, '\n');
        break;
      case 't':
        g_string_append_c(o, '\t');
        break;
      case 'u':
        g_string_append_c(o, '?');
        for (int i = 0; i < 4 && isxdigit((unsigned char)p[1]); i++)
          p++;
        break;
      default:
        g_string_append_c(o, *p);
      }
      p++;
    } else {
      g_string_append_c(o, *p++);
    }
  }
  *pp = *p ? p + 1 : p;
  return g_string_free(o, FALSE);
}

static char *json_top_string(const char *js, const char *key) {
  int depth = 0;
  const char *p = js;
  while (*p) {
    if (*p == '{' || *p == '[') {
      depth++;
      p++;
    } else if (*p == '}' || *p == ']') {
      depth--;
      p++;
    } else if (*p == '"') {
      char *str = json_string(&p);
      const char *q = p;
      while (isspace((unsigned char)*q))
        q++;
      if (*q == ':' && depth == 1 && !strcmp(str, key)) {
        q++;
        while (isspace((unsigned char)*q))
          q++;
        g_free(str);
        return *q == '"' ? json_string(&q) : NULL;
      }
      g_free(str);
    } else {
      p++;
    }
  }
  return NULL;
}

static char *itch_game_url(const char *url) {
  GUri *u = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
  char *h = url_host(url), *out = NULL;
  if (u && h && host_is(h, "itch.io") && strcmp(h, "itch.io") &&
      strcmp(h, "www.itch.io")) {
    const char *p = g_uri_get_path(u);
    size_t n = p && p[0] == '/' ? strcspn(p + 1, "/") : 0;
    if (n)
      out = g_strdup_printf("https://%s/%.*s", h, (int)n, p + 1);
  }
  if (u)
    g_uri_unref(u);
  g_free(h);
  return out;
}

static char *itch_csrf(const char *html) {
  GMatchInfo *mi, *vi;
  char *tok = NULL;
  GRegex *re = g_regex_new(
      "<(?:meta|input)\\s[^>]*\\bname=\"csrf_token\"[^>]*>", 0, 0, NULL);
  GRegex *vre = g_regex_new("\\b(?:value|content)=\"([^\"]+)\"", 0, 0, NULL);
  if (g_regex_match(re, html, 0, &mi)) {
    char *tag = g_match_info_fetch(mi, 0);
    if (g_regex_match(vre, tag, 0, &vi))
      tok = g_match_info_fetch(vi, 1);
    g_match_info_free(vi);
    g_free(tag);
  }
  g_match_info_free(mi);
  g_regex_unref(vre);
  g_regex_unref(re);
  return tok;
}

static char *itch_post(CURL *c, const char *url, const char *html,
                       const char *referer) {
  char *tok = itch_csrf(html), *esc, *post, *ref, *out = NULL;
  struct curl_slist *hdr;
  Sink s = {g_string_new(NULL), NULL, 0, MAX_PAGE};
  if (!tok) {
    g_string_free(s.buf, TRUE);
    return NULL;
  }
  esc = g_uri_escape_string(tok, NULL, FALSE);
  post = g_strdup_printf("csrf_token=%s", esc);
  ref = g_strdup_printf("Referer: %s", referer);
  hdr = curl_slist_append(NULL, "X-Requested-With: XMLHttpRequest");
  hdr = curl_slist_append(hdr, ref);
  if (fetch_with(c, url, post, hdr, &s, NULL))
    out = json_top_string(s.buf->str, "url");
  curl_slist_free_all(hdr);
  g_string_free(s.buf, TRUE);
  g_free(ref);
  g_free(post);
  g_free(esc);
  g_free(tok);
  return out;
}

static char *upload_ext(const char *title) {
  char **parts = g_regex_split_simple("[\\s\\[\\](),]+", title, 0, 0);
  char *ext = NULL;
  for (int i = 0; parts[i] && !ext; i++)
    if (ext_in(parts[i], plat->exts) || archive_name(parts[i]))
      ext = g_ascii_strdown(strrchr(parts[i], '.') + 1, -1);
  g_strfreev(parts);
  return ext;
}

static void itch_uploads(GPtrArray *cands, const char *html, const char *page,
                         int base) {
  const char *slug = strrchr(page, '/') + 1;
  GMatchInfo *mi;
  GRegex *re = g_regex_new("data-upload_id=\"(\\d+)\"(?:(?!data-upload_id=).)*?"
                           "<strong[^>]*\\btitle=\"([^\"]+)\"",
                           G_REGEX_DOTALL, 0, NULL);
  int i = 0;
  g_regex_match(re, html, 0, &mi);
  while (g_match_info_matches(mi)) {
    char *id = g_match_info_fetch(mi, 1), *raw = g_match_info_fetch(mi, 2);
    char *title = html_unescape(raw), *ext = upload_ext(title),
         *lower = g_ascii_strdown(title, -1);
    if (!ext && g_regex_match_simple(plat->keywords, lower, 0, 0))
      ext = g_strndup(plat->exts + 1, strcspn(plat->exts + 1, " "));
    if (ext) {
      Candidate *c = g_new0(Candidate, 1);
      c->url =
          g_strdup_printf("%s/file/%s?source=view_game&as_props=1", page, id);
      c->page = g_strdup(page);
      c->name = g_strdup_printf("%s.%s", slug, ext);
      c->direct = ext_in(c->name, plat->exts);
      c->score = base + (c->direct ? 25 : -25) - i;
      if (strstr(lower, "source"))
        c->score -= 300;
      if (g_regex_match_simple("\\b(old|beta|demo)\\b", lower, 0, 0))
        c->score -= 20;
      g_ptr_array_add(cands, c);
    }
    i++;
    g_free(lower);
    g_free(ext);
    g_free(title);
    g_free(raw);
    g_free(id);
    g_match_info_next(mi, NULL);
  }
  g_match_info_free(mi);
  g_regex_unref(re);
}

static void itch_discover(GPtrArray *cands, GHashTable *seen, const char *query,
                          const char *url) {
  char *page = itch_game_url(url), *dl;
  Sink s;
  CURL *c;
  int base;
  if (!page || g_hash_table_contains(seen, page)) {
    g_free(page);
    return;
  }
  g_hash_table_add(seen, g_strdup(page));
  base = match_score(query, strrchr(page, '/') + 1);
  if (base <= 0 || !(c = new_handle())) {
    g_free(page);
    return;
  }
  status("Looking at %s", page);
  s = (Sink){g_string_new(NULL), NULL, 0, MAX_PAGE};
  if (fetch_with(c, page, NULL, NULL, &s, NULL)) {
    if (strstr(s.buf->str, "data-upload_id=")) {
      itch_uploads(cands, s.buf->str, page, base);
    } else {
      char *endpoint = g_strdup_printf("%s/download_url", page);
      dl = itch_post(c, endpoint, s.buf->str, page);
      g_free(endpoint);
      if (dl) {
        Sink d = {g_string_new(NULL), NULL, 0, MAX_PAGE};
        if (fetch_with(c, dl, NULL, NULL, &d, NULL))
          itch_uploads(cands, d.buf->str, page, base);
        g_string_free(d.buf, TRUE);
        g_free(dl);
      }
    }
  }
  g_string_free(s.buf, TRUE);
  curl_easy_cleanup(c);
  g_free(page);
}

static char *itch_resolve(Candidate *cand) {
  CURL *c = new_handle();
  Sink s = {g_string_new(NULL), NULL, 0, MAX_PAGE};
  char *url = NULL;
  if (c && fetch_with(c, cand->page, NULL, NULL, &s, NULL))
    url = itch_post(c, cand->url, s.buf->str, cand->page);
  g_string_free(s.buf, TRUE);
  if (c)
    curl_easy_cleanup(c);
  return url;
}

static void consider(GPtrArray *cands, GHashTable *seen, const char *query,
                     const char *url, int page_score) {
  char *name, *raw;
  int direct, score;
  Candidate *c;
  if (skip_host(url) || g_str_has_suffix(url, "/"))
    return;
  name = url_filename(url);
  if (!name)
    return;
  direct = ext_in(name, plat->exts);
  if (!direct && !archive_name(name)) {
    g_free(name);
    return;
  }
  if (!strcmp(plat->dir, "dos") && !g_ascii_strncasecmp(name, "dosbox", 6) &&
      g_ascii_strncasecmp(query, "dosbox", 6)) {
    g_free(name);
    return;
  }
  score = match_score(query, name);
  if (score <= 0 && page_score > 0 &&
      (!strcmp(plat->dir, "dos") || is_windows(plat)))
    score = page_score / 2;
  g_free(name);
  if (score <= 0)
    return;
  if (g_hash_table_contains(seen, url))
    return;
  g_hash_table_add(seen, g_strdup(url));
  raw = github_raw(url);
  c = g_new0(Candidate, 1);
  c->url = raw;
  c->score = score + (direct ? 50 : 0);
  c->direct = direct;
  g_ptr_array_add(cands, c);
}

static gboolean same_page(const char *a, const char *b);

static int is_download_hop(const char *base, const char *url,
                           const char *query) {
  char *bh = url_host(base), *uh = url_host(url), *lower;
  int same = bh && uh && !strcmp(bh, uh);
  gboolean listing = bh && host_is(bh, "archive.org");
  g_free(bh);
  g_free(uh);
  if (!same || listing || same_page(base, url))
    return 0;
  char *name = url_filename(url);
  gboolean file = name && ext_in(name, " gif jpg jpeg png webp svg ico css js "
                                       "xml torrent txt pdf mp3 mp4 ");
  g_free(name);
  if (file)
    return 0;
  lower = g_ascii_strdown(url, -1);
  int ok = strstr(lower, "download") || strstr(lower, "/files") ||
           strstr(lower, "/get/") || match_score(query, url) > 0;
  g_free(lower);
  return ok;
}

static GPtrArray *extract_links(const char *html, const char *base) {
  GPtrArray *links = g_ptr_array_new_with_free_func(g_free);
  GRegex *re = g_regex_new("href\\s*=\\s*[\"']([^\"'<>]+)[\"']",
                           G_REGEX_CASELESS, 0, NULL);
  GMatchInfo *mi;
  g_regex_match(re, html, 0, &mi);
  while (g_match_info_matches(mi)) {
    char *href = g_match_info_fetch(mi, 1);
    char *un = html_unescape(href);
    char *abs = resolve(base, un);
    if (abs)
      g_ptr_array_add(links, abs);
    g_free(un);
    g_free(href);
    g_match_info_next(mi, NULL);
  }
  g_match_info_free(mi);
  g_regex_unref(re);
  return links;
}

static char *ddg_target(const char *href) {
  const char *u = strstr(href, "uddg=");
  if (u) {
    const char *end = strchr(u + 5, '&');
    char *enc = end ? g_strndup(u + 5, (gsize)(end - u - 5)) : g_strdup(u + 5);
    char *dec = g_uri_unescape_string(enc, NULL);
    g_free(enc);
    return dec;
  }
  if (!strncmp(href, "//", 2))
    return g_strconcat("https:", href, NULL);
  return g_strdup(href);
}

static char *ddg_block_path(void) {
  char *c = cache_dir();
  char *path = g_build_filename(c, "duckduckgo-limited", NULL);
  g_free(c);
  return path;
}

static gboolean ddg_recently_blocked(void) {
  char *path = ddg_block_path();
  GStatBuf st;
  gboolean recent = g_stat(path, &st) == 0 && time(NULL) - st.st_mtime < 3600;
  g_free(path);
  return recent;
}

static void ddg_mark_blocked(void) {
  char *c = cache_dir(), *path = ddg_block_path();
  ddg_blocked = TRUE;
  if (g_mkdir_with_parents(c, 0755) == 0)
    g_file_set_contents(path, "", 0, NULL);
  g_free(path);
  g_free(c);
}

static void ddg_collect(GString *page, GPtrArray *results,
                        const char *pattern) {
  if (!page)
    return;
  if (strstr(page->str, "anomaly")) {
    ddg_mark_blocked();
    return;
  }
  GRegex *re = g_regex_new(pattern, 0, 0, NULL);
  GMatchInfo *mi;
  g_regex_match(re, page->str, 0, &mi);
  while (g_match_info_matches(mi) && results->len < MAX_RESULTS) {
    char *href = g_match_info_fetch(mi, 1);
    char *un = html_unescape(href);
    char *t = ddg_target(un);
    if (t && (!strncmp(t, "http://", 7) || !strncmp(t, "https://", 8)) &&
        !skip_host(t))
      g_ptr_array_add(results, t);
    else
      g_free(t);
    g_free(un);
    g_free(href);
    g_match_info_next(mi, NULL);
  }
  g_match_info_free(mi);
  g_regex_unref(re);
}

static char *search_cache_path(const char *query) {
  char *key = index_key(query, plat), *c = cache_dir();
  char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
  char *name = g_strdup_printf("%s-%.32s", plat->dir, sum);
  char *path = g_build_filename(c, "search2", name, NULL);
  g_free(name);
  g_free(sum);
  g_free(c);
  g_free(key);
  return path;
}

static GPtrArray *search_cache_load(const char *query) {
  char *path = search_cache_path(query), *data = NULL;
  GPtrArray *results = NULL;
  GStatBuf st;
  if (g_stat(path, &st) == 0 && time(NULL) - st.st_mtime < 7 * 24 * 3600 &&
      g_file_get_contents(path, &data, NULL, NULL)) {
    char **lines = g_strsplit(data, "\n", -1);
    results = g_ptr_array_new_with_free_func(g_free);
    for (char **l = lines; *l; l++)
      if (**l)
        g_ptr_array_add(results, g_strdup(*l));
    g_strfreev(lines);
    g_free(data);
  }
  g_free(path);
  return results;
}

static void search_cache_save(const char *query, GPtrArray *results) {
  char *path = search_cache_path(query), *dir = g_path_get_dirname(path);
  GString *out = g_string_new(NULL);
  for (guint i = 0; i < results->len; i++)
    g_string_append_printf(out, "%s\n", (const char *)results->pdata[i]);
  if (g_mkdir_with_parents(dir, 0755) == 0)
    g_file_set_contents(path, out->str, (gssize)out->len, NULL);
  g_string_free(out, TRUE);
  g_free(dir);
  g_free(path);
}

static GPtrArray *ddg_search(const char *query) {
  GPtrArray *results = g_ptr_array_new_with_free_func(g_free);
  char *q = g_strdup_printf("%s %s", query, plat->search);
  char *esc = g_uri_escape_string(q, NULL, FALSE);
  char *post = g_strdup_printf("q=%s&kl=wt-wt", esc);
  GString *page = fetch_page("https://html.duckduckgo.com/html/", post, NULL);
  ddg_collect(page, results, "class=\"result__a\"[^>]*href=\"([^\"]+)\"");
  if (page)
    g_string_free(page, TRUE);
  if (results->len == 0 && !ddg_blocked) {
    page = fetch_page("https://lite.duckduckgo.com/lite/", post, NULL);
    ddg_collect(page, results, "rel=\"nofollow\" href=\"([^\"]+)\"");
    if (page)
      g_string_free(page, TRUE);
  }
  g_free(q);
  g_free(esc);
  g_free(post);
  return results;
}

static gboolean same_page(const char *a, const char *b) {
  char *ah = url_host(a), *bh = url_host(b);
  const char *ap = strstr(a, "://"), *bp = strstr(b, "://");
  gboolean same = FALSE;
  if (ah && bh && ap && bp) {
    const char *an = g_str_has_prefix(ah, "www.") ? ah + 4 : ah,
               *bn = g_str_has_prefix(bh, "www.") ? bh + 4 : bh;
    ap = strchr(ap + 3, '/');
    bp = strchr(bp + 3, '/');
    if (!strcmp(an, bn) && ap && bp) {
      size_t al = strlen(ap), bl = strlen(bp);
      while (al && ap[al - 1] == '/')
        al--;
      while (bl && bp[bl - 1] == '/')
        bl--;
      same = al == bl && !strncmp(ap, bp, al);
    }
  }
  g_free(ah);
  g_free(bh);
  return same;
}

static void dosgames_search(GPtrArray *results, const char *query) {
  char *esc = g_uri_escape_string(query, NULL, FALSE);
  char *url = g_strdup_printf("https://dosgames.com/listing.php?terms=%s", esc);
  char *eff = NULL;
  status("Searching dosgames.com for \"%s\"", query);
  GString *page = fetch_page(url, NULL, &eff);
  if (page) {
    GPtrArray *links = extract_links(page->str, eff);
    guint added = 0;
    for (guint i = 0; i < links->len && added < 4; i++) {
      const char *link = links->pdata[i];
      gboolean known = FALSE;
      if (!strstr(link, "/game/"))
        continue;
      char *name = g_strdup(strstr(link, "/game/") + strlen("/game/"));
      g_strdelimit(name, "/", ' ');
      g_strstrip(name);
      if (match_score(query, name) > 0) {
        for (guint j = 0; j < results->len && !known; j++)
          known = same_page(results->pdata[j], link);
        if (!known)
          g_ptr_array_insert(results, (gint)added++, g_strdup(link));
      }
      g_free(name);
    }
    g_ptr_array_free(links, TRUE);
    g_string_free(page, TRUE);
  }
  g_free(eff);
  g_free(url);
  g_free(esc);
}

static int title_rank(const char *query, const char *title) {
  char nq[256], nt[512];
  char *plain = g_strdup(title), *slash;
  GRegex *extra = g_regex_new(
      "[(\\[][^)\\]]*[)\\]]|\\b(ibm|pc|ms-?dos|dos|floppy|floppies|dis[ck]s?|"
      "images?|games?|version|full|original|the|[0-9.]+ ?\"|"
      "19[89][0-9]|[0-9]{5,})\\b",
      G_REGEX_CASELESS, 0, NULL);
  int rank = 0;
  while ((slash = strpbrk(plain, "/_")))
    *slash = ' ';
  char *bare = g_regex_replace_literal(extra, plain, -1, 0, " ", 0, NULL);
  char *want = g_regex_replace_literal(extra, query, -1, 0, " ", 0, NULL);
  norm(want ? want : query, nq, sizeof(nq));
  if (!nq[0])
    norm(query, nq, sizeof(nq));
  norm(bare ? bare : plain, nt, sizeof(nt));
  if (!strcmp(nq, nt))
    rank = 2;
  else if (nq[0] && g_str_has_prefix(nt, nq) && match_score(query, plain) > 0)
    rank = 1;
  g_regex_unref(extra);
  g_free(want);
  g_free(bare);
  g_free(plain);
  return rank;
}

static void archive_search(GPtrArray *results, const char *query) {
  GString *words = g_string_new(NULL);
  char **split = g_regex_split_simple("[^A-Za-z0-9]+", query, 0, 0);
  for (char **w = split; *w; w++)
    if (**w && !filler_word(*w))
      g_string_append_printf(words, "%s%s", words->len ? " AND " : "", *w);
  g_strfreev(split);
  if (words->len) {
    char *ask = g_strdup_printf(
        "title:(%s) AND mediatype:software AND NOT collection:stream_only AND "
        "(collection:softwarelibrary_msdos OR collection:floppysoftware OR "
        "subject:\"IBM PC\" OR subject:\"MS-DOS\" OR subject:DOS)",
        words->str);
    char *esc = g_uri_escape_string(ask, NULL, FALSE);
    char *url = g_strdup_printf(
        "https://archive.org/advancedsearch.php?q=%s&fl%%5B%%5D=identifier&"
        "fl%%5B%%5D=title&sort%%5B%%5D=downloads+desc&rows=100&output=json",
        esc);
    status("Searching archive.org for \"%s\"", query);
    GString *page = fetch_page(url, NULL, NULL);
    if (page) {
      GRegex *doc = g_regex_new("\\{[^{}]*\"identifier\"[^{}]*\\}", 0, 0, NULL);
      guint added = 0;
      for (int rank = 2; rank > 0; rank--) {
        GMatchInfo *mi;
        g_regex_match(doc, page->str, 0, &mi);
        for (; g_match_info_matches(mi) && added < 5;
             g_match_info_next(mi, NULL)) {
          char *js = g_match_info_fetch(mi, 0);
          char *id = json_top_string(js, "identifier"),
               *title = json_top_string(js, "title");
          if (id && title && title_rank(query, title) == rank) {
            char *link = g_strdup_printf("https://archive.org/details/%s", id);
            gboolean known = FALSE;
            for (guint j = 0; j < results->len && !known; j++)
              known = same_page(results->pdata[j], link);
            if (!known) {
              g_ptr_array_add(results, g_strdup(link));
              added++;
            }
            g_free(link);
          }
          g_free(title);
          g_free(id);
          g_free(js);
        }
        g_match_info_free(mi);
      }
      g_regex_unref(doc);
      g_string_free(page, TRUE);
    }
    g_free(url);
    g_free(esc);
    g_free(ask);
  }
  g_string_free(words, TRUE);
}

static gint cand_cmp(gconstpointer a, gconstpointer b) {
  const Candidate *x = *(Candidate *const *)a, *y = *(Candidate *const *)b;
  return y->score - x->score;
}

static void cand_free(gpointer p) {
  Candidate *c = p;
  g_free(c->url);
  g_free(c->page);
  g_free(c->name);
  g_free(c);
}

static int looks_like_html(const char *path) {
  char buf[256];
  size_t n;
  FILE *f = fopen(path, "rb");
  if (!f)
    return 1;
  n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  for (size_t i = 0; i < n; i++)
    buf[i] = (char)tolower((unsigned char)buf[i]);
  return n == 0 || strstr(buf, "<!doctype html") || strstr(buf, "<html");
}

static int is_archive(const char *path) {
  unsigned char b[8] = {0};
  FILE *f = fopen(path, "rb");
  if (!f)
    return 0;
  if (fread(b, 1, sizeof(b), f) < 4) {
    fclose(f);
    return 0;
  }
  fclose(f);
  return !memcmp(b, "PK\x03\x04", 4) || !memcmp(b, "7z\xbc\xaf", 4) ||
         !memcmp(b, "Rar!", 4) || !memcmp(b, "\x1f\x8b", 2) ||
         !memcmp(b, "BZh", 3) ||
         !memcmp(b,
                 "\xfd"
                 "7zXZ",
                 5);
}

static int tic_script_ok(const unsigned char *code, size_t n) {
  /* Tiny Hat's TIC-80 builds only the Lua and Fennel runtimes. Mirror TIC-80's
     language autodetection (the "<comment> script:" metatag parsed by
     tic_tool_metatag and used by tic_get_script) and reject carts written for
     any other runtime, which TIC-80 would otherwise feed to Lua, failing with
     a confusing "unexpected symbol" parse error. */
  static const char *comments[] = {"--", ";", "#", "//"};
  char buf[4096], needle[16];
  size_t len = MIN(n, sizeof buf - 1);
  memcpy(buf, code, len);
  buf[len] = '\0';
  for (size_t i = 0; i < len; i++)
    if (!code[i]) { /* the code chunk is zero padded */
      buf[i] = '\0';
      break;
    }
  for (size_t t = 0; t < G_N_ELEMENTS(comments); t++) {
    snprintf(needle, sizeof needle, "%.2s script:", comments[t]);
    const char *hit = strstr(buf, needle);
    if (!hit)
      continue;
    hit += strlen(needle);
    while (*hit == ' ' || *hit == '\t')
      hit++;
    int lua = !strncmp(hit, "lua", 3) && !isalnum((unsigned char)hit[3]);
    int fennel = !strncmp(hit, "fennel", 6) && !isalnum((unsigned char)hit[6]);
    return lua || fennel; /* janet, mruby, python (#) and js, wren (//) never
                             run on Tiny Hat */
  }
  return 1;
}

static int tic_cart_ok(const unsigned char *d, size_t n) {
  /* Mirror the chunk stream walk of TIC-80's tic_cart_load (src/cart.c): a
     valid raw cartridge is a run of 4-byte chunk headers whose payloads cover
     the file exactly and end with a code chunk, so plain text and other
     non-cart files are rejected. Chunk types above CHUNK_LANG (20) are
     rejected, as is a lang byte for an unsupported runtime. */
  size_t ptr = 0;
  long lang = -1;
  int has_code = 0;
  while (ptr + 4 <= n) {
    unsigned type = d[ptr] & 0x1f;
    unsigned size = d[ptr + 1] | (d[ptr + 2] << 8);
    size_t payload =
        !size && (type == 5 || type == 19) ? 0x10000 : size; /* TIC_BANK_SIZE */
    if (type > 20 || ptr + 4 + payload > n)
      return 0;
    if (type == 20) {
      if (size == 1)
        lang = d[ptr + 4];
      else
        lang = -1;
    } else if (type == 5)
      has_code = 1;
    ptr += 4 + payload;
  }
  if (ptr != n || !has_code)
    return 0;
  if (lang >= 0 && lang != 10 && lang != 14) /* 10 = lua, 14 = fennel */
    return 0;
  /* find the first code chunk again to scan its script metatag */
  ptr = 0;
  while (ptr + 4 <= n) {
    unsigned type = d[ptr] & 0x1f;
    unsigned size = d[ptr + 1] | (d[ptr + 2] << 8);
    size_t payload = !size && (type == 5 || type == 19) ? 0x10000 : size;
    if (type == 5) {
      size_t left = n - (ptr + 4);
      return tic_script_ok(d + ptr + 4, MIN(payload, left));
    }
    ptr += 4 + payload;
  }
  return 0;
}

static int pe_header_ok(const char *path, int want_pe) {
  unsigned char b[0x40];
  uint32_t off;
  unsigned char sig[4] = {0};
  FILE *f = fopen(path, "rb");
  if (!f)
    return 0;
  if (fread(b, 1, sizeof(b), f) < sizeof(b) || memcmp(b, "MZ", 2)) {
    fclose(f);
    return 0;
  }
  unsigned char stub[256] = {0};
  size_t sn = fread(stub, 1, sizeof(stub) - 1, f);
  for (size_t i = 0; i + 18 <= sn; i++) {
    if (!memcmp(stub + i, "run in DOS mode", 15)) {
      fclose(f);
      return want_pe == 1;
    }
  }
  off = (uint32_t)b[0x3c] | ((uint32_t)b[0x3d] << 8) |
        ((uint32_t)b[0x3e] << 16) | ((uint32_t)b[0x3f] << 24);
  if (off >= 0x40 && fseek(f, (long)off, SEEK_SET) == 0 &&
      fread(sig, 1, 4, f) >= 2) {
    int os = fseek(f, (long)off + 0x36, SEEK_SET) == 0 ? fgetc(f) : EOF;
    fclose(f);
    if (!memcmp(sig, "PE\0\0", 4))
      return want_pe == 1;
    if (!memcmp(sig, "NE", 2))
      return want_pe == (os == 1 ? 0 : 2);
    /* LE/LX are used by DOS/4GW extenders, so allow them for DOS */
    return !want_pe;
  }
  fclose(f);
  return !want_pe;
}

static int iso_ok(const char *path) {
  char b[5];
  FILE *f = fopen(path, "rb");
  int ok = f && fseek(f, 0x8001, SEEK_SET) == 0 && fread(b, 1, 5, f) == 5 &&
           !memcmp(b, "CD001", 5);
  if (f)
    fclose(f);
  return ok;
}

static void dos_program_names(const char *dir, int depth, GHashTable *names) {
  GDir *d = depth < 4 ? g_dir_open(dir, 0, NULL) : NULL;
  const char *n;
  gboolean rtm32 = FALSE;
  if (!d)
    return;
  while (!rtm32 && (n = g_dir_read_name(d)))
    rtm32 = !g_ascii_strcasecmp(n, "32rtm.exe");
  g_dir_rewind(d);
  while ((n = g_dir_read_name(d))) {
    char *p = g_build_filename(dir, n, NULL);
    if (g_file_test(p, G_FILE_TEST_IS_SYMLINK)) {
    } else if (g_file_test(p, G_FILE_TEST_IS_DIR)) {
      dos_program_names(p, depth + 1, names);
    } else if (ext_in(n, " com ") ||
               (ext_in(n, " exe ") && (rtm32 || pe_header_ok(p, 0)))) {
      g_hash_table_add(names, g_ascii_strdown(n, -1));
      g_hash_table_add(names, g_ascii_strdown(n, (gssize)strlen(n) - 4));
    }
    g_free(p);
  }
  g_dir_close(d);
}

static gboolean bat_names_program(const char *bat, GHashTable *names,
                                  int depth) {
  char *text = NULL, *dir;
  char **lines;
  gboolean found = FALSE;
  if (depth > 4 || !g_file_get_contents(bat, &text, NULL, NULL))
    return FALSE;
  dir = g_path_get_dirname(bat);
  lines = g_strsplit_set(text, "\r\n", -1);
  for (int i = 0; lines[i] && !found; i++) {
    char **words = g_strsplit_set(lines[i], " \t\x1a@\"<>|=,;", -1);
    gboolean first = TRUE;
    for (int j = 0; words[j] && !found; j++) {
      const char *w = words[j], *sep = strrchr(w, '\\');
      char *base;
      if (!*w)
        continue;
      if (first && (!g_ascii_strcasecmp(w, "rem") ||
                    !g_ascii_strncasecmp(w, "echo", 4) || *w == ':'))
        break;
      first = FALSE;
      base = g_ascii_strdown(sep ? sep + 1 : w, -1);
      found = g_hash_table_contains(names, base);
      g_free(base);
      if (!found) {
        char *next = dos_resolve_cmd(dir, w);
        found = next && ext_in(next, " bat ") && strcmp(next, bat) &&
                bat_names_program(next, names, depth + 1);
        g_free(next);
      }
    }
    g_strfreev(words);
  }
  g_strfreev(lines);
  g_free(dir);
  g_free(text);
  return found;
}

static int bat_ok(const char *path) {
  char *text = NULL, *dir;
  GHashTable *names;
  int ok = g_file_get_contents(path, &text, NULL, NULL) &&
           strstr(text, "imgmount ") != NULL;
  g_free(text);
  if (ok)
    return 1;
  dir = g_path_get_dirname(path);
  names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  dos_program_names(dir, 0, names);
  ok = bat_names_program(path, names, 0);
  g_hash_table_destroy(names);
  g_free(dir);
  return ok;
}

static int dos_file_ok(const char *path) {
  if (ext_in(path, " bat "))
    return bat_ok(path);
  if (ext_in(path, " exe "))
    return pe_header_ok(path, 0);
  if (ext_in(path, " iso "))
    return iso_ok(path);
  return 1;
}

static int pe_runs(const char *path) {
  unsigned char h[6];
  unsigned int off = 0;
  unsigned int machine;
  FILE *f = fopen(path, "rb");
  if (!f)
    return 0;
  int ok = fseek(f, 0x3c, SEEK_SET) == 0 && fread(h, 1, 4, f) == 4;
  if (ok) {
    off = h[0] | h[1] << 8 | h[2] << 16 | (unsigned int)h[3] << 24;
    ok = off < 0x100000 && fseek(f, off, SEEK_SET) == 0 &&
         fread(h, 1, 6, f) == 6 && !memcmp(h, "PE\0\0", 4);
  }
  fclose(f);
  if (!ok)
    return 0;
  machine = h[4] | h[5] << 8;
  if (!strcmp(plat->dir, "win32"))
    return machine == 0x14c;
  return machine == 0x14c || machine == 0x8664;
}

static int rom_ok(const char *path) {
  unsigned char b[0x110];
  size_t n;
  FILE *f;
  if (looks_like_html(path) || !(f = fopen(path, "rb")))
    return 0;
  n = fread(b, 1, sizeof(b), f);
  fclose(f);
  if (!strcmp(plat->dir, "chip8"))
    return n >= 2 && memcmp(b, "\x89PNG", 4) && memcmp(b, "GIF8", 4) &&
           memcmp(b, "%PDF", 4) && memcmp(b, "PK\x03\x04", 4);
  if (n < sizeof(b) || !memcmp(b, "\xff\xd8\xff", 3) ||
      !memcmp(b, "\x89PNG", 4) || !memcmp(b, "GIF8", 4) ||
      !memcmp(b, "%PDF", 4))
    return 0;
  if (!strcmp(plat->dir, "tic80")) {
    /* zip carts are extracted by install(), and the inner cart is
       validated here, so a zip file is accepted as a cartridge */
    if (!memcmp(b, "PK\x03\x04", 4))
      return 1;
    size_t full;
    if (!(f = fopen(path, "rb")))
      return 0;
    fseek(f, 0, SEEK_END);
    full = ftell(f);
    rewind(f);
    unsigned char *all =
        full && full <= (gsize)plat->max ? g_malloc(full) : NULL;
    size_t got = all ? fread(all, 1, full, f) : 0;
    fclose(f);
    int ok = all && got == full && tic_cart_ok(all, got);
    g_free(all);
    return ok;
  }
  if (is_windows(plat))
    return pe_header_ok(path, win_kind()) && (win_kind() == 2 || pe_runs(path));
  if (!strcmp(plat->dir, "dos"))
    return dos_file_ok(path);
  if (!strcmp(plat->dir, "gba"))
    return b[0xb2] == 0x96;
  if (!strcmp(plat->dir, "nes") && ext_in(path, " nes "))
    return !memcmp(b, "NES\x1a", 4);
  if (!strcmp(plat->dir, "genesis") && !ext_in(path, " smd ")) {
    for (size_t i = 0x100; i + 4 <= sizeof(b); i++)
      if (!memcmp(b + i, "SEGA", 4))
        return 1;
    return 0;
  }
  return 1;
}

static char *find_rom_in(const char *dir, const char *query) {
  GDir *d = g_dir_open(dir, 0, NULL);
  const char *n;
  char *best = NULL;
  int best_score = -1;
  if (!d)
    return NULL;
  while ((n = g_dir_read_name(d))) {
    char *p = g_build_filename(dir, n, NULL);
    char *hit = NULL;
    int s;
    if (g_file_test(p, G_FILE_TEST_IS_SYMLINK)) {
      g_free(p);
      continue;
    }
    if (g_file_test(p, G_FILE_TEST_IS_DIR)) {
      hit = find_rom_in(p, query);
      g_free(p);
      p = hit;
    } else if (!ext_in(n, plat->exts) || !rom_ok(p)) {
      g_free(p);
      continue;
    }
    if (!p)
      continue;
    s = match_score(query, p);
    if (s > best_score) {
      g_free(best);
      best = p;
      best_score = s;
    } else {
      g_free(p);
    }
  }
  g_dir_close(d);
  return best;
}

static int remove_tree(const char *path) {
  GDir *d = g_dir_open(path, 0, NULL);
  const char *n;
  if (d) {
    while ((n = g_dir_read_name(d))) {
      char *p = g_build_filename(path, n, NULL);
      if (g_file_test(p, G_FILE_TEST_IS_DIR) &&
          !g_file_test(p, G_FILE_TEST_IS_SYMLINK))
        remove_tree(p);
      else
        unlink(p);
      g_free(p);
    }
    g_dir_close(d);
  }
  return rmdir(path);
}

static int move_file(const char *src, const char *dst) {
  char *data = NULL;
  gsize len = 0;
  int ok;
  if (!rename(src, dst))
    return 1;
  if (!g_file_get_contents(src, &data, &len, NULL))
    return 0;
  ok = g_file_set_contents(dst, data, (gssize)len, NULL);
  g_free(data);
  if (ok)
    unlink(src);
  return ok;
}

static int same_name(const char *ns, const char *name) {
  char nw[256];
  if (!name)
    return 0;
  norm(name, nw, sizeof(nw));
  return nw[0] && (!strcmp(ns, nw) || (strlen(ns) == 8 && !strncmp(ns, nw, 8)));
}

static int name_affinity(const char *a, const char *b) {
  char nb[256];
  size_t la, lb, pre = 0;
  if (!a || !b)
    return 0;
  norm(b, nb, sizeof(nb));
  la = strlen(a);
  lb = strlen(nb);
  if (la < 3 || lb < 3)
    return 0;
  if ((la >= 4 && strstr(nb, a)) || (lb >= 4 && strstr(a, nb)))
    return 2;
  while (pre < la && pre < lb && a[pre] == nb[pre])
    pre++;
  return pre >= 4 || (la == 3 && pre == la) ? 1 : 0;
}

static int dos_junk(const char *ns) {
  static const char *prefixes[] = {
      "setup",   "install",  "setsound", "sndsetup", "catalog",  "order",
      "readme",  "manual",   "uninst",   "dos4gw",   "cwsdpmi",  "univbe",
      "pkunzip", "pkunzjr",  "loadfix",  "mpscopy",  "apogee",   "vendor",
      "info",    "register", "ordrfrm",  "ordform",  "help",     "hints",
      "deice",   "loadpats", "unzip",    "mouse",    "config",   "soundset",
      "crack",   "exist",    "makepath", "resetdsk", "bootdisk", "ssetup",
      "hinstal", "hdinstal", "instgame", "insth",    "instruct", "32rtm"};
  for (size_t i = 0; i < G_N_ELEMENTS(prefixes); i++)
    if (!strncmp(ns, prefixes[i], strlen(prefixes[i])))
      return 1;
  return g_str_has_suffix(ns, "crk") || g_str_has_suffix(ns, "hint");
}

static void dos_scan(const char *dir, int depth, const char *game,
                     const char *query, char **best, int *best_rank,
                     int *best_depth) {
  GDir *d = g_dir_open(dir, 0, NULL);
  char *folder = g_path_get_basename(dir);
  const char *n;
  if (!d) {
    g_free(folder);
    return;
  }
  while ((n = g_dir_read_name(d))) {
    char *p = g_build_filename(dir, n, NULL), *st, ns[64];
    int rank;
    if (g_file_test(p, G_FILE_TEST_IS_SYMLINK)) {
      g_free(p);
      continue;
    }
    if (g_file_test(p, G_FILE_TEST_IS_DIR)) {
      if (strcmp(n, "__MACOSX"))
        dos_scan(p, depth + 1, game, query, best, best_rank, best_depth);
      g_free(p);
      continue;
    }
    if (is_windows(plat))
      rank = ext_in(n, " exe ") ? 10 : 0;
    else
      rank = ext_in(n, " bat ")   ? 10
             : ext_in(n, " exe ") ? 20
             : ext_in(n, " com ") ? 30
                                  : 0;
    st = stem(n);
    norm(st, ns, sizeof(ns));
    g_free(st);
    if (!rank || dos_junk(ns)) {
      g_free(p);
      continue;
    }
    if ((is_windows(plat) && !pe_header_ok(p, win_kind())) ||
        (!strcmp(plat->dir, "dos") && !dos_file_ok(p))) {
      g_free(p);
      continue;
    }
    int aff = MAX(
        name_affinity(ns, game),
        MAX(name_affinity(ns, query), depth ? name_affinity(ns, folder) : 0));
    if (same_name(ns, game) || same_name(ns, query) ||
        (depth && same_name(ns, folder)) || (ext_in(n, " bat ") && aff == 2))
      rank = 0;
    else if (!strcmp(ns, "go") || !strcmp(ns, "play") || !strcmp(ns, "start") ||
             !strcmp(ns, "run") || !strcmp(ns, "game"))
      rank = 3;
    else if (aff == 2)
      rank = 5;
    else if (name_affinity(ns, game) || name_affinity(ns, query) ||
             (depth && name_affinity(ns, folder)))
      rank += -2;
    else if (!strcmp(ns, "sierra") && rank > 15)
      rank = 15;
    if (g_str_has_prefix(ns, "intro") && rank >= 10)
      rank += 40;
    if (!*best || rank < *best_rank ||
        (rank == *best_rank &&
         (depth < *best_depth ||
          (depth == *best_depth && strcmp(p, *best) < 0)))) {
      g_free(*best);
      *best = p;
      *best_rank = rank;
      *best_depth = depth;
    } else {
      g_free(p);
    }
  }
  g_dir_close(d);
  g_free(folder);
}

static void dos_folder_name(const char *game, const char *query, char *out,
                            size_t n) {
  static const char *filler[] = {
      "dosbox", "msdos", "dos",      "shareware", "freeware", "sw", "full",
      "game",   "games", "download", "setup",     "install",  "the"};
  GString *kept = g_string_new(NULL);
  char **words =
      game ? g_regex_split_simple("[^A-Za-z0-9]+", game, 0, 0) : NULL;
  for (int i = 0; words && words[i]; i++) {
    char w[64];
    gboolean drop = FALSE;
    norm(words[i], w, sizeof(w));
    for (size_t j = 0; j < G_N_ELEMENTS(filler) && !drop; j++)
      drop = !strcmp(w, filler[j]);
    if (strlen(w) >= 5 && strspn(w, "0123456789") == strlen(w))
      drop = TRUE;
    if (!drop &&
        !(strlen(w) == 4 && (!strncmp(w, "19", 2) || !strncmp(w, "20", 2)) &&
          isdigit((unsigned char)w[2]) && isdigit((unsigned char)w[3])))
      g_string_append(kept, w);
  }
  g_strfreev(words);
  norm(kept->len >= 3 ? kept->str : query, out, n);
  g_string_free(kept, TRUE);
}

static char *find_disc(const char *dir, int depth) {
  GDir *d = depth < 4 ? g_dir_open(dir, 0, NULL) : NULL;
  char *cue = NULL, *iso = NULL, *sub = NULL;
  const char *n;
  if (!d)
    return NULL;
  while ((n = g_dir_read_name(d))) {
    char *p = g_build_filename(dir, n, NULL);
    if (g_file_test(p, G_FILE_TEST_IS_SYMLINK)) {
      g_free(p);
    } else if (g_file_test(p, G_FILE_TEST_IS_DIR)) {
      if (!sub && strcmp(n, "__MACOSX"))
        sub = find_disc(p, depth + 1);
      g_free(p);
    } else if (!cue && ext_in(n, " cue ")) {
      cue = p;
    } else if (!iso && ext_in(n, " iso ") && iso_ok(p)) {
      iso = p;
    } else {
      g_free(p);
    }
  }
  g_dir_close(d);
  if (cue) {
    g_free(iso);
    g_free(sub);
    return cue;
  }
  if (iso) {
    g_free(sub);
    return iso;
  }
  return sub;
}

static char *dos_path(const char *rel) {
  char *r = g_strdup(rel);
  for (char *q = r; *q; q++)
    if (*q == '/')
      *q = '\\';
  return r;
}

static char *write_play_bat(const char *target, const char *disc_rel,
                            char drive, const char *prog_rel) {
  GString *b = g_string_new("@echo off\r\n");
  char *disc = dos_path(disc_rel), *path;
  g_string_append_printf(b, "imgmount d %s -t iso\r\n", disc);
  if (drive == 'd')
    g_string_append(b, "d:\r\n");
  if (prog_rel) {
    char *prog = dos_path(prog_rel), *slash = strrchr(prog, '\\');
    if (slash) {
      *slash = '\0';
      g_string_append_printf(b, drive == 'd' ? "cd \\%s\r\n" : "cd %s\r\n",
                             prog);
      g_string_append_printf(b, "%s\r\n", slash + 1);
    } else {
      g_string_append_printf(b, "%s\r\n", prog);
    }
    g_free(prog);
  } else {
    g_string_append(b, "d:\r\ndir /w\r\n");
  }
  path = g_build_filename(target, "PLAY.BAT", NULL);
  if (!g_file_set_contents(path, b->str, (gssize)b->len, NULL)) {
    g_free(path);
    path = NULL;
  }
  g_string_free(b, TRUE);
  g_free(disc);
  return path;
}

static char *dos_target(const char *game, const char *query) {
  char *dir, *target, nm[256], base[33];
  int dos = !strcmp(plat->dir, "dos");
  size_t len = 0, lim = dos ? 8 : 32;
  dos_folder_name(game, query, nm, sizeof(nm));
  for (; nm[len] && len < lim; len++)
    base[len] = dos ? (char)toupper((unsigned char)nm[len]) : nm[len];
  base[len] = '\0';
  if (!len)
    g_strlcpy(base, "GAME", sizeof(base));
  dir = rom_dir();
  g_mkdir_with_parents(dir, 0755);
  target = g_build_filename(dir, base, NULL);
  for (char i = '2'; g_file_test(target, G_FILE_TEST_EXISTS) && i <= '9'; i++) {
    size_t k = len < lim ? len : lim - 1;
    base[k] = i;
    base[k + 1] = '\0';
    g_free(target);
    target = g_build_filename(dir, base, NULL);
  }
  g_free(dir);
  if (g_file_test(target, G_FILE_TEST_EXISTS)) {
    g_free(target);
    return NULL;
  }
  return target;
}

static int move_tree(const char *from, const char *to) {
  char *argv[] = {"cp", "-a", (char *)from, (char *)to, NULL};
  int st = 1;
  if (rename(from, to) == 0)
    return 1;
  return g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
                      NULL, &st, NULL) &&
         g_spawn_check_wait_status(st, NULL);
}

static int in_ram(const char *path, int depth) {
  char line[4096], mp[2048], type[64], opts[2048], best_type[64] = "",
                                                   best_opts[2048] = "";
  size_t best = 0;
  FILE *f = fopen("/proc/self/mountinfo", "re");
  if (!f || depth > 4) {
    if (f)
      fclose(f);
    return 0;
  }
  while (fgets(line, sizeof line, f)) {
    char *dash = strstr(line, " - ");
    size_t l;
    if (!dash || sscanf(line, "%*s %*s %*s %*s %2047s", mp) != 1 ||
        sscanf(dash + 3, "%63s %*s %2047s", type, opts) != 2)
      continue;
    l = strlen(mp);
    if (strncmp(path, mp, l) || (l > 1 && path[l] != '/' && path[l] != '\0') ||
        l < best)
      continue;
    best = l;
    g_strlcpy(best_type, type, sizeof best_type);
    g_strlcpy(best_opts, opts, sizeof best_opts);
  }
  fclose(f);
  if (!strcmp(best_type, "tmpfs") || !strcmp(best_type, "ramfs"))
    return 1;
  if (!strcmp(best_type, "overlay")) {
    char *up = strstr(best_opts, "upperdir=");
    if (up) {
      up += 9;
      up[strcspn(up, ",")] = '\0';
      return in_ram(up, depth + 1);
    }
  }
  return 0;
}

static long long meminfo(const char *key) {
  char line[256];
  long long v = -1;
  size_t n = strlen(key);
  FILE *f = fopen("/proc/meminfo", "re");
  while (f && fgets(line, sizeof line, f))
    if (!strncmp(line, key, n) && line[n] == ':') {
      v = atoll(line + n + 1) * 1024;
      break;
    }
  if (f)
    fclose(f);
  return v;
}

static long long room(const char *dir, int *ram) {
  struct statvfs v;
  char *real = realpath(dir, NULL);
  long long have = -1;
  *ram = 0;
  if (real && statvfs(real, &v) == 0)
    have = (long long)v.f_bavail * (long long)v.f_frsize;
  if (real && in_ram(real, 0)) {
    long long avail = meminfo("MemAvailable"), total = meminfo("MemTotal");
    long long reserve = MAX(96LL * MB, total / 5), spare = avail - reserve;
    *ram = 1;
    if (avail >= 0 && (have < 0 || spare < have))
      have = MAX(spare, 0);
  }
  free(real);
  return have;
}

static long long unpacked_size(const char *file) {
  struct archive *a = archive_read_new();
  struct archive_entry *e;
  long long total = 0;
  int r;
  archive_read_support_filter_all(a);
  archive_read_support_format_all(a);
  if (archive_read_open_filename(a, file, 65536) != ARCHIVE_OK) {
    archive_read_free(a);
    return -1;
  }
  while ((r = archive_read_next_header(a, &e)) == ARCHIVE_OK ||
         r == ARCHIVE_WARN) {
    if (archive_entry_size_is_set(e) && archive_entry_size(e) > 0)
      total += archive_entry_size(e);
    archive_read_data_skip(a);
  }
  if (r == ARCHIVE_FATAL)
    total = -1;
  archive_read_free(a);
  return total;
}

static int fits(const char *dir, long long need, const char *what) {
  int ram;
  long long have = room(dir, &ram);
  if (need < 0 || have < 0 || need + 8LL * MB <= have)
    return 1;
  if (ram)
    status("%s needs %lld MB, but only %lld MB of memory is free for "
           "files: Tiny Hat keeps them in memory",
           what, (need + MB - 1) / MB, have / MB);
  else
    status("%s needs %lld MB, but only %lld MB is free on the disk", what,
           (need + MB - 1) / MB, have / MB);
  return 0;
}

static int unpack(const char *file, const char *into) {
  char *argv[] = {"bsdtar", "-xf", (char *)file, "-C", (char *)into, NULL};
  int st = 1;
  g_mkdir_with_parents(into, 0700);
  {
    char *base = g_path_get_basename(file), *what;
    int ok;
    what = g_strdup_printf("Unpacking %s", base);
    ok = fits(into, unpacked_size(file), what);
    g_free(what);
    g_free(base);
    if (!ok)
      return 0;
  }
  return g_spawn_sync(NULL, argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                          G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, &st, NULL) &&
         g_spawn_check_wait_status(st, NULL);
}

static char *root_installer(const char *dir) {
  static const char *dos_installers[] = {"install.exe", "install.bat",
                                         "install.com", "setup.exe",
                                         "setup.bat",   "setup.com"};
  static const char *win_installers[] = {"setup.exe", "install.exe"};
  const char *const *names = is_windows(plat) ? win_installers : dos_installers;
  size_t count = is_windows(plat) ? G_N_ELEMENTS(win_installers)
                                  : G_N_ELEMENTS(dos_installers);
  GDir *d = g_dir_open(dir, 0, NULL);
  char *found = NULL;
  const char *n;
  while (d && !found && (n = g_dir_read_name(d)))
    for (size_t i = 0; i < count && !found; i++)
      if (!g_ascii_strcasecmp(n, names[i])) {
        char *p = g_build_filename(dir, n, NULL);
        if (!ext_in(p, " exe ") ||
            pe_header_ok(p, is_windows(plat) ? win_kind() : 0))
          found = p;
        else
          g_free(p);
      }
  if (d)
    g_dir_close(d);
  return found;
}

static char *disc_program(const char *disc, const char *work, const char *game,
                          const char *query) {
  char *cd, *best = NULL, *rel = NULL;
  int rank = 0, depth = 0;
  if (!ext_in(disc, " iso "))
    return NULL;
  cd = g_build_filename(work, "cd", NULL);
  if (unpack(disc, cd)) {
    dos_scan(cd, 0, game, query, &best, &rank, &depth);
    if (!best)
      best = root_installer(cd);
    if (best)
      rel = g_strdup(best + strlen(cd) + 1);
  }
  g_free(best);
  g_free(cd);
  return rel;
}

static char *install_dos_disc(const char *disc, const char *work,
                              const char *game, const char *query,
                              gboolean whole_dir) {
  char *target = dos_target(game, query), *prog, *dest = NULL, *name, *from,
       *moved;
  if (!target)
    return NULL;
  prog = disc_program(disc, work, game, query);
  name = g_strdup(ext_in(disc, " cue ") ? "CD.CUE" : "CD.ISO");
  if (whole_dir) {
    from = g_path_get_dirname(disc);
    if (move_tree(from, target)) {
      char *base = g_path_get_basename(disc);
      char *old = g_build_filename(target, base, NULL);
      moved = g_build_filename(target, name, NULL);
      if (rename(old, moved) == 0)
        dest = write_play_bat(target, name, 'd', prog);
      g_free(moved);
      g_free(old);
      g_free(base);
    }
    g_free(from);
  } else if (g_mkdir_with_parents(target, 0755) == 0) {
    moved = g_build_filename(target, name, NULL);
    if (move_file(disc, moved))
      dest = write_play_bat(target, name, 'd', prog);
    g_free(moved);
  }
  g_free(name);
  g_free(prog);
  g_free(target);
  return dest;
}

static gboolean text_has(const char *pattern, const char *text) {
  return g_regex_match_simple(pattern, text, G_REGEX_CASELESS | G_REGEX_RAW, 0);
}

static int text_edition(const char *text, gboolean brief) {
  if (brief && text_has("cover[ -]?dis[ck]", text))
    return DEMO;
  if (text_has("\\b(playable|rolling|interactive)\\s+(demo|preview)\\b|"
               "\\bdemo(nstration)?\\s+(version|copy)\\b|"
               "\\bthis\\s+(\\w+\\s+)?is\\s+(a|the|an|only a|just a)\\s+"
               "([\\w-]+\\s+){0,3}(demo|preview)\\b|[(\\[]demo[)\\]]",
               text))
    return DEMO;
  if (text_has("(?<!not )(?<!not a )\\bshareware\\s+(version|release|episode)|"
               "\\bthis\\s+(\\w+\\s+)?is\\s+shareware\\b|"
               "[(\\[]shareware[)\\]]|flags:\\s*shareware",
               text))
    return SHAREWARE;
  return COMPLETE;
}

static int name_edition(const char *query, const char *url) {
  char *file = url_filename(url), *base = file ? stem(file) : NULL;
  int found = COMPLETE;
  if (base && !text_has("demo|shareware|cover", query)) {
    if (text_has("demo[0-9]*(?![a-z])|cover[ _.-]?dis[ck]|(?<![a-z])preview",
                 base))
      found = DEMO;
    else if (text_has("shareware|(?<![a-z])sw(?![a-z])", base))
      found = SHAREWARE;
  }
  g_free(base);
  g_free(file);
  return found;
}

static int page_edition(const char *html) {
  const char *t = strstr(html, "<title>"),
             *te = t ? strstr(t + 7, "</title>") : NULL;
  int found = COMPLETE;
  if (te) {
    char *title = g_strndup(t + 7, (gsize)(te - (t + 7)));
    found = text_edition(title, TRUE);
    g_free(title);
  }
  if (text_has("\\blicen[cs]e:?\\s*(<[^>]*>\\s*)*(playable\\s+)?demo\\b", html))
    found = MAX(found, DEMO);
  else if (text_has("\\blicen[cs]e:?\\s*(<[^>]*>\\s*)*shareware\\b", html))
    found = MAX(found, SHAREWARE);
  return found;
}

static gboolean program_is_demo(const char *path) {
  char *data = NULL;
  gsize len = 0;
  gboolean demo = FALSE;
  if (g_file_get_contents(path, &data, &len, NULL)) {
    GRegex *re = g_regex_new("cover[ -]?dis[ck]|"
                             "(playable|rolling|interactive|preview) demo|"
                             "demo(nstration)? version",
                             G_REGEX_CASELESS | G_REGEX_RAW, 0, NULL);
    demo = g_regex_match_full(re, data, (gssize)len, 0, 0, NULL, NULL);
    g_regex_unref(re);
  }
  g_free(data);
  return demo;
}

static int tree_edition(const char *dir, int depth) {
  GDir *d = g_dir_open(dir, 0, NULL);
  const char *n;
  int found = COMPLETE;
  while (d && (n = g_dir_read_name(d))) {
    char *p = g_build_filename(dir, n, NULL), *low = g_ascii_strdown(n, -1),
         *text = NULL;
    GStatBuf st;
    if (g_lstat(p, &st) == 0) {
      if (S_ISDIR(st.st_mode) && depth < 1)
        found = MAX(found, tree_edition(p, depth + 1));
      else if (S_ISREG(st.st_mode) && st.st_size < 64 * 1024 &&
               (ext_in(low, " diz ") || g_str_has_prefix(low, "readme")) &&
               g_file_get_contents(p, &text, NULL, NULL))
        found = MAX(found, text_edition(text, ext_in(low, " diz ")));
      else if (S_ISREG(st.st_mode) && st.st_size < 512 * 1024 &&
               found != DEMO && ext_in(low, " exe com ") && program_is_demo(p))
        found = DEMO;
    }
    g_free(text);
    g_free(low);
    g_free(p);
  }
  if (d)
    g_dir_close(d);
  return found;
}

static gboolean hold_demo(const char *root, const char *game) {
  char *cdir, *dir;
  if (held_demo)
    return TRUE;
  cdir = cache_dir();
  dir = g_build_filename(cdir, "demo-XXXXXX", NULL);
  g_free(cdir);
  if (g_mkdtemp(dir)) {
    char *to = g_build_filename(dir, "x", NULL);
    if (move_tree(root, to)) {
      held_demo = dir;
      held_until = g_get_monotonic_time() + 45 * G_USEC_PER_SEC;
      held_game = g_strdup(game);
      dir = NULL;
    } else {
      remove_tree(dir);
    }
    g_free(to);
  }
  g_free(dir);
  return held_demo != NULL;
}

static char *install_dos(const char *extract, const char *game,
                         const char *query, const char *disc) {
  GDir *d = g_dir_open(extract, 0, NULL);
  char *root = g_strdup(extract), *best = NULL, *target, *dest = NULL;
  const char *n;
  int count = 0, rank = 0, depth = 0;
  if (d) {
    char *only = NULL;
    while ((n = g_dir_read_name(d))) {
      count++;
      g_free(only);
      only = g_build_filename(extract, n, NULL);
    }
    g_dir_close(d);
    if (count == 1 && g_file_test(only, G_FILE_TEST_IS_DIR) &&
        !g_file_test(only, G_FILE_TEST_IS_SYMLINK)) {
      g_free(root);
      root = only;
    } else {
      g_free(only);
    }
  }
  dos_scan(root, 0, game, query, &best, &rank, &depth);
  if (!best && is_windows(plat))
    best = root_installer(root);
  if (best) {
    edition = tree_edition(root, 0);
    if (edition == DEMO && !accept_demo && !disc && hold_demo(root, game)) {
      status("%s is a demo, looking for a complete game", game);
      g_free(best);
      g_free(root);
      return NULL;
    }
  }
  if (!best || !(target = dos_target(game, query))) {
    g_free(best);
    g_free(root);
    return NULL;
  }
  if (move_tree(root, target)) {
    if (disc && g_str_has_prefix(disc, root) && disc[strlen(root)] == '/')
      dest = write_play_bat(target, disc + strlen(root) + 1, 'c',
                            best + strlen(root) + 1);
    else
      dest = g_strconcat(target, best + strlen(root), NULL);
  }
  g_free(target);
  g_free(best);
  g_free(root);
  return dest;
}

static char *install_dos_image(const char *img, const char *work,
                               const char *game, const char *query) {
  unsigned char b[512];
  uint64_t offset = 0;
  FILE *f = fopen(img, "rb");
  gboolean ok = f && fread(b, 1, sizeof(b), f) == sizeof(b);
  int st = 1;
  if (f)
    fclose(f);
  if (!ok)
    return NULL;
  if (b[510] == 0x55 && b[511] == 0xaa && (b[446] == 0x80 || !b[446]) &&
      strchr("\x01\x04\x06\x0b\x0c\x0e", b[450]) && b[450])
    offset = 512 * ((uint64_t)b[454] | (uint64_t)b[455] << 8 |
                    (uint64_t)b[456] << 16 | (uint64_t)b[457] << 24);
  char *dir = g_build_filename(work, "img", NULL);
  char *source = g_strdup_printf("%s@@%" G_GUINT64_FORMAT, img, offset);
  char *argv[] = {"mcopy", "-s", "-n", "-i", source, "::*", dir, NULL};
  char **env =
      g_environ_setenv(g_get_environ(), "MTOOLS_SKIP_CHECK", "1", TRUE);
  char *dest = NULL;
  g_mkdir_with_parents(dir, 0755);
  if (g_spawn_sync(NULL, argv, env,
                   G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                       G_SPAWN_STDERR_TO_DEV_NULL,
                   NULL, NULL, NULL, NULL, &st, NULL) &&
      g_spawn_check_wait_status(st, NULL))
    dest = install_dos(dir, game, query, NULL);
  g_strfreev(env);
  g_free(source);
  g_free(dir);
  return dest;
}

static char *install(const char *query, Candidate *c, const char *work) {
  char *name = c->name ? g_strdup(c->name) : url_filename(c->url), *file,
       *extract, *url;
  char *rom = NULL, *dest = NULL;
  Sink s = {NULL, NULL, 0, 0};
  int ok;
  if (!name || !name[0] || !strcmp(name, "/")) {
    g_free(name);
    name = c->direct
               ? g_strdup_printf("game.%.*s", (int)strcspn(plat->exts + 1, " "),
                                 plat->exts + 1)
               : g_strdup("game.zip");
  }
  file = g_build_filename(work, name, NULL);
  url = c->page ? itch_resolve(c) : g_strdup(c->url);
  if (!url) {
    g_free(name);
    g_free(file);
    return NULL;
  }
  {
    curl_off_t size = c->size > 0 ? c->size : remote_size(url), lim = (curl_off_t)plat->max;
    int ram;
    long long have = room(work, &ram);
    char *what;
    if (ram && (!c->direct || !ext_in(name, " iso img ")))
      lim = MIN(lim, (curl_off_t)ARCHIVE_MAX);
    if (size > lim) {
      status("Skipping %s: %lld MB is too large for %s", name,
             (long long)(size / MB), plat->name);
      if (!too_large || size < too_large) {
        too_large = size;
        too_large_lim = lim;
        too_large_plat = plat->name;
      }
      g_free(url);
      g_free(name);
      g_free(file);
      return NULL;
    }
    what = g_strdup_printf("Downloading %s", name);
    if (size > 0 && !fits(work, size, what)) {
      g_free(what);
      g_free(url);
      g_free(name);
      g_free(file);
      return NULL;
    }
    g_free(what);
    if (have >= 0 && have - 8LL * MB < (long long)lim)
      lim = (curl_off_t)MAX(have - 8LL * MB, 0);
    s.max = (gsize)lim;
  }
  s.fp = fopen(file, "wb");
  if (!s.fp) {
    g_free(url);
    g_free(name);
    g_free(file);
    return NULL;
  }
  status("Downloading %s", name);
  ok = fetch_limited(url, &s, (curl_off_t)s.max);
  g_free(url);
  fclose(s.fp);
  if (!ok || looks_like_html(file)) {
    unlink(file);
    g_free(name);
    g_free(file);
    return NULL;
  }
  if (c->direct && !strcmp(plat->dir, "dos") && ext_in(file, " iso ") &&
      iso_ok(file)) {
    char *game = stem(c->name ? c->name : name);
    status("Setting up the %s disc image", name);
    dest = install_dos_disc(file, work, game, query, FALSE);
    g_free(game);
  } else if (c->direct && !is_archive(file)) {
    rom = rom_ok(file) ? g_strdup(file) : NULL;
  } else {
    extract = g_build_filename(work, "x", NULL);
    status("Extracting %s", name);
    if (unpack(file, extract)) {
      int had_disc = 0;
      if (!strcmp(plat->dir, "dos") || is_windows(plat)) {
        char *game = stem(c->name ? c->name : name),
             *disc = find_disc(extract, 0);
        had_disc = disc != NULL;
        if (!strcmp(plat->dir, "dos")) {
          dest = install_dos(extract, game, query, disc);
          if (!dest && disc)
            dest = install_dos_disc(disc, work, game, query, TRUE);
        } else {
          dest = install_dos(extract, game, query, NULL);
          if (!dest && disc && ext_in(disc, " iso ")) {
            char *inner = g_build_filename(work, "iso", NULL);
            status("Extracting the disc image in %s", name);
            if (unpack(disc, inner))
              dest = install_dos(inner, game, query, NULL);
            g_free(inner);
          }
        }
        g_free(disc);
        g_free(game);
      }
      if (!dest && !had_disc && !(held_demo && edition == DEMO))
        rom = find_rom_in(extract, query);
    }
    g_free(extract);
  }
  if (rom && !strcmp(plat->dir, "dos") && ext_in(rom, " img ")) {
    char *game = stem(c->name ? c->name : name);
    dest = install_dos_image(rom, work, game, query);
    g_free(game);
    g_free(rom);
    rom = NULL;
  }
  if (rom) {
    char *dir = rom_dir(), *base;
    if (c->name) {
      char *st = stem(c->name);
      const char *dot = strrchr(rom, '.');
      base = g_strconcat(st, dot ? dot : "", NULL);
      g_free(st);
    } else {
      base = g_path_get_basename(rom);
    }
    g_mkdir_with_parents(dir, 0755);
    dest = g_build_filename(dir, base, NULL);
    if (!move_file(rom, dest)) {
      g_free(dest);
      dest = NULL;
    }
    g_free(dir);
    g_free(base);
    g_free(rom);
  }
  g_free(name);
  g_free(file);
  return dest;
}

static GPtrArray *itch_search(const char *query) {
  GPtrArray *results = g_ptr_array_new_with_free_func(g_free);
  char *esc = g_uri_escape_string(query, NULL, FALSE);
  char *url = g_strdup_printf("https://itch.io/search?q=%s", esc);
  GString *page;
  status("Searching itch.io for \"%s\"", query);
  page = fetch_page(url, NULL, NULL);
  if (page) {
    GRegex *re =
        g_regex_new("<a\\s[^>]*\\bclass=\"title game_link\"[^>]*>", 0, 0, NULL);
    GRegex *hre = g_regex_new("\\bhref=\"([^\"]+)\"", 0, 0, NULL);
    GMatchInfo *mi, *hi;
    g_regex_match(re, page->str, 0, &mi);
    while (g_match_info_matches(mi) && results->len < MAX_RESULTS) {
      char *tag = g_match_info_fetch(mi, 0);
      if (g_regex_match(hre, tag, 0, &hi)) {
        char *href = g_match_info_fetch(hi, 1);
        g_ptr_array_add(results, html_unescape(href));
        g_free(href);
      }
      g_match_info_free(hi);
      g_free(tag);
      g_match_info_next(mi, NULL);
    }
    g_match_info_free(mi);
    g_regex_unref(hre);
    g_regex_unref(re);
    g_string_free(page, TRUE);
  }
  g_free(url);
  g_free(esc);
  return results;
}

static void size_worker(gpointer data, gpointer user) {
  Candidate *c = data;
  (void)user;
  c->size = remote_size(c->url);
}

static void prefer_floppies(GPtrArray *cands) {
  static const char *bulky[] = {
      "all",      "editions", "collection", "compilation", "anthology",
      "complete", "pack",     "bundle",     "cd",          "dvd"};
  for (guint i = 0; i < cands->len; i++) {
    Candidate *c = cands->pdata[i];
    char *name = c->name ? g_strdup(c->name) : url_filename(c->url),
         *low = name ? g_ascii_strdown(name, -1) : NULL;
    if (low) {
      char **words = g_regex_split_simple("[^a-z0-9]+", low, 0, 0);
      if (ext_in(low, " iso img bin cue mdf nrg ccd "))
        c->score -= 300;
      for (int w = 0; words[w]; w++)
        for (size_t b = 0; b < G_N_ELEMENTS(bulky); b++)
          if (!strcmp(words[w], bulky[b]))
            c->score -= 100;
      g_strfreev(words);
    }
    g_free(low);
    g_free(name);
  }
  g_ptr_array_sort(cands, cand_cmp);
  GThreadPool *pool = g_thread_pool_new(size_worker, NULL, 4, FALSE, NULL);
  for (guint i = 0; i < cands->len && i < 8; i++)
    if (!((Candidate *)cands->pdata[i])->page)
      g_thread_pool_push(pool, cands->pdata[i], NULL);
  g_thread_pool_free(pool, FALSE, TRUE);
  for (guint i = 0; i < cands->len && i < 8; i++) {
    Candidate *c = cands->pdata[i];
    if (c->page)
      continue;
    curl_off_t size = c->size;
    if (size <= 0)
      continue;
    if (size <= 3 * MB)
      c->score += 300;
    else if (size <= 16 * MB)
      c->score += 100;
    else if (size > 200 * MB)
      c->score -= 200;
  }
}

static int name_rank(const Candidate *c, const char *query) {
  char *file = c->name ? g_strdup(c->name) : url_filename(c->url),
       *base = file ? stem(file) : NULL;
  int rank = base ? title_rank(query, base) : 0;
  g_free(base);
  g_free(file);
  return rank;
}

static void prefer_exact(GPtrArray *cands, const char *query) {
  for (guint i = 0; i < cands->len; i++) {
    Candidate *c = cands->pdata[i];
    if (c->score > 0 && c->score < 900 && name_rank(c, query) == 2)
      c->score = 900;
  }
}

static void prefer_complete(GPtrArray *cands, const char *query) {
  for (guint i = 0; i < cands->len; i++) {
    Candidate *c = cands->pdata[i];
    int e = MAX(c->edition, name_edition(query, c->name ? c->name : c->url));
    if (c->score > 0)
      c->score = e == DEMO ? c->score / 2
                           : (e == SHAREWARE ? c->score * 4 / 5 : c->score);
  }
}

static char *try_candidates(GPtrArray *cands, const char *query) {
  char *rom = NULL, *cdir = cache_dir(), *work;
  int more = 3, least = 0;
  GHashTable *tried =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  edition = COMPLETE;
  if (!strcmp(plat->dir, "dos")) {
    prefer_exact(cands, query);
    prefer_floppies(cands);
  }
  prefer_complete(cands, query);
  g_ptr_array_sort(cands, cand_cmp);
  g_mkdir_with_parents(cdir, 0755);
  for (guint i = 0; i < cands->len && !rom; i++) {
    Candidate *c = cands->pdata[i];
    char *file = c->name ? g_strdup(c->name) : url_filename(c->url);
    char *key = g_ascii_strdown(file ? file : c->url, -1);
    gboolean again = !g_hash_table_add(tried, key);
    g_free(file);
    if (held_demo && again)
      continue;
    if (held_demo && c->score < least && !name_rank(c, query))
      continue;
    if (held_demo &&
        (more-- <= 0 || g_get_monotonic_time() > held_until))
      break;
    gboolean held = held_demo != NULL;
    work = g_build_filename(cdir, "work-XXXXXX", NULL);
    if (g_mkdtemp(work)) {
      edition = COMPLETE;
      rom = install(query, c, work);
      remove_tree(work);
    }
    g_free(work);
    if (held_demo && !held)
      least = c->score / 2;
  }
  g_hash_table_destroy(tried);
  if (held_demo) {
    if (!rom) {
      char *from = g_build_filename(held_demo, "x", NULL);
      accept_demo = TRUE;
      rom = install_dos(from, held_game, query, NULL);
      accept_demo = FALSE;
      g_free(from);
    }
    remove_tree(held_demo);
    g_clear_pointer(&held_demo, g_free);
    g_clear_pointer(&held_game, g_free);
  }
  g_free(cdir);
  return rom;
}

#define CHIP8_ARCHIVE "https://johnearnest.github.io/chip8Archive/"

static void chip8_archive(GPtrArray *cands, const char *query) {
  GString *js;
  const char *p;
  char *id = NULL;
  int depth = 0;
  status("Searching the CHIP-8 Archive for \"%s\"", query);
  js = fetch_page(CHIP8_ARCHIVE "programs.json", NULL, NULL);
  if (!js)
    return;
  p = js->str;
  while (*p) {
    if (*p == '{' || *p == '[') {
      depth++;
      p++;
    } else if (*p == '}' || *p == ']') {
      depth--;
      p++;
    } else if (*p == '"') {
      char *str = json_string(&p);
      const char *q = p;
      while (isspace((unsigned char)*q))
        q++;
      if (*q == ':' && depth == 1) {
        g_free(id);
        id = str;
        str = NULL;
      } else if (*q == ':' && depth == 2 && id && !strcmp(str, "title")) {
        q++;
        while (isspace((unsigned char)*q))
          q++;
        if (*q == '"') {
          char *title = json_string(&q);
          int score = MAX(match_score(query, title), match_score(query, id));
          p = q;
          if (score > 0) {
            Candidate *c = g_new0(Candidate, 1);
            c->url = g_strdup_printf(CHIP8_ARCHIVE "roms/%s.ch8", id);
            c->name = g_strdup_printf("%s.ch8", id);
            c->direct = 1;
            c->score = score + 50;
            g_ptr_array_add(cands, c);
          }
          g_free(title);
        }
      }
      g_free(str);
    } else {
      p++;
    }
  }
  g_free(id);
  g_string_free(js, TRUE);
}

static const char *hh_after(const char *text, const char *key,
                            const char *limit) {
  const char *p = strstr(text, key);
  return p && (!limit || p < limit) ? p + strlen(key) : NULL;
}

static void hh_entry(GPtrArray *cands, const char *obj, const char *end) {
  const char *slug = hh_after(obj, "\"slug\": \"", end),
             *base = hh_after(obj, "\"basepath\": \"", end);
  const char *files = hh_after(obj, "\"files\": [", end),
             *files_end = files ? strchr(files, ']') : NULL;
  char *slug_s, *base_s;
  if (!slug || !base || !files_end || files_end > end)
    return;
  slug_s = g_strndup(slug, strcspn(slug, "\""));
  base_s = g_strndup(base, strcspn(base, "\""));
  for (const char *f = files;
       (f = hh_after(f, "\"filename\": \"", files_end)) != NULL;) {
    char *name = g_strndup(f, strcspn(f, "\""));
    if (ext_in(name, plat->exts) && !strchr(name, '/') && !strstr(name, "..") &&
        !strchr(slug_s, '/') && !strchr(base_s, '/')) {
      Candidate *c = g_new0(Candidate, 1);
      c->url = g_strdup_printf("https://hh3.gbdev.io/static/%s/entries/%s/%s",
                               base_s, slug_s, name);
      c->score = 1000;
      c->direct = 1;
      g_ptr_array_add(cands, c);
    }
    g_free(name);
  }
  g_free(slug_s);
  g_free(base_s);
}

static void hh_search(GPtrArray *cands, const char *query) {
  char *esc = g_uri_escape_string(query, NULL, FALSE);
  char *url =
      g_strdup_printf("https://hh3.gbdev.io/api/search?q=%s&platform=%s", esc,
                      !strcmp(plat->dir, "gba") ? "GBA" : "NES");
  GString *page;
  status("Searching Homebrew Hub for a %s game named \"%s\"", plat->name,
         query);
  page = fetch_page(url, NULL, NULL);
  if (page) {
    const char *p = strstr(page->str, "\"entries\"");
    p = p ? strchr(p, '[') : NULL;
    while (p && *p && *p != ']') {
      const char *obj = strchr(p, '{');
      const char *q;
      int depth = 0, in_str = 0;
      if (!obj)
        break;
      for (q = obj; *q; q++) {
        if (in_str) {
          if (*q == '\\' && q[1])
            q++;
          else if (*q == '"')
            in_str = 0;
        } else if (*q == '"') {
          in_str = 1;
        } else if (*q == '{') {
          depth++;
        } else if (*q == '}' && --depth == 0) {
          break;
        }
      }
      if (!*q)
        break;
      hh_entry(cands, obj, q);
      p = q + 1;
      while (*p == ',' || *p == ' ' || *p == '\n')
        p++;
    }
    g_string_free(page, TRUE);
  }
  g_free(url);
  g_free(esc);
}

static int page_match_score(const char *html, const char *url,
                            const char *query) {
  const char *t = strstr(html, "<title>"),
             *te = t ? strstr(t + 7, "</title>") : NULL;
  int score = match_score(query, url);
  if (t && te && te > t + 7) {
    char *title = g_strndup(t + 7, (gsize)(te - (t + 7)));
    score = MAX(score, match_score(query, title));
    g_free(title);
  }
  return score;
}

static char *listing_url(const char *url) {
  char *host = url_host(url);
  const char *item = strstr(url, "/details/");
  char *out = NULL;
  if (item && host && host_is(host, "archive.org")) {
    item += strlen("/details/");
    out = g_strdup_printf("https://archive.org/download/%.*s/",
                          (int)strcspn(item, "/?#"), item);
  }
  g_free(host);
  return out ? out : g_strdup(url);
}

typedef struct {
  const char *query;
  GMutex lock;
  GHashTable *pages;
} Prefetch;

static GString *prefetch_page(Prefetch *p, const char *url, char **effective) {
  g_mutex_lock(&p->lock);
  gboolean fresh = !g_hash_table_contains(p->pages, url);
  if (fresh)
    g_hash_table_insert(p->pages, g_strdup(url), g_new0(Prefetched, 1));
  g_mutex_unlock(&p->lock);
  if (!fresh)
    return NULL;
  char *eff = NULL;
  GString *page = fetch_page(url, NULL, &eff);
  GString *copy = page ? g_string_new_len(page->str, (gssize)page->len) : NULL;
  g_mutex_lock(&p->lock);
  Prefetched *f = g_hash_table_lookup(p->pages, url);
  f->page = page;
  f->effective = g_strdup(eff);
  g_mutex_unlock(&p->lock);
  if (copy && effective)
    *effective = eff;
  else
    g_free(eff);
  return copy;
}

static void prefetch_result(gpointer data, gpointer user) {
  Prefetch *p = user;
  char *listing = data, *eff = NULL;
  GString *page = prefetch_page(p, listing, &eff);
  if (page && !strcmp(plat->dir, "dos") &&
      page_match_score(page->str, eff, p->query) > 0) {
    GPtrArray *links = extract_links(page->str, eff);
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    int hops = 0;
    for (guint i = 0; i < links->len && hops < 3; i++) {
      char *link = links->pdata[i], *name = url_filename(link);
      if (!(name && (ext_in(name, plat->exts) || archive_name(name))) &&
          is_download_hop(eff, link, p->query) &&
          g_hash_table_add(seen, link)) {
        GString *sub = prefetch_page(p, link, NULL);
        if (sub)
          g_string_free(sub, TRUE);
        hops++;
      }
      g_free(name);
    }
    g_hash_table_destroy(seen);
    g_ptr_array_free(links, TRUE);
  }
  if (page)
    g_string_free(page, TRUE);
  g_free(eff);
  g_free(listing);
}

static GHashTable *prefetch_results(GPtrArray *results, const char *query) {
  Prefetch p = {.query = query,
                .pages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                               prefetched_free)};
  g_mutex_init(&p.lock);
  GThreadPool *pool = g_thread_pool_new(prefetch_result, &p, 6, FALSE, NULL);
  for (guint i = 0; i < results->len; i++)
    g_thread_pool_push(pool, listing_url(results->pdata[i]), NULL);
  g_thread_pool_free(pool, FALSE, TRUE);
  g_mutex_clear(&p.lock);
  return p.pages;
}

static char *search_platform(const char *query, gboolean ignore_cache,
                             GPtrArray **itch, GPtrArray **fresh_results) {
  char *rom = NULL;
  GPtrArray *cands = g_ptr_array_new_with_free_func(cand_free);
  GHashTable *seen =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  if (!strcmp(plat->dir, "chip8")) {
    chip8_archive(cands, query);
    rom = try_candidates(cands, query);
    g_ptr_array_set_size(cands, 0);
  }
  if (!rom && (!strcmp(plat->dir, "gba") || !strcmp(plat->dir, "nes"))) {
    hh_search(cands, query);
    rom = try_candidates(cands, query);
    g_ptr_array_set_size(cands, 0);
  }
  gboolean allow_itch = strcmp(plat->dir, "dos") && !is_windows(plat);
  if (!rom) {
    GPtrArray *results = ignore_cache ? NULL : search_cache_load(query);
    gboolean from_cache = results != NULL;
    if (!results && !ddg_blocked) {
      status("Searching DuckDuckGo for a %s game named \"%s\"", plat->name,
             query);
      results = ddg_search(query);
    }
    if (!results)
      results = g_ptr_array_new_with_free_func(g_free);
    if (!from_cache && !strcmp(plat->dir, "dos")) {
      dosgames_search(results, query);
      archive_search(results, query);
    }
    if (results->len) {
      status("Looking at %u pages", results->len);
      prefetched = prefetch_results(results, query);
    }
    for (guint i = 0; i < results->len; i++) {
      const char *url = results->pdata[i];
      char *eff = NULL;
      GString *page;
      consider(cands, seen, query, url, 0);
      if (allow_itch)
        itch_discover(cands, seen, query, url);
      status("Looking at %s (%u/%u)", url, i + 1, results->len);
      char *listing = listing_url(url);
      page = fetch_page(listing, NULL, &eff);
      g_free(listing);
      if (page) {
        int pscore = page_match_score(page->str, eff, query);
        int kind = page_edition(page->str);
        guint before = cands->len;
        GPtrArray *links = extract_links(page->str, eff);
        int hops = 0;
        for (guint j = 0; j < links->len; j++) {
          const char *link = links->pdata[j];
          consider(cands, seen, query, link, pscore);
          if (allow_itch)
            itch_discover(cands, seen, query, link);
          if (pscore > 0 && hops < 3 && !strcmp(plat->dir, "dos") &&
              is_download_hop(eff, link, query) &&
              !g_hash_table_contains(seen, link)) {
            char *sub_eff = NULL;
            GString *sub;
            g_hash_table_add(seen, g_strdup(link));
            hops++;
            sub = fetch_page(link, NULL, &sub_eff);
            if (sub) {
              GPtrArray *sub_links = extract_links(sub->str, sub_eff);
              for (guint k = 0; k < sub_links->len; k++)
                consider(cands, seen, query, sub_links->pdata[k], pscore);
              g_ptr_array_free(sub_links, TRUE);
              g_string_free(sub, TRUE);
            }
            g_free(sub_eff);
          }
        }
        for (guint k = before; k < cands->len; k++)
          ((Candidate *)cands->pdata[k])->edition = kind;
        g_ptr_array_free(links, TRUE);
        g_string_free(page, TRUE);
      }
      g_free(eff);
    }
    g_clear_pointer(&prefetched, g_hash_table_destroy);
    rom = try_candidates(cands, query);
    if (rom && !from_cache && results->len && fresh_results) {
      if (*fresh_results)
        g_ptr_array_free(*fresh_results, TRUE);
      *fresh_results = results;
    } else {
      g_ptr_array_free(results, TRUE);
    }
  }
  if (!rom && allow_itch) {
    if (!*itch)
      *itch = itch_search(query);
    g_ptr_array_set_size(cands, 0);
    for (guint i = 0; i < (*itch)->len; i++)
      itch_discover(cands, seen, query, (*itch)->pdata[i]);
    rom = try_candidates(cands, query);
  }
  g_hash_table_destroy(seen);
  g_ptr_array_free(cands, TRUE);
  return rom;
}

typedef struct {
  char *query;
  gboolean run_setup;
  gboolean ignore_cache;
} Job;

static gboolean only_demo(const char *rom, const char *query,
                          const Platform *p) {
  char *top = rom_dir_for(p);
  size_t n = strlen(top);
  gboolean demo = FALSE;
  if (!strcmp(p->dir, "dos") && g_str_has_prefix(rom, top) && rom[n] == '/' &&
      strchr(rom + n + 1, '/')) {
    const Platform *saved = plat;
    size_t len = n + 1 + strcspn(rom + n + 1, "/");
    char *dir = g_strndup(rom, len);
    plat = p;
    GPtrArray *recent = search_cache_load(query);
    demo = !recent && tree_edition(dir, 0) == DEMO;
    if (recent)
      g_ptr_array_free(recent, TRUE);
    plat = saved;
    g_free(dir);
  }
  g_free(top);
  return demo;
}

static gpointer worker(gpointer data) {
  Job *job = data;
  char *query = job->query, *rom = NULL, *demo = NULL;
  gboolean run_setup = job->run_setup;
  gboolean ignore_cache = job->ignore_cache;
  const Platform *found = NULL;
  GPtrArray *itch = NULL, *fresh_results = NULL;
  g_free(job);
  if (!ignore_cache)
    rom = find_cached(query, &found);
  if (rom && only_demo(rom, query, found) && online())
    demo = g_steal_pointer(&rom);
  if (rom) {
    char *b = g_path_get_basename(rom);
    plat = found;
    status("Playing %s (cached)", b);
    g_free(b);
    finish(rom, NULL, run_setup, NULL);
    g_free(query);
    return NULL;
  }
  if (!online()) {
    status(
        "The system appears to be offline, so \"%s\" can not be searched for",
        query);
    finish(NULL, NULL, FALSE, NULL);
    g_free(query);
    return NULL;
  }
  ddg_blocked = ddg_recently_blocked();
  too_large = too_large_lim = 0;
  too_large_plat = NULL;
  host_busy = 0;
  host_last = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  host_limited = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  if (headless && !headless_one) {
    for (size_t i = 0; i < G_N_ELEMENTS(platforms) && !rom; i++) {
      plat = &platforms[i];
      if (available(plat))
        rom = search_platform(query, ignore_cache, &itch, &fresh_results);
    }
  } else {
    rom = search_platform(query, ignore_cache, &itch, &fresh_results);
  }
  if (itch)
    g_ptr_array_free(itch, TRUE);
  if (demo && (!rom || edition == DEMO)) {
    if (rom) {
      char *top = rom_dir_for(found);
      size_t n = strlen(top);
      if (g_str_has_prefix(rom, top) && rom[n] == '/' &&
          strchr(rom + n + 1, '/')) {
        char *dir = g_strndup(rom, n + 1 + strcspn(rom + n + 1, "/"));
        if (!g_str_has_prefix(demo, dir) || demo[strlen(dir)] != '/')
          remove_tree(dir);
        g_free(dir);
      }
      g_free(top);
      g_free(rom);
    }
    rom = g_steal_pointer(&demo);
    plat = found;
    edition = DEMO;
  }
  g_free(demo);
  if (rom) {
    char *b = g_path_get_basename(rom);
    status("Playing %s (%s%s)", b, plat->name,
           edition == DEMO ? ", demo"
                           : (edition == SHAREWARE ? ", shareware" : ""));
    if (edition != COMPLETE && !headless) {
      char *text = g_strdup_printf("This is a %s version of %s",
                                   edition == DEMO ? "demo" : "shareware", b);
      char *argv[] = {"tinyhat-notice", text, "10", NULL};
      g_spawn_async(NULL, argv, NULL,
                    G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                        G_SPAWN_STDERR_TO_DEV_NULL,
                    NULL, NULL, NULL, NULL);
      g_free(text);
    }
    g_free(b);
  } else if (g_hash_table_size(host_limited)) {
    GList *hosts = g_hash_table_get_keys(host_limited);
    GString *names = g_string_new(NULL);
    for (GList *h = hosts; h; h = h->next)
      g_string_append_printf(names, "%s%s", names->len ? ", " : "",
                             (const char *)h->data);
    status("No game found for \"%s\" yet: %s %s limiting requests right now, "
           "please try again in a minute",
           query, names->str, hosts->next ? "are" : "is");
    g_string_free(names, TRUE);
    g_list_free(hosts);
  } else if (too_large) {
    status("Found %s downloads for \"%s\", but the smallest is %lld MB, and "
           "at most %lld MB fits on this computer",
           too_large_plat, query, (too_large + MB - 1) / MB,
           too_large_lim / MB);
  } else if (ddg_blocked) {
    status("No game found on itch.io for \"%s\", and DuckDuckGo is limiting "
           "searches right now",
           query);
  } else if (headless) {
    status("No game found for \"%s\"", query);
  } else {
    status("No %s game found for \"%s\"", plat->name, query);
  }
  g_hash_table_destroy(host_limited);
  g_hash_table_destroy(host_last);
  host_limited = host_last = NULL;
  finish(rom, query, run_setup, fresh_results);
  g_free(query);
  return NULL;
}

static char *last_platform_path(void) {
  return g_build_filename(g_get_user_state_dir(), "tinyhat", "homebrew-platform",
                          NULL);
}

static void last_platform_save(void) {
  char *path = last_platform_path(), *dir = g_path_get_dirname(path);
  if (g_mkdir_with_parents(dir, 0755) == 0)
    g_file_set_contents(path, plat->dir, -1, NULL);
  g_free(dir);
  g_free(path);
}

static size_t last_platform(void) {
  char *path = last_platform_path(), *name = NULL;
  size_t found = 0;
  if (g_file_get_contents(path, &name, NULL, NULL))
    for (size_t i = 0; i < G_N_ELEMENTS(platforms); i++)
      if (radios[i] && !strcmp(platforms[i].dir, g_strstrip(name)))
        found = i;
  g_free(name);
  g_free(path);
  return found;
}

static void on_play(GtkWidget *w, gpointer data) {
  const char *q = gtk_editable_get_text(GTK_EDITABLE(entry));
  char *trimmed;
  Job *job;
  (void)w;
  (void)data;
  if (busy)
    return;
  trimmed = g_strstrip(g_strdup(q ? q : ""));
  if (!*trimmed) {
    gtk_label_set_text(GTK_LABEL(statuslbl), "Type the name of a game first");
    g_free(trimmed);
    return;
  }
  job = g_new0(Job, 1);
  job->query = trimmed;
  job->run_setup = !strcmp(plat->dir, "dos") && setup_check &&
                   gtk_check_button_get_active(GTK_CHECK_BUTTON(setup_check));
  turbo_on = !turbo_check ||
             gtk_check_button_get_active(GTK_CHECK_BUTTON(turbo_check));
  job->ignore_cache =
      ignore_cache_check &&
      gtk_check_button_get_active(GTK_CHECK_BUTTON(ignore_cache_check));
  busy = TRUE;
  set_controls(FALSE);
  last_platform_save();
  g_thread_unref(g_thread_new("tinyhat-play", worker, job));
}

static GtkWidget *scroller, *content;

static void fit_window(void) {
  int nat = 0, limit = 480;
  if (!scroller)
    return;
  gtk_widget_measure(content, GTK_ORIENTATION_VERTICAL,
                     MAX(gtk_widget_get_width(scroller), 420), NULL, &nat, NULL,
                     NULL);
  g_autoptr(GdkMonitor) monitor = g_list_model_get_item(
      gdk_display_get_monitors(gtk_widget_get_display(scroller)), 0);
  if (monitor) {
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    limit = MAX(area.height - 100, 100);
  }
  gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroller),
                                             MIN(nat, limit));
}

static void on_platform_toggled(GtkCheckButton *b, gpointer data) {
  if (gtk_check_button_get_active(b)) {
    plat = data;
    if (setup_check)
      gtk_widget_set_visible(setup_check, !strcmp(plat->dir, "dos"));
    if (turbo_check)
      gtk_widget_set_visible(turbo_check, !strcmp(plat->dir, "dos"));
    fit_window();
  }
}

static gboolean on_key(GtkEventControllerKey *c, guint keyval, guint keycode,
                       GdkModifierType state, gpointer data) {
  (void)c;
  (void)keycode;
  (void)state;
  (void)data;
  if (keyval != GDK_KEY_Escape)
    return FALSE;
  close_window(GTK_WINDOW(win));
  return TRUE;
}

static void on_destroy(GtkWidget *w, gpointer loop) {
  (void)w;
  g_main_loop_quit(loop);
}

static int choose_status = 1;

static void choose_activated(GtkListBox *box, GtkListBoxRow *row,
                             gpointer loop) {
  (void)box;
  puts(g_object_get_data(G_OBJECT(row), "line"));
  choose_status = 0;
  g_main_loop_quit(loop);
}

static gboolean choose_filter(GtkListBoxRow *row, gpointer entry) {
  const char *text = gtk_editable_get_text(GTK_EDITABLE(entry));
  char *hay, *needle;
  gboolean ok;
  if (!*text)
    return TRUE;
  hay = g_utf8_casefold(g_object_get_data(G_OBJECT(row), "line"), -1);
  needle = g_utf8_casefold(text, -1);
  ok = strstr(hay, needle) != NULL;
  g_free(hay);
  g_free(needle);
  return ok;
}

static void choose_search_changed(GtkSearchEntry *entry, gpointer list) {
  (void)entry;
  gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
}

static void choose_search_activate(GtkSearchEntry *entry, gpointer list) {
  (void)entry;
  for (int i = 0;; i++) {
    GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), i);
    if (!row)
      return;
    if (gtk_widget_get_child_visible(GTK_WIDGET(row))) {
      g_signal_emit_by_name(list, "row-activated", row);
      return;
    }
  }
}

static gboolean choose_key(GtkEventControllerKey *c, guint keyval,
                           guint keycode, GdkModifierType state,
                           gpointer loop) {
  (void)c;
  (void)keycode;
  (void)state;
  if (keyval != GDK_KEY_Escape)
    return FALSE;
  g_main_loop_quit(loop);
  return TRUE;
}

static int choose(const char *title) {
  GMainLoop *loop;
  GtkWidget *w, *box, *entry, *scroll, *list;
  GtkEventController *keys;
  char line[4096];
  gtk_init();
  loop = g_main_loop_new(NULL, FALSE);
  w = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(w), title);
  gtk_window_set_default_size(GTK_WINDOW(w), 640, 480);
  g_signal_connect_swapped(w, "destroy", G_CALLBACK(g_main_loop_quit), loop);
  keys = gtk_event_controller_key_new();
  g_signal_connect(keys, "key-pressed", G_CALLBACK(choose_key), loop);
  gtk_widget_add_controller(w, keys);
  box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_margin_top(box, 8);
  gtk_widget_set_margin_bottom(box, 8);
  gtk_widget_set_margin_start(box, 8);
  gtk_widget_set_margin_end(box, 8);
  gtk_window_set_child(GTK_WINDOW(w), box);
  entry = gtk_search_entry_new();
  gtk_box_append(GTK_BOX(box), entry);
  scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_box_append(GTK_BOX(box), scroll);
  list = gtk_list_box_new();
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
  while (fgets(line, sizeof(line), stdin)) {
    GtkWidget *row, *label;
    char *base;
    line[strcspn(line, "\n")] = '\0';
    if (!line[0])
      continue;
    base = strchr(line, '/') ? g_path_get_basename(line) : g_strdup(line);
    label = gtk_label_new(base);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_tooltip_text(label, line);
    row = gtk_list_box_row_new();
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), label);
    g_object_set_data_full(G_OBJECT(row), "line", g_strdup(line), g_free);
    gtk_list_box_append(GTK_LIST_BOX(list), row);
    g_free(base);
  }
  gtk_list_box_set_filter_func(GTK_LIST_BOX(list), choose_filter, entry, NULL);
  g_signal_connect(list, "row-activated", G_CALLBACK(choose_activated), loop);
  g_signal_connect(entry, "search-changed", G_CALLBACK(choose_search_changed),
                   list);
  g_signal_connect(entry, "activate", G_CALLBACK(choose_search_activate), list);
  gtk_search_entry_set_key_capture_widget(GTK_SEARCH_ENTRY(entry), w);
  gtk_window_set_focus(GTK_WINDOW(w), entry);
  gtk_window_present(GTK_WINDOW(w));
  g_main_loop_run(loop);
  g_main_loop_unref(loop);
  return choose_status;
}

static gboolean has_default_route(void) {
  char *data = NULL, **lines;
  gboolean found = FALSE;
  if (g_file_get_contents("/proc/net/route", &data, NULL, NULL)) {
    lines = g_strsplit(data, "\n", -1);
    for (int i = 1; lines[i] && !found; i++) {
      char iface[64], dest[16];
      if (sscanf(lines[i], "%63s %15s", iface, dest) == 2 &&
          !strcmp(dest, "00000000"))
        found = TRUE;
    }
    g_strfreev(lines);
    g_free(data);
  }
  data = NULL;
  if (!found &&
      g_file_get_contents("/proc/net/ipv6_route", &data, NULL, NULL)) {
    lines = g_strsplit(data, "\n", -1);
    for (int i = 0; lines[i] && !found; i++)
      if (!strncmp(lines[i], "00000000000000000000000000000000 00 ", 36) &&
          !strstr(lines[i], " lo"))
        found = TRUE;
    g_strfreev(lines);
    g_free(data);
  }
  return found;
}

static gboolean has_carrier(void) {
  gboolean found = FALSE;
  const char *name;
  GDir *d = g_dir_open("/sys/class/net", 0, NULL);
  while (d && !found && (name = g_dir_read_name(d))) {
    char *path = g_build_filename("/sys/class/net", name, "carrier", NULL);
    char *data = NULL;
    found = strcmp(name, "lo") &&
            g_file_get_contents(path, &data, NULL, NULL) && *data == '1';
    g_free(data);
    g_free(path);
  }
  if (d)
    g_dir_close(d);
  return found;
}

static gboolean reachable(gint64 deadline) {
  static const char *const urls[] = {"https://html.duckduckgo.com/",
                                     "https://itch.io/",
                                     "https://hh3.gbdev.io/"};
  CURL *c[G_N_ELEMENTS(urls)] = {NULL};
  CURLM *multi = curl_multi_init();
  gboolean ok = FALSE;
  int running = 1;
  if (!multi)
    return TRUE;
  for (size_t i = 0; i < G_N_ELEMENTS(urls); i++) {
    if (!(c[i] = curl_easy_init()))
      continue;
    curl_easy_setopt(c[i], CURLOPT_URL, urls[i]);
    curl_easy_setopt(c[i], CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(c[i], CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c[i], CURLOPT_QUICK_EXIT, 1L);
    curl_multi_add_handle(multi, c[i]);
  }
  while (!ok && running && g_get_monotonic_time() < deadline) {
    CURLMsg *msg;
    int left;
    if (curl_multi_perform(multi, &running) != CURLM_OK)
      break;
    while ((msg = curl_multi_info_read(multi, &left)))
      if (msg->msg == CURLMSG_DONE) {
        CURLcode rc = msg->data.result;
        ok |= rc != CURLE_COULDNT_RESOLVE_HOST &&
              rc != CURLE_COULDNT_RESOLVE_PROXY &&
              rc != CURLE_COULDNT_CONNECT && rc != CURLE_OPERATION_TIMEDOUT;
      }
    if (!ok && running)
      curl_multi_poll(multi, NULL, 0, 200, NULL);
  }
  for (size_t i = 0; i < G_N_ELEMENTS(urls); i++)
    if (c[i]) {
      curl_multi_remove_handle(multi, c[i]);
      curl_easy_cleanup(c[i]);
    }
  curl_multi_cleanup(multi);
  return ok;
}

static gboolean online(void) {
  gint64 start = g_get_monotonic_time();
  if (!g_file_test("/proc/net/route", G_FILE_TEST_EXISTS))
    return TRUE;
  while (!has_default_route()) {
    if (!has_carrier() || g_get_monotonic_time() - start > 5 * G_USEC_PER_SEC)
      return FALSE;
    g_usleep(200 * 1000);
  }
  start = g_get_monotonic_time();
  do {
    if (reachable(start + 8 * G_USEC_PER_SEC))
      return TRUE;
    g_usleep(500 * 1000);
  } while (g_get_monotonic_time() - start < 3 * G_USEC_PER_SEC);
  return FALSE;
}

typedef struct {
  char *label;
  char *path;
  const Platform *plat;
} Downloaded;

static void downloaded_free(gpointer p) {
  Downloaded *d = p;
  g_free(d->label);
  g_free(d->path);
  g_free(d);
}

static void downloaded_add(GPtrArray *games, GHashTable *seen, const char *path,
                           const Platform *p) {
  Downloaded *d;
  char *base;
  if (g_hash_table_contains(seen, path) ||
      !g_file_test(path, G_FILE_TEST_IS_REGULAR))
    return;
  g_hash_table_add(seen, g_strdup(path));
  base = g_path_get_basename(path);
  d = g_new0(Downloaded, 1);
  d->label = g_strdup_printf("%s (%s)", base, p->name);
  d->path = g_strdup(path);
  d->plat = p;
  g_ptr_array_add(games, d);
  g_free(base);
}

static gint downloaded_cmp(gconstpointer a, gconstpointer b) {
  const Downloaded *x = *(Downloaded *const *)a, *y = *(Downloaded *const *)b;
  return g_ascii_strcasecmp(x->label, y->label);
}

typedef struct {
  GPtrArray *games;
  GHashTable *seen;
} DownloadedList;

static void downloaded_search(const char *key, const char *path,
                              gpointer data) {
  DownloadedList *l = data;
  const char *slash = strchr(key, '/');
  for (size_t i = 0; slash && i < G_N_ELEMENTS(platforms); i++)
    if (strlen(platforms[i].dir) == (size_t)(slash - key) &&
        !strncmp(platforms[i].dir, key, (size_t)(slash - key)) &&
        available(&platforms[i]))
      downloaded_add(l->games, l->seen, path, &platforms[i]);
}

static GPtrArray *downloaded_games(void) {
  GPtrArray *games = g_ptr_array_new_with_free_func(downloaded_free);
  GHashTable *seen =
      g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  library_search_each(downloaded_search, &(DownloadedList){games, seen});
  for (size_t i = 0; i < G_N_ELEMENTS(platforms); i++) {
    const Platform *p = &platforms[i];
    char *dir = rom_dir_for(p);
    GDir *d = available(p) ? g_dir_open(dir, 0, NULL) : NULL;
    const char *n;
    while (d && (n = g_dir_read_name(d))) {
      if (n[0] != '.' && ext_in(n, p->exts)) {
        char *f = g_build_filename(dir, n, NULL);
        downloaded_add(games, seen, f, p);
        g_free(f);
      }
    }
    if (d)
      g_dir_close(d);
    g_free(dir);
  }
  g_hash_table_destroy(seen);
  g_ptr_array_sort(games, downloaded_cmp);
  return games;
}

static char *pick(const char *title, const char *lines) {
  char *fuzzel = g_find_program_in_path("fuzzel"),
       *self = g_file_read_link("/proc/self/exe", NULL), *out = NULL, *prompt;
  const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
  GSubprocess *sp;
  prompt = g_strdup_printf("%s ❯ ", title);
  if (fuzzel && desktop && !strcmp(desktop, "dwl"))
    sp = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                              G_SUBPROCESS_FLAGS_STDOUT_PIPE,
                          NULL, fuzzel, "--dmenu", "--prompt", prompt, NULL);
  else
    sp = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL,
        self ? self : "tinyhat-play", "--choose", title, NULL);
  if (sp) {
    if (!g_subprocess_communicate_utf8(sp, lines, NULL, &out, NULL, NULL) ||
        !g_subprocess_get_if_exited(sp) || g_subprocess_get_exit_status(sp)) {
      g_free(out);
      out = NULL;
    }
    g_object_unref(sp);
  }
  if (out)
    g_strchomp(out);
  g_free(prompt);
  g_free(self);
  g_free(fuzzel);
  return out;
}

static int offline_menu(void) {
  GPtrArray *games = downloaded_games();
  GString *lines = g_string_new(NULL);
  char *chosen;
  int rc = 0;
  if (!games->len) {
    notify("The system appears to be offline",
           "No games have been downloaded yet. Connect to the internet to "
           "search for homebrew games.");
    fputs("tinyhat-play: the system appears to be offline, and no games have "
          "been downloaded yet\n",
          stderr);
    g_ptr_array_free(games, TRUE);
    g_string_free(lines, TRUE);
    return 1;
  }
  notify("The system appears to be offline",
         "Choose one of the downloaded games instead.");
  for (guint i = 0; i < games->len; i++)
    g_string_append_printf(lines, "%s\n",
                           ((Downloaded *)games->pdata[i])->label);
  chosen = pick("Offline, play a downloaded game", lines->str);
  for (guint i = 0; chosen && *chosen && i < games->len; i++) {
    Downloaded *d = games->pdata[i];
    GError *err = NULL;
    if (strcmp(d->label, chosen))
      continue;
    plat = d->plat;
    if (!spawn_game(d->path, FALSE, &err)) {
      fprintf(stderr, "tinyhat-play: could not start the emulator: %s\n",
              err->message);
      g_error_free(err);
      rc = 1;
    }
    break;
  }
  g_free(chosen);
  g_string_free(lines, TRUE);
  g_ptr_array_free(games, TRUE);
  return rc;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--choose"))
    return choose(argc > 2 ? argv[2] : "Choose");
  curl_global_init(CURL_GLOBAL_DEFAULT);
  share = curl_share_init();
  if (share) {
    curl_share_setopt(share, CURLSHOPT_LOCKFUNC, share_lock_cb);
    curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb);
    curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
  }
  if (argc > 1) {
    GString *q = g_string_new(NULL);
    char *query;
    Job *job;
    int first = 1;
    headless = TRUE;
    if (argc > 2 && !strcmp(argv[1], "--platform")) {
      for (size_t i = 0; i < G_N_ELEMENTS(platforms) && !headless_one; i++)
        if (!g_ascii_strcasecmp(argv[2], platforms[i].dir) &&
            available(&platforms[i])) {
          plat = &platforms[i];
          headless_one = TRUE;
        }
      if (!headless_one) {
        fprintf(stderr, "tinyhat-play: unknown platform: %s\n", argv[2]);
        curl_global_cleanup();
        return 1;
      }
      first = 3;
    }
    for (int i = first; i < argc; i++) {
      if (i > first)
        g_string_append_c(q, ' ');
      g_string_append(q, argv[i]);
    }
    query = g_strstrip(g_string_free(q, FALSE));
    if (!*query) {
      fputs(
          "usage: tinyhat-play [--platform "
          "snes|gba|genesis|c64|dos|tic80|nes|sms|chip8|zx|wine] [game name]\n",
          stderr);
      curl_global_cleanup();
      return 1;
    }
    job = g_new0(Job, 1);
    job->query = query;
    job->run_setup = FALSE;
    worker(job);
    curl_global_cleanup();
    return play_ok ? 0 : 1;
  }
  if (!online()) {
    int rc = offline_menu();
    curl_global_cleanup();
    return rc;
  }
  gtk_init();
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  win = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(win), "Homebrew Search");
  gtk_window_set_default_size(GTK_WINDOW(win), 420, -1);
  g_signal_connect(win, "destroy", G_CALLBACK(on_destroy), loop);
  GtkEventController *keys = gtk_event_controller_key_new();
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), NULL);
  gtk_widget_add_controller(win, keys);
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                 GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll),
                                                   TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), box);
  gtk_window_set_child(GTK_WINDOW(win), scroll);
  bool narrow = false;
  g_autoptr(GdkMonitor) monitor = g_list_model_get_item(
      gdk_display_get_monitors(gtk_widget_get_display(win)), 0);
  if (monitor) {
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    narrow = area.width < 480;
  }
  size_t columns = narrow ? 2 : 3;
  GtkWidget *label = gtk_label_new(
      "Choose a platform, then search for a homebrew game to download and run. "
      "It may take a little while to launch it.");
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(label), 40);
  gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
  gtk_widget_set_vexpand(label, TRUE);
  gtk_box_append(GTK_BOX(box), label);
  GtkWidget *grid = gtk_grid_new();
  gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
  gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
  gtk_grid_set_column_homogeneous(GTK_GRID(grid), FALSE);
  for (size_t i = 0, pos = 0; i < G_N_ELEMENTS(radio_order); i++) {
    int idx = radio_order[i];
    GtkWidget *radio;
    if (!available(&platforms[idx]))
      continue;
    radio = gtk_check_button_new_with_label(platforms[idx].name);
    if (pos)
      gtk_check_button_set_group(GTK_CHECK_BUTTON(radio),
                                 GTK_CHECK_BUTTON(radios[radio_order[0]]));
    radios[idx] = radio;
    g_signal_connect(radio, "toggled", G_CALLBACK(on_platform_toggled),
                     (gpointer)&platforms[idx]);
    gtk_grid_attach(GTK_GRID(grid), radio, (int)(pos % columns),
                    (int)(pos / columns), 1, 1);
    pos++;
  }
  gtk_box_append(GTK_BOX(box), grid);
  setup_check = gtk_check_button_new_with_label("Run setup first");
  gtk_check_button_set_active(GTK_CHECK_BUTTON(setup_check), FALSE);
  gtk_widget_set_visible(setup_check, FALSE);
  gtk_box_append(GTK_BOX(box), setup_check);
  turbo_check = gtk_check_button_new_with_label("Turbo");
  gtk_check_button_set_active(GTK_CHECK_BUTTON(turbo_check), TRUE);
  gtk_widget_set_tooltip_text(
      turbo_check,
      "Turn it off for early DOS games (around 1981-1987) that run too fast. "
      "Runs at about the speed of the original 4.77 MHz IBM PC.");
  gtk_widget_set_visible(turbo_check, FALSE);
  gtk_box_append(GTK_BOX(box), turbo_check);
  ignore_cache_check =
      gtk_check_button_new_with_label("Ignore previously downloaded files");
  gtk_box_append(GTK_BOX(box), ignore_cache_check);
  gtk_check_button_set_active(GTK_CHECK_BUTTON(radios[last_platform()]), TRUE);
  entry = gtk_entry_new();
  g_signal_connect(entry, "activate", G_CALLBACK(on_play), NULL);
  gtk_box_append(GTK_BOX(box), entry);
  button = gtk_button_new_with_label("Play");
  g_signal_connect(button, "clicked", G_CALLBACK(on_play), NULL);
  gtk_box_append(GTK_BOX(box), button);
  statuslbl = gtk_label_new("");
  gtk_label_set_ellipsize(GTK_LABEL(statuslbl), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_vexpand(statuslbl, TRUE);
  gtk_box_append(GTK_BOX(box), statuslbl);
  gtk_window_set_focus(GTK_WINDOW(win), entry);
  scroller = scroll;
  content = box;
  fit_window();
  gtk_window_present(GTK_WINDOW(win));
  gtk_widget_grab_focus(entry);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);
  curl_global_cleanup();
  return 0;
}
