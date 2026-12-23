#ifndef DINIT_SERVICE_DIR_H
#define DINIT_SERVICE_DIR_H 1

/* Service directory path list.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>

#include "core/dinit-util.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dir_entry {
    const char *dir;
    bool dir_dyn_allocd;
} dir_entry_t;

static inline void dir_entry_init(dir_entry_t *entry, const char *dir_p, bool dyn_allocd)
{
    entry->dir = dir_p;
    entry->dir_dyn_allocd = dyn_allocd;
}

static inline void dir_entry_free(dir_entry_t *entry)
{
    if (entry->dir_dyn_allocd) {
        /* dir is owned here when dir_dyn_allocd is set; casting through uintptr_t keeps this one
         * deliberate const-drop from weakening -Wcast-qual elsewhere. */
        free((void *)(uintptr_t)entry->dir);
        entry->dir_dyn_allocd = false;
    }
    entry->dir = nullptr;
}

static inline const char *dir_entry_get_dir(const dir_entry_t *entry)
{
    return entry->dir;
}

typedef struct service_dir_pathlist {
    dir_entry_t *entries;
    size_t count;
    size_t capacity;
} service_dir_pathlist_t;

static inline void service_dir_pathlist_init(service_dir_pathlist_t *list)
{
    list->entries = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static inline void service_dir_pathlist_free(service_dir_pathlist_t *list)
{
    for (size_t i = 0; i < list->count; i++) {
        dir_entry_free(&list->entries[i]);
    }
    free(list->entries);
    list->entries = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static inline bool service_dir_pathlist_add(service_dir_pathlist_t *list, const char *dir,
        bool dyn_allocd)
{
    if (list->count == list->capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(list->capacity, 4, sizeof(dir_entry_t), &new_cap)) return false;
        dir_entry_t *new_entries = realloc(list->entries, new_cap * sizeof(dir_entry_t));
        if (new_entries == nullptr) return false;
        list->entries = new_entries;
        list->capacity = new_cap;
    }
    dir_entry_init(&list->entries[list->count++], dir, dyn_allocd);
    return true;
}

static inline dir_entry_t *service_dir_pathlist_get(service_dir_pathlist_t *list, size_t index)
{
    if (index >= list->count) return nullptr;
    return &list->entries[index];
}

#ifdef __cplusplus
}
#endif

#endif
