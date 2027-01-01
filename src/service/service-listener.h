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

struct service_record;

/* Vtable for watching service state transitions. Dispatch can be nested
 * inside request handling, so the listener list must stay fixed while
 * a notification is in progress. */
typedef struct service_listener {
    void (*service_event)(struct service_listener *listener, struct service_record *service,
            service_event_t event);
} service_listener_t;

#endif
