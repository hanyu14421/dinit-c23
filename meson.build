project('dinit-c23', 'c',
  version : '0.23.1',
  license : '0BSD',
  meson_version : '>=0.60.0',
  default_options : [
    'warning_level=2',
    'buildtype=debugoptimized',
    'b_pie=false',
    # Upstream's configure defaults PREFIX to /usr, so BINDIR/SBINDIR come out as
    # /usr/bin and /usr/sbin and the shutdown program (which the daemon execs by
    # absolute path, see 116 below) is looked up there. Meson's own default is
    # /usr/local, which would silently point that lookup at /usr/local/sbin.
    'prefix=/usr',
  ])

cc = meson.get_compiler('c')

# ---------------------------------------------------------------------------
# C23, selected by probing the compiler.
#
# Meson only grew the `c23` spelling of the `c_std` option recently, and older
# releases reject it as an unknown value, so the project option cannot be the
# mechanism. What is wanted is exactly "the compiler's C23 mode": clang has
# called it `c23` since 16, gcc spells it `c2x` until 14. An explicit
# -Dc_std=... still wins, which is how CI pins a specific spelling.
# ---------------------------------------------------------------------------
if get_option('c_std') == 'none'
  c23_flag = ''
  foreach std : ['c23', 'c2x']
    if c23_flag == '' and cc.has_argument('-std=' + std)
      c23_flag = '-std=' + std
    endif
  endforeach
  if c23_flag == ''
    error('dinit-c23 needs a C23 compiler (gcc >= 13 or clang >= 16).')
  endif
  # Accepting the flag is not the same as implementing the language. gcc 11
  # accepts -std=c2x and then treats `typeof` as an implicit function call, so
  # the build dies later inside c23_ext.h with errors that name the macro rather
  # than the compiler. Probe the features the tree actually relies on.
  if not cc.compiles('int main(void){ int x = 1; typeof(x) y = x; auto z = y; return z; }',
                     args : [c23_flag])
    error(('dinit-c23: @0@ accepts @1@ but does not implement C23 `typeof`/`auto`. '
           + 'Use a C23 compiler (gcc >= 13 or clang >= 16), or configure with '
           + '-Dc_std=c18 - the tree still builds before C23 through the shim in '
           + 'src/core/dinit-compat.h, and that path is what the development machine uses.'
           ).format(cc.get_id(), c23_flag))
  endif
  add_project_arguments(c23_flag, language : 'c')
endif

# ---------------------------------------------------------------------------
# Scope guard: Linux only, permanently.
#
# Upstream documents init/PID 1 behaviour as "currently supported only on Linux"
# (README.md; dinit(8), RUNNING AS SYSTEM MANAGER / PRIMARY INIT) and lists
# FreeBSD/OpenBSD boot+shutdown as an unfinished 1.0 goal in TODO. So dropping BSD
# and macOS here is not a divergence from upstream - it is the same boundary drawn
# once, at configure time, instead of being left to rot as untested #if branches.
# Refuse early and loudly rather than fail halfway through with epoll/kqueue
# errors that look like a porting bug.
# ---------------------------------------------------------------------------
if host_machine.system() != 'linux'
  error('dinit-c23 is a Linux-only port; host_machine is "@0@". BSD and macOS are out of scope by decision.'.format(host_machine.system()))
endif

# ---------------------------------------------------------------------------
# Feature switches
#
# Every optional subsystem is a project argument rather than a config header, so
# that a build directory's flags are visible in `meson configure` and two
# directorys (glibc / musl / capabilities) never share stale objects.
# ---------------------------------------------------------------------------
feat_args = []

if get_option('cgroups')
  feat_args += '-DSUPPORT_CGROUPS=1'
else
  feat_args += '-DSUPPORT_CGROUPS=0'
endif

if get_option('ioprio')
  feat_args += '-DSUPPORT_IOPRIO=1'
else
  feat_args += '-DSUPPORT_IOPRIO=0'
endif

if get_option('oom_score_adjust')
  feat_args += '-DSUPPORT_OOM_ADJ=1'
else
  feat_args += '-DSUPPORT_OOM_ADJ=0'
endif

# utmp is tri-state because its upstream default is decided inside
# src/includes/dinit-utmp.h, not by configure: on Linux/FreeBSD/DragonFly it is on,
# elsewhere off, and on Linux the decision is revisited after <utmpx.h> is included,
# because some implementations (musl) provide stubs with no _PATH_UTMPX to write to
# (that is upstream's CHECK_UTMP_PATH). Meson's header-symbol probe is the
# build-time equivalent of that second step, so `auto` reproduces both steps.
# The FreeBSD/DragonFly half of the upstream rule has no analogue here: the scope
# guard above refuses every non-Linux host before this block is reached.
_utmp_opt = get_option('utmp')
if _utmp_opt == 'on'
  feat_args += '-DUSE_UTMPX=1'
elif _utmp_opt == 'off'
  feat_args += '-DUSE_UTMPX=0'
elif cc.has_header_symbol('utmpx.h', '_PATH_UTMPX', args : ['-D_GNU_SOURCE'])
  # _PATH_UTMPX sits behind glibc's __USE_GNU, and the build defines _GNU_SOURCE
  # everywhere, so the probe has to as well - otherwise glibc is misread as a stub
  # implementation. musl defines it under no combination, which is the point.
  feat_args += '-DUSE_UTMPX=1'
else
  feat_args += '-DUSE_UTMPX=0'
endif

if get_option('initgroups')
  feat_args += '-DUSE_INITGROUPS=1'
else
  feat_args += '-DUSE_INITGROUPS=0'
endif

# capabilities: the only external dependency. `auto` means "use it if libcap is
# reachable", so a plain `meson setup build` never fails on a machine without
# libcap-dev. cap_root points at a sysroot that holds the libcap package layout
# (<root>/usr/include/sys/capability.h, <root>/usr/lib/<triplet>/libcap.*), which
# is how this port is verified without root.
cap_dep = dependency('', required : false)
cap_args = []
cap_opt = get_option('capabilities')
if cap_opt.allowed()
  fs = import('fs')
  cap_root = get_option('cap_root')
  cap_inc_dirs = []
  cap_lib_dirs = []
  if cap_root != ''
    cap_inc_dirs += cap_root / 'usr' / 'include'
    # Under a sysroot the library directory is named after the target triplet, and that
    # triplet is not ours to assume: an aarch64 sysroot says aarch64-linux-gnu, a musl one
    # aarch64-linux-musl or plain lib. Hard-coding x86_64-linux-gnu meant a sysroot whose
    # libcap is laid out any other way was reported as "libcap not found" even with the
    # header and the library both present. Enumerate the layouts upstream's -lcap lookup
    # accepts, and let -Dcap_libdir override for anything unusual (issue #148).
    cap_libdir_opt = get_option('cap_libdir')
    if cap_libdir_opt != ''
      if fs.is_absolute(cap_libdir_opt)
        cap_lib_dirs += cap_libdir_opt
      else
        cap_lib_dirs += cap_root / cap_libdir_opt
      endif
    else
      triplet = host_machine.cpu_family() + '-' + host_machine.system() + '-gnu'
      foreach cand : ['usr/lib' / triplet, 'usr/lib', 'lib' / triplet, 'lib']
        if fs.is_dir(cap_root / cand)
          cap_lib_dirs += cap_root / cand
        endif
      endforeach
    endif
    if cap_lib_dirs.length() == 0
      message('capabilities: no library directory under cap_root, look for libcap elsewhere')
    endif
  endif

  have_cap_header = cc.has_header('sys/capability.h',
    args : cap_inc_dirs.length() > 0 ? ['-I' + cap_inc_dirs[0]] : [])

  # With -Dstatic_link the linker only accepts archives, and find_library would happily
  # return the shared object; the first sign of trouble was then a per-target
  # "ld: cannot find -lcap" after ~270 objects had been compiled. Ask for a static
  # library up front when the build is static (find_library grew `static:` in 0.63).
  static_link_opt = get_option('static_link')
  cap_lib = dependency('', required : false)
  if static_link_opt
    if meson.version().version_compare('>=0.63')
      cap_lib = cc.find_library('cap', dirs : cap_lib_dirs, static : true, required : false)
    else
      # find_library cannot be asked for an archive before 0.63, and its ordinary lookup
      # accepts a shared libcap - which configures fine and then fails at link time under
      # the global -static, after the objects are built. Probe the static link directly
      # instead: -static cannot resolve cap_get_proc() against libcap.so, so a successful
      # probe means libcap.a is really there (issue #149).
      probe_args = ['-static']
      foreach d : cap_lib_dirs
        probe_args += '-L' + d
      endforeach
      probe_args += '-lcap'
      if cc.links('int cap_get_proc(void);\nint main(void) { return cap_get_proc() == 0; }',
            args : probe_args, name : 'static libcap')
        cap_lib = cc.find_library('cap', dirs : cap_lib_dirs, required : false)
      endif
    endif
  else
    cap_lib = cc.find_library('cap', dirs : cap_lib_dirs, required : false)
  endif

  if have_cap_header and cap_lib.found()
    cap_dep = cap_lib
    foreach d : cap_inc_dirs
      cap_args += '-I' + d
    endforeach
    foreach d : cap_lib_dirs
      cap_args += '-L' + d
      # Keep the build tree runnable without LD_LIBRARY_PATH. Meaningless when linking
      # statically, and ld warns about it.
      if not static_link_opt
        cap_args += '-Wl,-rpath,' + d
      endif
    endforeach
    feat_args += '-DSUPPORT_CAPABILITIES=1'
    message('capabilities: enabled')
  elif cap_opt.enabled()
    if static_link_opt
      error('capabilities explicitly requested together with -Dstatic_link=true, but no static libcap (libcap.a) was found; install the static libcap package or configure with -Dcapabilities=disabled')
    endif
    error('capabilities explicitly requested but <sys/capability.h> / -lcap were not found')
  else
    feat_args += '-DSUPPORT_CAPABILITIES=0'
    if static_link_opt and have_cap_header
      message('capabilities: -Dstatic_link=true needs libcap.a, only a shared libcap is present; building without')
    else
      message('capabilities: not available, building without')
    endif
  endif
else
  feat_args += '-DSUPPORT_CAPABILITIES=0'
endif

# The daemon re-executes itself for a soft reboot and execs the shutdown program by absolute
# path, both fixed at build time (src/daemon/dinit.c: dinit_exec, shutdown_exec). Derive those
# paths from Meson's own install layout instead of letting mconfig.h's defaults ('/usr/bin',
# '/usr/sbin') decide them - otherwise `meson install` puts the binary where the runtime path
# does not look for it (upstream 8fbebd2 is exactly that mismatch: dinit moved to BINDIR while
# the soft reboot path still said SBINDIR). src/mconfig.h keeps the defaults only as a fallback
# for builds that do not come through Meson.
install_bindir = get_option('prefix') / get_option('bindir')
install_sbindir = get_option('prefix') / get_option('sbindir')

# Generated as a header: passing -DBINDIR="/usr/local/bin" through a shell-style argument
# leaves the quotes in the macro body, so the string would carry literal quote characters.
paths_conf = configuration_data()
paths_conf.set_quoted('BINDIR', install_bindir)
paths_conf.set_quoted('SBINDIR', install_sbindir)
# A service description that says nothing about restarting is restarted forever
# upstream (configure's default is DEFAULT_AUTO_RESTART=ALWAYS). The numbers match
# auto_restart_mode_t: never 0, always 1, on-failure 2.
_auto_restart_values = {'never' : 0, 'always' : 1, 'on-failure' : 2}
_auto_restart_option = get_option('default_auto_restart')
if not _auto_restart_values.has_key(_auto_restart_option)
  error('default_auto_restart must be one of never/always/on-failure, got "' + _auto_restart_option + '"')
endif
paths_conf.set('DEFAULT_AUTO_RESTART', _auto_restart_values[_auto_restart_option])
# The remaining configuration values. Upstream takes them from configure, so
# they are project options here rather than constants buried in a source file: a
# distribution that packages dinit passes --syscontrolsocket=..., --shutdown-prefix=...
# and the two timeouts, and a port that cannot accept the same knobs is not equivalent.
paths_conf.set_quoted('SYSCONTROLSOCKET', get_option('syscontrolsocket'))
paths_conf.set_quoted('SHUTDOWN_PREFIX', get_option('shutdown_prefix'))
paths_conf.set('DEFAULT_START_TIMEOUT', get_option('default_start_timeout'))
paths_conf.set('DEFAULT_STOP_TIMEOUT', get_option('default_stop_timeout'))
paths_header = configure_file(output : 'dinit-paths.h', configuration : paths_conf)

common_args = [
  '-D_GNU_SOURCE',
  '-D_LARGEFILE_SOURCE',
  '-D_FILE_OFFSET_BITS=64',
  '-Werror=implicit-function-declaration',
] + feat_args + cap_args

# Octal literals in the tests. The two spellings do not overlap across compilers: GCC before 14
# rejects '0o600' outright ("invalid suffix"), while Clang 23 warns that plain '0600' is
# deprecated (-Wdeprecated-octal-literals, part of -Wextra there). The tests therefore use the
# old spelling and this silences the deprecation instead of a version-dependent macro. GCC has
# no such warning; it accepts an unknown -Wno- flag silently (checked: no diagnostic, and no
# stray note because the tests compile clean).
common_args += '-Wno-deprecated-octal-literals'

add_project_arguments(common_args, language : 'c')

# Must come before src/mconfig.h is seen: it defines BINDIR/SBINDIR, and mconfig.h only fills in
# defaults with #ifndef.
# Build the path from the build directory instead of File.full_path(), which only exists
# from Meson 1.4 while the declared minimum is 0.60.
add_project_arguments('-include', meson.current_build_dir() / 'dinit-paths.h', language : 'c')

# The C18 compatibility shim must be force-included everywhere (it maps nullptr,
# static_assert, alignas, ... when the compiler has no C23).
add_project_arguments('-include', meson.current_source_dir() / 'src/core/dinit-compat.h',
  language : 'c')

if get_option('static_link')
  add_project_link_arguments('-static', language : 'c')
endif

# Static analysis as a build mode, so it does not have to be smuggled in through -Dc_args
# where -Dwerror=true then turns "analysis gave up here" into a build failure.
if get_option('analyzer')
  analyzer_args = ['-fanalyzer']
  # -Wanalyzer-too-complex says "the analysis stopped at this point", which is a property of
  # the tool's budget, not of the code. It must never fail the build.
  if cc.has_argument('-Wno-error=analyzer-too-complex')
    analyzer_args += '-Wno-error=analyzer-too-complex'
  endif
  # Known false positives, listed in CONVERSION-REPORT.md item 175 and not promoted to
  # errors. None of them is silenced: each stays visible as a warning in the build log.
  #   -Wanalyzer-fd-leak        dup2(fd, dest) in move_fd() -- POSIX closes `dest` atomically,
  #                             and `dest` is 0/1/2, deliberately open when the child execs.
  #   -Wanalyzer-null-dereference  a NULL-checked pointer whose check the analyser loses across
  #                             two calls (console queue pop) or across an `||` chain plus early
  #                             return (control.c add_service_dep).
  #   -Wanalyzer-malloc-leak    strdup'd array elements freed in a second loop over the same
  #                             count: the analyser is not index-sensitive there, and C23/C2y
  #                             cleanup attributes on return paths are not modelled.
  #   -Wanalyzer-double-free    realloc() inside ha_string_reserve() is modelled as free+alloc
  #                             and its moved heap symbol gets confused with the caller's
  #                             ha_string_release() pointer under -std=c2y.
  #   -Wanalyzer-fd-use-without-check  dup2(fd, target) legitimately targets a just-closed fd
  #                             (the notification fd slot after move_reserved_fd).
  #   -Wanalyzer-deref-before-check  with -fsanitize=undefined, GCC's strcmp() instrumentation
  #                             adds a NULL check that the analyser reports as coming after
  #                             the argv[i][0] dereference (the dereference already established
  #                             non-NULL).
  #   -Wanalyzer-use-of-uninitialized-value  in tests/unit/client-io-tests.c, wbytes(var_and_val,
  #                             len) after memset(big, 'V', sizeof big - 1): the analyser merges
  #                             states across repeated w_env_event() calls and loses the init.
  # The downgrade is per category, not per location, so a real bug in one of these categories
  # would only produce a warning too. tests/analyzer-check.sh closes that hole: it diffs the
  # analyser output against tests/analyzer-baseline.txt and fails on any (file, category) pair
  # that is not in it. Diagnostics fixed by changing the code are deliberately NOT baselined.
  foreach w : ['analyzer-fd-leak', 'analyzer-null-dereference', 'analyzer-malloc-leak', 'analyzer-double-free', 'analyzer-fd-use-without-check', 'analyzer-out-of-bounds', 'analyzer-deref-before-check', 'analyzer-use-of-uninitialized-value']
    if cc.has_argument('-Wno-error=' + w)
      analyzer_args += '-Wno-error=' + w
    endif
  endforeach
  add_project_arguments(analyzer_args, language : 'c')
  message('static analysis: -fanalyzer on (expect a much slower build); run tests/analyzer-check.sh <builddir> to gate new diagnostics')
endif

# -fanalyzer can also arrive through c_args, and that collides with -Dwerror=true: the analyser's
# own limits ("analysis gave up here" == -Wanalyzer-too-complex) and its known blind spots become
# compile errors, so a matrix build stops with a wall of failures that says nothing about the
# code. The clearest case is tests/unit/failalloc.c: a translation unit that *defines* malloc()
# defeats the analyser's heap model, and it then reports the wrapper's own return value as a leak.
# This is the same set of downgrades the analyzer option applies above, applied for the same
# reason; every diagnostic still appears in the log as a warning, and
# tests/analyzer-check.sh remains the way to gate them.
if not get_option('analyzer')
  foreach a : get_option('c_args')
    if a == '-fanalyzer'
      bypass_args = ['-Wno-error=analyzer-too-complex']
      foreach w : ['analyzer-fd-leak', 'analyzer-null-dereference', 'analyzer-malloc-leak', 'analyzer-double-free', 'analyzer-fd-use-without-check', 'analyzer-out-of-bounds', 'analyzer-deref-before-check', 'analyzer-use-of-uninitialized-value']
        if cc.has_argument('-Wno-error=' + w)
          bypass_args += '-Wno-error=' + w
        endif
      endforeach
      add_project_arguments(bypass_args, language : 'c')
      warning('-fanalyzer was passed in c_args: keeping its budget notices and known false positives non-fatal. -Danalyzer=true is the supported way (same downgrades, plus tests/analyzer-check.sh as the gate).')
    endif
  endforeach
endif

# Headers live next to their implementation, grouped by function, and are
# included with their group prefix ("service/service.h"). The root include
# directory is what makes that prefix resolvable.
inc = include_directories('src')

# ---------------------------------------------------------------------------
# Sources
# ---------------------------------------------------------------------------
src = 'src'

# Grouped by function; each directory holds its headers next to the code that
# implements them. See src/README.md for the map.
core_base = files(
  src / 'core' / 'dinit-util.c',
  src / 'core' / 'dinit-log.c',
  src / 'core' / 'dinit-iostream.c',
  src / 'core' / 'signal-map.c',
)
core_src = core_base + files(src / 'core' / 'event-loop.c')

env_src = files(src / 'env' / 'dinit-env.c')

# Service model, process services, directory loader.
service_src = files(
  src / 'service' / 'service.c',
  src / 'service' / 'proc-service.c',
  src / 'service' / 'load-service.c',
  src / 'service' / 'baseproc-sys.c',
  src / 'service' / 'cgroups-state.c',
  src / 'service' / 'settings.c',
)

# control.c is the daemon side of the protocol. The client side is split in two:
# dinit-client-io.c holds the socket reads/writes and needs nothing but core, so `shutdown`
# links it too; dinit-client.c adds the environment and service-description readers, which the
# tools and the tests link.
control_src = files(src / 'control' / 'control.c')
client_io_src = files(src / 'control' / 'dinit-client-io.c')
client_src = client_io_src + files(src / 'control' / 'dinit-client.c')

daemon_src = core_src + env_src + service_src + control_src + files(
  src / 'daemon' / 'dinit-main.c',
  src / 'daemon' / 'dinit.c',
  src / 'daemon' / 'options-processing.c',
)

# dinitctl parses service descriptions itself (enable/disable reads 'waits-for.d' and
# '@meta enable-via' the way the daemon would, following @include and expanding variables), so
# it links the real loader rather than a reimplementation of it. dinit-check-stubs.c supplies
# the daemon-only symbols the loader references but never calls.
ctl_src = files(
  src / 'tools' / 'dinitctl.c',
  src / 'tools' / 'dinit-check-stubs.c',
) + client_src + core_src + env_src + service_src + files(
  src / 'daemon' / 'options-processing.c',
)

# Everything the loader needs, including the daemon-side symbols it touches.
# dinit-check links control.c's *client* half plus stubs for the daemon half;
# it never includes the daemon-side control.c.
check_src = files(
  src / 'tools' / 'dinit-check.c',
  src / 'tools' / 'dinit-check-stubs.c',
) + client_src + core_src + env_src + service_src + files(
  src / 'daemon' / 'options-processing.c',
)

monitor_src = files(
  src / 'tools' / 'dinit-monitor.c',
) + client_src + core_src + env_src + files(
  src / 'service' / 'baseproc-sys.c',
)

shutdown_src = files(
  src / 'daemon' / 'shutdown.c',
  src / 'daemon' / 'subproc-buffer.c',
) + client_io_src + core_src + files(
  src / 'service' / 'baseproc-sys.c',
)

# The unit tests reuse the dinit-check object set (it already links the daemon
# side through dinit-check-stubs.c) with the dinit-check main dropped and a test
# main swapped in.
test_base = files(
  src / 'tools' / 'dinit-check-stubs.c',
) + client_src + core_src + env_src + service_src + files(
  src / 'daemon' / 'options-processing.c',
)

# Event-loop-free variant, for the suites that drive a fake loop (test-loop.c).
test_base_noloop = files(
  src / 'tools' / 'dinit-check-stubs.c',
) + client_src + core_base + env_src + service_src + files(
  src / 'daemon' / 'options-processing.c',
)

# ---------------------------------------------------------------------------
# Programs
# ---------------------------------------------------------------------------
dinit_exe = executable('dinit', daemon_src, include_directories : inc,
  dependencies : cap_dep, install : true, install_dir : get_option('bindir'))
# dinitctl links the service sources (proc-service.c among them), which call into libcap
# when capabilities are enabled; without the dependency the link fails with undefined
# references to cap_free/cap_setuid/cap_iab_set_proc/...
dinitctl_exe = executable('dinitctl', ctl_src, include_directories : inc,
  dependencies : cap_dep, install : true)
dinit_check_exe = executable('dinit-check', check_src, include_directories : inc,
  dependencies : cap_dep, install : true)
dinit_monitor_exe = executable('dinit-monitor', monitor_src, include_directories : inc,
  install : true)
shutdown_exe = executable('shutdown', shutdown_src, include_directories : inc,
  install : true, install_dir : get_option('sbindir'))

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if get_option('tests')
  # The two absolute paths baked into the daemon must match the install layout above.
  test('install-path-tests', find_program('bash'),
    args : [files('tests/install-path-tests.sh')],
    env : [
      'DINIT_BIN=' + dinit_exe.full_path(),
      'EXPECTED_BINDIR=' + install_bindir,
      'EXPECTED_SBINDIR=' + install_sbindir,
    ])

  test_exes = {
    'load-tests' : [test_base, files('tests/unit/load-tests.c')],
    'settings-tests' : [test_base, files('tests/unit/settings-tests.c')],
    'state-tests' : [test_base, files('tests/unit/state-tests.c')],
    'envtests' : [test_base, files('tests/unit/envtests.c')],
    'iostreamtests' : [test_base, files('tests/unit/iostreamtests.c')],
    'timer-heap-tests' : [test_base, files('tests/unit/timer-heap-tests.c')],
    'event-loop-tests' : [test_base, files('tests/unit/event-loop-tests.c')],
    'system-timer-tests' : [test_base, files('tests/unit/system-timer-tests.c')],
    'subproc-buffer-tests' : [test_base, files('tests/unit/subproc-buffer-tests.c', 'src/daemon/subproc-buffer.c')],
    'proctests' : [test_base_noloop,
                   files('tests/unit/proctests.c', 'tests/unit/test-loop.c')],
    'cptests' : [test_base_noloop,
                 files('tests/unit/cptests.c', 'tests/unit/test-loop.c', 'src/control/control.c')],
    'client-io-tests' : [test_base, files('tests/unit/client-io-tests.c')],
    'cgroup-path-tests' : [test_base, files('tests/unit/cgroup-path-tests.c')],
    'client-loadmech-tests' : [test_base, files('tests/unit/client-loadmech-tests.c')],
  }

  test_programs = {}
  foreach name, parts : test_exes
    exe = executable(name, parts, include_directories : inc,
      dependencies : cap_dep, install : false,
      # Non-PIE so that the arm-point addresses printed by the allocation-failure
      # shim can be fed straight to addr2line.
      link_args : ['-no-pie'])
    test(name, exe, timeout : 300)
    test_programs += {name : exe}
  endforeach

  # Allocation-failure injection: a preload shim fails the Nth allocation from an
  # arm point, and oom-tests runs the load/reload/unload/dependency sequence with
  # every arm point in turn. Skips (77) when the shim is not preloaded.
  failalloc_lib = shared_library('failalloc', files('tests/unit/failalloc.c'),
    install : false)
  oom_exe = executable('oom-tests', test_base, files('tests/unit/oom-tests.c'),
    include_directories : inc, dependencies : cap_dep, install : false,
    link_args : ['-no-pie'])
  test('oom-tests', oom_exe, timeout : 300,
    env : ['LD_PRELOAD=' + failalloc_lib.full_path(), 'FAILALLOC_EXPECTED=1'])
  # The same shim over a sequence that really walks the process state machine (start,
  # exec, stop, reap), which oom-tests does not reach.
  test('oom-proctests', test_programs['proctests'], args : ['--oom'], timeout : 300,
    env : ['LD_PRELOAD=' + failalloc_lib.full_path(), 'FAILALLOC_EXPECTED=1'])
  # The gentle-stop reply snapshots the dependents; a failed snapshot must not be reported as
  # "no dependents", which would stop a service that active services still hold (issue #23).
  test('oom-cptests', test_programs['cptests'], timeout : 300,
    env : ['LD_PRELOAD=' + failalloc_lib.full_path(), 'FAILALLOC_EXPECTED=1'])
  # Allocation failure while building an environment: env_map_init() cannot report failure, so
  # the name index can be missing entirely (issue #2), and an insertion that fails after the
  # entry is already in env_list would leave a map whose list and index disagree (issue #4).
  env_oom_exe = executable('env-oom-tests', test_base, files('tests/unit/env-oom-tests.c'),
    include_directories : inc, dependencies : cap_dep, install : false,
    link_args : ['-no-pie'])
  test('env-oom-tests', env_oom_exe, timeout : 120,
    env : ['LD_PRELOAD=' + failalloc_lib.full_path(), 'FAILALLOC_EXPECTED=1'])

  # The reference build is optional: it enables the side-by-side comparisons. Tests that do
  # not need it used to sit inside this `if` as well, so a build without -Dreference_bindir
  # registered 16 tests where a configured build registers 25, and still reported "all passed"
  # (seen on Chimera, which has no reference build at all). Only the comparisons are gated now.
  ref_bindir = get_option('reference_bindir')

  # Console status lines, compared byte for byte against a reference build.
  #   meson configure -Dreference_bindir=/path/to/upstream/src
  if ref_bindir != ''
    test('console-tests', find_program('bash'),
      args : [files('tests/console-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 300)

  endif

  # dinit-monitor: CLI text/exit status plus the notification command sequence for
  # service and environment events. Same side-by-side comparison.
  if ref_bindir != ''
    test('monitor-tests', find_program('bash'),
      args : [files('tests/monitor-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinitctl_exe, dinit_monitor_exe],
      timeout : 300)
  endif

  # dinitctl enable/disable: the waits-for.d symlink plus the control-protocol dependency
  # update of the running daemon, including "name@arg". Kept out of console-tests because it
  # asserts behaviour (did the enabled service start?) rather than console text. The reference
  # half (DINIT_REF) is optional here: the script skips it when the variable is empty.
  test('dinitctl-enable-tests', find_program('bash'),
      args : [files('tests/dinitctl-enable-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 300)

    # prepared-by vs smooth-recovery: the combination is legal (upstream documents the
    # interaction) but silently skips the re-preparation, so dinit-check warns about it. The
    # daemon must keep accepting the configuration.
    test('prepared-by-check-tests', find_program('bash'),
      args : [files('tests/prepared-by-check-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinit_check_exe],
      timeout : 120)

    # Environment-file read failures. A failed read can only be produced with an LD_PRELOAD
    # shim (an ordinary file either reads cleanly or fails before returning any byte), so the
    # case builds tests/read-inject.c itself and skips when no C compiler is available.
    test('env-file-tests', find_program('bash'),
      args : [files('tests/env-file-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe, dinit_check_exe],
      timeout : 300)

    # In-place reload of dependencies: changing the kind of an edge replaces it, and a reload
    # that would close a cycle is refused before it commits anything.
    test('reload-dep-tests', find_program('bash'),
      args : [files('tests/reload-dep-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 120)

    # Runtime behaviour that only exists while dinit is running as an ordinary user process:
    # the activation-socket environment a service inherits, ready-notification (pipe channel and
    # start-timeout), stop-timeout, the restart policy, and the refusal path for a cgroup that
    # does not exist. The reference half stays optional: DINIT_REF empty means "port only".
    test('runtime-tests', find_program('bash'),
      args : [files('tests/runtime-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 600)

    # run-in-cgroup: one meaning for the configured value. A ".." component is refused when the
    # description is read (rather than accepted at entry and skipped by the cgroup-wide kill),
    # and a running service may not have the setting reloaded under it. Neither case enters a
    # cgroup, so the test runs on hosts without a usable cgroup hierarchy.
    test('cgroup-config-tests', find_program('bash'),
      args : [files('tests/cgroup-config-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe, dinit_check_exe],
      timeout : 120)

    # What an empty value means, per setting: the four time settings are read as 0 like
    # upstream (the port used to refuse them), an empty dependency directory means "no
    # directory" (upstream reads every sibling as a dependency and then reports a cycle against
    # itself), and an empty run-in-cgroup is refused by both halves.
    test('empty-value-tests', find_program('bash'),
      args : [files('tests/empty-value-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe, dinit_check_exe],
      timeout : 120)

    # chain-to is loaded and checked, where upstream's checker drops it (its record ignores the
    # argument, so the finalise() check is dead code and "No problems found" is printed for a
    # target that does not exist). Both the checker and the daemon-side chain are pinned here.
    test('check-chain-tests', find_program('bash'),
      args : [files('tests/check-chain-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe, dinit_check_exe],
      # The long-chain/long-ring/wide-queue fixtures are thousands of small files, and the cost of
      # the suite is dominated by creating and opening them (3000 files: ~0.2s of CPU, ~8s of wall
      # time on a container filesystem). 120s was already tight before the wide-queue case.
      timeout : 300)

    # The analyser baseline gate's own behaviour: a second diagnostic in a file/category pair the
    # baseline already accepts has to fail the check. The gate compares counts for exactly that
    # reason, and until this test existed nothing ever fed it a log to prove it does - the gate
    # itself was the thing that could regress silently.
    test('analyzer-gate-tests', find_program('bash'),
      args : [files('tests/analyzer-gate-tests.sh')],
      timeout : 60)

    # A parameterised instance keeps a placeholder named after its full name; loading it again
    # must adopt that placeholder instead of adding a second record with the same name.
    test('param-absorb-tests', find_program('bash'),
      args : [files('tests/param-absorb-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 120)

    # Loading a service that reads another service's output: the target must really produce a
    # pipe, only one consumer may read it, and a consumer loaded before its producer keeps a
    # placeholder record that the producer adopts later.
    test('consumer-tests', find_program('bash'),
      args : [files('tests/consumer-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 120)

    # A child that exits immediately must still be seen to exit. The port forks and then
    # registers a watcher (dasynq does both in one operation), so the window is real; 70 real
    # fork/exec cycles have to report their status and not hang.
    test('instant-exit-tests', find_program('bash'),
      args : [files('tests/instant-exit-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe],
      timeout : 300)

    # Service description lookup (a "<name>.d" directory must not shadow "<name>") and the
    # classification of a failed dependency load (a load error, not a description error).
    test('service-lookup-tests', find_program('bash'),
      args : [files('tests/service-lookup-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
      },
      depends : [dinit_exe, dinitctl_exe],
      timeout : 300)

  # dinitctl client-side parsing of FAILEDSTART status info and protocol-too-old diagnostics:
  # drives the real dinitctl against a scripted control socket (no daemon needed).
  test('dinitctl-event-tests', find_program('python3'),
    args : [files('tests/dinitctl-event-tests.py'),
            '--candidate', dinitctl_exe.full_path()],
    depends : [dinitctl_exe],
    timeout : 120)

  # Orphans of a double-forking service: dinit is a subreaper, so the grandchild reparents to it
  # with no watcher registered; the reap loop must take it anyway, or it stays a zombie for the
  # life of the daemon. Drives the real daemon and reads /proc to tell "reaped" from "not looked
  # at"; skips when /proc/<pid>/task/<pid>/children is unavailable.
  test('orphan-reap-tests', find_program('bash'),
    args : [files('tests/orphan-reap-tests.sh')],
    env : {
      'DINIT_NEW' : meson.current_build_dir(),
    },
    depends : [dinit_exe, dinitctl_exe],
    timeout : 300)

  # dinit-check: offline and --online differential cases. Needs a daemon per
  # implementation, so it starts its own throwaway instances.
  if ref_bindir != ''
    test('check-tests', find_program('bash'),
      args : [files('tests/check-online-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinit_check_exe],
      timeout : 300)

    # Every setting in all_settings[] crossed with a corpus of edge-case values, both
    # dinit-check binaries run on the same file, verdicts (exit status) compared and
    # message text compared. Differences must be listed with a reason in
    # tests/diff/known-divergences.txt.
    test('settings-matrix', find_program('python3'),
      args : [files('tests/diff/settings-matrix.py'),
              '--reference', ref_bindir / 'dinit-check',
              '--candidate', dinit_check_exe.full_path()],
      depends : [dinit_check_exe],
      timeout : 300)

    # PID 1 on a real kernel: QEMU boots the binary as rdinit and the serial
    # transcript is diffed against the reference build. Needs the sysroot from
    # tests/qemu/setup-qemu.sh; the script exits 77 (skip) when it is absent.
    test('qemu-pid1-tests', find_program('bash'),
      args : [files('tests/qemu-pid1-tests.sh')],
      env : {
        'DINIT_NEW' : meson.current_build_dir(),
        'DINIT_REF' : ref_bindir,
      },
      depends : [dinit_exe, dinitctl_exe],
      is_parallel : false,
      timeout : 900)
  endif

  # Long-run / race probes: 500 start-stop cycles, hundreds of automatic restarts,
  # start cancelled mid-flight, and readiness-notification vs. SIGCHLD ordering.
  # Samples the daemon's own fd count and VmRSS; a leak shows up as a trend, not a
  # single reading. Tagged 'long' because it takes a few minutes; skip it with
  #   meson test -C build --no-suite long
  #   meson test -C build --no-suite long --exclude qemu-pid1-tests --print-errorlogs
  test('longrun-tests', find_program('bash'),
    args : [files('tests/longrun-tests.sh')],
    env : {
      'DINIT_NEW' : meson.current_build_dir(),
    },
    depends : [dinit_exe, dinitctl_exe],
    suite : 'long',
    is_parallel : false,
    timeout : 1200)
endif

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
# Only dinit itself, dinitctl, dinit-check, dinit-monitor and shutdown are
# installed (see the executables above). No doc/manpages are shipped with the
# port yet, so there is nothing else to install.