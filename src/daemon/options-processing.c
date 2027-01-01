/*
 * Service options processing implementation.
 */

#include <string.h>
#include <stdlib.h>
#include <sys/types.h>
#include <pwd.h>
#include <unistd.h>

#include "core/c23_ext.h"
#include "core/dinit-util.h"
#include "daemon/options-processing.h"

static const char *dc23_user_home_path = nullptr;

const char *service_dir_opt_get_user_home(void)
{
    if (dc23_user_home_path == nullptr) {
        dc23_user_home_path = getenv("HOME");
        if (dc23_user_home_path == nullptr) {
            struct passwd *dc23_pwuid_p = getpwuid(getuid());
            if (dc23_pwuid_p != nullptr) {
                dc23_user_home_path = dc23_pwuid_p->pw_dir;
            }
        }
    }
    return dc23_user_home_path;
}

void service_dir_opt_init(service_dir_opt_t *opt)
{
    opt->dc23_unit_dirs = nullptr;
    opt->service_dirs_count = 0;
    opt->service_dirs_capacity = 0;
    service_dir_pathlist_init(&opt->dc23_unit_dir_paths);
}

void service_dir_opt_free(service_dir_opt_t *opt)
{
    free(opt->dc23_unit_dirs);
    opt->dc23_unit_dirs = nullptr;
    opt->service_dirs_count = 0;
    opt->service_dirs_capacity = 0;
    service_dir_pathlist_free(&opt->dc23_unit_dir_paths);
}

bool service_dir_opt_add_specified_service_dir(service_dir_opt_t *opt, const char *dc23_specified_dir)
{
    if (opt->service_dirs_count == opt->service_dirs_capacity
            && !c23_array_grow(opt->dc23_unit_dirs, opt->service_dirs_capacity, 4)) {
        return false;
    }
    opt->dc23_unit_dirs[opt->service_dirs_count++] = dc23_specified_dir;
    return true;
}

/* Build "<base><suffix>" and hand ownership to the path list. On failure the
 * caller's state is untouched: service_dir_pathlist_add() only takes ownership
 * on success, and the cleanup destructor releases the buffer otherwise. */
static bool add_suffix_dir(service_dir_pathlist_t *list, const char *base,
        size_t base_len, const char *suffix)
{
    size_t suffix_len = strlen(suffix);
    size_t dc23_full_len;
    if (ckd_add(&dc23_full_len, base_len, suffix_len)
            || ckd_add(&dc23_full_len, dc23_full_len, 1)) return false;
    _cleanup_free_ char *dc23_unit_dir_w = (char *)malloc(dc23_full_len);
    if (dc23_unit_dir_w == nullptr) return false;
    memcpy(dc23_unit_dir_w, base, base_len);
    memcpy(dc23_unit_dir_w + base_len, suffix, suffix_len);
    dc23_unit_dir_w[dc23_full_len - 1] = '\0';
    if (!service_dir_pathlist_add(list, dc23_unit_dir_w, true)) return false;
    dc23_unit_dir_w = nullptr;   /* ownership transferred */
    return true;
}

bool service_dir_opt_build_paths(service_dir_opt_t *opt, bool dc23_am_sys_init)
{
    if (opt->service_dirs_count == 0) {
        bool dc23_home_unit_dir_set = false;

        if (!dc23_am_sys_init) {
            const char *dc23_xdg_config_home = getenv("XDG_CONFIG_HOME");
            size_t dc23_xdg_config_home_len = 0;
            if (dc23_xdg_config_home != nullptr && *dc23_xdg_config_home != '\0') {
                dc23_xdg_config_home_len = strlen(dc23_xdg_config_home);
                if (dc23_xdg_config_home[dc23_xdg_config_home_len - 1] == '/') {
                    dc23_xdg_config_home_len--;
                }
                dc23_home_unit_dir_set = add_suffix_dir(&opt->dc23_unit_dir_paths,
                        dc23_xdg_config_home, dc23_xdg_config_home_len, "/dinit.d");
            }

            const char *dc23_user_home = service_dir_opt_get_user_home();
            bool xdg_is_user_config = false;
            if (dc23_user_home != nullptr && *dc23_user_home != '\0') {
                size_t dc23_user_home_len = strlen(dc23_user_home);
                xdg_is_user_config = dc23_xdg_config_home != nullptr && *dc23_xdg_config_home != '\0'
                        && dc23_xdg_config_home_len == (dc23_user_home_len + strlen("/.config"))
                        && strncmp(dc23_xdg_config_home, dc23_user_home, dc23_user_home_len) == 0
                        && strcmp(dc23_xdg_config_home + dc23_user_home_len, "/.config") == 0;
                if (!xdg_is_user_config) {
                    dc23_home_unit_dir_set |= add_suffix_dir(&opt->dc23_unit_dir_paths,
                            dc23_user_home, dc23_user_home_len, "/.config/dinit.d");
                }
            }
        }

        /* Every insertion can fail on the path-list growth. Recording only part of the search
         * path is worse than refusing to start: the omitted directory makes services look
         * absent, and a lower-priority directory silently answers for the missing one. */
        if (dc23_home_unit_dir_set) {
            const char *const defaults[] = {
                "/etc/dinit.d/user", "/usr/lib/dinit.d/user", "/usr/local/lib/dinit.d/user",
            };
            for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
                if (!service_dir_pathlist_add(&opt->dc23_unit_dir_paths, defaults[i], false)) {
                    return false;
                }
            }
        }
        else {
            const char *const defaults[] = {
                "/etc/dinit.d", "/run/dinit.d", "/usr/local/lib/dinit.d", "/lib/dinit.d",
            };
            for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
                if (!service_dir_pathlist_add(&opt->dc23_unit_dir_paths, defaults[i], false)) {
                    return false;
                }
            }
        }
    }
    else {
        for (size_t i = 0; i < opt->service_dirs_count; i++) {
            if (!service_dir_pathlist_add(&opt->dc23_unit_dir_paths, opt->dc23_unit_dirs[i], false)) {
                return false;
            }
        }
    }
    return true;
}
