#ifndef TINYHAT_PROGRAMS_H
#define TINYHAT_PROGRAMS_H

#include <glib.h>

enum { DOS_PROGRAM, WINDOWS_PROGRAM, WIN16_PROGRAM };

void norm(const char *in, char *out, size_t n);
char *stem(const char *name);
int ext_in(const char *name, const char *bag);
char *dos_resolve_cmd(const char *dir, const char *cmd);
int pe_header_ok(const char *path, int want_pe);
int iso_ok(const char *path);
int dos_file_ok(const char *path);
int name_affinity(const char *a, const char *b);
int dos_junk(const char *ns);
void dos_scan(const char *dir, int depth, int kind, const char *game,
              const char *query, char **best, int *best_rank, int *best_depth);

#endif
