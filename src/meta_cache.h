#ifndef SAVEMYSAVE_META_CACHE_H
#define SAVEMYSAVE_META_CACHE_H

#include <stdbool.h>
#include <stddef.h>

#define SMS_CACHE_DIR "/data/savemysave/cache"

bool meta_cache_read_title(const char *title_id, char *out, size_t out_sz);
bool meta_cache_has_icon(const char *title_id);
bool meta_cache_fetch_online(const char *title_id, bool is_ps5, char *out_title, size_t out_sz);

#endif
