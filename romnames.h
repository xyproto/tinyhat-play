#ifndef TINYHAT_ROMNAMES_H
#define TINYHAT_ROMNAMES_H

#include <glib.h>

typedef struct {
  char *title, *sort, *version;
  int rank;
} rom_name;

void rom_name_parse(const char *filename, rom_name *n);
void rom_name_clear(rom_name *n);

const char *rom_platform_label(const char *platform);
const char *rom_platform_of_file(const char *path);
const char *rom_platform_of_folder(const char *name);
gboolean rom_name_is_vague(const char *name);
gboolean rom_content_ok(const char *path);

#endif
