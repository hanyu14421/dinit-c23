/*
 * Service options processing.
 */
#ifndef DINIT_OPTIONS_PROCESSING_H
#define DINIT_OPTIONS_PROCESSING_H 1

#include <stdbool.h>

#include <core/c23_ext.h>
#include "service/service-dir.h"

typedef struct dc23_dir_opts {
    const char **dc23_unit_dirs;
    size_t service_dirs_count;
    size_t service_dirs_capacity;
    service_dir_pathlist_t dc23_unit_dir_paths;
} service_dir_opt_t;

void service_dir_opt_init(service_dir_opt_t *opt);
void service_dir_opt_free(service_dir_opt_t *opt);

/* RAII: release a service_dir_opt_t at scope exit. Defined once here; both tools
 * that build a service directory list own one. */
c23_always_inline void service_dir_opt_free_cleanup(service_dir_opt_t *opt)
{
    service_dir_opt_free(opt);
}
#define _cleanup_service_dir_opt_ c23_cleanup(service_dir_opt_free_cleanup) c23_unused

const char *service_dir_opt_get_user_home(void);

bool service_dir_opt_add_specified_service_dir(service_dir_opt_t *opt, const char *dc23_specified_dir);

bool service_dir_opt_build_paths(service_dir_opt_t *opt, bool dc23_am_sys_init);

static inline service_dir_pathlist_t *service_dir_opt_get_paths(service_dir_opt_t *opt)
{
    return &opt->dc23_unit_dir_paths;
}

#endif
