#ifndef SERVICE_LISTENER_H
#define SERVICE_LISTENER_H 1

/* Interface for listening to services.
 *
 * A struct holding a function pointer. Listeners embed this struct and provide a callback
 * implementation.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <service/service-constants.h>

struct dc23_unit_entry;

/* Vtable for watching service state transitions. Dispatch can be nested
 * inside request handling, so the listener list must stay fixed while
 * a notification is in progress. */
typedef struct dc23_unit_watcher {
    void (*dc23_unit_note)(struct dc23_unit_watcher *dc23_observer, struct dc23_unit_entry *dc23_service,
            dc23_unit_note_t event);
} dc23_unit_watcher_t;

#endif
