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

static const char *user_home_path = nullptr;

const char *service_dir_opt_get_user_home(void)
{
    if (user_home_path == nullptr) {
        user_home_path = getenv("HOME");
        if (user_home_path == nullptr) {
            struct passwd *pwuid_p = getpwuid(getuid());
            if (pwuid_p != nullptr) {
                user_home_path = pwuid_p->pw_dir;
            }
        }
    }
    return user_home_path;
}

void service_dir_opt_init(service_dir_opt_t *opt)
{
    opt->service_dirs = nullptr;
    opt->service_dirs_count = 0;
    opt->service_dirs_capacity = 0;
    service_dir_pathlist_init(&opt->service_dir_paths);
}

void service_dir_opt_free(service_dir_opt_t *opt)
{
    free(opt->service_dirs);
    opt->service_dirs = nullptr;
    opt->service_dirs_count = 0;
    opt->service_dirs_capacity = 0;
    service_dir_pathlist_free(&opt->service_dir_paths);
}

bool service_dir_opt_add_specified_service_dir(service_dir_opt_t *opt, const char *specified_dir)
{
    if (opt->service_dirs_count == opt->service_dirs_capacity
            && !c23_array_grow(opt->service_dirs, opt->service_dirs_capacity, 4)) {
        return false;
    }
    opt->service_dirs[opt->service_dirs_count++] = specified_dir;
    return true;
}

/* Build "<base><suffix>" and hand ownership to the path list. On failure the
 * caller's state is untouched: service_dir_pathlist_add() only takes ownership
 * on success, and the cleanup destructor releases the buffer otherwise. */
static bool add_suffix_dir(service_dir_pathlist_t *list, const char *base,
        size_t base_len, const char *suffix)
{
    size_t suffix_len = strlen(suffix);
    size_t full_len;
    if (ckd_add(&full_len, base_len, suffix_len)
            || ckd_add(&full_len, full_len, 1)) return false;
    _cleanup_free_ char *service_dir_w = (char *)malloc(full_len);
    if (service_dir_w == nullptr) return false;
    memcpy(service_dir_w, base, base_len);
    memcpy(service_dir_w + base_len, suffix, suffix_len);
    service_dir_w[full_len - 1] = '\0';
    if (!service_dir_pathlist_add(list, service_dir_w, true)) return false;
    service_dir_w = nullptr;   /* ownership transferred */
    return true;
}

bool service_dir_opt_build_paths(service_dir_opt_t *opt, bool am_system_init)
{
    if (opt->service_dirs_count == 0) {
        /* Whether the user (or XDG) search path is configured, independent of whether its
         * directories could actually be recorded. A false result from add_suffix_dir() means
         * overflow or allocation failure, not "no path configured": falling through to the
         * system defaults here would silently change the service search path (issue #168). */
        bool home_service_dir_set = false;

        if (!am_system_init) {
            const char *xdg_config_home = getenv("XDG_CONFIG_HOME");
            size_t xdg_config_home_len = 0;
            if (xdg_config_home != nullptr && *xdg_config_home != '\0') {
                xdg_config_home_len = strlen(xdg_config_home);
                if (xdg_config_home[xdg_config_home_len - 1] == '/') {
                    xdg_config_home_len--;
                }
                home_service_dir_set = true;
                if (!add_suffix_dir(&opt->service_dir_paths,
                        xdg_config_home, xdg_config_home_len, "/dinit.d")) {
                    return false;
                }
            }

            const char *user_home = service_dir_opt_get_user_home();
            bool xdg_is_user_config = false;
            if (user_home != nullptr && *user_home != '\0') {
                size_t user_home_len = strlen(user_home);
                xdg_is_user_config = xdg_config_home != nullptr && *xdg_config_home != '\0'
                        && xdg_config_home_len == (user_home_len + strlen("/.config"))
                        && strncmp(xdg_config_home, user_home, user_home_len) == 0
                        && strcmp(xdg_config_home + user_home_len, "/.config") == 0;
                if (!xdg_is_user_config) {
                    home_service_dir_set = true;
                    if (!add_suffix_dir(&opt->service_dir_paths,
                            user_home, user_home_len, "/.config/dinit.d")) {
                        return false;
                    }
                }
            }
        }

        /* Every insertion can fail on the path-list growth. Recording only part of the search
         * path is worse than refusing to start: the omitted directory makes services look
         * absent, and a lower-priority directory silently answers for the missing one. */
        if (home_service_dir_set) {
            const char *const defaults[] = {
                "/etc/dinit.d/user", "/usr/lib/dinit.d/user", "/usr/local/lib/dinit.d/user",
            };
            for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
                if (!service_dir_pathlist_add(&opt->service_dir_paths, defaults[i], false)) {
                    return false;
                }
            }
        }
        else {
            const char *const defaults[] = {
                "/etc/dinit.d", "/run/dinit.d", "/usr/local/lib/dinit.d", "/lib/dinit.d",
            };
            for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
                if (!service_dir_pathlist_add(&opt->service_dir_paths, defaults[i], false)) {
                    return false;
                }
            }
        }
    }
    else {
        for (size_t i = 0; i < opt->service_dirs_count; i++) {
            if (!service_dir_pathlist_add(&opt->service_dir_paths, opt->service_dirs[i], false)) {
                return false;
            }
        }
    }
    return true;
}
