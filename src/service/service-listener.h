#ifndef SERVICE_LISTENER_H
#define SERVICE_LISTENER_H 1

/* Interface for listening to services.
 *
 * The C++ abstract class is replaced by a struct holding a function pointer. Listeners embed this
 * struct and provide a callback implementation.
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted to C23 for the dinit-c23 project.
 */

#include <service/service-constants.h>

#ifdef __cplusplus
extern "C" {
#endif

struct service_record;

/* Service event listener vtable.
 * An event occurred on the service being observed.
 * Listeners must not be added or removed during event notification. */
typedef struct service_listener {
    void (*service_event)(struct service_listener *listener, struct service_record *service,
            service_event_t event);
} service_listener_t;

#ifdef __cplusplus
}
#endif

#endif
