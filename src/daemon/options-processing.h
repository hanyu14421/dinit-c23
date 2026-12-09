/*
 * Service options processing - C23 conversion.
 */
#ifndef DINIT_OPTIONS_PROCESSING_H
#define DINIT_OPTIONS_PROCESSING_H 1

#include <stdbool.h>

#include "service/service-dir.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct service_dir_opt {
    const char **service_dirs;
    size_t service_dirs_count;
    size_t service_dirs_capacity;
    service_dir_pathlist_t service_dir_paths;
} service_dir_opt_t;

void service_dir_opt_init(service_dir_opt_t *opt);
void service_dir_opt_free(service_dir_opt_t *opt);

const char *service_dir_opt_get_user_home(void);

bool service_dir_opt_add_specified_service_dir(service_dir_opt_t *opt, const char *specified_dir);

void service_dir_opt_build_paths(service_dir_opt_t *opt, bool am_system_init);

static inline service_dir_pathlist_t *service_dir_opt_get_paths(service_dir_opt_t *opt)
{
    return &opt->service_dir_paths;
}

#ifdef __cplusplus
}
#endif

#endif
