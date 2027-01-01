#ifndef MCONFIG_H
#define MCONFIG_H 1

/* Build configuration for the Linux dinit port.
 *
 * The configure script generates this file in the reference build; here it is
 * committed, assuming a Linux target with cgroups, capabilities and modern
 * socket APIs available.
 */

/* The port is Linux-only by decision, not by omission: upstream itself documents
 * init/PID 1 behaviour as "currently supported only on Linux" (README.md and
 * dinit(8), RUNNING AS SYSTEM MANAGER / PRIMARY INIT), and its TODO lists
 * "boot and shutdown Linux and FreeBSD (or OpenBSD)" as an unfinished 1.0 goal.
 * BSD and macOS are therefore out of scope permanently; keeping half-tested
 * branches for them would be exactly the kind of inherited debt this port is
 * meant to avoid. Refuse to build rather than produce something that looks
 * supported but never was.
 */
#if !defined(__linux__)
#error "dinit-c23 is a Linux-only port; BSD and macOS are out of scope by decision."
#endif

#ifndef SUPPORT_CGROUPS
#define SUPPORT_CGROUPS 1
#endif
#ifndef SUPPORT_CAPABILITIES
#define SUPPORT_CAPABILITIES 1
#endif
#ifndef SUPPORT_IOPRIO
#define SUPPORT_IOPRIO 1
#endif
#ifndef SUPPORT_OOM_ADJ
#define SUPPORT_OOM_ADJ 1
#endif
#ifndef USE_UTMPX
/* Upstream decides this in src/includes/dinit-utmp.h when nothing defines it: on
 * Linux, FreeBSD and DragonFly utmp is on, everywhere else off. Only the Linux
 * half of that rule survives here, because the port refuses to build on anything
 * else (see the #error above). The Meson build passes -DUSE_UTMPX itself (its
 * `utmp` option is tri-state and its `auto` value probes _PATH_UTMPX, which is
 * what upstream's CHECK_UTMP_PATH does for musl), so this block only serves
 * builds that do not come through Meson. Those builds get the platform half of
 * the rule and not the stub half; a Linux-musl build without Meson would
 * therefore end up with utmp on, which writes to a database that does not
 * exist. */
#define USE_UTMPX 1
#endif
#ifndef USE_INITGROUPS
#define USE_INITGROUPS 1
#endif

/* Default build constants (matches original mconfig-gen defaults). */
#ifndef DINIT_VERSION
#define DINIT_VERSION "0.23.1"
#endif
#ifndef SYSCONTROLSOCKET
#define SYSCONTROLSOCKET "/run/dinitctl"
#endif
#ifndef BINDIR
#define BINDIR "/usr/bin"
#endif
#ifndef SBINDIR
#define SBINDIR "/usr/sbin"
#endif
#ifndef SHUTDOWN_PREFIX
#define SHUTDOWN_PREFIX ""
#endif
#ifndef DEFAULT_START_TIMEOUT
#define DEFAULT_START_TIMEOUT 60
#endif
#ifndef DEFAULT_STOP_TIMEOUT
#define DEFAULT_STOP_TIMEOUT 10
#endif
/* Fallback only: Meson generates this into dinit-paths.h, which is force-included
 * ahead of every translation unit, so this block is reached only by builds that do
 * not come through Meson.
 *
 * Upstream's configure defaults DEFAULT_AUTO_RESTART to ALWAYS, so a service
 * description without `restart =` is restarted forever. The numeric value must
 * match dc23_auto_reboot_mode_t (never 0, always 1, on-failure 2). */
#ifndef DEFAULT_AUTO_RESTART
#define DEFAULT_AUTO_RESTART 1
#endif

#endif
