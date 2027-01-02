#include "library.h"
#include "programs.h"
#include "romnames.h"
#include <dirent.h>
#include <gio/gunixmounts.h>
#include <gtk/gtk.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAD_KEYS                                                               \
  "b=enter a=esc x=f2 y=keyboard back=f3 l=left r=right "                      \
  "l2=pageup r2=pagedown"
#define MAX_DEPTH 6
#define MAX_COVERS 400
#define BUNDLED "/usr/share/games"

typedef struct {
  GObject parent;
  library_rom **versions;
  guint n;
} RomGame;
typedef GObjectClass RomGameClass;

G_DEFINE_TYPE(RomGame, rom_game, G_TYPE_OBJECT)

typedef struct {
  GPtrArray *roots, *lists;
} scan_result;

static GtkApplication *app;
static GtkWidget *win, *view, *view_scroll, *tabs, *tabs_scroll, *search,
    *pages, *status, *hints, *heading;
static GListStore *store;
static GtkSingleSelection *selection;
static GPtrArray *roms, *all, *tab_ids;
static char *tab, *wanted;
static GString *filter;
static RomGame *inside;
static gboolean scanning, scan_again, playing, has_pad;
static GHashTable *covers;
static int cover_size = 72;

static char nothing[] = "";
static library_rom starters[] = {
    {.path = nothing,
     .root = nothing,
     .platform = "c64",
     .title = "Start BASIC",
     .sort = nothing,
     .version = nothing},
    {.path = nothing,
     .root = nothing,
     .platform = "zx",
     .title = "Start BASIC",
     .sort = nothing,
     .version = nothing},
    {.path = nothing,
     .root = nothing,
     .platform = "snes",
     .title = "Start ZSNES",
     .sort = nothing,
     .version = nothing},
};

static void rom_game_finalize(GObject *o) {
  g_free(((RomGame *)o)->versions);
  G_OBJECT_CLASS(rom_game_parent_class)->finalize(o);
}

static void rom_game_class_init(RomGameClass *c) {
  c->finalize = rom_game_finalize;
}

static void rom_game_init(RomGame *g) { (void)g; }

static RomGame *game_new(library_rom **versions, guint n) {
  RomGame *g = g_object_new(rom_game_get_type(), NULL);
  g->versions = g_memdup2(versions, n * sizeof *versions);
  g->n = n;
  return g;
}

static library_rom *best(const RomGame *g) {
  library_rom *b = g->versions[0];
  for (guint i = 1; i < g->n; i++)
    if (g->versions[i]->last_played > b->last_played)
      b = g->versions[i];
  return b;
}

static gboolean starter(const RomGame *g) { return !*g->versions[0]->path; }

static gboolean favorite(const RomGame *g) {
  for (guint i = 0; i < g->n; i++)
    if (g->versions[i]->favorite)
      return TRUE;
  return FALSE;
}

static gboolean have(const char *program) {
  char *path = g_find_program_in_path(program);
  gboolean found = path != NULL;
  g_free(path);
  return found;
}

static char *scummvm_ini(void) {
  return g_build_filename(g_get_user_config_dir(), "scummvm", "scummvm.ini",
                          NULL);
}

static GPtrArray *find_roots(void) {
  GPtrArray *roots = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(roots, g_build_filename(g_get_home_dir(), "roms", NULL));
  GList *mounts = g_unix_mount_entries_get(NULL);
  for (GList *l = mounts; l; l = l->next) {
    const char *path = g_unix_mount_entry_get_mount_path(l->data);
    if (g_str_has_prefix(path, "/media/") ||
        g_str_has_prefix(path, "/run/media/"))
      g_ptr_array_add(roots, g_strdup(path));
  }
  g_list_free_full(mounts, (GDestroyNotify)g_unix_mount_entry_free);
  if (have("scummvm")) {
    g_ptr_array_add(roots, g_strdup(BUNDLED));
    g_ptr_array_add(roots, g_build_filename(g_get_user_data_dir(), "tinyhat",
                                            "scummvm", NULL));
    g_ptr_array_add(roots, scummvm_ini());
  }
  g_ptr_array_add(roots, NULL);
  return roots;
}

static gboolean only_pictures(const char *dir) {
  static const char *const names[] = {"images", "media",  "snap",
                                      "videos", "covers", "boxart"};
  for (guint i = 0; i < G_N_ELEMENTS(names); i++)
    if (!g_ascii_strcasecmp(dir, names[i]))
      return TRUE;
  return FALSE;
}

static gboolean has_number(const char *n) {
  return g_ascii_isdigit(n[0]) && g_ascii_isdigit(n[1]) &&
         g_ascii_isdigit(n[2]) && n[3] == ' ' && n[4] && n[4] != '.';
}

static gboolean is_numbered(DIR *d) {
  int with = 0, without = 0;
  for (struct dirent *e; (e = readdir(d));)
    if (*e->d_name != '.' && e->d_type != DT_DIR &&
        !rom_name_is_vague(e->d_name))
      has_number(e->d_name) ? with++ : without++;
  rewinddir(d);
  return with >= 10 && with > without;
}

static void add_rom(GPtrArray *out, const char *path, const char *platform,
                    const char *filename) {
  rom_name name = {0};
  rom_name_parse(filename, &name);
  library_rom *r = g_new0(library_rom, 1);
  r->path = g_strdup(path);
  r->platform = g_strdup(platform);
  r->title = g_strdup(name.title);
  r->sort = g_strdup(name.sort);
  r->version = g_strdup(name.version);
  r->rank = name.rank;
  rom_name_clear(&name);
  g_ptr_array_add(out, r);
}

static void add_game(GPtrArray *out, const char *path, const char *platform,
                     const char *name) {
  char *whole = g_strconcat(name, ".", NULL);
  add_rom(out, path, platform, whole);
  g_free(whole);
}

static gboolean is_system(DIR *d) {
  static const char *const names[] = {"command.com",  "format.com", "himem.sys",
                                      "explorer.exe", "system32",   "win.com"};
  gboolean found = FALSE;
  for (struct dirent *e; !found && (e = readdir(d));)
    for (guint i = 0; i < G_N_ELEMENTS(names) && !found; i++)
      found = !g_ascii_strcasecmp(e->d_name, names[i]);
  rewinddir(d);
  return found;
}

static gboolean can_run(int kind) {
  return kind == DOS_PROGRAM     ? have("dosbox-x")
         : kind == WIN16_PROGRAM ? have("tinywin16") || have("wine")
                                 : have("wine");
}

static char *main_program(const char *path, const char *name, int kind) {
  char *best = NULL, *base, word[256];
  int rank = 0, depth = 0;
  if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
    dos_scan(path, 0, kind, name, name, &best, &rank, &depth);
    return best;
  }
  base = stem(name);
  norm(base, word, sizeof word);
  g_free(base);
  gboolean ok = ext_in(name, kind ? " exe " : " exe com bat ") &&
                !dos_junk(word) &&
                (kind ? pe_header_ok(path, kind) : dos_file_ok(path));
  return ok ? g_strdup(path) : NULL;
}

static void scan_programs(DIR *d, const char *dir, const char *platform,
                          GPtrArray *out) {
  gboolean dos = !strcmp(platform, "dos");
  for (struct dirent *e; (e = readdir(d));) {
    const char *n = e->d_name;
    char *path = g_build_filename(dir, n, NULL);
    if (*n != '.' && e->d_type != DT_LNK && !only_pictures(n) &&
        g_utf8_validate(path, -1, NULL)) {
      int kind = dos ? DOS_PROGRAM : WINDOWS_PROGRAM;
      char *program = can_run(kind) ? main_program(path, n, kind) : NULL;
      if (!dos && !program && can_run(WIN16_PROGRAM))
        program = main_program(path, n, kind = WIN16_PROGRAM);
      if (program && g_utf8_validate(program, -1, NULL))
        (strcmp(program, path) ? add_game : add_rom)(out, program,
                                                     dos ? "dos"
                                                     : kind == WIN16_PROGRAM
                                                         ? "win16"
                                                         : "win32",
                                                     n);
      g_free(program);
    }
    g_free(path);
  }
}

static void scan_adventures(DIR *d, const char *dir, GPtrArray *out) {
  static const char *const other[] = {"extra", "extras", "saves", "themes",
                                      "icons"};
  for (struct dirent *e; (e = readdir(d));) {
    const char *n = e->d_name;
    char *path = g_build_filename(dir, n, NULL);
    gboolean game = *n != '.' && e->d_type != DT_LNK && !only_pictures(n) &&
                    g_utf8_validate(path, -1, NULL) &&
                    g_file_test(path, G_FILE_TEST_IS_DIR);
    for (guint i = 0; i < G_N_ELEMENTS(other) && game; i++)
      game = g_ascii_strcasecmp(n, other[i]) != 0;
    if (game)
      add_game(out, path, "scummvm", n);
    g_free(path);
  }
}

static gboolean scan_games(const char *dir, const char *platform,
                           GPtrArray *out) {
  gboolean adventures = !strcmp(platform, "scummvm");
  if (!adventures && strcmp(platform, "dos") && strcmp(platform, "win32") &&
      strcmp(platform, "win16"))
    return FALSE;
  DIR *d = opendir(dir);
  if (d && adventures && have("scummvm"))
    scan_adventures(d, dir, out);
  else if (d && !adventures && !is_system(d))
    scan_programs(d, dir, platform, out);
  if (d)
    closedir(d);
  return TRUE;
}

static char *scan_ini(const char *ini, const char *wanted, GPtrArray *out) {
  char *text = NULL, *target = NULL, *path = NULL, *title = NULL, *found = NULL;
  g_file_get_contents(ini, &text, NULL, NULL);
  char **lines = g_strsplit(text ? text : "", "\n", -1);
  for (guint i = 0;; i++) {
    char *l = lines[i] ? g_strchomp(lines[i]) : NULL;
    if (l && *l != '[') {
      if (g_str_has_prefix(l, "path=")) {
        g_free(path);
        path = g_canonicalize_filename(l + 5, "/");
      } else if (g_str_has_prefix(l, "description=")) {
        g_free(title);
        title = g_strdup(l + 12);
      }
      continue;
    }
    if (target && path && g_utf8_validate(path, -1, NULL)) {
      if (wanted && !found && !strcmp(path, wanted))
        found = g_strdup(target);
      if (out && g_file_test(path, G_FILE_TEST_IS_DIR))
        add_game(out, path, "scummvm", title && *title ? title : target);
    }
    g_clear_pointer(&target, g_free);
    g_clear_pointer(&path, g_free);
    g_clear_pointer(&title, g_free);
    if (!l)
      break;
    target = g_strndup(l + 1, strcspn(l + 1, "]"));
  }
  g_strfreev(lines);
  g_free(text);
  return found;
}

static void scan_bundled(GPtrArray *out) {
  static const char *const games[][2] = {
      {BUNDLED "/bass", "Beneath a Steel Sky"}, {BUNDLED "/soltys", "Soltys"}};
  for (guint i = 0; i < G_N_ELEMENTS(games); i++)
    if (g_file_test(games[i][0], G_FILE_TEST_IS_DIR))
      add_game(out, games[i][0], "scummvm", games[i][1]);
}

static void scan_dir(const char *dir, int depth, GPtrArray *out) {
  DIR *d = opendir(dir);
  struct dirent *e;
  gboolean numbered = d && is_numbered(d);
  while (d && (e = readdir(d))) {
    const char *n = e->d_name;
    if (*n == '.')
      continue;
    char *path = g_build_filename(dir, n, NULL);
    struct stat st;
    const char *plat;
    gboolean folder = e->d_type == DT_DIR, file = e->d_type == DT_REG;
    if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK) {
      gboolean link = lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
      gboolean ok = stat(path, &st) == 0;
      folder = ok && !link && S_ISDIR(st.st_mode);
      file = ok && S_ISREG(st.st_mode);
    }
    if (folder && depth < MAX_DEPTH && !(depth && only_pictures(n))) {
      plat = rom_platform_of_folder(n);
      if (!plat || !scan_games(path, plat, out))
        scan_dir(path, depth + 1, out);
    } else if (file && g_utf8_validate(path, -1, NULL) &&
               (plat = rom_platform_of_file(path)) &&
               (!rom_name_is_vague(n) || rom_content_ok(path))) {
      add_rom(out, path, plat, numbered && has_number(n) ? n + 4 : n);
    }
    g_free(path);
  }
  if (d)
    closedir(d);
}

static GPtrArray *scan_root(const char *root) {
  if (access(root, R_OK) != 0)
    return NULL;
  GPtrArray *list =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_rom_free);
  if (!strcmp(root, BUNDLED))
    scan_bundled(list);
  else if (g_str_has_suffix(root, "/scummvm.ini"))
    scan_ini(root, NULL, list);
  else if (!g_str_has_suffix(root, "/scummvm") ||
           !scan_games(root, "scummvm", list))
    scan_dir(root, 0, list);
  return list;
}

static void scan_result_free(scan_result *r) {
  for (guint i = 0; i < r->lists->len; i++)
    if (g_ptr_array_index(r->lists, i))
      g_ptr_array_unref(g_ptr_array_index(r->lists, i));
  g_ptr_array_unref(r->lists);
  g_ptr_array_unref(r->roots);
  g_free(r);
}

static void scan_thread(GTask *t, gpointer src, gpointer data,
                        GCancellable *c) {
  (void)src;
  (void)c;
  scan_result *r = data;
  for (guint i = 0; i + 1 < r->roots->len; i++)
    g_ptr_array_add(r->lists, scan_root(g_ptr_array_index(r->roots, i)));
  g_task_return_boolean(t, TRUE);
}

static const char *const *root_list(GPtrArray *roots) {
  return (const char *const *)roots->pdata;
}

static gboolean in_filter(const RomGame *g, char **words) {
  library_rom *r = g->versions[0];
  char *text = g_strdup_printf("%s %s %s", r->title, r->platform,
                               rom_platform_label(r->platform));
  char *fold = g_str_to_ascii(text, "C");
  char *lower = g_ascii_strdown(fold, -1);
  gboolean ok = TRUE;
  for (char **w = words; *w && ok; w++)
    ok = !**w || strstr(lower, *w) || strstr(r->sort, *w);
  g_free(lower);
  g_free(fold);
  g_free(text);
  return ok;
}

static int by_recent(gconstpointer a, gconstpointer b) {
  gint64 x = best(*(RomGame *const *)a)->last_played,
         y = best(*(RomGame *const *)b)->last_played;
  return x < y ? 1 : x > y ? -1 : 0;
}

static int by_title(gconstpointer a, gconstpointer b) {
  const library_rom *x = (*(RomGame *const *)a)->versions[0],
                    *y = (*(RomGame *const *)b)->versions[0];
  int c = strcmp(x->sort, y->sort);
  return c ? c : strcmp(x->platform, y->platform);
}

static gboolean in_tab(const RomGame *g, const char *id) {
  if (!strcmp(id, "all"))
    return TRUE;
  if (!strcmp(id, "recent"))
    return best(g)->last_played > 0;
  if (!strcmp(id, "favorites"))
    return favorite(g);
  return !strcmp(g->versions[0]->platform, id);
}

static RomGame *selected(void) {
  return gtk_single_selection_get_selected_item(selection);
}

static void select_at(guint pos) {
  guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
  if (n)
    gtk_list_view_scroll_to(GTK_LIST_VIEW(view), MIN(pos, n - 1),
                            GTK_LIST_SCROLL_SELECT | GTK_LIST_SCROLL_FOCUS,
                            NULL);
}

static void update_status(void) {
  guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
  const char *title = "No games here yet", *text = NULL;
  if (inside) {
    gtk_label_set_text(GTK_LABEL(heading), inside->versions[0]->title);
  } else if (!roms->len) {
    title = scanning ? "Looking for games…" : "No games found yet";
    text = "Games in ~/roms and on SD cards and USB sticks are listed here. "
           "DOS, Windows and ScummVM games go in folders named dos, windows "
           "and scummvm.";
  } else if (filter->len) {
    title = "No games match the search";
  } else if (!strcmp(tab, "recent")) {
    text = "Games that have been played are listed here.";
  } else if (!strcmp(tab, "favorites")) {
    text = has_pad ? "X adds the selected game to the favourites."
                   : "F2 adds the selected game to the favourites.";
  }
  gtk_widget_set_visible(heading, inside != NULL);
  GtkWidget *t = gtk_widget_get_first_child(status);
  gtk_label_set_text(GTK_LABEL(t), title);
  GtkWidget *d = gtk_widget_get_next_sibling(t);
  gtk_label_set_text(GTK_LABEL(d), text ? text : "");
  gtk_stack_set_visible_child_name(GTK_STACK(pages), n ? "list" : "status");
  RomGame *g = selected();
  const char *back = inside || filter->len ? "Back" : "Close";
  char *h =
      n ? g_strdup_printf(
              has_pad ? "B  Play    A  %s    Y  Search    X  Favourite"
                        "    L R  Tab%s"
                      : "Enter  Play    Esc  %s    F2  Favourite%s    Type to "
                        "search",
              back,
              g && g->n > 1 && !inside
                  ? (has_pad ? "    Select  Versions" : "    F3  Versions")
                  : "")
        : g_strdup_printf(has_pad ? "A  %s" : "Esc  %s", back);
  gtk_label_set_text(GTK_LABEL(hints), h);
  g_free(h);
}

static void fill(const char *keep) {
  GPtrArray *shown = g_ptr_array_new_with_free_func(g_object_unref);
  guint pos = 0;
  if (inside) {
    for (guint i = 0; i < inside->n; i++)
      g_ptr_array_add(shown, game_new(&inside->versions[i], 1));
  } else {
    char *flat = g_str_to_ascii(filter->str, "C");
    char *lower = g_ascii_strdown(flat, -1);
    char **words = g_strsplit(lower, " ", -1);
    gboolean searching = filter->len > 0;
    for (guint i = 0; i < all->len; i++) {
      RomGame *g = g_ptr_array_index(all, i);
      if ((searching || in_tab(g, tab)) && in_filter(g, words))
        g_ptr_array_add(shown, g_object_ref(g));
    }
    g_ptr_array_sort(shown, !searching && !strcmp(tab, "recent") ? by_recent
                                                                 : by_title);
    for (guint i = 0; !searching && i < G_N_ELEMENTS(starters); i++)
      if (!strcmp(starters[i].platform, tab)) {
        library_rom *v = &starters[i];
        g_ptr_array_insert(shown, 0, game_new(&v, 1));
        pos = shown->len > 1;
      }
    g_strfreev(words);
    g_free(lower);
    g_free(flat);
  }
  for (guint i = 0; keep && i < shown->len; i++) {
    RomGame *g = g_ptr_array_index(shown, i);
    for (guint v = 0; v < g->n; v++)
      if (!strcmp(g->versions[v]->path, keep))
        pos = i;
  }
  g_list_store_splice(store, 0, g_list_model_get_n_items(G_LIST_MODEL(store)),
                      shown->pdata, shown->len);
  g_ptr_array_unref(shown);
  select_at(pos);
  update_status();
}

static char *current_path(void) {
  RomGame *g = selected();
  return g ? g_strdup(best(g)->path) : NULL;
}

static void show_tab_button(void) {
  GtkWidget *b = gtk_widget_get_first_child(tabs);
  for (guint i = 0; b && i < tab_ids->len;
       i++, b = gtk_widget_get_next_sibling(b)) {
    gboolean on = !filter->len && !strcmp(g_ptr_array_index(tab_ids, i), tab);
    if (on)
      gtk_widget_add_css_class(b, "current");
    else
      gtk_widget_remove_css_class(b, "current");
    graphene_rect_t box;
    if (on && gtk_widget_compute_bounds(b, tabs, &box) && box.size.width > 0) {
      GtkAdjustment *a =
          gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(tabs_scroll));
      gtk_adjustment_clamp_page(a, box.origin.x - 48,
                                box.origin.x + box.size.width + 48);
    }
  }
}

static void show_tab_button(void);

static void set_filter(const char *text) {
  g_string_assign(filter, text);
  char *shown = g_strdup_printf("Search: %s▏", text);
  gtk_label_set_text(GTK_LABEL(search), shown);
  gtk_widget_set_visible(search, filter->len > 0);
  show_tab_button();
  g_free(shown);
}

static void leave_inside(void) { g_clear_object(&inside); }

static void set_tab(const char *id) {
  leave_inside();
  char *new = g_strdup(id);
  g_free(tab);
  tab = new;
  set_filter("");
  show_tab_button();
  fill(NULL);
}

static void tab_clicked(GtkButton *b, gpointer id) {
  (void)b;
  set_tab(id);
}

static void add_tab(const char *id, const char *name, guint count) {
  char *label = count ? g_strdup_printf("%s %u", name, count) : g_strdup(name);
  char *own = g_strdup(id);
  GtkWidget *b = gtk_button_new_with_label(label);
  g_free(label);
  gtk_widget_add_css_class(b, "flat");
  gtk_widget_add_css_class(b, "tab");
  gtk_widget_set_focusable(b, FALSE);
  g_signal_connect(b, "clicked", G_CALLBACK(tab_clicked), own);
  gtk_box_append(GTK_BOX(tabs), b);
  g_ptr_array_add(tab_ids, own);
}

static const char *platform_at(guint i) {
  return ((RomGame *)g_ptr_array_index(all, i))->versions[0]->platform;
}

static void build_tabs(void) {
  GtkWidget *c;
  while ((c = gtk_widget_get_first_child(tabs)))
    gtk_box_remove(GTK_BOX(tabs), c);
  g_ptr_array_set_size(tab_ids, 0);
  add_tab("recent", "Recent", 0);
  add_tab("favorites", "Favourites", 0);
  add_tab("all", "All", all->len);
  gboolean found = FALSE, listed = FALSE;
  for (guint i = 0, end; i < all->len; i = end) {
    const char *p = platform_at(i);
    for (end = i + 1; end < all->len && !strcmp(platform_at(end), p);)
      end++;
    add_tab(p, rom_platform_label(p), end - i);
    listed |= wanted && !strcmp(p, wanted);
  }
  if (wanted && !listed)
    add_tab(wanted, rom_platform_label(wanted), 0);
  for (guint i = 0; i < tab_ids->len; i++)
    found |= !strcmp(g_ptr_array_index(tab_ids, i), tab);
  if (!found) {
    g_free(tab);
    tab = g_strdup("all");
  }
}

static int by_group(gconstpointer a, gconstpointer b) {
  const library_rom *x = *(library_rom *const *)a,
                    *y = *(library_rom *const *)b;
  int c = strcmp(x->platform, y->platform);
  c = c ? c : strcmp(x->sort, y->sort);
  c = c ? c : (x->rank > y->rank) - (x->rank < y->rank);
  return c ? c : strcmp(x->path, y->path);
}

static void reload(void) {
  char *keep = current_path(), *open = NULL;
  if (inside)
    open = g_strdup(inside->versions[0]->path);
  leave_inside();
  g_list_store_remove_all(store);
  g_ptr_array_set_size(all, 0);
  if (roms)
    g_ptr_array_unref(roms);
  GPtrArray *roots = find_roots();
  roms = library_roms(root_list(roots));
  g_ptr_array_unref(roots);
  g_ptr_array_sort(roms, by_group);
  for (guint i = 0, end; i < roms->len; i = end) {
    library_rom *r = g_ptr_array_index(roms, i);
    for (end = i + 1; end < roms->len; end++) {
      library_rom *o = g_ptr_array_index(roms, end);
      if (strcmp(o->sort, r->sort) || strcmp(o->platform, r->platform))
        break;
    }
    RomGame *g = game_new((library_rom **)&roms->pdata[i], end - i);
    for (guint v = 0; open && v < g->n && !inside; v++)
      if (g->n > 1 && !strcmp(g->versions[v]->path, open))
        inside = g_object_ref(g);
    g_ptr_array_add(all, g);
  }
  build_tabs();
  show_tab_button();
  fill(keep);
  g_free(open);
  g_free(keep);
}

static void start_scan(void);

static void scanned(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src;
  (void)data;
  scan_result *r = g_task_get_task_data(G_TASK(res));
  for (guint i = 0; i < r->lists->len; i++)
    if (g_ptr_array_index(r->lists, i))
      library_roms_replace(g_ptr_array_index(r->roots, i),
                           g_ptr_array_index(r->lists, i));
  scanning = FALSE;
  if (win)
    reload();
  if (scan_again && win)
    start_scan();
}

static void start_scan(void) {
  scan_again = scanning;
  if (scanning)
    return;
  scanning = TRUE;
  scan_result *r = g_new0(scan_result, 1);
  r->roots = find_roots();
  r->lists = g_ptr_array_new();
  GTask *t = g_task_new(NULL, NULL, scanned, NULL);
  g_task_set_task_data(t, r, (GDestroyNotify)scan_result_free);
  g_task_run_in_thread(t, scan_thread);
  g_object_unref(t);
}

static void mounts_changed(GUnixMountMonitor *m, gpointer data) {
  (void)m;
  (void)data;
  if (!win)
    return;
  reload();
  start_scan();
}

static void message(const char *title, const char *detail) {
  GtkAlertDialog *d = gtk_alert_dialog_new("%s", title);
  gtk_alert_dialog_set_detail(d, detail);
  gtk_alert_dialog_show(d, GTK_WINDOW(win));
  g_object_unref(d);
}

typedef struct {
  char *path, *title;
  gint64 started, clock;
} session;

static void played(GObject *src, GAsyncResult *res, gpointer data) {
  session *s = data;
  gint64 seconds = (g_get_monotonic_time() - s->clock) / G_USEC_PER_SEC;
  gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, NULL);
  playing = FALSE;
  if (*s->path && (ok || seconds >= 5))
    library_rom_played(s->path, s->started, seconds);
  if (win) {
    reload();
    if (!ok && seconds < 5) {
      char *t = g_strdup_printf("%s could not be started", s->title);
      message(t, "The file may be damaged or of a type that the emulator does "
                 "not support. There may be another version to try.");
      g_free(t);
    }
  }
  g_free(s->path);
  g_free(s->title);
  g_free(s);
  g_application_release(G_APPLICATION(app));
}

static void play(void) {
  RomGame *g = selected();
  if (!g || playing)
    return;
  library_rom *r = best(g);
  if (!starter(g) && access(r->path, R_OK) != 0) {
    message("The game is not available right now",
            "The card or USB stick it is on may have been removed.");
    return;
  }
  const char *emu = !strcmp(r->platform, "gb") ? "gba" : r->platform;
  const char *command[6] = {"tinyhat-run", "-n", r->title, "tinyhat-emulate",
                            emu, starter(g) ? "--start" : r->path};
  const char *args[7] = {0};
  memcpy(args, command, sizeof(command));
  const char **argv = args + 3;
  gboolean program = !strcmp(emu, "dos") || g_str_has_prefix(emu, "win");
  char *target = NULL, *dir = program ? g_path_get_dirname(r->path) : NULL;
  if (program) {
    argv[0] = have("tinyhat-dosbox") ? "tinyhat-dosbox"
              : strcmp(emu, "dos")   ? "wine"
                                     : "dosbox-x";
    argv[1] = r->path;
    argv[2] = NULL;
  } else if (!strcmp(emu, "scummvm")) {
    char *ini = scummvm_ini();
    target = scan_ini(ini, r->path, NULL);
    g_free(ini);
    argv[0] = have("tinyhat-scummvm") ? "tinyhat-scummvm" : "scummvm";
    argv[1] = target ? target : "--auto-detect";
    argv[2] = target ? NULL : (target = g_strconcat("--path=", r->path, NULL));
  }
  if (!strcmp(emu, "tic80") || !strcmp(emu, "chip8")) {
    argv[0] = strcmp(emu, "tic80") ? "octo-run" : "tic80";
    argv[1] = r->path;
    argv[2] = NULL;
  }
  GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
  g_subprocess_launcher_unsetenv(l, "TINYHAT_PAD");
  g_subprocess_launcher_unsetenv(l, "TINYHAT_PAD_KEYS");
  g_subprocess_launcher_setenv(l, "TINYHAT_GAME", "1", TRUE);
  if (dir)
    g_subprocess_launcher_set_cwd(l, dir);
  GError *err = NULL;
  GSubprocess *p = g_subprocess_launcher_spawnv(
      l, have("tinyhat-run") ? args : argv, &err);
  g_object_unref(l);
  g_free(target);
  g_free(dir);
  if (!p) {
    message("The game could not be started", err->message);
    g_error_free(err);
    return;
  }
  session *s = g_new0(session, 1);
  s->path = g_strdup(r->path);
  s->title = g_strdup(r->title);
  s->started = g_get_real_time() / G_USEC_PER_SEC;
  s->clock = g_get_monotonic_time();
  playing = TRUE;
  g_application_hold(G_APPLICATION(app));
  g_subprocess_wait_check_async(p, NULL, played, s);
  g_object_unref(p);
}

static void toggle_favorite(void) {
  RomGame *g = selected();
  if (!g || starter(g))
    return;
  gboolean on = !favorite(g);
  char *keep = current_path();
  guint pos = gtk_single_selection_get_selected(selection);
  if (on) {
    library_rom_favorite(best(g)->path, TRUE);
    best(g)->favorite = TRUE;
  } else {
    for (guint i = 0; i < g->n; i++)
      if (g->versions[i]->favorite) {
        library_rom_favorite(g->versions[i]->path, FALSE);
        g->versions[i]->favorite = FALSE;
      }
  }
  gboolean stays = on || inside || strcmp(tab, "favorites");
  guint at;
  if (g_ptr_array_find(all, g, &at)) {
    RomGame *fresh = game_new(g->versions, g->n);
    g_object_unref(g);
    all->pdata[at] = fresh;
  }
  fill(keep);
  if (!stays)
    select_at(pos);
  g_free(keep);
}

static void show_versions(void) {
  RomGame *g = selected();
  if (inside || !g || g->n < 2)
    return;
  char *keep = current_path();
  inside = g_object_ref(g);
  fill(keep);
  g_free(keep);
}

static void go_back(void) {
  if (inside) {
    char *keep = current_path();
    leave_inside();
    fill(keep);
    g_free(keep);
  } else if (filter->len) {
    char *keep = current_path();
    set_filter("");
    fill(keep);
    g_free(keep);
  } else {
    gtk_window_close(GTK_WINDOW(win));
  }
}

static void step_tab(int by) {
  for (guint i = 0; i < tab_ids->len; i++)
    if (!strcmp(g_ptr_array_index(tab_ids, i), tab)) {
      guint n = tab_ids->len;
      set_tab(g_ptr_array_index(tab_ids, (i + n + (guint)by) % n));
      return;
    }
}

static void step_page(int by) {
  GtkAdjustment *a =
      gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view_scroll));
  double whole = gtk_adjustment_get_upper(a);
  int n = (int)g_list_model_get_n_items(G_LIST_MODEL(store)),
      pos = (int)gtk_single_selection_get_selected(selection),
      rows = whole > 0 ? (int)(gtk_adjustment_get_page_size(a) * n / whole) : 1;
  if (n)
    select_at((guint)CLAMP(pos + by * MAX(1, rows - 1), 0, n - 1));
}

static void move(int by) {
  static gint64 started, last;
  static int way;
  gint64 now = g_get_monotonic_time() / 1000;
  gboolean held = by == way && now - last < 150;
  if (!held)
    started = now;
  way = by;
  last = now;
  int step = now - started < 1500 ? 1 : now - started < 3000 ? 3 : 10;
  int n = (int)g_list_model_get_n_items(G_LIST_MODEL(store));
  int pos = (int)gtk_single_selection_get_selected(selection) + by * step;
  if (!n)
    return;
  if (!held && pos < 0)
    pos = n - 1;
  else if (!held && pos >= n)
    pos = 0;
  select_at((guint)CLAMP(pos, 0, n - 1));
}

static void type(const char *text) {
  leave_inside();
  set_filter(text);
  fill(NULL);
}

static gboolean key_pressed(GtkEventControllerKey *k, guint key, guint code,
                            GdkModifierType mods, gpointer data) {
  (void)k;
  (void)code;
  (void)data;
  if (mods & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) {
    if ((mods & GDK_CONTROL_MASK) && (key == GDK_KEY_q || key == GDK_KEY_w)) {
      gtk_window_close(GTK_WINDOW(win));
      return TRUE;
    }
    return FALSE;
  }
  switch (key) {
  case GDK_KEY_Up:
    move(-1);
    return TRUE;
  case GDK_KEY_Down:
    move(1);
    return TRUE;
  case GDK_KEY_Left:
    step_tab(-1);
    return TRUE;
  case GDK_KEY_Right:
    step_tab(1);
    return TRUE;
  case GDK_KEY_Page_Up:
    step_page(-1);
    return TRUE;
  case GDK_KEY_Page_Down:
    step_page(1);
    return TRUE;
  case GDK_KEY_Return:
  case GDK_KEY_KP_Enter:
    play();
    return TRUE;
  case GDK_KEY_Escape:
    go_back();
    return TRUE;
  case GDK_KEY_F2:
    toggle_favorite();
    return TRUE;
  case GDK_KEY_F3:
    show_versions();
    return TRUE;
  case GDK_KEY_F5:
    start_scan();
    return TRUE;
  case GDK_KEY_BackSpace:
    if (filter->len) {
      char *shorter = g_strndup(
          filter->str, (gsize)(g_utf8_find_prev_char(
                                   filter->str, filter->str + filter->len) -
                               filter->str));
      type(shorter);
      g_free(shorter);
    }
    return TRUE;
  }
  gunichar c = gdk_keyval_to_unicode(key);
  if (!c || !g_unichar_isprint(c) || (c == ' ' && !filter->len))
    return c == ' ';
  char utf8[7] = "";
  g_unichar_to_utf8(c, utf8);
  char *longer = g_strconcat(filter->str, utf8, NULL);
  type(longer);
  g_free(longer);
  return TRUE;
}

static void selection_changed(GtkSingleSelection *s, GParamSpec *p,
                              gpointer data) {
  (void)s;
  (void)p;
  (void)data;
  if (roms)
    update_status();
}

static char *ago(gint64 when) {
  gint64 days = (g_get_real_time() / G_USEC_PER_SEC - when) / 86400;
  if (days < 1)
    return g_strdup("played today");
  if (days < 60)
    return g_strdup_printf("played %d day%s ago", (int)days,
                           days == 1 ? "" : "s");
  return g_strdup_printf("played %d months ago", (int)(days / 30));
}

static char *drive_name(const library_rom *r) {
  const char *home = g_get_home_dir(), *in = r->path + strlen(home);
  char *root = g_strdup(r->root);
  if (g_str_has_prefix(r->path, "/media/")) {
    g_free(root);
    root = g_strndup(r->path, 7 + strcspn(r->path + 7, "/"));
  }
  char *base = g_path_get_basename(root);
  const char *name = g_str_has_prefix(r->path, home) && *in == '/' ? "Home"
                     : g_str_has_prefix(r->path, "/usr/")          ? "Tiny Hat"
                     : g_str_has_prefix(base, "mmcblk")            ? "SD card"
                     : g_regex_match_simple("^sd[a-z]+[0-9]*$", base, 0, 0)
                         ? "USB stick"
                         : base;
  char *drive = g_strdup(name);
  g_free(base);
  g_free(root);
  return drive;
}

static char *cover_file(const char *rom) {
  static const char *const dirs[] = {"images",       "covers",       "boxart",
                                     "media/images", "media/covers", "."},
                           *const ends[] = {"-image.jpg", "-image.png", ".png",
                                            ".jpg", ".jpeg"};
  char *dir = g_path_get_dirname(rom), *stem = g_path_get_basename(rom),
       *found = NULL, *dot = strrchr(stem, '.');
  if (dot)
    *dot = '\0';
  for (guint d = 0; d < G_N_ELEMENTS(dirs) && !found; d++) {
    char *in = g_build_filename(dir, dirs[d], NULL);
    for (guint e = 0; e < G_N_ELEMENTS(ends) && !found && access(in, X_OK) == 0;
         e++) {
      char *path = g_strconcat(in, "/", stem, ends[e], NULL);
      if (access(path, R_OK) == 0)
        found = path;
      else
        g_free(path);
    }
    g_free(in);
  }
  g_free(stem);
  g_free(dir);
  return found;
}

static GdkTexture *shrink(GdkTexture *big) {
  int bw = gdk_texture_get_width(big), bh = gdk_texture_get_height(big),
      w = cover_size * 2, h = w;
  if (bw * h > bh * w)
    h = MAX(1, bh * w / bw);
  else
    w = MAX(1, bw * h / bh);
  if (bw <= w || bh <= h || (gint64)bw * bh > 40000000)
    return (gint64)bw * bh > 40000000 ? NULL : g_object_ref(big);
  guchar *in = g_malloc((gsize)bw * bh * 4), *out = g_malloc((gsize)w * h * 4);
  gdk_texture_download(big, in, (gsize)bw * 4);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      int x0 = x * bw / w, x1 = (x + 1) * bw / w, y0 = y * bh / h,
          y1 = (y + 1) * bh / h;
      guint sum[4] = {0}, n = (guint)((x1 - x0) * (y1 - y0));
      for (int j = y0; j < y1; j++)
        for (int i = x0; i < x1; i++)
          for (int c = 0; c < 4; c++)
            sum[c] += in[((gsize)j * bw + i) * 4 + c];
      for (int c = 0; c < 4; c++)
        out[((gsize)y * w + x) * 4 + c] = (guchar)(sum[c] / n);
    }
  g_free(in);
  GBytes *b = g_bytes_new_take(out, (gsize)w * h * 4);
  GdkTexture *t =
      gdk_memory_texture_new(w, h, GDK_MEMORY_DEFAULT, b, (gsize)w * 4);
  g_bytes_unref(b);
  return t;
}

static void load_cover(gpointer task, gpointer data) {
  (void)data;
  GTask *t = task;
  GdkTexture *small = NULL;
  char *path = g_cancellable_is_cancelled(g_task_get_cancellable(t))
                   ? NULL
                   : cover_file(g_task_get_task_data(t));
  GdkTexture *big = path ? gdk_texture_new_from_filename(path, NULL) : NULL;
  if (big) {
    small = shrink(big);
    g_object_unref(big);
  }
  g_free(path);
  g_task_return_pointer(t, small, g_object_unref);
  g_object_unref(t);
}

static void show_cover(GtkImage *pic, const char *platform, GdkTexture *t) {
  if (t) {
    gtk_image_set_from_paintable(pic, GDK_PAINTABLE(t));
    return;
  }
  char *icon = g_strdup_printf("/usr/share/tinyhat/platforms/%s.png",
                               strcmp(platform, "gb") ? platform : "gba");
  gtk_image_set_from_file(pic, icon);
  g_free(icon);
}

static void cover_loaded(GObject *src, GAsyncResult *res, gpointer data) {
  (void)data;
  GTask *task = G_TASK(res);
  gboolean gone = g_cancellable_is_cancelled(g_task_get_cancellable(task));
  GdkTexture *t = g_task_propagate_pointer(task, NULL);
  if (!gone) {
    if (g_hash_table_size(covers) >= MAX_COVERS)
      g_hash_table_remove_all(covers);
    g_hash_table_insert(covers, g_strdup(g_task_get_task_data(task)),
                        t ? g_object_ref(t) : NULL);
    if (t)
      show_cover(GTK_IMAGE(src), "", t);
  }
  g_clear_object(&t);
}

static void drop_cover(gpointer t) {
  if (t)
    g_object_unref(t);
}

static void stop_cover(gpointer c) {
  g_cancellable_cancel(c);
  g_object_unref(c);
}

static void bind_cover(GtkWidget *pic, const library_rom *r) {
  gpointer known = NULL;
  g_object_set_data(G_OBJECT(pic), "load", NULL);
  gboolean have =
      !*r->path || g_hash_table_lookup_extended(covers, r->path, NULL, &known);
  show_cover(GTK_IMAGE(pic), r->platform, known);
  if (have)
    return;
  GCancellable *c = g_cancellable_new();
  g_object_set_data_full(G_OBJECT(pic), "load", c, stop_cover);
  GTask *t = g_task_new(pic, c, cover_loaded, NULL);
  g_task_set_check_cancellable(t, FALSE);
  g_task_set_task_data(t, g_strdup(r->path), g_free);
  static GThreadPool *loaders;
  if (!loaders)
    loaders = g_thread_pool_new(load_cover, NULL, 2, FALSE, NULL);
  g_thread_pool_push(loaders, t, NULL);
}

static void row_unbind(GtkSignalListItemFactory *f, GtkListItem *item,
                       gpointer data) {
  (void)f;
  (void)data;
  GtkWidget *pic = gtk_widget_get_first_child(gtk_list_item_get_child(item));
  g_object_set_data(G_OBJECT(pic), "load", NULL);
}

static void row_setup(GtkSignalListItemFactory *f, GtkListItem *item,
                      gpointer data) {
  (void)f;
  (void)data;
  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
  GtkWidget *pic = gtk_image_new();
  gtk_image_set_pixel_size(GTK_IMAGE(pic), cover_size);
  gtk_box_append(GTK_BOX(row), pic);
  gtk_widget_set_hexpand(text, TRUE);
  gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
  for (int i = 0; i < 2; i++) {
    GtkWidget *l = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(l, i ? "detail" : "title");
    gtk_box_append(GTK_BOX(text), l);
  }
  gtk_box_append(GTK_BOX(row), text);
  GtkWidget *star = gtk_label_new("★");
  gtk_box_append(GTK_BOX(row), star);
  gtk_list_item_set_child(item, row);
}

static void row_bind(GtkSignalListItemFactory *f, GtkListItem *item,
                     gpointer data) {
  (void)f;
  (void)data;
  RomGame *g = gtk_list_item_get_item(item);
  library_rom *r = best(g);
  GtkWidget *pic = gtk_widget_get_first_child(gtk_list_item_get_child(item));
  GtkWidget *text = gtk_widget_get_next_sibling(pic);
  bind_cover(pic, r);
  GtkWidget *title = gtk_widget_get_first_child(text);
  GString *d = g_string_new(NULL);
  if (inside) {
    char *base = g_path_get_basename(r->path);
    gtk_label_set_text(GTK_LABEL(title),
                       *r->version ? r->version : "Unmarked version");
    g_string_append(d, base);
    g_free(base);
  } else {
    gtk_label_set_text(GTK_LABEL(title), g->versions[0]->title);
    if (!starter(g)) {
      char *drive = drive_name(r);
      g_string_append(d, drive);
      g_free(drive);
    }
    if (starter(g) || filter->len || strcmp(tab, r->platform))
      g_string_append_printf(d, "%s%s", d->len ? " · " : "",
                             rom_platform_label(r->platform));
    if (g->n > 1)
      g_string_append_printf(d, " · %u versions", g->n);
    if (*r->version)
      g_string_append_printf(d, " · %s", r->version);
  }
  if (r->last_played > 0) {
    char *when = ago(r->last_played);
    g_string_append_printf(d, " · %s", when);
    g_free(when);
  }
  if (r->play_seconds >= 3600)
    g_string_append_printf(d, " · %d h %d min", (int)(r->play_seconds / 3600),
                           (int)(r->play_seconds / 60 % 60));
  else if (r->play_seconds >= 60)
    g_string_append_printf(d, " · %d min", (int)(r->play_seconds / 60));
  gtk_label_set_text(GTK_LABEL(gtk_widget_get_next_sibling(title)), d->str);
  g_string_free(d, TRUE);
  gtk_widget_set_visible(gtk_widget_get_next_sibling(text), favorite(g));
}

static void row_activated(GtkListView *v, guint pos, gpointer data) {
  (void)v;
  (void)data;
  gtk_single_selection_set_selected(selection, pos);
  play();
}

static gboolean pad_present(void) {
  g_autofree char *state = NULL,
                  *path = g_build_filename(g_get_user_runtime_dir(), "tinyhat",
                                           "state", "gamepad", NULL);
  if (g_file_get_contents(path, &state, NULL, NULL))
    return *state == '1';
  GDir *d = g_dir_open("/dev/input", 0, NULL);
  const char *n;
  gboolean found = FALSE;
  while (d && !found && (n = g_dir_read_name(d)))
    found = g_str_has_prefix(n, "js");
  if (d)
    g_dir_close(d);
  return found;
}

static void load_css(void) {
  GtkCssProvider *css = gtk_css_provider_new();
  gtk_css_provider_load_from_string(
      css, ".tab { border-radius: 9px; padding: 4px 12px; opacity: 0.7; }"
           ".tab.current { opacity: 1; font-weight: bold;"
           " background: alpha(currentColor, 0.14); }"
           "listview.roms > row { padding: 6px 14px; }"
           "listview.roms .title { font-size: 1.15em; }"
           "listview.roms .detail { font-size: 0.85em; opacity: 0.7; }"
           ".hints { font-size: 0.85em; opacity: 0.8; padding: 5px 14px; }"
           ".status-title { font-size: 1.4em; font-weight: bold; }"
           ".rom-heading { font-weight: bold; padding: 6px 14px; }");
  gtk_style_context_add_provider_for_display(
      gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(css);
}

static void window_gone(GtkWidget *w, gpointer data) {
  (void)w;
  (void)data;
  win = NULL;
}

static GtkWidget *plain_label(const char *class) {
  GtkWidget *l = gtk_label_new(NULL);
  gtk_label_set_wrap(GTK_LABEL(l), TRUE);
  gtk_widget_add_css_class(l, class);
  return l;
}

static void build_window(void) {
  GListModel *screens = gdk_display_get_monitors(gdk_display_get_default());
  for (guint i = 0; i < g_list_model_get_n_items(screens); i++) {
    GdkMonitor *m = g_list_model_get_item(screens, i);
    GdkRectangle area;
    gdk_monitor_get_geometry(m, &area);
    if (area.height < 400)
      cover_size = 40;
    g_object_unref(m);
  }
  load_css();
  win = gtk_application_window_new(app);
  gtk_window_set_title(GTK_WINDOW(win), "ROM Browser");
  gtk_window_set_default_size(GTK_WINDOW(win), 900, 640);
  g_signal_connect(win, "destroy", G_CALLBACK(window_gone), NULL);
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

  tabs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
  gtk_widget_set_margin_start(tabs, 6);
  gtk_widget_set_margin_end(tabs, 6);
  gtk_widget_set_margin_top(tabs, 6);
  gtk_widget_set_margin_bottom(tabs, 6);
  tabs_scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(tabs_scroll),
                                 GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(tabs_scroll), tabs);
  g_signal_connect_after(
      gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(tabs_scroll)),
      "changed", G_CALLBACK(show_tab_button), NULL);
  gtk_box_append(GTK_BOX(box), tabs_scroll);

  search = plain_label("rom-heading");
  gtk_label_set_xalign(GTK_LABEL(search), 0);
  gtk_box_append(GTK_BOX(box), search);
  set_filter("");

  heading = plain_label("rom-heading");
  gtk_label_set_xalign(GTK_LABEL(heading), 0);
  gtk_box_append(GTK_BOX(box), heading);

  store = g_list_store_new(rom_game_get_type());
  selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(store)));
  g_signal_connect(selection, "notify::selected-item",
                   G_CALLBACK(selection_changed), NULL);
  GtkListItemFactory *f = gtk_signal_list_item_factory_new();
  g_signal_connect(f, "setup", G_CALLBACK(row_setup), NULL);
  g_signal_connect(f, "bind", G_CALLBACK(row_bind), NULL);
  g_signal_connect(f, "unbind", G_CALLBACK(row_unbind), NULL);
  view = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(selection)), f);
  gtk_widget_add_css_class(view, "roms");
  g_signal_connect(view, "activate", G_CALLBACK(row_activated), NULL);
  view_scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(view_scroll),
                                 GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(view_scroll), view);

  status = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_valign(status, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(status), plain_label("status-title"));
  gtk_box_append(GTK_BOX(status), plain_label("dim-label"));

  pages = gtk_stack_new();
  gtk_widget_set_vexpand(pages, TRUE);
  gtk_stack_add_named(GTK_STACK(pages), view_scroll, "list");
  gtk_stack_add_named(GTK_STACK(pages), status, "status");
  gtk_box_append(GTK_BOX(box), pages);

  hints = gtk_label_new(NULL);
  gtk_label_set_xalign(GTK_LABEL(hints), 0);
  gtk_label_set_ellipsize(GTK_LABEL(hints), PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class(hints, "hints");
  gtk_box_append(GTK_BOX(box), hints);

  GtkEventController *k = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(k, GTK_PHASE_CAPTURE);
  g_signal_connect(k, "key-pressed", G_CALLBACK(key_pressed), NULL);
  gtk_widget_add_controller(win, k);
  gtk_window_set_child(GTK_WINDOW(win), box);
}

static void activate(GApplication *a, gpointer data) {
  (void)a;
  (void)data;
  if (win) {
    if (wanted) {
      build_tabs();
      set_tab(wanted);
    }
    gtk_window_present(GTK_WINDOW(win));
    return;
  }
  has_pad = pad_present();
  if (!all) {
    all = g_ptr_array_new_with_free_func(g_object_unref);
    tab_ids = g_ptr_array_new_with_free_func(g_free);
    tab = g_strdup("recent");
    filter = g_string_new(NULL);
    covers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, drop_cover);
    g_signal_connect(g_unix_mount_monitor_get(), "mounts-changed",
                     G_CALLBACK(mounts_changed), NULL);
  }
  build_window();
  start_scan();
  reload();
  if (wanted)
    set_tab(wanted);
  else if (!g_list_model_get_n_items(G_LIST_MODEL(store)))
    set_tab("all");
  gtk_window_present(GTK_WINDOW(win));
}

static int command_line(GApplication *a, GApplicationCommandLine *c,
                        gpointer data) {
  int argc;
  char **argv = g_application_command_line_get_arguments(c, &argc);
  g_clear_pointer(&wanted, g_free);
  if (argc == 3)
    wanted = g_strdup(argv[2]);
  g_strfreev(argv);
  activate(a, data);
  return 0;
}

static void restart(char **argv) {
  char *self = g_file_read_link("/proc/self/exe", NULL);
  if (self)
    execv(self, argv);
}

static gboolean accepted;

static void offer_answer(GObject *src, GAsyncResult *res, gpointer loop) {
  accepted =
      gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src), res, NULL) == 1;
  g_main_loop_quit(loop);
}

static int offer(const char *dir) {
  char *root = g_canonicalize_filename(dir, NULL);
  GPtrArray *list = scan_root(root);
  if (!list || !list->len)
    return 0;
  library_roms_replace(root, list);
  g_ptr_array_sort(list, by_group);
  guint games = 0;
  const library_rom *last = NULL;
  for (guint i = 0; i < list->len; i++) {
    const library_rom *r = g_ptr_array_index(list, i);
    if (!last || strcmp(last->sort, r->sort) ||
        strcmp(last->platform, r->platform))
      games++;
    last = r;
  }
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  GVariant *owned =
      bus ? g_dbus_connection_call_sync(
                bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "NameHasOwner",
                g_variant_new("(s)", "org.tinyhat.Roms"), G_VARIANT_TYPE("(b)"),
                G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL)
          : NULL;
  gboolean open = FALSE;
  if (owned)
    g_variant_get(owned, "(b)", &open);
  if (open || !gtk_init_check())
    return 0;
  char *base = g_path_get_basename(root);
  GtkAlertDialog *d = gtk_alert_dialog_new(
      games == 1 ? "%u game found on %s" : "%u games found on %s", games, base);
  gtk_alert_dialog_set_detail(d, "The ROM Browser can show them.");
  gtk_alert_dialog_set_buttons(
      d, (const char *const[]){"Not now", "Show the games", NULL});
  gtk_alert_dialog_set_cancel_button(d, 0);
  gtk_alert_dialog_set_default_button(d, 1);
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  gtk_alert_dialog_choose(d, NULL, NULL, offer_answer, loop);
  g_main_loop_run(loop);
  library_close();
  if (accepted)
    restart((char *[]){"tinyhat-roms", NULL});
  return 0;
}

int main(int argc, char **argv) {
  if (!g_getenv("TINYHAT_PAD")) {
    g_setenv("TINYHAT_PAD", "keys", TRUE);
    g_setenv("TINYHAT_PAD_KEYS", PAD_KEYS, TRUE);
    restart(argv);
  }
  if (argc == 3 && !strcmp(argv[1], "--offer"))
    return offer(argv[2]);
  if (argc != 1 && (argc != 3 || strcmp(argv[1], "--platform"))) {
    g_printerr("usage: tinyhat-roms [--offer DIR | --platform NAME]\n");
    return 1;
  }
  app = gtk_application_new("org.tinyhat.Roms",
                            G_APPLICATION_HANDLES_COMMAND_LINE);
  g_signal_connect(app, "command-line", G_CALLBACK(command_line), NULL);
  int rc = g_application_run(G_APPLICATION(app), argc, argv);
  library_close();
  return rc;
}
