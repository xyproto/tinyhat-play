#include "romnames.h"
#include <stdio.h>
#include <string.h>

enum { BAD = 1000, CHANGED = 300, UNFINISHED = 200 };

static const struct {
  const char *tag, *text;
  int rank;
} tags[] = {
    {"W", "World", 0},
    {"World", "World", 0},
    {"U", "USA", 1},
    {"USA", "USA", 1},
    {"UE", "USA, Europe", 0},
    {"JUE", "World", 0},
    {"JU", "Japan, USA", 1},
    {"E", "Europe", 2},
    {"EU", "Europe", 2},
    {"Europe", "Europe", 2},
    {"UK", "UK", 3},
    {"Australia", "Australia", 4},
    {"A", "Australia", 4},
    {"Canada", "Canada", 4},
    {"G", "Germany", 10},
    {"Germany", "Germany", 10},
    {"F", "France", 10},
    {"France", "France", 10},
    {"S", "Spain", 10},
    {"Spain", "Spain", 10},
    {"I", "Italy", 10},
    {"Italy", "Italy", 10},
    {"Sweden", "Sweden", 10},
    {"Netherlands", "Netherlands", 10},
    {"J", "Japan", 20},
    {"Japan", "Japan", 20},
    {"K", "Korea", 21},
    {"Korea", "Korea", 21},
    {"B", "Brazil", 21},
    {"Brazil", "Brazil", 21},
    {"China", "China", 21},
    {"Asia", "Asia", 21},
    {"PD", "Public domain", 5},
    {"Unl", "Unlicensed", 5},
    {"Beta", "Beta", UNFINISHED},
    {"Proto", "Prototype", UNFINISHED},
    {"Prototype", "Prototype", UNFINISHED},
    {"Demo", "Demo", UNFINISHED},
    {"Sample", "Sample", UNFINISHED},
    {"Hack", "Changed", CHANGED},
};

static const struct {
  const char *plat, *label, *exts, *dirs;
} platforms[] = {
    {"nes", "NES", " nes fds unf unif ", " nes nesh fc famicom fds "},
    {"snes", "SNES", " sfc smc fig swc ", " snes snesh sfc superfamicom "},
    {"gb", "Game Boy", " gb gbc ", " gb gbc gbh gbch gameboy "},
    {"gba", "Game Boy Advance", " gba ", " gba gbah "},
    {"genesis", "Mega Drive", " md gen smd ",
     " genesis md megadrive mega-drive megadrive-japan segagenesis "},
    {"sms", "Master System", " sms gg ",
     " sms gg mastersystem gamegear gamegearh master-system "},
    {"c64", "C64", " d64 d71 d81 g64 prg t64 crt p00 ", " c64 commodore64 "},
    {"zx", "ZX Spectrum", " tzx z80 sna szx trd scl rzx ",
     " zx zxspectrum spectrum "},
    {"tic80", "TIC-80", " tic tic80 ", " tic80 tic-80 "},
    {"chip8", "CHIP-8", " ch8 c8 sc8 xo8 ", " chip8 chip-8 "},
    {"dos", "DOS", "", " dos msdos ms-dos "},
    {"win32", "Windows", "", " windows win32 win64 "},
    {"win16", "Windows 3", "", " win16 win3x "},
    {"scummvm", "ScummVM", "", " scummvm "},
};

const char *rom_platform_of_folder(const char *name) {
  char *lower = g_ascii_strdown(name, -1);
  char *word = g_strdup_printf(" %s ", lower);
  const char *found = NULL;
  for (guint p = 0; *lower && p < G_N_ELEMENTS(platforms) && !found; p++)
    if (strstr(platforms[p].dirs, word))
      found = platforms[p].plat;
  g_free(word);
  g_free(lower);
  return found;
}

static const char *in_dirs(const char *path) {
  char **parts = g_strsplit(path, "/", -1);
  const char *found = NULL;
  for (int i = (int)g_strv_length(parts) - 2; i >= 0 && !found; i--)
    found = rom_platform_of_folder(parts[i]);
  g_strfreev(parts);
  return found;
}

static gboolean c64_tape(const char *path) {
  char head[12] = "";
  FILE *f = fopen(path, "rb");
  if (!f)
    return FALSE;
  gboolean yes =
      fread(head, 1, 12, f) == 12 && !memcmp(head, "C64-TAPE-RAW", 12);
  fclose(f);
  return yes;
}

const char *rom_platform_of_file(const char *path) {
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  const char *dot = strrchr(base, '.');
  if (!dot || dot == base || strlen(dot) > 6)
    return NULL;
  char *ext = g_ascii_strdown(dot + 1, -1);
  char *word = g_strdup_printf(" %s ", ext);
  const char *found = NULL;
  for (guint i = 0; i < G_N_ELEMENTS(platforms) && !found; i++)
    if (strstr(platforms[i].exts, word))
      found = platforms[i].plat;
  if (!found && !strcmp(ext, "tap"))
    found = c64_tape(path) ? "c64" : "zx";
  if (!found &&
      (!strcmp(ext, "bin") || !strcmp(ext, "zip") || !strcmp(ext, "dsk"))) {
    const char *dir = in_dirs(path);
    if (dir && ((!strcmp(ext, "bin") && !strcmp(dir, "genesis")) ||
                (!strcmp(ext, "zip") && !strcmp(dir, "snes")) ||
                (!strcmp(ext, "dsk") && !strcmp(dir, "zx"))))
      found = dir;
  }
  g_free(word);
  g_free(ext);
  return found;
}

gboolean rom_name_is_vague(const char *name) {
  static const char *const sure[] = {
      ".nes", ".fds", ".sfc", ".smc", ".gb",  ".gbc", ".gba", ".zip",
      ".sms", ".gg",  ".bin", ".dsk", ".d64", ".t64", ".tzx", ".z80"};
  const char *dot = strrchr(name, '.');
  for (guint i = 0; dot && i < G_N_ELEMENTS(sure); i++)
    if (!g_ascii_strcasecmp(dot, sure[i]))
      return FALSE;
  return TRUE;
}

gboolean rom_content_ok(const char *path) {
  guchar head[512];
  FILE *f = fopen(path, "rb");
  if (!f)
    return FALSE;
  size_t n = fread(head, 1, sizeof head, f), text = 0;
  fclose(f);
  while (text < n &&
         (head[text] >= 128 || head[text] == '\t' || head[text] == '\n' ||
          head[text] == '\r' || (head[text] >= 32 && head[text] < 127)))
    text++;
  if (n < 16 || text == n)
    return FALSE;
  const char *dot = strrchr(path, '.');
  if (dot && !g_ascii_strcasecmp(dot, ".crt"))
    return !memcmp(head, "C64 CARTRIDGE", 13);
  return TRUE;
}

const char *rom_platform_label(const char *platform) {
  for (guint i = 0; i < G_N_ELEMENTS(platforms); i++)
    if (!strcmp(platforms[i].plat, platform))
      return platforms[i].label;
  return platform;
}

static void add(GString *v, const char *text) {
  if (!text || !*text || strstr(v->str, text))
    return;
  if (v->len)
    g_string_append(v, ", ");
  g_string_append(v, text);
}

static void round_tag(const char *tag, GString *v, int *region, int *other) {
  char **parts = g_strsplit(tag, ",", -1);
  for (char **p = parts; *p; p++) {
    const char *t = g_strstrip(*p);
    gboolean known = FALSE;
    for (guint i = 0; i < G_N_ELEMENTS(tags) && !known; i++) {
      size_t len = strlen(tags[i].tag);
      if (g_ascii_strncasecmp(t, tags[i].tag, len) ||
          (t[len] && !(len > 3 && t[len] == ' ')))
        continue;
      known = TRUE;
      if (tags[i].rank >= UNFINISHED)
        *other += tags[i].rank;
      else
        *region = MIN(*region, tags[i].rank);
      add(v, t[len] && len > 1 ? t : tags[i].text);
    }
    if (known)
      continue;
    if (!g_ascii_strncasecmp(t, "Rev", 3) || !g_ascii_strncasecmp(t, "V1.", 3))
      *other -= 1;
    add(v, t);
  }
  g_strfreev(parts);
}

static void square_tag(const char *t, GString *v, int *other) {
  if (!strcmp(t, "!"))
    *other -= 2;
  else if (g_ascii_toupper(*t) == 'T' && (t[1] == '+' || t[1] == '-')) {
    add(v, "Translated");
    *other += 15;
  } else if (strchr("bhotpfa", *t) &&
             (!t[1] || g_ascii_isdigit(t[1]) || t[1] == '+')) {
    static const char *const text[] = {
        ['b'] = "Damaged copy", ['h'] = "Changed", ['o'] = "Oversized",
        ['t'] = "Trainer",      ['p'] = "Pirate",  ['f'] = "Fixed",
        ['a'] = "Alternative"};
    static const int cost[] = {['b'] = BAD, ['h'] = CHANGED, ['o'] = 50,
                               ['t'] = 60,  ['p'] = 70,      ['f'] = 30,
                               ['a'] = 25};
    add(v, text[(int)*t]);
    *other += cost[(int)*t];
  } else {
    add(v, t);
  }
}

static void move_article(char **title) {
  static const char *const articles[] = {", The", ", A", ", An"};
  for (guint i = 0; i < G_N_ELEMENTS(articles); i++) {
    const char *a = articles[i];
    char *at = strstr(*title, a);
    char next = at ? at[strlen(a)] : 'x';
    if (at && (!next || !strncmp(at + strlen(a), " - ", 3) || next == ':')) {
      char *new = g_strdup_printf("%s %.*s%s", a + 2, (int)(at - *title),
                                  *title, at + strlen(a));
      g_free(*title);
      *title = new;
      return;
    }
  }
}

static void calm_capitals(char *t) {
  if (strlen(t) <= 4 || strchr(t, '.'))
    return;
  int words = 0;
  for (const char *c = t; *c; c++) {
    if (g_ascii_islower(*c) || (guchar)*c >= 128)
      return;
    if (g_ascii_isalpha(*c) && (c == t || !g_ascii_isalpha(c[-1])))
      words++;
  }
  if (!words)
    return;
  for (char *w = t; *w;) {
    if (!g_ascii_isalpha(*w)) {
      w++;
      continue;
    }
    size_t len = strspn(w, "ABCDEFGHIJKLMNOPQRSTUVWXYZ'");
    if (strspn(w, "IVX") != len)
      for (size_t i = 1; i < len; i++)
        w[i] = g_ascii_tolower(w[i]);
    w += len;
  }
}

static char *sort_key(const char *title) {
  const char *t = title;
  if (!g_ascii_strncasecmp(t, "The ", 4))
    t += 4;
  char *flat = g_str_to_ascii(t, "C");
  GString *k = g_string_new(NULL);
  for (const char *c = flat; *c; c++) {
    if (g_ascii_isalnum(*c))
      g_string_append_c(k, g_ascii_tolower(*c));
    else if (*c == '&')
      g_string_append(k, "and");
    else if (*c == '+')
      g_string_append(k, "plus");
  }
  if (!k->len)
    g_string_append(k, title);
  g_free(flat);
  return g_string_free(k, FALSE);
}

void rom_name_parse(const char *filename, rom_name *n) {
  char *base = g_path_get_basename(filename);
  if (!g_utf8_validate(base, -1, NULL)) {
    char *valid = g_utf8_make_valid(base, -1);
    g_free(base);
    base = valid;
  }
  char *dot = strrchr(base, '.');
  if (dot && dot != base)
    *dot = '\0';
  gboolean spaced = strchr(base, ' ') != NULL;
  GString *title = g_string_new(NULL), *version = g_string_new(NULL);
  int region = 100, other = 0;
  for (const char *c = base; *c; c++) {
    const char *end = *c == '('   ? strchr(c, ')')
                      : *c == '[' ? strchr(c, ']')
                                  : NULL;
    if (end && title->len) {
      char *tag = g_strndup(c + 1, (gsize)(end - c - 1));
      if (*c == '(')
        round_tag(tag, version, &region, &other);
      else if (*tag)
        square_tag(tag, version, &other);
      g_free(tag);
      c = end;
      if (title->str[title->len - 1] != ' ')
        g_string_append_c(title, ' ');
      continue;
    }
    char ch = *c == '_' ? ' ' : *c;
    if (ch == '.' && !spaced && c[1] && !strchr(base, '_'))
      ch = ' ';
    if (ch == ' ' && title->len && title->str[title->len - 1] == ' ')
      continue;
    g_string_append_c(title, ch);
  }
  n->title = g_strstrip(g_string_free(title, FALSE));
  if (!*n->title) {
    g_free(n->title);
    n->title = g_strdup(base);
  }
  size_t digits = strspn(n->title, "0123456789");
  if (digits >= 3 && !strncmp(n->title + digits, " - ", 3) &&
      n->title[digits + 3])
    memmove(n->title, n->title + digits + 3, strlen(n->title + digits + 3) + 1);
  calm_capitals(n->title);
  move_article(&n->title);
  n->sort = sort_key(n->title);
  n->version = g_string_free(version, FALSE);
  n->rank = (region == 100 ? 6 : region) * 4 + other;
  g_free(base);
}

void rom_name_clear(rom_name *n) {
  g_clear_pointer(&n->title, g_free);
  g_clear_pointer(&n->sort, g_free);
  g_clear_pointer(&n->version, g_free);
}
