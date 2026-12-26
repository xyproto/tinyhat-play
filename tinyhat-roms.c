#include "library.h"
#include "romnames.h"
#include <gio/gunixmounts.h>
#include <gtk/gtk.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAD_KEYS "b=enter a=esc y=f2 x=keyboard back=f3 l=pageup r=pagedown"
#define MAX_DEPTH 6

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
static GtkWidget *win, *view, *tabs, *tabs_scroll, *search, *pages, *status,
    *hints, *heading;
static GListStore *store;
static GtkSingleSelection *selection;
static GPtrArray *roms, *all, *tab_ids;
static char *tab;
static GString *filter;
static RomGame *inside;
static gboolean scanning, scan_again, playing, has_pad;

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

static gboolean favorite(const RomGame *g) {
  for (guint i = 0; i < g->n; i++)
    if (g->versions[i]->favorite)
      return TRUE;
  return FALSE;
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
  g_ptr_array_add(roots, NULL);
  return roots;
}

static void scan_dir(const char *dir, int depth, GPtrArray *out) {
  GDir *d = g_dir_open(dir, 0, NULL);
  const char *n;
  while (d && (n = g_dir_read_name(d))) {
    if (*n == '.')
      continue;
    char *path = g_build_filename(dir, n, NULL);
    struct stat st;
    const char *plat;
    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode) &&
        (stat(path, &st) != 0 || S_ISDIR(st.st_mode)))
      st.st_mode = 0;
    if (S_ISDIR(st.st_mode) && depth < MAX_DEPTH) {
      scan_dir(path, depth + 1, out);
    } else if (S_ISREG(st.st_mode) && g_utf8_validate(path, -1, NULL) &&
               (plat = rom_platform_of_file(path)) && rom_content_ok(path)) {
      rom_name name = {0};
      rom_name_parse(n, &name);
      library_rom *r = g_new0(library_rom, 1);
      r->path = g_strdup(path);
      r->platform = g_strdup(plat);
      r->title = g_strdup(name.title);
      r->sort = g_strdup(name.sort);
      r->version = g_strdup(name.version);
      r->rank = name.rank;
      rom_name_clear(&name);
      g_ptr_array_add(out, r);
    }
    g_free(path);
  }
  if (d)
    g_dir_close(d);
}

static GPtrArray *scan_root(const char *root) {
  if (access(root, R_OK | X_OK) != 0)
    return NULL;
  GPtrArray *list =
      g_ptr_array_new_with_free_func((GDestroyNotify)library_rom_free);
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
    text = "Games from ~/roms, SD cards and USB sticks are listed here.";
  } else if (filter->len) {
    title = "No games match the search";
  } else if (!strcmp(tab, "recent")) {
    text = "Games that have been played are listed here.";
  } else if (!strcmp(tab, "favorites")) {
    text = has_pad ? "Y adds the selected game to the favourites."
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
              has_pad ? "B  Play    A  %s    X  Search    Y  Favourite"
                        "    L R  Letter%s"
                      : "Enter  Play    Esc  %s    F2  Favourite%s    Type to "
                        "search",
              back,
              g && g->n > 1 && !inside ? (has_pad ? "    Select  Versions"
                                                  : "    F3  Versions")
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
    gboolean on =
        !filter->len && !strcmp(g_ptr_array_index(tab_ids, i), tab);
    if (on)
      gtk_widget_add_css_class(b, "current");
    else
      gtk_widget_remove_css_class(b, "current");
    graphene_rect_t box;
    if (on && gtk_widget_compute_bounds(b, tabs, &box) &&
        box.size.width > 0) {
      GtkAdjustment *a = gtk_scrolled_window_get_hadjustment(
          GTK_SCROLLED_WINDOW(tabs_scroll));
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
  gboolean found = FALSE;
  for (guint i = 0, end; i < all->len; i = end) {
    const char *p = platform_at(i);
    for (end = i + 1; end < all->len && !strcmp(platform_at(end), p);)
      end++;
    add_tab(p, rom_platform_label(p), end - i);
  }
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
  if (ok || seconds >= 5)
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
  if (access(r->path, R_OK) != 0) {
    message("The game is not available right now",
            "The card or USB stick it is on may have been removed.");
    return;
  }
  const char *emu = !strcmp(r->platform, "gb") ? "gba" : r->platform;
  const char *argv[] = {"tinyhat-emulate", emu, r->path, NULL};
  if (!strcmp(emu, "tic80") || !strcmp(emu, "chip8")) {
    argv[0] = strcmp(emu, "tic80") ? "octo-run" : "tic80";
    argv[1] = r->path;
    argv[2] = NULL;
  }
  GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
  g_subprocess_launcher_unsetenv(l, "TINYHAT_PAD");
  g_subprocess_launcher_unsetenv(l, "TINYHAT_PAD_KEYS");
  g_subprocess_launcher_setenv(l, "TINYHAT_GAME", "1", TRUE);
  GError *err = NULL;
  GSubprocess *p = g_subprocess_launcher_spawnv(l, argv, &err);
  g_object_unref(l);
  if (!p) {
    message("The emulator could not be started", err->message);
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
  if (!g)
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

static char letter_at(guint i) {
  RomGame *g = g_list_model_get_item(G_LIST_MODEL(store), i);
  char c = g->versions[0]->sort[0];
  g_object_unref(g);
  return g_ascii_isdigit(c) ? '0' : c;
}

static void step_letter(int by) {
  guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
  guint i = gtk_single_selection_get_selected(selection);
  if (!n || i >= n)
    return;
  if (inside || (!strcmp(tab, "recent") && !filter->len)) {
    select_at(by > 0 ? MIN(i + 8, n - 1) : i > 8 ? i - 8 : 0);
    return;
  }
  char c = letter_at(i);
  if (by > 0) {
    while (i < n - 1 && letter_at(i) == c)
      i++;
  } else {
    if (i && letter_at(i - 1) != c)
      c = letter_at(--i);
    while (i && letter_at(i - 1) == c)
      i--;
  }
  select_at(i);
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
    step_letter(-1);
    return TRUE;
  case GDK_KEY_Page_Down:
    step_letter(1);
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

static void row_setup(GtkSignalListItemFactory *f, GtkListItem *item,
                      gpointer data) {
  (void)f;
  (void)data;
  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
  gtk_widget_set_hexpand(text, TRUE);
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
  GtkWidget *text = gtk_widget_get_first_child(gtk_list_item_get_child(item));
  GtkWidget *title = gtk_widget_get_first_child(text);
  GString *d = g_string_new(NULL);
  if (inside) {
    char *base = g_path_get_basename(r->path);
    gtk_label_set_text(GTK_LABEL(title), *r->version ? r->version : "Unmarked version");
    g_string_append(d, base);
    g_free(base);
  } else {
    gtk_label_set_text(GTK_LABEL(title), g->versions[0]->title);
    g_string_append(d, rom_platform_label(r->platform));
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
  view = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(selection)), f);
  gtk_widget_add_css_class(view, "roms");
  g_signal_connect(view, "activate", G_CALLBACK(row_activated), NULL);
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                 GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);

  status = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_valign(status, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(status), plain_label("status-title"));
  gtk_box_append(GTK_BOX(status), plain_label("dim-label"));

  pages = gtk_stack_new();
  gtk_widget_set_vexpand(pages, TRUE);
  gtk_stack_add_named(GTK_STACK(pages), scroll, "list");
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
    gtk_window_present(GTK_WINDOW(win));
    return;
  }
  has_pad = pad_present();
  if (!all) {
    all = g_ptr_array_new_with_free_func(g_object_unref);
    tab_ids = g_ptr_array_new_with_free_func(g_free);
    tab = g_strdup("recent");
    filter = g_string_new(NULL);
    g_signal_connect(g_unix_mount_monitor_get(), "mounts-changed",
                     G_CALLBACK(mounts_changed), NULL);
  }
  build_window();
  start_scan();
  reload();
  if (!g_list_model_get_n_items(G_LIST_MODEL(store)))
    set_tab("all");
  gtk_window_present(GTK_WINDOW(win));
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
                g_variant_new("(s)", "org.tinyhat.Roms"),
                G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL)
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
  if (argc > 1) {
    g_printerr("usage: tinyhat-roms [--offer DIR]\n");
    return 1;
  }
  app = gtk_application_new("org.tinyhat.Roms", G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
  int rc = g_application_run(G_APPLICATION(app), argc, argv);
  library_close();
  return rc;
}
