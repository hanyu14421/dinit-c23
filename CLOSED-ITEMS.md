# 已结问题清单（CLOSED-ITEMS）

这份清单给**静态审查方**在开新 issue 之前自查用，不是变更日志。

仓库里 90 余条问题全部来自逐行静态对照，没有一条来自真实用户报告。其中真的
缺陷都已修并被测试钉住，另有一批是误报或已明确拒绝的取舍。重复提交这三类问题
中的任何一类，成本都不低：一次核对、一次编译、一次回归，全部落在修复方。

开 issue 前请确认三件事：

1. **你读的是 `main` 上的代码**。找一个你已经确认的符号，`git log -1 -- <file>` 看它的最后改动；
   如果和你手上的行号对不上，你读的是旧快照。
2. **在下面两张表里查一遍**。同一根因的条目已经合并过（例如 #25/#26），重复没有增量信息。
3. **先 grep 存在的守卫，再看调用点**。本仓库最常见的误报形态是"调用点没调用 X"，而 X 由
   上一层或调用者已经做过（#59、#91 都属于这一类）。

## 已修复（106 条）

| # | 标题 |
|---:|---|
| 2 | [OOM] Guard null environment index before lookup in environment_build_from_parent |
| 3 | [Memory leak] Free temporary variable-name buffers after env-map insertion |
| 4 | [Error handling] Check env_map_table_insert result when applying set_vars |
| 5 | [Bounds] Add overflow checks to event-loop dynamic-array growth |
| 6 | [Timer] Preserve 64-bit seconds when reading CLOCK_MONOTONIC |
| 7 | [Loader] Bound parsed timeout seconds by time_t, not LLONG_MAX |
| 8 | [Loader] Validate numeric rlimits against rlim_t maximum |
| 9 | [Loader] Avoid implementation-defined conversion for LLONG_MIN |
| 10 | Emulated epoll watchers cannot be disabled or re-enabled correctly |
| 11 | Shutdown output overflow recovery can append the same read buffer repeatedly |
| 12 | Generic client reply handling may mis-handle variable-length environment event packets |
| 13 | dinit-check silently skips queued services when pending-array growth fails |
| 14 | Child fd setup leaves FD_CLOEXEC set when source already equals destination |
| 15 | Dependency-directory scanning silently drops entries on allocation failure |
| 16 | Dependency-directory scans treat readdir errors as successful end-of-directory |
| 17 | PID files with leading-zero decimal PIDs are interpreted as octal |
| 18 | Failed service-directory fd duplication makes relative env-file paths resolve from the daemon cwd |
| 19 | dinit-check ignores file_input_stack_push failures and may accept an empty service |
| 20 | dinit-check does not handle allocation failures while exporting service metadata |
| 21 | Environment-map rehash leaves a dangling bucket pointer when allocation fails |
| 22 | Repeated !import directives are incorrectly treated as out-of-memory errors |
| 23 | Gentle stop can proceed when snapshotting service dependents fails |
| 24 | Dependency-depth updates can commit incomplete results when dependent snapshot allocation fails |
| 25 | Removing a dependency can commit stale depths when the dependent snapshot allocation fails |
| 27 | WAKESERVICE can pin a service after dependent snapshot allocation fails |
| 28 | Inherited from upstream: rlimit parser accepts trailing junk after hard limit |
| 29 | Inherited from upstream: timespec parser rejects valid values near the maximum seconds limit |
| 30 | Service-directory path construction silently ignores allocation failures |
| 31 | dinit-check silently drops remote service directories when path-list insertion fails |
| 32 | Inherited from upstream: exec-status pipe treats interrupted or partial reads as successful exec |
| 33 | Shutdown subprocess output watcher is removed when read is interrupted by EINTR |
| 34 | Removing a disabled FD watcher leaves its epoll registration behind |
| 35 | Daemon and shutdown loops ignore fatal event-loop errors and can spin forever |
| 36 | Daemon ignores failures when registering signal watchers |
| 37 | System-manager startup ignores failure to register the console input watcher |
| 38 | Very distant timer deadlines overflow the degraded-loop timeout calculation |
| 39 | Shutdown proceeds after synchronous child wait fails, potentially leaving the child running |
| 40 | Shutdown subprocess setup can close redirected stdout or stderr when pipe descriptors overlap standard fds |
| 41 | System shutdown does not handle event-loop construction failure |
| 42 | Inherited from upstream: --system bypasses unsupported shutdown-type validation |
| 43 | Inherited from upstream: DINIT_CS_FD accepts trailing non-numeric characters |
| 44 | Client reply reader cannot skip environment events larger than its receive buffer |
| 45 | LISTENENV allocation failure closes the connection without an OOM reply |
| 46 | Several control reply handlers close the connection on allocation failure without an OOM reply |
| 47 | LISTSERVICES reports an empty service set when snapshot allocation fails |
| 48 | Emergency SIGINT shutdown fallback silently skips killing services when snapshot allocation fails |
| 49 | Emergency shutdown kill bypasses per-service process-kill policy and cgroup cleanup |
| 50 | Start-timeout timer failure reports startup failure without stopping the already-forked child |
| 52 | Stop-command argv allocation failure can fork a child that crashes before running the stop command |
| 53 | Main command argv allocation failure is not detected during service initialization |
| 54 | Reload can replace valid command argv with NULL after argument-array allocation failure |
| 55 | Reload can partially commit dependencies or the main command when a later argv allocation fails |
| 56 | Successful service reload silently ignores many updated settings |
| 57 | Service-load recursion limit silently drops dependencies from dependency directories |
| 58 | Cycle detection misses long ordering cycles beyond 200 dependency edges |
| 60 | Cycle detection can revisit shared dependency subgraphs exponentially |
| 61 | prepare_for_unload leaks every dependency object owned by the unloaded record |
| 62 | service_set_destroy can leave a consumer pointing to an already-freed producer |
| 63 | Forced notification FD can overwrite the service log output FD |
| 64 | Cycle detection rejects valid dependency graphs with more than 256 visited services |
| 65 | Cycle-search generation wrap can reuse stale visit stamps |
| 66 | Cycle-generation wrap clears only the current service set |
| 67 | C23 service structs drop several C++ encapsulation and immutability constraints |
| 68 | bgproc_service destructor leaks the owned pid_file string |
| 69 | service_dep endpoint immutability convention contradicts placeholder migration |
| 70 | Two process-service paths write service_state without the transition helper |
| 71 | Failed process-service dependency initialization leaks the partially initialized base record |
| 72 | In-place reload reports success after env-file allocation failure and discards the old path |
| 73 | Stopped-service reload silently ignores changed bgprocess pid-file and process UTMPX settings |
| 74 | In-place reload retains removed process-service settings instead of restoring defaults |
| 75 | In-place reload does not refresh common service-record settings |
| 76 | In-place reload does not update or validate consumer-of relationships |
| 77 | In-place reload leaves the service-description modification time stale |
| 78 | In-place reload does not refresh the per-service environment map |
| 79 | Reload accepts consumer-of changes while the service is running |
| 80 | Stop-command timeout log reports the main service PID instead of the stop-command PID |
| 81 | Readiness watcher is rearmed after the notification pipe reaches EOF |
| 82 | Realtime timers are armed relatively, so wall-clock changes do not update their deadlines |
| 83 | Expired process timers retain watcher IDs and can remove an unrelated timer after ID wraparound |
| 85 | Env-file allocation failure can leave an in-place reload partially committed |
| 86 | Ordering-only dependents are incorrectly reacquired as service holds on restart |
| 87 | Failed in-place reload can leave the service partially reconfigured |
| 88 | consumer-of setup omits upstream producer validation |
| 89 | consumer-of does not preserve upstream placeholder handling for unresolved producers |
| 91 | In-place reload does not check the updated dependency graph for cycles |
| 92 | Dependency reload cleanup matches targets but not dependency types |
| 93 | bgprocess can remain stuck in STOPPING when pid-file lookup fails |
| 94 | Stop-timeout arming failure can leave a process stop command running indefinitely |
| 95 | Start-timeout arming failure marks service stopped before child is reaped |
| 96 | no-new-privs is accepted but ignored when capabilities support is disabled |
| 98 | Variable substitution accepts malformed ${NAME:} syntax |
| 99 | Repeated env-file settings accumulate variables instead of using the final file |
| 97 | Relative include and env-file resolution can fall back to the daemon cwd when the service directory is not readable |
| 104 | dinitctl continues command dispatch after protocol-version negotiation fails |
| 103 | dinitctl signal command encodes the signal number as 16 bits instead of the protocol int |
| 101 | export-service-name is unavailable during service-setting substitution |
| 100 | export-passwd-vars values are unavailable during service-setting substitution |
| 118 | prepared-by dependency survives a reload that drops the setting |
| 109 | enable 扫描的初始化/入栈/dup 失败被报成"成功扫描"（`266027d`） |
| 110 | `@meta enable-via` 的 strndup 失败直接解引用 NULL（`266027d`） |
| 111 | `daemon_settings_init` 失败返回 false，而 false 就是 `ENABLE_LOOKUP_OK`（`266027d`） |
| 112 | 依赖目录条目入向量失败被 `continue` 静默丢弃（`104d2ad`） |
| 113 | `svc_add_dep` grow 失败在三处调用点全被忽略（`104d2ad`） |
| 114 | chain-to / consumer-of 的 strdup 失败丢关系（`104d2ad`） |
| 117 | placeholder 吸收按基础名查找参数化实例，留下同名幽灵记录（`f157982`） |
| 121 | 隐式 `<service>.d` 依赖目录扫描：后缀判断恒为假（死代码），且上游没有这种隐式目录 → 删除（`7107840`） |
| 116 | 环检测递归按边深度爆栈；改为显式栈 DFS，并把"未完成的搜索"与"发现环"分开（`7107840`） |
| 119 | before/after 只用于排序的目标被急切加载：目标描述及其依赖全被读入，目标里一条坏依赖甚至会让**引用方**加载失败；改为占位记录（`67b7719`） |
| 120 | `consumer-of` 也急切加载生产者；改为占位记录，关系挂在占位上等真记录吸收（`1990ba6`） |
| 90 | 停止态改服务类型被拒（上游支持）：记录布局按类型定，改走"旧记录出集合 → 新记录走新建路径 → `absorb_placeholder` 搬链接 → 销毁旧记录"，失败把旧记录放回集合（`f2d96d0`） |
| 122 | `cgroup_kill_all()` 与子进程入口对 `run-in-cgroup` 的解析规则不同（绝对路径、`--cgroup-path`、PID1 空状态路径下 kill 整段跳过）：改为共用 `cgroup_rel_path_resolve()`（`cgroup_base()` 把"已知但为空"与"未知"分开） |
| 123 | 运行中 reload 改 `run-in-cgroup`：进程树留在旧 cgroup，强杀清查看新路径；改为运行态禁止改动（含删除），停止态可改 |
| 124 | 入口接受 `..` 而清理拒绝：改为同一条规则——描述读取时就拒绝 `..` 组件（`dinit-check` 同样报错），"." 归一化后丢弃，入口与清理落到同一 cgroup |
| 125 | `cgroup.kill` 打整个配置 cgroup，会连带杀掉共享该 cgroup 的其他服务：改为每个服务在配置路径下建 `dinit-<服务名>` 子组，只杀自己的组；建不出时退回直接挂载且不写 `cgroup.kill` |
| 126 | 控制 socket 接受循环遇 `EINTR` 当作队列空：边缘触发监听下会丢掉已排队连接；改为 `EINTR` 重试、`EAGAIN` 结束、其他错误记日志 |
| 127 | `GETALLENV` 回复长度由 `size_t` 窄化成 `unsigned` 入队：超过 `UINT_MAX` 时长度截断而头部仍描述全量；改为先判界，超出走协议 OOM 回复 |
| 128 | `ADD_DEP`/`RM_DEP` 把分配失败报成 NAK 或直接断连：更新器新增 `failed_oom`，分配失败走 `CP_RPLY_OOM` 关闭，深度/环拒绝仍回 NAK |
| 129 | 客户端解析 `QUERY_LOAD_MECH` 忽略包自带的长度字段：改为按 `pktsize` 记账，条目数/字符串长度越界即在分配前拒绝，并要求恰好落在包头声明末尾 |
| 131 | 替换型 reload 销毁旧记录后 handle 会指向已释放内存：按报告路径实际不可达（`has_lone_ref` 用 listener 数当唯一引用，另一连接持有 handle 时 reload 直接 NAK，已在 cptests 里钉住），仍加固为 `service_record_destroy()` 前调用 `control_conn_replace_service()` 把各连接里指向旧记录的 handle 改指新记录并迁移 listener |
| 132 | `service_record_absorb_placeholder()` 对非管道型替换仍无条件继承 log consumer：管道已关却把 consumer 的 back-link 挂到永远不写数据的新记录；改为只在 PROCESS/BGPROCESS/SCRIPTED 时继承，否则解除 consumer 关系 |
| 133 | `service_record_absorb_placeholder()` 只搬依赖边、不搬获取/传播状态：`required_by`、`start_explicit`、六个 prop 位与三个队列节点都留在将被销毁的记录里；按本仓守卫该状态下不可达（unload/reload 要求停止+lone ref，ADD_DEP 在目标起不来时回滚并 NAK，已实测），仍补全迁移并在 `service_record_destroy()` 里防御性出队 |
| 135 | `has_lone_ref()` 用 listener 数当"只有一个客户端持有"的替身，句柄与 listener 的对应全靠 `control.c` 的约定、无处校验：新增 `control_conn_is_only_holder()`（跨连接数句柄）供 unload/reload 守卫直接用，并新增 `control_check_handle_invariants()` 双向校验句柄映射与 listener 注册（cptests 里含人为失配的反例） |
| 134 | 重启频率的区间比较用了 `<=`，上游是 `int_diff < restart_interval`：恰好等于 `restart-interval` 时上游开新区间并清零计数，本仓仍算在旧区间内、多拒一次重启；新增 `dinit_timeval_lt()` 并改判 |
| 136 | `consumer-of` 只对 `ST_PROCESS` 生效，上游对 `PROCESS`/`BGPROCESS` 一视同仁：新增 `service_record_can_consume()`，把新载入连接、`check_settings_for_reload()`、reload 准备/提交、`load_service_undo_consumer_link()`、`base_process_service_get_input_fd()`、`service_set_destroy()` 六处统一改用；BGPROCESS 消费端现已真正拿到 producer 输出 |
| 137 | `control_conn_replace_service()` 忽略 `service_record_add_listener()` 的返回值：新记录注册失败时会留下"有句柄无 listener"的连接；改为在 absorb 里整体搬 listener 数组（无分配、不会失败），并对残留失败走连接 OOM 关闭，绝不让句柄活得比 listener 长 |
| 138 | absorb 不搬 `dept_pinned_started`（以及 `pinned_started`/`pinned_stopped`）：计算的传递性 pin 在下一次传播前没人重算，期间被依赖方释放就会意外解除 pin；三者一并迁移 |
| 139 | 类型变更的替换型 reload 把所有旧链接都搬到新记录，而新记录已按新描述建好了自己的依赖：仍保留的依赖变成两条同源边（各持一次获取），被删掉的依赖被复活；改为只搬属于"其他服务描述"的 before 边，旧描述自己拥有的出边先撤销（撤销放在容量预留成功之后，失败即不改动） |
| 140 | 替换掉的旧记录用 `service_record_destroy()` 销毁，不走 vtable 析构、也不释放记录本身：进程类记录的子进程/定时器/watcher/argv/env 全部泄漏，每次成功的类型变更 reload 约 1 kB；改用 `service_record_destroy_record()`（absorb 的 placeholder 路径同改）。重新打开后补完的另外五处回滚路径（`apply_common_record_settings` 失败、`service_set_add_service` 失败、`update_depenencies` OOM 回滚、依赖错误回滚、rejected reload 的 `created_consumer_ph`）同改；依赖错误回滚这条实测每次失败加载约 1.3 kB，2000 次 2.6 MB |
| 142 | 数字解析比上游宽松：`parse_uint_internal()` 在数字后跳过空白仍判成功（引号包裹的 `"5 "` 会被接受，上游 `stoull` 因 `ind != length` 拒绝），`parse_snum_param()` 剥掉负号后把 `+1` 交给无符号解析（`-+1` 被接受，上游 `stoll` 拒绝）；改为数字后必须正好到末尾，负号后必须紧跟数字 |
| 143 | `ioprio = none` 被丢弃：`none` 编码为 0，与"未设置"同值，`apply_common_proc_settings()` 用 `settings->ioprio > 0` 判断，显式重置永远不生效、子进程继续继承守护进程的 I/O 优先级；改为按 `ioprio_is_set` 判断（上游把 -1 当未设置、>= 0 一律应用） |

## 未采纳（4 条）

| # | 标题 | 结论 |
|---:|---|---|
| 26 | Removing a dependency can commit stale depths when the dependent snapshot allocation fails | 与 #25 根因、调用点相同（`rm_service_dep()` 在 dependents 快照分配失败时提交过期深度），两处一起在 `bd25709` 修 |
| 51 | Failed timer re-arm leaves a stale watcher ID that can later remove an unrelated timer | 误报，开完后由审查方自己改写：`proc_timer_arm_rel()` 把新 ID 直接赋给 `timer->id`，不存在残留 ID |
| 59 | In-place service reload can commit dependency cycles without checking them | 误报，审查方自己推翻：reload 在 `loading_names` 栈内执行，递归加载回自身时守卫已经拒绝，不需要在 reload 分支单独调 `dep_graph_reaches_self()` |
| 84 | Consumed child watchers retain stale IDs that can unregister another child after ID wraparound | 误报，审查方自己推翻：`process_child_callback()` / `stop_child_callback()` 都会走到 `proc_child_watch_stop()`，陈旧 ID 不会留下 |

## 提 issue 前建议的写法

每条新 issue 带上是"当前 `main` 的 commit"和"能否用三条命令复现"。前者让时滞问题自己暴露，
后者区分"我读出来的"和"我验证过的"——这两者的价值差三倍。
| 144 | 数字形式的 `run-as` 被塞进守护进程的主组：`apply_common_proc_settings()` 在 uid 与 gid 都"未显式"时写 `bps->run_as_gid = getgid()`，于是子进程走显式组分支（`setgroups(0)` + `setregid(守护进程组)`），目标账号的主组和附加组全丢；上游数字化 `parse_uid_param()` 不动 `group_p`，子进程用 `getpwuid()` + `initgroups()` 解析账号。改为不再代入守护进程 gid（`!USE_INITGROUPS` 构建仍在这里解析主组） |
| 141 | 类型变更 reload 恢复失败把旧记录原地抛弃时只拆了依赖边（`prepare_for_unload()`），没拆 `consumer-of`：`log_consumer`/`consumer_for` 这一对不是 `service_dep_t`，被抛弃记录作生产者时消费方的 `consumer_for` 指向已释放存储（它的 stdin 管道随记录消失），作消费者时生产方的 `log_consumer` 同样悬空。新增 `service_record_detach_consumer_links()` 两个方向都拆，且只在"话题仍属于本记录"时清对方的反向指针。issue 原文说两处分支都没调 `prepare_for_unload()`，实际都调了（依赖半边早已处理），真正缺的是消费半边；上游不需要是因为它不原地抛弃记录 |
| 145 | `capabilities = ...` 把 libcap 的分配失败当语法错误：`cap_iab_wrapper_parse()` 只返回 `iab != nullptr`，`ENOMEM` 与非法文本不可区分。改动：解析前清 `errno`，空串直接拒绝时也清（避免上一处遗留的 `ENOMEM` 把"不允许空值"变成 OOM），handler 先取 `errno` 再分流——`ENOMEM` 走 `report_oom_in_description()`，其余仍是 `invalid capabilities`。本机无 libcap 头，这段代码平时不编译；用 stub 头+桩库以 `-Dcapabilities=enabled` 编全树并通过 `dinit-check` 验证三条路径（ENOMEM→out of memory、`bad-list`→invalid capabilities、合法值→无问题），关掉 ENOMEM 分支则第一条变回 `invalid capabilities: ENOMEM` |
| 146 | `export-passwd-vars` 的 `getpwuid()` 失败一律报 "could not get password information"，看不出是账号不存在还是数据库读不了。按上游分流：`errno == 0` 为不存在，否则带 `strerror()`；分流抽成 `passwd_lookup_error_reason()` 以便测试。同文件 `getpwnam` 路径早已如此 |
| 147 | 四个 `SETTING_RLIMIT_*` 在 `find_rlimits()` 分配失败时 `if (rl != nullptr)` 静默跳过：描述里写的限制被丢掉，服务随后按继承来的限制启动，且记录里看不出差别（上游 `emplace_back()` 抛 `bad_alloc` 即加载失败）。改走 `apply_rlimit_setting()` → `report_oom_in_description()`。测试没有另写：把四个不同资源的 rlimit 加进 `oom-tests` 的被扫描述（每个都要自己的 vector 条目=独立注入点），"成功加载必须应用所有设置"的断言顺带要求四条都在，于是整条 failalloc 扫描成为这条修复的检查（1424 个注入点 0 不一致；把修复退回则 arm=435 变不一致） |
| 148 | `cap_root` 把库目录硬编码成 `usr/lib/x86_64-linux-gnu`，而选项描述是 `usr/lib/<triplet>`：任何交叉 sysroot（aarch64-linux-gnu、musl 三元组、或直接 `usr/lib`）即使头文件和库都在也会被判 "libcap not found"。改为在 `usr/lib/<triplet>`、`usr/lib`、`lib/<triplet>`、`lib` 里探测现有目录，并新增 `-Dcap_libdir` 覆盖 |
| 149 | Meson < 0.63 没有 `find_library(static:)`，`-Dstatic_link=true` 时普通查找会接受共享 `libcap.so`：配置通过，等整棵树编完才在链接期报 `cannot find -lcap`。旧版本改为直接探测静态链接（`-static` 下 `cap_get_proc()` 无法从 `.so` 解析，探测成功即证明 `libcap.a` 在位），探测失败时 `auto` 降级、`enabled` 报错 |
