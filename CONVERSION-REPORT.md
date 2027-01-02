# dinit → C23 / Linux-only 移植报告

本报告描述当前仓库的真实状态：代码、构建方式、与上游 C++ 版本的一致性验证方法、已验证范围，
以及尚未完成的工作。上一版报告对完成度的描述偏乐观，本版按实测结果重写。

## 1. 移植范围

上游为 dinit（C++，init/服务管理器，依赖 C++ 事件循环库 dasynq）。本仓库为 C23、仅 Linux 的移植：

| 目标 | 状态 |
|------|------|
| 语言：C23 优先，C18 可编译 | 代码按 C23 书写；`src/core/dinit-compat.h` 提供完整 C18 兼容层（`nullptr`/`nullptr_t`/`static_assert`/`alignas`/`alignof`/`thread_local`/`constexpr`/`bool`/`nodiscard`/`maybe_unused`/`fallthrough`/`deprecated_msg`）。Meson 的 `c_std` 默认 `c18`，`-Dc_std=c23` 切到真 C23 |
| 平台：仅 Linux（永久，构建期拒绝其它目标，见 7.9） | 事件循环直接使用 `epoll` + `timerfd` + `signalfd`，不再有 dasynq；非 Linux 主机在 `meson.build` 与 `mconfig.h` 两处被硬拒绝 |
| 外部依赖：无 | `ldd dinit` 只有 `libc.so.6`，不再依赖 `libstdc++`/`libgcc_s` |

规模：22 个 `.c` + 27 个 `.h`，共 26,850 行（按 `core`/`env`/`service`/`control`/`daemon`/`tools` 六个功能目录组织）（不含 `tests/`：另有 4 个差分脚本组、6 个 C 单测程序、1 个 console 输出对比脚本）。

产物（默认特性构建）：

| 二进制 | glibc 动态 | musl 静态（仅本机 cross 构建；Chimera 的 musl 只有动态） | glibc + capabilities |
|--------|-----------|-----------|-----------------------|
| `dinit` | 241,056 | 289,872 | 265,440 |
| `dinit-check` | 214,432 | 262,904 | — |
| `dinitctl` | 108,608 | 157,800 | — |
| `dinit-monitor` | 54,032 | 97,032 | — |
| `shutdown` | 46,544 | 86,608 | — |

## 2. 构建

构建系统只有 **Meson** 一套（早先用于逐文件对照的 Makefile 已移除，避免两处源文件列表
长期不同步）。源码按功能分成 `core` / `env` / `service` / `control` / `daemon` / `tools`
六个目录，头文件与实现同目录，见 §2.1 与 `src/README.md`。

### 2.0 Meson 构建（首选）

```bash
meson setup build            # -> build/{dinit,dinitctl,dinit-check,dinit-monitor,shutdown}
meson compile -C build
meson test  -C build         # 六套单测（1,938 项断言）+ 控制台对比

# musl 静态（cross file 自带 -static，sanity check 也静态，见下）
PATH=/path/to/musl/bin:$PATH meson setup build-musl --cross-file meson-musl.ini
PATH=/path/to/musl/bin:$PATH meson compile -C build-musl
meson test -C build-musl

# capabilities（sysroot 形式的 libcap）
meson setup build-cap -Dcapabilities=enabled -Dcap_root=/opt/cap
meson compile -C build-cap

# 三套一次跑完
./scripts/build-meson.sh
```

要点：

- **选项即开关**：`-Dcgroups`、`-Dcapabilities=auto|enabled|disabled`、`-Dcap_root`、
  `-Dioprio`、`-Doom_score_adjust`、`-Dutmp`、`-Dinitgroups`、`-Dstatic_link`、
  `-Dtests`、`-Dreference_bindir=<上游 src 目录>`（设置后 `console-tests` 自动注册）。
  构建目录的选项自描述，不存在"上一次带别的 `-D` 留下的对象"这类隐式状态。
- **capabilities 默认 `auto`**：探测到 `<sys/capability.h>` 和 `-lcap` 才打开，裸
  `meson setup build` 在缺 libcap 的机器上不会失败；`enabled` 时才硬性要求，探测不到直接报错。
  `meson-cap` 变体的 `dinit --version` feature 列表与上游逐位一致。
- **C 标准走 `c_std=c18` + `-include core/dinit-compat.h`**：兼容层在 `DINIT_C23` 下自动
  退化，gcc 13+ 传 `-Dc_std=c23` 即可切到真 C23。
- **musl 用 cross file 而不是 `CFLAGS=-static`（仅限本机实验室；Chimera 的 musl 只有动态链接）**：
  musl 的动态加载器不在系统路径上，
  meson 的 sanity check 若动态链接会以 `ENOENT` 失败（内核找不到解释器，报错信息指向
  的是二进制路径，很有误导性）。`meson-musl.ini` 在 `[built-in options]` 里同时给
  `c_args`/`c_link_args` 加 `-static`，sanity check 一并静态，问题消失。
- **默认 `buildtype=debugoptimized`**（`-O2 -g`），发布用 `--buildtype=release`
  （`dinit` ≈ 240 KB，静态 musl ≈ 290 KB）。

### 2.1 源码组织

按功能分层，一个目录 = 一个功能面，头文件跟着实现走，没有 `includes/` 汇总目录：

| 目录 | 内容 | 依赖 |
|------|------|------|
| `src/core/` | 事件循环、异步 iostream、日志、信号表、`ha_string`/分词、`cpbuffer`、`dinit-ll`、C18 兼容层 | 无 |
| `src/env/` | `env_map`、`env-file` 解析、`$VAR`/`${VAR:-x}`/`$/` 替换 | core |
| `src/service/` | 服务记录与状态机、进程服务、`baseproc-sys`、cgroup 探测、服务描述加载器、设置表 | core, env |
| `src/control/` | 控制协议：`control.c`（daemon 侧）、`dinit-client.c`（客户端侧）、命令/数据类型头 | service |
| `src/daemon/` | `dinit-main`/`dinit`/`shutdown`、命令行解析、utmp | 全部 |
| `src/tools/` | `dinitctl`、`dinit-check`（含 stubs）、`dinit-monitor` | 不碰 `control/control.c` |

`#include` 一律带层前缀（`"service/service.h"`），`meson.build` 里只有一条
`include_directories('src')`。可执行文件的目标划分直接反映依赖方向：

- `dinit` = daemon + control(server) + service + core + env
- `dinitctl` = tools/dinitctl.c + control(dinit-client) + core(不含 event-loop) + env + settings + baseproc-sys
- `dinit-check` = tools/dinit-check.c + stubs + dinit-client + core + env + service
- `dinit-monitor` = tools/dinit-monitor.c + core + env + baseproc-sys
- `shutdown` = daemon/shutdown.c + core + baseproc-sys

单元测试复用 `dinit-check` 的链接集合（去掉它的 `main`，换成测试的 `main`），
`cptests` 另外单独编一份 `control/control.c`（它测的是 daemon 侧协议解析）。

要点（Meson 下同样成立）：

- **对象按构建目录隔离**：`meson-glibc` / `meson-musl` / `meson-cap` 各自一套，互不污染。
- **头依赖自动跟踪**：ninja 的 depfile 由 Meson 生成，改 `service.h` 只重编真正依赖它的文件。
- **capabilities 自动探测**：`-Dcapabilities=auto`（默认）在缺 libcap 的机器上不会失败；
  `enabled` 时硬性要求，探测不到直接报错。
- 当前在 `-Wall -Wextra`（`warning_level=2`）下零告警（gcc 11；glibc / musl / capabilities 三套）。
- 本机只有 gcc 11（没有 `-std=c23`），实际落在 `c18`；真 C23 路径需 gcc-13+ 复核。

### 2.2 三种构建变体的测试矩阵

| 变体 | igr（上游集成测试） | 六套单测 | 差分 vs 上游 | 控制台对比 |
|------|--------------------|----------|--------------|-----------|
| glibc（默认） | 27/27 | 1,938 | 40/40 | 4/4 |
| musl 静态（本机 cross 构建，非 Chimera 形态） | 27/27 | 1,938 | 40/40 | 4/4 |
| glibc + capabilities | 27/27 | 1,938 | 见 3.6 | — |

表中每一行都是 Meson 构建产物的实测结果。

### 2.3 目标 libc

产物只依赖 libc，且只用了 POSIX + epoll/timerfd/signalfd 这组 Linux 系统调用，
因此可以同时构建成 glibc 动态版和 musl 静态版。两种变体的行为差分见 7.2。

## 3. 与上游的行为一致性验证

验证手段不是"看起来能跑"，而是**双实现差分**：同一份 service 目录、同一串 `dinitctl` 命令，
分别对上游 C++ `dinit` 与本移植 `dinit` 执行，输出归一化后逐字节 diff。

- 上游参考：`ref/dinit-master`（已 `./configure && make`），capabilities 对照另建 `ref/dinit-cap`
  （`./configure --enable-capabilities CPPFLAGS_LIBCAP=… LDFLAGS_LIBCAP='-lcap'`）
- 差分用例：仓库内 `tests/{run,run2,run3,run4}.sh`，共 **40 个用例**；三组两两对比全部 PASS
- 控制台状态行与主日志：`tests/console-tests.sh` 四个场景（`ok`/`fail`/`depfail`/`logfile`），
  console 与 `-l` 日志文件双通道逐字节一致
- 单元测试（合计 1,938 项断言）：`tests/unit/load-tests.c`（155 项）、`state-tests.c`（621 项）、
  `proctests.c`（837 项）、`cptests.c`（241 项）、`envtests.c`（17 项）、`iostreamtests.c`（67 项）
- 套件自述见 `tests/README.md`，可用 `DINIT_REF` / `DINIT_NEW` 指向任意两份构建
- 归一化：地址、pid、时间戳、时长、`pipe:[N]` 等易变字段
- 内存安全检查：差分用例与单元测试都在 `-fsanitize=address` 构建下重跑，**无 ASan 报告**

覆盖的行为：

| 组 | 用例 |
|----|------|
| 生命周期 | `process`/`bgprocess`/`scripted`/`internal`/`triggered` 的 start/stop/restart/状态查询 |
| 失败与超时 | exec 失败、`stop-timeout` 到点强杀、`restart` 策略、`restart-delay`、`restart-limit-count` |
| 依赖 | 链式依赖、`depends-on`、`waits-for`、`after` 排序、`add-dep`/`rm-dep`、triggered 触发链 |
| 控制协议 | `status`（含 `--verbose`）、`list`、`is-started`、`pin`/`unpin`、`reload`（含描述文件变更）、`unload`、`signal`、`shutdown` |
| 日志 | `log-type=buffer` + `catlog`（含 `--clear`）、`log-type=file` + `logfile` |
| 环境 | `setenv`/`unsetenv`、service 环境变量、`env-file` |
| 变量替换 | `$VAR` / `${VAR}` / `${VAR:-x}` / `${VAR:+x}` / `$/` 分词 / `$$` 转义 / `$/{VAR}`、`env-file` 参与替换、非法替换在加载期报错 |
| 其它 | `socket-listen`（fd 3 与 `ls /proc/self/fd` 一致）、`rlimit-nofile`/`nice`/`run-as`、`dinit-check` 解析与错误文案、`dinit-check` 依赖环、`dinitctl -o`（offline）、`dinit-monitor`、`signal --list` |

### 3.1 上游官方集成测试套件（igr-tests）

最硬的验收标准是上游自带的集成测试。全部 **30** 个用例（不是"含 `sd/` 的那批"）现在全部通过：

```bash
# 在上游树里编译 runner（只需要它的 igr-runner，被测二进制指向本移植版）
cd <upstream>/build && make && cd ../src/igr-tests && make igr-runner
IGR_OUTPUT_BASE=/tmp/igr-out DINIT_BINDIR=/path/to/dinit-c23/build/glibc ./igr-runner
# ---- Passed: 30  Failed: 0
```

> 更早的版本这里写的是"27 个全部通过"，口径是"含 `sd/` 目录的用例"。第 46 轮把 runner 原样跑全，
> 才发现被那句话排除掉的三条**都是失败的**（`dep-not-found`、`cycles`、`svc-arg-enable`），
> 对应两个真缺陷（第 189 条）。"通过 27 条"是因为先按目录结构筛掉了三条，不是三条被别的用例覆盖。

覆盖：`basic`、`environ`、`environ2`、`ps-environ`、`chain-to`、`force-stop`、`restart`、
`check-basic`、`check-cycle`、`check-cycle2`、`check-lint`、`check-consumer-of`、`reload1`、`reload2`、
`no-command-error`、`add-rm-dep`、`var-subst`、`svc-start-fail`、`dep-not-found`、`pseudo-cycle`、
`before-after`、`before-after2`、`log-via-pipe`、`catlog`、`offline-enable`、`xdg-config`、`cycles`、
`svc-arg`、`svc-arg-consumer`、`svc-arg-enable`。

其中 `check-*` 五个用例的输出与上游 `expected.txt` **逐字节一致**（包含错误文案、行号、lint 措辞、
依赖环的 `-> (via 'before')` 标注、结尾结论行）。

另外上游 `src/tests/tests.cc`（47 个用例）已按白盒方式移植为 `tests/unit/state-tests.c`
（直接操作 `service_record` / `service_set`，用替身服务类型），**47 用例 621 项断言全绿**。


### 3.2 上游进程服务单元测试（proctests）

上游 `src/tests/proctests.cc`（3,875 行 / 61 个用例）是对 process / bgprocess / scripted 三类
服务状态机最细的测试，需要伪造整个系统层（fork、kill、pipe、waitid、pid 文件、事件循环时钟）。
本移植把它逐用例搬成 `tests/unit/proctests.c`，配合 `tests/unit/test-loop.c`（假事件循环 +
fd/child/timer 事件注入），**61 个用例、837 项断言全部通过**，并在 `-fsanitize=address` 下重跑无报错：

```bash
meson compile -C meson-glibc proctests && ./meson-glibc/proctests
# 837 checks, 0 failures
```

为了让伪造层能命中真实代码路径，`bp_sys_t` 函数表补上了 `fork`、`pipe2`，测试侧再接上
`read`/`close`/`open`/`waitid`（对应上游 `bp_sys::supply_read_data` / `supply_file_content`）。
exec 成功/失败、stop 命令完成、daemon 退出都是通过"给真实 fd 送事件"或"给管道喂 `run_proc_err`
再送事件"复现的，不是直接调内部函数改状态。

这批测试挖出的移植缺陷（不是测试写错，是产品代码错）：

| # | 缺陷 | 后果 |
|---|------|------|
| 1 | `base_process_service_timer_expired` 不区分服务类型，stop 超时只杀主进程 | 带 `stop-command` 的服务超时后 stop 子进程永远不会被 SIGKILL，服务永久卡在 STOPPING |
| 2 | `process_service_start_stop_process` 只注册了 fd watcher，没注册 stop 子进程的 child watcher | stop 命令退出事件丢失，停止流程停在 STOPPING |
| 3 | `stop_status_pipe_event` 误把 `base.child_status_listener` 注销、并置错 `reserved_child_watch` 字段 | 关掉 stop 管道会连带影响主进程的 exec 状态监视 |
| 4 | smooth-recovery 期间的 start 超时没有走 `hard_failure()` 分支 | 恢复过程中启动失败被当成普通启动失败，进程退出后状态机走错分支 |
| 5 | bgproc 停止时若启动器干净退出，不去读 pid 文件接管 daemon | daemon 还在跑却被判定为已停止（资源泄漏） |

### 3.3 其余上游单测（loadtests 补全 / envtests / iostreamtests）

上游 `src/tests` 下剩余的三份单测也已完成对接：

| 上游 | 本移植 | 结果 |
|------|--------|------|
| `loadtests.cc`（15 个用例） | `tests/unit/load-tests.c` | 140 项断言全绿（本轮补齐了 7 个此前缺失的用例） |
| `envtests.cc`（2 个用例） | `tests/unit/envtests.c` | 17 项断言全绿 |
| `iostreamtests.cc`（7 个用例） | `tests/unit/iostreamtests.c` | 67 项断言全绿 |

本轮补进 `load-tests.c` 的用例：`test_env_subst3` 的 `$/` 与 `$$` 组合、`test_newline`（多行续行）、
`test_newline_err`（续行打到注释行 / 文件末尾时的报错行号）、`test_newline2`（反斜杠奇偶与字面反斜杠）、
`test_settings` 的 rlimit 软/硬边界（`60:`、`-:-`）、`test_subst_errs`（孤立的 `$`）、
`test_path_env_subst`（`$1` / `${1}` 与自定义变量在路径型设置里的替换）、
`test_dir_env_subst`（`waits-for.d` 指向的目录被展开）。

`envtests` 与 `iostreamtests` 在上游依赖 `bp_sys` 伪造层（`allocfd` / `extract_written_data` /
`supply_file_content`）；这里改用真实 pipe 产生同样的读写时序，因此不需要伪造层，测的仍是同一份
`dinit-env.c` / `dinit-iostream.c`。

这批测试挖出的移植缺陷（详见下一节的 23–28 条）：`stop-command` 在首次加载时被丢弃、
`waits-for.d`/`depends-on.d`/`depends-ms.d` 完全未实现、文件最后一行没有换行符时被静默丢弃、
行继续的拼接方式与上游不同、`import_parent_var` 不覆盖本对象已设的值、空行返回 `NULL` 指针。

### 3.4 控制协议单元测试（cptests）

上游 `src/tests/cptests/cptests.cc`（1,352 行 / 21 个用例）是最难移植的一份：它通过 `bp_sys::allocfd()`
伪造 fd，再用 `supply_read_data` / `extract_written_data` 直接驱动 `control_conn_t`。本移植改用
**真实的 `AF_UNIX` socketpair**：daemon 侧交给 `control_conn_create()`，测试侧直接 `read`/`write`；
事件投递调用 `control_conn_data_ready()` 后循环 `control_conn_send_data()` 直到 `outbuf` 排空。
这比伪造层更接近真实路径（真实的 `recv`/`send` 边界、部分写、`POLLIN` 语义），代价是不再能注入
"读到半个包"这种极端时序。

| 上游 | 本移植 | 结果 |
|------|--------|------|
| `cptests/cptests.cc`（21 个用例） | `tests/unit/cptests.c` | 241 项断言全绿 |

覆盖内容：协议版本协商、`LISTSERVICES`、`FINDSERVICE`、`LOADSERVICE`、启停与固定状态、温和停止、
`QUERYSERVICENAME`、`UNLOAD`、依赖增删、`ENABLESERVICE`、重启、`WAKE`、服务状态查询（v5 与原包两种）、
发信号、单连接双命令、关闭句柄、非法命令、`ENVEVENT` 监听推送。

这批测试挖出的缺陷（详见下一节的 29–35 条）：控制事件包只发新版不补发旧版、非法命令被当作信息包挂起、
`ENVEVENT` 监听器容器转换指针算错导致段错误、`ENVEVENT` 长度字节算错、`load-options = export-passwd-vars`
的应用顺序反了。


### 3.5 服务描述设置项的一致性

差分用例只能覆盖"被写到用例里的设置"。为了避免"上游认识、我们不认识"的静默缺口，另外做了一次
**设置名集合比对**：把上游 `src/includes/dinit-settings.h` 里的全部字面量与移植版解析器里的分支
逐一对照，找出 17 个缺失项并逐条补齐（详见下一节第 38–41 条）。

补齐后，用同一批服务描述分别喂给上游 `dinit-check` 与本移植 `dinit-check`，输出一致：

| 设置 | 示例 | 结果 |
|------|------|------|
| `logfile-permissions` / `-uid` / `-gid` | `0640` / `0` / `0` | 一致；运行时日志文件权限实测 640 |
| `log-buffer-size` | `2048` | 一致 |
| `failure-conditions` | `process-stops` | 一致 |
| `restart = on-failure` | — | 一致（`failure` 保留为旧别名） |
| `termsignal`（已废弃拼写） | `TERM` | 一致 |
| `ready-notification = pipefd:N` / `pipevar:VAR` | — | 一致（`-fd` / `-var` 已删除，见末节"语言层对齐"） |
| `prepared-by` | — | 一致，生成 `DT_PREPARED_BY` 依赖 |
| `ioprio` | `best-effort:4` | 一致；运行时 `ionice -p` 实测 `best-effort:4` |
| `oom-score-adj` | `100` | 一致；运行时 `/proc/<pid>/oom_score_adj` 实测 `100` |
| `run-in-cgroup` | 路径 | 与上游同路径（本机无写权限，未做运行时验证） |
| `capabilities` / `securebits` | `cap_net_bind_service,cap_chown` / `keep-caps noroot` | 一致；解析、非法值报错、失败阶段见 3.6 |

### 3.6 capabilities 分支的对照验证

这是唯一需要外部库的分支，之前从未编译过。本轮把 Debian bookworm 的 `libcap 2.66` 解包成 sysroot
（`/tmp/caproot2`，无需 root），用同一份 libcap 同时构建上游与本移植，逐场景对照：

| 服务描述 | 上游（capabilities 版） | 本移植 | 一致 |
|----------|------------------------|--------|------|
| `capabilities = cap_net_bind_service` | 启动失败 `setting capabilities: Operation not permitted` | 同 | 是 |
| `capabilities = cap_net_bind_service,cap_chown` | 同上（逗号分隔是 libcap 语法） | 同 | 是 |
| `capabilities = CAP_NET_BIND_SERVICE CAP_CHOWN` | `invalid capabilities: …`（大写+空格非法） | 同 | 是 |
| `securebits = bogus-bit` | `unknown securebits flag: bogus-bit` | 同 | 是 |
| 未启用 capabilities 时写 `capabilities` | `unknown setting`（设置表里没有该项） | 同 | 是 |
| `--version` feature 列表顺序 | `cgroups utmp supplemental-groups capabilities io-priority oom-score-adjust` | 同 | 是 |

非 root 环境无法真正"授予"能力，因此成功路径（升权后子进程 `CapInh` 生效）无法在本机验证，
这里验证的是解析、错误文案、失败阶段与上游完全对齐。


### 3.7 dinit-monitor 的差分验证

`tests/monitor-tests.sh`（20 个用例，`meson test` 已注册为 `monitor-tests`）：每个用例让上游与
本移植各自起一份 daemon（同一套服务描述、各自的 socket），monitor 逐个跑，比对
**合并后的 stdout/stderr 字节**、**通知命令实际被调用的序列（写进日志文件）**、**退出码**。

| 组 | 用例 | 覆盖点 |
|----|------|--------|
| CLI（11） | `help`、`noargs`、`version`、`noservice`、`nocmd`、`onecmd`、`onecmd2`、`nopath`、`strarg`、`strarg2`、`badsocket` | 帮助文本逐字、`command must specified`（上游原文就少一个 `be`）、`specify at least one service name`、缺参数提示、`--version` 文案、连接失败 `connecting to socket <path>: <err>` |
| 运行时（9） | `basic`、`failed`、`initial`、`exit_after`、`strings`、`subst`、`env`、`cmd_fail`、`conn_closed` | started/stopped、failed-start、`-i` 初始状态（含 STOPPED 也发一次）、`-e` 首个命令后退出、`--str-*` 自定义文本、`%n/%s/%v` 替换与引号剥离、`-E` 的 set/unset 事件、命令非零退出的 `terminated with exit status 1`、daemon 关闭后的 `connection closed by server` + 退出码 1 |

刻意**不比对**的一处：命令里的未知格式符（`%x`）。上游 `issue_command()` 的 else 分支写的是
`cmd_part_str.append(1, cmd_part_str[i])`，而本意是 `cmd_part.str[i]`——真正读的是即将追加的
`std::string` 的越界字节，结果随堆内容变化（实测同一命令可得到 `%t`、`%p`、`%%` 等）。
这是上游的未定义行为，没有稳定结果可对齐；本移植按文档语义"原样输出"，用例里对此有注释。

### 3.8 系统模式（PID 1）与 `--console` 交互菜单

`tests/pid1-tests.sh`（12 个用例）在 `unshare -Urpfm` 造的 user+PID+mount namespace 里让两侧
各自作为 PID 1 运行：namespace init 是一个 wrapper，先把一个"记录型 stub" bind mount 到
`/usr/sbin/shutdown`（宿主上 `/sbin/shutdown` 指向 systemctl，必须遮蔽），再 `exec dinit`。
于是"重启/关机"变成一行 `SHUTDOWN-CALLED: <args>`，同时 stub 自己把参数写进 `CALL_LOG`
（exec 之后 stdout 可能丢，文件记录才可靠）。宿主侧通过控制 socket 与信号驱动。
菜单用例由 `tests/pid1-pty.py` 驱动：dinit 的 stdin/stdout/stderr **全部**指向同一个 pty slave
（只给 stdin 时，dinit 改 termios 与外部读 master 会竞争卡在 `tcsetattr`），关闭 ECHO 以免回显污染输出。

| 用例 | 触发 | 期望 |
|------|------|------|
| `ctl-halt` | `dinitctl shutdown` | 上游固定发 HALT，stub 收到 `--system -h` |
| `sigint` / `sigterm` | SIGINT / SIGTERM | PID 1 语义：`-r` / `-h` |
| `sigquit` | SIGQUIT | 立即停机，不回滚服务 |
| `bootfail-notty` | 服务全部结束且没有 shutdown | `All services have stopped …` + 非 tty → `Halting.` |
| `bootfail-startfail` | boot 自身启动失败 | 同上路径 |
| `menu-s-then-p` | 输入 `s` 再 `p` | 重启 boot 序列（再次失败）→ poweroff |
| `menu-invalid-reboot` | 输入 `x` 再 `r` | 非法键重新提示 → reboot |
| `menu-e-recovery` | 有 recovery 服务时输入 `e` | 启动 recovery，不进入停机路径 |
| `menu-e-missing` | 没有 recovery 服务时输入 `e` | 只打 `Unable to start recovery service.`，回到提示符 |
| `auto-recovery` | `-r` 且有 recovery 服务 | 自动启动 recovery，不询问 |
| `auto-recovery-missing` | `-r` 且无 recovery 服务 | 上游未捕获异常出口：`dinit: unexpected error during initialisation`，退出码 1 |

这一组一共修掉 6 个真实缺陷（第 48–53 条，其中 48/49/50 属前几轮）。

### 3.9 真实内核上的 PID 1（QEMU）

namespace 里跑 PID 1 有一类东西永远测不到：`/dev/console` 是真的还是 bind mount、
`reboot()` / `poweroff()` 系统调用真的能不能成功、utmp 文件真的写没写、`exec /usr/sbin/shutdown`
之后到底发生了什么。这一层用 QEMU 补上：内核是 Alpine 的 `vmlinuz-virt`，rootfs 是自建
initramfs，`rdinit=/init`，而 `/init` 最后一行是 `exec /bin/dinit -d /etc/dinit.d`——
被测二进制就是**真的 PID 1**。

整套环境不需要 root：`tests/qemu/setup-qemu.sh` 从 Ubuntu jammy 的仓库里直接 `dpkg-deb -x`
出 `qemu-system-x86` 6.2 及其 40 个依赖到 `/home/user/dinit-qemu/sysroot`，靠
`LD_LIBRARY_PATH` + `QEMU_MODULE_DIR` 运行；内核取 Alpine 的 `netboot/vmlinuz-virt`；
用户态只有静态 busybox。`tests/qemu/build-initramfs.sh` 拼 rootfs（`mkcpio.py` 写 newc 格式），
其中 `/sbin/shutdown` 是一个"记录并真执行"的脚本：先往串口打 `SHUTDOWN-CALLED: <args>`，
再把参数追加到 `/calls.log`，然后真的 `reboot -f` / `poweroff -f` / `halt -f`。
QEMU 带 `-no-reboot`，所以 guest 一旦真的重启，QEMU 自己就退出——"系统调用成功"这件事
从外面就能观察到。

`tests/qemu-pid1-tests.sh` 把每个用例的 driver 脚本、`boot` 定义、附加服务、按键序列都放在
`tests/qemu/cases/<name>/` 下，两侧各自构建一份 initramfs（用户态完全一样，只有 dinit 二进制
不同），跑完比对串口 transcript。

| 用例 | 输入 | 验证内容 |
|------|------|----------|
| `boot-ok` | — | `list` / `start` / `status` / `is-started` 文本与状态标记 |
| `sigint-reboot` | — | 向真 PID 1 发 SIGINT → `--system -r` → 真 `reboot()`，VM 退出 |
| `sigterm-halt` | — | 向真 PID 1 发 SIGTERM → `--system -h` → 真 `halt()`（`System halted`） |
| `menu-reboot` | `r` | boot 失败 → 真 `/dev/console` 上的菜单 → `--system -r` → VM 退出 |
| `menu-poweroff` | `p` | 同上 → `--system -p` → 真 `poweroff()`，VM 退出 |
| `menu-recovery` | `e` | 启动 `recovery`，不再进入停机路径 |
| `menu-restart` | `s`,`p` | `s` 重跑 boot 序列（再失败再进菜单）→ `p` 关机 |
| `menu-invalid` | `x`,`p` | 非法键重印提示 → `p` 关机 |
| `stop-timeout` | — | `stop-timeout = 2` 的服务启动失败并停止，状态与错误文案 |
| `utmp` | — | `inittab-id`/`inittab-line` 服务启动后写 `INIT_PROCESS` 记录，停止后变 `DEAD_PROCESS`（仅 glibc 构建） |
| `kexec` | — | `/bin/shutdown-real --system -k` 的**真**二进制路径：`--help`、`Sending TERM/KILL…`、hook、`Issuing shutdown via kernel…`、`reboot()` 失败后的 kexec 诊断 |
| `initgroups` | — | `run-as = testuser`（按名字）：`id` 与 `/proc/self/status` 的 `Uid`/`Gid`/`Groups`，必须含 `/etc/group` 里的两个附加组 |
| `run-in-cgroup` | — | 真 cgroup v2：服务的 `/proc/self/cgroup` 是 `0::/testgrp`，且 `testgrp/cgroup.procs` 里确实是该进程 |
| `capabilities` | — | 需 `-Dcapabilities=enabled` 的构建（`cap-only` 标记，其余构建 SKIP）：`run-as` + `capabilities = CAP_NET_BIND_SERVICE` 后 `CapInh` 必须是 `0000000000000400`；参考侧用 `ref/dinit-cap`（用例目录里的 `ref_bindir`） |
| `restart-limit` | — | `restart = on-failure` + `restart-limit-count = 2` 的快速失败服务：`catlog` 有 3 次 `BOOT-ATTEMPT` 与 2 条 `(dinit: note: service restarted)`，控制台有 2 行 `restarting too quickly; stopping.`，最终 `STOPPED (terminated; exited - status 1)` |
| `restart-asuser` | — | 同上但保留原始条件 `run-as = testuser` + 命令写 `/dev/console`（必然失败）：重启次数、`catlog` 与最终状态一致 |

`utmp` 用例在 musl 构建下自动 SKIP：musl 的 `utmpx` 是空实现且没有 `_PATH_UTMPX`，上游
`dinit-utmp.h` 自己就靠 `CHECK_UTMP_PATH` 把 `USE_UTMPX` 关掉，属于平台的既有限制。

dinit 和 dinitctl 是两个进程往同一个 tty 写，谁先落到终端上是纯时序。所以 driver 脚本里
所有 `dinitctl` 调用都过一层 `ctl()`，输出统一加 `CTL: ` 前缀；比对时这部分单独抽出、
排序后作为独立一段附在末尾，剩下的 dinit 自身输出仍按原顺序逐行比对。内核日志时间戳、
PID（`(pid: N)`、`Process ID: N`）、QEMU 自身的退出提示也一并归一化。带 `expect-exit`
标记的用例还要求两侧都真的自己退出（否则说明按键没送进 guest，避免"两边都没反应所以
比对通过"的假绿）。

`kexec` 用例比的是 `shutdown` 二进制本身，所以 initramfs 里多放了一份
`/bin/shutdown-real`（`/sbin/shutdown` 仍是记录用脚本）。`reboot()` 失败那一行的
`reboot: <errno>` 被归一化成 `reboot: ERRNO`：那里打印的是 `strerror(errno)`，而 errno 是
`reboot()` 之前最后一次失败的系统调用（`umount`、`mkdir` 等）留下的残值，两侧在关机前的
清理顺序上略有不同，所以文本本身不是契约；它前面的 `Issuing shutdown via kernel...` 和
后面的 kexec 两行诊断照常逐字比对。

`initgroups` / `run-in-cgroup` / `capabilities` 三个用例补的是此前只做了"解析层对齐"、
运行时从未验证过的功能：附加组、cgroup 附着、能力继承。`initgroups` 一上手就抓到一个真实
缺陷（第 62 条）。`capabilities` 只能跑在 `-Dcapabilities=enabled` 的构建上，所以在别的
构建里自动 SKIP；参考侧也需要 libcap 版（`ref/dinit-cap`），由用例目录里的 `ref_bindir`
指定。

这一层抓到三个缺陷（第 54、55、62 条）。

### 3.10 `dinit-check` 的一致性（离线 + `--online`）

`dinit-check` 的契约几乎全是文本：它把服务描述走一遍，报告问题，退出码 0/1。这个工具在早期
移植里只是"能跑"，`-p` / `--online` 被接受但完全不生效，变量替换用的是服务自己的环境而不是
daemon 的，诊断还写错了流（混在 stdout 里）。`tests/check-online-tests.sh` 把这些全部做成
逐字节差分，18 个用例：

| 组 | 用例 | 验证内容 |
|----|------|----------|
| CLI | `help`、`bad-socket`、`no-socket-arg`、`unknown-opt` | 选项解析、socket 连接失败文案、`-p` 缺参、未知选项 |
| 离线 | `env-file-missing`、`env-file-only`、`env-file-use`、`var-warn`、`var-warn-cmd`、`invalid-dep`、`no-var-warn` | `--env-file` 读取与替换、`$VAR` 替换 + "may not match dinit daemon" 只警告一次、非法依赖名 |
| 在线 | `basic`、`named`、`missing`、`remote-env`、`no-local-env`、`no-local-dep`、`invalid-dep` | 协议版本协商、`QUERY_LOAD_MECH` 取服务目录、`GETALLENV` 取远程环境；远程独有的变量要生效、本地独有的变量不能生效 |

在线用例每侧起一个自己的 daemon（`dinit -u --quiet --container`），daemon 的环境里只放
`REMOTE_ONLY`，调用方只放 `DEPNAME`/`DIRVAR`，这样"到底用了谁的环境"是可观测的：把
`depends-on = $DEPNAME` 里的变量抽掉，两侧都必须报
`Service 'probe' (…:2): invalid dependency name ''`。

这一层抓到第 56～61 条。


## 4. 移植中修掉的代表性问题

只列会让"看起来正常"变成"实际错误"的那几类：

1. **`service_set` 缺少虚函数分发**：C 版没有 `load_service()`，导致通过控制协议 load 未被 boot 引用的服务永远失败。改为函数指针钩子（`load_fn`/`reload_fn`），由 `dirload` 安装。
2. **服务句柄被当成引用计数**：`allocate_service_handle` 曾 `require`、`close_service_handle` 曾 `release`。上游只增减监听器。后果是客户端查询一下就能把别人的服务停掉、把启动中的 `exec-status` watcher 卸掉（表现为"进程起来了但永远 STARTING"）。已改回只管理监听器。
3. **事件循环按 fd 号分发**：fd 复用后同一 fd 在表里出现两条，事件派发到旧回调上，子进程退出事件被吞。改为 `(fd << 16) | id` 编码并新增 `fd_dispatch_id()`，`add_fd` 时清理同 fd 陈旧条目。
4. **销毁语义不统一**：vtable 的 `destroy` 和调用方都 `free()`，`dinitctl unload` 直接 `double free`。统一为 C++ `delete this` 语义：`destroy` 负责释放对象本身。
5. **触发器服务用错 vtable**：`type = triggered` 走了默认 vtable，一创建就 STARTED，`list` 里看不见、`SETTRIGGER` 回 NAK。补 `ST_TRIGGERED` 专用分支与 `record_type`。
6. **依赖列表在解析前就交给构造器**：`create_service_from_settings` 把 `settings->depends`（此时存的是**依赖名字符串**）当作 `service_record_t*` 传给 `service_record_init_with_deps`。非 ASan 构建下"能跑"，实际是往字符串缓冲区里写指针。ASan 下直接报 heap-buffer-overflow。改为依赖一律由 `update_depenencies()` 在名字解析成记录之后添加。
7. **事件循环 `run()` 永不返回**：内部 `while` 一直转，`dinit` 主循环的"没有活动服务就退出"永远检查不到，`shutdown` 卡死。改为"处理一批事件后返回"，语义与 dasynq 一致（`shutdown.c` 里"跑一轮再 reboot"的写法也正是这个语义）。
8. **信号名表与上游不一致**：本移植用 `SIGTERM` 这类带前缀的名字且按字母序，上游用 `TERM` 且只支持 11 个名字。`term-signal = TERM` 会静默失效，`signal --list` 输出也不同。已按上游表逐条对齐。
9. **空 cgroup 路径**：`/proc/self/cgroup` 为 `0::/` 时相对路径长度为 0，`ha_string_append_parts` 以 `NULL` 目的指针做 `memcpy(…, 0)`，且 `strdup(NULL)` 崩溃。同时补了 realloc 失败后仍 `memcpy` 的漏检。
10. **`dinitctl` 连不上 daemon 时静默失败**：`connect()` 失败只返回 -1，之后拿 fd -1 去读协议版本。现在与上游一致地打印 `connecting to socket: <path>: <原因>`，并在"用户实例可能没运行"时补一句提示。
11. **自定义 `%v` 格式符**：`report_parse_error` 把参数直接塞给 `printf` 族，`%v` 是非法格式符（ASan 会告警），且 `va_list` 根本没用上，解析错误信息里的细节全丢。改为 `vsnprintf` 预格式化。
12. **服务描述里的变量替换整体没接上（本轮最严重）**：`read_setting_value()` 只做了引号/转义/分词，
    `value_var_subst()` 只被 `@include` 调用。结果 `command = /bin/echo $HOME` 会原样把 `$HOME` 当参数执行，
    `$/` 分词、`${VAR:-x}` 全都不生效，而 `$$` 之类的写法又和上游不同。已把替换接到每个设置在分词之后，
    并把 `env-file` 读入的范围并入替换环境（`srv_envmap = env-file over main_env`，与上游一致）。
13. **`env_map_lookup` 返回 `NAME=value` 整串**：上游返回 value。这会让任何替换都插入 `VAR=` 前缀。
14. **分词后 part offset 没有随替换重定位**：同一行前面有长度变化的替换时，后面 `$/` 分词出来的参数会
    错位（`B=$/{WS}mid` 会变成 `bc` 这种）。差分用例 `subst` 与单测 `shifted/inline` 都覆盖了该回归。
15. **解析错误不终止加载**：上游 `throw` 出加载器；本移植只打日志然后继续，于是写错的替换会静默变成字面量。
    现在按"加载期间报过错就拒绝该服务"，并让 daemon 回 `CP_RPLY_SERVICE_DESC_ERR`，
    `dinitctl` 输出与上游一致的 `error in service description.`。
16. **`@include` 相对路径按 daemon 工作目录解析**：改为把服务描述所在目录作为 resolve fd 传进输入栈。
17. **`restart-limit-count` / `restart-limit-interval` 未识别**：上游的服务文件用这两个名字，本移植只认
    `max-restarts` / `restart-interval`，上游写法会被当成未知设置静默忽略（`restartlimit` 用例暴露）。
18. **加载期缺少 ordering 环检测**：`after` 互相引用（`cycles` 用例的 `ac1 after ac2` / `ac2 after ac1`）时，
    加载器没有"正在加载"的概念，递归下去直到栈溢出，`dinitctl start` 表现为挂起超时。加了加载栈
    （`loading_names[]`）：同名服务在自身加载过程中再次出现即判定为依赖环，按 `SERVICE_LOAD_ERROR_CYCLIC`
    上报，`dinitctl` 输出与上游一致的两行提示。同时补了整图的 DFS 环检测（含 `before`/`after` 边），
    避免"环不经过当前服务"时漏判。
19. **`dinit-check` 原是另写的一套简化实现**：自有 `check_settings_t`、自有环报告格式，与上游输出差距很大
    （`check-*` 五个用例全不过）。改为复用加载器的真正解析路径：给 `load-service.c` 加了解析错误回调
    （`load_set_report_hook`），`dinit-check` 用 `process_service_file` + `process_service_line` 解析，
    再按上游 `dinit-check.cc` 的流程做 `finalise`（lint 检查、`'command' setting not specified.`、
    命令可执行性 `stat` 检查）、`consumer-of` 二次检查、拓扑排序求依赖深度、DFS 环检测并给出
    `(via 'before')` / `(via 'after')` 标注。
20. **错误文案与上游不一致**：`unknown setting: not-valid` → `unknown setting: 'not-valid'.`；
    `invalid uid: 9notanumber` → `run-as: specified user id contains invalid numeric characters or is
    outside allowed range.`（gid 同理）；`unterminated quoted string` 之前服务名是 `(null)`。
21. **`load-tests.c` 用错依赖查询接口**：`service_record_get_dependencies()` 返回的是 `service_dep_t **`
    （指针数组，内部持有），测试按值数组访问 `deps[i].to`，重建后直接段错误。改为 `deps[i]->to`。
22. **`dinitctl` enable/disable 之前是 stub**：改为完整的 symlink 操作（`waits-for.d` 目录），
    包括 `name@arg` 形式的服务名（符号链接指向不含 `@arg` 的基础名）。

23. **`stop-command` 在首次加载时被丢弃**：只有 `reload` 路径（`update_command_and_dependencies`）
    会把 stop 命令装进记录，`create_service_from_settings` 完全没处理，于是带 `stop-command` 的服务
    被停止时只发信号、从不执行停止命令。改为在 `apply_common_proc_settings` 里统一装配。
24. **`waits-for.d` / `depends-on.d` / `depends-ms.d` 未实现**：上游用这三个设置把"某个目录下的
    所有服务"整体声明为依赖，本移植只认默认的 `<service>.d` 目录，这三个设置被当成未知设置忽略
    （`dinitctl enable --from` 依赖它，`offline-enable` 相关流程因此不完整）。补了 `process_named_dep_dir()`，
    相对路径按服务描述所在目录解析，条目无法解析为服务时按上游行为记警告并跳过，不让整份描述加载失败。
25. **文件最后一行没有换行符时被丢弃**：`dio_istream_get_line()` 在缓冲耗尽（EOF）时直接返回 `false`，
    把已累积的内容扔掉。任何不以保证换行结尾的服务描述都会丢掉最后一行的设置；续行到文件末尾时的
    "end-of-file follows backslash" 也因此从不触发。改为把已累积内容作为最后一行返回。
26. **行继续的拼接方式与上游不同**：本移植把行尾反斜杠替换成 `'\n'` 后又做了一次 `strdup` 式的操作，
    导致 `\` 续行后的值里插入了 NUL 字节（`stop-command` 里表现为命令被截断）。改为与上游一致：
    原地删掉反斜杠、插入换行、直接拼接下一行。
27. **`environment_import_parent_var()` 不覆盖本对象已设置的值**：`ABC=DEF` 之后 `import_parent_var("ABC")`
    仍然返回 `ABC=DEF`（上游会先 `set_vars.erase()`）。影响 `load-options = import-parent-var` 之类的场景。
28. **空行返回 `NULL`**：`dio_istream_get_line()` 对空行只做 `ha_string_clear()`，`cstr()` 保持 `NULL`，
    调用方按 `strcmp` 处理就直接崩溃。现在保证目的地始终是有效的空串。

29. **服务状态事件只发一种包**：上游在状态变化时**同时**发 `SERVICEEVENT5`（v5 的新格式）和
    `SERVICEEVENT`（旧格式，注释写明 "for backwards compatibility"），本移植按客户端协商的版本二选一。
    旧版 `dinitctl`/第三方客户端因此收不到事件。改为无条件双发。
30. **`cp_cmd_is_info()` 把 `0xff` 当成信息包**：命令字节按 `unsigned char` 比较，`0xff >= 100` 成立，
    于是非法命令进入"等长度字节"分支挂起连接而不是回 `BADREQ`。上游用有符号 `char`，`-1` 不在范围内。
    改为显式区间判断。
31. **`control_conn_environ_event()` 指针转换算错，直接段错误**：`env_listener` 是 `control_conn_t` 的
    第二个成员，`(control_conn_t *)listener` 会把 `service_listener` 的地址当成连接对象，读出非法地址
    （ASan 报 `0x000100000008`）。改为 `(char *)listener - offsetof(control_conn_t, env_listener)`。
32. **`ENVEVENT` 包的长度字节与上游不一致**：上游写的是 `3 + sizeof(envvar_len_t)`（只算固定头），
    本移植写了整包长度，严格按长度校验的客户端会断开连接。已对齐。
33. **`environment_set_var()` 无法覆盖同名变量**：`dinit_hashset_insert` 对已存在的键返回 `false` 后
    直接 `return`，旧值既没被替换也没发变更通知。这对"env-file 覆盖 `load-options` 注入的变量"是致命的。
    改为先 `erase` 再 `insert`，并按上游重算 `overridden`（`in_sysenv || 之前已存在`）。
34. **`dinit_hashset_erase()` 会断开探测链**：删除时直接把槽位标记为空，同一 hash 后面经由线性探测
    放入的元素从此不可达（表现为删一个变量后另一个变量"消失"）。改为 Robin Hood 式的 backward-shift
    删除，用一个独立小程序验证过：20 个元素删掉偶数再重新插入，`missing = 0`。
35. **`export-passwd-vars` 的应用顺序与上游相反**：上游在 `load_service_record` 里**先**注入 passwd 派生的
    变量（USER/LOGNAME/HOME/SHELL/UID/GID），**再**读 `env-file`，因此 env-file 里的同名变量优先。
    本移植顺序相反，于是 `env-file` 里写了 `SHELL=/bogus/value` 会被 `/bin/bash` 覆盖
    （`igr-tests/environ2` 就是在修好第 33 条之后才暴露出来的——旧代码因为无法覆盖而"歪打正着"通过了）。



36. **日志文件默认权限被改成 `000`**：`daemon_settings_t` 是 `memset` 出来的，`logfile_perms`
    跟着变成 0，而 `run-child` 会无条件 `fchmod(fd, logfile_perms)`，于是每个 `log-type = file`
    的服务都生成一个 `----------` 的日志文件：管理员/`logrotate` 读不到，服务重启时**再次打开直接
    EACCES**（表现为 "Stage: opening log file / Error: Permission denied"）。上游默认 0600。
    这个 bug 在 glibc 上一直存在，是拿 glibc 版与 musl 版互相对跑时才暴露的（同一目录第二次启动）。
37. **监听 socket 默认权限被改成 `000`**：`socket_perms` 同样是 0，`chmod()` 之后
    `socket-listen` 生成的 socket 变成 `s---------`，除创建者外谁也连不上。上游默认 0666。
    原有 `socketact` 用例只 `test -S` 判断文件存在，测不出权限问题。
38. **17 个上游设置项完全没接**：`logfile-permissions`、`logfile-uid`、`logfile-gid`、
    `log-buffer-size`、`failure-conditions`、`prepared-by`、`ready-notification`、`termsignal`、
    `run-in-cgroup`、`capabilities`、`securebits`、`ioprio`、`oom-score-adj`（`rlimit-*` 经由
    前缀匹配已实现）。后果是用户现成的 service 文件里只要出现一个，整个描述就以
    `unknown setting` 被拒——`dinit-check` 与 daemon 都拒绝加载。已全部补齐并接入到
    `base_process_service_set_*`。
39. **`restart` 只认 `failure`，不认上游的 `on-failure`**：上游只接受
    `yes`/`true`/`no`/`false`/`on-failure`。本移植用了自造拼写 `failure`，写上游语法的服务
    不会自动重启，而且**没有任何报错**（未知取值被静默忽略）。现在两种都接受，其余取值报错。
40. **默认 `log-type` 是 `buffer`，上游是 `none`**：没写 `log-type` 的服务在本移植里会被缓存输出，
    `catlog` 能读到内容、内存按 `log-buffer-size` 占用；上游默认不捕获。改为 `none`，并补上
    上游"写了 `logfile` 就自动切到 file 模式"的行为。
41. **`term-signal` 接受 `SIGTERM` 这类带前缀写法，上游拒绝**：上游信号表只存裸名
    （`TERM`/`HUP`/…），`SIGTERM` 会抛 "unknown/unsupported termination signal" 并拒绝加载。
    本移植之前会命中一个宽松分支。现已与上游一致：拒绝并报错，`termsignal` 旧拼写照旧可用。
42. **capabilities 的 IAB 指针被提前释放（use-after-free）**：`load-service` 把
    `cap_iab_wrapper_get()` 的裸指针交给 `base_process_service_set_cap()` 之后，紧接着又
    `cap_iab_wrapper_free()` 了同一个对象，`bps->cap_iab` 变成悬垂指针。子进程拿它调
    `cap_iab_set_proc()` 时读到的是复用过的堆内存，报 `EINVAL`（而不是应有的 `EPERM`）。
    改为 move 语义后与上游一致。这个 bug 只有真正编出 capabilities 分支并跑起来才会暴露。
43. **`capabilities` 的逗号被换成空格**：原实现为了"看起来更像 shell 列表"把 `,` 替换成 ` `，
    而 libcap 的文本语法恰好相反——逗号是分隔符，空格非法。结果合法写法全被判 `invalid`。
    改为原样传给 `cap_iab_from_text()`。
44. **控制台状态行全部丢失**：`do_log_parts()` 对 console 流做了**两次**级别判定
    （调用方的 `to_cons` 已经含 `console_service_status`，函数内又拿 `lvl >= log_level[DLOG_CONS]`
    再判一次），而 console 的阈值是 `WARN`、状态行是 `NOTICE`，于是 `[  OK  ] svc` 永远不打印，
    只有 ERROR 级的 `[FAILED]` 能漏出来。表现为"服务明明起来了，控制台什么都没有"。
45. **状态行前缀多了 `dinit: `**：上游 `[  OK  ] boot`、`[FAILED] svc` 不带前缀（`dinit: ` 只出现
    在主日志里）；本移植对所有流统一加了前缀，而且把主日志文本也写进了 console，导致同一事件
    在控制台出现两遍。
47. **`run-as` / `run-group` 的用户名解析顺序反了**：上游先按数字解析，只有"完全不像数字"
    才去查 `getpwnam`/`getgrnam`；而且"以数字开头但后面有多余字符"（`run-as=9notanumber`）
    属于**格式错误**，不是用户名。原实现反过来：先查用户库、查不到再按数字解析，于是
    `run-as=nosuchuser` 报的是"invalid numeric characters"，`run-as=9notanumber` 报的是
    "user does not exist"——两句话都对不上，排查的人会往完全错误的方向找。
48. **服务描述错误的外层文案不一致**：上游是
    `Error in service description for 'p1' (file /path/p1, line 3): run-as: …`，
    本移植是 `p1: error loading: /path/p1:3: run-as: …`。这是 daemon 加载失败时唯一的一行线索，
    文案不同意味着按上游日志写好的排障脚本/grep 规则全部失效。已按上游 `log_service_load_failure()`
    的形状重排。
49. **readiness 管道 EOF 多打一行错误**：进程在发通知之前就退出时，读 readiness pipe 得到 EOF，
    原实现顺手打了一条 `readiness pipe not readable: Resource temporarily unavailable`。
    上游根本走不到这条分支——它的 SIGCHLD 派发先于 fd 事件，进程退出路径已经处理掉了。
    EOF 本身不是读错误，现在静默，与上游输出一致。
46. **`--version` 报的是 0.18.0**：上游 master 是 `0.23.1pre`。版本号对不上会让按版本分支的脚本
    （以及与上游 status/日志的差异对比）误判。已改为与上游一致。
50. **状态行漏进主日志**：`[  OK  ] svc` 这类状态行只应出现在 console，主日志里对应的是
    `service svc started.` 这一句。原实现把状态行也走了 `do_log_parts()`，于是在 `dinit -l <file>`
    下日志文件里多出 `dinit: [  OK  ] boot` 等行——**每个事件在主日志里出现两遍**。
    只有带 `-l` 时才可见，而所有其它套件都跑 `--quiet`，所以一直没暴露。
    现在状态行走专用的 `do_log_cons_line()`，主日志只保留句子形式；`console-tests.sh` 新增
    `logfile` 用例（`-l` + 同时比对 console 与日志文件），旧二进制能让它 FAIL。

51. **`dinit-monitor` 整个 CLI 是另写的一套**：上游是
    `dinit-monitor [options] <service-names|environ-names...>`，选项
    `-e/--exit`、`-E/--env`、`-s/--system`、`-u/--user`、`-i/--initial`、
    `--str-started/--str-stopped/--str-failed/--str-set/--str-unset`、`-p/--socket-path`、
    `-c/--command`，且 **`-c` 是必填**。原实现是 `-s <逗号列表>`、`-p/--print`、`-1/--one-shot`、
    `$DINIT_SVNAME` 风格的替换——两条命令名字相同、行为完全不兼容，任何按上游文档写的调用
    都会失败。已按上游逐条重写：位置参数、选项集、默认文本（`started`/`stopped`/`failed`/
    `set`/`unset`）、`%n`/`%s`/`%v` 替换、引号剥离、`fork`+`execvp`+`wait` 与
    "notification command terminated with exit status/signal N" 文案、`-e` 首个命令后退出、
    `-i` 初始状态、连接关闭文案与退出码，全部与上游一致。

52. **`dinit-monitor` 读服务记录包少消费 1 字节**：`SERVICERECORD` 回复是
    `type(1) + state(1) + handle + target_state(1)`，原实现按 `1+1+sizeof(handle)` 消费，
    漏掉 `target_state`，于是下一个包的首字节错位，`load_service` 之后立刻报
    `dinit-monitor: protocol error`（只要监控任何服务就必然触发）。已改为消费整包长度。
    该缺陷被新写的 `monitor-tests.sh` 第一个用例直接抓到。

53. **recovery 服务的加载诊断泄漏到控制台**：`--auto-recovery` 与菜单 `e` 分支走
    `dirload_service_set_load_service("recovery")`，加载器自己先打一条
    `dinit: Service 'recovery': could not find service file: …`，调用方再打
    `Unable to start recovery service.`。上游是一次 `throw` + 调用方一行提示，控制台只有一句。
    已给加载器加 `load_service_set_quiet()`（`load-service.c` 内所有诊断统一受该开关控制），
    三处调用（auto-recovery、菜单 `e`、boot 重启）在加载期间静默。
    同时对齐了上游一个更难看的细节：`--auto-recovery` 且根本没有 recovery 服务时，
    上游抛出的 `service_not_found` **不是** `std::exception`，逃出了
    `catch (std::exception &)`，最终落到 `main` 的 `catch (...)`，打印
    `dinit: unexpected error during initialisation` 并以 1 退出。本移植照此行为实现，
    用例 `auto-recovery-missing` 逐字比对。

54. **`command failed with exit code` 后面的数字被拆到下一行**：`proc-service.c` 里有一批
    `log_parts(...)` 只管输出前半句、紧接着 `log_msg_end_int()` 输出数字的分段日志，两段之间
    会插入一个换行，真机上看到的是
    `Service driver command failed with exit code \n2`。宿主侧单测和差分用例都不比对这一行
    （它们不关心 stderr 的这半句），namespace 版 PID 1 用例也没覆盖"进程服务启动失败"，
    所以一直没暴露。QEMU 第一次启动就把这行打出来了。已把 11 处改成
    `log_msg_begin_multi(...)` + `log_msg_end_*` 的一次性拼接（保留其余 28 处完整的单行
    `log_parts`），glibc / musl 均复验为单行。

55. **`inittab-id` / `inittab-line` 解析完却从不写 utmp**：服务描述的这两个设置项被解析、
    存进 `process_service_t`，停机时也会 `clear_utmp_entry()`，但**启动时没有对应的
    `create_utmp_entry()`**——参考实现是在 `process_service::after_fork()` 里写。结果是
    utmp 文件从头到尾是空的，`last`/`who` 之类看不到任何 init 记录，而 `dinitctl` 的一切
    都正常，肉眼完全看不出来。已补上，且限定 `record_type == ST_PROCESS`（`bgprocess` 没有
    这两个字段，强转会越界——这一点是补丁第一版直接让 `proctests` 段错误暴露出来的）。
    QEMU 的 `utmp` 用例现在逐字段比对：`type=5`(INIT_PROCESS)、`line=tty1`、`id=t1`，
    停止后同一条记录变 `type=8`(DEAD_PROCESS)。

56. **daemon 对 `QUERY_LOAD_MECH` 永远回 NAK**：`service_set_get_set_type_id()` 是个空壳——
    `dirload_service_set_get_set_type_id()` 恒返回 0（`SSET_TYPE_NONE`），而 `service_set`
    上根本没有虚分发钩子。daemon 收到 `QUERY_LOAD_MECH` 时据此判断"这个服务集不是目录加载器"，
    直接回一个字节的 `NAK`。这条路径以前没人走：`dinit-check --online` 是空实现，
    `dinitctl` 不需要它，所以它一直没暴露，直到在线检查真的去问目录列表。
    现在 `struct service_set` 加了 `int (*set_type_fn)(struct service_set *)`，
    `service_set_init()` 里置空、getter 兜底 `SSET_TYPE_NONE`，`dirload_install_hooks()` 安装
    返回 `SSET_TYPE_DIRLOAD` 的回调——与上游的虚函数一一对应。

57. **在线检查拿到的服务目录是悬垂指针**：从 daemon 收到目录字符串后，代码先
    `service_dir_pathlist_add(&service_dirs, dirs[i], false)`（`dyn_allocd = false` 表示只存指针）
    紧接着 `free(dirs[i])`。于是列表里全是已释放的指针，`dinit-check -n` 对任何服务都报
    `Unable to load service '<name>': service description not found.`，看起来像"daemon 目录不对"，
    实际是刚释放的内存。已改为 `dyn_allocd = true`，由列表持有并按自己的规则释放。

58. **依赖名根本不校验**：服务描述里写 `depends-on =`（空）、或者变量替换后变成空串、
    或者 `depends-on = .foo`，本移植照单全收——空依赖被当成一个名字为空的服务塞进待检查队列，
    于是控制台出现一行 `Checking service: ...`，最后还报 `No problems found.`；上游在这里抛
    `invalid dependency name '<name>'` 并让整个检查以 1 退出。已按上游在
    `depends-on` / `depends-ms` / `waits-for` 三处校验（空、`.`/`@` 开头都算非法），
    并且照上游的细节：**报错里第一段服务名用的是那个非法依赖名本身**，依赖名为空时才回退到
    当前服务名（上游 `catch` 里 `if (exc.service_name.empty()) exc.service_name = name;`）。

59. **`dinit-check` 的变量替换用了错的环境**：离线检查里 `$VAR` 是拿"服务自己的环境"
    （含该服务 `env-file` 的层叠）替换的，而上游 dinit-check 用的是 **daemon 的环境**
    （离线时是"真实环境 + `--env-file`"，在线时是 `GETALLENV` 拿到的远程环境）。
    差别在 `working-dir`、`command`、依赖名这类会被替换的字段上都能看出来，且没有任何警告。
    现在 `load_service_for_check_res()` 接受调用方给的 resolver，dinit-check 传入自己的：
    离线时先打一次 `warning: variable substitution performed by dinit-check for file paths may
    not match dinit daemon (environment may differ); use --online to avoid this warning`
    （惰性、只打一次，与上游一致），在线时用远程环境、不打警告。

60. **诊断输出走错了流**：`Unable to load service '…'`、`Service '…': warning: could not stat
    command executable '…'`、`Secondary checks complete.` 在本移植里全部打在 stdout，
    上游用的是 stderr（`report_service_description_err()` 与 `std::cerr` 直写）。重定向
    `2>/dev/null` 或者 `1>/dev/null` 的脚本会看到完全不同的东西——比如上游把问题和
    `No problems found.` 分在两条流上，所以"只看 stdout"的调用方永远看不到问题。
    已把全部以 `Service '…'` / `Warning: Service …` / `Unable to load service …` 开头的诊断
    改成 stderr，`Secondary checks complete.` 同样改正。

61. **控制协议没有 fuzz 入口**：上游 `src/tests/cptests/fuzz.cc` 用 libFuzzer 把任意字节喂进
    `control_conn_t`，本移植没有对应物（协议的包长与嵌套长度都直接来自对端，属于最容易越界
    的表面）。已补 `tests/unit/cptests.c` 的 `cptest_fuzz_corpus`：同一入口，用固定种子
    xorshift 生成 2000 条输入（一半以合法命令字节开头、其余全随机，长度 1–512），每条输入
    建立独立连接、投递、抽干输出、销毁，跑在 ASan/UBSan 构建下无越界、无 UB。

62. **`run-as = <用户名>` 丢掉了附加组**：`run-as` 解析出用户名后会一并查到主组
    （`run_as_uid_gid`），而装载时把 `bps->run_as_gid` 直接设成了这个主组
    （`run_as_uid_gid != -1 ? run_as_uid_gid : 0`）。子进程那边看到 `gid != -1` 就走
    "清空附加组 + `setregid`" 分支，**`initgroups()` 永远不会被调用**——注释里写着
    `USE_INITGROUPS` 支持，实际执行路径是关掉附加组的那条。表现为
    `id` 只报 `groups=1000(testgroup)`，而上游报
    `groups=1000(testgroup),1001(extra1),1002(extra2)`。
    已按上游语义改：按名字给的 `run-as` 不设 `run_as_gid`（保留 -1 → 走 `initgroups()`）；
    按**数字**给的 `run-as-uid` 没有组信息，才用 daemon 自己的组抑制附加组；显式
    `run-as-group` 仍覆盖一切。QEMU 的 `initgroups` 用例把 `id`、`Uid`、`Gid`、`Groups`
    四行逐字比对。

63. **`rlimit-*` 靠前缀匹配猜名字**：解析分支写的是 `strncmp(setting, "rlimit-", 7)`，然后进去用一堆
    `strcmp` 的后缀分支，但 `addrspace` 这一支漏了映射（落到默认的 `RLIMIT_NOFILE`），
    而且**任何**以 `rlimit-` 开头的未知名字（`rlimit-bogus`、`rlimit-stack`）都会被静默当成
    `rlimit-nofile` 应用下去。上游是四个精确名字（`rlimit-nofile`/`rlimit-core`/`rlimit-data`/
    `rlimit-addrspace`），其余一律 `unknown setting`。已改为精确匹配，并把 `rlimit-addrspace`
    映射到 `RLIMIT_AS`；与上游逐字比对，含 `rlimit-addrspace: bad value.`、
    `unknown setting: 'rlimit-bogus'.` 两种诊断。四个限值在 `/proc/self/limits` 上的生效值
    也逐项一致。

64. **`+=` 的合法性检查整体缺失**：任何设置都能写 `foo += bar`，上游只允许四个
    （`command`、`stop-command`、`capabilities`、`securebits`），其余报
    `cannot use '+=' with setting '<name>'`。第一版白名单照着 `settings.cc` 的列读错了位置
    （把 `supp_colon` 那列当成 `supp_plus_assign`，于是把 `depends-on`、`waits-for`、`after`、
    `before`、`prepared-by` 等 11 个全放进去了），实测 `depends-on += x` 上游报错、我们放行，
    才定位到列序问题：`all_settings[]` 五列是 `name, id, supp_colon, supp_assign,
    supp_plus_assign`。修正后白名单只留四个，并且 `setting_is_known()` 优先判断，
    保证未知设置报 `unknown setting` 而不是 `+=` 错误。
    顺带确认了另一件事：那 11 个 `supp_colon` 为真、`supp_assign` 为假的设置（依赖/顺序类），
    `=` 会被当成 `:` 处理（向后兼容），所以 `depends-on = x` 合法而 `depends-on += x` 非法；
    上游对 `:` 本身不做严格校验（`command: /bin/true` 也接受），本移植行为一致。

65. **`plus-assign` 单测移植错了对象**：`tests/unit/load-tests.c` 里那条用例是按"服务文件里写
    `depends-on +=`"写的，但上游 `loadtests.cc::test_plusassign` 测的根本不是服务加载，
    而是 `read_setting_value()` 对 `setting_val` 的**字符串拼接**语义（`ASSIGN` 覆盖、
    `PLUSASSIGN` 追加并保留已有 part 定位）。这个偏差一直被第 64 条的缺口掩盖：`+=` 不校验，
    所以"服务级 += 成功"也能通过；等校验补上后它立刻变成假失败，同时暴露出真实接口。
    已按上游逐条重写：`echo one`→`echo two`→`+= three`（`echo two three`，3 个 part，
    最后一段 9..14）→ `echo "space "`→`+= three`（`echo space  three`，双空格，
    part 为 5..11 / 12..17）。该用例同时也是 `read_setting_value` 的唯一字符串级回归点。

66. **`failure-conditions` 的默认值取错，`restart = on-failure` 因此永不触发**：
    上游 `service_settings` 里是 `failure_conditions = PROCESS_ERR`，本移植初始化成
    `FC_NONE`。`FC_NONE` 意味着"任何终止都不算失败"，于是凡是没有显式写
    `failure-conditions` 的服务，`restart = on-failure` 在进程非零退出后一律不重启。
    现象：QEMU 里 `restart-limit-count = 2` 的服务，上游跑 3 次（初始 + 2 次重启）、
    第 3 次失败时打两行 `Service p1 restarting too quickly; stopping.`；本移植只跑 1 次
    就 `STOPPED (terminated; exited - status 1)`，且**从未**输出该诊断——因为
    `restart_interval_count` 一直是 0（根本走不到 restart 路径），限制判定自然不触发。
    **这正是早先 `initgroups` 用例第一版里"上游重启 3 次、本移植 1 次"的根因**，
    当时被误判为 `/dev/console` 权限失败噪声、改用常驻 `sleep` 绕开，差异被掩盖。
    已改为 `FC_PROCESS_ERR`。修复后宿主机与 QEMU 两侧的 `catlog`（`BOOT-ATTEMPT`、
    `(dinit: note: service restarted)`）、控制台诊断（terminated / restarting too quickly）
    与最终状态逐字一致；新增 `restart-limit`、`restart-asuser` 两个用例把这条路径固定住
    （后者保留 `run-as` + `/dev/console` 的原始条件）。

67. **readiness EOF 与 SIGCHLD 的派发顺序：`Reason:` 行一度丢成 `unknown reason`**：
    `ready-notification = pipevar:RDYFD` 的服务写 `pipe` 后立刻退出时，readiness fd 的 EOF
    与 signalfd 上的 `SIGCHLD` 落在同一轮 epoll。本移植按 epoll 返回顺序派发，EOF 先到
    → `failed_to_start()` 发出 `SEVT_FAILEDSTART` 时子进程还没被 `waitpid` 收割，
    `exit_status` 还是空的，客户端拿到的 `Reason:` 是 `unknown reason`；同一时刻的
    `status` 查询却已经有值（那时 `SIGCHLD` 已被处理）。上游 dasynq 保证 `SIGCHLD`
    先于 readiness fd 派发，所以不会看到这个中间态。
    修法两层：① `src/core/event-loop.c` 在遍历 epoll 结果前先派发 signalfd 条目
    （处理过的条目把 `data.u32` 清零，后续循环跳过）；② `src/service/proc-service.c`
    的 `ready_notify_event()` EOF 分支在 `failed_to_start()` 之前用
    `waitid(P_PID, pid, &info, WEXITED | WNOHANG)` 主动收割，成功就填
    `exit_status`/`did_exit`/`was_signalled`/`signal_num`、`pid = -1`、停 child watcher。
    注意**只加①不够**：插入 `fprintf` 调试会改变时序，让问题"看起来修好"；必须靠②。
    修完后 `r2`（`exit 1`）稳定给出 `exited - status 1`，与上游一致（上游这一路本身
    不确定，不同轮次会分别给出 `unknown reason` 与 `exited - status 1`，所以 readiness
    用例只把 `State:` 行作为契约，`Reason:` 行不进 diff）。

68. **`ready-notification = pipe` 两侧都报 `unrecognised setting: pipe`**（不是缺陷）：
    上游只接受 `pipefd:N` 和 `pipevar:NAME`，裸 `pipe` 是非法值。第一版 longrun 用例
    写了 `pipe`，两侧都只是"同样地报错"，等于没测到东西；已改成 `pipefd:3`。
    这条记下来是因为它说明"两侧输出一致"不等于"用例有效"。

69. **PID 1 模式下常驻 fd 少一个 `timerfd`**（已修）：
    QEMU 里 boot 稳定后，上游是
    `console ×3 + eventpoll + signalfd + timerfd ×2 + socket`（8 个），本移植原先是
    `… + timerfd ×1 + socket`（7 个）。200 次 start/stop 之后两侧都**不增长**，
    所以不是泄漏，是启动时少建了一个定时器：dasynq 的 timerfd 后端为**每个时钟**各建
    一个描述符（`CLOCK_MONOTONIC` 一个、`CLOCK_REALTIME` 一个，
    `dasynq/timerfd.h` 的 `init()`），两个都在事件循环生命周期内常驻注册；
    本移植只建了 monotonic 那个。
    现在事件循环按同样方式维护两个队列（`timer_queue_t timers_mono` / `timers_sys`，
    各自一个 timerfd、各自一个最小堆、各自一个 epoll 监听），fd 数与上游逐项一致
    （`5=timerfd clockid:1`、`6=timerfd clockid:0`、`7=signalfd`）。
    dinit 自己仍然只用 monotonic 队列（上游也是 `clock_type::MONOTONIC` 贯穿），
    新增的 `dinit_event_loop_add_timer_system()` 供需要墙钟截止时间的调用方使用，
    `tests/unit/system-timer-tests.c` 覆盖：两个描述符的存在与数量、realtime 定时器
    按时触发且不早触发、跨队列互不干扰、删除生效、100 次增删后描述符数量不变。

70. **空值把 `NULL` 交给 `strcmp`/`strdup`，加载器直接段错误**：`ha_string_cstr()` 返回 `str_data`，
    而一个"已清空但从未分配"的字符串 `str_data == NULL`。于是服务描述里写 `type =`（空值）或
    `depends-on =`，`strcmp(NULL, "process")` 与 `strdup(NULL)` 直接崩溃——`dinit-check` 报
    `rc=139`，daemon 走同一条解析路径，**在 PID 1 里就是一份写坏的服务文件把 init 打死**。
    改为访问器永不返回 `NULL`（空串返回 `""`），这与第 28 条给行读取建立的不变量是同一条：
    `""` 和"没有缓冲区"是两件事，只允许后者在内部是 `NULL`。
    修完后两侧输出逐字一致：`invalid dependency name ''`、`service type must be one of: …`。
71. **`type` / `log-type` 取到不认识的值时只告警，不报错**（上游是 `throw`）：`type = prosess`
    静默落到零值默认类型，服务的生命周期模型就不是你写的那个了，而这件事从外部看不出来，
    要等到 stop 行为不对才会被发现。改为按上游文案报 `report_parse_error`：
    `service type must be one of: "scripted", "process", "bgprocess", "internal" or "triggered"`、
    `log type must be one of: "file", "buffer", "pipe", or "none"`，并拒绝该服务描述。
72. **`parse_timespec()` 与上游有四处偏离**（`stop-timeout`/`start-timeout`/`restart-delay` 等共用）：
    上游接受 `,` 作小数点（`1,5` 合法），拒绝前导 `+`/`-`，秒数上限取 `INT64_MAX/10` 而不是回绕，
    空值解析为 0；本移植只认 `.`、用 `strtoull`（因此 `+5` 被接受）、溢出报 `invalid value`、
    空值直接报错。改为逐字符按上游语义解析，文案对齐 `bad value for X` / `too-large value for X`。
    **唯一保留的偏离**：空值仍然拒绝——上游把空 `stop-timeout` 当 0，而 0 的含义是"永远等"，
    一行被编辑器截断的配置会变成永不结束的 stop，日志里没有任何线索。该偏离记在 README 的
    Known differences 里，不混进"待修"。
73. **差分测试把"超时"当成了"稳定"**：`console-tests.sh` 的静默检测循环跑满 100×50ms 后无论
    是否稳定都继续 shutdown，于是"5 秒后仍在输出"和"已经稳定"走同一条路。改为显式记录
    `settled`，未稳定就计为该用例失败并打印 `console output did not settle within 5s`——
    否则一个真的卡住的实现会以"两侧输出相同"的形式通过。
74. **`all_settings[]` 的一致性没有测试**：`_Static_assert` 只校验元素个数与 `SETTING_LAST`，
    管不住"两个设置用同一个 id""某个 id 没有条目""名字重复"。新增
    `tests/unit/settings-tests.c`（1997 项断言）：id 与下标一一对应、id 唯一且稠密、
    名字唯一非空、哨兵唯一且在末尾、`lookup_setting()` 对每个名字返回同一条目且对
    未知/空/大小写变体/前缀返回 `NULL`、`+=` 白名单恰好四个且蕴含 `supp_assign`、
    以及六个本移植独有设置确实在表里。变异验证过：把 `stop-command` 的 id 改成 `SETTING_COMMAND`
    后该测试报 `id 1 used twice (second at entry 8 'stop-command')` 与 `id 8 has no entry`，三个失败。

    同时把 `supp_colon` / `supp_assign` 的真相写进测试：**上游也从不读这两列**（全树只有
    `supp_plus_assign` 在 `process_service_line` 里被检查），它们目前是描述性的。若在这里
    补上强制检查，会开始拒绝上游接受的 `depends-on = x`——这是"为了看起来一致而发明行为"，
    所以测试钉住的是"依赖类设置是 colon-only"这个形状，而不是一条不存在的规则。

75. **名字类设置的名字校验散落在各分支里，五个设置在空值上完全不校验**：`after`/`before`/
    `consumer-of`/`chain-to`/`prepared-by` 取空值时静默接受（上游报 `invalid service name ''`
    或 `invalid dependency name ''`）。根因是"这个设置装的是不是名字"只存在于各个 `case` 分支的
    局部知识里。改为 `all_settings[]` 的第六列 `name_kind`
    （`SV_NONE`/`SV_SERVICE_NAME`/`SV_CHAIN_TO_NAME`/`SV_DEP_NAME`），由
    `validate_name_setting()` 在替换之后、落值之前统一执行；三个依赖分支里的重复检查随之删除。
    单测断言每一行的取值（改一行即失败），矩阵测试覆盖 59×15 个取值组合。
76. **`options` 用 `strstr` 匹配整串**：`options = xstarts-on-console` 会置上控制台标志，
    `starts-log`/`starts-rwfs` 永远匹配不上（代码里只有 `log-ready`/`rw-ready`），
    `runs-on-console` 根本没有被置位，未知选项静默忽略。改为按空白切词、逐词精确匹配上游的
    13 个选项（含"设置某个控制台模式时清掉另外两个"的副作用），未知词报 `unknown option: <w>`
    并在第一个未知词处停下（上游是抛异常）。
77. **`smooth-recovery` 用前缀判断**：`*v == 'y'` 让 `yellow`、`1abc` 都变成"是"。改为只认
    `yes`/`true`/`no`/`false`，其余按上游文案报错。
78. **`parse_perms()` 只收 `0…07777`，且不认符号位**：上游是 `std::stoi(s, &i, 8)`（八进制、
    允许正负号、不限制到 07777）。于是 `socket-permissions = -1` 上游接受、这里拒绝。
    改为同语义，并把 `socket-permissions` 从第二套 `strtol` 实现合并回 `parse_perms()`。
79. **`parse_uid_param()`/`parse_gid_param()` 把空值当成"数字格式错误"**：上游 `stoull("")`
    抛 `invalid_argument`，于是走用户库查询，报 `specified user "" does not exist in system
    database.`；这里直接短路成 `invalid numeric`。同时"数字溢出"与"数字越界"两种文案在上游
    不统一（溢出无设置名前缀、越界有），`parse_uint_internal()` 现在把这两种情况分开返回。
80. **`inittab-id`/`inittab-line` 没有长度上限**：上游按 `utmpx` 字段尺寸（4 / 32 字节）截断前
    先报 `inittab-id setting is too long`，这里用 `strdup` 无限制接受。
81. **`consumer-of` 指向自己时给出的是另一条错误**：上游先判"不能消费自己"
    （`service cannot be its own consumer`），这里一路走到"被消费方 log-type 不是 pipe"。
82. **`nice` 强制 -20…19**：上游只按 `int` 范围校验（`nice = 077` 即 63 是合法输入，实际生效
    由内核 `setpriority` 决定）。这里把合法值判成错误。
83. **空值/空白的 `restart-delay`、`restart-interval` 被判成错误**：上游读作 0（= 默认），
    没有等待语义可误解。只有 `stop-timeout`/`start-timeout` 的空值继续拒绝（见第 72 条）。
84. **空 `env-file` 被当成路径去打开**：上游 `read_env_file_inline("")` 是 no-op。这里报
    `could not load environment file: No such file or directory`。同时修了它的上报方式：
    原来只置内部错误标记、不走上报钩子，所以 `dinit-check` 完全看不见（`env-file = bogus`
    曾是"无问题"）。
85. **`X.d` 目录只在守护进程路径里展开，检查器完全没读**：`depends-on.d`/`depends-ms.d`/
    `waits-for.d` 指到不存在的目录时 `dinit-check` 报"无问题"（上游报
    `error reading dependencies from directory <path>: ...`）。补 `check_expand_dep_dir()`；
    目录打不开在检查模式是错误、在守护进程只是告警（上游亦然——不能因为一个可选 drop-in
    目录消失就拒绝启动服务）。
86. **替换失败的行仍然继续落值**：`env-file = $ ` 先报 `invalid/missing variable name after '$'`，
    又把字面 `$` 当路径去打开，产生第二条无关错误（上游在这行就抛出去了）。改为"替换出过错
    即放弃该行"，其余行继续收集——这样检查模式一次能看到整个文件的全部问题。
87. **`dinit-check` 的 `logfile` 提示用指针判空**：`logfile = `（写了但为空）会多报一条
    `option 'logfile' was specified, but selected log type is not 'file'`，上游判的是字符串。
88. **工作目录不存在的服务在检查模式下"无问题"**：上游加载时 `open()` 一次工作目录，失败即
    报错（`warning: could not open service working directory: ...`）。补同样的检查。
89. **新增差分矩阵 `tests/diff/settings-matrix.py`（meson test `settings-matrix`）**：
    表里每个设置 × 19 个边界取值（含 `+1`/`+077`/`2147483648`/`-2147483649` 这类符号与
    边界），两侧 `dinit-check` 各跑一次，分三层比较：**退出码**、**文案内容**（多重集）、
    **文案顺序**。白名单条目声明"哪几维允许不同"，未声明的维度不同即失败；声明了却从未
    出现的维度同样失败（过度宽松），因此 `both` 不能当"两个都可能有差异"用，`text` 条目
    仍然强制校验退出码。当前 1121 组，0 处未登记差异、0 条 stale。
    两个流合并后捕获（分开捕获再拼接会造出二进制本身没产生过的顺序）。
    ASan+UBSan 构建跑同一矩阵，0 崩溃。
90. **`nice` 的边界不是"int 范围"而是 `INT_MIN/2 … INT_MAX/2`**：初版注释写的是"只按 int
    范围校验"，与代码不符（代码取的是上游的减半范围），容易让下一个人把它"修"成全 int 范围
    ——那反而会接受上游拒绝的值。注释改为引用上游 `case setting_id_t::NICE` 的确切取值和
    理由，并在矩阵语料里加了 `077`/`+077`/`+1`/边界越界值。
91. **顺序差异曾是测试自身造成的幻象**：矩阵原来把 stdout 与 stderr 分开捕获再拼接，于是
    "汇总行"与"循环明细"的先后成了拼接顺序，而不是程序产生的顺序（`after = p1` 的循环报告
    就是被这条误判的）。改为 `stderr=STDOUT` 合并捕获后再比较顺序。

92. **`command += ...` 曾经是"替换"而不是"追加"**：`read_setting_value()` 自己是对的（早就有
    单测），丢的是 settings→record 那一步——`SO_PLUSASSIGN` 走的是和 `=` 同一条路径，把旧值
    清掉、把新值写上、把旧的 offsets 链表换成新的。于是
    `command = /bin/echo one` + `command += two` 变成单词命令 `two`，检查器报
    `warning: command executable 'two' is not an absolute path`，而参考实现正常通过。
    现在按上游语义追加（一个空格分隔），并把新行 parts 的位置整体平移后接到旧链表上——不平移
    的话第二个词的 offsets 会指进第一行的文本里，绝对路径检查又会读到错的词。
    这条只有"整文件场景"那一层能抓到：单项矩阵逐次写单行，永远看不到两行之间的交互。
93. **`finalise()` 整体缺失，不只是少一条规则**：上游在 `service_settings::finalise()` 里做
    类型相关的最终校验，移植把它当"检查器的事"没搬，结果三条规则一条都没有：
    - `type = bgprocess` 缺 `pid-file` 时**能正常载入**，然后这个服务永远不可监控（上游是载入
      期错误：`process ID file ('pid-file') not specified for bgprocess service.`）；
    - bgprocess 上的 `ready-notification` 同样被静默接受；
    - `options = kill-all-on-stop` 用在 process 服务上被静默忽略（上游：
      `kill-all-on-stop can only be set on scripted or internal services.`）。
    两处都补了：守护进程的 `create_service_from_settings()` 在构造服务前拒绝（这是真正的产品
    路径），`dinit-check` 的 `finalise_settings()` 镜像同样三条。只补检查器会让测试变绿而
    daemon 继续坏，正是差分测试最容易制造的那种假绿。
94. **矩阵补了第二阶段：整文件场景**：59 设置 × 19 值只能证明"单行、单设置"的行为一致，
    `depends-on` 与 `after` 的组合、重复设置、变量替换与依赖解析的交互全在覆盖面之外（`+=`
    那条 bug 就在这个洞里）。矩阵现在是 `--only settings|scenarios` 两阶段：1121 组单项 + 29
    个整文件场景（`dep+after`、`dup-dep`、`after-cycle`、`multi-error`、`repeat-scalar`、
    `plus-command*`、`var-*`、`depdir-*`、`missing-dep`、`chain-missing`、
    `bgprocess-no-pidfile`、`kill-all-on-stop-*`、`crlf`、`no-final-newline`、
    `comments-and-blanks`、`leading-space-setting`、`empty`、`only-type` 等）。
    同时按评审意见把行内空白改成逐字比较（不再 `strip()` 每行，只过滤真正的空行），并让
    白名单的 staleness/over-broad 检查按"本次实际跑过的阶段"过滤——否则 `--only scenarios`
    会把整个 settings 阶段的白名单条目误报成过期。

95. **中断停止被取消时会重新拉起进程**（上游 #603，修复于上游 `5433c9e`）：`do_start()` 在
    "STOPPING 但还能中断"这一支里，先通知 `STOPCANCELLED`，然后**继续往下走**
    `initiate_start()`——那会把状态设成 STARTING、`waiting_for_deps = true`，于是
    `bring_up()` 再跑一次。可这条分支的前提正是"进程根本没被拿下去"（`can_interrupt_stop()`
    要求 `waiting_for_deps`），所以这是把一个没停过的进程重新 exec 一遍。
    触发形状是 chain-to：`chain-to` 载入过程中共享依赖的停止被后继服务重新请求（`base` 被
    `part1`、`part2` 同时依赖），于是 base 被重复执行。按上游修复改：通知后**直接**置
    `SS_STARTED`、把 `waiting_on` 的依赖方 `dependency_started()` 掉、`waiting_on = false`、
    返回，不进 `initiate_start()`。`tests/unit/state-tests.c` 新增 `test_stopcancel1`
    （用 `bring_up` 计数断言"只执行过一次"），撤掉修复后该用例 4 条断言失败。
96. **PID 1 关机 exec 失败后的兜底只有一半**（上游 `ece7ff6`）：`execl(shutdown)` 失败后只打
    一行日志就进事件循环，缺 `sync()`（脏页可能丢）和 Linux 上 `reboot(RB_ENABLE_CAD)`
    （Ctrl+Alt+Del 被 dinit 接管了，不还给内核，箱子就只剩硬复位一条路）；`do_soft_reboot()`
    里 `sigprocmask(SIG_SETMASK, &orig_signal_mask, ...)` 之后 exec 失败，**没有恢复**调用前的
    mask——旧镜像继续跑，却带着一个它本来没有的 mask（ctrl+alt+del 因此会杀掉 dinit）。
    三条路径（主关机、SIGQUIT、soft reboot）现在都按上游补齐；soft reboot 用
    `sigprocmask(..., &saved_mask)` 保存现场、失败后恢复。这一段的可执行验证只能在 PID 1 里做
    （QEMU 用例），本机未装 qemu 时属于"看过 diff、编译通过、无自动化覆盖"，如实记在这里。

97. **在线 `enable`/`disable` 只改文件、不改运行中的服务**（上游 `cff4810` 一族）：`dinitctl
    enable` 在守护进程可达时，上游会先发 `ENABLESERVICE`/`REM_DEP`（`dependency_type::WAITS_FOR`
    + 两端 handle）把依赖加进活着的 `service_record`，再写 `waits-for.d` 符号链接；移植版把
    `dinit_conn` 直接 `(void)` 掉，只写链接。后果是"命令返回成功、守护进程不知道"，要等下一次
    reload 才生效——正是"静默降级"这一类。修法：`enable_disable_service()` 收 `dinit_conn`（离线
    传 `NULL`），在线时用 `load_service()` 拿两端 handle，新增 `send_dependency_cmd()` 按上游报文
    发 `ENABLESERVICE`/`REM_DEP` 并检查 ACK；链接创建失败时补发一次 `REM_DEP` 回滚，避免守护
    进程记着一条文件系统上看不见的依赖。`'boot'` 已启动时也按上游打
    `warning: enabling dependency for non-started service`。
    新增 `tests/dinitctl-enable-tests.sh`（meson: `dinitctl-enable-tests`，6 个用例）：核心用例
    是**行为**断言——`boot` 已启动的情况下在线 enable `foo`，再 `start boot`，`foo` 必须真的起来；
    把 `socknum` 强行改回 `-1` 后该用例失败，其余 4 个仍通过，说明它验的正是协议这一条。
    同一套里另一个用例反过来钉住 `--offline` 的语义：离线 enable 必须**不**让守护进程看到依赖
    （同样场景下 `is-started foo` 必须失败），两个用例互为对照，谁把 `--offline` 接到协议上都
    会被抓。
98. **`enable` 的符号链接目标会静默截断**：`@arg` 分支用定长 buffer 拼 `"../" + 服务名`，超长时
    `if (n >= sizeof(target) - 3) n = sizeof(target) - 4;` **截断后照样建链接**；非 `@arg` 分支的
    `snprintf(target, sizeof(target), "../%s", to)` 同样会截断。dinit 取依赖名用的是链接**文件名**
    而不是目标，所以断掉的链接不会被任何一方报错。修法：两个分支合并成一处长度检查，超长直接
    `dinitctl: service name too long for a relative link target` 并返回失败，不建链接。诚实说明：
    该分支实际上不可达——`locate_service_desc()` 要求描述文件能 `open()`，因此名字的每个分量受
    `NAME_MAX`(255) 限制，`"../" + 255 + NUL` 永远小于 `PATH_MAX`；这个检查是防御性的，测试覆盖
    的是"超长名字被拒绝且不留下垃圾条目"这一外部行为，不是该分支本身。
    顺带确认 `@arg` 的目标语义：条目名带 `@arg`（`svc1@hello`），目标驻留到 `../svc1`（参数不属于
    描述文件名），因此链接是通的；上游此处用 `"../" + to`，目标为 `../svc1@hello`——是个断链
    （上游注释也承认"the link may be broken"）。这是有意的偏离，已在用例里断言"目标必须能解析到
    描述文件"，并且与上游的退出码一致性另有用例对比。

99. **依赖深度（`dep_depth`）这条链有三处问题，叠在一起等于没有限制**。上游用它把递归限制
    在 `MAX_DEP_DEPTH`（32）。移植版的实际状态：
    - **静态加载从不初始化**：`load-service.c` 里没有任何地方设置 `dep_depth`，所有记录都是结构体
      清零时的 0。于是"深度上限"对静态加载的图根本不成立，动态增删也从一个错的基线开始算。
    - **方向不一致**：`rm_service_dep()` 取 *最小*（`if (d < new_depth)`），而传播函数
      `dep_depth_updater_process_updates()` 取 *最大*（`if (candidate > new_depth)`）。同一批代码里
      两处对同一个数字的理解相反：删一条边会把深度算成"最浅的那条分支"，加一条边却按最深的算。
    - **超限只 `return`，调用者照样 commit**：`process_updates()` 返回 `void`，超过上限时提前
      `return`，`control.c` 的调用方紧接着无条件 `dep_depth_updater_commit()`，而依赖边**在此之前
      已经插进图里**了。结果是"深度超限"这个检查除了让数字变错之外什么都不做。
    - 修法：统一成"最深分支 + 1"（`service_record_compute_dep_depth()`，跳过 `before`/`after`
      这类排序边——上游把 `after` 也算进去，会平白抬高一个只是"要晚点启动"的服务的深度）；
      `process_updates()` 改成返回 `bool`，内部改成多趟不动点（队列在遍历中会增长，上游靠
      `std::set` 的深度序保证每项只处理一次，C 版的数组没有这个保证），超过上限或趟数预算耗尽
      （有环时不收敛）都返回失败；调用方在失败时**回滚**：动态添加把刚插入的边删掉并回 `NAK`，
      动态删除恢复原深度并回 `NAK`；加载期在相位 2（此时新增的边还能撤回）检查 `> MAX_DEP_DEPTH`，
      超限直接让这个服务加载失败（`error loading: maximum recursion depth exceeded`，与上游同文案）。
    - 验证：`load-tests` 新增 `dep-depth` 用例（5 级链的深度逐个核对、菱形图必须按最深分支算成 4、
      31/32 级链可加载、33 级链被拒）；`cptests` 新增 `cptest_dep_depth_limit`（用控制协议逐条加
      32 条边、第 33 条必须 `NAK` 且边没进去、再删中间一条边让上方 16 个记录的深度整体下降）。
      三个变异各自都能让它变红：把 `compute` 改回取最小 → `load-tests` 1 条失败；`process_updates`
      超限时改成 `return true` → `cptests` 2 条失败（NAK 与"边没进去"）；去掉加载期检查 →
      `load-tests` 的 `deep33` 断言失败。
    - **与上游的有意偏离**：上游守护进程用 `min`、上游自己的 `dinit-check` 用 `max`，两者对同一个
      概念给出不同答案；这里统一取 `max`，理由是这条数字的用途是界定递归深度，取最浅分支会让
      "一条短分支 + 一条 40 级长分支"的图完全绕过限制。代价是：上游守护进程接受、而真实嵌套深度
      超过 32 的图，这里会拒绝——是响亮的拒绝，不是静默算错。
100. **`reload` 从不更新自己与上游的深度**：`update_depenencies()` 增删完依赖就直接返回，既没有
     重算本服务深度，也没有把变化传给 dependents。修法是在相位 2 之后做超限检查并写入深度，相位 3
     （删边）之后再用 updater 重算一次并向上传播；这一步失败只记 `DLOG_WARN`，因为此时图已经改完，
     深度只是元数据，不该让一次成功的 reload 变成失败。
101. **进程在 exec 状态到达之前退出，启动定时器会在空档里再拉起一次进程**。`service_child_status_change()`
     先 `sr->pid = -1`，再看 `waiting_for_execstat`：还没读到 exec 状态就直接 `return`，而"停 start
     定时器"写在 `handle_exit_status()` 里（上游 6d715d4 把它从 watcher 挪到这里，并加了
     `stop_pid == -1` 守卫，因为 bgproc 的 stop 命令还在跑时必须留着 stop 超时）。提前 return 的情形
     下那段代码根本不执行，定时器留在原处；超时若在这个空档里到期，
     `base_process_service_timer_expired()` 看到 `pid == -1` + `STARTING`，走的是"重启延时到期"分支
     ——`launch_process()`，于是 scripted 服务的启动脚本被跑第二遍。
    - **归属澄清**：这不是"漏搬 26cb0a7"。6d715d4 之后上游把 26cb0a7 的那个位置删了，改成
      `handle_exit_status()` 里的守卫形态；本移植早已是 6d715d4 之后的形态（`process_service_handle_exit_status`
      与 `bgproc_service_handle_exit_status` 里都是 `waiting_stopstart_timer && stop_pid == -1`）。
      **当前上游 master 同样有这个空档**——`service_child_watcher::status_change()` 里也没有停定时器。
      所以这是上游仍在的一个窗口，不是移植退化。
    - 修法：在 `service_child_status_change()` 的提前返回之前，按同一把守卫停定时器
      （新增小助手 `bps_pending_stop_pid()`：scripted 没有 stop 命令返回 -1，process/bgprocess 返回
      `stop_pid`）。空档里定时器不再存在，后面 `exec_status_pipe_event()` 的 `r == 0` 分支照旧
      `if (sr->pid == -1) bps_handle_exit_status(sr)` 收尾。
    - 验证：`proctests` 新增 `case_scripted_start_timer_window`——`start` → `handle_exit` →
      **在 exec 状态到达之前** `test_loop_advance(DEFAULT_START_TIMEOUT)` → 断言 `last_forked_pid`
      没变 → 再 `exec_succeeded` → `STARTED` 且 pid 仍未变 → 再推进一次时间仍不重跑 → `stop` 后
      `test_loop_active_timers() == 0`。修之前 7 条断言失败（脚本被跑第二遍，随后状态停在 STARTING）。
    - 守卫本身也有测试看住：`case_bgproc_stop_timeout_2`（stop 命令在跑、守护进程先退或后退两种顺序、
      超时必须发出两个 SIGKILL）。把守卫改成无条件停定时器 → `proc_stop_timeout_5` 2 条失败
      （stop 定时器被提前取消，等不到 SIGKILL）；把整段删掉 → 新用例 7 条失败。
102. **`dinitctl enable/disable` 会把无法确定的目标写错地方，而且报告成功**。这两个命令靠
     `find_setting_in_text()` 逐行文本扫描取 `via` / `waits-for.d` / 固定依赖判定，不跟 `@include`
     （被 include 的文件是**原地拼接**，可以设置或覆盖这些设置），也不展开变量。上游走的是完整加载器
     （跟 include、用守护进程环境 + `--env-file` 展开）。
    - 为什么不是照抄加载器：`load-service.c` 依赖大量守护端符号，把它链进 `dinitctl` 等于把
      `dinit-check` 的那套 stub 也搬过来；而 `value_var_subst()` 的语义（`$$`、`$/`、`${}`、`$1`、
      `:-` 等）独立重写一遍更容易写错。
    - 修法（有意偏离，宁可拒绝）：新增 `refuse_unscannable()`——扫描到 `@include`/`@include-opt`，
      或需要用的值里出现 `$`，就带说明失败退出，并明确提示手工加依赖或把描述摊平；`--env-file`
      给出"被忽略、不支持展开"的警告而不是静默接受。普通描述不受影响。
    - 验证：`tests/dinitctl-enable-tests.sh` 新增 `unscannable-refused`——带 `@include` 的 `boot`
      （include 里 `waits-for.d = other.d`）必须非 0 退出、消息含 `@include`、`wf.d` 下不得留下条目；
      `waits-for.d = $WFD` 必须非 0 退出且消息含 `variable reference`；纯文本描述必须照旧成功建链。
      变异（让 `refuse_unscannable()` 恒返回 false）→ 该用例失败，且失败输出正好暴露原来那个静默错位：
      它按 `wf.d` 建了链、报 `enabled`，而描述里的 include 说的是 `other.d`。
      **本条已被第 109 条取代**：拒绝合法描述不是正确的取舍，现在改成调用真加载器解析
      `@include` 与变量；`refuse_unscannable()` 与那条 `--env-file` 警告都是死代码，已删除。
103. **环境文件读到一半失败被当成读完**。`read_env_file_with_loggers()` 的循环是
     `while ((r = bp_read(...)) > 0)`：`r == 0`（EOF）与 `r == -1`（读错误）走同一个出口，
     `success` 保持 true 返回，调用方以为文件完整读到了。打开失败早有处理（缺省文件 ENOENT
     豁免、指定文件报错），只有"中途读失败"这一条漏了——部分变量已写进环境、其余静默丢失。
     上游 `fa3f407` 修的正是这一段（C++ 原版这里会抛异常终止，修完改成记一条错误）。
    - 修法：`r < 0` 时 `EINTR` 重试，其余记 `read_errno`、`success = false`、跳出循环；`close()`
      之后把 `errno` 恢复回去，让调用方能打 `strerror(errno)`。守护进程与 `dinit-check` 两处
      调用方本来就会在返回 false 时报错，所以它们不用改。
    - 验证：新测试 `tests/env-file-tests.sh`（meson `env-file-tests`）+ 新注错 shim
      `tests/read-inject.c`（`LD_PRELOAD`，按路径匹配 fd，读到第 N 字节后返回 `-1/EIO`——
      普通文件要么一次读完要么一个字节都读不到，这个分支只能靠注入到达）。四个用例：干净的
      环境文件 `dinit-check` 不报错；注入后 `dinit-check` 非 0 退出且含 `error reading
      environment file`；注入后守护进程非 0 退出、含 `Cannot read environment file` 与
      `Input/output error`、且服务**没有**被启动；干净文件下变量照样传到服务进程。
      变异（把读错误当成 EOF，即恢复旧行为）→ 后两个用例失败，失败输出正是旧行为的样子：
      `FAIL envfile/daemon-read-error: no 'Cannot read environment file' message: [  OK  ] app`
      ——服务照常启动，一句错误都没有。
104. **`before`/`after` 排序链接在 unload + reload 之后的存续没有专项测试**（评审第 2 项只说
     "没确认到同构的专项测试"，没说有错）。链接由**对方**的描述拥有：`pm-b: before = pm-a` 与
     `pm-c: after = pm-a` 在 `pm-a` 卸载时必须存续，而 `pm-a` 自己的文件只有 `type = internal`，
     重新加载不可能把它们造回来。本移植用 placeholder 承接（卸载时预分配、把 `DT_BEFORE` 依赖
     复制进去并把对方的 `dependents` 项改指向副本；`service_record_absorb_placeholder()` 在重新
     加载时接管两侧），结构上避开了上游那个"移动链表节点时迭代器越界"的错误，但一直没有测试压它。
    - 新增 `load-tests` 的 `placeholder-migration`（234 checks）：加载三者 → 卸载 `pm-a` →
      断言 placeholder 存在、`pm-b` 与 `pm-c` 的链接都改指向 placeholder 且各自只有一条 →
      重新加载 → 断言 `pm-b` 的链接指向新记录、`pm-a` 新记录拿回 `DT_BEFORE` 依赖与 `pm-c` 的
      `DT_AFTER` 依赖、`pm-c` 的链接指向新记录、集合里查 `pm-a` 得到的是新记录。
    - 写这个测试时踩了两个坑，都记在这里：`service_record_get_dependencies()` 返回**记录自己的
      数组**（不要 free），`service_record_get_dependents()` 才返回副本；卸载后 `load()` 新建的
      记录可能正好复用被释放的地址，所以"指针必须不同"不是可靠断言（ASan 先报了 use-after-free，
      改掉之后删掉那条地址比较）。
    - 变异：让 `service_record_absorb_placeholder()` 只搬依赖、不搬 dependents → 新记录
      `dependents` 为空、`pm-c` 仍指着 placeholder，2 条断言失败。

105. **epoll 事件标签 16/16 切分，FD 与 watcher id 都会被截断**（评审第 10 项，成立）。这一条
     **不是继承上游**：上游 dasynq 把 watcher 对象指针塞进 `epoll_event.data.ptr`，没有打包问题；
     16/16 切分是这次纯 C 重写自己引入的。
     - 缺陷：注册时 `ev.data.u32 = ((unsigned)fd << 16) | ((unsigned)id & 0xffff)`，分发时再
       `>> 16` 与 `& 0xffff` 拆回来。两个字段都只有一个 16 位空间，而 FD 只受 `RLIMIT_NOFILE`
       限制（本机硬上限 1048576），fd watcher id 是单调计数器、到 65536 就回绕。FD ≥ 65536 时拆
       回来的是错的号码，`fd_dispatch_id()` 的 `e->fd != fd` 检查随即把整个事件丢掉——**不报错、
       不重试，watcher 从此再也不响**。id 回绕更隐蔽：截断后的 id 可能撞上一个仍然存活的条目，
       若该条目的 fd 号恰好相同（fd 号本来就会被复用），就会**派发到别人的回调上**。
     - 可达性：`add_fd` 每次调用消耗一个 id，一次服务启动要注册就绪管道、exec-status 管道、
       日志管道等若干个，长期运行、反复重启的 PID 1 累计到 65536 次注册并不难。
     - 修法：标签改用 `epoll_event.data.u64` 的完整 64 位，高 32 位放 FD、低 32 位放 id
       （`fd_event_tag()` / `fd_event_tag_fd()` / `fd_event_tag_id()`），注册、`MOD`（disable）、
       `enable` 三处统一。评审建议"存完整 token 再查表取 FD"没采纳：两个值都本来就是 32 位
       `int`，64 位字刚好装下，查表会给热路径添一次分配与失败分支。另有一个顺带发现的坑：
       原来用 `events[i].data.u32 = 0` 做"已按 signalfd 处理"的墓碑，而 fd 0 + id 0 编码出来正好
       也是 0——**stdin 上的 watcher 会被当成已处理吞掉**。改成局部的 `bool handled[]` 数组。
     - 验证：新单元测试 `tests/unit/event-loop-tests.c`（meson `event-loop-tests`，35 checks）：
       标签回环覆盖 (0,0)/(65535,65535)/(65536,65536)/(70000,100000)/(524288,INT_MAX) 并断言
       两对不碰撞；真实 fd 70000（`setrlimit` 抬软上限 + `dup2` 挪管道）必须收到事件、回调看到
       的号码必须还是 70000；fd 0 + id 0 也必须收到。跑不起来时（抬不动 `RLIMIT_NOFILE`）打印
       SKIP 而不是假装通过，标签回环那组仍然生效。变异（改回 16/16）→ 5 条失败，其中
       `high-fd: callback fired 0 times for fd 70000` 正是"事件被静默丢弃"。
106. **信号 watcher 在回调期间被注销，同信号的其它 watcher 被跳过**（评审第 9、11 项，成立）。
     分发是 `for (i = 0; i < signal_count; ++i) if (signals[i].signo == signo) cb(...)`，而
     `remove_signal()` 用"尾元素覆盖删除位"压缩数组：回调注销自己（或注销更早的 watcher）时，
     尾部 watcher 被挪到一个循环已经走过的下标，`i++` 之后永远看不到它——**这次投递它被静默丢掉**。
     三个 watcher 中间那个注销前面的同理。
     - 现状说明（不夸大）：守护进程目前只注册 SIGTERM/SIGINT/SIGQUIT/SIGUSR1，每个信号一个
       watcher、启动期注册一次、从不注销，所以**今天没有触发路径**；这条是下次谁往回调里加
       "按需加/撤信号 watcher"就会踩的陷阱，和上游无关（dasynq 有自己的链表遍历保护）。
     - 修法：分发改成按 watcher id 递增扫描（id 单调不复用，注销不会移动别人的 id），并用进入
       时抓的 `signal_next_id` 上界把"回调期间新加的 watcher"排除在本次投递之外——新 watcher 从
       下一次信号开始收。回调返回后不持有任何指向数组的指针，`realloc`/注销都安全。
     - 验证：同一测试文件里五个用例：自注销时后面的 watcher 仍收到；中间 watcher 注销后面的
       （后面的不得收到、前面的不得被重复投递）；回调里新增 watcher 本次不得收到、下一轮必须
       收到；同一信号连续两轮各收一次。变异（改回按下标遍历）→ 4 条失败，其中
       `watcher behind a self-removing one fired 0 times` 与 `watcher added during dispatch
       fired early` 正是评审预测的两个症状。
107. **timer 回调期间注销/新增 timer 的时序**（评审"下一步"提到的 timer heap 方向，复查结论是
     已经正确，补测试锁住）。`timer_queue_dispatch()` 先把到期条目从堆里摘掉、修好堆序、重新
     arm 定时器，然后才调回调，所以回调里注销别的 timer 或新加 timer 都不会破坏排水循环。
     新增 `case_timer_reentry`：10 ms 的 timer 在回调里注销 400 ms 的那个并新加一个 20 ms 的，
     断言被注销的永不触发、新加的按时触发、堆序仍然合法（`dinit_event_loop_timer_heap_is_valid()`）。
108. **子进程 watcher 的删除与遍历组合**（评审第 12 项，评的是"这里反而做对了"，复核属实）。
     `signalfd_callback()` 里 SIGCHLD 排水循环是 `for (i = 0; i < child_count; )`，命中退出时
     **先**把尾元素挪进当前下标、**再**调回调、**不**递增 `i`，因此搬下来的元素还会被检查，
     回调里重新注册同一个 pid 也不会让它留在数组里重复触发。未改动，这不属于缺陷。

109. **`dinitctl enable/disable` 改为加载器级解析**（用户指令："enable/disable 的加载器级解析，
     这个必须有"，直接否掉了上一轮"宁可显式拒绝"的取舍）。上一轮把 `@include` 与含 `$` 的值
     一律拒绝，理由是"文本扫描看不穿 include，指标值写进错目录还报成功"。这会拒掉完全合法的
     描述，和管理器本身的语义不一致。现在改成调用真加载器：
     `src/service/load-service.c` 新增 `load_service_for_enable()`（`load-service.h` 同时导出
     `enable_lookup_info_t`），它用 daemon 自己的 `process_service_line()` 解析——因此
     `type = nonsense` 这类只有 daemon 会发现的错误也在这里被发现——并在同一条 line 回调上
     收集 `waits-for.d`（第二个即报 multiple）、`depends-on`/`depends-ms`/`waits-for` 里等于
     目标名的值（报固定依赖），`@meta enable-via` 走 meta 回调。变量解析用调用方给的环境：
     在线取守护进程环境（`get_remote_env()`），离线读环境文件；include 用
     `open_parent_dir_fd()` 的相对目录解析，和 daemon 一致。
     同时删掉了上一轮的死代码：`--env-file` 的"被忽略"警告（该选项**在 dinitctl 里根本不存在**，
     上游也没有）、`find_setting_in_text()`/`text_has_include()`/`refuse_unscannable()`。
     `dinitctl.c` 里那份与共享头同名的 `service_dir_opt_t` 也删了——它的
     `service_dir_opt_build_paths()` 是空实现，导致不带 `-d` 时 enable/disable 永远
     "could not locate service file"；改用 `src/daemon/options-processing.c` 的真实实现。
     踩坑：`enable_lookup_info_t` 的 `waits_for_d`/`enable_via` 所有权在调用方（`to_scan.enable_via`
     移交给 `from_alloc` 后忘了置 NULL），造成 double free，测试表现为 exit 134 且链接路径是垃圾
     字符串；`from_scan.waits_for_d` 同样问题，已改为一并置 NULL 后再 free。
     验证：`tests/dinitctl-enable-tests.sh` 8 个用例全过（含新增 `loader-parse` 六子场景与
     `online-env-expand`），全套 `meson test --no-suite long` 17 过 1 skip，`-Dwerror=true` 与
     ASan/UBSan 下同一套用例全过。

110. **soft reboot 重新 exec 自己的路径与安装布局不一致**（评审对应上游 `8fbebd2`）。`dinit` 用
     `BINDIR/dinit` 重新 exec 自己、用 `SBINDIR/shutdown` 执行关机程序，这两个宏此前只由
     `src/mconfig.h` 的默认值决定（`/usr/bin`、`/usr/sbin`），而 `meson install` 装到
     `<prefix>/bin`、`<prefix>/sbin`。默认前缀 `/usr/local` 下二者不同：装进去的是
     `/usr/local/bin/dinit`，软重启找的是 `/usr/bin/dinit`。评审说的是"配置与运行时路径不一致"，
     成立；它没说的是上游那处修复本身（BINDIR/SBINDIR 互换）也没覆盖 Meson 前缀。
     - 修法：配置阶段用 `prefix / bindir`、`prefix / sbindir` 生成 `dinit-paths.h`
       （`configure_file` + `-include`，抢在 `mconfig.h` 的 `#ifndef` 之前），`dinit` 显式装进
       `bindir`、`shutdown` 显式装进 `sbindir`。踩坑：`-DBINDIR="/usr/local/bin"` 这种写法会把
       引号留进宏体（二进制里变成带引号的字符串），所以改成生成头文件。
     - 验证：新增 `tests/install-path-tests.sh`（meson `install-path-tests`）比对二进制内的目录
       字符串；默认前缀与 `-Dprefix=/opt/dinit` 各测一遍，`meson install --destdir` 的落点与
       二进制里的路径逐字一致（`/opt/dinit/bin/dinit`、`/opt/dinit/sbin/shutdown`）。
       **未验证**：软重启真正重新 exec 的行为——本机没有 QEMU，属 PID 1 路径。
111. **`fill_environment_userinfo()` 用 512 字节定长缓冲拼 `USER`/`HOME`/`SHELL`**（评审判"中"，
     成立，且**是我们自己引入的**，不是上游 `bfff8c8` 那个 UID/GID 位数问题）。`pw_dir`/`pw_shell`
     来自用户数据库，没有长度上限，`snprintf` 的返回值又没检查，超长时静默截断——`HOME` 被截断
     会让服务拿到错的家目录，且没有任何告警。上游用 `std::string` 动态构造，不会截断。
     - 修法：新增 `environment_set_var_join(env, name, value)`（按需分配 `name=value`），`USER`/
       `LOGNAME`/`HOME`/`SHELL`/`UID`/`GID` 全走它；UID/GID 只在 `char[48]` 里格式化数字。
     - 验证：`envtests` 新增 `case_set_var_join`——4000 字符的值必须整段出来（长度与内容逐字节比
       对），且环境持有的是副本（改写调用方缓冲不影响）。评审提到的"UID/GID 数字 512 够用"
       复核属实：uid 最大 2^32-1 只有 10 位。
112. **watcher ID 计数器是有符号 `int` 并用 `++` 递增**（评审"另一个值得注意的边界"，成立）。
     四个计数器（`fd_next_id`、`timer_next_id`、`child_next_id`、`signal_next_id`）到 `INT_MAX`
     后递增是有符号溢出，属未定义行为；上一轮只解决了 epoll 标签的位宽，没管计数器本身。
     - 修法：计数器改 `unsigned` 并用统一分配器
       `dinit_event_loop_alloc_watcher_id()`（`*next & 0x7fffffff`，跳过 0，回绕后被占用的 ID
       跳过，`live + 2` 次内找不到就返回 `DINIT_WATCHER_INVALID`）。**连带的真缺陷**：信号分发
       原本用 `id_limit = signal_next_id` 做"信号到达时已注册"的上界、用 ID 递增序做遍历顺序，
       一旦 ID 回绕，两条都会错——所以 signal entry 增加 64 位 `seq`，遍历顺序与上界都改用 `seq`
       （ID 仍是对外句柄）。
     - 验证：`event-loop-tests` 从 35 涨到 79 checks，新增 `case_id_counter_wrap`：从
       `0x7fffffff` 下一个必须是 1、从 `0x80000000`/`0xffffffff` 出发 32 次全部为正、回绕后
       跳过已占用 ID、不一致输入报 `DINIT_WATCHER_INVALID`。
113. **capabilities 配置拼写错误（`SUPPORT_CAPABILITIES`）未继承**（复评属实）。上游配置脚本里
     `SUPPORT_CAPABILITIES=1` 拼错成 `CAPABILITES`，本移植仓用 Meson 单独探测
     `sys/capability.h` + `-lcap`，探测通过才定义 `SUPPORT_CAPABILITIES=1`。评审顺带提的
     "`mconfig.h` 默认 1，将来绕开 Meson 直编可能不一致"——不是缺陷：那种情况下会缺头/缺符号，
     编译或链接阶段**大声失败**，不会静默跑出错误行为。未改动。
114. **`dinitctl enable/disable` 只把依赖塞给守护进程、不看结果**（评审第 5 项，成立，第 9 轮遗留）。
     守护进程侧的 `CP_CMD_ENABLE_SERVICE_V7` / `CP_CMD_REM_DEP_V7` 早就实现了（回包是"依赖是否
     存在/删除"一个字节 + 完整 v6 状态包），但 `dinitctl` 仍然发旧的 `ENABLESERVICE`/`REM_DEP`、
     收到 `ACK` 就返回：于是 `disable` 在目标还停着的时候就打印"已禁用"，`enable` 也不报启动失败。
     现在按协议版本选命令，把回包里的 `current`/`target` 状态取出来：`enable` 时若目标是
     `STARTED` 且尚未到达，就等到启动完成（失败则退出码非 0）；`disable` 时若目标不再是
     `STOPPED`（还有别的依赖者）就明确提示 "disabled service is not stopping"，否则等到真正停下。
     旧协议（<7）没有这个回包，退化成单独发一次 `SERVICESTATUS` —— 这条兼容分支不能靠"我们的守护
     进程永远是 v7"蒙过去，所以加了一个**仅测试用**的 `DINITCTL_CP_VERSION_MAX`：协议本身没有
     "客户端报版本"的字段，这个变量在客户端侧把协商结果压低、改用旧命令说话，让分支真的被执行。
     两个新用例（`disable-waits-stop`、`disable-waits-stop-v6`）+ 一个（`disable-not-stopping`）；
     去掉等待 → 前者 16 ms 返回并红；把状态包偏移写错一位 → 只有 v6 用例红。
115. **S6 readiness 通知的换行判定，测试对它不敏感**（评审第 4 项，代码本就正确，缺的是断言）。
     `proc-service.c` 里已经是 `memchr(buf, '\n', r)`，但上游的 `proc_notify_start` 一次喂
     `"ok started\n"`，换行判定被换掉也照样过。改成三段喂（`"ok"` → `" started"` → `"\n"`），
     每段后断言仍是 `SS_STARTING`：把判定换成 `r > 0` 会红 2 条。proctests 849 → 851 checks。
116. **上游 0.23.0 的五条"疑似继承"逐条复核，结论是都没继承**（评审第 1、2、3、6 项）。
     不是靠"看起来像"，而是靠（a）对着 `dbc69d7`/`5409175`+`6c13ff4`/`9dd8343`/`d24e6f9` 的 diff
     逐行读代码，(b) 上游为这些修复加的测试**早已在移植侧存在**：
     - 重复启动（`dbc69d7`，slist 实现 bug）：`dinit-ll.h` 里空表自指、`is_queued` 用
       `next != nullptr`、`pop` 判单元素，都是修复后语义；上游同一条提交加的 `test_sll`
       （三元素后进先出 + `is_queued`）在 `state-tests` 里逐条对应。
     - 停止服务时依赖被忽略（`5409175`）：`service_record_stop_check_dependents()` 判的是
       `from->service_state != SS_STOPPED && !waiting_on`，不是 `holding_acq`。
     - 用户强制停止时 dependent 的 stop reason（`9dd8343`）：`service_record_stop_dependents()`
       取 `stop_reason == NORMAL ? NORMAL : DEPFAILED` 并置 `desired_state = SS_STOPPED` 后
       `forced_stop()`；上游给 `basic_test3` / `test_release_from_failed` 加的停止原因断言
       （NORMAL/NORMAL/NORMAL 与 FAILED/NORMAL/DEPFAILED）在 `state-tests` 里也有。
     - soft+hard 依赖的停止顺序（`6c13ff4` / #591）：上游新加的 `test_order4` 已在 `state-tests`
       的 `order4` 里。
     - `waiting_for_deps` 可靠化（`d24e6f9`）：`execute_transition()` 两侧都已经是
       `if (!waiting_for_deps || ...)`。
     也就是说这一轮的实质缺口只有第 114 条那一处；其余是"评审提出的疑虑成立、但结论是不存在"。
117. **`dinitctl disable` 的文件系统侧失败会留下不一致状态**（评审第 4 条，成立）。原顺序是"先告诉
     守护进程、再删链接"：`unlink` 失败时链接还在盘上，但守护进程里的依赖已经删了——服务当场被停，
     而用户看到的是一行错误；下一次开机链接又把服务拉起来。上游在这种情况下只补一句
     "service was disabled for now; persistent disable failed."，状态照样不一致。
     改成**先做文件系统侧**：`enable` 先建链接、`disable` 先删链接，失败就到此为止（什么都没变，
     不会为一个没发生的 enable 去启动服务）；文件系统侧成功、守护进程拒绝（循环依赖/状态不对）时，
     再把链接建/删回去，并说明原因。任何失败路径结束时，运行时图和磁盘描述的是同一件事。
     两个新用例 `disable-fs-failure` / `enable-fs-failure` 用 `chmod 555` 制造 `unlink`/`symlink`
     失败：旧顺序下 `disable-fs-failure` 会因为"服务被停掉了"而红。
     这是**故意偏离上游**的一处（上游选择"部分生效 + 提示"，这里选择"要么全做要么全不做"），
     已写进 `README.md` 的 Known differences。
118. **restart limit 的边界此前没有任何自动化用例**（评审"下一轮建议"里点名的第一条）。代码侧核对
     上游 `34695ad` 的四个 hunk——`handle_unexpected_termination()` 里先 `check_restart()` 再
     `force_stop`、且重启走 `stopped()` 而不是直接 `initiate_start()`；计数在
     `base_process_service_restart_ps_process()` 里加、检查时不加；新区间把计数清零；
     `stopped()` 里 `service_state = STOPPED` 只在"不重启"分支——移植侧**四处都已经是修复后写法**。
     缺的是"边界"本身没被断言过：补 `proc_restart_limit`（count=2 + 10s 区间，第三次意外退出
     直接 STOPPED）。变异验证：把 `>=` 改成 `>`，整个 proctests 红 19 条（这条限制在重启、
     依赖失败、secondary 失败多条路径上都是承重的）。

119. **"重启中、还在等 dependent 停稳时进程自己死了"这条路径不查 restart limit**（第 13 轮评审，成立；
     上游同样如此，属于**故意偏离**）。场景：`service_record_restart()`（`force_stop`）让 A 进入
     `SS_STOPPING`，A 有硬 dependent D 还在跑 → `waiting_for_deps = true`、目标仍是 `SS_STARTED`；
     此时 A 的进程**在收到停止信号之前**就退出了 → `process_service_handle_exit_status()` 的
     `SS_STOPPING` + `waiting_for_deps` 分支直接 `stop_reason = TERMINATED; stopped()`，
     `bring_up()` 走 `start_kind == SVC_START_AUTO_RESTART` 重启。`check_restart()` 在上游只从
     `handle_unexpected_termination()` 和两处 smooth-recovery 调用，**这条路径不查**，
     于是已经到达 `restart-limit-count` 的服务会被多重启一次（老进程早已退出，但新进程照样 fork）。
     评审说"继承了上游已修缺陷"不准确（`798e037` 修的正是这个分支，移植侧与之逐字一致），
     但"这条路径不查限制"在效果上成立：一次不符合 limit 的重启确实会发生。
     改法：该分支在 `stopped()` 之前调用 `process_service_check_restart(ps)`——到达上限时它把目标
     状态清成 `SS_STOPPED`，`stopped()` 于是走"不重启"分支，停止流程正常结束。
     新用例 `proc_restart_limit_while_stopping`（A = process + `ARM_ALWAYS`、restart-delay 0、
     count=1/interval 10s；D = process + `DT_REGULAR` 依赖 A；白盒把 `restart_interval_time`
     设成 `dinit_event_loop->now`、`restart_interval_count = 1`）：修复前 `A` 直接回到
     `SS_STARTING`、且 fork 了新 pid；修复后 `A` 停在 `SS_STOPPED`、`last_forked_pid` 不变、
     无残留 timer；被连带 force-stop 的 D 拿到的是 `SRD_DEPRESTART`（"硬依赖在重启"），
     A 最终不重启并不会改写这个原因，D 按自己的目标状态重启并等 A。变异：删掉这一行 → 该用例
     3 条断言红（proctests 866 → 887 checks）。
     **这是对上游的一处刻意改进**，已写进 `README.md` 的 Known differences。

120. **`prepared-by` 与 restart-limit / failure-conditions / 多依赖的组合此前只有单项测试**（第 14 轮评审，
     结论是"测试不足"而非"已知 Bug"——这个判断对）。补了四个用例，全部先跑出实际行为再写断言：
     - `prepared_by_restart_limit`：主服务已经用完 `restart-limit-count` 时意外退出 → 不重启（`SRD_TERMINATED`），
       它作为 dependent 先停，准备服务照常跑 cleanup，结束后无残留 timer。修复前的行为是"继续重启"，
       这正是第 13 轮那条限制检查的延伸。
     - `prepared_by_start_fail`：prepare 命令失败 → 主服务拿到 `SRD_DEPFAILED`、一个进程都没多 fork。
       变异：把 `DT_PREPARED_BY` 从 `service_record_failed_to_start()` 的传播 switch 里去掉 →
       主服务停在 `SS_STARTING`/`SRD_NORMAL`，2 条断言红。
     - `prepared_by_two`：一个服务挂两个 `prepared-by`。启动时两个准备服务各跑一次 prepare，主服务最后起来
       （3 次 fork）；自动重启时两个都 cleanup、都重新 prepare、主服务再起来（+5）；最后停止时两个都 cleanup。
       变异：`service_record_stopped()` 里不再 restart `DT_PREPARED_BY` 依赖 → 旧用例 `prepared_by_restart`
       先红，本用例跟着红。
     - `prepared_by_cancel_restart`：重启 delay 还没到期就手动停止 → 主服务直接 `SS_STOPPED`、
       准备服务补一次 cleanup，**时间推进 5 秒后没有任何新 fork、没有 timer**（"不留孤立的 prepare 重启"）。
121. **`prepared-by` + `smooth-recovery` 是语义冲突，但两边都静默接受**（第 14 轮评审，成立；建议是
     "至少让用户知道"）。`smooth-recovery` 原地重启进程、服务从不进入停止状态，因此 `prepared-by` 要求的
     "重启前重新准备"不会发生——上游在文档里写了这条交互，但加载器与 `dinit-check` 一句话都不说。
     这里选择在 **`dinit-check` 里告警**：`Warning: Service 'x' has 'smooth-recovery' and is prepared by 'y';
     smooth recovery restarts the process without stopping the service, so the preparation step will not be
     re-run.` 守护进程行为一点没变（不拒绝、不降级），退出码仍是 0——这条是"告知语义冲突"，
     不是"禁止配置"，上游也只是建议不要这样配。
     新脚本 `tests/prepared-by-check-tests.sh`（5 个断言组：两条一起 → 有告警且退出 0；只有 prepared-by →
     无告警；只有 smooth-recovery → 无告警；参考实现同场景**不告警**（证明这是刻意偏离）；守护进程照样接受）。
     已写进 `README.md` 的 Known differences。
122. **第 14 轮另外三处"疑似继承"的复核结论：都不成立**（评审自己在截图里也标注为"未发现继承"，
     这里补上证据，免得下一轮重复查）：
     - stop command 与主进程的停止超时（上游 `6d715d4827` / `4da302fe90`）：`process_service_handle_exit_status()`
       只有在 `stop_pid == -1` 时才取消停止定时器，`process_service_handle_stop_exit()` 在主进程仍存活且受监控时
       不提前判定停止；上游为两个子进程退出顺序加的 `case_proc_stop_timeout_2` 至 `_5` 早已移植。
     - smooth recovery 之后没收到 readiness 就退出（上游 `2d9f9076`）：`ready_notify_event()` 要求换行才算 READY，
       `handle_exit_status()` 在 `doing_smooth_recovery` 期间再退出会走 `base_process_service_hard_failure()`；
       `case_proc_smooth_recovery6` / `6a` 覆盖。
     - `consumer-of` 自引用：评审说"只看到静默忽略，建议补充拒绝"。实测**早就显式拒绝**：
       `dinit-check`/加载器都输出 `service cannot be its own consumer`（`load-service.c:2241`），
       并且 `tests/consumer-of-tests.sh` 的第 1 个用例就是它，参考实现同一句话。这条是误判。

123. **`runs-on-console` 与 `shares-console` 同时为真：`options` 三模式的互斥关系漏了一行**（第 15 轮评审唯一
     成立的"真缺陷"）。上游 `load-service.h:2397-2411` 把三个控制台选项当成一组互斥模式：置
     `runs-on-console` 时**会**把 `shares_console` 清掉，置 `shares-console` 时清掉 `runs_on_console`，
     `starts-on-console` 两者都清。移植侧 `apply_onstart_flag()` 的 `runs-on-console` 分支只置了
     `runs_on_console = true`，没清 `shares_console`，于是 `options = shares-console runs-on-console`
     会让 `in_foreground`（`proc-service.c:1377` 按 `shares_console` 决定）与"保留控制台"同时成立——
     结果是外前台服务被错误地当成需要终端控制权的进程。已按上游补上那一行，注释里引用了上游行号。
     同时发现第二层问题：旧实现把 `options` 解析进一个临时 mask 再 `|=` 回记录，**无法表达"后写的模式
     清掉先写的模式"**；`=` 分支更是整体覆盖，会丢掉前面行累积的非控制台标志（上游是把每个词直写记录、
     永不清零）。现在 `handle_onstart_flags()` 改成"从 `s->onstart_flags` 拷贝 → 逐词应用 → 全部合法才
     写回"：`=` 与 `+=` 都累积，顺序决定互斥结果，一个未知词让整条描述失败（与上游"整行失败"一致）。
     `+=` 对 `options` 两实现都不支持（上游表 `supp_plus_assign=false`），已实测双方都报
     "cannot use '+=' with setting 'options'"。新用例 `case_console_options()`（cons1～cons6）：
     正反两种顺序、`+=` 必须失败、`shares-console starts-on-console`、两行 `=` 累积 `starts-log` +
     `shares-console`、未知词致整条失败。
124. **`@meta enable-via` 不接受参数化 holder——评审说反了，但移植侧原本真的有问题**（第 15 轮评审第 1 条
     主张"上游接受 `holder@inst`，移植侧漏了"）。实测：上游 `get_enable_via()` 用 `read_config_name` 读值，
     遇 `@` 截断后残留字符 → 报 `'@meta enable-via' argument missing or malformed`；显式
     `dinitctl --from holder@inst` 上游同样拒绝，文案与移植侧逐字一致
     （`cannot enable/disable from a service with argument`）。反而是**移植侧原本会接受**
     `enable-via holder@inst` 并把链建到 base 描述的 `waits-for.d` 上——等于静默丢掉参数，
     而且语义上也无法按实例区分。`@meta enable-via = holder` 还会报出误导性的
     `could not locate service file for service '= holder'`。已加 `enable_via_name_is_valid()`
     （裸服务名，`[A-Za-z0-9._-]`，首字符非数字/`-`/`.`），失败文案
     `invalid '@meta enable-via' setting: malformed service name`；两侧对 `hold@inst` 与 `= hold`
     现在都拒绝。`case_loader_parse` 里新增两段断言（并且必须确认 `hold.d` / `wf.d` 都没留下半成品条目）。
125. **在线 `enable`/`disable` 没有走 `QUERYSERVICEDSCDIR`，会改错目录树**（第 15 轮评审，成立）。协议命令与
     `get_service_description_dir()` 早就有了，但 enable/disable 只在本地 `service_dir_opts` 里找描述文件：
     dinit 用另一个 `-d`（或相对 `-d`、相对守护进程 cwd）启动时，`dinitctl` 会按自己的目录去改，
     守护进程读到的却是另一棵。已重构 `enable_disable_service()`：在线时先 `load_service(to)` →
     `locate_service_desc_online()`（新 helper：`QUERYSERVICEDSCDIR` 拿目录再拼 base 名）→ 解析
     `@meta enable-via` → `load_service(from)` + 非 STARTED 警告 → 用同样方式定位 `from` 的描述文件；
     离线仍走本地目录。顺序也与上游一致（先 `to`、后 `from`）。新用例 `case_online_uses_daemon_dir()`：
     守护进程用 `$d/svc`，`dinitctl` 故意给 `-d $d/elsewhere`，断言链落在 `$d/svc/wf.d/foo`、
     `elsewhere/wf.d` 为空、且 boot 已启动后 foo 真被拉起（只有协议侧生效才会发生）。
126. **`service@arg` 跨依赖 / 跨 `@include` 的参数语义：机制没缺，评审的判断（"组合测试不足"）成立**。
     逐项实测：`tpl@bar` 里 `depends-on = dep-$1` 只做名字替换 → 依赖是普通服务 `dep-bar`，
     **不继承参数**（`load_reload_inner()` 里依赖一律以 `service_arg=nullptr` 加载）；`dep-bar` 内部再用
     `$1` 会失败，报 `missing value in argument substitution`，与参考 `dinit-check` 逐字一致；
     要按实例的依赖必须显式写 `depends-on = dep@$1` → 得到 `dep@bar`（两侧一致）；`@include inc-$1`
     的 include 内 `$1` 由父描述的参数解析（两侧一致）。已固化为 `case_service_arg_deps()`
     （`argtpl@bar`、`argtpl2@bar`、`argtpl3@bar` 必须装载失败、`argtpl4@bar` 经 `@include`）。
127. **`cptests` 不能注入"半包"**（第 15 轮评审建议，成立）。新增 `cptest_split_packets()`：用真实
     socketpair 把一条 `FINDSERVICE` **逐字节**喂进去并 `pump`，断言"包未完整时绝无任何回包、最后一个
     字节到达才出现唯一回包"；再测"两条命令同一流、切点在第二条的长度字段中间"。变异验证：
     `control.c` 的 `rbuf.length >= chklen` 改成 `>= 1` → 该用例直接挂死（读到半包就解析）。
128. **`dinitctl` 命令/选项全表对照，并由此揪出一个一直存在的真实客户端缺陷**。用
     `grep -o 'strcmp(argv\[i\], "..."'` 分别抽取上游 `dinitctl.cc` 与移植 `dinitctl.c` 后 `diff`：
     **50 项完全一致**（21 条命令 + 全局/命令选项 + 依赖类型别名），协议命令枚举 `CP_CMD_*`
     与上游 `cp_cmd` 也是 0..30 一一对应。但按实例名实测时发现：`dinitctl start tpl@one` /
     `status tpl@one` / `is-started tpl@one` 全部 **rc=1 且零输出**，守护进程日志里连一条记录都没有，
     而参考实现同一目录下成功。根因有两处，都在移植侧：
     - 守护进程 `control_validate_service_name()` 只接受 `[A-Za-z0-9._-]`，遇到 `@` 直接回
       `CP_RPLY_BADREQ` 并标记断连——**所有实例名请求在协议层就被拒了**（`dinitctl start svc@arg`
       这种文档里主推的用法根本用不了）。上游 `validate_service_name`（`load-service.h:437`）只拒绝
       空串、首字符 `.`、首字符 `@`。
     - 客户端 `check_load_reply()` 对 `BADREQ` 落进 `else { return 1; }`，一句话都不打印；上游是
       `throw dinit_protocol_error`，由 `main` 打印 `protocol error`。
     已把名称校验改成上游文档化的规则（`@` 前限 `[A-Za-z0-9._-]`，`@` 后任意；首字符不得为 `.`/`@`；
     容忍尾部 `@` 空参数，与上游行为一致），并给客户端补了 `BADREQ` 分支
     （`daemon rejected the request (bad request)`）与兜底 `protocol error`。
     这条同时解释了此前 `CONVERSION-REPORT` 里"`enable svc@arg` 链接目标"那个差异为什么存在：
     实例名从来没有在协议层真正打通。新用例 `cptest_instance_names()`（`no-such@inst` → NOSERVICE 而不是
     BADREQ、`no-such@` 同理、`t/e`/`..`/`.hidden`/`@inst`/`with space` → BADREQ 且断连）与
     `case_online_instance_name()`（`start arg@hello` → `is-started` → `status` → 另一个参数是另一个实例
     → `$1` 真的被代入进程命令、`seen.txt` 内容为 `hello`）。变异验证：把名称校验改回旧版 →
     cptests 10 处失败、`enable/inst-name` 失败且客户端这时才打印出 `daemon rejected the request`。

129. **分配失败（OOM）路径此前只被读过，从未被执行过**（第 15 轮评审的总体建议、§5 长期挂账项）。全树直接用
     `malloc`/`strdup`，没有分配器钩子，所以"容量先分配、失败就回滚"这类代码从来没在失败条件下跑过。
     本轮加了外部注入点而不是改全树：`tests/unit/failalloc.c` 编成 `libfailalloc.so`，用 `LD_PRELOAD`
     只对测试进程生效，导出 `failalloc_arm(n)`——**从此刻起的第 n 次分配返回 NULL，且只返回一次**。
     "只失败一次"是关键：失败之后分配器恢复正常，于是同一个场景里既能验证"操作失败得干净"，也能验证
     "失败之后对象图还能继续用"。
     新测试 `tests/unit/oom-tests.c`（`meson test oom-tests`）先跑一遍无注入基线（并借它数出整个序列的
     分配次数，当前 503），然后**对每一个分配点各起一个子进程**逐一注入，场景是：
     `chain`（internal，`depends-on = a`、`waits-for = b`）加载 → 重载被消费的 `b` → 卸载 `a`（生成
     placeholder 接管输出管道与消费者）→ 重新加载 `a` → 动态 `add-dep` / `rm-dep`。每个子进程结束时检查
     三条不变式：记录不为 NULL、每条记录有名字、每个 `service_dep` 的 `from`/`to` 反向指针与持有者一致；
     崩溃用 `SIGSEGV` 处理器打栈后原样重抛（父进程报"died from signal"）。
     第一次跑：**503 个注入点里 42 个崩溃或留下不一致图**（其中 10 个是 SIGSEGV）。这正是"从来没执行过"
     的代价。
130. **`daemon_settings_init()` 的 `strdup` 失败被忽略，随后整条路径拿着 `name == NULL` 走下去**
     （OOM 注入点 8，SIGSEGV）。`settings->name` 是记录的键、每条诊断的 `%s`、最后还要再 `strdup` 一次交给
     `service_record_init`，所以名字为 NULL 时崩在 `strdup(NULL)` 里而不是干净失败。
     改为返回 `bool`，三个调用点（`load_reload_inner`、`dinitctl enable` 的 `load_service_for_enable`、
     `dinit-check` 的加载）分别按各自语义处理：加载失败计入 `load_description_errors()` 并留下
     "out of memory" 作为首个错误，enable 的解析直接失败，检查器返回 `CHECK_LOAD_NOT_FOUND`。
131. **`service_record_init()` 的名字拷贝失败会造出一个"无名记录"，而查找是按名字做的**（OOM 注入点
     279/344/401/446/494，SIGSEGV）。`find_service_internal()` 直接 `strcmp(service_record_get_name(...), name)`，
     名字为 NULL 立刻段错误。两处一起改：
     - `service_record_init()` 返回 `bool`，失败时记录仍是 `ST_PLACEHOLDER`/`SS_STOPPED` 的无害初值；
     - `create_service_from_settings()` 在类型分发之后统一检查：名字为空就 `service_record_destroy_record()`
       掉这条记录并按 OOM 报错返回，绝不把无名记录带进依赖解析；
     - `create_placeholder()` 同样检查，失败时不把 placeholder 放进 service set（否则它永远不会被再次
       找到、也不会被释放，却仍指向被迁移的依赖）；
     - `find_service_internal()` 对 NULL 名字做防御性跳过（正常路径不会再有这种记录，这一层只是保证
       一个漏网的记录不会变成崩溃）。
132. **`env_map` 的表分配失败会让 `environment_build_from_parent()` 解引用 NULL**（OOM 注入点
     344/446，SIGSEGV，栈落在 `env_map_table_rehash` 第一行）。`env_map_init()` 分配表失败时
     `var_map_opaque` 保持 NULL，而 `environment_build_from_parent()` 有两处直接
     `env_map_table_insert(m, ...)` 不看返回值。`env_map_table_insert()` 现在对 `t == nullptr` 直接返回
     false，两处调用点按该函数既有的失败约定处理（释放并返回空 map——OOM 下服务环境为空，与
     "变量一律未定义"的既有降级一致）。
133. **重载失败时"消费者 → 生产者"的单向链接没有回滚**（剩余 29 个 OOM 注入点，全部是同一处缺陷，
     尚未修）。场景：`b` 消费 `a`，重载 `b` 在中途失败——新记录 `b'` 已经写了 `a->log_consumer = b'`，
     失败清理 `service_record_destroy_record(b')` 又会把 `a->log_consumer` 清成 NULL，但**旧记录 `b`
     的 `consumer_for` 仍指向 `a`**，两个方向的链接从此不对称。后果在随后卸载 `a` 时暴露：
     `service_record_get_log_consumer(a)` 为 NULL，`service_set_unload_service()` 认为没有管道要接管，
     于是**不建 placeholder**就删掉 `a`，而 `b->consumer_for` 变成悬空指针。
     `oom-tests` 把这类点标成 `known-inconsistent` 并有一个上限（当前 29）——上限只能往下调，
     也就是"修好一个就改小这个数"，同时任何新的不一致点都会让它变红。修法是把消费者链接的建立
     挪到重载的最后一步，或在每个失败返回点恢复旧链接；两条路都要过一遍 `load_reload_inner()` 里
     六个失败出口，留到下一轮做。
134. **第 16 轮评审的两条"功能差异"结论：一条已经不成立，一条是误判**。评审列表里仍写着
     "`@meta enable-via` 的参数化 holder 查找仍有功能缺口"和"在线 enable/disable 的服务描述目录查询
     与上游机制不完全相同"。前者实际是**上游本来就拒绝** `holder@inst`（`read_config_name` 遇 `@` 截断后
     残留即 malformed），移植侧第 15 轮起也已拒绝，两侧一致；后者第 15 轮已改成走 `QUERYSERVICEDSCDIR`，
     由 `case_online_uses_daemon_dir()` 钉住。两条都是上一轮评审写了、这一轮没核对的旧结论。
135. **第 16 轮评审列的五个上游 Bug：逐个核对，均未继承（结论一致，证据补在这里）**：
     - `f719305`（offline enable/disable 带 `service@arg` 时缓冲区越界/OOM）：上游是在
       `find_service_desc()` 里用错误的长度构造 `string_view` 交给 `combine_paths()`。移植侧没有
       `string_view`，`locate_service_desc()` 用 `strchr(name,'@')` 截断后走 C 字符串，另有
       `snprintf` 长度检查；`case_service_arg` 覆盖。
     - `ece7ff`（shutdown exec 失败兜底）：三处 exec 失败分支都已有 `flush_log()` / `sync()` /
       Linux 下 `reboot(RB_ENABLE_CAD)`，soft reboot 的 `sigprocmask` 用 `saved_mask` 保存原掩码再恢复。
     - `5433c9`（interruptible stopping 时重复启动）：`service_record_do_start()` 的可中断停止分支
       直接转 `SS_STARTED` 并释放 `waiting_on` 的依赖方，注释里即引用该上游提交。
     - `7b89c9`（shutdown 多余的 console FD）：`do_system_shutdown()` 在 `dup2` 之后
       `close(consfd)`。
     - `b58775`（consumer 在卸载/重载时的悬空引用）：卸载时 placeholder 接管管道并写双向链接
       （`service_record_set_log_consumer(&ph->base, consumer)` + `process_service_set_consumer_for`），
       重载时 `service_record_absorb_placeholder()` 把管道与 consumer 双向搬到新记录并清空 placeholder
       一侧。**但**这条在 OOM 路径上仍不完整，见第 133 条——这是本轮唯一"这类问题仍存在"的地方，
       而且只在分配失败时出现。

136. **描述解析里任何一处分配失败都会被静默吞掉：设置被丢弃，服务照常加载**（本轮主要发现）。
    上一轮留下的 29 个"消费者链接残留"点，逐个用 `--trace` + `addr2line` 定位后全部落在这里，
    根因不是链接回滚，而是"设置丢了也没人说"。四条独立的吞掉点：
    - `process_service_line()` 里 12 处 `goto cleanup` 中，凡是分配失败的那 8 处（`command +=` /
      `stop-command +=` 的 append、`depends-on` / `depends-ms` / `waits-for` / `prepared-by` 的
      `strdup` 与 `dvec_push_back`、`before` / `after` 的 `dvec_push_back`）只是跳到 `cleanup` 释放临时
      对象，**既不计数也不报错**。于是一行 `depends-on = a` 读不出来，服务就带着"没有这个依赖"加载成功。
      现在统一走 `report_oom_in_description()`（内部是 `report_parse_error(..., "out of memory")`），
      加载按描述错误失败。
    - 同样是"存进去不管成不成"：`logfile`、`chain-to`、`consumer-of`、`depends-on.d`、
      `depends-ms.d`、`waits-for.d` 六处直接 `strdup` 完就继续，`logfile` 甚至下一行就
      `s->logfile[0]` 解引用（分配失败即段错误）。
    - `SETTING_BEFORE` / `SETTING_AFTER` 只检查了 `dvec_push_back` 的返回值，没检查 `strdup` 的。
137. **读取中断与文件结束无法区分**（`file_input_frame_t` 弹出后标志就没了）。`file_input_stack_getline()`
    在 `dio_istream_get_line()` 返回 false 时直接弹栈，调用方 `process_service_file()` 的
    `while (getline(...))` 于是把"行缓冲分配失败"、"读错误"当成 EOF，**文件被静默截断成前半段**，
    已读到的设置照样生效。现在栈上粘一个 `stopped_early` / `stopped_for_memory` / `stopped_errno`
    （弹栈前从 stream 上取），`process_service_file()` 结束后据此报错并让加载失败。
138. **第二遍（真实 pass）建立失败被当成"不用读了"**。描述读两遍：第一遍 `env_only_pass` 只收集
    `env-file` / `load-options`，第二遍才是真正应用设置。第二遍的 `bp_open` 或 `dio_istream_init_fd`
    失败时，代码只是不进那个 `if` 块——**第一遍刻意忽略的所有设置因此永远不会被应用**，服务以
    空设置加载成功（`chain` 就是这样变成"没有依赖的 internal 服务"的）。两处失败现在都报错并让
    加载失败。
139. **`file_input_stack_push()` 的返回值被完全忽略**（4 处调用点 + 1 处 `@include`）。它内部要
    `malloc` 一帧并 `strdup` 文件名，失败时返回 false 且不压栈，于是整个描述文件一行都读不到，
    而调用方继续跑出一个"什么都没设置"的服务。现在压栈失败即加载失败（`@include` 处报
    "out of memory reading include file"）。
140. **第 133 条的诊断是错的，这里更正**：上一轮把 29 个点归因为"重载失败时消费者链接的单向残留、
    需要把链接建立挪到重载最后一步"。实际逐个注入点还原后，全部是上面 136~139 的静默丢弃——
    `consumer-of` 那行没复制成功，`b->consumer_for` 与 `a->log_consumer` 都没被建立，卸载 `a`
    自然"没有管道要接管"，于是不建 placeholder 就删掉 `a`。链接回滚逻辑本身没问题。
    `oom-tests` 的上限因此从 29 降到 **0**，并把双向性做成显式不变式（`b` 消费 `a` 当且仅当
    `a` 的 `log_consumer` 是 `b`），不再依赖"卸载时才发现"。三次变异验证：关掉
    `report_oom_in_description()` → 5 点不一致；恢复第二遍的静默跳过 → 6 点；只删掉反向链接
    的写入 → 不变式直接报 "b consumes a, but a does not name it as its consumer"。
141. **测试侧的一处误判也要记下来**：`oom-tests` 原来假设 `chain` 对 `a` 还没有依赖，于是
    "删完再删一次必须失败"。但卸载 `a` 被拒绝时（placeholder 分配失败），描述里的
    `depends-on = a` 本来就还在，`service_record_add_dep()` 也不拒绝重复（上游同样不拒绝），
    于是第二次删仍能删掉一条——那是合法的，测试不该判红。改成数链接条数：`add_dep` 恰好加一条、
    `rm_dep` 恰好减一条，并顺带检查 `depends_on` 与 `dependents` 两侧条数一致。

142. **同一类"存了不看"还剩九个设置**：`working-dir`、`pid-file`、`env-file`、`socket-listen`、
    `ready-notification`（两个分支）、`run-in-cgroup`、`inittab-id`、`inittab-line` 都是
    `strdup` 完就往下走。它们不像 `depends-on` 那样立刻在对象图上现形，而是让服务在**别的目录**里
    跑、把 pid 写进别处、或者根本不做就绪通知——静默的行为改变，比崩溃更难查。九处统一加检查并走
    `report_oom_in_description()`。
    为了让这些检查点真的被注入到，`oom-tests` 的 `a` / `b` 描述里加了 `working-dir = /` 和
    `ready-notification = pipevar:READY`：注入点从 503 变成 **611**，仍然 0 崩溃、0 不一致。
    剩下没查的分配点（全树粗筛还有约 40 处，多在 daemon 启动、`dinit-check` 的输出结构、cgroup 状态
    这类"失败即整体退出"的路径上）记在 §5。


143. **`service_record_stopped()` 从 80 行拆成五步，行为不变但顺序成了契约**。原来的停止收尾把
    控制台释放、软依赖唤醒、依赖通知、重启判断、`chain-to` 五个副作用写在一个函数体里，读代码
    的人无法确认"唤醒软依赖"是否真的只在"不重启"时才发生。现在拆成
    `release_console_on_stop()` → `wake_soft_dependents()`（仅 `!will_restart`）→
    `notify_dependencies_stopped()` → `restart_after_stop()` / `settle_stopped()` →
    `chain_to_after_stop(svc, will_restart)`，末尾仍是 `service_record_check_invariants()` +
    `service_record_notify_listeners(SEVT_STOPPED)`；`will_restart` 改为 `const bool`。
    `state-tests` 补了三个契约用例（`test_stopped_chain` / `test_stopped_no_chain_on_failed_start`
    / `test_stopped_prepared_by_restart`），checks 从 636 到 **670**。
144. **`did_exit_clean` 不在 vtable 里，`chain-on-clean-exit` 就永远不触发**（拆解时发现的既有缺陷）。
    `chain_to_after_stop()` 的条件里有一条 `svc->vtable->did_exit_clean != nullptr`，而测试桩
    `test_service_vtable` 没有这个成员，于是"干净退出后链到 target"这条路径在 `state-tests` 里
    从来没有被执行过——拆解前它被埋在大函数里，谁也没注意到。桩补上
    `ts_did_exit_clean()`（按 `exit_dirty` 采样）后，三个新用例才真正覆盖到链式与不链式两侧。
    这是"拆函数"带来的直接收益：副作用分块后，每块的入口条件都能被单独断言。
145. **一个分配失败就能让服务"以别的身份"启动：argv 为空**。`separate_args()` 分配参数数组失败时
    返回 `nullptr`，而 `base_process_service_start_ps_process()` 拿到的 `args` 直接传给子进程
    `execve`——**`argv == NULL` 的 execve 在 Linux 上是成功的**，程序以 `argc == 0` 起动，
    配置里的参数全部消失，看起来还是一次成功启动。现在 `args == nullptr` 在 fork 之前被拒绝并记
    `DLOG_ERROR`，启动按失败处理（`stop_reason = SRD_FAILED`）；`proctests` 新增
    `case_null_exec_args` 断言"没有 fork、状态 STOPPED、原因为 FAILED"。
146. **OOM 注入扩到真正走进程状态机的路径**：`proctests --oom`（`oom-proctests`）。`proctests` 用的是
    假 fork，但 start/stop/exec/restart 状态机是真的，`oom-tests` 完全走不到。两段扫描：
    - `start-stop`：start → `exec_succeeded` → stop → `handle_exit` → 再 start → `exec_failed`。
      **基线分配数是 0**——记录建好之后，这条状态机一次分配都不做（参数数组、env、日志缓冲都是
      预先分配好的）。这本身就是结论：这条路不存在 OOM 缺陷的空间，而且将来若有人往里加了分配，
      扫描会自动覆盖到。
    - `argv`：`separate_args()` + `set_command()` + start/stop，基线 1 个分配点，就是 145 条那个。
    实现上踩了三个坑，都记在测试里：注入窗口必须**只在被测操作内**（先建记录再 arm，否则打的是
    测试脚手架）；`supply_read_data()` 原来是 `malloc` + `memcpy`，一次注入就让"子进程写了错误"
    变成脚手架自己崩，改成静态池；stdout 的首个 write 会分配缓冲区，`oom_main()` 里先
    `setvbuf` 成静态缓冲，否则崩溃点是 `printf` 而不是 daemon。变异验证：把 145 条的守卫关掉，
    `argv` 段立刻报 `arm=1` 不一致。
147. **控制协议连接与在线 reload 的 FD 所有权普查**（`cptests` 新增 `cptest_fd_census`）。数
    `/proc/self/fd`，不看 free 的调用点：40 次"连上来—断开"之后 fd 数必须回到基线且连接侧 fd
    真的被关闭；同一条连接上 40 轮 load → reload → 重新查找 → unload，每轮 fd 数与
    `key_services_count` 都必须回到 0。这里确认了 reload 的**协议契约**：reload 成功即丢弃客户端
    句柄（与上游一致，`control.cc` 里 `key_service_map.erase` + `remove_listener`），客户端必须
    重新 `FINDSERVICE`——上一版测试假设句柄还能用，被这条普查纠出来了。checks 从 508 到 **1191**。
148. **真实描述文件的 reload 也要数 fd**（`load-tests` 新增 `case_reload_fd_census`）。加载器每次
    reload 都要重开描述文件、`@include` 片段、env 文件，这是全树最容易每轮漏一个 fd 的地方。
    40 轮改写+reload 后 fd 数必须持平。变异验证：在 reload 入口插一个 `dup(0)`，40 轮全红。
149. **全树未检查的分配结果，逐个分类并修掉"可修"的那部分**。粗筛 132 处分配到 52 处未检查，
    分类后：
    - **真会出错的（已修）**：`base_process_service_start_ps_process()` 的 argv（145 条）；
      `env-file` / `inittab-id` / `inittab-line` 的 `strdup` 失败会让服务在**别的环境**里跑、
      或在写 utmp 时拿到 NULL `ut_id`——现在落一个 `setup_incomplete` 标记，**加载期就失败**
      （`create_service_from_settings()` 检查并销毁记录、报 "out of memory"），启动前再兜一次。
      `load_service_for_check_res()` 的 `argval`（`$1` 参数丢了会让描述被解析成另一个服务）、
      `out->name`、`out->deps`、每个依赖名——新增 `CHECK_LOAD_OUT_OF_MEMORY` 返回码，
      `dinit-check` 打印 "out of memory loading service"；`@include` 文件名 `strdup` 失败原来报成
      "读不到文件"，现在报 out of memory。
    - **工具侧（已修，选择"报错退出"）**：`dinit-check` 的六处记录/calloc、`dinit-monitor` 的三处
      名字、`dinitctl` 的 `strdup("boot")`。这些是"输出干净报告"的程序，半份报告比没有报告更糟，
      统一 `check_alloc()` / 打印 + `exit(1)`。
    - **只丢诊断信息（不改）**：`load_first_error = strdup(...)` 共 12 处——加载本来就已经失败，
      丢的只是那句错误文本。
    - **本来就检查了（粗筛误报）**：`event-loop.c` 的四处 `realloc`、`service_record_init()` 的
      `strdup(name)`（函数末尾 `return svc->service_name != nullptr`）。
    `oom-tests` 的描述里加了 `env-file`（真实文件），注入点 **611 → 809**，仍 0 崩溃 0 不一致；
    并把"加载成功 ⇒ 描述里的设置必须都落实"做成不变式（`env_file`、`working_dir` 非空、
    `setup_incomplete` 为假）。变异验证：关掉 149 条的加载期检查，`arm=312/313` 两点立刻不一致
    ——第一版只加检查不加不变式时这个变异是**抓不到**的，这点也记在这里，免得高估覆盖。
150. **一个新增字段差点变成随机失败**：`setup_incomplete` 加进 `base_process_service_t` 后，
    `base_process_service_init()` 里没有初始化它，而测试桩的记录大量在栈上——`proctests` 的
    `proc_term_restart6` 和 `cptests` 的 `cptest_sendsignal` 开始随机"启动被拒绝"。教训是这类
    "位字段式"新增必须在 init 里显式清零，`-Werror` 不会替你发现。

151. **第 19 轮：把上游 6 个"修过的 bug"逐条对着我们的实现核了一遍**，结论是 0 个继承。
    记在这里是因为"没中"也是一个结论，而且其中三项值得留证据：
    - `f719305`（= 上游 HEAD，`dinitctl` offline enable/disable 带 `service@arg` 时缓冲区越界）：
      上游根因是把一个**长度算错**的 `string_view` 传给 `combine_paths()`。我们的
      `locate_service_desc()` 先按 `strchr(name,'@')` 把参数从名字里剥掉（带 `n >= sizeof(base_name)`
      检查），再 `snprintf` 到定长缓冲并查返回值，C 里不存在"临时视图寿命"这类问题。实测
      `--offline enable 'svc1@hello'` → `disable 'svc1@hello'` 往返正常，链接名带参数、链接目标
      指向不带参数的描述文件。
    - `a11fb5ce`（LOADSERVICE 名字长度溢出）：`issue_load_service()` 里名字长度先落 `size_t`、
      查 `> UINT16_MAX`，再窄化成 `srvname_len_t` 参与 `malloc` 长度计算。结构上就是修好之后的形态。
    - `4f3a4f6c`（`bad_conn_close` 后仍继续 `process_packet()`）：`control_conn_data_ready()`
      的循环条件本身带 `!conn->bad_conn_close`，`process_packet()` 之后还二次检查。比上游多一层
      OOM 处理（`oom_close` / `oom_replied`）。
    - `9944d48b`（enable/disable 读描述时缺预加载变量展开，Fixes #555）：我们走的是**真加载器**
      （`load_service_for_enable()` → `process_service_file()`），变量替换与 `@include` 都由它做。
      实测 `waits-for.d = $WFDIR` 在 `WFDIR=wfvar` 下把链接建到 `wfvar/`，而不是建一个名叫
      `$WFDIR` 的目录。
    - `7306910a`（`service_load_exc` 异常要接住，不能让它终止 dinitctl）：C 里没有异常，同一条
      路径是返回码。补了断言：语法错误、未知设置名、`restart = nonsense`、`@include` 缺失这四类
      描述都必须让 `dinitctl` 以 1..127 的状态退出（≥128 意味着被信号打死，139 就是段错误），
      且不留下半份依赖链接。
    - `d7d843bd`（enable 时的状态竞态，协议 v7）：**这一项我们确实是"实现了但没测"**，见 154。
      顺带纠正上一轮的一个误判：我曾以为"上游客户端 disable 一律发旧 `REM_DEP`、只有我们发
      `REM_DEP_V7`"，实际上游 `dinitctl.cc` 的 enable 与 disable 两个分支都是
      `proto_version >= 7 ? *_V7 : 老命令`，`need_status_query = proto_version < 7`。也就是说
      disable 也拿状态回复是**上游自己的设计**，不是我们的偏离——差一点就把"与上游一致"写成
      "我们故意偏离"，这类结论只能逐行读上游代码，不能靠印象。

152. **`@include` 打不开时，半份描述被当成完整描述加载**（第 19 轮新发现，已修）。这是本轮唯一
    挖到的真缺陷，而且不是从上游继承的，是我们自己的 17 轮那批"读描述失败要能区分"的漏网之鱼：
    `process_service_file()` 里 `@include` 分支在 `open_with_dir()` 失败时只打一行
    `log_fmt_unknown(DLOG_ERROR, ...)` 就继续往下读——`report_parse_error()`（唯一会让
    `load_description_errors` 增长、从而让调用方知道"这次加载不算成功"的地方）没被调用。后果不是
    "少一行日志"，而是：include 文件里的 `command`、`depends-on`、`waits-for.d` **全部当作不存在**，
    服务照常"加载成功"并按缺胳膊少腿的配置运行。对照上游：`@include` 打开失败直接
    `throw service_load_exc`，`dinitctl enable` 退出 1 且不碰文件系统；我们修前退出 0 且写了链接。
    修法是让这两个失败分支都走 `report_parse_error()`（`@include-opt` 仍然只对 ENOENT 静默，
    那是这个形式存在的理由；但"文件在、读不了"在 `@include-opt` 下同样是失败）。
    验证：`dinitctl --offline enable` 现在打印
    `missing/inc: cannot open: No such file or directory` 并退出 1、不留链接；daemon 启动时
    同样报 `Error in service description for 'boot'`。回归测试落在两侧：`load-tests` 的
    `case_include_failure`（记录层面，含 `@include-opt` 的三种情形与"可读的 include 仍要能加载"）、
    `dinitctl-enable-tests.sh` 的 `case_loader_error_no_crash`。变异验证：把 `report_parse_error`
    换回 `log_fmt_unknown`，`load-tests` 立刻在 `load("incf-a") == NULL` 上红。

153. **状态缓冲大小原来在三处各写一遍**（`control.c`、`dinitctl.c`、`cptests.c`）。这三个数字是
    协议的一部分——客户端按它决定读多少字节——却各自由不同的人手写同样的表达式，改一处而忘另一处
    就是"客户端读串了包"。移到 `control/control.h`（连同 `SIZEOF_INT_PIDT_UNION`），daemon、
    `dinitctl`、单测都 include 同一个定义。这也是 154 能成立的前提：测试终于可以断言
    "回复长度 == `2 + STATUS_BUFFER6_SIZE`"，而不是自己再猜一遍这个数。

154. **协议 v7 的 enable/disable 回复有了专项测试**（`cptests` 新增 `cptest_enable_v7`）。之前
    `ENABLE_SERVICE_V7` / `REM_DEP_V7` 只有服务端代码、没有一条断言，评审也点了这一项。现在钉住：
    - 回复是 `CP_RPLY_SERVICESTATUS` + `STATUS_BUFFER6_SIZE`，不是单字节 ACK；
    - 第 2 字节是 `dep_exists`（enable 时"依赖本来就在"）与 `did_remove`（disable 时"真的删掉了"）
      ——daemon 自己从不读回这个字节，写反了没有任何别的地方会发现；
    - 第 3、4 字节是目标服务的 current / target 状态；
    - 同一条连接上，老命令 `ENABLESERVICE` / `REM_DEP` 仍然只回一个字节（`REM_DEP` 在依赖不存在时
      回 NAK，而 v7 回状态包 + `did_remove == 0`——这两种"失败"在线上长得完全不同，客户端按版本
      分派，写错就是读串包）。
    变异验证：把 `pkt[1] = dep_exists ? 1 : 0` 翻成 `!dep_exists`，两条断言立刻红。
    逐字节对照上游 `control.cc` 的同一段（`pkt_buf[1] = char(dep_exists)`、
    `pkt_buf[1] = char(did_remove)`），布局与语义一致。

155. **测试脚本的 `HERE` 是相对路径，同一条用例换个调用方式就假红**。`dinitctl-enable-tests.sh` 用
    `HERE=$(dirname "$0")` 拼出 `$ROOT`，再把 `$ROOT` 塞进服务描述里让服务进程写文件。meson 传的是
    绝对脚本路径，所以 `meson test` 一直是通过的；手工 `bash tests/dinitctl-enable-tests.sh` 时
    `$ROOT` 是相对路径，而服务进程的 `working_dir` 默认是**描述文件所在目录**（上游同样如此，
    `proc-service.cc`：`working_dir_c = service_dsc_dir`），相对路径就落到了另一个目录，于是
    `inst-name` 这条用例稳定报"参数没被替换"。这类假红比漏测更费时间（会让人去查 `$1` 的替换逻辑）。
    改成 `HERE=$(cd "$(dirname "$0")" && pwd)`，从此与调用方式无关。

156. **删掉两个编译得到但永远不可达的 stub，以及它们上面那句已经变成假话的注释**。
    `find_service_desc()`（恒返回 ENOENT）与 `get_enable_via()`（恒返回 NULL）在
    `load_service_for_enable()` 落地之后就没有调用者了，只挂着 `__attribute__((unused))`；紧挨着
    它们还留着 `TODO: full service-loader integration not yet converted; stubbed`，而这句话描述的
    是**它们存在之前**的状态。留着的结果是可读性上的实际损害：读代码的人（以及评审）会得出
    "enable/disable 的加载器集成只做了一半"的结论。删掉，并在原位留一段说明它们为什么被删、
    `@meta enable-via` 现在由 `enable_meta_cb()` 读。

157. **`log_msg_end(nullptr)` 是 `strlen(NULL)`：错误处理器一触发就打死进程**。事件循环原来有四处
    （`epoll_wait` 失败、两次 `timerfd_settime` 失败、`read()` 失败）用
    `log_msg_begin(...); log_msg_part(strerror(errno)); log_msg_end(nullptr);` 收尾，而
    `log_msg_end()` 的实现是 `log_stream_append(..., msg, strlen(msg))`——`strlen(NULL)` 是未定义
    行为，本机 glibc 上是当场 `SIGSEGV`。也就是说"timerfd 坏了"这条兜底路径不是"丢精度"，而是
    **把刚刚挺过一次错误的 daemon 打死在报告错误这一步**（ASan 栈：`log_msg_end` →
    `timer_queue_dispatch` → `dinit_event_loop_run`）。修法：`log_msg_end()` 接受 `NULL`，按空串处理
    （`msg != NULL ? msg : ""`，长度 0），头文件注明。回归：`event-loop-tests` 新增
    `case_log_null_tail`，直接 `log_msg_begin(DLOG_ERROR, ...) + log_msg_end(NULL)`；把保护改回
    `strlen(msg)` 后该用例立刻 `SIGSEGV`（exit 139）。

158. **`timerfd_settime()` 失败后的语义是"最长 1 秒的唤醒"，对一个 100 ms 级超时的服务管理器
    等于换了另一个程序**。主循环的兜底是"有 timer 就 `epoll_wait` 超时 1 s"，且每轮都会按 `now`
    做 `timer_queue_dispatch()`，所以不会挂死，但到期检查的粒度从毫秒退到秒——`start-timeout = 100`
    的服务会晚 0.9 s 才被判超时。现在 `timer_queue_t` 带 `degraded` 标记：`timerfd_settime` 失败时
    置位并**只在 false→true 时**打一条日志（否则每次 re-arm 刷屏），重新成功时打一条 `DLOG_NOTICE`
    复位；`read()` 失败（原先 `(void)r` 连 EBADF 都吞掉）同样置位；`dinit_event_loop_run()` 在
    `degraded` 或 `fd < 0` 时用 `timer_queue_timeout_ms()` 按 `entries[0].deadline` 算出精确的
    `epoll_wait` 超时（clamp 到 `[0, 1000]`，保留 1 s 上限以便继续 poll pending child）。
    回归：`event-loop-tests` 的 `case_timerfd_degraded`（40 ms 定时器 + 关掉两个 timerfd，断言
    单轮 `run()` 内按时触发且耗时 < 400 ms）。变异验证：把 `degraded || fd < 0` 分支改成 `if (0)`，
    用例立刻报"timer fired after 1001 ms"。

159. **`service_record_init_with_deps()` 及四个 `*_service_init()` 丢弃返回值，OOM 时留下没有名字的
    记录**。真实调用链是 `create_service_from_settings()` → `process_service_init_default()` /
    `bgproc_service_init()` / `scripted_service_init()` / `triggered_service_init()` /
    `placeholder_service_init()` → `base_process_service_init()` → `service_record_init_with_deps()`
    → `service_record_init()`。产线路径上传的 `deplist` 恒为 `nullptr, 0`（依赖是之后由
    `update_dependencies()` 按名字加的），所以"dep 加失败回滚"那条分支在线上一辈子不触发；真正会踩的
    是 `service_record_init()` 里 `strdup(name)` 失败被**完全忽略**——记录带着 `service_name == NULL`
    继续进 `service_set_add_service()`（按名字建索引）和日志。现在整条链都返回 `bool`，dep 失败先把
    已加的依赖全量回滚再失败，`create_service_from_settings()` 的五个分支检查返回值、`free()` 外壳、
    计 `load_description_errors++` 并给 `load_first_error`。
    **这里踩到一个设计陷阱**：`init` 失败时对象是半初始化的（`bps->process_timer` 等字段还没赋值），
    调用析构函数会读未初始化字段（`proc_timer_stop()` → `timer_queue_remove()` 越界，`oom-tests`
    的 `arm=309/310/432/433` 就是这么崩的）。所以约定：**`*_service_init()` 失败后调用方只能 `free()`
    外壳，禁止 destroy**；`service_record_init()` 另外保证失败时记录已被 `memset` 归零（`free()` 名字
    之外无残留）。`oom-tests` 809 个注入点全过。

160. **`environment_get()` 用一个返回值表达两种所有权：命中的是 hashset 内部指针（借用），父环境
    命中的是 `malloc` 出来的串并且实现自己注释了 "this non-const buffer is leaked"（转移、但调用方
    不知道要 `free`）**。调用方无论 free 还是不 free 都错一半；而唯一的调用方（`envtests`）把 view
    拷进静态 buffer 后丢弃，等于每次走父环境分支都漏一小块。改成
    `bool environment_get(const environment_t *, const char *name, char **out)`，语义统一为"调用方
    拥有"：`true + *out == NULL` 表示未定义、`true + *out != NULL` 是 `NAME=VALUE` 新串（必须
    `free()`）、`false` 是 OOM。对应上游 `environment::get()` 返回 `std::string` by value——一个函数
    只能有一套所有权规则。

161. **`env_map_table_insert()` 每次插入都漏掉调用方刚建的名字串**。五个调用点都是"自己 `malloc` 一个
    `name_z` 传进去"，而 `env_map_table_insert()` 内部又 `strdup()` 一份存进表里，调用方那份成功时
    既不使用也不释放——每个变量、每次 `environment_build*()` 漏一个名字。ASan 下
    `envtests` 报 110 字节 / 22 个分配（`environment_build_from_parent` 与 `environment_build_excluding`
    各若干），此前从没在 ASan 下跑过 `envtests`。改成**接管**语义：成功时表直接保存传入指针（同名
    覆盖分支 `free()` 掉传入的），失败时所有权仍在调用方；`environment_build_from_parent()` 里唯一
    忽略返回值的调用点（`set_vars` 覆盖后的插入）补上失败清理。修完 `envtests` 的 ASan 泄漏归零。

162. **空索引被当成有效索引：`environment_build_from_parent()` 在 OOM 下解引用 NULL 表**（issue #2）。
    `env_map_init()` 分配索引对象且**无法报告失败**，所以一个 map 可以带着
    `var_map_opaque == NULL` 存在。父环境没有任何条目时，拷贝循环一次 `env_map_table_insert()`
    都不会调用，也就不会提前返回；此时环境自身若有 `undefine` 或 `set_vars` 条目，就会走到
    `env_map_table_lookup((env_map_table_t *)map.var_map_opaque, name)`，而该函数直接读
    `t->bucket_count` ——在分配器已经开始失败的时候空指针崩溃。修法两层：`env_map_table_lookup()`
    对 NULL 表返回 -1（"什么都没被索引"正是 -1 的含义），并在 `undefine` 循环前
    `env_map_ensure_table()` 重试一次；重试仍失败则退化为"有列表、无按名索引"，这与
    `env_map_lookup()` 已有的容忍语义一致（`env_list` 才是 execve 看到的环境，索引只用于去重）。
    回归：新增 `tests/unit/env-oom-tests.c`（meson `env-oom-tests`，链接 failalloc），四个场景
    （只 undefine / 只 set_vars / 两者 / 两者且父环境有条目）× 全部注入点 × 单点与相邻双点，
    共 **232 个注入点**，每个都断言"构建返回且 `env_list` 里每个条目都能按名查到"。
    为此给注入器加了 `failalloc_arm2(a, b)`：**单点注入无法复现这条路径**，因为 one-shot 之后
    重试一定拿到可用分配器，只有"连续两次 OOM"才能让空表走到 lookup。变异验证：去掉
    `t == nullptr` 判空，该测试直接 SIGSEGV（exit 139）。

163. **动态数组扩容没有溢出检查**（issue #5）。`src/core/event-loop.c` 四处扩容
    （`fd_entry_alloc`、`timer_queue_reserve`、`dinit_event_loop_add_child`、
    `dinit_event_loop_add_signal`）都是 `cap * 2` 再 `realloc(new_cap * sizeof *p)`，两个乘法都能在
    `size_t` 上回绕；回绕会请求一块过小的内存然后越界写，比"分配失败"糟得多。新增
    `dinit_grow_capacity(cap, initial, elem_size, &new_cap)`（`src/core/dinit-util.h`，`static inline`）
    统一规则：`cap > SIZE_MAX/2` 时拒绝翻倍，`next > SIZE_MAX/elem_size` 时拒绝分配，**失败时不写
    输出参数**，调用方保持原指针与原容量不变。四处改为调用它；`dvec_reserve()` 的
    `new_cap * elem_size`（同类风险）也加上同一检查；`env_map_table_rehash()` 的 `old_count * 2`
    同样改用该 helper。回归：`event-loop-tests` 新增 `case_growth_overflow`，覆盖初始容量、正常翻倍、
    `SIZE_MAX/2`（仍可翻倍，等于 `SIZE_MAX-1`）、`SIZE_MAX/2+1` 与 `SIZE_MAX`（拒绝且不写输出）、
    两个元素乘法溢出边界、以及 `elem_size == 0`（不得触发除零）。变异验证：分别去掉翻倍检查与
    乘法检查，各红 4 条断言。

164. **`set_vars` 插入忽略返回值**（issue #4）：第 20 轮（第 161 条）已改成"失败即释放临时名、清空
    并归零返回"，本轮补上能真正抓住它的测试。`env-oom-tests` 的一致性断言（列表里的每个条目都
    必须能按名查到）正是这条的判据；把那一处改回"忽略返回值"，测试立刻报
    `arm=23 left an entry that no lookup can find`（3 条失败）。

165. **`env_map` 的临时名字串泄漏**（issue #3）：第 20 轮（第 161 条）把
    `env_map_table_insert()` 改成接管语义（成功即拥有传入指针，撞名分支 `free()`），本来已经让
    `envtests` 的 ASan 泄漏归零；本轮按 issue 的要求补一个"反复构建"的定向测试：
    `envtests` 新增 `case_repeated_build`，200 次 `environment_build_from_parent()` + `env_map_free()`，
    同时断言条目数与两个变量值（确认所有权移交没有破坏存进去的名字）。变异验证：把 insert 改回
    内部 `strdup()`，ASan 报 **5910 字节 / 622 个分配**泄漏；恢复后为 0。

166. **扩容与长度计算的防护只覆盖了事件循环和三个 dvec，其余容器仍是原样的裸算术**。第 21 轮
    （第 163 条）只把 `event-loop.c` 四处、`dvec_reserve()`、`env_map_table_rehash()` 改到
    `dinit_grow_capacity()`，评审随即指出：`dvec_resize()` 的
    `while (new_cap < new_count) new_cap *= 2;` 在同一轮里被漏掉，一旦 `new_cap` 回绕到 0，
    这个循环**永不返回**（不是分配失败，是挂死）；此外 12 个模块里还有 20 处同形的
    `capacity ? capacity * 2 : N`，以及若干处"两个独立长度相加"的长度计算。逐个复制检查既
    容易漏，也会让同一规则散成 20 份。本轮把规则收成三个 helper，全部调用点只调 helper：
    - `dinit_grow_capacity(cap, initial_cap, elem_size, &new_cap)`（第 163 条已加）：翻倍型扩容；
    - `dinit_checked_add(a, b, &out)`（新增）：`b > SIZE_MAX - a` 即拒绝，**失败不写输出参数**；
    - `dinit_grow_capacity_to(cap, initial_cap, elem_size, needed, &new_cap)`（新增）：
      "翻倍直到够用"型；每步都走 `dinit_grow_capacity()`，所以循环只可能以成功或 `false` 结束。
      容量已够时**直接返回原容量**（幂等），调用方可以无条件调用。
    改写点（按文件）：`dinit-util.h`（`dvec_resize` 改用 `_to` 消掉死循环、`dvec_push_back`、
    `dinit_hashset_rehash`、`ha_string_reserve` 的 `cap + 1`、`ha_string_append_parts` 的 `len + n`）、
    `dinit-util.c`（`combine_paths_cstr` 的三次加法、`readlink_at_str` 的 `buf_size` 翻倍与
    `link_len + 1`）、`control.c`（`service_keys`/`key_services`/`would_create_cycle` 的
    visited 栈、`query_load_mech` 的两处包长）、`dinit.c`（`str_list_push`、cgroup 读行的
    `cgroup_line_sz` 翻倍）、`options-processing.c`（`service_dirs`）、`dinit-env.c`
    （`env_map_append` 的 `count + 1`、`append_char` 的 `len + 1`、`environment_set_var_join`
    的 `name_len + 1 + value_len + 1`）、`dinit-env.h`（`environment_add_listener`）、
    `service-dir.h`、`service.c`（`ensure_dep_capacity`/`ensure_dependent_capacity`/
    `ensure_listener_capacity` 三处"翻倍到够"、`service_set_add_service`、
    `dep_depth_updater_add_potential_update`）、`dinit-check.c`（3 处）、`dinit-monitor.c`
    （3 处，其中 `split_command` 的 `cap *= 2` 起始 8）。
    顺带修掉两处**类型宽度**问题：`base_process_service_ensure_log_buffer_backing()` 原先把
    扩容写成 `unsigned new_capacity = (unsigned)capacity * 2`，容量超过 `UINT_MAX/2` 时会
    回绕成一个极小的值（随后被 `dvec_reserve()` 当"够用"），现在在 `size_t` 里算，
    翻倍失败就退回请求的 `new_size`；`query_load_mech()` 的包长在写进 32 位协议字段前
    现在检查 `new_size > UINT32_MAX`，否则头里的长度与实际负载会不一致。
    测试：`event-loop-tests` 的 `case_growth_overflow` 从 13 项扩到 30 项（总 99 → **120**
    checks），新增 `dinit_checked_add` 的 4 个边界（含"拒绝时不写输出"）、`_to` 的 6 个边界
    （含 `needed = SIZE_MAX` 时必须**返回 false 而不是继续翻倍**）、`dvec_resize(SIZE_MAX)`
    必须立刻失败且不改动向量。变异验证三条：
    ①把 `dvec_resize` 换回裸 `while (new_cap < new_count) new_cap *= 2;` →
    测试**挂死**（`timeout 10` 报 124），改回后 120 项秒过；
    ②把 `dinit_checked_add` 的溢出判断删掉 → 4 条断言红（`1 + SIZE_MAX` 被当成有效和）；
    ③把 `dinit_grow_capacity()` 的 `cap > SIZE_MAX / 2` 判断删掉 → 同样挂死（124），
    因为 `_to` 的循环拿到回绕后的 0 后永远 `0 < needed`。

167. **返回 void 的资源修改函数把所有失败都当成成功**。第 165 条修完"分配失败会不会崩"之后，
    评审把矛头转向下一层：这些函数**根本没法报告失败**。确诊两条（两条都能在注入下复现）：
    - `service_set_add_service()` 返回 void。扩容失败时它只打一行日志就返回，服务记录却已经
      用 `malloc` 建好、依赖也已经连上，调用方（`load-service.c` 主加载路径）完全不知道，
      于是"记录存在但不在集合里"—— `dinitctl list` 看不到它、关机时也遍历不到它，而它
      的依赖关系仍然生效。`create_placeholder()` 当时用"前后 `records_count` 有没有变"来
      间接判断，属于同一个缺陷的另一半：调用方不得不反推函数是否成功。
    - `environment_set_var()` / `environment_set_var_join()` 返回 void，OOM 时静默丢弃。
      `fill_environment_userinfo()` 连发六个 join（USER/LOGNAME/HOME/SHELL/UID/GID），失败
      一两个就得到一个"有 USER 没 HOME"的环境，服务跑起来和描述不一致，而加载仍然成功。
    本轮按"失败的资源修改必须让调用方知道"整轮收口，所有会分配内存或被注入的修改函数一律
    返回 `bool`，**失败不写状态**，并逐个处理调用方：
    - `service_set_add_service()` → `bool`（`service.c`/`service.h`）。`create_placeholder()`
      改为直接用返回值；`load-service.c` 主加载路径失败即
      `log_fmt_unknown(... "error loading: out of memory")` + `service_record_destroy()` +
      `daemon_settings_free()` + `free(argval)` + `return nullptr`，**不再继续**
      `update_depenencies()`。`cptests` 三处构造改为 `if (!...) abort()`。
    - env 五个修改函数 → `bool`：`environment_set_var`、`environment_set_var_join`、
      `environment_merge_from`（循环内失败继续、汇总为 false）、
      `environment_import_parent_var`、`environment_undefine_var`（undefine 标记写不进集合
      就是失败，因为那个标记决定变量是否出现在子进程环境里）。`read_env_file_with_loggers()`
      内部两处 `environment_set_var` 失败 → `success = false` + `goto done`，整个文件的读取
      判失败（半个环境文件比没有更糟）。
    - 生产调用点：`control.c` 的 SETENV/UNSETENV 失败 → `control_conn_do_oom_close()`；
      `fill_environment_userinfo()` 改 `bool`（六个 join 全查，任一失败记
      `load_description_errors++` / `load_error_was_dep`），调用点失败即销毁记录；
      `export-service-name` 两处改用 `dinit_checked_add()` 算 `sizeof("DINIT_SERVICE=") + nlen`；
      `proc-service.c` 四处（`notify_var`、`LISTEN_FDS`、`LISTEN_PID`、`DINIT_CS_FD`）失败即
      `goto failure_out`（复用既有 stage 枚举，没有新增状态）；`dinitctl.c` 的 `get_remote_env()`
      改 `bool`（失败打印 "cannot read the daemon environment" 并退出）；`dinit-client.c`
      返回 `DINI_CLIENT_ERR_NOMEM`。
    - `control.c` unload 失败后**恢复 listener** 的那一处也检查返回值：恢复不了就断开连接，
      否则客户端拿着一个永远收不到事件的通知句柄干等。
    - `proc_timer_arm_rel()` → `bool`（`return timer->id != DINIT_WATCHER_INVALID`）。五个
      调用点：start 超时、restart 延迟两处失败即让启动/重启失败（不会卡在 STARTING）；
      三处 stop 超时（`issue_start_interrupt`、`process_service_bring_down` 的 `arm_timer:`、
      `scripted_service_bring_down`）失败时**立即执行"超时到期"的动作**（
      `base_process_service_kill_pg(bps, SIGKILL)`），子进程退出仍由 child watcher 推进状态机，
      不会重入。这是**故意偏离上游**：上游 C++ 在 `timerfd_settime()` 失败时抛异常终止进程，
      这里选择把"等服务自然退出"降级为"立刻杀掉"，因为定时器立不起来时继续等就是无限等待。
    - 解析器路径：`part_positions_append()` / `part_positions_append_shifted()` → `bool`；
      `read_setting_value()` 里 5 处 `ha_string_append_char` 与 2 处 `part_positions_append`
      失败统一 `goto oom;` → `report_parse_error(input_pos, nullptr, "out of memory")`；
      `command +=` / `stop command +=` 的 `part_positions_append_shifted` 失败 →
      `report_oom_in_description` + `goto cleanup`。
    - 全仓其余 16 处被忽略的 `ha_string_append*` 返回值逐一处掉：`daemon/dinit.c` 的控制
      socket 路径构造失败 → `EXIT_FAILURE`；`load-service.c` 续行追加 `\n` 失败 →
      `report_parse_error` + `break`（`process_service_file()` 是 void 且没有 cleanup 标签，
      这里不能 `goto`）；`value_var_subst()` 两处 → `goto subst_cleanup`；
      `dinit-monitor.c` 四处（`%` 字面、未知 specifier、普通字符）→ 新增 `expanded_oom:`
      标签，free 后报错退出 —— 一条拼到一半的通知命令会去执行**别的东西**。
    - 顺带修 `dinitctl.c` 的 `get_service_description_dir()`：两处调用把可能为 NULL 的返回值
      直接喂给 `ha_string_assign_cstr()`（`strlen(NULL)` 段错误）；函数尾部原本
      `return ha_string_cstr(&result);` 交出内部指针并泄漏，改为 `strdup` + `ha_string_free()`
      返回自有副本，两处调用点补 `free()`。
    测试（新增/扩展）：
    - `oom-tests` 新增 `case_add_service_oom()`：把 `service_set_t` 灌到
      `records_count == records_capacity`（初始 4），`shim_arm(1)` 后下一次 add 必须返回
      `false`、`records_count` 不变、已有四条记录顺序不变；`shim_disarm()` 后同一条记录
      必须能加进去（`records_count == 5`）。注入点总数不变（该用例不在 arm 扫描里）：
      **763**。
    - `env-oom-tests` 新增 `probe_set_var(arm)`，对 arm = 1..8 **扫描不变量**而不是某一条
      代码路径：`environment_set_var("PNEW=value")` / `environment_set_var_join("PJOINED", ...)`
      返回 true 时，构建出的 map 里必须能查到该变量且值正确；返回 false 时不得半条存在。
      232 → **264 checks**（注入点仍 232）。
    变异验证两条（第三条结构性保证，未单独变异）：
    ①`service_set_add_service()` 的 `realloc` 失败分支 `return false` 改回 `return true`
    （即原 void 语义）→ `oom-tests` 立刻红：`FAIL: add_service reported success when the
    array could not grow`，exit=1；
    ②`environment_set_var()` 里 `strdup` 失败那条 `return false` 改成 `return true` →
    `env-oom-tests` 5 条断言红（`set_var returned true but the variable is absent`）。
    恢复后两条全绿。

168. **返回值改成了 bool，但"失败"没有保证"状态不变"，也仍有失败被吞掉**。第 167 条把
    `void` 改成 `bool`，评审接着指出下一层：**函数说自己失败了，可它已经改了一半**。
    - `environment_set_var()` 的顺序是"删 import 标记 → 删 undefine 标记 → 删旧 set_vars 值 →
      才 `strdup()`"。`strdup` 或哈希插入失败时返回 false，但**旧值已经被删掉**：控制协议
      的 SETENV 打的是全局 `main_env`，一次失败的 `PATH=新值` 会把 `PATH=旧值` 变成
      "未设置"，而客户端只收到"失败"。`environment_import_parent_var()` 与
      `environment_undefine_var()` 同形（后者注释里甚至写着"失败后变量变成从父环境继承"）。
    - `value_var_subst()` 里 `part_position_new()` 的返回值**没有检查**就解引用
      （`new_node->next = cur->next;`）：变量替换走 word-splitting、替换值含空白、恰好
      `malloc` 失败时是空指针写。同一函数里 `offsets_clone()` 失败只是 `return;`，替换被
      **静默跳过** —— 命令行里就留着字面的 `$FOO`。
    - 仍有多处 `ha_string_append*` 返回值被忽略：`load-service.c` 的续行合并、`value_var_subst()`
      的七处、`dinit-monitor.c` 的 `%n`/`%v`/`%s` 与环境事件数据、`dinit-iostream.c` 的
      "保证空串已分配"、`dinitctl.c` 的五个协议读取点、`daemon/dinit.c` 的 `--cgroup-path`。
    本轮把"失败 ⇒ 状态不变"作为契约落地：
    - 新增 `dinit_hashset_reserve(set, min_size)`（`dinit-util.h`）：按 `dinit_hashset_insert()`
      同一个 3/4 负载阈值扩容，保证随后的插入**不会再分配**。于是"所有可能失败的步骤都在
      修改之前"成为可实现的事。
    - 三个 env 函数改为"先分配后提交"：`environment_set_var()` 先 `reserve` + `malloc(name)` +
      `strdup(copy)`，三者都成功后才删标记、删旧值、插入；`environment_import_parent_var()`
      与 `environment_undefine_var()` 同理（先 reserve 目标集合 + `strdup` 标记）。
      提交阶段的 `insert` 因此不可能失败 —— 真失败了也只是"没插进去"，不会破坏别的状态。
    - `value_var_subst()`：`part_position_new()` 返回 NULL 即 `goto subst_oom`（报
      "out of memory" 并放弃这条描述），`offsets_clone()` 失败同样报错而不是跳过；七处
      `ha_string_append_parts` 全部检查，新增 `subst_oom:` 标签统一报告。
    - 其余 `ha_string_append*`：`load-service.c` 续行合并失败 → `report_parse_error` + `break`；
      `dinit-monitor.c` 的 `%n`/`%v`/`%s` 与两处事件数据追加失败 → `goto expanded_oom` /
      报错退出（一条缺参数的 notify 命令会去执行别的东西）；`dinitctl.c` 五处协议读取失败 →
      释放并返回 NULL / `EXIT_FAILURE`；`daemon/dinit.c` 的 `--cgroup-path` 失败 → `return 1`。
    - 顺带修一个**错误传播**缺陷：`dio_istream_get_line()` 里"保证空串已分配"的
      `ha_string_append_parts(dest, "", 0)` 失败时只 `return false`，没有置
      `is->string_failed`，于是 `file_input_stack_getline()` 把它当成 EOF——**描述文件被截断
      一半却加载成功**。这是本轮 `oom-tests` 先暴露出来的：改完 env 原子性后注入点位移，
      arm=45/188/364 变成"chain 没有依赖却加载成功"。置 `string_failed` 后三处全绿。
    测试：
    - 删掉上一轮那条恒真的 `CHECK(undef_ok || true, ...)`（评审第 4 条，确实是我写错）。
    - 新增 `probe_atomic(arm)`（arm = 1..8）：对"覆盖已有变量 / undefine 已有变量 /
      import 已有变量"三种操作，注入后断言 **成功则新状态、失败则旧值原样**，并且用
      `environment_build_from_parent()` 构建出的 map 来验证（子进程真正看到的东西），
      不是查内部集合。`env-oom-tests` 264 → **304 checks**（注入点仍 232）。
    - 变异验证：把 `environment_set_var()` 改回"先 erase 后 strdup"并去掉 reserve →
      `env-oom-tests` 红两条：`arm=2: overwrite failed but the variable is "(absent)"`；
      恢复后 304 全绿。

169. **"先分配后提交"修好了修改，没修好构建：被 undefine 的变量在 OOM 时又回来了**。
    第 168 条让五个 env 修改函数变成原子，评审接着往下看一步：**读路径**。
    `environment_build_from_parent()` 的做法是"先把父环境整份拷进 `env_list` 与索引，最后再遍历
    `undefine` 集合逐条删除"。两步都依赖索引：
    - 第二步的删除走 `env_map_table_lookup()`；索引分配失败（`env_map_ensure_table()` 返回 false，
      没人检查）时 lookup 恒返回 -1，于是"这个变量不存在，不用删" —— **描述文件明确要求从子进程
      环境里删除的变量，在内存耗尽时重新出现在子进程环境里**。这不是"少了个索引"，是环境隔离语义
      整体失效：`SECRET_TEST=value` 只要在 `@meta`/env 文件里被 undefine 过，OOM 时就会交给服务。
    - 反过来，拷贝阶段每次 append + insert 各自 `malloc`，任何一处失败都只 `return map`，
      调用方无从知道"这是一份不完整的环境"，照样 exec。
    修法（评审给的方向就是"不要让构建静默降级"）：
    - **过滤与索引解耦**：拷贝父条目时直接 `dinit_hashset_contains_sv(&env->undefine, &name)`，
      命中就跳过。这是一次纯查找、不分配、不看索引 —— 索引在不在都不影响"哪些变量该出现"。
      顺带删掉整段"事后删除"逻辑（原来每删一个变量还要重建整张索引表，白花 O(n²)）。
    - **构建失败必须可见**：`env_map_t` 新增 `bool failed`，新增 `env_map_failed()`；
      `env_map_fail()` 负责 free + 重置 + 置位。`environment_build_from_parent()` /
      `environment_build_excluding()` 的任何失败路径都走 `env_map_fail()`，返回的 map
      **列表为空且 `failed == true`** —— 不交半成品。父 map 构建失败同样向上传播。
    - 八个调用方全部检查：`control.c`（QUERYENV 失败 → `control_conn_do_oom_close`）、
      `load-service.c` 四处（`daemon_settings_init` / env-file 分支 / pre-pass 后的重建 /
      check 两遍解析）、`proc-service.c`（→ `failure_out`，stage `ES_READ_ENV_FILE`）、
      `dinit-check.c`（→ 退出码 1）、`dinitctl.c`（→ `EXIT_FAILURE`）。
    - **一个自己找出来的同源缺陷**：`environment_build_excluding()` 里 `if (env->keep_parent_env) { }`
      是个**空块** —— 上游在这个分支里查 `undefine.contains(name)`，移植时漏了。也就是说
      `environment_build()`（settings 环境、父 map 都走它）从来没有过滤过 undefine，
      与索引无关、**不需要 OOM 就能复现**。已补上同样的检查。
    测试：
    - `run_scenario()` 新增断言：**被成功 undefine 的变量不得出现在构建结果里**（按名字扫
      `env_list`，不经索引）；`failed` 的构建必须 `env_list_count == 0`。
    - 新增 `probe_build_direct(arm)`：直接打 `environment_build()`（excluding 那条路），
      父环境有 `PDIRECT`、对象里 undefine 它，扫 arm = 1..8，断言"要么整体失败且空，要么不含
      `PDIRECT` 且列表与索引一致"。
    - `env-oom-tests` 232 注入点 / 304 checks → **224 注入点 / 375 checks**：注入点减少是因为
      删掉了"事后删除 + 每次重建索引"，可失败的分配点本身就少了；断言的语义反而更严格。
    - 两条变异都红：① 删掉拷贝阶段的 undefine 过滤 → 28 条红；② 把 `environment_build_excluding()`
      的检查删回空块 → 5 条红（`arm=5..8: undefined variable "PDIRECT=from-parent" reached the
      built environment`）。

170. **失败语义契约（第四层产物）**。评审给的方法论里，前三层是语法、机制、失败语义，第四层是
    "系统性验证与收敛"，它最重要的产物不是更多代码，而是一份**可维护的失败语义契约**：每个可能
    失败的操作都要写清 ①失败条件 ②错误传播路径 ③资源归属 ④失败后的状态 ⑤对应测试与变异。
    本轮把它落成 `FAILURE-CONTRACT.md`（仓库根，与本文并列）：按模块列出"可失败的分配点 / 谁能
    看见这个失败 / 失败后的不变量 / 覆盖它的测试"，覆盖 env 构建与修改、服务加载、进程启动、
    控制协议、工具侧五块，并把"故意偏离上游"的三处（`proc_timer_arm_rel` 失败即 SIGKILL、
    env 构建失败即拒绝加载、`dio_istream_get_line` 失败不当 EOF）单独标出。
    这份文档的用途是**评审可核对**：以后任何一次改动若破坏了其中一条，要么测试红，要么必须同时
    改文档说明为什么允许例外。

171. **服务记录的字符串配置仍是"先释放、再分配、失败不报"**。第 169 条把环境构建的失败通道打通了，
    评审接着指出同一类问题的另一块**没有覆盖到**：`service_record` 上的配置字段。
    - `service_record_set_socket_details()`：`free(svc->socket_path)` 之后才 `strdup`，返回值是
      void。OOM 时服务**配置了 `socket-listen` 却没有 socket 路径**，记录照样加载、照样启动 ——
      它会在别处（或根本不）创建 socket。权限、属主也在同一次调用里被改掉了，没有事务性。
    - `service_record_set_chain_to()`：同样的顺序，失败后 `start_on_completion` 变成 NULL。
      调用方 `create_service_from_settings()` 紧接着还 `free(settings->chain_to_name)`，
      原始配置串也丢了 —— `chain-to` 要求的"随另一个服务启动"直接消失，加载不失败。
    - `service_record_set_service_dsc_dir()`：同样模式；`load_reload_inner()` 里连 `path_copy`
      的 `malloc` 失败也只是"跳过设置"，记录看起来像没有描述文件。
    - `service_record_init_loading()`：调用 `service_record_init()`（第 21 轮已改 bool）却不看
      返回值，名字分配失败也会把记录标成 `is_loading`（该标志会抑制 reload 并改变控制协议报告）。
      这个接口当前没有调用点，属于潜在缺陷（评审也这样定性）。
    修法（把第 24 轮的"先分配、后提交"推广到记录层）：
    - 三个 setter 改 `bool`：先 `strdup` 副本，成功后才 `free` 旧值并提交；失败时旧路径、旧权限、
      旧属主、旧 chain-to、旧目录**全部原样**。
    - 调用方检查：`create_service_from_settings()` 的 socket / chain-to 两处失败 →
      `load_description_errors++` + `load_error_was_dep = true` + 销毁记录 + `return nullptr`
      （上游是 `std::string` 赋值抛异常，加载失败，方向一致）；`load_reload_inner()` 的
      描述目录两处失败（`path_copy` 分配失败 / 复制失败）→ 记录加载失败。
    - `service_record_init_loading()` 改 `bool`，init 失败即返回 false 且**不置位** `is_loading`。
    改这段时被自己的注入测试抓出两个顺序问题（都是真实的悬垂风险，不是测试较真）：
    - **失败销毁前必须断链**：`load_reload_inner()` 失败时记录已经进图（甚至吸收了占位记录），
      直接 `service_record_destroy()` 让依赖方保留悬垂 `service_dep_t`，`oom-tests` 在
      `dep_depth_updater_add_potential_update()` 里段错误（arm=424）。改为
      `service_record_prepare_for_unload()` → `service_set_remove_service()` →
      `service_record_destroy_record()`（用后者，否则记录本身泄漏）。
    - **会失败的配置提交要放在建链接之前**：描述目录的复制移到 consumer-of 链接与占位记录吸收
      之前，失败时记录还是干净的，销毁无需还原关系（否则 `log_consumer` 一端悬垂，arm=760/761
      在测试的 `check_graph()` 里崩）。
    测试：
    - 新增 `case_record_config_oom()`（`oom-tests`，`main` 里随 `case_add_service_oom()` 一起跑）：
      对三个 setter 各"先设旧值 → 注入一次分配失败 → 断言要么新值完整提交、要么旧值原样，
      且注入撤销后重试必须成功"；第四段断言 `init_loading()` 在名字分配失败时返回 false 且
      `is_loading` 保持 false。
    - `oom-tests` 763 个注入点全部通过（0 不一致、0 崩溃）。注入点数不变是正常的：这轮修的是
      "分配失败后怎么处理"，不改变分配次数；变化是那 763 个点里原本被吞掉的失败现在会让加载失败，
      任何一步留下悬垂链接都会在 `check_graph()` / 依赖深度更新里暴露。
    - 变异：把 `set_chain_to()` 改回"先 free 再 strdup 且永远返回 true" → 两条红
      （`a committed chain-to is "(null)"`）；恢复后全绿。

172. **C2y 实测构建的三处硬失败，以及控制协议失败原因的归类**。这一轮输入是别人的 aarch64
    Arch Linux 实测日志（gcc 16.1.1 + clang 23.1.7，`-Dc_std=c2y -Dwerror=true`，带 libcap）：
    构建在两类地方直接失败，另外评审从代码里指出第 171 条留下的 `load_error_was_dep` 用错了。
    - **`dinitctl` 链接缺 `-lcap`**（日志里 8 个 `undefined reference to cap_*`，`collect2: error: ld
      返回 1`）。`meson.build` 里 `dinit_exe` / `dinit_check_exe` / 各 `test_exes` / `oom_exe` 都写了
      `dependencies : cap_dep`，唯独 `dinitctl_exe` 漏了；而 `ctl_src` 含 `service_src`
      （`proc-service.c` 里有 `cap_setuid` / `cap_iab_set_proc` / `cap_set_secrets` 等
      `SUPPORT_CAPABILITIES` 分支），capabilities 打开时必然链接失败。这不是"只有 aarch64 才有"的
      问题，任何 `-Dcapabilities=enabled` 的构建都会踩到。
      修法：补 `dependencies : cap_dep`。验证方式（本机没有 libcap 头，不能真编）：造一个只含
      `usr/include/sys/capability.h`（空）和 `usr/lib/x86_64-linux-gnu/libcap.a`（空归档）的假
      sysroot，`meson setup -Dcapabilities=enabled -Dcap_root=<fake>`，然后看 `build.ninja`：
      修前 `build dinitctl:` 的输入只有 `.o`，修后末尾是 `| .../libcap.a`，与 `dinit` 一致。
    - **`meson_version : '>=0.60.0'` 与 `File.full_path()` 不一致**（Meson 警告：用了 1.4.0 才有的
      `file.full_path`）。`paths_header` 是 `configure_file()` 的产物，`add_project_arguments('-include',
      ...)` 只需要一个字符串路径：改成 `meson.current_build_dir() / 'dinit-paths.h'`
      （`/` 路径运算符 0.49 起，`meson.current_build_dir()` 0.56 起），不去抬最低版本。
      试过直接传 File 对象，Meson 1.12 明确报 `argument 2 was of type "File" but should have been
      "str"`，所以不是可行解。
    - **clang 的 `-Wunused-but-set-global`（`dinit-log.c:39`）**：`static struct service_set
      *log_services` 全仓只有 `setup_log_console_handoff()` 一处写入，从不读取。对照上游：
      `dinit-log.cc` 的同名 `services` 在 `buffered_log_stream::release_console()` 里被用来
      `pull_console_queue()` + `process_queues()`；本移植这条路径已经由
      `service_record_release_console()`（`service.c`）→ `service_set_pull_console_queue(svc->services)`
      承担，所以 `log_services` 是移植时留下的死变量，不是"少写了一半"。删除变量、删除
      `setup_log_console_handoff()` 本身、以及三个调用点（`daemon/dinit.c`、`state-tests.c` 两处）。
      同时按同一类问题扫了全仓"文件作用域 static 变量只出现两次"的情况，剩下 5 个（`min_compat_version`、
      `env_file_path`、三个 vtable）都是"定义 + 一次读取"，不会触发该警告。
    - **`-Wdeprecated-octal-literals`（`load-service.c:1864/1868`）**：`0600` / `0666` 是上游默认值，
      但 C2y 起八进制字面量要求 `0o` 前缀，而本机的基线构建是 `-std=c18`（gcc 11 不认识 `0o`），
      写成 `0o600` 会破坏现有环境。全仓扫出代码里的 11 处八进制字面量，统一换成 `S_I*` 位或：
      `dinit.c` 的 `0644`，`load-service.c` 的 `0600` / `0666`，`load-tests.c` 的 `0755` ×2 / `0640`，
      `oom-tests.c` 的 `0600` ×2 / `0640` / `0644`。注释里的 `010` / `077` / `07777`（解释上游解析
      语义的文字）保留原样，它们不是字面量。
    - **`load_error_was_dep` 的语义与上游不一致**（评审新发现，也是第 171 条自己写错的地方）。
      这个标志只用来回答一个问题：这次加载失败该报 `CP_RPLY_SERVICE_LOAD_ERR` 还是
      `CP_RPLY_SERVICE_DESC_ERR`（`control.c` 里 `load_service_last_error_was_dependency()`）。
      上游的判据是异常类型（`src/control.cc:182-204`）：`service_description_exc` → `SERVICE_DESC_ERR`，
      `service_not_found` → `NOSERVICE`，**其余** `service_load_exc`（`service_load_error` 读文件系统失败、
      `service_cyclic_dependency`、依赖加载抛上来的）→ `SERVICE_LOAD_ERR`。
      第 26 轮把 socket / chain-to / 描述目录三处新增失败路径都写成 `true`，等于把"服务自己的配置
      存不下来"报成"依赖加载失败"，客户端拿到的错误码是错的。按上游判据逐点核对后，12 处
      `true` → `false`：`create_service_from_settings()` 的 socket 复制、chain-to 复制；
      `load_reload_inner()` 的 passwd 变量导出、记录无名、export-service-name、merge 环境、
      `daemon_settings_init`、读描述 OOM、描述目录两处、reload 时的 log consumer 冲突、
      吸收占位记录失败。保留 4 处 `true`：依赖加载失败两处（`couldn't load dependency`）、
      循环依赖两处（加载栈重名、`dep_graph_reaches_self`）。
      顺带把这条判据补到那些"失败但不报"的路径上，否则控制协议根本走不到错误码分支
      （`control.c` 只在 `load_service_description_errors() != errs_before` 时才回
      DESC_ERR/LOAD_ERR，否则一律 NOSERVICE）：`argval` 复制失败、打开描述文件失败（按上游
      `service_load_error` 归 `true` = LOAD_ERR）、`dio_istream_init_fd()` 失败、
      `service_set_add_service()` 失败、`update_depenencies()` 失败，现在都记
      `load_description_errors++` + 首条错误 + 正确分类；reload 被拒绝（`check_settings_for_reload()`
      或 `update_*` 失败）原先只有一份 NAK、日志里什么都没有，现在按 `service_load_error_type_t`
      写出原因。
    - **`load_reload_inner()` 的两条 absorb 失败路径回滚不完整**（评审要求重查）。占位记录吸收
      失败、或"改了类型/日志类型但还有 log consumer"被拒绝时，代码是
      `service_set_remove_service()` + `service_record_destroy()`：既不解除已经建立的依赖链接，
      也不清消费方 `log_consumer` 反链（`service_record_destroy()` 只释放自己的数组，不调 vtable），
      消费方会留着指向已释放记录的指针。改为与描述目录失败路径一致：撤销 consumer 反链 →
      `service_record_prepare_for_unload()` → `service_set_remove_service()` →
      `service_record_destroy_record()`。
    测试（`oom-tests`）：
    - `error-class`：新增一个没有任何依赖的服务（`socket-listen` + `chain-to`），`main` 里对它的
      每个分配点 fork 一次，断言"加载失败时 `was_dependency == false`"以及撤销注入后必须能加载。
      **176 个注入点**，全部判为描述错误。
    - `absorb`：`p` ← `c` ← `d` 的消费链，卸载 `c` 得到占位记录，再加载 `c`，每个分配点 fork
      一次并检查没有任何记录指向集合外的消费者（**103 个注入点**）。
    - `case_reload_type_change()`（确定性，不注入）：占位记录还持有管道时把描述改成
      `log-type = none`，重载必须被拒绝、且 `p` 不得悬垂；改回 `pipe` 后必须能加载。
    - `check_graph()` 增加一条只比较指针的悬垂检查（原先的双向检查要解引用另一端，只有两端都活着
      时才能发现问题）。
    - `oom-tests` 主扫描仍是 **763 个注入点 / 0 不一致 / 0 崩溃**；`env-oom-tests` 224 / 375 不变；
      `b1` 23 项 22 过 1 skip；`bstrict`（`-Dwerror=true`）15/15。
    - 变异：把 chain-to 复制失败改回 `true` → `error-class` 红 2 条（arm=169/170）；
      把 absorb 拒绝路径改回旧销毁方式 → `absorb` 红 103 条 + 确定性 case 红 1 条
      （`p names a consumer that is no longer in the service set`）。

173. **aarch64 链接 `environ@@GLIBC_2.17` 失败，以及 C2y 下的两处 clang 警告**。第 172 条修完后，
    同一台 aarch64 机器（gcc 16.1.1 / clang 23.1.7，`-Dc_std=c2y -Dwerror=true`）又走到下一层，
    暴露的是**与架构相关的真实缺陷**，不是 lint 噪声。
    - **`unresolvable R_AARCH64_ABS64 relocation against symbol 'environ@@GLIBC_2.17'`**
      （`settings-tests` / `load-tests` / `state-tests` 三个可执行文件链接失败，报错位置都是
      `baseproc-sys.c.o(.data.rel+0x90)`）。根因在 `src/service/baseproc-sys.c`：

      ```c
      bp_sys_t bp_sys = {
          ...
          .environ_ptr = &environ,
      };
      ```

      `bp_sys` 是文件作用域数据，`.environ_ptr = &environ` 会在 `.data.rel` 里生成一个**指向
      版本化 glibc 数据符号的绝对重定位**。x86_64 上链接器能把它解析成动态重定位，所以本机一直
      没暴露；aarch64 的 `ABS64` 对这类符号无法解析，直接报错。也就是说这不是"aarch64 才有 bug"，
      而是"x86_64 恰好容忍了这段不可移植的写法"。
      修法：不再把 `&environ` 放进静态初始化的表里。删掉 `bp_sys_t` 的 `environ_ptr` 字段与
      初始化项，`bp_environ_ptr()` 改成在函数里取地址：

      ```c
      static inline char ***bp_environ_ptr(void)
      {
          return &environ;      /* 运行期取址：PC 相对，不产生 .data.rel 绝对重定位 */
      }
      ```

      `dinit-env.c` 里唯一直接使用该字段的地方（`char ***envpp = bp_sys.environ_ptr;`）改用
      `bp_environ_ptr()`。验证：`objdump -r b1/cptests.p/src_service_baseproc-sys.c.o` 里
      **不再有** `environ` 的条目（修前 `.data.rel` 里有一项），`.data.rel` 只剩函数指针表；
      `.data.rel` 段本身仍存在（`bp_sys` 里都是函数指针），但不再引用任何外部数据符号。
      顺带扫了全仓"文件作用域静态初始化里取地址"的写法，只剩
      `load-service.c` 的 `.settings = &settings`（局部复合字面量，不产生外部重定位），
      同类隐患目前只有这一处。
    - **`shutdown_watch_watcher` set but not used（`dinit.c:528`，clang C2y 的
      `-Wunused-but-set-global`）**。这个警告指向一个真实缺陷而不是死变量：它是"关机卡住"
      定时器的句柄，在启动时武装（`dinit.c:824`）、在回调里重新武装（`:565`）、回调进入时置
      `DINIT_WATCHER_INVALID`，**但从没有任何地方取消它**。服务全部停止、事件循环结束后，
      定时器仍挂在 loop 上，句柄也没人再需要。C2y 之前 GCC 不检查"文件作用域的 set-but-unused"，
      所以一直没人发现。
      修法：在事件循环真正结束的位置（`SDT_REMAIN` 的 `goto run_event_loop` 之后、
      `if (am_system_mgr)` 之前）取消它：

      ```c
      if (shutdown_watch_watcher != DINIT_WATCHER_INVALID) {
          dinit_event_loop_remove_timer(dinit_event_loop, shutdown_watch_watcher);
          shutdown_watch_watcher = DINIT_WATCHER_INVALID;
      }
      ```

      改完之后变量被真正读取，警告随之消失；语义上"关机已经完成，不再需要卡住报告"也更正确。
      这条没有可独立观察的测试面（取消一个即将随进程消失的定时器），由
      `console-tests` / `monitor-tests` 的真实 dinit 退出流程覆盖。
    - **`-Wparentheses-equality`（`dinitctl.c:543`、`:597`）**：`if ((cmd_args.count == 0))`
      外层括号是多余的，去掉即可。`if (!(cmd_args.count == 0))`（`:587`）不动 —— 那里的括号是
      取反所必需的，clang 也不报。
    数字不变：`b1` 23 项 22 过 1 skip；`oom-tests` 763 + `error-class` 176 + `absorb` 103；
    `env-oom-tests` 224/375；`bstrict` 15/15。这一轮没有新增失败分支，只改了三处"能编过但
    不可移植/不干净"的代码。

174. **`bp_fcntl()` 丢掉第三个参数（FD_CLOEXEC 从未生效）、timer 注册失败静默、`-Dstatic_link` 缺静态
    libcap 探测、四个未使用的 `mb_append_*`**。第 29 轮。
    - **`bp_fcntl` / `bp_open` / `bp_openat` 三个 wrapper 声明成 `...` 却只转发前两个参数。**
      `baseproc-sys.h` 里原本是：

      ```c
      static inline int bp_fcntl(int fd, int cmd, ...)
      {
          /* TODO: varargs forwarding for fcntl commands requiring an argument. */
          return bp_sys.fcntl(fd, cmd);
      }
      ```

      后果不是"少一个功能"，而是**安全语义没生效**：
      `bp_fcntl(control_socket[0], F_SETFD, fdflags | FD_CLOEXEC)` 的第三个参数被丢掉，
      `F_SETFD` 只是把原来的 flags 又写回去，`FD_CLOEXEC` 从未设上 —— daemon 侧的控制
      socket（以及 notification pipe）会被它启动的每个服务继承。
      修法：**不**在单个 varargs 函数里按 `cmd` 做 `switch`（C 无法可移植地把 `va_list`
      转发给变参函数指针 `bp_sys.fcntl`，而 `va_arg` 读取调用者没传的参数是 UB），
      而是拆成成对的 wrapper：

      ```c
      static inline int bp_fcntl(int fd, int cmd)              { return bp_sys.fcntl(fd, cmd); }
      static inline int bp_fcntl_arg(int fd, int cmd, int arg) { return bp_sys.fcntl(fd, cmd, arg); }
      static inline int bp_open(const char *p, int flags)      { return bp_sys.open(p, flags); }
      static inline int bp_open_mode(const char *p, int flags, mode_t mode) { ... }
      static inline int bp_openat(int dirfd, const char *p, int flags) { ... }
      static inline int bp_openat_mode(int dirfd, const char *p, int flags, mode_t mode) { ... }
      ```

      4 个 `bp_fcntl` 调用点按语义落位：`F_GETFD` 两处（无参）留在 `bp_fcntl`，
      `F_SETFD` 两处（有参）改调 `bp_fcntl_arg`。`bp_open_mode` / `bp_openat_mode` 目前没有
      调用点（12 个 `bp_open`、3 个 `bp_openat` 都无 `O_CREAT`，两处真正 `O_CREAT` 用的是
      真实 `open()`），保留是为了让"要走 mode 的调用"有唯一正确入口。
      验证三层：
      1. `proctests` 新增 `case_baseproc_wrappers()`（15 条断言）：`F_GETFD` 双向
         （先清 `FD_CLOEXEC` 断言 0，再置位断言非 0）、`O_CREAT|0600` 创建后 `st_mode & 0777 == 0600`、
         `bp_openat_mode` 的 `0640`（用不同权限值防止写死）、两参 `bp_open` 仍能打开前者创建的文件。
      2. 变异：`bp_fcntl_arg` 丢掉 `arg` → 红 1 条；`bp_open_mode` 丢掉 `mode` → 红 2 条。
      3. 端到端 `tests/cloexec-check.sh`（新增手工脚本）：起真实 dinit，加载一个
         `options = pass-cs-fd` 的 process 服务，再逐个读 `/proc/<dinit-pid>/fdinfo/*` 的
         `flags` 字段，检查所有 `socket:[...]` fd 是否带 `O_CLOEXEC(02000000)`。
         变异版（丢参）→ `socket fds with CLOEXEC=1 without=1`，脚本 rc=1；修复版 →
         `with CLOEXEC=2 without=0`，rc=0。
      顺带修了测试替身 `test_open()` 同样丢 `mode` 的问题 —— 否则它会把
      `bp_open_mode` 的权限断言悄悄掩盖掉。
    - **timer 注册失败静默**（`dinit_event_loop_add_timer` 失败返回 `DINIT_WATCHER_INVALID`）。
      没有只修评审点到的那两处，而是把全仓 5 个调用点逐个核对：

      | 调用点 | 修前 | 处理后 |
      | --- | --- | --- |
      | `proc-service.c` `proc_timer_arm_rel()` | 已返回 bool 并由调用者处理 | 不动 |
      | `dinit.c` `flush_log()` | 已判 INVALID → 立即置 `log_flush_timer_expired` | 不动 |
      | `dinit.c` `shutdown_watch_cb()`（重武装） | 不检查 | 打一条 WARN 后停手（句柄保持 INVALID，不再重试） |
      | `dinit.c` `dinit_main()`（首次武装） | 不检查 | 打一条 WARN 后继续启动 |
      | `shutdown.c` 关机超时定时器 | 不检查（**评审没提，同类缺陷**） | INVALID → 不等超时，立即 `kill(-1, SIGKILL)` 并说明 |

      `shutdown.c` 那处最危险：定时器没注册上，`while (!timeout_reached)` 就是在等一个永远
      不会来的回调，OOM 时关机直接卡死。宁可少等 1 秒直接 KILL，也不能挂住。
      `dinit.c` 两处打 WARN 后调用 `flush_log()`，与该函数启动阶段其它告警的写法一致。
      **测试空白（如实记录）**：daemon / shutdown 的主流程不在单测目标里，要注入得精确 arm 到
      启动序里的那一次分配，收益低于噪声，因此这两处只有编译 + 审查 + 现有 23 项集成测试覆盖。
    - **`-Dstatic_link=true` + capabilities：`ld: cannot find -lcap`。** 根因不是"发行版没装
      `libcap.a`"这一层，而是探测语义：`cc.find_library('cap')` 只按文件名找，找到的是
      `libcap.so`；`-static` 进了链接参数后 ld 只接受 `libcap.a`，于是编译完 268 个目标才在
      每个可执行文件上各报一次。
      修法：`static_link` 打开时改用 `cc.find_library('cap', static: true)`（`static:` 关键字
      需要 Meson ≥ 0.63，更老的 Meson 退回普通查找，`meson_version` 门槛仍是 0.60），并分档处理：
      - `capabilities=enabled` 且没有 `libcap.a` → **配置期报错**，文案明确给出两条出路
        （装静态 libcap，或 `-Dcapabilities=disabled`）；
      - `capabilities=auto` → 回退 disabled，打印
        "`-Dstatic_link=true` needs libcap.a, only a shared libcap is present"；
      - `static_link` 下不再追加 `-Wl,-rpath`（静态链接时无意义，ld 会告警）。
      验证（假 sysroot 三场景）：`fakecap`（有 `.a`）+ `static` + `enabled` → `capabilities: enabled`，
      `build.ninja` 里 `-static` 在、`rpath` 出现 0 次、`-L<fakecap>/usr/lib/x86_64-linux-gnu` 在；
      `fakecap-so`（只有 `.so`）+ `static` + `enabled` → 配置期 ERROR；同组合 + `auto` →
      "building without"，配置成功。
      glibc 静态链接时 `getgrnam` / `getpwuid` / `getpwnam` / `initgroups` 的警告来自 glibc 自身
      （静态二进制运行期要求同版本共享库），与本移植无关，不动。
      **这一条修的是"构建系统必须早失败且给出可操作的错误"，不等于"Arch 上静态链接一定可行"**：
      发行版是否提供 `libcap.a` 属环境事实。
    - **`dinitctl.c` 四个未使用的 `static inline`**（clang C2y `-Wunused-function`）：
      `mb_append_u32` / `mb_append_int` / `mb_append_size` / `mb_append_trigger`。`membuf_t`
      包装里仍在用的是 `mb_append_data` / `mb_append_char` / `mb_append_u16` / `mb_append_handle`
      （`mb_append_data` 全文件 8 处引用），四个丢掉类型包装的直接删。
      另对全仓 `static inline` 做了引用计数扫描：还有 **50 个**（全部在头文件里）只有定义没有调用点；
      clang 只对 `.c` 文件内的 unused static inline 报警，头文件里的不报，而它们大多对应上游同名
      inline 函数（`fd_holder_*`、`securebits_*`、`file_pos_*`、`dsv_*` 等），属"保留的 API 面"，
      本轮不动，记在这里备查。
    - **评审建议的 GCC `-fanalyzer` 双扫描**：本机只有 gcc 11.4（无 clang）。按
      `b1/compile_commands.json` 把 **23 个 `src/**.c`** 全部以 `-fanalyzer -fsyntax-only` 重跑一遍，
      先验证 analyzer 确实工作（一个 `malloc` 泄漏样本能被报 `-Wanalyzer-malloc-leak`）。
      结果：**0 条诊断**。clang static analyzer 在本环境无法执行，需要在有 clang 的机器上补跑。
    数字：`proctests` 1136 → **1151**（新增 `case_baseproc_wrappers()` 的 15 条），
    `cptests` 1221、`load-tests` 353、`state-tests` 670、`oom-tests` 763 + `error-class` 176 +
    `absorb` 103、`env-oom-tests` 224/375、`b1` 23 项 22 过 1 skip、`bstrict` 15/15 均不变。

175. **第 29 轮引入的 C2y 回归、`F_SETFD` 返回值、"没触发"的证据，以及第 174 条那条静态分析
    结论的方法错误**。第 30 轮。
    - **我自己又写回了 C2y 弃用的八进制字面量。** 第 27 轮刚把 11 处 `0600`/`0666` 改成 `S_I*`
      位或，第 29 轮新增的 `case_baseproc_wrappers()` 里又出现了 `0600` / `0640` / `0777`
      （clang C2y `-Wdeprecated-octal-literals`，`-Dwerror=true` 下 6 条 error）。改法同第 27 轮：
      `S_IRUSR | S_IWUSR`、`S_IRUSR | S_IWUSR | S_IRGRP`、`S_IRWXU | S_IRWXG | S_IRWXO`。
      现在全仓（`src/`、`tests/`）不含八进制整数字面量（`load-tests.c` 里的 `"0640"` 是配置
      文件内容，不是 C 字面量）。
    - **`last_sig_pid` set but not used**（clang C2y `-Wunused-but-set-global`，`proctests.c:124`）。
      不是死变量，而是**缺一条断言**。补成 `CHECK(last_sig_pid != 0 && last_sig_pid != -1)`：
      允许 `-pgid`（杀整个进程组，`proc-service.c:1212/2540` 就是这么用的），禁止 `0`（自己的
      进程组）与 `-1`（全系统）。
      过程记录：第一版写成 `CHECK(last_sig_pid > 0)`，**57 条用例立即红** —— 说明 `-pgid` 是
      真实存在的调用形态。这条误报本身把"信号目标不变量"钉清楚了。
    - **`F_SETFD` 的返回值没有检查**（评审第 2 点）。新增 helper：

      ```c
      static inline bool bp_set_cloexec(int fd)
      {
          int flags = bp_fcntl(fd, F_GETFD);
          if (flags == -1) return false;
          return bp_fcntl_arg(fd, F_SETFD, flags | FD_CLOEXEC) != -1;
      }
      ```

      两处调用点改成 **fail closed**：设不上 CLOEXEC 就不启动服务（宁可启动失败，也不把描述符
      交给子进程）。
      - control socket：报错 + 手动关闭四个 fd + `return false`；
      - notification pipe：报错 + `goto out_cs_h`（该标签清 control socket、pipe、log fd）。
      新增 `case_cloexec_fail_start()`：让 `F_SETFD` 返回 `-1`（`F_GETFD` 仍走真实实现），
      两段分别覆盖 notify pipe 与 `pass-cs-fd` 的 control socket，断言服务停在 `SS_STOPPED`
      且 `next_fake_pid` 未变（**没有 fork**）。
      变异（把 `!bp_set_cloexec(...)` 改回 `(void) bp_set_cloexec(...)`）→ 红 2 条：
      `testproc state is STARTING, expected STOPPED` + `next_fake_pid == pre_pid`。
    - **`bp_open` / `bp_openat` 的 `O_CREAT`：核对结论是"未触发"，并给出证据。** 评审要求
      "不能仅凭接口缺陷认定已触发"。HEAD 上两参版本共 15 个调用点，flags 全部列在这里：

      ```
      dinit-util.c:166   bp_openat(resolve_fd, cur_dirname, dir_search_flag | O_DIRECTORY)
      dinit-util.c:176   bp_openat(parent_dir_fd, cur_basename, O_RDONLY | O_NOFOLLOW)
      dinit-util.c:263   bp_open(".", dir_search_flag | O_DIRECTORY)
      dinit-env.c:769    bp_openat(resolve_fd, env_file_path, O_RDONLY | O_CLOEXEC)
      dinit-env.c:772    bp_open(env_file_path, O_RDONLY | O_CLOEXEC)
      load-service.c:2833/2843/2857/4141/4208/4860/4932/4966/4997   O_RDONLY [+O_DIRECTORY] [+O_CLOEXEC]
      proc-service.c:2854 bp_open(pid_file_c, O_CLOEXEC)
      ```

      没有一处 `O_CREAT`；`O_TMPFILE` 全仓 0 处；真正需要 `O_CREAT` 的两处（`dinit.c:1346`
      的 log 文件、`proc-service.c:1941` 的 logfile）用的是真实 `open()`，mode 没丢。
      **结论：缺陷从未被触发**，但它是个随时会踩的坑，所以在两参版本里加了
      `assert((flags & O_CREAT) == 0)`：debug 构建下误用会在调用点直接炸，而不是在
      `open()` 里拿到一个垃圾 mode。
    - **关机定时器 OOM 降级（评审第 4 点）：`subproc_buffer_append()` 不分配，所以不影响 SIGKILL。**
      该函数只做三件事：`dinit_event_loop_enable_fd()`（`link` 准备写事件）、`strlen`、环形缓冲区
      的逐字节 `memcpy`（`subproc-buffer.c:173-202`），**没有任何内存分配，也不可能失败**（`void`）。
      失败分支的执行顺序因此是：`kill(-1, SIGTERM)` → arm 超时定时器（失败则写一行提示）→
      **跳过等待**（`while (!timeout_reached && timer != INVALID)`）→ `kill(-1, SIGKILL)`。
      日志能力降级不会挡在 SIGKILL 前面。
      关机流程后续仍有两处等待，本轮**不改**，记录在案：`run_process()` 等 hook / swap / unmount
      子进程（与上游同构，子进程卡住则关机卡住）；`reboot()` 失败后的
      `while (true) dinit_event_loop_run(loop)`（"关机已无路可走"的故意行为）。
    - **第 174 条的 `-fanalyzer` 结论是假阴性，方法错了。** 那一轮我用的是
      `gcc -fanalyzer -fsyntax-only`，得到"23 个文件 0 条诊断"。`-fsyntax-only` 不生成 CFG，
      **analyzer 根本没有运行**。改成真实编译（`-c -o /dev/null -fanalyzer`）后同一批文件立刻
      出 8 条诊断：
      - `service.c` 6 条 `-Wanalyzer-null-dereference`：源头是
        `service_set_pull_console_queue()` 里"`dlist_is_empty()` 判空" 与 "`dlist_pop_front()`
        返回 NULL"两次调用的关联，分析器推不出来。修法是把不变量本地化：

        ```c
        service_record_t *front = dlist_pop_front(...);
        if (front != nullptr) {
            service_record_acquired_console(front);
        }
        ```

        6 条全部消失（`cptests` 1221、`proctests` 1214 不变）。
      - 全仓剩 2 条，**判定为误报并给出依据**：
        `control.c:862`（`add_service_dep` 在 1797 行已经 `if (from_service == nullptr ||
        to_service == nullptr ...) return`，analyzer 跨 `||` 链 + 早返回丢了状态）、
        `dinit-monitor.c:473`（`cargv[i]` 在第一个循环分配、第二个循环按同一上界 free，analyzer
        不做下标敏感分析）。
      - aarch64 上 gcc 16 的 `-Wanalyzer-fd-leak`：`move_fd()` 的 `dup2(fd, dest)` 被判
        "泄漏 dest"。POSIX 规定 `dup2` 原子关闭 `dest`，`move_fd()` 也 `close(fd)` 了源 fd，
        `dest` 是 0/1/2 且**必须在 exec 时保持打开**——误报。
    - **新增 `-Danalyzer=true` 构建选项。** 与其让 `-fanalyzer` 通过 `-Dc_args` 塞进去、再被
      `-Dwerror=true` 把"分析器放弃"变成构建失败，不如做成正式开关：

      ```bash
      meson setup banalyzer -Danalyzer=true -Dwerror=true
      ```

      选项固定加上 `-Wno-error=analyzer-too-complex`（"分析到此为止"是工具预算，不是代码属性）
      与三类**已裁定误报**的降级（`analyzer-fd-leak` / `analyzer-null-dereference` /
      `analyzer-malloc-leak`）——只降级、不关闭，warning 仍然出现在构建日志里。每个
      `-Wno-error=` 都用 `cc.has_argument()` 探测，老 gcc 不认识的参数不会传进去。
      本机（gcc 11.4）实测：`banalyzer` 全量构建 **rc=0**，`dinit` / `dinitctl` / `proctests`
      都产出，日志里只剩上面那 2 条误报与 `tests/unit/failalloc.c` 的两条（注入器故意泄漏）。
    - 数字：`proctests` 1151 → **1214**（`case_cloexec_fail_start()` 4 条 + `test_kill` 里的
      `last_sig_pid` 断言 59 处），`cptests` 1221、`oom-tests` 763 + `error-class` 176 +
      `absorb` 103、`env-oom-tests` 224/375、`bstrict` 15/15 均不变。

176. **同类改动只改了一处（`cptests` 的 `last_sig_pid`）、`O_TMPFILE` 也吃 mode、三处分析器
    诊断改成显式写法、以及"按类别降级"这个门禁漏洞的补法**。第 31 轮。
    - **`last_sig_pid` 在 `cptests.c` 里漏了。** 第 30 轮只修了 `proctests.c` 的同名变量，
      aarch64 上 clang C2y 立刻在 `tests/unit/cptests.c:1388` 报同一条
      `-Wunused-but-set-global`。**根因不是遗漏一处，而是我按报错位置改、没有扫同类。**
      这次先把全仓扫了一遍：脚本按"文件作用域 `static`（非 `const`）+ 标识符出现位置全部是
      写/自增/取址"筛出 20 个候选，逐个看上下文，真的只有一个：

      | 候选 | 结论 |
      |---|---|
      | `cptests.c:1388 last_sig_pid` | **真的只写不读**（声明 + 2 处赋值，0 次读） |
      | `dinit.c did_log_boot` | 读（`if (!did_log_boot)` 失败重试） |
      | `dinit.c log_flush_timer_expired` | 读（`while (... && !log_flush_timer_expired)`） |
      | `load-service.c load_quiet` | 读（日志宏 `if (!load_quiet)`） |
      | `oom-inject.c armed` | 读（`if (!armed)`） |
      | `dinit-log.c log_armed` | 取址后由回调读 |
      | `checks_run` / `*_next_id` / `dir_opts` / `service_dirs` | 报告与分配器里读 |

      修法与 `proctests.c` 一致：`test_kill` 里补 `CHECK(last_sig_pid != 0 && last_sig_pid != -1)`。
      **为什么要扫而不是只改一处**：本机 gcc 11 没有 `-Wunused-but-set-global`（那是 clang
      的检查），CI 上没有 clang，所以这类问题永远只在用户的 aarch64 + clang 实测里出现；
      再按"报错在哪改哪"处理，等于把编译器当唯一测试。
    - **`O_TMPFILE` 也需要 mode，而 `assert` 只挡了 `O_CREAT`。** 评审第 2 条：两参版本的契约
      应当把 `O_TMPFILE` 一起固定下来。Linux 上 `O_TMPFILE` 是 `__O_TMPFILE | O_DIRECTORY`
      的**组合**，所以判据是"这些位全在"，不是单 bit 掩码：

      ```c
      #ifdef O_TMPFILE
      # define BP_WANTS_MODE(f) (((f) & O_CREAT) != 0 || ((f) & O_TMPFILE) == O_TMPFILE)
      #else
      # define BP_WANTS_MODE(f) (((f) & O_CREAT) != 0)
      #endif
      ```

      两处 `assert` 改用 `assert(!BP_WANTS_MODE(flags))`；`case_baseproc_wrappers()` 里直接测这个
      谓词（`O_RDONLY|O_CLOEXEC` 假、`O_CREAT` 真、`O_TMPFILE` 真），不去真的触发断言。
    - **`open_with_dir()` 的 `path_buf`：把"首轮必然分配"写成显式条件。** gcc 13+
      `-Wanalyzer-null-argument` 报 `dinit-util.c:217` 的 `memcpy(path_buf, ...)` 可能是
      NULL。逻辑上是假阳性（`needed = link_len + 1 >= 2 > path_buf_size == 0`，首轮必走
      realloc），但分析器推不出 `needed > path_buf_size`。改成 `if (path_buf == nullptr ||
      needed > path_buf_size)`：语义完全等价，同时把不变量写在读代码的人能看见的地方。
    - **`ha_string_append_parts()` 的 `str->str_data`：同一类，同样改显式。** 分析器看
      `ha_string_reserve()` 里 `if (cap <= str->str_len) return true;` 这条提前返回，认为
      可能"reserve 成功但 buffer 仍是 NULL"。实际上此处 `n >= 1` ⇒ `new_len > str_len` ⇒
      reserve 必走 realloc 分支，成功即非 NULL。改成
      `if (!ha_string_reserve(str, new_len) || str->str_data == nullptr) return false;`。
    - **`notify_fd == -1` 但要求固定编号：说清楚，不靠 `dup2` 报 EBADF。** 原来
      `dup2(-1, force_notify_fd)` 返回 -1 后 `goto failure_out`，行为是对的，但读起来像是
      "dup2 顺带失败了"。加一行显式 `if (notify_fd == -1) goto failure_out;`（gcc 14+
      `-Wanalyzer-fd-use-without-check` 报的就是这一点）。
    - **"按类别降级"会掩盖同类真问题——用基线补上（评审第 3 条的意见成立）。**
      `-Wno-error=analyzer-null-dereference` 是按**诊断类别**降级，不是按位置，所以将来同类别
      的真问题也只留 warning。两条路：要么不降级（构建被已知误报卡死），要么降级 + 单独比对。
      选后者，新增 `tests/analyzer-check.sh <build-dir>` 与 `tests/analyzer-baseline.txt`：

      - 基线按 `文件 + 类别` 记录（不记行号，行号会漂移，一漂就得重新钉，钉几次就没人看了）；
      - 脚本 touch 全部 `.c` → 跑 `ninja` → 从日志里抽 `file -Wanalyzer-xxx` → 与基线做
        `comm -23`，**任何不在基线里的诊断都让脚本 exit 1**；
      - 反过来基线里有、这次没报的，只打一行 note（可能是修好了，也可能是这个 gcc 版本根本
        没有该检查）；
      - 修复过的那三处（`path_buf`、`ha_string` buffer、`notify_fd`）**故意不进基线**：它们
        要是回来了，脚本必须红。
      脚本是手工跑的，不进 `meson test`：一次全量 `-fanalyzer` 是分钟级，不是秒级。
    - **版本差异，说清楚哪些是本机验证过的。** 用户日志里的三条诊断来自新 gcc，本机 gcc 11.4
      复现不了：`-Wanalyzer-fd-leak` 是 gcc 12+、`-Wanalyzer-null-argument` 是 gcc 13+、
      `-Wanalyzer-fd-use-without-check` 是 gcc 14+。所以这三处的修法是**按语义论证的**
      （首轮必分配 / `n >= 1` ⇒ 必分配 / `-1` 必失败），本机能验证的是：改完 `proctests`
      1217、`cptests` 1224、`b1` 22 过 1 skip、`oom-tests` 763、`bstrict` 15/15 全绿，
      且 `banalyzer` 在 gcc 11 下只剩基线里那 4 条（`control.c` / `dinit-monitor.c` /
      `failalloc.c` ×2）。**真正消没消掉新类别的那三条，要等下一次在有新 gcc 的机器上跑
      `tests/analyzer-check.sh`**——这也是把它做成脚本而不是一次性手工核对的原因。

177. **编译器矩阵从一次性脚本变成仓库门禁，分析器那一行接上基线比对**。第 32 轮。
    - 背景：矩阵原本是装有多版本编译器的机器上的一段临时 shell，四个 `-Dwerror=true` 组合
      加一个 `-Danalyzer=true`。它能证明"编译通过"，但有两个空洞：
      1. **分析器那一行只把 ninja 输出 `tee` 到 `analyzer-build.log`，没有任何人比对**。
         `-Danalyzer=true` 里那几个 `-Wno-error=` 就是为了不打断构建，于是"构建成功"完全
         不代表"没有新诊断"——第 31 轮加的 `tests/analyzer-check.sh` 没有被调用，等于空转。
      2. **矩阵只构建、不跑测试**。"ALL BUILDS COMPLETED SUCCESSFULLY" 这句话里不包含任何
         行为验证。
    - 改法：新增 `tests/compiler-matrix.sh`（收进仓库），四行 `gcc|clang × c23|c2y` 全部
      `-Dwerror=true -Dbuildtype=debug`，第五行的出口改成 `tests/analyzer-check.sh`：

      ```bash
      run_analyzer() {
          ... meson setup ... -Danalyzer=true
          tests/analyzer-check.sh "$builddir"   # 它自己 touch + 重编 + 比对基线
      }
      ```

      分析器只在翻译单元真的被重编时才运行，所以 `analyzer-check.sh` 必须自己负责编译；
      矩阵脚本因此**不再**在它前面跑 `ninja`，否则全量编译两遍。
    - 三个实现细节，都是踩过的：
      - **`run_build` 里每一步都写 `|| return 1`。** `set -e` 对"从 `if` 条件里调用的函数"
        不生效，只写 `set -Eeuo pipefail` 时 `ninja` 失败会继续往下走，那一行还会被记成通过。
      - **某一行失败不中断其余行**：所有行用 `run_row` 包起来，最后打印 `passed` / `FAILED`
        汇总并 `exit 1`。用一个必失败行 + 必成功行验证过：失败被捕获、其余行继续、rc=1；
        全成功时 rc=0。
      - **`CC` 只在首次 `meson setup` 生效**，`--reconfigure` 改不了编译器，所以目录名必须
        带编译器名（`build-gcc-c23` 等）；脚本注释里写明了，避免有人原地换编译器。
    - `--with-tests` 打开后每行再跑 `meson test --no-suite long -j 4`（`-j 4` 是硬要求，
      四个集成脚本共用 `tests/*-out`）。
    - 本机（gcc 11.4）跑不了这个矩阵：`-std=c23` / `-std=c2y` 都不支持。所以本机能验证的是
      脚本自身的语法（`bash -n`）、失败汇总与退出码（用替身行），以及 `analyzer-check.sh`
      在 `banalyzer` 上的 rc=0；四行编译矩阵的真实结果来自用户环境。

178. **clang `scan-build` 首次全量：26 条去重诊断，其中 12 处是真缺陷/真缺口，其余 14 处是
    同一根因或误报**。第 33 轮。
    - 背景：`scan-build` 在 aarch64 上跑完报 `49 bugs found`（同一源文件被 `dinit.p` /
      `dinitctl.p` / `tests.p` 各编一遍，所以按 `file:line` 去重后是 **26 条**）。clang 的
      checker 集合与 gcc `-fanalyzer` 不同，之前 26 轮只做过 gcc 那一侧。
    - **根因只有一个，占了 9 条**：`dvec_reserve()` 允许 `elem_size == 0`。

      ```c
      void *new_data = realloc(vec->data, new_cap * vec->elem_size);
      ```

      `elem_size == 0` 时字节数是 0，`realloc(p, 0)` 在 glibc 上等价于 `free(p)` 并返回
      NULL（或一个不可用的唯一指针）。于是：
      - `dvec_push_back()` 的 `slot = data + count * 0` 拿到一个"零字节分配"的指针，
        调用者 `*slot = dn;` 写进去就是堆溢出（clang: `Use of memory allocated with size
        zero`，7 处：`load-service.c` 1963 / 2467 / 2485 / 3283 / 3374 / 3425 / 3685）；
      - 同一个 `vec->data` 在第二次 `realloc(p, 0)` 时可能已经被释放
        （clang: `Attempt to release already released memory`，`dinit-util.h:220`）；
      - `service_rlimits_init()` 写到 `dvec_get()` 返回的槽位（`load-service.h:113`）。

      修法是让这个组合直接失败，而不是"分配 0 字节然后当成成功"：

      ```c
      if (vec->elem_size == 0) return false;
      if (new_cap > SIZE_MAX / vec->elem_size) return false;
      ```

      这 9 条实际调用点的 `elem_size` 都是 `sizeof(T) > 0`（`dvec_init` 的调用点全是
      `sizeof(...)`），所以**缺陷没有在生产路径上被触发过** —— 但它是一个随时会被踩的接口
      缺口，而且 clang 的那 9 条报告全部由它解释。
    - **4 处真泄漏**（`unix.Malloc`）：
      - `options-processing.c:87/110`：`service_dir_pathlist_add()` 返回 `bool`，**失败时不
        接管字符串**，而调用点忽略了返回值，同时把 `home_service_dir_set` 置真 —— 字符串泄漏
        且后续逻辑以为目录已加。改成检查返回值、失败则 `free()` 且不置标志。
      - `load-service.c:4618`：同一模式，`dirload_service_set_init_with_dir()` 里 strdup 的
        `owned` 在 add 失败时泄漏（void 函数没有错误通道，至少不泄漏）。
      - `load-service.c:3740/3743`：依赖深度超限的提前返回里 free 了 `old_deps` /
        `dependents` / `after_list` / `before_list`，**漏了 `undo` 和 `added`**，而成功路径
        末尾是 free 的。补两行。
      - `dinit-env.c:144`（`env_map_init` 里重复 init 会覆盖旧表）**判定误报**：唯一能走到
        "已有表再 init" 的路径是 `env_map_ensure_table()`，它先判空；`env_map_fail()`
        先 `env_map_free()`（会把指针置 NULL）再 init。而且不能反过来"init 里先 free"——
        调用者常在未初始化的栈变量上调用它，那会 free 随机指针。**进 clang 基线**。
    - **2 处死存储**（`deadcode.DeadStores`）：`dinit-util.c:159` 的
      `close_parent_dir_fd = false;`（`begin:` 之后两个分支都会重新赋值）直接删掉；
      `load-tests.c:1352` 的 `service_record_t *e = ...` 在 1364 行被覆盖，改成只声明。
    - **2 处 `errno` 读两次**（`unix.Errno`，`dinit-iostream.c:173/456`）：原写法
      `os->io_error = (errno != 0 ? errno : ENOMEM);` 既读两次又依赖 errno 的初值。拆成
      malloc 失败（直接 `ENOMEM`，此时没有 errno 可读）与 `cpbuffer_init` 失败
      （`int saved_errno = errno;` 读一次）两条路。行为等价，语义明确。
    - **1 处空指针运算**（`core.NullPointerArithm`，`load-service.c:1630`）：空视图可能带
      NULL 指针，`wsp - r_vw_beg` 即使循环不执行也是 UB。改成
      `r_vw_beg = (resolved_vw.s != nullptr) ? resolved_vw.s : "";`。
    - **4 处"clang 推不出不变量"**：加了断言把不变式写进代码，而不是改逻辑：
      - `service.c:2072/2073`：`new_deps` 只在 `n_before > 0` 时 `calloc`，循环次数不超过
        `n_before`（每条 `DT_BEFORE` 依赖恰好消费一个拷贝）→ `assert(n_before == 0 ||
        new_deps != nullptr);`
      - `dinit-env.c:434/525`：表与 `env_list` 同步追加，命中必有槽位 →
        `assert((size_t)idx < map.env_list_count);`
      - `dinit-utmp.h:83`：`clear_utmp_entry()` 的两个参数下面都无条件使用（`strnlen`、
        `*utmp_id`），NULL 是调用者 bug → 两条 `assert`。
      - `tests/unit/envtests.c:163`：`mapping.env_list[j]` 在测试里可能读到未写的槽位 →
        `vv != NULL &&` 前置。
    - **clang 侧的门禁**：gcc 那一侧已有 `tests/analyzer-baseline.txt` +
      `analyzer-check.sh`，但 clang 的 checker 名（`[unix.Malloc]`）与 gcc 的
      `[-Wanalyzer-...]` 不是一回事，输出格式也不同。新增：

      ```bash
      scan-build -o scan-reports ninja -C build-clang-c2y 2>&1 | tee clang.log
      tests/analyzer-clang-check.sh clang.log
      ```

      基线与 gcc 那份同样按 `文件 + 检查器` 计数（`dinit-env.c unix.Malloc 1`，只留上面那条
      已裁定误报），**改代码修掉的 25 条一条都不在基线里**：回来了就红。脚本只比对、不构建
      （构建由 `scan-build` 负责），本机没有 clang，解析与比对逻辑用样本日志双向验证过
      （26 条全红 / 只剩 1 条通过）。
    - 数字：`proctests` 1217、`cptests` 1224、`load-tests` 353、`envtests` 22 不变；`b1`
      22 过 1 skip；`oom-tests` 763 + 176 + 103；`env-oom-tests` 224/375；`bstrict` 15/15；
      `banalyzer` 增量构建只剩已知 2 条。

179. **按第 178 轮的修复重跑 `scan-build`：`49 → 29 bugs`，但剩下的不是"残余噪声"，而是
    3 处我上一轮看漏的、和 1 处我上一轮"修了等于没修"的**。第 34 轮。
    - **看漏 1 处（同一模式，第二份拷贝）**：`options-processing.c` 里 `service_dir_pathlist_add()`
      被调用**两次**，一次拼 `XDG_CONFIG_HOME/dinit.d`、一次拼 `$HOME/.config/dinit.d`。第 178 条
      只改了前者（`87` 行那次），后者（`116` 行）原样留着：忽略返回值 + `home_service_dir_set
      = true`。clang 报的 `Potential leak of memory pointed to by 'service_dir_w'` 就在 116 行。
      教训很直白 —— 同一模式的调用点必须**用 grep 找全**，不能按截图上的行号改。
    - **"修了等于没修" 1 处**：`service.c` 的 `new_deps`。第 178 条加的是

      ```c
      assert(n_before == 0 || new_deps != nullptr);
      ```

      这条断言**逻辑上是对的，对分析器一点用都没有**：`n_before == 0` 时它直接成立，恰好放行了
      clang 真正在追的那条路径（`n_before == 0` 且 `depends_on` 里存在 `DT_BEFORE` 依赖 ——
      从计数上看不可能，但 clang 不知道，它只看到 `calloc(n_before, ...)` 在 `n_before == 0`
      时可能返回 NULL）。断言只能描述"我能证明的不变量"，不能让分析器接受一个它证不出来的
      不变量。

      改成**结构上消除 NULL**：

      ```c
      size_t alloc_n = (n_before > 0) ? n_before : 1;
      new_deps = calloc(alloc_n, sizeof(service_dep_t *));
      ```

      空数组也拿到一个合法指针，`n_before == 0` 不再是"可能为 NULL"的一条路。代价是一次 8 字节
      分配 —— `oom-tests` 的注入点因此从 763 变成 764，新增的那一个正好是这条空依赖路径，且
      通过。这和 178 条里 `dvec_reserve()` 拒绝 `elem_size == 0` 是同一个教训：**不要依赖
      `calloc(0)` / `realloc(p, 0)` 的返回值语义**。
    - **新发现 3 处（`proctests` 自己的缺陷，之前两轮都没扫到）**：
      - `2430`：`daemon_instance = supply_pid_contents(...)` 存了不读。但它**不能直接删** ——
        `supply_pid_contents()` 会推进 `next_fake_pid`，删了调用之后所有 pid 断言都会错位。
        改成 `(void) supply_pid_contents(...)`：保留副作用，去掉存储。
      - `3998` / `4013`：`struct stat st;` 未初始化，`CHECK(fd >= 0 && fstat(fd, &st) == 0)`
        短路时 `fstat` 根本没执行，下一行却拿 `st.st_mode` 去比 —— 正是"fd 打不开"这个最需要
        诊断的时刻读到垃圾。改成 `struct stat st = { 0 };`，并把"fd 打不开"留给 mode 比较去失败。
    - **本轮 29 bugs 的去重账**：`options-processing.c:116`（1 类）、`service.c:2075/2076`
      （1 类 2 行）、`dinit-env.c:144`（1 类，已在基线）、`proctests.c:2430`、`proctests.c:3998
      /4013`。前四类全部改代码修掉，一条都没进基线。
    - 数字：`proctests` 1217、`cptests` 1224 不变；`b1` 22 过 1 skip；`oom-tests` **764** + 176
      + 103；`env-oom-tests` 224/375；`bstrict` 15/15 零 warning；`banalyzer` 增量零新增。

180. **`scan-build` 全量（294 个目标、全新 build 目录）把工具链也扫了：24 份报告、16 类唯一，其中
    一条是能直接 abort 的 `free()` 字面量**。第 35 轮。
    - **为什么之前没看到**：前几轮的 `scan-build` 都是增量跑，只重编改过的 TU，`dinitctl.c` /
      `dinit-monitor.c` / `dinit-check.c` 一次都没进过报告。配全新 build 目录后一次冒出 8 类。
      结论：**`scan-build` 必须配全新建目录，增量跑的"零诊断"是假的。**
    - **`Bad free`（`dinitctl.c:1346`，唯一一条内存安全级缺陷）**。根因不在调用点：

      ```c
      static char *get_service_name(dinit_conn_t *conn, handle_t handle) {
          ha_string_t name; ha_string_init(&name);
          ...
          return ha_string_cstr(&name);   /* 空串时返回字面量 "" */
      }
      ```

      `ha_string_cstr()` 对空串返回 `(char *)""` —— 一个只读的字符串字面量（这是 23 轮为了
      修"空值 NULL 导致 strcmp 崩"特意加的）。调用点按堆指针处理：

      ```c
      char *__sn = get_service_name(conn, handle); if (__sn) { CERR(__sn); free(__sn); }
      ```

      服务名为空时 `free()` 一个字面量 → glibc 直接 `free(): invalid pointer` 中止。
      **修复不能只改调用点**（调用点无从知道返回值归谁），要在函数边界上把契约钉死：
      `return strdup(ha_string_cstr(&name))` 并 `ha_string_free(&name)` —— 返回的永远是自己的
      堆拷贝或 NULL，并把局部缓冲释放掉（原来成功路径上也漏了这一条）。
    - **8 处真泄漏，全在工具的早退路径上**（`unix.Malloc`）：`dinitctl.c` 的 `289`（`--version`
      之前已经解析过 `-p`）、`733`（连接失败，`get_default_socket_path()` 的结果没人释放）、
      `1210` / `1749` / `1945`（协议错误、OOM、`sdf_path`）、`1348`（`handles` 向量）；
      `dinit-monitor.c` 的 `845`（`command_parts`）、`946`（`load_service` 失败）、`1046`（读错误）。
      工具是一次性进程，退出即回收，但"每个失败分支漏一块"是会在 `--exit` 循环模式里累积的写法，
      且 clang 门禁会一直红。
    - **`dinit-monitor` 的清理路径统一**：原来 `finished:` 标签已经完整释放 6 个容器，但中间
      9 个 `return 1;` 直接绕过它。改成 `rc = 1; goto finished;` + `return rc;`，并把
      `ha_string_t enval` 的声明提前到所有 goto 之前（否则跳过去再 free 会是 free 未初始化指针）。
      `command_parts` 单点补 `free()`。
    - **上一轮的两处"结构性"修正在这一轮也被验证**：`dinit.c:663`（事件循环创建失败时没
      `str_list_free(&opts.services_to_start)`，main 末尾才 free）、`dinit.c:1508`（`pfd = -1;`
      在唯一 close 之后无人读）、`dinit-check.c` 的四个遍历缓冲（`current` / `next` / `chain` /
      `chain_index`）从来没人释放。
    - **`service.c:2086` 的真正修法**：上一轮把 `new_deps` 本身改成恒非空，但 clang 报的是**元素**
      `new_deps[i]` —— `n_before == 0` 时那唯一一个槽位是 `calloc` 的 NULL，依赖循环仍会读到它。
      改成 `alloc_n = n_before + 1`（多一个恒零的哨兵槽，计数万一不一致时也不越界）+ 取用后
      `if (new_dep == nullptr) break;`。
    - **只剩 1 条基线**：`env/dinit-env.c:144`（`env_map_init` 重复调用），理由见第 178 条。
    - 数字：`proctests` 1217、`cptests` 1224；`b1` 22 过 1 skip；`oom-tests` 764 + 176 + 103；
      `bstrict` 15/15 零 warning；`banalyzer` 增量只剩 `dinit-monitor.c:473`（`exit()` 前的
      `strdup`，第 33 轮已裁定的已知项）。

181. **第 36 轮：又是全新建目录 + 全量 `scan-build`，24 → 13 份报告、16 → 8 类唯一；剩下的全是
     "一个资源、多个出口"，改法是按资源找全而不是按行号打补丁**。第 36 轮。
     - **这轮暴露的是方法论错误，不是新 bug**。前两轮的改法都是"照着报告的行号，一处一处加 `free`"，
       结果同一个 `ha_string_t` 有三、四个 `return`，clang 每次只报它这条路径走到的那一个，修掉一个
       下一轮再冒一个（`dinitctl.c` 的 `control_socket_str` 从 317 冒到 750，`sd_dir` 从 1237 冒到
       1261，`sdf_path` 从 1945 冒到 2017）。**按行号修 = 让分析器决定修几轮**。这轮改成先列资源的
       全部持有者与全部出口，再一次改完。
     - **`control_socket_str` 不是补 `free`，是把整个堆分配消掉**：

       ```c
       const char *control_socket_arg = NULL;   /* 之前是 ha_string_t + ha_string_init */
       ...
       control_socket_arg = argv[i];            /* 之前是 ha_string_assign_cstr */
       ...
       if (control_socket_arg != NULL) { control_socket_path = (char *)control_socket_arg; ... }
       ```

       `-p` 的取值在 `argv` 里本来就活到进程结束，复制一份到堆上唯一的产出就是"多出一组必须
       记得释放的出口"（317 的 `-p` 缺参数、289 的 `--version`、745 的连接失败）。**能不拥有就不拥有**：
       消除资源比管理资源便宜。
     - **`control_socket_path` 的所有权跟着 `user_specified_cs_path` 走**，两处 `free` 全在
       `if (!user_specified_cs_path)` 保护下（用户指定时它指向 `argv`，free 即崩）。连接成功后立刻
       `free` 并置 NULL：后面 `dinitctl_main` 还有 30 多个 `return`，与其逐个想起来，不如让这个指针
       在第一个分支点就消失。
     - **`sd_dir`（`start_stop_service`）**：声明在一个 `{` 块里，块内只有一个 `return`（已释放），
       但块末的正常出口从来没释放过 —— 只在块末补一条，覆盖 14 个 return 中落在块内的全部路径。
     - **`name`（`list_services`）**：`stream_ha_string(stdout, &name)` 是它最后一次被使用，
       紧接着释放，后续 60 行输出与 3 个 `return` 都不用再管。
     - **`sdf_path`（`service_status`）**：4 个出口（`IS_STARTED` 的 `return current != SS_STARTED`、
       `IS_FAILED` 的 `return 0` / `return 1`、`status` 正常路径的 `stream_ha_string` 之后）逐个补齐。
       前两个是**把判断结果直接当代码返回**的写法，泄漏点最容易被忽略 —— 返回值越短，越像"没有副作用"。
     - **`dinit-monitor` 的 4 处协议错误**（`pkt_type < 100`、`pktlen < 2`、`pktlen` 短于
       `envln` / `dinit_handle_t`）统一 `rc = 1; goto finished;`，`goto finished` 累计 12 处。
       另两处 `return 1`（907 / 917，`cpbuffer_init` 与 socket 创建失败）**保持不动**：它们在容器
       初始化之前，`goto finished` 会 free 未初始化的指针。
     - **剩下 1 条基线**：`env/dinit-env.c:144`（`env_map_init` 重复调用），理由见第 178 条。
     - 数字：`proctests` 1217、`cptests` 1224、`load-tests` 353、`envtests` 22；`b1` 22 过 1 skip；
       `oom-tests` 764 + `absorb` 103；`env-oom-tests` 224/375；`bstrict` 15/15 零 warning；
       `cloexec-check` `with=2 without=0`；`banalyzer` 重建零新增。

182. **你复验到只剩 1 条，那 1 条不是噪声：`env_map_init` 被"补建索引表"的路径复用，会把已装好的
     `env_list` 整个清掉**。第 37 轮。
     - **输入**：全新 build 目录、全量 `scan-build`，报告从 13 份降到 **1 份**——正是上一轮留下的
       唯一基线 `env/dinit-env.c:144` `env_map_init`。前面 7 类全部清零，说明"按资源找全"的改法成立。
     - **为什么这条必须修而不是继续挂在基线上**：`env_map_ensure_table()` 在索引表分配失败后要重试，
       它原来的写法是再调一次 `env_map_init()`：

       ```c
       static bool env_map_ensure_table(env_map_t *map) {
           if (map->var_map_opaque != nullptr) return true;
           env_map_init(map);                    /* ← 把 env_list/容量/failed 一起重置 */
           return map->var_map_opaque != nullptr;
       }
       ```

       而 `env_map_init()` 的前四行是 `env_list = nullptr; env_list_count = 0; env_list_capacity = 0;
       failed = false;`。调用点恰恰是"表没了，但变量已经装在 `env_list` 里"的时刻（父环境复制循环
       `append` 之后、`set_vars` 循环里），于是**已装好的变量既不在列表里、也没有索引指向**，纯粹泄漏；
       更糟的是构建随后会以 `failed == false` 返回一个**更空的环境**——这不是内存问题，是静默降级，
       正是第 23–26 轮 `FAILURE-CONTRACT` 明令禁止的那一类。
     - **修法**：把"只分配索引表"拆成独立函数，只碰 `var_map_opaque`：

       ```c
       static bool env_map_table_alloc(env_map_t *map) {
           if (map->var_map_opaque != nullptr) return true;
           env_map_table_t *t = malloc(sizeof(env_map_table_t));
           if (t == nullptr) return false;
           t->buckets = nullptr; t->bucket_count = 0; t->size = 0;
           map->var_map_opaque = t;
           return true;
       }
       ```

       `env_map_init()` 与 `env_map_ensure_table()` 都改走它。`env_map_init()` 的注释因此写明"只用于
       不拥有任何东西的 map"，重复 init 的危险从"靠调用者自觉"变成"结构上分成两个入口"。
     - **基线清空**：`tests/analyzer-clang-baseline.txt` 现在是空的（只留说明）。门禁语义随之改成
       **零容忍**：任何 clang 诊断都失败。同时验证了"修掉的不许回来"——拿那条已修诊断单独造一份日志，
       门禁 `rc=1`；无诊断的日志 `rc=0`；上一轮的 13 份旧报告 `rc=1`。
     - **我尝试给它加回归测试，失败了一次，结论记在这里**：给 `env-oom-tests` 加"报成功就必须与未注入
       结果条目数一致"的断言后，立刻测出 **23 处 `failed == false` 但少一条**。追下去发现不是产品缺陷，
       而是测试自身的问题：`environment_set_var()` 的返回值原本被丢弃，注入点落在 set 阶段时变量压根
       没记进去，用"未注入的 2 条"去要求它是错的。收窄成"仅当 set/undefine 全部成功时才比数量"后，
       23 处消失——**但这条断言也就抓不到本条 bug 了**：触发它需要"表分配失败 + 列表已非空"的精确组合，
       一次性注入器在重试时总是给出正常的分配器。所以断言没有留在仓库里，记为待补（需要 `arm2` 式的
       定点组合，或把 `env_map_ensure_table` 暴露给测试）。
       **本条修复目前只有静态推理与行为等价性支撑，没有专门的 OOM 用例。**
     - 数字（全部不变，说明没有改变分配序列）：`envtests` 22、`load-tests` 353、`oom-tests` **764** +
       `absorb` 103、`env-oom-tests` 224/375、`proctests` 1217、`cptests` 1224、`state-tests` 670、
       `b1` 22 过 1 skip、`bstrict` 15/15 零 warning、`banalyzer` 零新增、`cloexec-check` `with=2 without=0`。

183. **`service_set_unload_service()` 审计：C 版把"移动链表节点"实现成"复制依赖对象 + 改写反向链接"，
     多出一次可能失败的分配、一个悬垂窗口，并在 `prepare_for_unload` 里留下"找不到就删第 0 个"**。
     第 38 轮。
     - 上游的形状：`dependencies` 是 `std::list<dependency>`（值），`dependents` 是 `std::list<dependency *>`。
         搬迁就是 `splice`：**节点换链表，对象地址不变**，所以目标服务的 `dependents` 里的指针天然仍然
         有效，一次分配都不需要，更没有"改写反向链接"这一步。C 版用两个指针数组，本可以同样只搬指针
         （`dep->from = placeholder; ph->depends_on[ph->count++] = dep;`），DT_AFTER 那半边也正是这么
         做的。但 DT_BEFORE 那半边选择了复制：

           ```c
           *new_dep = *dep;                 /* 复制 */
           new_dep->from = &placeholder->base;
           for (j) if (to->dependents[j] == dep) { to->dependents[j] = new_dep; break; }
           unlink_dep_at_index(svc, i);      /* 这个函数会 free(dep) */
           ```

           三个后果：
           1. **多出 `n_before` 次 `malloc`**，于是有了上游不存在的失败点，需要"全成或全不动"的回滚
              （第 35 轮为了这个还加了 `calloc(n_before + 1)` 的哨兵槽）；
           2. **反向链接改写失败 = 悬垂**。`to->dependents` 里若没有 `dep`（任何一次不一致），新对象就不在
              任何列表里，而旧 `dep` 仍被 `to` 指着、`from` 指向马上要销毁的记录；
           3. **顺序耦合**：`unlink_dep_at_index()` 会从 `to->dependents` 删 `dep` 并 `free(dep)`，它能安全
              执行**恰恰因为**上一段刚把 `to->dependents[j]` 换成了 `new_dep`（于是它找不到）。这条隐式契约
              没有任何注释，改任何一行都会变成"把刚搬过去的对象删掉并释放"。
     - **修法**：新增 `detach_dep_at_index()`——只从 `svc->depends_on` 摘指针，不碰对象、不碰反向链接、
       不 free。DT_BEFORE 改为移动：

           ```c
           dep->from = &placeholder->base;
           placeholder->base.depends_on[count++] = dep;
           detach_dep_at_index(svc, i);
           ```

       `unlink_dep_at_index()` 随即失去唯一调用者（编译器报 `defined but not used`）→ 删除。它的存在本身
       就是"复制方案"的产物。第 35 轮那个"恒零哨兵槽"随 `new_deps` 一起消失，`oom-tests` 从 764 回到 763。
       两个循环各加一条容量守卫：计数与实际不一致时"宁可不搬，也不越界写"（旧代码靠哨兵槽防越界）。
     - **同一次审计里发现的第二个缺陷，比第一个严重**：`service_record_prepare_for_unload()` 处理剩余的
       `dependents` 时用"找下标、默认 0"：

           ```c
           size_t idx = 0;
           for (k) if (before_svc->depends_on[k] == dept) { idx = k; break; }
           remove_dep_at_index(before_svc, idx);      /* 没找到时 idx 仍是 0 */
           ```

       没找到就**删掉那个服务的第一条依赖并 `free` 它**；若它的列表为空，`depends_on[0]` 是越界读，
       `free` 的是野指针。上游是 `before_svc->rm_dep(**i)`——按对象移除，找不到什么也不做。现在改成
       `found` 标志 + 找不到时 `DLOG_WARN` 并保留原图。
     - **验证靠指针身份，不靠名字**：`load-tests` 的 `case_placeholder_migration` 原本只检查 `from`/`to`/
       `dep_type`——复制品全部满足。加了 `CHECK(deps[0] == link)`（卸载前后是同一个对象，两个方向各一次）后，
       把 `service.c` 换回上一版（复制实现）重跑：**2 failures**；换回新实现：**0 failures**。
       这是本轮唯一能区分"移动"与"复制"的断言。
     - **审计过、结论是等价的**：placeholder 懒创建（consumer / after / before 三者任一才建，创建先于一切
       破坏性改动）；consumer 的接管顺序（先 transfer_output_pipe 再 set_consumer_for）；AFTER 循环里
       `dept->to` 改写与 `memmove` 摘除；`service_record_destroy_record()` 经 vtable 走
       `placeholder_service_destroy()` 并 `free()` 自身（所以 `create_placeholder` 的两个失败分支一个不该
       再 `free(ph)`、一个必须先 `service_record_destroy()` 再 `free(ph)`，两者都已正确）。
     - 数字：`oom-tests` **763**（-1，哨兵槽）、`load-tests` **357**（+4，身份断言）、`proctests` 1217、
       `cptests` 1224、`state-tests` 670、`b1` 22 过 1 skip、`bstrict` 15/15、`env-oom-tests` 224/375、
       `cloexec-check` `with=2 without=0`。

184. **依赖图所有权不变量做成可执行检查：`service_set_check_dependency_invariants()`；第一次跑就抓到
     placeholder 清理路径上的双重释放**。第 39 轮。
     - **不变量的一句话形式**：每个 `service_dep_t` 由**恰好一个**记录拥有（`from->depends_on`），
       被**恰好一个**其他记录引用（`to->dependents`）。引用是非拥有关系。这条拆成五条可检查项
       （见 `service.h` 里该函数的注释）：唯一所有者、唯一引用、`from`/`to` 与所属数组一致、
       数组内无空无重复、拥有总数 == 引用总数。
     - **为什么要有它**：前两轮修的四处（`sdt_dir`、`sdf_path`、`control_socket_str`、`dep` 复制）都是
       "同一个资源两个方向，一边改了另一边没改"。靠读代码找这类错，漏掉率随规模上升；靠名字断言找，
       复制品和悬垂都能通过。**只有指针身份和全图遍历能捕获。**
     - **先澄清一个建模方向，这是理解 unload 两个循环的前提**（`load-service.c:3671`）：

       ```c
       /* "X: before = svc"  ->  add_dep(svc, X, DT_BEFORE)  ->  from=svc, to=X,
        *                        这条依赖挂在 svc->depends_on，X->dependents 引用它 */
       ```

       也就是说"谁先启动，谁持有这条 before 链接"。由此：
       - `svc->depends_on` 里的 `DT_BEFORE` = 别人 before svc → **迁移**到 placeholder；
       - `svc->dependents` 里的 `DT_AFTER` = 别人 after svc → **迁移**；
       - 其余全部（`DT_REGULAR` / `DT_PREPARED_BY` / `DT_MILESTONE` / `DT_WAITS_FOR`，两个方向）
         → **两侧删除**。
     - **逐类型 × 三时刻对照**（`case_unload_invariants_by_type`，7 种类型、两个方向、卸载前 / 卸载后 /
       最终各查一次全图）：

       | 链接 | 位置 | 卸载后 |
       |---|---|---|
       | `DT_BEFORE`（`A: before = core`） | `core->depends_on` | 迁到 placeholder，**同一对象**，`from` 改为 placeholder |
       | `DT_AFTER`（`B: after = core`） | `core->dependents` | 迁到 placeholder，**同一对象**，`from` 仍是 B、`to` 变 placeholder |
       | `DT_REGULAR` / `DT_PREPARED_BY` / `DT_MILESTONE` / `DT_WAITS_FOR`（`C: … = core`） | `core->dependents` | 两侧删除，C 不再有任何依赖 |
       | core 自己的 `DT_REGULAR`（`core: depends-on = base`） | `core->depends_on` | 两侧删除，`base->dependents` 不再引用它 |

       断言包括 `deps[0] == link`（身份），不是 `deps[0]->from == ph`（相等）。
     - **第一次跑全图检查就抓到双重释放**：

       ```c
       if (dependency->vtable && dependency->vtable->destroy) {
           dependency->vtable->destroy(dependency);   /* placeholder_service_destroy() 以 free() 结尾 */
       }
       else {
           service_record_destroy(dependency);
       }
       free(dependency);                              /* ← 第二次 */
       ```

       两处（`prepare_for_unload` 的清空 `depends_on` 与清空 `dependents`）都是这个形状。
       触发条件是"被卸载的记录是 placeholder 的**最后一个**引用者"——正常的 unload 测试里 placeholder
       总还有新引用，所以这行从没被执行过。`case_unload_chain` 专门造这条链：卸载 core（建 placeholder，
       由 `y` 的 after 链接引用）→ 再卸载 `y` → placeholder 失去最后引用。
       实测 `free(): double free detected in tcache 2`，进程 abort。改成 `service_record_destroy_record()`
       （它已经包含"有 vtable 就走 vtable，否则 `service_record_destroy` + `free`"），两处各少一个 `free`。
     - **ASan 证据**（本机 gcc 11 + `-Db_sanitize=address`，`basan`）：`load-tests` / `proctests` /
       `cptests` / `state-tests` / `envtests` 全部**没有一条 `ERROR: AddressSanitizer`**（无 UAF、无双重
       释放、无越界）。剩余报告全是测试侧未销毁对象的泄漏：`load-tests` 3,076 B / 136 处、
       `proctests` 22,496 B / 593 处、`cptests` 25,464 B / 242 处、`state-tests` 59,394 B / 519 处，
       `envtests` 干净。**"没有内存错误"和"没有泄漏报告"是两件事，这里只证明前者。**
     - **未覆盖**：`remove_dep_at_index()` 的 `holding_acq` 分支（依赖持有引用时的 `release`）在
       prepare 清理路径上仍无专门用例；同名 placeholder 冲突；多层 `prepared-by` 组合。
     - 数字：`load-tests` **401**（+44：不变量检查器接入 3 处 + 逐类型用例 + 链式用例）、
       `proctests` 1217、`cptests` 1224、`state-tests` 670、`envtests` 22、`oom-tests` 763 + `absorb` 103、
       `b1` 22 过 1 skip。

185. **卸载的失败路径：宁可拒绝，也不"整理干净"**。第 40 轮。
     - **审计对象**：`service_set_unload_service()` 的部分迁移失败处理，以及
       `service_record_prepare_for_unload()` 的不变量损坏路径。共同点是"正常测试全过，异常情况下图早就坏了"。
     - **找到的第一处**：`prepare_for_unload()` 第二个循环找不到链接时只 `log + continue`。之后的
       `service_record_destroy_record()` 会销毁那个记录，于是这条链接**从两个方向同时消失**，
       它的对象成为孤儿（泄漏），而"图曾经不一致"这件事随记录一起被销毁，检查器再也看不到。
       更糟的是孤儿对象里的 `to` 指向已释放的记录。
     - **修法不是补一句 log，而是把"能不能卸"变成卸载的前置条件**：
       `service_record_unload_preconditions_ok(svc, &why)`，只读、不碰任何状态。不满足则
       `service_set_unload_service()` 直接返回 false，控制连接回 NAK（该分支 `control.c` 早已存在），
       记录留在集合里、图保持原样。**"一致"的定义只有一份**，就是检查器用的那份。
     - **写这个检查时踩到的真问题，值得单独记一笔**：第一版只检查 `svc` 自己的两个数组，
       测试照样让它通过了——因为**"指向本记录、但本记录没有列出的链接"从本记录完全看不到**。
       它只存在于 `other->depends_on` 里。于是检查必须遍历整个集合，两个方向都要：
       - 扫每条记录的 `depends_on`：链接涉及本记录时，要求 `from` 就是该记录、且 `to` 的
         `dependents` 里确实有它；
       - 扫每条记录的 `dependents`：链接涉及本记录时，要求 `to` 就是该记录、且 `from` 的
         `depends_on` 里确实有它。**第二条才是能抓住"所有者一方丢了条目"的那条**——
         那种链接不在任何 `depends_on` 里，从 `depends_on` 侧永远扫不到。
     - **找到的第二处**：迁移循环里的容量守卫 `break`。它保证不越界写，但**接着往下走**
       （`prepare_for_unload` + 销毁记录），于是没搬走的链接会被当作"待清理"删掉：
       依赖图内存安全，语义静默丢失（一个 `after` 约束消失）。而且它只可能由"计数与循环不一致"
       触发——正是那种"只在异常下发生"的分支。
     - 改成 `service_record_migrate_ordering_links(svc, ph, reserve_after, reserve_before)`：
       自己预留容量、自己搬，**搬不动就整体回滚**（把已搬的链接 `from`/`to` 改回、塞回原数组；
       两个源数组只减不增，容量一定够，回滚本身不可能失败），返回 false。调用方丢掉 placeholder、
       返回 false，图与调用前逐字节相同。
     - **这条分支生产路径不可达**（生产传的是精确计数），所以它被写成**可被测试触发的**：
       函数非 static，测试传一个偏小的预留值。容量增长粒度为 4，所以测试用 5 条链接、预留 4：
       前 4 条移动、第 5 条撞上容量，回滚后断言两侧计数、每条链接的 `to`、以及全图不变量。
     - **顺手修的两个顺序问题**：
       - consumer 交接（`transfer_output_pipe` + `process_service_set_consumer_for`）原本在迁移之前。
         迁移一旦失败，consumer 就指向一个即将被销毁的 placeholder。现在所有可能失败的步骤
         都在它之前，而它之后没有任何步骤会失败——这个顺序本身就是那条不变量。
       - `prepare_for_unload()` 遍历 `svc->dependents` 时，循环体内会调
         `remove_dep_at_index()` → `service_record_release()` → 可能同步跑停止传播，而停止传播会走
         图另一侧的依赖列表，**包括这个数组**。现在先把数组整体摘下、用自己的快照遍历，锁住循环
         看到的视图。（`holding_acq` 分支在 unload 路径上实际不可达：控制接口要求 lone ref，
         持有引用时不会被批准卸载；但快照让它即便可达也不会失效。）
     - **反向对照（证明新用例抓得住旧行为）**：把拒绝改成恒真 → `load-tests` **段错误**；
       把回滚改成"不回滚直接继续" → 3 条失败，打印 `target kept 4 links / core owns 1`
       （正是迁移一半的形状）。
     - 数字：`load-tests` **446**（+45：`case_unload_refuses_corrupt_graph` 双向腐化 + 修复后重试成功、
       `case_migrate_short_reservation` 短预留回滚），其余不变；`b1` 22 过 1 skip、`bstrict` 15/15 零
       warning、`banalyzer` 零诊断、`oom-tests` 763 + `absorb` 103、`env-oom-tests` 375、
       `cloexec-check` with=2 without=0。ASan 全量**无 `ERROR: AddressSanitizer`**，测试侧泄漏
       `load-tests` 3,084 B / 137 处、`proctests` 22,496 / 593、`cptests` 25,464 / 242、
       `state-tests` 59,394 / 519、`envtests` 干净。

186. **时间与数值的边界：把"能表示"当成类型的问题，不是常量的问题**。第 43 轮（issue #6–#9）。
     四项报告都指向同一类债：上游用 `std::numeric_limits<decltype(x)>::max()`、`decltype(ts.tv_sec)`
     这类**从类型推导边界**的写法，而 C 移植版在若干处退化成了常量比较或干脆不比较。
     - **#6 `dinit_timeval_now_clock()` 把 64 位秒截成 int32**。`dinit_timeval_t.sec` 是 `int64_t`，
       函数却写 `tv->sec = (int32_t)ts.tv_sec;`。`CLOCK_MONOTONIC` 超过 `INT32_MAX` 秒（约 68 年开机
       时长）后秒数回绕，由它派生的每一个 deadline 都落到过去。这是**第 41 轮那次 `-Wconversion`
       强制转换清扫引入的语义回归**，同批注释还把 utmpx 的 32 位 ABI 理由错贴到了这个函数上。
       更深一层的根因是**同一转换有两份手写副本**：`event-loop.c` 一份（截断）、`proc-service.c`
       一份（正确），于是时钟路径与定时器路径对同一时刻给出不同宽度。现在 `event-loop.h` 只有
       一个 `static inline dinit_timeval_from_timespec()`，秒按 int64 直传，纳秒按 int32 窄化
       （`timespec` 保证 `0 <= tv_nsec < 1e9`，这一步是真窄化且安全），两份副本删除。
     - **#7 `parse_timespec()` 的上界是 `long long`，目标却是 `time_t`**。累加器是 `long long`，
       末尾 `ts->tv_sec = (time_t)isec;` 不作检查；在 32 位 `time_t` 的 ABI 上，能过累加器的值
       仍可能不可表示，配置的超时被静默回绕。现在上界由 `time_t` 自己算（`timespec_sec_max()`：
       无符号取 `LLONG_MAX`，有符号且窄于 `long long` 取 `2^(bits-1)-1`），**并且在转换之前比较**——
       不做"先转再回读"，因为把越界值转成 `time_t` 本身就是实现定义行为，与 #9 是同一个毛病。
     - **#8 `parse_rlimit()` 拿 `RLIM_INFINITY` 当类型上界**。软硬两个分支都写
       `limit > (unsigned long long)RLIM_INFINITY`，把"无限"哨兵和 `rlim_t` 的最大值混为一谈。
       两者在本仓所有目标 ABI 上相等，因此**在当前平台上不可观测**——但语义是错的：哨兵落在
       最大值之下的 ABI 上，数值形式会被拒绝掉本来合法的值。改为 `rlimit_max_value()` 从 `rlim_t`
       推导（无符号取 `(rlim_t)-1`，有符号取 `2^(bits-1)-1`）。
     - **#9 `parse_snum_param()` 的 `-9223372036854775808`**。负分支先判 `uv > LLONG_MAX+1`，再
       `v = (long long)(0 - uv);`——当 `uv == LLONG_MAX+1` 时最后这一步仍是**越界的无符号→有符号
       转换**（实现定义）。原注释自称"在 unsigned 空间取负所以没问题"，只说对了前半句。现在
       最小量级被显式识别：`v = (uv == min_magnitude) ? LLONG_MIN : -(long long)uv;`。
     - **测试与反向对照**：`load-tests` 446 → **463**（`case_snum_minimum`：`LLONG_MIN`/`LLONG_MAX`
       原值保全 + 越界一位被拒 + 普通负数不受牵连；`case_timespec_seconds_range`：循环上界内的
       秒原值保全、小数位保全、上界处的值被拒；`case_rlimit_type_max`：`rlim_t` 最大值与哨兵
       均被接受、越界一位被拒）。`timer-heap-tests` +1 检查组（`INT32_MAX+12345` 秒保全、
       纳秒保全、时钟路径宽度一致）。**把 `dinit_timeval_from_timespec()` 换回 `(int32_t)` 截断 →
       `timer-heap-tests` 立即失败，打印 `wide seconds preserved (-2147471304)`**，正是回绕后的值。
     - 数字：`b1` 22 过、`bstrict` 零 warning、`banalyzer` 零诊断、用户那套告警集 0 条、
       `oom-tests` 763、`env-oom-tests` 375、`cloexec-check` 0/0、干净克隆 `v42` 同数字；
       ASan 无 `heap-buffer-overflow`/`use-after-free`/`stack-buffer`（测试侧泄漏与既有基线一致）。

187. **编译墙的三类系统性站点，与 issue #2–#5 的收线**。第 44 轮。
     交付的 `dinit-c23-5.zip` 里四套构建目录**没有留下任何编译输出**（ninja 不落盘），但产物本身
     说明了中断位置：`build-clang-c2y` 有 `compile_commands.json` 而 **`.o` 数量为 0**，`build-gcc-c2y`
     的 12 个测试目标组（`load-tests.p`、`envtests.p`、`event-loop-tests.p` … ）全部空，而 `dinit.p`、
     `dinitctl.p`、`dinit-monitor.p`、`shutdown.p` 全部编译完成。**失败范围是"每个翻译单元"而不是
     "某个文件"**（clang 一个 `.o` 都没有，说明第一个 TU 就死），这指向被每个 TU 都包含的头文件，
     而不是某处笔误。
     - **clang `-std=c2y` 下的 `-Wkeyword-macro`**：`dinit-util.h` 与 `file-input-stack.h` 各自带一份
       `#if !defined(__cplusplus) && !defined(nullptr) / #define nullptr ((void *)0)`。预处理器看不到
       关键字，所以 `#ifndef nullptr` 在 c2y 下**恒为真**——这份"兜底"在关键字存在时照样定义宏，
       而用宏覆盖关键字正是 `-Wkeyword-macro` 指的东西。它只在 `core/dinit-compat.h` 里有一份
       且受 `#if !DINIT_C23` 保护（`__STDC_VERSION__ >= 202311L` 时不定义），那才是它该在的地方。
       两份副本删除。
     - **`-Wformat=2` 下的 `-Wmissing-format-attribute`**：`report_parse_error()`、
       `report_service_error()`、`log_fmt_unknown()` 以及测试侧的 `problem()`/`write_service()`
       全是不带 `format` 属性的变参包装。clang 在 `-Wformat=2` 下对"一定是格式串"的变参函数
       报 `-Wmissing-format-attribute`，`-Werror` 即硬错误。**这不只是消警告**：属性加上之后
       编译器才检查这些包装的每一个调用点——独立探针验证过，`"%d"` 配 `char *` 在有属性时
       `-Wformat=2` 报警、去掉属性后完全静默。新增 `DINIT_PRINTF_FMT(fmt, arg)`（放
       `dinit-util.h`），给五个包装加上；另有两处把**变量当格式串**的调用（`write_service(name, body)`）
       改成 `write_service(name, "%s", body)`——那两处是真漏检点，属性一上就会被点名。
     - **glibc 的 `__rlimit_resource_t` 枚举**：`getrlimit()`/`setrlimit()` 的首参在 glibc 头里是枚举，
       而 `service_rlimits_t.resource_id` 是 `int`（`RLIMIT_*` 就是 int，且这个字段被大量与 libc
       无关的代码读写）。`int → enum` 在 clang 的 `-Wsign-conversion` 下算符号性改变，告警正确：
       枚举的底层类型不关调用方的事。新增 `rlimit_arg()`（glibc 下转 `__rlimit_resource_t`，
       非 glibc 下恒等），只在 ABI 要求转换的两处使用。
     - **`-fanalyzer` 走 `c_args` 与 `-Dwerror=true` 的冲突**：矩阵命令是把 `-fanalyzer` 塞在
       `-Dc_args` 里，于是分析器的**预算通告**（`-Wanalyzer-too-complex`）和已知盲区变成硬错误，
       最典型的是 `tests/unit/failalloc.c`：一个**自己定义 `malloc()`** 的 TU，分析器的堆模型失效，
       会把它自己的返回值报成泄漏。`meson.build` 增加一条**条件**分支：仅当 `-fanalyzer` 出现在
       `c_args` 且未开 `-Danalyzer=true` 时，把这几类降级为 warning（仍然出现在日志里，
       `tests/analyzer-check.sh` 仍是门禁），并打印一行 `warning()` 说明推荐路径。**这是本轮唯一
       碰 `meson.build` 的改动，且是"降级不是关闭"**：`-Danalyzer=true` 路径与 `-Werror` 语义不变。
     - **issue #2–#5 的核实结论：四条都已在第 22–37 轮修好**（`ee7c721` 是旧 HEAD）。逐条给指针：
       #2 空索引 → `env_map_table_lookup()` 首行 `if (t == nullptr || t->bucket_count == 0) return -1;`
       与每处 insert 前的 `env_map_ensure_table()`；用例 `env-oom-tests` 的"空父环境 + 非空
       undefine / set_vars + 索引分配失败"两个场景。#3 临时名缓冲 → 三条路径全部 `free(name_z)`，
       且 undefine 已改成"拷贝时按名跳过"（不再有"重建索引"那条路径，泄漏随之消失）；用例
       `envtests.case_repeated_build`。#4 insert 返回值 → 已检查并整体失败；用例 `env-oom-tests`
       覆盖 rehash 与 `strdup` 双失败。#5 扩容溢出 → `dinit_grow_capacity()`（`cap <= SIZE_MAX/2`
       + `new_cap <= SIZE_MAX/elem_size`）已在四个站点全部替换；用例 `event-loop-tests` 六个边界
       断言（`SIZE_MAX/2`、`SIZE_MAX`、`elem_size` 过大等）。本轮补的是**证据**而不是代码：
       `basan/envtests` 22 检查 0 失败且 **LeakSanitizer 无任何输出**；`env-oom-tests` 375 检查通过；
       `event-loop-tests` 120 检查通过；`oom-tests` 763 注入点一致。
     - 数字：`b1` 22 过、`load-tests` 463、`envtests` 22、`event-loop-tests` 120、`oom-tests` 763、
       `env-oom-tests` 375、`bstrict` 零 warning、`banalyzer` 零诊断、用户告警集全量重建 0 条、
       `-Dc_args="-fanalyzer" -Dwerror=true` 的构建目录能完整构建（0 error）。
     - **未解决**：本机无 gcc 16 / clang 23，那两类**只在他们平台上能复现**的告警（gcc 16 新增
       告警、clang 23 的 c2y 细节）我无法本地确证，只能按源码定位。要收口需要一次
       `ninja -C build-gcc-c2y -k 0 2>&1 | tee` 的原始输出。

188. **子进程启动的三条对照意见：一条不可达、一条方向对、一条真但已在设计里挡住**。第 45 轮。
     对照 `base_process_service::run_child_proc()` 与 `base_process_service_run_child_proc()` 的评审提出
     三点。逐条核实，结论不是"全收"也不是"全驳"。
     - **(1) `notify_fd == -1` 的 errno：真代码异味，但路径当前不可达。** `failure_out` 会把
       `err.st_errno = errno` 送进状态管道，而这个分支跳过去时没有任何系统调用失败，写出去的是
       子进程从父进程继承的**残留 errno**。上游走 `dup2(-1, force_notify_fd)` 得到 `EBADF`。
       **但评审把它标成"确诊的行为差异"是不对的**：`force_notify_fd != -1` 使
       `have_notify = (notification_var 非空) || (force_notification_fd != -1)` 为真，其上方必然已经
       建好通知管道，所以进入这个 `if` 时 `notify_fd` 不可能是 -1；`dinit` 的停止子进程路径两个 fd
       都是 -1，连这个 `if` 都不进。仍然改成显式 `errno = EBADF`：注释里那句"和上游走到同一个地方"
       要成立就得有 errno，而且哪天 `notify_pipe` 又变成条件创建，这个分支会立刻变成可达。
       顺带把**同一类**（失败点不是失败的系统调用、因此 errno 靠不住）的另外四处补上：
       `environment_set_var()` 失败 ×3 与 `env_map_failed()` ×1 → `errno = ENOMEM`。这一类是评审这
       一条真正推广出来的东西：**`failure_out` 的语义是"用 errno 报告失败"，所以每个分支都有义务
       制造 errno**，而不是继承上一个调用留下的。
     - **(2) utmp 从子进程挪到父进程：差异属实，但方向是对的。** 上游在 `process_service::after_fork()`
       里写，也就是 `fork()` 之后、`exec()` 之前的**子进程**里；C 版在父进程写。评审说"当前还不能
       判定为功能性 bug"，我同意，并补上它没说的理由：**utmp 函数不是 async-signal-safe**，在
       fork 后的子进程里调用它们，安全性依赖"dinit 今天恰好是单线程"，而不是依赖契约；放到父进程
       是把这条依赖去掉。PID 两边都是新子进程的 PID，记录都在回到事件循环之前就存在，时序差异
       只有几百微秒。**但有一个 C 版独有的情形要收**：原来写在 `proc_child_watch_add()` 之前，若注册
       失败（把子进程 SIGKILL 掉那条路），utmp 里会留下一个我们自己杀掉的进程的记录，而上游的
       fork 与注册是一次操作，碰不到这个情形。写入已移到注册成功之后。
     - **(3) fork 之后 watcher 注册失败：无重复回收，且"子进程先退出"这个窗口不丢状态——理由在结构里。**
       失败路径是 `kill(SIGKILL)` + `waitpid(pid)` 循环 + `bps->pid = -1` + `goto out_cs_h`，`out_cs_h`
       只放循环注册的 watcher 并关管道，`tracking_child` 还没置位，不会二次回收。评审问的
       "子进程在注册前已退出、SIGCHLD 已产生、status 会不会丢"，答案是**不会，而且不是靠运气**：
       这个移植版**没有任何 `waitpid(-1)` 式全局回收**，事件循环只对已注册的 pid 做
       `waitid(P_PID, ce->pid, WEXITED|WNOHANG)`；而 `fork()` 到 `add_child()` 之间只有赋值和 utmp
       写入，**没有一次事件循环迭代**，所以循环不可能在这段中间把 SIGCHLD 记录读掉。
       这正是上游 `child_listener.fork()` 把两件事做成一次操作所提供的那种保证，C 版用"不全局回收
       + 不中途让出循环"重建了它。
     - **测试**：新增 `tests/instant-exit-tests.sh`（注册进 `meson test`，`b1` 现在 23 项）：
       非零退出 40 轮、`/bin/true` 干净退出 20 轮、自杀信号 10 轮，**共 70 次真实 fork/exec**，
       每轮都必须报出正确状态且不得超时（超时=状态丢了，服务永远停在 STARTED）。
       诚实说明：这 70 轮能证明"当前设计不丢状态"，但**做不出让它失败的反向对照**——能打破它的
       只有"把注册推迟到下一次循环迭代之后"这种结构改动，而那正是这个测试将来会以超时抓住的
       回归。
     - 数字：`b1` 23 过、`load-tests` 463、`proctests` 1217、`oom-tests` 763、`env-oom-tests` 375、
       `bstrict` 零 warning、`banalyzer` 零诊断、用户告警集全量重建 0 条、ASan 跑 `proctests`
       无内存错误。

189. **上游 igr 全套 30 条跑不通过的三条：`<service>.d` 抢走服务描述文件，以及依赖失败被当成 OOM**。第 46 轮。
     用户给出上游树（`dinit-master`，与本地参考树逐字节一致），用它自带的 `igr-runner` 对
     本移植版的二进制跑全部 30 条用例，**27 过 3 挂**。两条根因，都是移植期自己引入的：
     - **`find_service_file()` 会先试 `<dir>/<name>.d`**。上游只打开 `<dir>/<name>`。于是服务目录里
       只要有约定俗成的 `<服务名>.d` 目录（`waits-for.d` / `before.d` / `after.d` 的链接就放在那里），
       查找就把**那个目录**当成了描述文件，`O_RDONLY` 打开目录成功，读的时候 `EISDIR`：
       `Error in service description for 'boot': cannot read service description: Is a directory`。
       后果不是边角料：**任何带 `boot.d` 的树都起不来 `boot`**，也就是常规部署直接无法启动。这条
       解释了 `svc-arg-enable`（它的 fixture 里有 `boot.d`，daemon 起不来 → `dinitctl` 连不上）。
       修法：只打开 `dir/name`；顺手补上上游的 errno 保真——非 `ENOENT` 的第一个 errno 会被记住并
       报告（"文件存在但打不开"不该被说成"找不到"）。
     - **依赖加载失败被当成"内存耗尽"**。`update_depenencies()` 对"分配失败"和"某个依赖装不进来"
       都返回 false，调用方一律按 OOM 处理：日志写 `out of memory adding dependencies`，并且因为 OOM
       分支强制把 `load_error_was_dep` 置 false，守护进程回给客户端的是 `SERVICE_DESC_ERR`，而上游
       回 `SERVICE_LOAD_ERR`——`dinitctl` 于是打印"error in service description."而不是
       "error loading service (or dependency of service)"。这条解释了 `dep-not-found` 与 `cycles`。
       修法：只有当错误计数没动时才算 OOM，依赖失败落进下面那个通用分支，保留
       `update_depenencies()` 已经做出的分类。顺带修了同一处的**第二个**缺陷：依赖失败时
       `load_error_was_dep = true` 原本写在 `if (load_first_error == nullptr)` 里面，如果错误消息
       已存在（典型情况：被依赖的服务自己先失败并留了消息），这个标志就不置位——但上游是把
       **任何**依赖失败都重抛成 `service_load_exc`。现在无条件置位。
     - **测试**：新增 `tests/service-lookup-tests.sh`（注册进 `meson test`，`b1` 现在 25 项）：
       `boot.d` 空目录、`waits-for.d = boot.d` 真链接、缺依赖、`after` 环、`before` 自己，
       共 5 个用例，**不依赖上游树**。反向对照做过：把两处修复临时改回旧写法，5 条里挂 4 条
       （`before-self` 在新旧都过 —— 它走的是 4050 行那个环检测分支，本来分类就对，我没有把它
       算成这次修的功劳）。
     - **顺手修的测试基建**：`tests/lib.sh` / `lib2.sh` 的默认参考路径是一个只存在于我这台机器上的
       绝对路径，参考树不存在时每个用例都报"[ref] daemon did not come up"，看起来像被测代码坏了。
       现在默认取 `DINIT_REF`，缺失就 `exit 77`（meson 的 SKIP）并打印缺的是什么。
     - **方法论教训**：第 3.1 节原来写"27 个全部通过"，那个数字来自"只跑含 `sd/` 目录的用例"这个
       筛选。**按结构筛选用例，等于让没被筛中的用例免责**。这次把 runner 原样跑全，才看见那三条。
     - 数字：igr **30/30**、`b1` 25 项（24 过 + 1 skip）、`load-tests` 463、`proctests` 1217、
       `oom-tests` 763、`env-oom-tests` 375、`bstrict` 零 warning、`banalyzer` 零诊断、
       用户告警集 0 条、ASan 无内存错误。

190. **A1 清账：`ha_string_cstr()` 改 `const char *`，删掉那道故意绕过 const 的 cast**。第 47 轮。
     用户表态"上游错误的地方我们不能移植，负责是债"，并指定从 A1 开始。A1 是第 41、42 轮记账时
     明确留下的那一笔：`ha_string_cstr()` 对没有 buffer 的空串返回 `""` 字面量，签名却写 `char *`。
     那不是风格问题，第 168 条那个 glibc abort 就是它——`get_service_name()` 把 `""` 字面量交给
     `free()`。为了不让 `-Wcast-qual` 变成摆设，当时把 cast 绕道 `uintptr_t`，但这只是让**这道**
     cast 不被检查器看见，谎言本身还在类型里。
     - **现在的形状**：`const char *ha_string_cstr(const ha_string_t *)`，空串直接 `return "";`，
       一个 cast 都没有。写入方必须显式换成 `char *ha_string_data_mut(ha_string_t *)`——它原样返回
       buffer，空串时是 NULL（此时确实没有 buffer），注释写明不得交给 `free()`。另加
       `char *ha_string_release(ha_string_t *)`：把 buffer 交出去并把字符串置空，"建一个字符串再把
       字节交出去"这件事现在有名字了。`ha_string_cstr_const()` 删除，const 版接管这个名字。
     - **编译器替我们查出的第二笔账**：`bstrict`（`-Dwerror=true`）报 2 条
       `return discards 'const' qualifier`，位置 `src/tools/dinitctl.c:3392` 与 `:3413`，都是
       `read_string_from_buffer()` 的 `return ha_string_cstr(&r)`。这**不是**签名改动的机械后果：
       该函数把局部 `ha_string_t` 的 buffer 指针当返回值交出去，既不转移也不释放，而唯一调用者
       `get_daemon_cwd()` 在失败路径上 `free(dinit_cwd)`——调用方一直按"我拥有这块 malloc 内存"处理。
       旧 `char *` 签名把这个所有权错位掩盖得干干净净。上游对应处是 `std::string get_daemon_cwd(...)`，
       值语义。修法就是把它写成明话：两处 `return ha_string_release(&r);`。
     - **真正需要就地写入的只有 5 处，不是第 178 条估计的约 18 处**：`load-service.c` 的行解析
       （`c_line` 3 处，含续行拼接后的两次刷新）与 `nextline` 的 `j`，`proc-service.c:341`
       `separate_args()` 的 `cstr`。行解析改成"先用 const 视图判空行、再取可写指针"，`separate_args()`
       改成"可写指针仅用于写 nul 结束符，读取基准另存为 `base`"，空命令时写循环整体跳过——旧访问器
       在那个情形给的正是 `""` 字面量，行为等价，且现在写入在无 buffer 时不可达。
     - **数字校正**：第 178 条写的"约 18 处"是估计值，实测 5 处；第 141 条写"约 26 处"更是高估。
       估计值在报告里留着会被后来的人当成事实，这里就近更正。
     - 验证（改完从零重建）：`b1` 0 error/0 warning、`bstrict` 0/0、`banalyzer` 0/0、用户告警集 0/0、
       `load-tests` 463、`proctests` 1217、`oom-tests` 763 注入点（已知不一致 0）、`env-oom-tests` 375、
       `meson test --no-suite long -j 4` 24 过 0 失败 1 skip（缺 qemu）、**上游 igr 30/30**、
       ASan 下 `load-tests` 3,084 B/137、`proctests` 22,496 B/593（与改动前的测试侧泄漏基线逐字节
       相同，无新失败）。干净克隆 `/home/user/work/v46` 复验：0 警告、24 过 0 失败 1 skip。
     - **没做的事**：不关任何检查器、不改告警设置、不加 `NOLINT`、不重新引入任何 cast。

191. **Chimera（clang + musl + `-Werror`）构建卡在 `<execinfo.h>`：shim 把 glibc 的两个专属物当成通用物**。第 48 轮。
     用户交出 Chimera 上的构建目录（`build-chimera-c23` / `-c2y` / `-scan-c2y`，三个目录各 273 个 `.o`），
     三个目录**全部停在 292/294 个目标**，错误只有两条，同一个根因：
     `tests/unit/failalloc.c:36` 与 `tests/unit/oom-tests.c:31` 的 `fatal error: 'execinfo.h' file not found`。
     - **`<execinfo.h>` 是 glibc/BSD 扩展，musl 根本没有这个头**。而这三个构建用的是 `-Wall -Wextra
       -Werror -std=c2y`，clang 在 273 个目标上零警告，只在这两个文件上直接挡住——说明除它之外整棵树
       在 clang c2y + musl 下是干净的，这本身是这轮拿到的正面结论。
     - **第二个 glibc 专属物藏在链接期**：shim 用 `__libc_malloc`/`__libc_calloc`/`__libc_realloc` 兜
       "dlsym 还没解析出来"那个窗口，这三个符号 glibc 之外也不存在。共享库允许未定义符号，所以它不会
       在编译期报出来，而是等到某个时刻真的走到兜底分支才炸——**比第一条更难查**。
     - **修法不是把测试跳过**。新增 `tests/backtrace-compat.h`：`dinit_backtrace()` /
       `dinit_backtrace_print()` 按 `__has_include(<execinfo.h>)` 二选一；没有这个头时崩溃仍然照常上报
       （信号照样重抛，所以崩溃仍然是失败），只是额外打一行"这台 libc 没有 execinfo"。兜底用 `write(2)`
       而不是 stdio——**在注入器里每一次 printf 都是一次分配**，会把"第 N 次分配失败"这个 N 算错。
     - **`__libc_*` 改成两条路**：glibc 下仍走 `__libc_*`（它给的是真堆内存，后来 `free()` 没问题）；
       其它 libc 用一块 64 KiB 静态 bump arena 顶那个窗口，**永不还给 libc，所以不会污染堆**；
       `realloc` 在那里直接返回 NULL 而不是假装成功（没有旧块可以让它就地长）。这块内存只在
       `dlsym()` 解析出真分配器之前用，进了构造函数之后一次都不会走到。
     - **结果是 OOM 注入反而在 Chimera 上能跑了**：`oom-tests` / `oom-proctests` / `env-oom-tests` 原来
       在无 glibc 的地方会因 shim 编不出来而消失，现在 shim 编得出来，**三个套件在 musl 上是真跑，
       不是 skip**。`tests/oom-inject.c`（手工构建的扫描helper）同步改用同一个头，全树只剩一种栈回溯写法。
     - **验证**：glibc 侧 `b1` 0 警告、`oom-tests` 763 注入点（已知不一致 0）、`oom-proctests`、
       `env-oom-tests` 375、`load-tests` 463、`proctests` 1217、`meson test --no-suite long -j 4` 24 过
       0 失败、`bstrict` 0/0、`banalyzer` 0/0、用户告警集 0/0、上游 igr 30/30；非 glibc 那条分支因为本机
       没有 musl 工具链，单独抽出来用 `-Wall -Wextra -Werror` 编译并运行（arena 分配 + calloc 溢出检查
       + realloc 返回 NULL 三种情形都覆盖）。**没有关检查器、没有压制告警类、没有删任何测试。**
     - **平台前提更正**：Chimera 的 musl **只支持动态链接**。报告 2.x 里"musl 用 cross file 加 `-static`"
       是本机实验室为了跑得起来的做法（本机 musl 加载器不在系统路径上，动态 sanity check 会 `ENOENT`），
       **不是 Chimera 上的做法**，也不该被读成"musl 已验证静态可用"。Chimera 上应当用原生 `cc`（clang /
       gcc，target musl）、不带 `-static`。相应地，"musl **动态**"这一档的构建/测试/igr 到本轮为止
       **一次都没有验证过**，已记入第 5 节。

192. **测试门禁挂错了位置：没有参考树就少注册 10 个测试，而"少跑的测试"不会报失败**。第 49 轮。
     用户交出 Chimera 上的第二包（三个构建目录各 **275** 个 `.o`、`chimera-c2y-build.log` 0 error、
     `meson-logs/testlog.txt` **16 过 0 失败**）。编译侧是干净的正面结论（`oom: 786 injection points
     OK`、`env-oom: 260 points across 4 scenarios`、`load-tests` 463、`proctests` 1217、`cptests` 1224、
     `state-tests` 670、`longrun-tests` 4 项全过都真跑在 musl + clang 上），但**测试只有 16 项**，
     本机同一个提交是 25 项。
     - **根因**：`console-tests`、`monitor-tests`、`dinitctl-enable-tests`、`prepared-by-check-tests`、
       `env-file-tests`、`instant-exit-tests`、`service-lookup-tests`、`check-tests`、`settings-matrix`、
       `qemu-pid1-tests` 十个 `test()` 全写在 `if ref_bindir != ''` 块里。Chimera 没有上游参考构建，
       于是这十个**静默不存在**——其中 **5 个根本不需要参考树**（`dinitctl-enable`、`prepared-by`、
       `env-file`、`instant-exit`、`service-lookup`），它们的前置条件只有"被测二进制存在"。
       这正是第 189 条自己写下的那句话的复发：**按结构筛选用例，等于让没被选中的用例免责**；
       区别只是这次筛它的是构建配置，而不是我手写的 `sd/` 过滤。
     - **修法**：拆成三个 `if ref_bindir != ''` 块，只包真正做并排比较的四项
       （`console`、`monitor`、`check`、`settings-matrix`）与 `qemu-pid1`；五个无参考依赖的移到块外。
       不动任何脚本内容，`endif` 与缩进按块就地补，diff 只有缩进与三个 `if`。
       验证方式不是"本机还是 25 过"，而是**专门建一个不带 `-Dreference_bindir` 的构建目录**
       `/home/user/work/bnoref`：注册 **20 项**（+ long 套件共 21）、跑完 **20 过 0 失败**。
       用户那份 Chimera 日志跑的是 15 个单测 + `longrun-tests`（16 项，全部真跑真过），
       十个集成测试一个都没注册——修完应当是 **20 + long**，而不是继续"全绿"。
     - **同一类地雷还有五处**：`tests/console-tests.sh:19`、`monitor-tests.sh:18`、
       `check-online-tests.sh:21`、`pid1-tests.sh:18`、`qemu-pid1-tests.sh:21` 的
       `REF=${DINIT_REF:-/home/user/.doubao/.../dinit-master/src}` 把"我这台机器的绝对路径"写成了
       默认值。参考树不在时它们不是 skip，而是一墙 `[ref] daemon did not come up`——
       看起来像被测代码坏了。五个脚本统一改成"`DINIT_REF` 为空或 `$REF/dinit` 不可执行 → `exit 77`"，
       并打印缺的是什么（`lib.sh`/`lib2.sh` 第 46 轮已经这么改了，这五个是漏的）。
       另有一处 fixture `tests/qemu/cases/capabilities/ref_bindir` 记录的是本机另一个 configure 树的
       绝对路径：删掉该文件，capabilities 用例的参考改由环境变量 `DINIT_REF_CAP` 指定，缺失或参考
       自身没链 `libcap` 时 SKIP 并说明原因，不再"跑两遍 QEMU 然后跟空对拍"。
     - **clang-tidy 的 771 KB 日志不是 771 KB 的问题**：去重后 **860 个唯一 `file:line:col` / 1021 条
       check 命中**，其中 `cert-err33-c` 444 + `insecureAPI.DeprecatedOrUnsafeBufferHandling` 282 +
       `multi-level-implicit-pointer-conversion` 133 + `easily-swappable-parameters` 66 + `signed-bitwise` 59
       ≈ **984 条（按站点去重后约 834）落在五个对本代码不适用的族**：`*_s` 函数是可选 Annex K（glibc/musl
       都没实现，C23 已把它废弃）；`cert-err33-c` 要求给每个 `printf` 加 `(void)!`，而本树的写路径本来就走
       检查过返回值的 `write_all_x()`；`easily-swappable-parameters` 命中的是 POSIX 接口形状本身
       （`open(path, flags, mode)`）。**真正的候选只有约 26 条。**
       新增仓内 `.clang-tidy`：`-*` 起步，只开 `clang-analyzer-*`、`bugprone-*`、`cert-*`、`portability-*`，
       再把上面五个族逐条关掉，**每个关闭都写理由，理由同时进本报告**。这不是压制——压制是不写理由地
       让告警消失；这里是把"这条检查对本代码没有意义"变成可审查的一行文字，并让检查集合固定下来，
       两次运行可比。不设 `WarningsAsErrors`（体检报告不是门禁），`HeaderFilterRegex` 限定 `src/`。
     - **逐条看的 tidy 结论**：`dinit-check.c` 的 `chain[chain_len]` OOB 与 `dinit-util.h` 的
       `ha_string_append_parts` memcpy 都是**假阳性**（前者见下条；后者全树没有"把自己追加到自己"的调用，
       且 `ha_string_reserve` 的分配恒为 `len + 1`）；`branch-clone` 4 处是故意重复分支。
       **两处保留标识符是真问题**：`src/core/dinit-socket.h:5` 的 `_DINIT_SOCKET_H_INCLUDED`
       （下划线+大写是保留给实现的，已改 `DINIT_SOCKET_H_INCLUDED`）、`src/tools/dinitctl.c:1386` 的
       `char *__sn`（双下划线，已改 `sn`）。这两条与 `cert-dcl37-c`/`cert-dcl51-cpp` 对得上，不是噪音。
     - **我加的"防御"先是错的，是 settings-matrix 把它抓出来的**：给 `chain[chain_len]` 补上界时我写成
       `if (chain_len >= services_count) exit(...)`，并写了"每个服务最多入链一次"的注释。`settings-matrix`
       立刻挂 6 条（`depends-on`/`depends-ms`/`waits-for`/`after` 各两种写法，全是**自依赖**）：参考版
       正常输出 `p1 -> p1 -> p1.`，我这边打 `internal: dependency chain longer than the service set`。
       读代码才看清真正的不变量——**根节点故意不标 `visited`**，否则回边到根就无法被识别成环，所以根
       可以被推第二次，上界是 `services_count + 1`（数组也正好是这个尺寸）。上游这里是 `std::vector`，
       无限增长，因此从来没有这个界。改回 `chain_len > services_count` 并把"为什么是 +1"写进注释。
       这条记在这里的理由不是修好了，而是：**加防御代码同样需要证明，跑不出来就说明证明错了**。
     - **ASan 下 `event-loop-tests` 一直在 abort，而且之前几轮的"ASan 干净"没看见它**：
       `case_growth_overflow()` 用 `elem_size = 1` 调 `dvec_resize(&v2, SIZE_MAX / 2 + 1)`，
       这个尺寸**通过了字节数检查、真的进了 `realloc`**（8 EiB），ASan 直接
       `allocation-size-too-big` abort。之所以长期没暴露，是因为跑法是
       `./basan/event-loop-tests 2>&1 | head`——管道的退出码把 abort 吃掉了。
       修法不是给 ASan 加 `allocator_may_return_null=1`（那等于让测试去猜分配器），而是把用例换成
       `elem_size = 8` / `SIZE_MAX / 8 + 1`：被验证的是**算术守卫**（`dinit_grow_capacity()` 在分配前就拒），
       在任何分配器上都一样，注释里写清为什么不在单测里依赖"分配器会说 no"。
     - **验证**：`b1` 25 项 → **24 过 0 失败 1 skip**（`qemu-pid1`，本机无 qemu）；`bnoref` **20 过 0 失败**；
       `bstrict`/`banalyzer`/用户告警集 **0 error 0 warning**；`load-tests` 463、`proctests` 1217、
       `cptests` 1224、`state-tests` 670、`envtests` 22、`event-loop-tests` 120、`timer-heap-tests` 37、
       `oom-tests` 763 注入点（已知不一致 0）、`env-oom-tests` 375 检查；**上游 igr 30/30**；
       ASan 下 `load-tests` 3,084 B/137、`proctests` 22,496 B/593、`cptests` 25,464 B/242、
       `state-tests` 59,394 B/519（与既有测试侧泄漏基线逐字节相同，**无内存错误**），
       `event-loop-tests` 现在**无泄漏也不再 abort**。
     - **没做的事**：不关任何检查器、不加 `NOLINT`、不改告警设置；`load-service.c:1493`
       （`find_dollar()` 的 `s[i]`）、`dinit-monitor.c:449`（`GenericTaint`）、`control.c:685`
       （`EnumCastOutOfRange`）、`dinit.c:1090`（assignment in if）四处 tidy 结论仍未定，记在待办里；
       第 3.4 节那条**孤儿（双 fork）子进程不回收**的功能缺口（`event-loop.c` 只有
       `waitid(P_PID)`，上游是 `waitid(P_ALL)` 循环）本轮仍未动。

193. **孤儿（双 fork）子进程从不回收：dinit 自己是 subreaper，却只回收"登记过的"pid**。第 50 轮。
     这是转译丢掉的一条语义，不是上游缺陷。上游两处配合才能成立，我们只有前一半：
     - `src/daemon/dinit.c` **有** `prctl(PR_SET_CHILD_SUBREAPER, 1)`（第 747 行，移植时抄对了）。
       它的作用写在注释里：服务双 fork 之后，孤儿子进程**re-parent 到 dinit**，而不是真 PID 1。
       也就是说那个进程**成了 dinit 的孩子**，但它的父服务已经退出，永远不会有 child watcher 登记它。
     - 回收侧却只对登记过的 pid 做 `waitid(P_PID, ce->pid, …)`（`src/core/event-loop.c`，SIGCHLD 分支）。
       于是这个孤儿**永远不会被 wait**：它以僵尸状态挂到守护进程生命周期结束。每启动一次
       "自己后台化"的服务就多一个僵尸，PID 消耗是线性增长，`dinitctl list` 里那些服务的 pid 也一直
       指着一个僵尸。
     - **上游怎么做的**：`dasynq/childproc.h` 的 `receive_signal()` 里是
       `while (waitid(P_ALL, 0, &child_info, WNOHANG | WEXITED) == 0)`，拿到的 pid 去 waiter 表里查，
       查不到（= 孤儿）就只回收、不派发。`P_ALL` 与 `PR_SET_CHILD_SUBREAPER` 是一对：前者不会返回
       别人的孩子，后者保证"我们的"包括被交回来的孤儿。
     - **修法**：`reap_exited_children()` 用 `waitid(P_ALL, 0, …, WEXITED | WNOHANG)` 循环到
       `si_pid == 0` 或 `ECHILD`；每个 pid 在 `loop->children` 里线性查一次，查到就按老规则
       （先摘表再回调）派发，查不到就 `continue`——**回收本身就是目的，没有回调可跑**。
       原来的 per-pid 循环是**替换**而不是并存：两个循环会抢同一个状态，输的那个看到 `ECHILD`，
       然后它的 watcher 条目会永远留在表里。
     - **单元用例**（`tests/unit/event-loop-tests.c` 新增 `case_orphan_reap`，120 → **127 checks**）：
       测试进程自己 `prctl(PR_SET_CHILD_SUBREAPER, 1)`，fork 中间子进程，中间再 fork 孙进程并把孙
       进程 pid 通过管道交回来、自己立刻退出。断言两件事：① 中间子进程（有 watcher）仍被正常派发
       一次、退出码正确；② 孙进程（无 watcher）在退出后 `waitid(P_PID, 孙, WEXITED|WNOHANG)`
       返回 `-1/ECHILD`——**僵尸仍然是"我们的孩子"，会被返回**，所以 ECHILD 才是"被回收了"的证明，
       而不是"还没退出"。
     - **反向对照**（关键，否则这条测试只是自我安慰）：把同一棵树里的回收循环改回旧的 per-pid 写法，
       单独编 `event-loop-tests`：**127 checks 1 failure**，失败行正是
       `orphan_reap: the orphan (pid …) is still a child (r=0 si_pid=…)`。
     - **端到端用例**（新增 `tests/orphan-reap-tests.sh`，注册进 `meson test`，不需要参考树）：
       真 `dinit` + 真服务，服务命令是 `/bin/sh -c "( sleep 30 & )"`——字面意义的双 fork。
       三个用例：① 睡眠进程**必须**出现在 `/proc/<dinit>/task/<dinit>/children` 里（否则说明
       subreaper 没生效，这个用例就是空转，直接判失败而不是"通过"）；杀掉它后 `/proc/<pid>/stat`
       必须整体消失（僵尸仍然存在，state 为 `Z`）；② 连续 start 10 次，dinit 的子进程里
       **僵尸数必须为 0**（两次读数：杀之前、杀之后）；③ 回归位：有 watcher 的服务退出码不能被
       `P_ALL` 循环吞掉，用 `exit 3` 服务断言状态文本为 `(terminated; exited - status 3)`。
       对**改动前**的二进制跑同一脚本：`reap-one` 报 `left behind in state 'Z'`、
       `reap-many` 报 **“10 zombie(s) left after the orphans exited out of 10 starts”**——
       正好是"每次后台化启动漏一个"的定量证据；对改动后的二进制 3/3 通过。
     - **顺便纠正一个我自己的误判**：`exit 0` 的服务 `dinitctl status` 打
       `State: STOPPED (terminated)` 看起来像"退出状态丢了"，实测**改动前也一样**，且上游
       `dinitctl.cc` 的 `stopped_reason_t::TERMINATED` 分支只在 `exit_si_status != 0` 时才追加
       `"; exited - status N"`。是文案符合上游，我的用例期望写错了，改成 `exit 3` 来验状态真的送达。
     - **验证**：`b1` 26 项 → **25 过 0 失败 1 skip**（`qemu-pid1`）；`bnoref`（无参考树）
       **21 过 0 失败**；`bstrict`/`banalyzer`/用户告警集 0 error 0 warning；`load-tests` 463、
       `proctests` 1217、`event-loop-tests` **127**；ASan 下 `event-loop-tests` 无泄漏无 abort，
       `proctests`/`load-tests` 仍为既有测试侧泄漏（22,496 B/593、3,084 B/137）；上游 igr **30/30**。
     - **仍未覆盖**：真 PID 1 身份下的同一行为（本机没有可用的 PID namespace/PID1 验证手段，
       第 5 节那条仍在）；`reap_exited_children()` 里对"watcher 存在但 pid 已被别处 wait 掉"
       （`proc-service.c` 有两处主动 `waitid(P_PID)` / `waitpid`）的情况，条目仍会残留——
       **第 52 轮查实为无债**：那一处后面紧跟 `proc_child_watch_stop()`，而摘表是真删；
       另两处回收的子进程根本没注册过 watcher。见第 195 条。

194. **Alpine（root + musl）跑出来的三条失败：两条是测试假设了"非 root + glibc"**。第 51 轮。
     用户在 Alpine（`1`，musl + gcc，**root**）上用 `921148f` 跑全量：22 项里 3 失败 1 skip，
     17 个 enable 用例 15 过 2 挂。三条都不是被测代码的问题，但也不是"环境噪音"——前两条说明测试
     的前提从来没被验证过，第三条是我的移植断言写死了 glibc 的文案。
     - **`enable-fs-failure` / `disable-fs-failure`：root 无视 0555，所以"不可写目录"这个前提根本不成立**。
       两个用例 `chmod 555` 之后期望 `dinitctl` 失败，而 uid 0 照样能建链接、能 unlink，于是报
       "disable succeeded on an unwritable directory"。本机一直是普通用户，所以这几轮从没暴露。
       修法不是"检测到 root 就跳过"（那等于 Alpine 上永久失去这两个用例），而是**按 uid 选工具、然后
       验证前提**：非 root 用 `chmod 0555`；root 用 `mount -t tmpfs -o size=1m,ro`（只读挂载是内核
       强制的，root 也写不进去），挂完再真的 `: > dir/.write-probe` 探一次——**探针失败才算前提成立**，
       不成立就 `SKIP` 并打印 uid 与原因。"chmod 成功了"从来不是前提成立的证据。
       验证：本机非 root 路径 19 过 0 失败；`unshare -rm` 造一个 euid 0 + mount ns 的环境跑同一脚本，
       两个用例走只读挂载路径**仍然 PASS**（不是 skip），19 过 0 失败。
     - **`daemon-read-error`：`strerror(EIO)` 的拼法属于 libc，不属于我们**。用例写死
       `Input/output error`（glibc），musl 拼 `I/O error`，于是"读失败没带 errno"这个结论是假的。
       改成两种拼法都接受，注释写明这条检查的是"读失败**带 errno**"，不是"装了哪个 libc"。
       `service-lookup-tests.sh` 里还有一处 grep `"Is a directory"`，那是**反向**断言（该消息必须
       不出现），拼法不同只会让它更宽松，不构成同样的误判，未改。
     - **`orphan-reap-tests` SKIP：`/proc/<pid>/task/<pid>/children` 这个文件不是必然存在**。
       它取决于 `CONFIG_PROC_CHILDREN`，好几个 Android 内核（用户那台正是 `6.1.118-android14`）没开。
       我原来的守卫是"没有这个文件就 `exit 77`"，等于**在 Alpine 上把刚补的孤儿回收用例整条丢掉**——
       和第 49 轮那个"少跑的测试不会报失败"是同一个毛病，只是换了层皮。
       现在 `children_of()` 两条路：有 children 文件就读它，没有就扫 `/proc/[0-9]*/stat` 取第 4 字段
       `ppid` 对比（comm 里可能有空格和括号，所以先剥到**最后一个** `)`；`proc_state()` 同步改成
       贪婪匹配）。守卫降成 `/proc/self/stat` 可读即可。
       验证：把 `children_of` 里的文件名临时改成一个必然不存在的路径，强制走回退分支，3/3 通过。
     - **验证**：`b1` 25 过 0 失败 1 skip；`bnoref` 21 过 0 失败；`dinitctl-enable-tests` 19 过 0 失败
       （非 root 与 `unshare -rm` 两条路径各跑一次）；`env-file-tests` 4 过 0 失败；
       `orphan-reap-tests` 3 过 0 失败（两条 children 路径各跑一次）。
     - **写进方法论的**：这三条里有两条是"测试的前提没验证过"，一条是"断言写死了某个 libc 的文案"。
       前者更危险：它在自己的机器上永远绿，在别人的机器上永远红，而红的那次看起来像代码坏了。

195. **A 类清账：env 文件的三个指令从来没实现过；"!clear" 的服务照样拿到整个父环境**。第 52 轮。
     用户指定清 A 类（代码债）。按账先核现场，第一条就把账目本身推翻了：
     `read_env_file_with_loggers()` 里 `(void)log_bad_cmd;`——上游 env 文件的 `!clear` / `!unset` /
     `!import` 三条指令**一行都没实现**，`NAME=VALUE` 之外的任何行都被当成坏设置丢掉。
     更贵的是第二条：`environment_build_from_parent()` 复制父环境**全部**条目、只跳过 `undefine`，
     完全不看 `keep_parent_env` / `import_from_parent`——于是"`!clear` + `!import X`"的服务拿到的是
     整个父环境，正好是文件要求的反面；`undefine` 也在该路径上是死代码（本来就没继承）。
     - **解析器按上游重写**（`src/env/dinit-env.c`，`parse_env_line()`）：
       空行/`#` 注释跳过；行首 `=` → 坏设置；`!` → 命令（`clear` / `unset A B` / `import A B`，
       其余 → `log_bad_env_cmd`）；`NAME=VALUE` 允许名字两侧空白（`FOO = bar`），**值从 `=` 之后
       原样到行尾**（所以 `B = 2` 得到的是 `B= 2`，`!clear` 之前设的变量被清掉）。返回类型从
       `bool + char**` 改成 `env_line_kind_t` 五态（跳过/设置/坏设置/坏命令/分配失败），两个 logger
       分派到正确的类别——"`!bogus` 无声无息消失"这件事本身就是债。
     - **空白集按 `std::isspace` 对齐**（`env_isspace()`）：只认空格和制表符的话，CRLF 文件里
       `!import FOO\r` 的 `\r` 会变成变量名的一部分（导入了 `FOO\r`，等于没导入）；上游在命令分支
       把 `\r` 当分隔符，在 `NAME=VALUE` 分支却把 CR 留在值里（值到行尾为止）。两条都照上游做，用例钉住。
     - **非继承分支**：`keep_parent_env == false` 时不再复制父环境，只逐个 `import_from_parent`
       去父 map 里查（查不到就跳过，不是错误——上游 `env_map::build` 的非继承分支就是这个形状）。
       名字同时被 `!import` 和 `!unset` 时以 `undefine` 为准（与继承分支同一条规则：标了"不传"的
       变量任何情况下都不许出现在结果里）。
     - **`environment_get()` 拍板保留**：上游两个调用点在我们这边分别由 `env_map` 查表和直读
       `bp_getenv` 覆盖，生产代码不用它；但它是对外契约的一部分，`envtests` 用它钉住"返回值归调用方"
       这条所有权规则。头文件补了这段说明——**不是"没人用就删"，也不是"没人用还留着不说"**。
     - **`log_msg_part()` 防 NULL**：`log_msg_end()` 早就接受 NULL，`log_msg_part()` 却照样
       `strlen(NULL)`；同一族三个函数两种契约，等于让调用方记哪个能传空。统一成"NULL = 这一段没有"。
     - **A 类另两处查实为"无债"**：`proc-service.c:538` 的 `waitid(P_PID, …, WNOHANG)` 后面紧跟
       `proc_child_watch_stop()`，而 `dinit_event_loop_remove_child()` 是**真摘表**（第 50 轮的
       `P_ALL` 回收循环按 pid 查表，不会看到残留条目）；`1492`/`2697` 两处 `waitpid` 回收的是
       `proc_child_watch_add()` **没成功**的子进程，压根没有条目。三处都在注释里写清了不变量。
     - **clang-tidy 四处未定论收三留一**（本机没有 clang-tidy，只能按代码定论）：
       ① `control.c:685` `(cp_cmd_t)pkt_type`——把线上的任意字节转成枚举是未指定的，
       改成先判 `pkt_type > CP_CMD_REM_DEP_V7` 就 `goto bad_request`（与 `default` 分支同一回复），
       进入 `switch` 的一定是真实枚举值；
       ② `dinit.c:1090` 赋值移出 `if` 条件（`int child_pid = fork(); if (child_pid == 0)`）；
       ③ `load-service.c:1493` `find_dollar()` 加 `s[i] != '\0'` 上界——`end` 来自
       `ha_string_length()`，本该等于 `strlen()`，但空串的 `ha_string_cstr()` 给的是一字节字面量，
       两道界只多一次比较，换的是"调用方给出的长度与缓冲不一致也不会越界读"。
       ④ **`dinit-monitor.c:449` 的 GenericTaint 保留不压**：被标"不可信"的字符串**就是**通知命令
       本身（`%n`/`%v`/`%s` 展开后的 argv），`dinit-monitor` 的存在意义就是把它 exec 出去；
       上游同样做纯替换、不做转义。压掉它要么关检查（不做），要么加 `NOLINT`（不做）。
       结论是"按设计接受"，写在报告里而不是藏进配置——代价是用户机器上 `-warnings-as-errors`
       会为这一条红一次，要不要做成 baseline 门禁由用户拍板（第 5 节记着）。
     - **测试**：`envtests` 22 → **38 checks**（新增 `case_env_file`：三条指令 + 坏命令/坏设置分类 +
       `NAME = VALUE` 空白 + `LEAD=  两个空格` + CRLF 那条）；`env-oom-tests` 375 → **380 checks**、
       注入点 224 → **224 + 15**（env 文件读取单独扫：注入点=一次干净读取的全部分配，任一失败都必须
       表现为"读失败"而不是"成功但只应用了一半"——**注入要在 build 之前关掉**，否则 build 期的失败
       会被误读成读失败，这一点第一版就写错了）；`env-file-tests` 4 → **5 过**（新增
       `daemon-clear-import`：真 dinit + `!clear`/`!import`，断言被导入的变量到达服务、文件里设的
       变量到达服务、dinit 自己环境里的标记变量**必须不出现**）。
     - **反向对照**（三条证据）：把 `!` 分支直接 `return ENV_LINE_SKIP`（还原成"指令未实现"）+
       非继承分支改回 `if (1)`：`envtests` **3 failures**（坏命令计数、条目数、`!unset` 失效）、
       `env-file-tests` 报 `'!clear' did not drop the inherited environment`；
       只把 `env_isspace()` 收窄成空格+制表符：`envtests` 报 `m4.env_list_count == 2` 失败。
       复原后两者全绿。
     - **顺手抓到一条"静默少跑"**：新克隆目录里 `meson setup` 之后直接 `meson test`，
       **不会构建 `libfailalloc.so`**（`meson test` 只补它要跑的可执行文件），于是
       `oom-tests` / `oom-proctests` / `env-oom-tests` 三个套件全部 `SKIP 77`——"18 过 3 skip"
       看起来像环境限制，实际是**三个套件一行都没跑**。和第 49 轮"按结构筛选用例等于免责"、
       第 51 轮"children 文件不在就整条丢掉"是同一个毛病第三次出现。
       修法：meson 传 `FAILALLOC_EXPECTED=1` 的同时 `LD_PRELOAD` 那个 shim；三个测试在符号解析
       失败时先看这个变量——**harness 说它预加载了而符号不在 = 失败（rc 1）**，只有手工直接运行
       （没有该变量）才 `SKIP 77`。验证：只 `ninja oom-tests env-oom-tests proctests` 不建 shim，
       `meson test oom-tests` → **Fail 1**（原来是 SKIP）；`ninja` 补齐后 21/21 全过。
     - **验证**：`b1` 25 过 0 失败 1 skip；`bnoref` 21 过 0 失败；`bstrict`（`-Werror`）/
       `banalyzer`（`-fanalyzer`）/用户告警集 0 error 0 warning；上游 igr **30/30**；
       ASan 下 `envtests` 33→38 checks 无泄漏（`env-oom-tests` 在 ASan 下注入点归零——
       ASan 的 malloc 先拦截，`failalloc` 不认识，这是既有已知限制，不是本轮引入）。
     - **196. `@include` 打不开时必须走"加载级"错误通道，不能带 `(file:line)`**（第 53 轮）：
       上游在 `load-service.h:1241` 直接
       `throw service_load_exc(name, include_name + ": cannot open: " + strerror(errno))`，
       而 `service_load_exc` **不带位置信息**，所以两个前端打出的都是
       `Unable to load service '<svc>': <include>: cannot open: <err>`——一个字符的 `(file:line)` 都没有。
       我们的 C 移植最初把这处失败送进了 `report_parse_error()`，那是 `service_description_exc` 的通道，
       必然附 `(file:line)`，**形状在上游永远不存在**。根子是翻译时把两个异常类混成了一个：
       `service_description_exc`（带 file/line，用于描述内容本身写错）与 `service_load_exc`
       （不带位置，用于"这个服务整体没法加载"）在上游是两条独立的错误路径，共 30 处 `throw service_load_exc`。
       修法：给 C 侧补 `service_load_exc` 的等价物——`report_service_load_exc()` 把首条消息存进
       `load_service_exc_msg` 并计数，`load_service_take_exc_msg()` 转移所有权；`@include` 失败分支改走它
       并 `break` 出解析主循环（等价于上游 throw：整个描述作废，后面的设置一个都不解析）。
       `dinit-check` 增 `CHECK_LOAD_EXC` 打印 `Unable to load service '<svc>': <msg>`；`dinit` 在
       `record == nullptr` 时先试这条消息打 `<svc>: error loading: <msg>`，没有才回退
       `could not find service description.`。
       **验证方法（这轮最值得留下来的方法论）**：拿 **Chimera Linux 自带的 dinit 0.23.0（真 PID 1）**
       当"发行版基准"，在**同一 ARM64 内核**上跑同一批 14 个错误场景（依赖环、非法 type、缺 env-file、
       capabilities/securebits 各类错、run-as、log-type、restart-delay、未知设置、`@include`、空 capabilities），
       两个二进制在**完全相同的路径**（`/root/gb3/t01`–`t14`）下产出 **91 行逐字节相同**的输出。
       这比读上游源码推断强一层：源码只能证明"上游会 throw"，发行版二进制能证明"上游实际打出来的字"。
       顺带用同一套基准反证了另外三处改动是对的（`securebits` 首错即停、`capabilities` 空串自挡、
       描述级/设置级两个通道的分界）。真机全量：25 过 0 败 1 skip。
       **两个边界的补充证据（评审提出，已实证）**：
       ① *状态污染*：`load_service_exc_msg` 是文件级静态变量，评审担心"连续检查多个服务时前一个
       的异常消息污染下一个"。实际不会：`load_service_take_exc_msg()` 是**转移语义**，取走即置 NULL，
       且 `report_service_load_exc()` 对同一次加载只记首条。真机四组验证（`a` 单独 / `b` 单独 /
       `a b`（一个失败一个成功）/ `a c`、`c d`（两个都失败））全部各自正确，无一串味。
       `dinit-check` 入口不调 `load_reset_report_state()` 也是对的——reset 是给 `dinitctl`
       的复用场景准备的（同一进程反复加载），check/daemon 靠 take 就够了；多调一次 reset
       反而会把 `load_description_errors` 这个全局计数清零。
       ② *OOM 边界*：`strdup()` 失败时 `load_service_exc_msg` 保持 NULL，`dinit-check` 退化成
       `error loading service description`，丢失原始原因。**当时记为"可接受的退化"，实际不成立**：
       上游在同样情况下是 `throw` → `std::bad_alloc`，被 `dinit.cc` 的 `catch` 接住后**照样报一条**
       （它没有因为构造异常失败就闭嘴）；而我们不仅丢原因，`check_load_service()` 因为判的是
       "消息非空"而不是"发生过失败"，还会把半解析的 settings 当成加载成功导出。这一条已在第 54 轮
       修掉，见下面第 197 条。

     - **197. 服务级失败的事实不能依赖"消息分配成功"；daemon 也不该把一条错误打成两条**（第 54 轮）：
       第 196 条把 `service_load_exc` 的等价物落成"一条消息 + 一个计数"，评审指出两处不等价，
       查证后都成立，其中一处比评审说的更严重。
       ① *OOM 时失败事实丢失*：`report_service_load_exc()` 里 `load_description_errors++` 是无条件的，
       只有 `strdup()` 有条件。分配失败就是"计数加了、消息为 NULL"。`check_load_service()` 的出口判断写的是
       `if (load_service_exc_msg != nullptr)`，于是 OOM 时不返回 `CHECK_LOAD_EXC`，而是继续往下走、
       把**半解析的 settings 当成加载成功导出**（比"少打一条诊断"严重：它会让 dinit 去启动一个配置残缺的服务）。
       上游的语义是"失败存在与否"和"失败原因能不能写成字符串"两件事，前者永远成立。
       修法：新增 `load_service_exc_seen` 标志，`report_service_load_exc()` 里**先置位再分配**；
       `check_load_service()` 判标志而不是判消息；`load_reset_report_state()` 与每轮 `load_reload_inner`
       开头都清零（后者很关键：`load_first_error` 原本每次加载都会清，`load_service_exc_msg` 不清，
       跨服务连续加载时前一个的失败会被算到后一个头上）。
       前端各自补一条兜底：daemon 在消息为空但标志为真时打固定的 `"<svc>: error loading: out of memory"`
       （上游 `catch (std::bad_alloc)` 也是这个行为，不是不报），`dinit-check` 在 `CHECK_LOAD_EXC` 且消息为空时
       打 `out of memory` 而不是含糊的 `error loading service description`。
       ② *daemon 重复输出*：`load_reload_inner()` 里那句 `if (load_description_errors != errs_before)`
       会对服务级失败也生效，先打一条 `"<svc>: error loading: service description error"`（因为
       `take_load_first_error()` 取的是设置级首错，此时为空）；回到 `dinit.c` 的 `record == nullptr` 分支，
       又用 `load_service_take_exc_msg()` 打一条真原因。**上游一条，我们两条，且第一条是噪音。**
       修法：该分支一旦发现 `load_service_exc_seen` 就只做清理并返回 NULL，把输出权交给调用方，
       保证一次失败只打一条、而且是有原因的那条。
       **验证**：14 个错误场景在两个架构上都与发行版基准逐字节一致（见下），说明"少打一条"没打漏、
       "只打一条"没打错；`oom-tests` / `env-oom-tests` / 全量 21 项全过；`igr` 30/30。
     - **198. 日志文件流走同步 `write()`，与上游"注册 OUT_EVENTS 由事件循环排空"不等价**（第 54 轮）：
       `dinit-log.c` 里 console 流早就做成了事件循环驱动（`log_arm_hook` → `dinit_event_loop_add_fd(EV_WRITE)`
       → drain 未写完则 rearm），但 main 流（日志文件）走的是 `log_stream_write_now()`，即直接
       `bp_write()` 阻塞写。上游不是这样：`dinit-log.cc` 里两个流都是
       `buffered_log_stream`（`eventloop_t::fd_watcher_impl`），初始化时分别
       `log_stream[DLOG_CONS].add_watch(...)` 与 **`log_stream[DLOG_MAIN].add_watch(event_loop, fd, dasynq::OUT_EVENTS)`**。
       也就是说"console 异步、文件同步"不是设计差异，是我们少做了一半。
       后果：日志落在慢设备或写满的盘上时，主循环会在 `write()` 里卡住——dinit 是 PID 1，卡住等于整机所有服务
       一起停摆；上游在这种情况下只是把数据留在缓冲里，等 fd 可写再写。
       修法：给 main 流一套独立的 `log_set_main_write_hooks()` / `log_main_mark_disarmed()` 与
       `log_main_armed` 状态；`log_stream_flush_async()` 按流选钩子（console 用 `log_arm_hook`、main 用
       `log_main_arm_hook`），`EAGAIN` 时把未写部分 `memmove` 回缓冲并保持 armed；daemon 侧新增
       `log_main_watch()` / `log_main_unwatch()`（`dup()` 一份 fd 注册 `DINIT_EV_WRITE`，drain 干净后摘 watcher，
       否则 rearm），并按上游顺序在 `log_set_write_hooks()` 之后注册。**关机路径保持同步**：
       `log_flush_all()` 与 `close_log()` 先摘 watcher 再 `log_stream_write_now()`，最后一行不能指望下一个事件。
       **验证（第一版，后来被证伪，见 199）**：真机（aarch64）日志指向普通文件时，启动日志在首个 0.25s 内即落盘，退出后关机日志完整追加；
       日志指向 `/dev/full`（每次写都 ENOSPC）时 daemon 存活、被管理的服务正常启动。
       **这两条测试不构成"非阻塞排空"的证明**：`/dev/full` 只是让 `write()` 立刻返回 `ENOSPC`，
       而普通文件根本进不了 `epoll`——`epoll_ctl(EPOLL_CTL_ADD)` 对它返回 `EPERM`，
       `log_main_watch()` 的注册必然失败，于是执行 `log_main_drain(); log_main_mark_disarmed()`，
       又回到同步全量写。也就是说这两条只证明了"不会崩"，没有证明"写由事件循环分片完成"。
       真正的修法与证明见 199。
       附带修掉一处旧注释的误导：`setup_main_log()` 原先注释说"日志文件稍后才打开、之前的消息稍后重放"，
       但代码是直接同步写，与注释描述的上游行为并不一致，现在改为走异步入口。

     - **199. `epoll` 不接受普通文件（`EPERM`），上游靠 dasynq 的"模拟监听"兜住，我们原来直接判失败**（第 55 轮）：
       评审指出 198 的结论不成立：Linux `epoll_ctl(EPOLL_CTL_ADD)` 对普通文件返回 `EPERM`（自写 C 程序实测
       `r=-1 errno=1 (Operation not permitted)`，同一程序对 pipe 返回 0）。因此 `log_main_watch()` 的注册必然失败，
       198 的修法在普通文件上退化成本条要消除的同步全量写——"日志文件非阻塞排空"从未被真正建立。
       **上游的真实做法**（这是关键，此前只查到一半）：`dinit-log.cc:315` 调的是三参数的
       `fd_watcher::add_watch(event_loop, fd, dasynq::OUT_EVENTS)`，而它的实参写死
       `eloop.register_fd(this, fd, flags, enabled, true)`（`dasynq.h:1716`，第 5 个参数就是 `emulate`）。
       `register_fd` 把这个值当 `soft_fail` 传给 `add_fd_watch`（`dasynq.h:816`），`epoll.h:237` 遇 `soft_fail && errno == EPERM`
       时**不抛异常而是返回 false**，于是 `dasynq.h:819-830` 设置 `callback->emulatefd = true`、
       `emulate_enabled = enabled`，并在 enabled 时 `requeue_watcher(callback)`：这个 watcher 从此不靠内核通知，
       由事件循环每轮派发一次，`fd_event` 写一条消息、写不完返回 `REARM` 下轮再写。所以上游对普通文件日志是
       "**模拟监听 + 分片写**"，既不是崩溃，也不是调用方同步写。
       **我们的问题**：`dinit_event_loop_add_fd()` 对任何 `epoll_ctl` 失败都 `fd_entry_remove_at()` + 返回
       `DINIT_WATCHER_INVALID`，daemon 层拿不到描述符只能 `log_main_drain()` 同步写——这一步正是评审说的退化。
       **修法**（`src/core/event-loop.c`）：`struct fd_entry` 增 `emulated` / `emulated_sent`；`add_fd()` 只在
       `errno == EPERM` 时把条目保留并标 `emulated`（其他错误仍按失败返回，不掩盖 `EBADF`/`ENOMEM` 这类真故障）；
       `dinit_event_loop_run()` 在存在活跃 emulated watcher 时把 epoll 超时压到 0，并在 epoll 事件派发之后逐个派发
       它们（传该 watcher 注册时的事件位），回调返回 `REARM` 则下轮再派发、返回 `NONE` 则自摘——与 dasynq 的
       `requeue_watcher` 语义一致，用轮询代替它的队列；`remove_fd()` 与 `add_fd()` 的同 fd 清理路径对 emulated
       条目跳过 `epoll_ctl(EPOLL_CTL_DEL)`。
       **验证**（`tests/unit/event-loop-tests.c`，164 checks）：新增 `case_regular_file_emulated`（普通文件注册必须成功、
       必须标记 emulated、三次迭代各派发一次后自摘）、`case_pipe_not_emulated`（pipe 必须仍是真实 epoll watch，
       防止把 EPERM 分支扩大到所有失败）、`case_log_file_deferred`（**直接证明写不是同步的**：`log_msg_end()` 之后
       `fstat` 文件仍是 0 字节，`dinit_event_loop_run()` 之后才落盘、drain 恰好一次、watcher 自摘）。
       前两条里"注册成功"与"文件在 run 前为 0 字节"是可证伪的：把 `add_fd()` 的 EPERM 分支改回失败，三条断言同时红
       （实测：三条 FAIL 加 watchdog 超时，日志永不落盘）。
       本地 21/21、igr 30/30；真机 aarch64（`build-log`）`event-loop-tests` 同样 164 checks 0 failures、`meson test`
       21/21，14 个错误场景与 Chimera 0.23.0 的 `/usr/bin/dinit-check` 对拍仍 91 行逐字节一致；
       真机日志指向普通文件时 0.5 s 内落盘（90 字节）、服务结束正常退出并追加关机日志。
       **能证明什么、不能证明什么**（第 55 轮评审后按此口径收窄）：
       本机制保证的只有三件事——不在 `log_msg_end()` 的调用路径里排空整个缓冲区、把写交给事件循环、
       靠 `REARM` 分批推进。它**不保证单次 `write()` 不阻塞**：普通文件上 `O_NONBLOCK` 对 `write()` 不生效
       （POSIX 语义），存储设备、文件系统、回写压力仍可能让那一次 `write()` 停顿。换句话说，这一条把
       "整段缓冲的同步写"缩小成"一次系统调用的延迟"，不是把延迟消掉。上游同样如此（它也只能做到这一步），
       所以这不是移植偏差，但也不能表述成"非阻塞"。
       为"长期 `REARM` 会不会拖垮循环"补了两条测试（164 checks）：
       `case_emulated_does_not_starve`（一个永远 `REARM` 的模拟 watcher 存在时，同一轮里 pipe 的可读事件与
       已到期 timer 都必须照常派发一次）、`case_emulated_fair_and_bounded`（两个模拟 watcher 每轮各推进一次、
       进度相等；回调里新增的第三个必须留到下一轮，不得延长本轮；外部 `remove_fd()` 之后不得再回调）。
       同一轮派发数以本轮开始时的活跃数为上限正是为此：`cb` 每次运行都新加一个模拟 watcher 时，不设上限会让
       `run()` 在一轮内无限派发（dasynq 的 `requeue_watcher` 有同样性质，那里表现是 `run()` 不返回）。
       证伪实测：把上限去掉，"不得延长本轮"的三条断言立即全红。
       **仍未验证**（这些不因测试通过就算等价）：
       ① 忙转——模拟 watcher 长期 `REARM` 且无其他事件时，daemon 主循环会以零超时持续空转（100% CPU）。
          上游同样（`run()` 直到队列空才返回），但本移植没有做 CPU 占用的量化，也没有做"长时间不可完成写入"
          的实测（普通文件 `write()` 不会长期 `EAGAIN`，所以现实里很难构造出这个状态，这既是它难被触发的原因，
          也意味着缺少证据）；
       ② 模拟 watcher 与 dasynq 优先级队列的调度差异——dasynq 里它参与 `DISARM`/`REMOVE` 的统一生命周期，
          我们只是"活跃即每轮一次"，优先级、批量上限、与 timer/child 的先后关系都未经与上游并排对拍；
       ③ 描述符在两次派发之间被关闭的路径——`log_main_unwatch()`/`close_log()` 会先摘 watcher 再关 fd，
          但"回调持有一个已关闭描述符"的边界（`write()` 返回 `EBADF` → `log_stream_shutdown()`）只有代码审查，
          没有专门的注入测试。

## 5. 已知未完成项


- ~~musl 动态未验证、igr 未跑~~ **已解决（见 7.6）**：Alpine 3.23.8 容器（aarch64、gcc 15.2.0、
  **动态** musl）上原生构建两侧，`meson test --no-suite long` 21/21、igr 30/30、
  `event-loop-tests` 160 checks 0 failures、14 场景 `dinit-check` 105 行与普通文件日志 8 行
  都与上游逐行一致。此前"本机 musl 结论全部来自 `-static` cross 构建、Chimera 上 igr 未跑"
  这个缺口已经没有了。
- **动态 musl 上的 PID 1 行为仍未验证**：容器里的 dinit 是普通进程，reboot / halt / poweroff /
  soft-reboot / kexec 这几条要真的接管 PID 1 才有意义，Alpine 容器内没有这个语境。
- **`default_auto_restart=on-failure` 未与上游逐条对拍**：选项已验证能编译、能生成正确宏，
  `always`（默认）与 `never` 都做了实跑双向对照（7.7）；`on-failure` 只到"生成正确"为止，
  没有在"退出码是否命中 `failure-conditions`"的各种组合上与上游并排跑过。
- **`tests/qemu/cases/capabilities` 的参考树需要 `DINIT_REF_CAP`**：原来靠
  `tests/qemu/cases/capabilities/ref_bindir` 记录一个绝对路径，那只在我这台机器上成立。现在缺失即 SKIP
  并打印原因，但**这意味着别人跑 QEMU 套件时 capabilities 用例默认被跳过**，要显式给一个带 `libcap`
  参考构建（第 192 条）。
- **`.clang-tidy` 未经机器验证（第 52 轮仍未验证，且新增两条待核对项）**：本机没有 clang-tidy，
  仓内的检查集合是按 Chimera 那份 771 KB 日志反推并逐条写理由的，**没有在本地跑过一遍**。
  第一次在有 clang-tidy 的机器上跑时，除核对"命中数是否落回约 26 条"，还要看第 195 条那三处修改
  是否真的让 `EnumCastOutOfRange` / assignment-in-if / `ArrayBound` 三族归零。
- ~~孤儿（双 fork 子进程）不回收~~ **已修**：`reap_exited_children()` 改用 `waitid(P_ALL)` 循环，
  单元用例 `case_orphan_reap` + 端到端 `tests/orphan-reap-tests.sh` 双向对照通过（第 193 条）。
- ~~clang-tidy 四处结论未定~~ **三处已改、一处按设计接受（第 195 条）**：
  `control.c` 的 `EnumCastOutOfRange`（越界字节先拒绝再转换）、`dinit.c` 的 assignment in if、
  `load-service.c` 的 `ArrayBound`（`find_dollar()` 加 NUL 上界）已修；`dinit-monitor.c:449` 的
  `GenericTaint` **保留不压**——被标"不可信"的就是通知命令本身，压掉它等于关检查或加 `NOLINT`，
  两样都不做。未决的是**要不要给 tidy 也做一个 baseline 门禁**（像 `analyzer-clang-check.sh` 那样，
  把这一条写进 baseline 并注明理由），因为本机没有 clang-tidy，baseline 内容目前无法机器核对，
  拍脑袋写进去就成了"用一个我编的数字当门禁"。
- **真 C23 编译未验证**：本机 gcc 11 不支持 `-std=c23`，实际编译标准是 `c18`（兼容层生效）。
  `c23` 分支需要在 gcc-13+/clang-16+ 上复核；代码层面已按 C23 书写，兼容层受 `DINIT_C23` 保护。
- ~~capabilities 的成功路径未验证~~ **已在 QEMU 里验证**：VM 内 dinit 是 root（带 `CAP_SETPCAP`），
  `capabilities = CAP_NET_BIND_SERVICE` + `run-as` 的服务的 `CapInh` 与 libcap 版参考逐位一致
  （见 3.9 的 `capabilities` 用例）。宿主机上仍是"解析 + 失败阶段 + 错误文案"那一层（3.6）。
- ~~`run-in-cgroup` 未做运行时验证~~ **已在 QEMU 里验证**：initramfs 挂真 cgroup v2，
  服务的 `/proc/self/cgroup` 与 `cgroup.procs` 逐行比对（见 3.9）。
- **系统模式（PID 1）**：namespace 层 12 个用例（3.8）+ QEMU 层 19 个用例（3.9、3.11）已覆盖
  `dinitctl shutdown`→`-h`、SIGINT→`-r`、SIGQUIT、SIGTERM→`-h`、boot 失败无 tty 的 `Halting.`、
  菜单 `r`/`e`/`s`/`p`/非法键、`--auto-recovery`、真实 `/dev/console` 抢占、真实
  `reboot()`/`poweroff()`/`halt()` 系统调用、真实 `exec /usr/sbin/shutdown`、utmp 记录写入。
  仍未验证：`shutdown` 程序**内部**的关机脚本（那是系统自己的 `/sbin/swapoff` 等）。
  `kexec`、`USE_INITGROUPS`、`run-in-cgroup`、`capabilities` 现均已覆盖（3.9 的三个新用例）。
- ~~`dinit-check --online`（`-n`/`-p`）未实现~~ **已实现并比对**：协议协商、目录查询、远程环境、
  错误文案全部纳入 `tests/check-online-tests.sh`（见 3.10、第 56～60 条）。
- ~~`cptests/fuzz.cc` 未移植~~ **已移植为 corpus 回放**（第 61 条）。libFuzzer 本身需要 clang，
  本机只有 gcc，所以用固定种子的确定性输入集代替，并跑在 ASan/UBSan 构建下。
- **ASan 下的测试侧泄漏未清理**（数字为第 47 轮实测，旧值已过期）：proctests 22,496 B/593、
  load-tests 3,084 B/137、cptests 25,464 B/242、state-tests 59,394 B/519，均为测试未销毁对象，
  无内存错误、无非法访问；`envtests` 干净。
- **OOM 注入：809 个分配点全部通过，已知不一致为 0**（第 129~142 条）。上一轮记为"消费者链接
  单向残留"的 29 个点，实际是描述解析/读取链路上四处静默吞掉分配失败的地方，已全部修掉；
  `KNOWN_INCONSISTENT_MAX` 归零，任何新出现的不一致都会立刻让 `oom-tests` 变红。
  覆盖范围本轮再扩两处：`proctests --oom`（第 146 条）扫"记录建好之后的 start/stop/exec/restart"
  与 `separate_args()` 的 argv 构造；描述里加了 `env-file`（第 149 条），注入点 611 → 809。
  仍未覆盖：控制协议的在线 reload（`cptests` 的 load/reload/unload 是逐字节协议测试，没有注入器）、
  真实 `fork`+`exec` 的子进程侧（假 fork 之下 `base_process_service_start_ps_process` 的子进程分支
  一行都不执行）、以及多层 `prepared-by` + 硬依赖 + secondary restart 的组合。
- ~~`service_record_stopped()` 里的生命周期副作用还没拆开~~ **已拆为五步 + 三个契约用例**
  （第 143、144 条）。
- ~~`enable/disable` 不跟 `@include`、不展开变量~~ **已实现加载器级解析**（第 109 条）：描述文件由
  真加载器读，`@include`、`$VAR`（在线时按守护进程环境展开）、`@meta enable-via` 都生效。
- ~~在线 enable/disable 按本地 `-d` 找描述文件~~ **已改为问守护进程**（第 125 条）：
  `QUERYSERVICEDSCDIR` 拿目录再拼 base 名，`dinitctl -d` 与守护进程 `-d` 不一致时不再改错树。
- **`service_record_stopped()` 的 `stop` 窗口内状态只能靠代码内断言**：`restart_after_stop()` 的
  重启是排队的，外部采样永远看到 `SS_STOPPED`，`test_stopped_prepared_by_restart` 只能断言
  "prepared-by 依赖被重启了两次"，无法断言"重启前那一瞬的状态"。真事件循环下的时序仍需 `proctests`。
- **未检查分配结果的剩余部分**：12 处 `load_first_error = strdup(...)` 只丢诊断文本（加载本来就失败），
  不改；工具侧已改为报错退出（第 149 条）。若将来 `dinit-check` 需要"尽量出报告"，这些就要改成
  "带 OOM 标记的可用报告"。
- ~~索引分配失败时环境仍会"降级"而不是报错~~ **已改为"构建失败"（第 169 条，设计变更）**：
  第 21~24 轮的口径是"索引没了但列表还在，子进程照样能起"，理由是打通错误通道要改六个调用方。
  第 25 轮证明这个降级**本身就是语义缺陷**：undefine 的删除步骤依赖索引，索引缺失时"查不到 =
  不用删"，明确要求剔除的变量反而被交给子进程。所以现在 `env_map_t` 带 `failed` 标志，
  任何构建失败都**整个环境构造失败**、列表清空，八个调用方全部显式处理。
  代价是"内存耗尽时服务加载直接失败"（上游抛 `service_load_exc` 也是失败，方向一致）。
- **`log_msg_part()` 仍不防 `NULL`**：本轮只给 `log_msg_end()` 加了 `NULL` 容忍（它有四个调用点
  真的传 `nullptr`）。`log_msg_part()` 同样直接 `strlen(msg)`，但当前没有任何调用点传 `NULL`，
  保持最小改动面；将来若新增 `log_msg_part(NULL)` 用法，需要同样处理。
- **`environment_get()` 在生产代码里没有调用方**：只有 `envtests` 用。它被修成"调用方拥有"的
  语义，是为了与上游 `environment::get()`（返回 `std::string` by value）对齐；如果后续确认没有
  使用者，应当删除而不是继续维护。
- **`env_map` 的 ASan 覆盖只到 `envtests` 层面**：第 161 条修掉的"每次插入漏一个名字"是靠
  `envtests` 在 ASan 下的泄漏报告发现的。`load-tests` / `cptests` 有既知测试侧泄漏，会掩盖同类的
  小泄漏（本轮的 110 字节就是在既有报告里没被区分出来）。
- **协议 v7 的 enable/disable 没有 OOM 注入**：`cptest_enable_v7`（第 154 条）只覆盖正常布局与
  `dep_exists` / `did_remove` 语义；v7 分支在 `queue_packet_copy()` 失败时走 `oom_close`，那条路径
  仍只有代码可读、没有注入器（`cptests` 的层是逐字节协议测试，注入分配失败还要重跑整个连接状态机）。
- **`@include` 失败的两侧覆盖是"打开失败"，不是"权限失败"**：`case_include_failure` 用不存在的文件
  （ENOENT）与一个目录（EISDIR）触发；真正的 `EACCES`（文件在、读权限不足）没有单独构造——本机以
  非 root 跑测试，构造不可读文件需要 `chmod 000`，而 `chmod 000` 在容器里对 root 无效。逻辑上两者
  走同一个 `fds.file_fd < 0` / `dio_istream_init_fd` 失败分支，但这属于"同一条代码路径、不同 errno"，
  记下来免得当成已覆盖。
- ~~两个互不依赖的服务在 shutdown 时的停止顺序~~ **已确认无差异**：此前记录的 `p1` → `boot`
  是在 `p1` 依赖 `boot` 的场景下观察到的（依赖决定顺序），把它推广到"平级服务"是误判。
  平级场景下两侧都是按记录顺序停（`boot` → `p1`），三轮重复一致；该场景现已固定在
  `console-tests.sh` 的 `logfile` 用例里。
- **进程"启动完成前就退出"的时序**：`/bin/true` 这类瞬时退出实测与上游一致（含 restart
  过快被拦下的重复日志行）；readiness 未通知即退出的场景也已对齐（见第 49 条）。
- ~~`--console` 交互菜单~~ **已实现并比对**：`tests/pid1-tests.sh` 用 pty 驱动
  `r`/`e`/`s`/`p`/非法键与 `--auto-recovery` 各路径，逐字节比对（见 3.8）。
- ~~`dinit-monitor` 输出格式~~ **已重写并比对**：CLI 文本、退出码、服务事件、环境事件、
  `-i`/`-e`/`--str-*`/`%n %s %v` 全部纳入 `tests/monitor-tests.sh`（见 3.7）。
- `pass-cs-fd` 已实现（socket-activation 标志位）。
- **架构债**：`service_set_t` 里 `const void *vtable` 与 `load_fn`/`reload_fn`/`set_type_fn`
  并存（上游是四个虚函数，这里是四个函数指针，语义一一对应）；
  `dinit-check` 仍靠 `dinit-check-stubs.c` 链接 daemon 符号，但行解析已经复用
  `process_service_file`（`load_service_for_check_res()`），不再有两套解析器。

### 3.11 长跑与竞态（fd / 内存 / cgroup 残留）

只跑一次 start/stop 看不出泄漏，所以固化成 `tests/longrun-tests.sh`（宿主机用户模式）
和三个 QEMU 用例。判据是"采样趋势"，不是单次读数：起止各采一次 fd 数与 `VmRSS`，
fd 增长 ≤2、RSS 增长 ≤4 MB 视为通过；PID 1 模式下的收尾采样取 5 次的最小值，避免
读到 fork 进行中的瞬时 fd。

宿主机（glibc，`meson test -C meson-glibc --no-suite long longrun-tests`，4 个场景全过）：

| 场景 | 规模 | fd | RSS |
| --- | --- | --- | --- |
| `startstop` | `start p1; stop p1` × 500 | 8 → 8 | 1920 → 1920 kB |
| `restart` | `restart = on-failure` 秒退服务，60 s | 8 → 8（401 次重启） | 1920 → 1920 kB |
| `cancel` | 启动中取消 × 500 + 重启中 stop/start × 50 | 8 → 8 | 1920 → 2048 kB（一次性 +128 kB 后不再变） |
| `readiness` | `pipefd:3` / `pipevar:RDYFD` 与上游并排 | — | 两侧状态行逐字一致 |

musl 静态二进制同一套用例（`meson test -C meson-musl`，98 s）：fd 7 → 7，
RSS 128 → 256 kB（musl 分配器首次上探后稳定），重启 403 次。

QEMU / 真 PID 1（新增 3 个用例，与上游并排 diff）：

| 用例 | 内容 | 结果 |
| --- | --- | --- |
| `churn-fds` | 200 次 start/stop 后看 daemon 自身 fd 与 RSS | 两侧均不增长；常驻 fd 现已逐项一致（第二个 `timerfd` 已补，见第 69 条） |
| `restart-churn` | 秒退服务连续自动重启 20 s（后台 start，前台 start 会一直等） | 重启数 ≥100，fd / RSS 均不增长，两侧一致 |
| `cgroup-leak` | `run-in-cgroup` 服务反复起停 100 次 | 组目录仍在、`cgroup.procs` 为空、fd / RSS 不增长，两侧一致 |

`longrun-tests.sh` 已注册为 meson test（`suite: 'long'`，默认跳过：
`meson test -C build --no-suite long`）。QEMU 用例支持在用例目录放 `dinit-args`
（如 `--quiet`），通过内核命令行透传给 `/init` 再传给 dinit，否则几百次起停会把
串口 transcript 刷到 800 KB 以上。

## 6. 复跑验证

> 第 40 轮后的当前状态（glibc，本机 `b1` 构建目录）：`meson test --no-suite long -j 4` → **23 项，
> 22 过 1 跳过**（跳过的是需要 qemu 的 `qemu-pid1-tests`）。单测检查点数：`load-tests` 353、
> `state-tests` 670、`proctests` **1217**、`cptests` 1224、`event-loop-tests` **120**、`envtests` 22、
> `system-timer-tests` 116、`oom-tests` **763** 个注入点（另有 `case_add_service_oom()` /
> `case_record_config_oom()` / `case_reload_type_change()` 不在主扫描内）、
> `oom-proctests` 两段扫描（0 / 1 个分配点）、`env-oom-tests` **224 个注入点 / 375 checks**。
> 第 27 轮另在 `oom-tests` 里加了两段独立扫描：`error-class` **176 个注入点**（无依赖服务的加载失败
> 必须归类为描述错误）和 `absorb` **103 个注入点**（卸载/重载占位记录后不得留下悬垂的
> `log_consumer`），两者的注入点各自 fork，不与主扫描的 763 混算。
> `bstrict`（`-Dwerror=true`）15 项全过。C2y 相关的三处构建问题（`dinitctl` 缺 `cap_dep`、
> `File.full_path()` 与最低 Meson 版本不符、clang 的 `-Wunused-but-set-global` /
> `-Wdeprecated-octal-literals`）已在源码层修掉，见第 172 条；同一台 aarch64 机器随后暴露的
> `environ@@GLIBC_2.17` 链接失败（`bp_sys` 里 `&environ` 的静态绝对重定位）与另外两处 clang
> 警告见第 173 条。
> 第 29 轮（第 174 条）修了 `bp_fcntl`/`bp_open` 丢第三个参数（`FD_CLOEXEC` 实际从未生效）、
> `shutdown.c` 与 `dinit.c` 的 timer 注册失败处理、`-Dstatic_link` 下的静态 libcap 探测、
> 以及 `dinitctl.c` 四个未使用的 `static inline`；`proctests` 因此从 1136 增到 1151，
> 新增手工端到端脚本 `tests/cloexec-check.sh`（daemon 侧 socket fd 的 `FD_CLOEXEC` 实测：
> 修复前 1 个无 CLOEXEC，修复后 0 个）。另按 `compile_commands.json` 对 23 个 `src/**.c`
> 跑了 GCC `-fanalyzer`——**那条结论当时是错的**（用了 `-fsyntax-only`，analysis pass 没运行），
> 第 30 轮（第 175 条）用真实编译重跑，修掉 6 处 `null-dereference` 源头，剩 2 条已裁定误报，
> 并把 `-fanalyzer` 做成 `-Danalyzer=true` 选项（`-Dwerror=true` 下也能构建成功）。
> clang static analyzer 需在有 clang 的机器上补跑。
> 第 25 轮 `env-oom-tests` 的注入点从 232 降到 224：删掉了"undefine 事后删除 + 每次删除重建索引"
> 那段代码，可失败的分配点本身就少了；断言从"304 checks"增到"375 checks"（新增 undefine 泄漏
> 断言与 `probe_build_direct()`）。
> 注入点数从第 20 轮的 809 降到 763，不是覆盖面缩小：`env_map_table_insert()` 不再为每个变量多做一次
> `strdup()`（第 161 条），每个服务描述少一个可失败的分配点。
> 第 36 轮：`scan-build` 全量从 16 类降到 **8 类**（13 份报告），其中 7 类是同一批"资源 + 多出口"
> 缺陷的余尾，按资源一次修完（`control_socket_str` 整体消除、`sd_dir` 块末、`name` 用完即释、
> `sdf_path` 四出口、`dinit-monitor` 4 处协议错误改 `goto finished`），只剩
> `env/dinit-env.c:144` 一条基线。见第 181 条。
> 注意：`console-` / `monitor-` / `env-file-` / `dinitctl-enable-` 四个脚本测试共用
> `tests/*-out` 目录，**必须 `-j 4` 或更低**跑；默认并发下它们会互相踩到 300 s 超时
> （不是产品问题，单独跑都是秒级）。

```bash
# 1) 上游参考（只需一次；capabilities 对照版另建一份）
cd ref/dinit-master && ./configure && make
cp -r ref/dinit-master ref/dinit-cap && cd ref/dinit-cap && \
  ./configure --enable-capabilities \
      CPPFLAGS_LIBCAP="-I<libcap-sysroot>/usr/include" \
      LDFLAGS_LIBCAP="-L<libcap-sysroot>/usr/lib/x86_64-linux-gnu -lcap -Wl,-rpath,<...>" && make

# 2) 本移植：三套变体一次出 + 跑测试
cd dinit-c23 && ./scripts/build-meson.sh

# 3) 六套单测（每套 1,938 项断言），对每个构建目录各跑一遍
meson test -C meson-glibc --exclude qemu-pid1-tests
PATH=/path/to/musl/bin:$PATH meson test -C meson-musl --exclude qemu-pid1-tests

# 4) 上游官方集成测试（27 个含 sd 的用例）
DINIT_BINDIR=$PWD/dinit-c23/build/glibc bash run-igr.sh
DINIT_BINDIR=$PWD/dinit-c23/build/musl bash run-igr.sh

# 5) 差分回归（40 个用例 × 三组配对）
cd dinit-c23
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/build/glibc \
  bash -c 'for s in run.sh run2.sh run3.sh run4.sh; do bash tests/$s; done'
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/build/musl  …   # 同上
DINIT_REF=$PWD/build/glibc DINIT_NEW=$PWD/build/musl …  # 同上

# 6) 控制台输出对比（4 个场景，逐字节，含 -l 日志文件）
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-glibc bash tests/console-tests.sh
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-musl bash tests/console-tests.sh

# 7) dinit-monitor 差分（20 个用例：CLI 11 + 事件 9）
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-glibc bash tests/monitor-tests.sh

# 8) 系统模式 / PID 1 / 交互菜单（12 个用例，含 pty 驱动）
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-glibc bash tests/pid1-tests.sh -v

# 9) dinit-check（CLI 4 + 语法 2 + 离线 7 + --online 7 = 20 个用例；每侧自己起 daemon）
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-glibc bash tests/check-online-tests.sh

# 9b) 一次性跑完 6/7/8/9 里能自动注册的部分（需先配置 reference_bindir）
meson configure meson-glibc -Dreference_bindir=<upstream>/src
meson test -C meson-glibc            # 10 个 target：6 套单测 + console + check + monitor + qemu

# 10) capabilities 变体
meson setup meson-cap -Dcapabilities=enabled -Dcap_root=<libcap-sysroot>
meson compile -C meson-cap && meson test -C meson-cap
DINIT_BINDIR=$PWD/meson-cap bash ../run-igr.sh

# 11) 真实内核上的 PID 1（QEMU，不需要 root）
bash tests/qemu/setup-qemu.sh                     # 一次性：拉 qemu 6.2 + 内核 + busybox
bash tests/qemu-pid1-tests.sh                     # musl 静态构建，19 个用例（utmp/capabilities 自动跳过）
DINIT_NEW=$PWD/meson-glibc bash tests/qemu-pid1-tests.sh   # glibc 构建，含 utmp
DINIT_NEW=$PWD/meson-cap   bash tests/qemu-pid1-tests.sh capabilities  # 需 libcap 参考构建
meson test -C meson-glibc qemu-pid1-tests         # 或走 meson（已注册）
```

本轮（`+=` / `rlimit` / `initgroups` 修正后）的实测数字：

| 套件 | 结果 |
| --- | --- |
| Meson glibc（除 qemu） | 9/9 |
| Meson musl（除 qemu） | 9/9 |
| Meson capabilities | 6/6 |
| 差分（run/run2/run3/run4） | 15+13+10+2 = 40/40 |
| 上游 igr 集成套件 | 27/27 |
| console | 4/4 |
| dinit-monitor | 20/20 |
| dinit-check | 20/20 |
| PID 1（namespace） | 12/12 |
| QEMU glibc | 19/19（含 capabilities 另跑 1/1） |
| QEMU musl | 12 PASS + 2 SKIP（utmp 需 glibc、capabilities 需 libcap 构建） |

差分失败的现场在 `tests/run*/<case>.diff`，两侧完整输出为 `<case>-{ref,new}.out`，
daemon stderr 为 `<case>-{ref,new}.log`（ASan 报告也在这里）；console 对比在
`tests/console-out/<case>/{ref,new}.norm`，monitor 在 `tests/monitor-out/<case>/{ref,new}/`，
PID 1 在 `tests/pid1-out/<case>/{ref,new}.{out,norm,calls}`，dinit-check 在
`tests/check-out/{cli,online}-<case>.{ref,new}.{out,err}`，QEMU 在
`tests/.qemu-work/run.*/<case>.{ref,new}.raw`（失败时保留，`.raw` 是未归一化的串口原文）。

## 7. musl 支持

### 7.1 结论

不需要改一行逻辑代码就能在 musl 上构建——**改动只有两处构建层面的准备**，加一个 warning 修复：

- `meson-musl.ini`：`[binaries] c = 'musl-gcc'`，`[built-in options]` 给 `c_args`/`c_link_args`
  加 `-static`（连 Meson 的 sanity check 一起静态，否则会以 ENOENT 失败）。
- `scripts/build-musl.sh`：探测编译器（Alpine 上直接用 `gcc`，glibc 主机上用 `musl-gcc`），
  并在 musl 找不到内核 UAPI 头（musl-gcc 的 specs 带 `-nostdinc`，把 `/usr/include` 整个挡掉）
  时，把 `/usr/include/linux`、`asm`、`asm-generic` 软链进 musl sysroot。
- `dinit-utmp.h` 里两处 `strncpy(dst, src, sizeof(dst))` 换成 `memcpy + strnlen`，
  消掉 `-Wstringop-truncation`（glibc 下不报、musl 下会报，因为两个 libc 的 `utmpx`
  结构体字段长度不同影响了编译器的可见范围判断）。

产物：

| 二进制 | glibc 动态 | musl 静态 |
|--------|-----------|-----------|
| `dinit` | 241,056 | 289,872 |
| `dinit-check` | 214,432 | 262,904 |
| `dinitctl` | 108,608 | 157,800 |
| `dinit-monitor` | 54,032 | 97,032 |
| `shutdown` | 46,544 | 86,608 |

`file dinit` → `ELF 64-bit LSB executable, x86-64, statically linked`；`ldd dinit` → `not a dynamic executable`。
静态 + musl 是 init 的常规选择：`/usr` 还没挂载时也能跑，且不存在 libc 版本耦合。

### 7.2 验证结果（musl 静态二进制）

| 套件 | 结果 |
|------|------|
| 上游 igr-tests | **27 / 27 PASS** |
| 六套单测 | **1,938 项断言全绿** |
| 差分：musl vs 上游 C++ | **40 / 40 PASS** |
| 差分：musl vs glibc 移植 | **40 / 40 PASS** |
| 差分：glibc 移植 vs 上游 C++ | **40 / 40 PASS** |
| 控制台输出 vs 上游 | **3 / 3 PASS** |

即"两个 libc × 上游"三角全部逐字节一致，说明行为不依赖 libc 实现。

> 表里的 igr 是 27 项，那是当时上游 igr 套件的规模；上游后来加到 30 项，7.6 的
> musl/aarch64 轮次跑的就是 30 项。数字不同是套件变了，不是结果变了。

### 7.3 glibc 专有接口排查

用符号扫描确认没有隐含依赖（这些在 musl 下会直接链接失败）：

`__progname`、`canonicalize_file_name`、`execvpe`、`fopencookie`、`mallinfo`、`backtrace`、
`strfry`、`__libc_*`、`sigabbrev_np`、`sigdescr_np`、printf 的 `%m`、GNU 版 `strerror_r`
——**全部为 0 处**。用到的都是 POSIX + `<linux/*>` UAPI。

### 7.4 musl 与 glibc 仍然不同的地方（不是移植缺陷）

- **无 NSS**：musl 的 `getpwnam`/`getpwuid` 只读 `/etc/passwd`（+ `/etc/group`），不查
  LDAP/NIS/SSSD。`run-as = <user>`、`export-passwd-vars` 在"用户来自集中目录服务"的机器上
  会找不到用户。glibc 版没有这个限制。
- **utmpx 落在 `/var/run/utmp`**：musl 只支持传统 utmp 文件；glibc 的 `utmpx` 在部分发行版
  走 `wtmpdb`。系统模式下 `inittab-id`/`inittab-line` 的落地位置因此取决于 libc。
- **无 AddressSanitizer**：musl 不支持 ASan，内存检查只能在 glibc 构建上做（本项目的 ASan
  报告全部来自 glibc 构建）。
- **malloc 更省**：musl 的分配器没有 glibc 的 per-thread arena，单线程 daemon 的实际常驻内存更低。

### 7.5 构建前提

- Alpine：`apk add build-base meson ninja` 后
  `meson setup bm --cross-file meson-musl.ini && meson compile -C bm`（本机 libc 即 musl）。
- Debian/Ubuntu（glibc 主机）：安装 `musl-tools`（提供 `musl-gcc`），或自行编译
  `musl --disable-shared` 后把 `bin/musl-gcc` 加入 PATH。需要 `linux-libc-dev` 提供内核头；
  `scripts/build-musl.sh` 会在找不到时自动软链。
- 交叉编译到其它架构：把 `meson-musl.ini` 的 `[binaries] c` 换成 `<triple>-gcc`、
  `[host_machine]` 改成目标三元组，不需要改 `meson.build`。
- Meson 下对应 `PATH=/path/to/musl/bin:$PATH meson setup bm --cross-file meson-musl.ini`
  （cross file 里已把 `-static` 加进 `c_args`/`c_link_args`，sanity check 同样静态）；
  交叉到其它架构时把 `[binaries] c` 换成 `<triple>-gcc`、`[host_machine]` 改成目标三元组即可。

### 7.6 aarch64 原生 musl 上的验证（Alpine 容器，2026-12-24）

7.1–7.5 用的是 x86_64 + `musl-gcc` + **静态**交叉：产物"能跑"，但没有在真正的 musl 运行时
（musl 动态加载器、Alpine 的 `/etc`、busybox 用户空间）里作为守护进程跑过，也没有在
非 x86_64 上构建过。这一轮在手机上用 Alpine Linux 3.23.8 容器（aarch64、gcc 15.2.0、
动态链接 musl）从零构建两侧，并跑完整门禁。

| 项 | 结果 |
|------|------|
| 上游 C++ 在 musl 上构建 | 成功；`--version` 报 cgroups / capabilities / io-priority / oom-score-adjust 全开 |
| 移植侧在 musl 上构建 | 294 个编译/链接目标，0 错误 |
| `meson test --no-suite long` | **21 / 21** |
| igr（上游自带套件，现 30 项） | **30 / 30**；同一主机上上游自己的 dinit 也是 **30 / 30**，说明套件在该环境本身站得住 |
| `event-loop-tests` | **160 checks，0 failures**，1 条 SKIP（原因见下） |
| 14 个场景跑两版 `dinit-check`（上游 musl vs 移植 musl） | **105 行 IDENTICAL** |
| 普通文件日志实跑，两版日志对照 | **8 行 IDENTICAL**，含两次自动重启 |

两条属于环境、不属于实现：

- **`event-loop-tests` 差 4 项**。"fd 号超过 65535 的 watcher 仍能收到事件"需要
  `RLIMIT_NOFILE` 抬到 70016 以上，而 Android 的硬限是 **32768**（x86_64 开发机是 1048576，
  所以那边是 164 checks）。硬限低于 65536 时，高位 fd 在该主机上**物理上不存在**，
  这条用例无法执行。测试已改成：fd-0 用例独立出来（它不需要高位号，覆盖的是 tag 值恰好为 0
  被当成墓碑吞掉的历史缺陷），高位用例 SKIP 并在消息里写出硬限；
  tag 编码本身由 `case_tag_roundtrip()` 用纯函数覆盖（65536 / 70000 / 524288 等）。
  所以这里是"160 checks 加一条写明原因的 SKIP"，不是"少 8 项而不提"。
- **cgroup 警告**：`dinit: In multiple cgroups, cannot determine cgroup root path`。
  上游在同一容器里输出同样一行，是 Android 多 cgroup 挂载的特征。

另修了测试代码自身两处毛病，都不是实现问题：

- `raise_nofile()` 在硬限低于请求值时直接 `return -1` 而**没有碰 errno**，调用方于是打印出
  当时恰好躺在 errno 里的值；musl 上读出 "No error information"，等于什么都没说明。
  现在该分支显式置 `EPERM`，与内核对这个请求的回答一致。
- fd-0 用例原本挂在 `case_high_fd()` 内部，硬限不足时跟高位用例一起被跳过，等于用一个环境
  限制顺手掩盖了一条独立的、本可执行的断言。

### 7.7 这一轮抓到的真差异：默认 auto-restart 与上游不等价

**musl 只是把问题照出来的那面镜子，这条差异与 libc 无关，glibc 构建上一样错。**

`daemon_settings_init()` 里写着 `s->auto_restart = ARM_NEVER;`。上游同位置取的是
`auto_restart_mode::DEFAULT_AUTO_RESTART`（`src/includes/load-service.h:1657`），
而这个宏来自 `build/tools/mconfig-gen.cc`，configure 的默认值是 **`ALWAYS`**
（`configure:520` 的 `: "${DEFAULT_AUTO_RESTART:="ALWAYS"}"`）。

后果很具体：**任何没有写 `restart =` 的服务描述，在移植版里只运行一次，在上游里会无限重启。**
这是行为差异，不是简化。

为什么之前没被发现：

- `dinit-check` 对拍是**静态**检查，不运行任何服务，默认值不参与输出；
- igr 的 30 个场景都显式写了启动/停止条件，正好绕开"省略 `restart =`"这条路径；
- 前面几轮的实跑场景同样是显式配置的。

这一轮把"不带 `restart =` 的 `type = process` 服务"放进普通文件日志的实跑对照，差异立刻显形：
上游日志 8 行（`svc` 起了 2 次、停了 3 次），移植版 4 行（只跑一次）。

**修法**：默认值改回构建期常量，而不是源码里写死。

- `meson_options.txt` 新增 `default_auto_restart`（combo：`always` / `never` / `on-failure`，
  默认 `always`），`meson.build` 把它映射成与 `auto_restart_mode_t` 对齐的数字写进
  `dinit-paths.h`（该头被强制 include 到每个翻译单元，因此先于 `src/mconfig.h` 生效）；
- `load-service.c` 用 `(auto_restart_mode_t)DEFAULT_AUTO_RESTART` 赋值，并加 `_Static_assert`
  把这个数字钉在枚举上，防止两边漂移；
- `src/mconfig.h` 提供同名 `#ifndef` 兜底，只对绕过 Meson 的构建生效。

**证伪**（不是"改完看它过了就宣布等价"）：

| 构建 | 同一场景的日志 | 与上游对比 |
|------|----------------|------------|
| 默认（`always`） | 8 行，`svc` 自动重启 2 次 | **IDENTICAL** |
| `-Ddefault_auto_restart=never` | 4 行，`svc` 只跑一次 | 差 5 行，**与修复前逐行相同** |

即：改动确实是这个选项驱动的，而不是别的什么顺手修好了；同时 `never` 能精确复现旧行为，
说明修复没有顺手改变别的路径。`on-failure` 只验证了能编译、能生成正确宏，**没有**在实跑里
与上游的 `on-failure` 语义逐条对拍——列在未完成项里。

同一轮把这两个提交同步到 aarch64 **glibc** 真机（debian 容器，`RLIMIT_NOFILE` 硬限同样是
32768）：`meson test --no-suite long` **21 / 21**、`event-loop-tests` **160 checks 0 failures**，
SKIP 消息与 Alpine 上一字不差。所以 160 这个数**不随 libc 变，只随硬限变**——x86_64 开发机硬限
1048576 时才凑满 164。这一点值得记住：把 164 当成固定口径去比"谁少测了"，会读出一个
根本不存在的问题。

### 7.8 构建期默认值全量审计

7.7 那条差异说明它不是孤例，而是一类：上游把一批行为值放在 `configure` → `mconfig-gen.cc`
→ `mconfig.h` 这条编译期链上，移植时很容易被改写成源码里一个看着合理的字面量。所以把
`build/tools/mconfig-gen.cc` 会生成的东西全部列出来，逐条核对。

方法有三层，缺一层都不可靠：

1. 读 `mconfig-gen.cc` 得到**清单**（14 项）；
2. 读两侧**实际生成的配置头**（上游 `build/includes/mconfig.h`、移植侧 `build-oom/dinit-paths.h`），
   比对的是最终生效值，而不是源码里看起来写了什么；
3. 对每个宏追一遍**源码使用点**，确认没有第二处把默认值硬写回去。

| 项 | 上游 | 移植侧（修前） | 结论 |
|---|---|---|---|
| `BINDIR` | `/usr/bin`（`PREFIX=/usr`） | `/usr/local/bin`（Meson 默认 prefix） | **不等价**，已把 `prefix=/usr` 设为项目默认 |
| `SBINDIR` | `/usr/sbin` | `/usr/local/sbin` | 同上（dinit 按绝对路径 exec shutdown，这条会真的指错地方） |
| `SYSCONTROLSOCKET` | `/run/dinitctl`（Linux）| `/run/dinitctl`，但写死在 `mconfig.h`，无配置入口 | 值等价、**入口缺失**，已补 `-Dsyscontrolsocket=` |
| `SHUTDOWN_PREFIX` | 空 | 空，无入口 | 值等价、入口缺失，已补 |
| `DEFAULT_AUTO_RESTART` | 编译期，默认 `ALWAYS` | 源码里写死 `ARM_NEVER` | **不等价**，见 7.7 |
| `DEFAULT_START_TIMEOUT` | 60，可配 | 60，无入口 | 值等价、入口缺失，已补 |
| `DEFAULT_STOP_TIMEOUT` | 10，可配 | 10，无入口 | 值等价、入口缺失，已补 |
| `USE_UTMPX` | 未定义时由 `dinit-utmp.h` 决定：Linux/FreeBSD/DragonFly → 1，其它 → 0；Linux 上再按 `_PATH_UTMPX` / `_PATH_WTMPX` 复查（musl 无 → 0）| `#define USE_UTMPX 1` 恒定 | **部分不等价**：glibc 上正确，musl 上错（移植侧重启、上游关闭）。已改为三态 `auto/on/off` |
| `USE_INITGROUPS` | 缺省 1 | 1 | 等价 |
| `SUPPORT_CGROUPS` | Linux 1 / 其它 0 | 恒 `true` | Linux 等价；非 Linux 不等价（未改） |
| `SUPPORT_CAPABILITIES` | `AUTO`，探测 libcap | `feature 'auto'`，同样探测 | 等价（两侧在同一容器里都得出 1、在无 libcap 的机器上都得出 0）|
| `SUPPORT_IOPRIO` | `AUTO`，探测 `linux/ioprio.h` | 恒 `true` | Linux 等价；非 Linux 不等价（未改） |
| `SUPPORT_OOM_ADJ` | Linux 1 / 其它 0 | 恒 `true` | 同 cgroups |
| `DINIT_VERSION` | `0.23.1pre` | `0.23.1pre` | 等价 |
| `BUILD_SHUTDOWN` | Linux `yes` / 其它 `no` | 恒构建 `shutdown` | Linux 等价；非 Linux 不等价（未改）|

**这次审计自己纠了一次错，过程比结论更值得写下来。**

第一版把 `USE_UTMPX` 判成"上游默认关"：依据是 `mconfig.h` 里确实没有这个定义，`configure`
里也只有命令行开关。据此把移植侧改成关之后，两侧 `--version` 反而分叉了——上游仍然打印 `utmp`。
追下去才发现判断不在 `mconfig.h`，而在 `src/includes/dinit-utmp.h:14`：
`#ifndef USE_UTMPX` 时按平台给 1，Linux 上再用 `CHECK_UTMP_PATH` 拿 `_PATH_UTMPX` /
`_PATH_WTMPX` 复查，musl 正是被这一步关掉的。

教训很具体：**"生成头里没有"不等于"关"，要一直追到使用点的兜底定义**——那个兜底在头文件里，
而头文件不在 `mconfig-gen` 的清单上。

第三方核对还把判据的边界钉住了：`_PATH_UTMPX` 在 glibc 里被 `__USE_GNU` 包着，不带
`-D_GNU_SOURCE` 就看不见；musl 加不加都没有。所以 Meson 那个探针必须带 `-D_GNU_SOURCE`，
否则会把 glibc 误判成 stub——这个坑第一次就踩了，第一版探针漏了参数，本地 `--version` 当场
丢了 `utmp`。

另外核对了一条 7.7 顺带怀疑的地方，结论是**它不是债**：`src/service/service.c:332` 里
`svc->auto_restart = ARM_NEVER;` 看着像同一类问题，但上游 `service_record` 的构造函数写的就是
`auto_restart(auto_restart_mode::NEVER)`（`src/includes/service.h:505`），随后同样由
`load_service` 末尾覆盖。两侧一致，不改。这条值得留在报告里，因为"看出一个疑点"和"它确实是债"
之间差一次核对。

**修完的验证**：

| 环境 | 移植侧 `--version` 的 feature 列表 | 上游 | 结论 |
|---|---|---|---|
| x86_64 glibc | `cgroups utmp supplemental-groups io-priority oom-score-adjust` | 同 | 逐字一致 |
| aarch64 musl（Alpine，容器内装有 libcap）| `cgroups supplemental-groups capabilities io-priority oom-score-adjust` | 同 | 逐字一致 |

这张表是这轮审计最直接的验收：同一份源码在两种 libc 上各自动作出与上游相同的判断，包括
"musl 上 utmp 该关"这种不由任何人手工指定的行为。

- `meson test --no-suite long`：glibc **21 / 21**、musl **21 / 21**；musl 上另有
  `event-loop-tests` 160 checks 0 failures、igr **30 / 30**；
- `inittab-id` / `inittab-line` 在无 utmp 的一侧被静默忽略：两侧都报 `No problems found`，`rc=0`；
- 四个新入口实测生效：`-Ddefault_start_timeout=7 -Ddefault_stop_timeout=3
  -Dsyscontrolsocket=/tmp/t.sock -Dshutdown_prefix=/usr/lib/dinit/ -Ddefault_auto_restart=on-failure`
  生成的 `dinit-paths.h` 逐项对上，`on-failure` 正确落到 `2`。

**原先记为"未覆盖"的这一项，现在是范围外**：`SUPPORT_CGROUPS` / `SUPPORT_IOPRIO` /
`SUPPORT_OOM_ADJ` / `BUILD_SHUTDOWN` 在**非 Linux** 平台上的默认值（上游一律给 0 / `no`）。
它不再属于"没测"，而属于"不支持"，见 7.9。把没测留在"应该没问题"里是债；明确拒绝不是。

### 7.9 支持面收敛：Linux-only 从约定变成构建期事实

**决策**：移植侧永久不考虑 BSD 与 macOS。

依据是上游自己的三处原文，不是我的判断：

- `README.md`：dinit 作为系统 init，「This is currently supported only on Linux.」
- `dinit(8)`：作为 PID 1 时「This is currently fully supported only on Linux.」；
  `RUNNING AS SYSTEM MANAGER / PRIMARY INIT` 一节重复同一句话。
- `TODO`：v1.0 的发布要求之一是「Be able to boot and shutdown Linux and FreeBSD (or
  OpenBSD)」，未完成。

**所以裁掉这些分支不构成与上游不等价**。上游在 BSD 上的 boot/shutdown 自己都还没做到；
移植侧若保留半套分支，等于把上游的未完成项抄成自己的已支持项——这恰恰是要避免的那类债。
上游把这件事写成"目标"，我们把它写成"边界"，两者的实际能力是同一条线。

**落地是两处 fail fast，不是注释约定**：

| 位置 | 行为 |
|------|------|
| `meson.build`（`project()` 之后） | `host_machine.system() != 'linux'` → 配置阶段直接 `error(...)`，并带出实际 host（cross 构建时取目标机，不是构建机） |
| `src/mconfig.h`（文件顶部） | `#if !defined(__linux__)` → `#error`；`USE_UTMPX` 的兜底从「Linux/FreeBSD/DragonFly 1，其它 0」收成 `#define USE_UTMPX 1` |

**验证**：

- `cc -U__linux__ -fsyntax-only -I.` 构造非 Linux 目标 →
  `mconfig.h:21:2: error: #error "dinit-c23 is a Linux-only port; BSD and macOS are out of scope by decision."`
- 正常 Linux 构建：`event-loop-tests` **164 checks, 0 failures**；`meson test --no-suite long` **21/21**。

**副产物**：一处不显眼的事实被确认——事件循环本来就只有 `epoll_create1`，没有 kqueue 分支
（`src/core/event-loop.c:590`）。也就是说移植侧从来没有真正的 BSD 代码路径，唯一的平台分支
就是 `mconfig.h` 的那一行，现已收掉。全仓 grep `__FreeBSD__|__DragonFly__|__APPLE__|__NetBSD__|__OpenBSD__`
在源码里已无命中（`0BSD` 是许可证标识，不是平台）。

**"永久"的含义**：不是"以后再说"，而是今后在任何非 Linux 主机上 meson 配置都会失败、
绕过 meson 直接编译会在第一个包含 `mconfig.h` 的翻译单元上 `#error`。将来若要支持，
必须显式删掉这两处守卫——这个动作在 diff 里必然可见，比散落各处的 `#ifdef` 更难被忽略。

---

## 语言层对齐：拆掉移植自己发明的语法与行为选择

此前这个移植在语言层比上游"多"了两类东西，都写在 README 的偏离清单里。既然目标改成
**语法与语义都对齐上游**，这两类全部拆掉，只保留"上游本身坏掉"的那批修正。

### 一、六个 port-only 设置全部删除

| 删掉的设置 | 上游对应 | 处理 |
|-----------|---------|------|
| `run-once` | 无 | 删宏、枚举、表项、解析分支、`service_record_t.run_once` 字段、`scripted_service_bring_up()` 捷径（vtable 回到 `base_process_service_bring_up`） |
| `restart-interval` | `restart-limit-interval` | 删别名分支，只留上游名 |
| `max-restarts` | `restart-limit-count` | 同上 |
| `run-as-group` | 无（上游没有指定组的写法） | 删宏/枚举/表项/分支；`run_as_gid` 一侧的 sentinel 语义（#144）保留 |
| `ready-notification-fd` / `-var` | `ready-notification = pipefd:N` / `pipevar:VAR` | 删旧拼写，只留上游写法 |

落点是 `dinit-settings.h` 的 6 个 `DINIT_SETTING_*`、枚举项，`settings.c` 的 6 行表项，
`load-service.c` 的 5 个 `SETTING_*` 分支（含 `restart-interval` / `max-restarts` 的
fallthrough 标签）。现在这六个名字走到 `lookup_setting()` 返回 `NULL`，报错与上游同一句
`unrecognised setting`。

`tests/unit/settings-tests.c` 的 `test_port_only_settings` 翻成 `test_no_port_only_settings`：
断言这六个名字**必须查不到**，防止以后有人把扩展悄悄加回来。

### 二、空值不再拒绝

`parse_timespec()` 对上上游 `parse_duration()`：空串/纯空白直接得 0，不再报
`empty value for <setting>`。受影响的设置是 `stop-timeout`、`start-timeout`、
`restart-limit-interval`、`restart-delay` —— 空值分别等于"不用定时器/不限次数/不等待"。

`tests/unit/load-tests.c` 的 `case_restart_time_values` 相应翻转：空值与纯空白必须
加载成功且两侧都为 0。对拍确认：

```
$ printf 'type = process\ncommand = /bin/true\nrestart-limit-interval =\nrestart-delay =   \n' > svc/x
$ ref/dinit-check -d svc x        # No problems found
$ new/dinit-check -d svc x        # No problems found
```

仍保留拒绝的两处是**上游确凿的缺陷**：空 `depends-on.d`/`depends-ms.d`/`waits-for.d`
（上游把父目录与 "" 拼起来，随后把同级所有服务当依赖读进来，在 checker 里通常表现为自环），
空 `run-in-cgroup`（上游会解析到 cgroup 根，`cgroup.kill` 清理会波及其他进程）。这两类在
`tests/diff/known-divergences.txt` 里作为"deliberate refusals"存档。

### 三、结果

- `settings-matrix.py`：**1036 cases, 0 unexpected differences, 0 unused entries**
  （对齐前是 1150 例 —— 少掉的正是六个 port-only 设置的行）。
- `meson test --no-suite long`：**31/31 OK**，`load-tests` 586 checks 0 failures。
- `tests/diff/known-divergences.txt`：删掉 6 条 port-only、8 条空值条目；剩余条目只剩
  文本形状（file:line、逗号 vs 冒号、错误信息拼接）与上表那批上游缺陷。

### 四、明确没有动的（留作后续议题）

- 诊断文本形状：`Service 'x' (file:line): setting` 带位置、`depends-on.d` 用冒号而非逗号、
  缺参数时上游"整篇失败单句"vs 这里"逐设置报错 + 多一条 `command setting not specified`"。
- `options` 的逐词处理（上游按字面整串比较）。
- 每服务 cgroup 子组、`dinitctl enable` 的链接目标（上游写的是悬空目标）、`chain-to` 死代码、
  `@include` 里 `x.d` 的相对锚点、mtime 取 fd、两趟一致性拒绝 —— 这些是上游缺陷类修正，
  按"不保留上游的坏行为"保留。

---

## 上游确凿缺陷的修复补完

"语法与语义对齐上游"只对齐上游**没写坏**的那部分。剩下这批是上游自己写坏了的地方，
保留它的行为等于把缺陷抄成规范，所以这里继续按"修好"处理，本轮把每一处补到完整：
有确定的落点、有能复跑的验证、有写在 README 里的边界说明。

### 1. `run-in-cgroup`：每个服务一个 cgroup，且这个 cgroup 有完整生命周期

之前只做了"建组 + 只对自己那组 `cgroup.kill`"，三处不完整，本轮补齐：

| 之前 | 现在 |
|------|------|
| 子进程在 fork 之后 `mkdirat` 建组 | 父进程在 fork **之前**建组并记录 `cgroup_group_owned`，子进程只按父进程给的目标 `openat(target)/cgroup.procs` |
| 建成功与否只在子进程里知道，父进程无从判断能不能 kill | "这组是不是我们的"是一条父进程记录；`cgroup.kill` 与回收都只看这条记录 |
| 组一建就不再回收，daemon 每跑一个 run-in-cgroup 服务就漏一个空 cgroup | 服务自己的进程全部退出后 `rmdir`；里面还有东西（逃出进程组的孙进程、还在跑的 stop 命令）时 `EBUSY`/`ENOTEMPTY`，组留住，这是预期结果 |
| stop 命令落在配置的那组（或没进组） | stop 命令与服务同组，服务停止期间组一直非空，回收自然不会把在用的组删掉 |
| 值解析失败时在子进程 exec 阶段失败 | 父进程 fork 之前就拒绝并在日志里写原因；checker 与 daemon 现在对同一个值给同一个判决 |

`run-in-cgroup = /`（指向 cgroup 根）此前 **checker 说 `No problems found`、daemon 拒绝启动** ——
两个半边的判决不一致，而且宽松的那半边是 checker。现在解析期就拒绝
（`run-in-cgroup cannot name the cgroup root`），`/` 与 `///` 都覆盖。

验证：`tests/unit/cgroup-path-tests.c` 的 `test_group_lifecycle`（70 checks 里的那一段）用临时目录
冒充 `/sys/fs/cgroup`，覆盖"建组成功 / 重启动复用 / 不同服务不同组 / 里面有东西时拒绝删除 /
空组删除 / 父目录不许建时回退到配置那组且明确不是我们的 / 根本没有 hierarchy"七种情形。
本机 `/sys/fs/cgroup` 只读，真 cgroup 上跑不动，这一点在 README 里写明了。

### 2. `chain-to`：checker 真的会去加载目标

上游 `dinit-check` 构造 record 时不收 `chain-to`，所以 `finalise()` 里那段检查是死代码：
`chain-to = nosuch` 得到 `No problems found`，等运行时才失败，而那时服务已经跑过一遍了。
本移植在检查阶段就加载目标。本轮把这条行为从"矩阵里的一条已知差异"升级为**自己的回归测试**：
`tests/check-chain-tests.sh`（12 项）钉住

- 目标缺失 → exit 1 + `Unable to load service 'nosuch': service description not found.`（上游 exit 0）；
- 目标存在但描述坏了 → 那条错误被报出来（证明链边真的走到底，不是只看名字）；
- 目标正常 → `No problems found`，且输出里出现 `Checking service: next...`；
- 空值与非法名（`@bad`）在写它的那一行被拒绝；
- **`chain-to` 成环被诊断**（本轮补上，之前是"按已知缺口记着"）：`chain-to` 是"停下来就拉起下一个"，
  一圈环意味着这组服务永远停不下来。上游连链边都不看，自然也看不到环；本移植顺着链走并报出环本身
  —— 两节点环 `q1 -> q2 -> q1.`、三节点环 `r1 -> r2 -> r3 -> r1.`、自链 `selfie -> selfie.`
  都得到 exit 1 + `Found chain-to cycle:`，而正常终止的链仍然 `No problems found`。
  运行时（daemon）不额外拦截：环的语义就是"按描述执行"，能在静态检查阶段报出来就到顶了，
  这一点写在这里而不是让 checker 与 daemon 给出两套判决；

外加 daemon 侧两个用例：目标缺失时日志出现 `Couldn't chain to service nosuch`，目标存在时
日志出现 `service next started`（`restart = no` 才成立 —— 会被重启的不是"停下来"，
这条规则上游一样）。

### 3. 空值：哪些读成 0，哪些仍然拒绝

`tests/empty-value-tests.sh`（18 项）把两类决定都钉住了：

- 四个时间设置（`stop-timeout`、`start-timeout`、`restart-limit-interval`、`restart-delay`）
  的空值与纯空白读成 0，与上游一致，checker 与 daemon 都接受；
- 空的 `depends-on.d`/`depends-ms.d`/`waits-for.d` = "没有这个目录"，什么都不加。上游把父目录
  与 `""` 拼起来，然后把这行描述旁边的每个服务都当依赖读进来，在它自己的 checker 里表现为
  `Found dependency cycle: t2 -> t2 -> t2.` —— 这条实测对拍写在测试注释里；
- 空的 `run-in-cgroup` 是 **no-op**（服务在 daemon 自己的 cgroup 里启动），与上游一致；
  指向根的值（`/`、`///`）仍然拒绝 —— 上游那条也起不来（`openat("")` = `ENOENT`），
  差别只在于我们把这个原因在加载期说清楚，两个半边的判决一致。

### 4. 顺带修掉的一处不一致

`SERVICE_LOAD` 阶段对 `run-in-cgroup` 的检查曾与子进程的实际能力不一致：`/` 能过 checker 却在
启动时失败。现在同一条规则（`cgroup_rel_path_resolve` 的"不能指向根"）在解析期也生效。
`..` 后来按上游放行（上游把值原样交给 `openat()`，内核自己解析），消解放在
`path_append()` 里，入口路径与清理路径因此仍是同一个目录 —— 细节见"第三轮"第 9 节。

### 5. `socket-permissions` / `logfile-permissions`：上游把两个参数传反了

上游这两处的异常构造把 **setting 名和消息写反**（`service_description_exc(name, msg, setting_name,
input_pos)` 的实参顺序错位），于是同一条错误读作

```
dinit: Error in service description for 'e2': setting 'badly-formed or out-of-range numeric value'
       (file sd/e2, line 4): socket-permissions
```

判定没问题（值确实被拒），但两段文本的位置是拧的：本该是 setting 名的地方印着消息。这里按"上游
确凿缺陷"处理 —— **修好**，输出正确顺序：

```
dinit: Error in service description for 'e2': setting 'socket-permissions'
       (file sd/e2, line 4): badly-formed or out-of-range numeric value
```

这是移植版唯一一处故意不复刻上游输出的地方，矩阵里由
`tests/diff/known-divergences.txt` 的两条 `text` 条目（`socket-permissions`、`logfile-permissions`）
显式登记，理由写在那两条的注释里；除此之外矩阵 1048 例零差异。

---

## 对照 systemd 262.2 复核 cgroup 的这两处

把 systemd-262.2 的源码拉下来核对了同一件事的官方做法，只取与本项目职责相关的两条，其余
（delegation、`cgroup.subtree_control`、资源控制器、`cgroup.events` 异步事件源、scope 层次）
不抄 —— dinit 不是 cgroup 分配器，服务描述给的就是一个已经存在的父组。

| 问题 | systemd 的做法 | 本项目原来的做法 | 现在 |
|---|---|---|---|
| 组里被服务自己建了子组，怎么删除 | `cg_trim()`（`src/shared/cgroup-setup.c:77`）：`recurse_dir_at()` 深度优先，每个内层 `unlinkat(AT_REMOVEDIR)` 只容忍 `ENOENT`/`ENOTEMPTY`/`EBUSY`，最后再删顶层 | 只对顶层 `unlinkat(AT_REMOVEDIR)` 一次；子组一存在，这组就永久留着 | 深度优先递归，同一条容忍集；名字先快照再删（`readdir` 边读边删会跳条目），删不掉的层级让上层 `ENOTEMPTY` 保留 |
| 内核 < 5.14 没有 `cgroup.kill` | `cg_kill_kernel_sigkill()` 先试 `cgroup.kill`；`cg_kill()` 枚举 `cgroup.procs` 逐个 `SIGKILL`，**重复直到这一趟没有新 pid**，并跳过自 pid 与内核线程；`cg_kill_recursive()` 再递归子组 | 只写 `cgroup.kill`，文件不存在就静默什么都不做（老内核上"强杀"退化成只发进程组信号） | `cgroup.kill` 失败后回落到枚举 `cgroup.procs`（**含子组**，与 `cgroup.kill` 的原子范围一致）逐个 `SIGKILL`，最多 8 趟、每趟 256 个 pid，跳过自身与 pid ≤ 1 |

两处一致的设计选择，理由写在代码注释里，不再重复。补充两条差异是**有意为之**：

- **命名**：systemd 用 unit 名的 escaped 形式（unit 名本身唯一，不需要哈希）；这里服务名是
  文件名，`inst/1` 与 `inst_1` 会撞，所以保留 `<sanitised>+<16-hex hash>` 与 `+` 命名空间标记。
- **父组缺失**：`cg_create()` 会 `mkdir_parents()` 把父链建出来；这里**不建**，因为
  `run-in-cgroup` 指的是"已经存在的那个父组"，替描述补齐一条它写错的路径等于把配置错误
  变成静默成功。父组不存在时启动失败，与上游一致。

验证：`cgroup-path-tests` 97 checks（新增 `test_group_trim`：两层子组全清、有不可删条目的
子组连同父组一起保留、条目消失后同一次调用完成删除；`test_group_pids`：自身与子组的 pid
都读到、`max` 上界、`0`/负数条目被跳过而不变成信号）。真 cgroup 路径在本机仍无法跑
（`/sys/fs/cgroup` 只读），见 README 的说明。

### `cgroup.events` 的 `populated`：空不空让内核说

补上这一条是把"推断"换成"询问"。systemd 的 `cg_is_empty()`
（`src/basic/cgroup-util.c:598`）读的是 `cgroup.events` 里的 `populated`，而不是从 `rmdir`
失败反推空不空；理由很实在：`populated` 覆盖整棵子树，而目录项只反映目录。这里现在同样先读它：

- `populated 1` → 直接不删、也不遍历（里面必然有东西，遍历是白跑）；
- `populated 0` → 照常往下走（v2 上空了，直接删）；
- 文件不存在（cgroup v1，或组已消失）→ 返回"不知道"，退回深度优先遍历自己判断；
- 内容读不出 `populated`（文档格式变了、被截断）→ 同样返回"不知道"，**不当作空** —— 猜"空"等于
  删掉一个还有进程的 cgroup，这个方向上的错误不可接受。

单测用假目录造 `cgroup.events` 覆盖率四种情形（含"目录看着是空的但内核说 populated 1"必须留住），
这就是为什么 `test_group_populated` 里有一条专门断言"kernel says populated 1，目录里没有子项，
删除必须放弃"。

### 父组归属体检：把"无法表达的前提"变成一条警告

`cgroup.kill` 只打自己的组，这条安全性成立的前提是**这个父组只属于这一个 daemon**。systemd
不需要前提，因为它拥有整棵 hierarchy；`run-in-cgroup` 的设计天然做不到，所以这条前提必须在
别处补上。内核这边没有任何地方能记"这组是谁的"——cgroup 目录里的文件都是内核提供的，写不了
标记 —— 所以能说的只有两件：

1. 第一次往某个还没用过的父组里放组时，父组里已经有 `dinit-*` 组 → 警告一次，点名第一个，
   并把两种读法都写进消息：上一次被 `SIGKILL` 掉的 daemon 留下的（会被收编，无害），或者
   另一个 dinit 在共用这个父组（强杀可能打到它的服务，应给每个 daemon 自己的父组）。
2. 本服务的组已经存在且 `cgroup.events` 报告 `populated 1` → 启动时公告"里面的进程被当作本
   服务的"，而不是悄悄接管。

"一次"是按父组去重的（`cgroup_checked_parents`，上限 16 个父组，满了就不再记也不再警告：
重复警告比漏一条更糟）。这条检查不改变任何行为，只把既有行为显式化。


## 解析器与 checker 的七处对齐（issue #175–#181）

这一轮的问题全部来自同一类来源：上游用的是"先切词、再按 facet 分类"的通用实现，移植时为了少一次
内存分配改成了逐字节判断，于是**字符类、引号语义、续行错误的处置**三处悄悄收紧或放宽了。下表是
逐条结论与验证方式（每条都有差分用例，且用例在修复前是红的）。

| issue | 差异 | 修复 |
|------:|------|------|
| #175 | `dinitctl enable/disable` 把绝对的 `waits-for.d` 当成相对服务目录，链接建到 `svc//abs/path` 而失败；上游用 `combine_paths()` 表达"绝对优先" | 依赖目录只解析一次（绝对优先），链接路径与符号链接目标都从该值派生。用例 `absolute-waits-for-d` 与 ref 逐字节比对 target |
| #176 | `read_setting_value()` 有一条 `'` 分支，单引号被当作引号吃掉；上游只有 `"` 有引号语义 | 删掉该分支。`command = '/bin/echo' hi` 修前能启动、修后与 ref 一致报 `No such file or directory` |
| #180 | `command +=` 用 `str_len != 0` 决定 append/replace，`command = ""` 后的追加丢掉空参数，把 `/bin/echo` 顶到 argv[0] 之外；`check_command_path()` 还额外跳过了空串 | 完全照上游：`+=` 永不 replace，分隔符只在值非空时加，part position 只追加不移除；删掉空串跳过（空 executable 上游也会报"不是绝对路径"）。argv 修后为 `{"", "", "hello"}`，与上游逐字节一致 |
| #181 | 续行四类错误（EOF 反斜杠、续行缺缩进等）只跳出续行循环，被截断的前缀继续当完整设置解析——`command = /bin/echo hi \` 真的变成可运行命令 | 置 `abandon_description` 并跳出整份描述；新增 `report_description_exc_at()` 让同一异常在两个前端各自成型（daemon 带 `file, line`，checker 纯文本）；另修嵌套加载失败时 service 级消息顶替父服务真实原因，加 `clear_nested_service_exc()` |
| #177 | `dinit-check` 的 chain-to 环检测对每个起点重走 + 每步线性扫路径 = O(N³) | 功能图着色（new/on-path/done + 路径位置），每节点一次、每边一次 = O(N)；`find_svc()` 是线性扫，另建一次性名称哈希表。20 000 节点 2.7 h → 4.8 s，输出与旧版逐字节一致 |
| #179 | part position 追加每次都从 head 走到 tail，一条 N 个参数的命令 O(N²) | 追加改为收 tail 出参，`read_setting_value()` 跨循环维护、`+=` 路径一次求尾。20 000 参数 243 ms → 4 ms |
| #178 | 名字字符用 `isalpha()/isalnum()`（C locale 纯 ASCII），上游取 classic locale 的 `ctype<char>` facet；字节 ≥ 0x80 在该 facet 不属于任何类，因此是合法名字字符 | `setting_name_char()` 复刻 facet 语义：排除控制/空白/标点，其余（含非 ASCII）接受。修前 `$café` 被读成变量 `caf` + 字面量 `é`，`caf=BAD` 时 executable 变成 `BADé`；修后与 ref 一致 |

### 加载队列的二次复杂度（已修）

上面 #177 只降了 chain-to 的 walk，`add_service_to_check()` 的加载队列本身仍是二次的：每追加一个服务
都要把已加载集合扫一遍、再把整个待办队列扫一遍，`load_service()` 又是第三次线性查找，二次检查里每条边
再各查一次名字。没有 chain-to 的目录，5 000/10 000/20 000 个服务光是"没事可做"的加载就要
356/1026/3276 ms。

现在待办队列有自己的开放寻址表（名字 → 队列下标；队列从不删元素，只按下标推进，所以下标在数组增长后依
然有效），`find_svc()` 走一张随插入维护的已加载表，chain-to walk 直接用这张表而不再自建一份。同一份
`dinit-check` 在 N 个互相独立的服务上（都从 boot 排队）：

| N | 修前 | 修后 |
|---:|---:|---:|
| 2 000 | 0.14 s | 0.11 s |
| 5 000 | 0.49 s | 0.25 s |
| 10 000 | 1.49 s | 0.48 s |
| 20 000 | 4.85 s | 0.98 s |

数据翻四倍现在约四倍时间（剩下的就是每份描述读一次），修前是 9.8 倍；每个规模上输出都与修前逐字节相同。
回归用例 `wide-queue`（3 000 个服务从同一个 boot 排队）只钉结果，复杂度回退会表现为这一条变慢若干秒。

## 变量替换的作用范围（差分模糊测试的第一批结论）

把 `dinit-check` 与上游放进随机描述差分（每个文件 1–3 行设置、取值来自引号/反斜杠/`$`/数字边界/非
ASCII 的字符集）之后，第一个成规模的真差异是：**移植对所有设置做 `$VAR` 替换，上游只对六个设置做**
——它要打开或 `chdir` 的四个路径（`socket-listen`、`logfile`、`working-dir`、`pid-file`）和
`command`/`stop-command`（argv 需要 part offset），外加读取期就要用的那批（env-file、依赖目录、
`@include` 路径）。

后果不是措辞，而是加载失败。同一份文件：

| 行 | 上游 | 移植（修前） |
|---|---|---|
| `term-signal = $` | unknown/unsupported termination signal: `$` | term-signal: invalid/missing variable name after '$' |
| `restart-limit-count = $(nproc)` | specified value contains invalid numeric characters ... | restart-limit-count: invalid/missing variable name after '$' |
| `options = $x` | unknown option: `$x` | options: invalid/missing variable name after '$' |
| `rlimit-nofile = $HOME/x` | rlimit-nofile: bad value. | rlimit-nofile: invalid/missing variable name after '$' |

也就是说，任何在这些设置里带 shell 片段、带以 `$` 结尾的正则、或只是一个字面 `$` 的描述，上游能加载、
我们加载不了；同时 `dinit-check` 会对一个根本不含路径的文件打"可能和守护进程环境不同"的替换警告。

现在"是否替换"是 `all_settings[]` 的一列（`value_subst`），与 `env_pre_pass`/`pre_load_subst` 并列，
新增设置不会因为"看起来像路径"而被顺手替换。矩阵新增 `dollar-in-non-subst` 场景（六个设置各带 `$`
取值）与 `command-subst-empty` 场景（登记为有意差异）；前者在修前是红的。

### 模糊测试里剩下的差异（都是已登记决策，不是缺陷）

- `command`/`stop-command` 的替换失败：上游抛服务级异常、整份描述中止（`Unable to load service 'x':
  ...`，没有位置），移植按设置报错、带 `file:line` 并继续——于是会多出几条来自已生效值的告警。
- 展开成空 `command`（如 `${X+}` 且 X 未设定）：上游接受，启动时 `exec("")` 报 ENOENT；移植在加载期
  就报 `'command' setting not specified.`（与 `command = ""` 同一句话），已登记为 `both` 差异。
- 续行/未闭合引号的错误恢复路径：同一个语法错误之后 `+=` 累积出的 argv 尾部不同（上游丢掉尾部反斜杠，
  移植保留）。两边都报错、退出码一致，只在错误恢复后的那条绑定告警上分叉。
- 路径型设置在替换失败后的续跑：上游保留字面值继续 finalise，于是多一条 `could not access logfile
  directory '$'`；移植丢弃该行。

## 依赖目录可以重复给出（issue #183），以及一条被驳回的 issue

`depends-on.d` / `depends-ms.d` / `waits-for.d` 原来每个设置只存一个路径，扫描在描述读完后按设置做一次，
于是第二次出现直接覆盖第一次：`depends-on.d = base.d` + `depends-on.d = local.d` 只扫了后者，`base.d`
里的依赖全部消失，而且没有任何诊断——服务会以一个和磁盘上不一致的依赖集启动。

上游是"读一行解析一次"，每次出现都 `process_dep_dir()`。现在改成按出现顺序记一张出现表
（`dep_dir_named_t`：路径、种类、复制下来的目录描述符），扫描仍在描述读完后做——扫描会去加载依赖，加载器
不能在解析中途递归自己。相对路径仍锚定在"命名它的那个文件"所在目录（#172）。目录不存在时按出现次数各报
一次，与上游一致。

依赖目录带来的依赖现在也按**行位置**插入（`dep_dir_named_t::insert_at` + `dvec_merge_dep_blocks()`）：
每次出现各自收集成一块，描述读完后按出现位置把块交错合并回依赖表。于是

```
depends-on.d = d1
depends-on  = mid
depends-on.d = d2
```

列出 `alpha`(d1)、`mid`、`beta`(d2)，与上游逐行展开的顺序一致（旧实现是 `mid`、`alpha`、`beta`）。
daemon 加载与 checker 用同一份合并逻辑，所以 `dinit-check` 报告的依赖顺序就是 daemon 的加载顺序。
扫描仍然推迟到描述读完之后：展开目录会去加载被点名的服务，加载器不能在解析中途递归自己。
新场景 `depdir-inline-order`（差分矩阵新增，改前红、改后绿）钉住这条顺序。

## 描述文件只读一遍（第三方审查第 4 条的核验）

需要 `env-file` / `load-options` 预处理时，移植原来做两遍：第一遍只读这两类设置以建出替换环境，
第二遍**按路径重新打开**描述做真正的解析。于是第二遍读到的可能是另一份字节（两遍之间文件被替换、
符号链接被改指向），而记录的修改时间也来自第二遍那个打开——上游是单次读取、一份内容。

现在第一遍开始前把描述描述符（以及解析相对 `@include` 用的父目录描述符）复制一份，第二遍从这份
复制上 `lseek(fd, 0)` 重读：两遍读的是同一个 inode 的同一批字节，`desc_mod_time` 也取自同一个文件。
复制与文件偏移共享，所以回退位移必须发生在真正开始第二遍时（放在复制时会被第一遍的读取推走）。
不可 seek 的来源（管道等）仍回退到按路径重开，那是上游单次读取代码里不存在的形态。

实测（`LD_PRELOAD` 计数描述文件被打开的次数，服务描述含 `env-file`）：

| | 描述文件打开次数 |
|---|---|
| 上游 `dinit-check` | 1 |
| 移植（改前） | 2 |
| 移植（改后） | 1 |

`@include` 片段同样只读一遍（issue #171）：第一遍读到的内容按"（解析目录的 dev:ino, 片段名）"记进本次加载的输入快照，
第二遍直接从快照解密内容（内存里的 memfd），不再按路径重开。片段自己的父目录描述符也一并记下，
层级嵌套的相对路径因此沿用第一遍的解析结果。快照随本次加载结束释放；无法快照的来源（非普通文件、超过 8 MiB、
分配失败）不记录，第二遍退回按路径重开，与改前相同。上游本来就是一遍读取，所以这里恢复的是它的可观测行为。

实测（`LD_PRELOAD` 计数片段被打开的次数，描述经 `@include` 引入一个含 `env-file` 的片段）：

| | 片段打开次数 |
|---|---|
| 上游 `dinit-check` | 1 |
| 移植（改前） | 2 |
| 移植（改后） | 1 |

同一批审查意见里另外三条的核验结论：符号链接服务描述按目标文件所在目录解析父目录——实测与上游一致
（`sl/svc/p1` → `sl/real/p1`，`@include frag` 只在 `sl/real/` 下成立时两边都是 `No problems found.`）；
绝对依赖目录路径——`waits-for.d = /abs/path` 两边都把该目录的条目列出来（#175 修的就是这条）；
描述修改时间——`file_fd_mod_time()` 一直是对描述符 `fstat()` 而不是按路径 `stat()`（#170）。

另外 #182（`always-chain` 在自动重启时会启动 chain-to 目标）是误报：上游 `service_record_stopped()` 里
chain 段落在 `if (will_restart) … else …` **之后**（`src/service.cc` 170–206 是分支，214 起才是 chain
条件），`!will_restart` 只约束"干净退出"那一半，`always_chain` 不受它限制。我们的形状与上游相同，未改动。

## 外部服务树实测：dinit-chimera 0.99.25

用 Chimera Linux 的 `dinit-chimera`（`github.com/chimera-linux/dinit-chimera`，55 个服务描述，全用 `type:` 冒号
语法、`@SCRIPT_PATH@` 一类 Meson 占位符）做了一次真实语料的对拍：把占位符换成安装后的绝对路径，逐个
`dinit-check -d <dir> <name>`，上游 `dinit-master` 与本移植的输出逐字节比较。

| | 个数 |
|---|---|
| 描述文件总数 | 54（另有 `services/meson.build`，不是服务描述） |
| 与上游输出逐字节一致 | 51 |
| 有差异 | 3（`device`、`zram-device`、`single`，原因见下） |
| 语法/语义上被本移植拒绝的设置 | 0 |

把 54 个文件引用的 36 个绝对路径（`/usr/libexec/dinit-chimera/scripts/*.sh`、`/usr/bin/sulogin`、
`/usr/sbin/dinit` 等）建成可执行的桩、补上 `/etc/dinit.d/boot.d` 与 `/usr/lib/dinit.d/boot.d` 两个空目录之后
重跑：**52 个报 `No problems found`**（上游同样是 52 个），剩下两个是 `device` 与 `zram-device`——它们的
`command` 里用了 `$1`，而 `dinit-check` 不提供服务参数，上游对这些文件也报同一类失败，所以不是移植的问题。

第一次跑的诊断都是在临时目录里执行文件与 `.d` 目录不存在造成的（
`could not stat command executable ...`、`error reading dependencies from directory ...`），上游同样报，
且逐字节相同。三处差异都不是缺陷：

- `device` / `zram-device`：描述里 `command = .../devclient $1 4`，`dinit-check` 不提供服务参数，所以
  上游抛服务级异常整份中止（`Unable to load service 'device': missing value in argument substitution`），
  本移植按设置报错、带 `file:line`，并继续检查其余依赖。这是已登记的差异（见"模糊测试里剩下的差异"）。
- `single`：`chain-to: boot`。上游 checker 从不跟进 `chain-to`（`service_record` 构造时根本不带它，
  `finalise` 里那段检查是死代码），所以只报一条 sulogin 警告；本移植把目标真的加载进去。这是
  "上游确凿缺陷的修复补全 2" 里登记过的那条。

顺带修掉的一处措辞：上游 checker 在"依赖目录打不开"和"描述读不了"这两种由加载器自己抛的问题上，
服务名后面是**逗号**（`Service 'x', error reading dependencies from directory ...`），其余诊断用冒号。
本移植原来一律用冒号，导致 `boot`、`system` 两个真实服务文件逐字节对不上。现在 `load_report_fn` 多带一个
`comma_after_name` 参数，这两类消息按上游的逗号形式输出，`known-divergences.txt` 里对应的三条白名单条目
随之删除。

## 外部服务树实测：Artix dinit-rc 0.6.6-2

第二份真实语料来自 Artix Linux 的 `dinit-rc`/`dinit-base`/`artix-cgroups`（全部为 aarch64 包，本机 x86_64
不能执行包内二进制，所以只用上游 `dinit-master` 的 checker 做对拍）：50 个文件在 `/usr/lib/dinit.d`，6 个
`getty@tty*` 在 `/etc/dinit.d`，共 55 个服务描述。这套文件用的是 Tab 风格的 `=` 对齐语法、`termsignal`、
`smooth-recovery`、`inittab-id`/`inittab-line`、`chain-to`，并且**大量用绝对路径写依赖**
（`waits-for.d = /usr/lib/dinit.d/boot.d`、`@include /usr/lib/dinit.d/getty`），所以对拍时把服务集装到真实路径
再逐个 `dinit-check -d /usr/lib/dinit.d -d /etc/dinit.d <name>`。

| | 个数 |
|---|---|
| 描述文件总数 | 55（`/usr/lib/dinit.d` 49 + `/etc/dinit.d/getty@tty1..6`） |
| 与上游输出逐字节一致 | 53 |
| 有差异 | 2（`getty`、`single`，都是已登记的差异，见下） |
| 打桩后报 `No problems found` | 52（上游同样是 52） |

打桩的被引用命令：`/usr/lib/dinit/*`（包内自带）、`/usr/lib/artix/*`（包内自带），另外补了 `/bin/sulogin`、
`/usr/bin/{esysusers,kmod,sysctl,udevadm,udevd}` 六个空的桩（这些路径在本机不存在；打完桩这些服务都干净）。

剩下 3 个报错的服务，上游报的是同一条消息，都不是移植的差异：

- `getty`：`command = /usr/lib/dinit/agetty-default $1`，`dinit-check` 不提供服务参数。上游抛服务级异常整份
  中止（`Unable to load service 'getty': missing value in argument substitution`），本移植按设置报错并继续；
  真实的 `getty@tty*` 走 `@include` + `inittab-id`/`inittab-line`，参数由实例给出，检查通过。
- `network` → `mount`、`network-pre`/`network` → `rclocal`：这两个服务描述不在 `dinit-rc` 包里（`network`
  第 10 行 `after = mount`、`network-pre` 第 7 行 `depends-on = rclocal`），上游同样报
  `Unable to load service 'mount': service description not found.`。属于包的划分，不是解析问题。

### 由此查出并修掉的一处真差异：依赖的**跨种类**顺序

第一轮对拍时 `random-seed` 的输出顺序和上游不同——上游先走 `early-modules.target`、`early-fs-local.target`
（两条 `waits-for`），再走 `early-devices.target`（`depends-on`），本移植是把 `depends-on` 全排在
`waits-for` 前面。根因不是依赖集合算错，而是**存法**：上游把 `depends-on`/`waits-for` 追加进同一个
`prelim_dep` 表，顺序就是文件里的顺序；本移植分成两个向量，落成记录的依赖链时先做 `depends` 再做
`waits_for`，于是"种类"把"文件顺序"盖掉了。这不只是打印顺序：`service_record` 的依赖链正是启动序列要走的
顺序，`random-seed` 在真实系统上会按一个描述里从没写过的顺序去拉依赖。

改法：`prelim_dep_t` 加 `order`（跨两种类共用计数器 `daemon_settings.dep_order_next`，每次解析重置），
依赖目录的条目继承"命名它的那条设置"的位置（`dep_dir_named_t.order`），新增 `dep_cursor_t` /
`dep_next_in_order()` 对两个列表按 `order` 做二路归并，建链、解析、以及 checker 的依赖导出都改走它。
每个列表内部对 `order` 是非降序的（目录条目是按 `insert_at` 插回原位的，天然保持），所以归并即可还原
文件顺序。回归：`meson test` 33/33、`load-tests` 从 607 增到 620 checks 全过（新增
`dep-order-cross-kind`、`dep-order-dir-between-kinds`，前者验四种交替、后者验目录条目落在两种内联依赖
之间）、`settings-matrix.py` 从 1040 增到 1042 例 0 差异（新增 `dep-order-cross-kind`、
`depdir-cross-kind-order`）。两个新场景对着改动前的 checker 跑会红（`ocd1 ocd2 ocw1 ocw2` /
`odwd odw1 odw2`），改后与上游逐字节一致。

## 语义对拍第三轮：设置语法值、组合，与上游自带集成套件

前两轮的语料（设置名 × 通用敌意值 1040 例、两份真实服务树）之后，又补了三个方向：

**（1）上游自己的集成测试套件。** `ref/dinit-master/src/igr-tests` 是上游的 30 个端到端用例
（`basic`、`environ`、`environ2`、`ps-environ`、`chain-to`、`force-stop`、`restart`、`check-basic`、
`check-cycle`、`check-cycle2`、`check-lint`、`check-consumer-of`、`reload1`、`reload2`、
`no-command-error`、`add-rm-dep`、`var-subst`、`svc-start-fail`、`dep-not-found`、`pseudo-cycle`、
`before-after`、`before-after2`、`log-via-pipe`、`catlog`、`offline-enable`、`xdg-config`、`cycles`、
`svc-arg`、`svc-arg-consumer`、`svc-arg-enable`），它以非 PID1 方式拉起 dinit/dinitctl/dinit-check，
用 `DINIT_BINDIR` 指定被测二进制，所以可以直接拿它当语义 oracle：

| 被测二进制 | 结果 |
|---|---|
| 上游 `src/dinit` `dinitctl` `dinit-check`（基线） | 30 passed / 0 failed |
| 本移植 `build/bnew` 的三个二进制 | **30 passed / 0 failed** |

这覆盖了重启、强停、重载（含 `reload1`/`reload2` 的类型替换与依赖增删）、`chain-to`、环境导出、
日志走管道、`--offline` 的 enable、服务参数实例化等运行期语义。

**（2）设置表属性。** `settings.c` 与上游 `settings.cc` 逐项比：53 个设置名，以及每项的
"允许 `:` / 允许 `=` / 允许 `+=`" 三个许可位，**逐位一致**（`options`/`load-options` 接受 `:` 和 `=`，
`capabilities`/`securebits` 接受 `+=`，`command`/`stop-command` 接受 `+=`，其余只接受 `=`）。

**（3）按设置语法的值扫描与组合扫描。** 通用值语料覆盖不到各设置自己的文法（`rlimit-*` 的
`soft:hard`/`unlimited`、`ioprio` 的 `class:level`、`log-buffer-size` 的 `4k`、`term-signal` 的信号名与编号、
`run-as` 的 `user:group`、`ready-notification` 的 `pipevar=`/`pipefd=`、`capabilities`/`securebits` 的能力语法），
另外把"同一设置 × 五种 `type`"、`log-type` × `logfile`/`consumer-of`、`options` 关键字大小写、
`command` 的引号与转义（`'a  b'`、`"a  b"`、`a\ b`、制表符、`+=` 拼接）也扫了一遍：209 个用例里
200 个逐字节一致，9 个差异全部是已登记项（`getty` 一类 `$1`、`chain-to`、空 `run-in-cgroup`、
两个 `*-permissions` 的措辞），没有新差异。

### 第三轮查出并修掉的真差异：env-file 打不开时，后面的诊断全被吞掉

`env-file` 指向一个不存在的文件时：

```
上游: bad value for stop-timeout        (第 4 行)
      unknown setting: 'bogus-name'.    (第 5 行)
      could not load environment file: No such file or directory
本移植(改前): could not load environment file: ...        <- 只有这一行，4/5 行的诊断消失
```

根因是结构性的：本移植为了把 `file:line` 带上，值是在读行时替换的，而替换要用 env-file 的变量，
所以 env-file 必须在"真解析"之前打开；打开失败就 `return`，真解析整趟不跑，文件里剩下的诊断一条都
不出来。上游是先把整份文件读完（行级诊断都在这个时候报），`finalise()` 里才去读 env-file，失败也算
一条错误继续走完 finalise，所以它是"行级诊断在前、env-file 在后、最后整体失败"。

改法：`build_subst_environment()` 打不开 env-file 时只记下 errno（`daemon_settings.env_file_error`），
不再中止；真解析照常跑完并报出所有行级诊断；env-file 的失败消息按上游的位置发（行级诊断之后、
finalise 之前），并计一条错误让整个 load 失败。checker 侧同样不提前返回，`finalise` 余下的检查
（`'command' setting not specified`、工作目录打不开）继续跑，与上游一致：

```
p4 上游: could not load environment file ... / 'command' setting not specified
p4 现在: could not load environment file ... / 'command' setting not specified   (逐字节一致)
```

唯一剩下的差别是 `dinit-check` 自己那句 `variable substitution ... may not match dinit daemon` 的
位置（我们在读行时替换，它在 finalise 时替换），已按 `order` 维度登记进 `known-divergences.txt`
（`scenario.envfile-missing-var-subst`），消息集合与判定都相同。

回归：`meson test` 33/33、`load-tests` 620 checks、`settings-matrix.py` **1044 例 0 差异 0 unused**
（新增 `envfile-missing-later-errors`、`envfile-missing-var-subst` 两个场景）、上游 igr 30/30、gcc-16 复编无告警。

## 第四轮：运行期语义的逐条对拍（`tests/runtime-tests.py`）

前三轮都是"喂配置、看输出"——加载期与 `dinit-check`。但有些语义根本不在配置里：`ready-notification`
是运行期的一次写入，`socket-listen` 的协议环境是子进程继承的 fd 表，`stop-timeout` 是一次真实的信号
升级，`restart` 策略要等进程真的退出，`run-in-cgroup` 的失败路径要走到 `exec` 前一刻。这些只在 dinit
真的跑起来之后才存在，而 `igr-tests`（30 例）虽然也是端到端，却把断言压在"文件里出现了某句话"上，
状态与协议的细节并不显形。

所以补了一个运行期套件，用与 igr 相同的方式拉起被测二进制（`-u`，不做 PID1 的事），再用 `dinitctl`
驱动服务：

```
python3 tests/runtime-tests.py --bindir <bindir> [--only NAME] [--keep]
```

被测二进制是参数，所以同一份用例可以对上游与本移植各跑一次，再用脚本层把两边转写对拍：

```
bash tests/runtime-tests.sh          # DINIT_NEW / DINIT_REF；REF 为空时只跑本移植
```

**11 个用例与它们的断言：**

| 用例 | 设置 | 断言 |
|---|---|---|
| `ready-pipevar` | `ready-notification = pipevar:READYFD` | 通知前 state=`STARTING`，通知后 `STARTED`，`dinitctl start` 输出 `Service 'rd' started.` |
| `ready-pipefd` | `pipefd:7` | 同上，fd 号由设置给出而非环境变量 |
| `ready-timeout` | `start-timeout = 1` 且从不通知 | `rc=1`、`Reason: start timed out.`、state `STOPPED (start timed out)` |
| `ready-exits-first` | 通知前进程退出 3 | `Reason: service process terminated before ready: exited - status 3` |
| `socket-listen-perms` | `socket-listen` + `socket-permissions = 660` | socket 模式 `0o660`；子进程 `LISTEN_FDS=1`、`LISTEN_PID=<自身 pid>`、fd 3 是 socket；可 connect；stop 后 `ECONNREFUSED` |
| `socket-listen-default-perms` | 不给 `socket-permissions` | 模式 `0o666`（默认值），其余同上 |
| `stop-timeout` | `stop-timeout = 1`，服务忽略 TERM | stop 耗时 ≈1.0s，服务确实收到过 SIGTERM，之后被 KILL，state `STOPPED` |
| `restart-on-failure-ignores-success` | `restart = on-failure`，退出 0 | 只执行 **1** 次，state `STOPPED (terminated)` |
| `restart-on-failure-restarts-failure` | 同上，退出 1，`restart-limit-count = 2` | 执行 **3** 次后 `STOPPED (terminated; exited - status 1)` |
| `restart-always-restarts-success` | `restart = true`，退出 0 | 同样执行 **3** 次 |
| `cgroup-missing` | `run-in-cgroup = rt-no-such-cgroup` | `rc=1`、`Reason: execution of service process failed:` / `Stage: entering cgroup` / `Error: No such file or directory`、state `STOPPED (could not be launched)` |

**结果：**

| 被测二进制 | 结果 |
|---|---|
| 上游 `src/{dinit,dinitctl}` | **11 passed / 0 failed** |
| 本移植 `build/bnew` | **11 passed / 0 failed** |

把两边输出里的 pid 与实测耗时归一化后 `diff` 为空——不只是"都通过"，是**逐字节一致**：消息文本、
`Reason:`/`Stage:`/`Error:` 三行结构、停止后的 state 串、`LISTEN_*` 协议、socket 模式八进制写法、
重启次数都相同。

**写这 11 条时才看清的三件事**（都是上游行为，不是缺陷，照抄就好）：

1. **stop 之后 activation socket 文件仍然存在**，只是不再有人监听。最初的断言写成"stop 后文件应消失"
   是错的，上游同样保留文件；改成断言 `connect()` 得到 `ECONNREFUSED` 才是真正可观测的语义。
2. **`dinitctl start` 报 `STARTED` 之后，子进程的 info 文件未必已经落盘**，直接读会读空；用例里加了
   有界重试（2s），否则会随机假失败——这条也解释了为什么"文件里出现某句话"式的断言需要重试。
3. **`restart = on-failure` 与 `restart = true` 的差别就在"干净退出要不要重来"**，而且要配合
   `restart-limit-count` 才看得出：两者都执行 3 次时，唯一区别是 `on-failure` 在退出 0 时只跑 1 次。
   这项之前只有 `igr restart` 覆盖过"会重启"，没覆盖"什么时候**不**重启"。

**接入 `meson test`**：注册为 `runtime-tests`（`DINIT_REF` 可选，空值即"只跑本移植"，与前几个对比套件
同一约定），`timeout : 600`，`depends : [dinit_exe, dinitctl_exe]`，不归入 `long`。本机实测 18.4s。

### 同一轮修掉的一处测试假失败：`dinit-monitor --version`

跑全量时 `monitor-tests` 唯一失败项是 `cli/version`：

```
< Dinit version 0.23.1pre.        (参考构建)
> Dinit version 0.23.1.           (本移植)
```

这不是移植差异，是参考构建的版本串来自它被构建时的那份上游快照（开发树是 `0.23.1pre`），而本移植报
自己的发布版本。版本号本来就不该参与"CLI 文本是否等价"的比较——格式才是契约。于是把这一行改成
按形状比对（`Dinit version <version>.`），其余每个字符仍然逐字节比较；`monitor-tests` 恢复 22/22。

本机 `qemu-pid1-tests`（PID1 真内核启动 + 转写对拍）在纯 TCG 下 900s 超时，按既定口径（不做 PID1
验证）不计入本轮结论；全量其余 **38/38 通过**。

## 第三轮：finalise 的归属、`consumer-of` 的类型检查、加载失败的日志链

这一轮的切入点不是"某个设置解析错了"，而是**失败路径的归属**：同一个坏描述，从
`dinitctl start`、从 daemon 命令行启动、从 `dinit-check`，上游打的是三套不同文案；而"描述里哪一步先失败"
决定了用户看到哪一条。移植版在这两件事上都偏了。以下四组都是与上游逐字节对拍后改的。

### 1. `finalise()` 阶段的失败属于"加载失败"，不属于"描述错误"

上游 `service_settings::finalise()` 用 `service_load_exc` 报错（`load-service.cc`,
`report_error` 调用点 1741/1839/1843/1850/1863/1907），所以下面五条**全部**是
`dinitctl` 的 `error loading service (or dependency of service)`：

```
'command' setting not specified.
process ID file ('pid-file') not specified for bgprocess service.
readiness notification ('ready-notification') is not supported for bgprocess services.
kill-all-on-stop can only be set on scripted or internal services.
only a process or bgprocess service can be a log consumer ('consumer-of') another service.
```

只有**读行时**就被拒绝的设置（未知设置名、值无法解析等）才是 `error in service description`。
移植版把这五条全归到了后者；改前用 `dinitctl start` 逐条对拍，4/4 报错分类都错。

改法：把原来的 `load_error_was_dep` 语义拆干净——`load_error_external` 表示"这次失败发生在
描述解析之后"（finalise 与依赖加载都算），新增 `in_finalise_checks` 标记与
`report_finalise_error()`，并把 finalise 的五项检查按上游顺序抽成 `finalise_settings_for_load()`
（command → bgprocess pid-file → bgprocess readiness → kill-all-on-stop → consumer-of）。顺序有意义：
一条描述同时犯两个错时，只报第一个，且必须是上游那个"第一个"。

### 2. `consumer-of` 用在非进程类型上：上游拒绝，移植版照旧启动

这是本轮唯一**不只是文案**的差异：`type = internal` 加 `consumer-of` 上游直接拒绝加载，移植版
静默接受并把服务拉起来。daemon 侧（`finalise_settings_for_load`）与 checker 侧
（`dinit-check.c` 的 `finalise_settings()`）各补一条检查，文案逐字节对齐；多错文件里的报错顺序也
对齐了（`finalise-first-error-order` 场景两边都是同样的 3 行）。

### 3. 加载失败的日志链：谁打哪一行、按什么顺序打

上游每层打一行，**最内层在前**：

```
dinit: Could not load service nosuch: service description not found.
dinit: Could not load service dep-err: could not load dependency.
```

移植版原来自己拼文案（`Service 'nosuch': could not find service file: ...` /
`svc: error loading: couldn't load dependency 'nosuch'`），并且环检测还会**把同一行打两遍**。
改法：loader 不再自己打服务级失败文案（只保留带 file/line 的定位行），改为记录消息交前端打印；
三个前端各按上游原文输出——控制连接 `Could not load service %s: %s`（`control.cc` 185–203）、
daemon 命令行 `<svc>: could not find service description.`（`dinit.cc` 675–690）、checker 不变。
消息本体统一成 `service description not found.` / `could not load dependency.` /
`has cyclic dependency.`。

### 4. reload 也要走 finalise，且失败文案不带 file/line

两处差异：

- **语义**：把服务 reload 成 `type = process` 但没有 `command`（或任何其它 finalise 问题）时，
  移植版报 `Service 'svc' reloaded.` 并且真的应用了；**上游拒绝**。已在 reload 分支前插入
  finalise 检查。注意这里刻意**只对 reload** 前置：新加载仍由 `create_service_from_settings()`
  在依赖解析之后 finalise，这样"依赖坏了"仍然先于"设置不全"被报出来，与上游一致。
- **文案**：上游 reload 失败打 `Could not reload service svc: unknown setting: 'bogus-setting'.`
  （只有消息，没有 file/line），移植版打的是定位行。已加 `load_caller_reload` 上下文：reload
  期间 loader 不打印定位行，改为把**纯消息**（`load_first_error_plain`）交给控制连接打印。

对拍结果（同一组坏描述，daemon 日志逐字节相同）：

```
dinit: Could not load service nosuch: service description not found.
dinit: Could not load service dep-err2: could not load dependency.
dinit: Could not load service two-errors: 'command' setting not specified.
dinit: Could not reload service svc: unknown setting: 'bogus-setting'.
dinit: Could not reload service svc: 'command' setting not specified.
```

### 新增的回归覆盖

| 覆盖 | 位置 | 断言 |
|---|---|---|
| 8 条 finalise/解析失败的错误分类 | `tests/runtime-tests.py` `load-error-classification` | 五条 finalise 错 → `error loading service`；未知设置 → `error in service description` |
| 一条描述多个 finalise 错时只报第一个 | `finalise-first-error-wins` | daemon 日志含 `'command' setting not specified.`，不含 `kill-all-on-stop` |
| reload 被 finalise 拒绝 + 文案 | `reload-finalise-refused`（本轮新增） | reload 返回失败、日志 `Could not reload service svc: 'command' setting not specified.`、不含 `Error in service description`、服务仍 `STARTED` |
| `consumer-of` 非进程类型 | `tests/diff/settings-matrix.py` `consumer-of-non-proc-type` | checker 判定与文案一致 |
| finalise 报错顺序 | `finalise-first-error-order` | 多错文件两边 3 行相同 |

### 4. 加载顺序：依赖先于 finalise，环在依赖层被发现（本轮最后两块）

上一轮末尾留下的两条"结构性差异"这一轮都修掉了，根因是同一个：**上游在解析期递归加载依赖**
（`load_service_n` 在 `process_service_line` 里被调用，`load-service.cc:518`），之后才 `finalise()`
（586）；而移植版是"先建记录、finalise、再解析依赖"。顺序不同带来两处可观测差异：

- **依赖失败 vs finalise 失败谁先报**：一条同时"缺 `command`"和"依赖不存在"的描述，上游报依赖
  （`nosuch: service description not found.` + `dep-err: could not load dependency.`），移植版报
  `'command' setting not specified.`。
- **环的日志链行数**：`p1 ↔ p2` 时上游打 3 行（`p1: has cyclic dependency.` / `p2: could not load
  dependency.` / `p1: could not load dependency.`），移植版只打 1 行且归到最外层。自环（`sa
  depends-on sa`）上游 2 行，移植版 1 行且没有环形文案。

改法三步：

1. **把 finalise 拆成"判定"与"上报"**：`finalise_settings_problem()` 纯函数返回第一条问题（记录创建
   会消费掉 `command`，所以必须在建记录之前求值），调用方决定何时上报——新加载在**依赖解析成功之后**
   才上报，于是依赖失败先出；reload 仍立即上报。
2. **记录在依赖解析期间打"加载中"标记**（`service_record::load_in_progress`，对应上游放进服务集里的
   `LOADING` 占位记录）：`dirload_service_set_load_service()` 找到"正在加载"的记录（或正好是
   `avoid_circular` 那个）就按上游 `load-service.cc:363` 抛环，于是环形失败在**依赖层**发生，外层逐级
   包成 `could not load dependency.`，链自然就成了每层一行、最内层在前。
3. **ordering 边**：`after = X` 指向正在加载的服务时也算环，且算在**带这条设置的那个服务**头上
   （上游 670/674）；`before = X` 不算——它约束的是启动顺序而不是依赖边，所以 `service before = boot`
   而 `boot` 传递依赖 `service` 是上游的 pseudo-cycle 用例，必须照旧启动（`igr-tests/pseudo-cycle`）。
   这一条第一版写错过一次：把 `before` 也当环判，直接让 igr 的 pseudo-cycle 崩掉，才回头去读
   `check_cycle(settings.depends, before_svc, name)` 的方向。

对拍结果（同一次 daemon 里依次触发 12 种失败，daemon 日志 `diff` 为空）：

```
dinit: Could not load service sa: has cyclic dependency.
dinit: Could not load service sa: could not load dependency.
dinit: Could not load service p1: has cyclic dependency.
dinit: Could not load service p2: could not load dependency.
dinit: Could not load service p1: could not load dependency.
dinit: Could not load service q1: has cyclic dependency.
dinit: Could not load service q3: could not load dependency.
dinit: Could not load service q2: could not load dependency.
dinit: Could not load service q1: could not load dependency.
dinit: Could not load service nosuch: service description not found.
dinit: Could not load service dep-err: could not load dependency.
dinit: Could not load service two-errors: 'command' setting not specified.
dinit: Could not load service r2: has cyclic dependency.
dinit: Could not load service r1: could not load dependency.
dinit: Could not reload service svc: unknown setting: 'bogus-setting'.
dinit: Could not reload service svc: 'command' setting not specified.
```

新增用例 `cycle-load-chains`（自环 / 二元环 / `after` 环的整条链 + pseudo-cycle 必须仍能启动），
port 与 reference 两侧均通过且 transcripts identical。

### 5. 扫到的下一处：env-file 读不出来是"加载失败"，而且文案要带路径

上游在 `finalise()` 里读 env-file（`load-service.cc:571`），读不出就抛 `service_load_exc`：

```
dinit: Could not load service envmiss: could not load environment file: missing.txt: No such file or directory
```

移植版把读 env-file 留到进程启动时，于是这类描述**加载"成功"**、直到 start 才失败，`dinitctl` 侧只
剩一句 `error in service description`，daemon 日志里一个字都没有——用户看到的就是"默默不干活"。
现在把这条失败放回加载期：沿用已有的 `settings.env_file_error`（读取时记录的 errno），消息补上路径，
并按加载失败（`load_error_external`）上报，前端的 `Could not load service <svc>: <msg>` 才会打出来。
可读的 env-file（相对路径按描述文件所在目录解析）行为不变。

### 6. 加载期报错的三种渲染形状：setting 名是"字段"，不是消息前缀

上游 `log_service_load_failure()`（`includes/service.h:222-245`）只有三种写法：

| 有位置 | 有 setting 名 | 渲染 |
|---|---|---|
| 是 | 否 | `Error in service description for '<svc>' (file <p>, line <n>): <msg>` |
| 是 | 是 | `Error in service description for '<svc>': setting '<s>' (file <p>, line <n>): <msg>` |
| 否 | 是 | `Error in service description for '<svc>' setting '<s>': <msg>` |

setting 名是异常里的独立字段，由 `service_description_exc(setting_name, ...)`（无位置，
`includes/load-service.h:1386-1508` 的变量代换族）或四参数构造
`service_description_exc(name, msg, details->setting_str, input_pos)`（`load-service.h:1994/2038/2074/2111/2132/2138/2145/2209/2220`）带上。
移植版原来把 setting 名拼进消息前缀（`"%s: ..."`），于是同一个失败打印成

```
port: ... for 'e8' (file sd/e8, line 3): options: unknown option: nosuchopt
上游: ... for 'e8': setting 'options' (file sd/e8, line 3): unknown option: nosuchopt
```

现在改成两个上报函数：`report_setting_error()`（无位置，shape 3）与
`report_setting_error_pos()`（有位置，shape 2），站点逐个按上游的构造参数改造——
变量代换 11 处、`type`/`log-type`/`restart`/`smooth-recovery`/`term-signal`/`options`/
`load-options`/`ready-notification`/`ioprio`/`capabilities`/`securebits`/perms。

顺带两处只有对拍才看得见的细节：

- `run`/`run-as`/`socket-uid`/`socket-gid` 这类上游**把 setting 名拼进消息**（
  `load-service.h:767/785`），所以它们仍是 shape 1——不能一刀切。
- `@include` 不是 setting，上游那里 setting 名是空串，渲染成 `setting ''`；移植版原来传
  `"include"`。代换错误本身**没有位置**，所以 `load-tests` 里断言 `last_error_line`
  的两条用例也跟着改成 0。

`dinit-check` 侧的钩子多了 `setting_name` 字段：有位置时上游丢掉 setting 名
（`dinit-check.cc:575`），无位置时改为打印 `Service 'x' setting 's': <msg>`
（`dinit-check.cc:561`），两条路径现在都对上。

`stop` 命令失败的文案上游其实是**分叉**的：base/process 路径 `ERROR "terminated with exit code"`
（`includes/proc-service.h:678`），scripted/bgproc 路径 `WARN "failed with exit code"`
（`proc-service.cc:716`）。移植版两侧本来就对，这一条只补了注释，没有改代码——之前按单一
"上游是 WARN" 的记忆去改反而改错了，是对拍把它拦下来的。

### 7. 两个 issue：passwd 导出的失败分类，与数字 run-as 的组语义

**#191**：`load-options = export-passwd-vars` 且 passwd 查不到时，`fill_environment_userinfo()`
已经按真实原因报过错（`user id '<n>' does not exist in system database` /
`error accessing user database: <strerror>`），调用方却再补一句
`out of memory building the environment`，把一个"账号不存在"标成分配失败。现在：

- 查表失败改成**加载失败**（`report_service_load_failure()`），文案取上游 `load-service.h:694-703`
  原文，前端照上游渲染 `Could not load service <svc>: <msg>`、`dinitctl` 回
  `error loading service (or dependency of service)`；
- 记录构造里那句 OOM 只在**本次失败没有报过任何诊断**时才打（分配失败仍走它）。

对拍：`run-as = 123456789` + `export-passwd-vars`，daemon 日志与 `dinitctl` 输出两侧逐字节一致。

**#144**：`USE_INITGROUPS=1` 时数字 `run-as` 被当成"要 `getpwuid()` + `initgroups()`"，
与上游相反。上游 `includes/load-service.h:1891-1896` 在数字 uid 分支里
`run_as_gid = getgid()`，子进程因此走显式组分支（`setgroups(0, nullptr)` + `setregid`），
不查 passwd 库——这正是数字 `run-as` 存在的理由（早期 initramfs 里没有 passwd 库）。
现在按上游补上这一支；命名 `run-as` 因为 `run_as_uid_gid` 已有值，不进这一支，仍由子进程
`initgroups()`。单元测试 `run-as-gid-sentinel` 的断言随之改成上游语义。
（子进程侧原本就分两支，未改动；本机以非 root 运行，`setuid` 到别的 uid 无法实测，
运行期只验证到"记录里的 gid 值"这一层。）

### 8. 空 `run-in-cgroup` 改成 no-op（与上游一致）

上游把这个设置原样存下来（`settings.run_in_cgroup = read_setting_value(...)`，
`load-service.h:2024-2026`），所有消费者都先判空再使用（`proc-service.cc`：
`if (!run_in_cgroup.empty())`），所以 `run-in-cgroup =` 等于"不换 cgroup"，服务照常启动。
移植版原来直接拒绝（"run-in-cgroup cannot be empty"），`dinit-check` 也说
`One or more errors/warnings issued`——检查器把一个 daemon 能跑的描述判成错误，方向就是错的。

现在空值（含纯空白，取值先去空白）按 no-op 处理：不记录 cgroup 路径，服务在 daemon 自己的
cgroup 里启动，`dinit-check` 输出 `No problems found.`，与上游逐字节一致。

**保留的两条硬化**（这两条仍然拒绝上游放行的值，但不在这份语料里，所以不占白名单条目）：
`/`（根 cgroup，`cgroup.kill` 清全会打到系统上每个进程）与含 `..` 的路径（指向代码假设之外的
cgroup）——两者在子进程入口/清理路径本来也会失败，只是原因只体现在子进程退出码上，所以整条
描述直接拒掉。

`tests/empty-value-tests.sh` 的 `empty-run-in-cgroup`/`blank-run-in-cgroup` 由"拒绝"改成
"No problems found."，daemon 侧那条由 `daemon-refuses-empty-cgroup` 改成
`daemon-accepts-empty-cgroup`（启动成功且日志里没有 run-in-cgroup 相关行）。

### 9. `run-in-cgroup` 里的 `..` 改为按上游放行

上游把值原样交给 `openat()`（`run-child-proc.cc:377` 起），内核自己解析 `..`，所以
`run-in-cgroup = a/../b` 只要两级目录存在就能跑。移植版在加载期拒了它，等于拒绝一条 daemon 能跑的
描述；而且子进程侧的 `cgroup_rel_path_resolve()` 也拒，所以这条描述在本实现里永远起不来。

现在两处一起改：

- 加载期不再拦 `..`；
- `cgroup_rel_path_resolve()` 的 `path_append()` 遇到 `..` 就**弹出前一个分量**（词法消解），
  于是入口路径和 `cgroup.kill` / 删除组用的路径仍然是同一个目录。词法消解与内核解析只在符号链接
  上有差别，而 cgroupfs 没有符号链接。

仍然拒的是"爬出根"（`..`、`../x`、`a/../..` 在没有上级分量时）与最终落在 cgroup 根的情形 ——
和 `/` 同一条硬化，理由见上一节（上游那条路径也起不来，只是原因埋在子进程退出码里）。

`tests/unit/cgroup-path-tests.c` 的 `test_dotdot` 相应改成"消解而不是拒绝"，
`cgroup_path_valid()` 现在只用于已经消解过的目标路径，注释里说清了它在那里是防御性检查。

### 本轮回归数据

| 套件 | 结果 |
|---|---|
| `meson test --no-suite long --exclude qemu-pid1-tests` | **38/38** |
| `load-tests` | **622 checks, 0 failures** |
| `tests/diff/settings-matrix.py` | **1048 例，0 意外差异，0 unused**（1046 + 本轮 2 场景） |
| 上游 `igr-tests`（`DINIT_BINDIR=build/bnew`） | **30/30** |
| `tests/runtime-tests.py` | **16/16**，port 与 reference 各 16/16，归一化后 transcripts identical |
| gcc-16（trunk）构建 | 无告警 |
