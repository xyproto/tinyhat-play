#include "programs.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

void norm(const char *in, char *out, size_t n) {
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 1 < n; i++)
    if (isalnum((unsigned char)in[i]))
      out[j++] = (char)tolower((unsigned char)in[i]);
  out[j] = '\0';
}

char *stem(const char *name) {
  char *b = g_path_get_basename(name);
  char *dot = strrchr(b, '.');
  if (dot && dot != b)
    *dot = '\0';
  return b;
}

int ext_in(const char *name, const char *bag) {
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

char *dos_resolve_cmd(const char *dir, const char *cmd) {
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

int pe_header_ok(const char *path, int want_pe) {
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

int iso_ok(const char *path) {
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

int dos_file_ok(const char *path) {
  if (ext_in(path, " bat "))
    return bat_ok(path);
  if (ext_in(path, " exe "))
    return pe_header_ok(path, 0);
  if (ext_in(path, " iso "))
    return iso_ok(path);
  return 1;
}

static int same_name(const char *ns, const char *name) {
  char nw[256];
  if (!name)
    return 0;
  norm(name, nw, sizeof(nw));
  return nw[0] && (!strcmp(ns, nw) || (strlen(ns) == 8 && !strncmp(ns, nw, 8)));
}

int name_affinity(const char *a, const char *b) {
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

int dos_junk(const char *ns) {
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

void dos_scan(const char *dir, int depth, int kind, const char *game,
              const char *query, char **best, int *best_rank, int *best_depth) {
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
        dos_scan(p, depth + 1, kind, game, query, best, best_rank, best_depth);
      g_free(p);
      continue;
    }
    if (kind)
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
    if ((kind && !pe_header_ok(p, kind)) || (!kind && !dos_file_ok(p))) {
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
