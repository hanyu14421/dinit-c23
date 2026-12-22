/*
 * Service options processing implementation - C23 conversion.
 *
 * Original: dinit/src/options-processing.cc
 */

#include <string.h>
#include <stdlib.h>
#include <sys/types.h>
#include <pwd.h>
#include <unistd.h>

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
    if (opt->service_dirs_count == opt->service_dirs_capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(opt->service_dirs_capacity, 4, sizeof(const char *), &new_cap)) {
            return false;
        }
        const char **new_dirs = realloc(opt->service_dirs, new_cap * sizeof(const char *));
        if (new_dirs == nullptr) return false;
        opt->service_dirs = new_dirs;
        opt->service_dirs_capacity = new_cap;
    }
    opt->service_dirs[opt->service_dirs_count++] = specified_dir;
    return true;
}

void service_dir_opt_build_paths(service_dir_opt_t *opt, bool am_system_init)
{
    if (opt->service_dirs_count == 0) {
        bool home_service_dir_set = false;

        if (!am_system_init) {
            const char *xdg_config_home = getenv("XDG_CONFIG_HOME");
            size_t xdg_config_home_len = 0;
            if (xdg_config_home != nullptr && *xdg_config_home != '\0') {
                xdg_config_home_len = strlen(xdg_config_home);
                if (xdg_config_home[xdg_config_home_len - 1] == '/') {
                    xdg_config_home_len--;
                }
                const char suffix[] = "/dinit.d";
                size_t dinit_d_len = strlen(suffix);
                size_t full_len = xdg_config_home_len + dinit_d_len + 1;
                char *service_dir_w = malloc(full_len);
                if (service_dir_w != nullptr) {
                    memcpy(service_dir_w, xdg_config_home, xdg_config_home_len);
                    memcpy(service_dir_w + xdg_config_home_len, suffix, dinit_d_len);
                    service_dir_w[full_len - 1] = '\0';
                    /* pathlist_add does not take ownership when it fails, so a failed add
                     * would leak the string and still mark the home directory as set. */
                    if (service_dir_pathlist_add(&opt->service_dir_paths, service_dir_w, true)) {
                        home_service_dir_set = true;
                    }
                    else {
                        free(service_dir_w);
                    }
                }
            }

            const char *user_home = service_dir_opt_get_user_home();
            if (user_home != nullptr && *user_home != '\0') {
                size_t user_home_len = strlen(user_home);
                if (xdg_config_home != nullptr && *xdg_config_home != '\0'
                        && xdg_config_home_len == (user_home_len + strlen("/.config"))
                        && strncmp(xdg_config_home, user_home, user_home_len) == 0
                        && strcmp(xdg_config_home + user_home_len, "/.config") == 0) {
                    goto done_user_home;
                }

                const char suffix[] = "/.config/dinit.d";
                size_t dinit_d_len = strlen(suffix);
                size_t full_len = user_home_len + dinit_d_len + 1;
                char *service_dir_w = malloc(full_len);
                if (service_dir_w != nullptr) {
                    memcpy(service_dir_w, user_home, user_home_len);
                    memcpy(service_dir_w + user_home_len, suffix, dinit_d_len);
                    service_dir_w[full_len - 1] = '\0';
                    /* Same as above: a failed add does not take over the string. */
                    if (service_dir_pathlist_add(&opt->service_dir_paths, service_dir_w, true)) {
                        home_service_dir_set = true;
                    }
                    else {
                        free(service_dir_w);
                    }
                }
            }
        }

    done_user_home:

        if (home_service_dir_set) {
            service_dir_pathlist_add(&opt->service_dir_paths, "/etc/dinit.d/user", false);
            service_dir_pathlist_add(&opt->service_dir_paths, "/usr/lib/dinit.d/user", false);
            service_dir_pathlist_add(&opt->service_dir_paths, "/usr/local/lib/dinit.d/user", false);
        }
        else {
            service_dir_pathlist_add(&opt->service_dir_paths, "/etc/dinit.d", false);
            service_dir_pathlist_add(&opt->service_dir_paths, "/run/dinit.d", false);
            service_dir_pathlist_add(&opt->service_dir_paths, "/usr/local/lib/dinit.d", false);
            service_dir_pathlist_add(&opt->service_dir_paths, "/lib/dinit.d", false);
        }
    }
    else {
        for (size_t i = 0; i < opt->service_dirs_count; i++) {
            service_dir_pathlist_add(&opt->service_dir_paths, opt->service_dirs[i], false);
        }
    }
}
