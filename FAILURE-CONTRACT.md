# 失败语义契约（Failure Contract）

这份文档是 C++ → C 移植第四层（"系统性验证与收敛"）的产物。它不描述功能，只描述**失败**：
每个可能失败的操作，在哪一步可以失败、失败怎么传播出去、谁负责释放、失败之后系统处于什么状态、
以及哪条测试在守它。

用途是**可核对**：评审和后续维护者不必读代码就能判断"这个改动有没有破坏契约"。任何一条被改动，
要么对应的测试变红，要么必须同时修改本文并写清为什么允许例外。

## 一、全局规则

- **R1 先分配、后提交**。可能失败的分配全部发生在状态修改之前；提交阶段（哈希插入、列表追加）
  依赖前面已完成的 reserve，因此"提交失败"不得成为修改了一半的理由。
- **R2 失败必须可见**。返回 `bool` 或带 `failed` 标志的结构；不允许"失败但返回成功"，
  也不允许"失败但静默降级"。调用方必须检查 —— 这条比返回值类型更重要：
  第 24 轮之前 `environment_set_var()` 已经是 `bool`，但没人检查返回值。
- **R3 不交半成品**。构建类函数失败时结果为空，而不是"能用的部分"。判断标准是：**调用方能否
  不读源码就知道这份结果不完整**。做不到就必须整体失败。
- **R4 失败 ⇒ 旧状态不变**。修改类操作失败后，变量/集合/记录保持调用前的样子，不出现
  "既不是新值也没有旧值"。
- **R5 资源归属单一**。每个指针只有一个所有者；移交所有权必须写在函数注释里
  （`env_list` 归 `env_map_t`、`dinit_string` 归调用方、FD 归 `base_process_service`）。
- **R6 OOM 不是特例**。所有分配都假设会失败；测试用 `libfailalloc.so` 逐个分配点注入，
  而不是只测"内存充足"的路径。

## 二、逐操作契约

### 1. 环境构建（`src/env/dinit-env.c`）

| 操作 | 失败条件 | 传播 | 资源 | 失败后状态 | 覆盖 |
|---|---|---|---|---|---|
| `environment_build()` / `_excluding()` / `_from_parent()` | 列表追加、名字 `malloc`、索引 `env_map_ensure_table()`、索引插入、父 map 构建 | 置 `env_map_t.failed`（`env_map_fail()` 清空并置位），返回空 map | map 自持 `env_list` + 索引表，`failed` 时不保留任何条目 | 空环境 + `failed`；调用方必须丢弃 | `env-oom-tests` 224 注入点 / 375 checks；`probe_build_direct()` |
| `env_map_ensure_table()` | 表结构或 buckets `malloc` | 返回值 false | 表归 map | 表不变（可能仍为 NULL） | 同上（含相邻双点注入） |
| `env_map_lookup()` | 查名缓冲 `malloc` | 返回 NULL（与"未定义"同形，但调用方都在构建成功之后使用） | 缓冲即用即释 | 无副作用 | 同上 |
| `dinit_hashset_reserve()` | 扩容分配 | 返回值 false，**不扩容、不写输出** | 集合旧 buckets 保留 | 集合原样 | `probe_atomic()`、`case_add_service_oom()` |

关键不变量：**"哪些变量该出现"只由集合成员关系决定，与索引是否可用无关**。被 undefine 的名字
在拷贝父条目时按名跳过（纯查找，不分配）；不再有"先整份拷贝、再靠索引逐条删"的第二步。

### 2. 环境修改（同文件）

| 操作 | 失败条件 | 传播 | 失败后状态 | 覆盖 |
|---|---|---|---|---|
| `environment_set_var()` / `set_var_join()` | reserve、`malloc(name)`、`strdup(copy)` | 返回 false | 旧值、旧标记全部原样（提交阶段不可能失败） | `probe_set_var()`、`probe_atomic()` |
| `environment_import_parent_var()` | reserve + `strdup` | 返回 false | 仍是原来的自己值 | `probe_atomic()` 第 3 段 |
| `environment_undefine_var()` | reserve + `strdup`（仅 `keep_parent_env` 时） | 返回 false | 变量仍在（**不会**变成"继承"） | `probe_atomic()` 第 2 段 |
| `environment_merge_from()` | 逐条 `set_var` | 返回 false | 已合并的条目保留（**整体非原子**，见第五节） | 无专门注入 |

### 3. 服务加载（`src/service/load-service.c`）

| 操作 | 失败条件 | 传播 | 失败后状态 | 覆盖 |
|---|---|---|---|---|
| `daemon_settings_init()` | `environment_build()` 失败 | 返回 false → 三个调用点各自 `report_service_error` + 拒绝加载 | settings 内部 map 已释放 | `load-tests`、`oom-tests` |
| env-file 分支重建 | `environment_build_from_parent()` 失败 | `report_service_error` + `goto cleanup` | 服务记录销毁，不加载 | `env-file-tests`、`env-oom-tests` |
| pre-pass 后的重建 | 同上 | `report_service_error`（计入 `load_description_errors` → 加载失败） | 描述被视为有错 | 同上 |
| `dinit-check` 两遍解析 | 同上 | 返回 `CHECK_LOAD_READ_ERROR`（退出码 1） | settings 释放、`argval` 释放 | `check-tests` |
| `service_set_add_service()` | 集合扩容/插入 | 返回 false → 销毁记录并 `return nullptr` | 不注册半个服务 | `oom-tests` `case_add_service_oom()` |
| 描述解析（`read_setting_value()` 等） | 字符串追加 | 记 `oom:` 解析错误 → 服务不加载 | 描述文件不产生半套设置 | `load-tests`、`oom-tests` |
| `dio_istream_get_line()` | 行缓冲追加 | 置 `is->string_failed` → 上层识别为**错误**（不是 EOF） | 输入栈失败，不返回截断内容 | `oom-tests`（第 24 轮由注入点位移暴露） |

### 4. 进程与事件（`src/service/proc-service.c`、`src/core/`）

| 操作 | 失败条件 | 传播 | 失败后状态 | 覆盖 |
|---|---|---|---|---|
| 启动阶段读环境 | `environment_build_from_parent()` 失败 | `goto failure_out`，stage 记为 `ES_READ_ENV_FILE` | 服务进入失败流程，不 exec | `proctests --oom` |
| `proc_timer_arm_rel()` | `timerfd_create` / 定时器注册 | 返回 false；stop 超时场景下**直接 SIGKILL** | 不留"等一个永远不来的定时器" | `proctests`、`system-timer-tests` |
| `dinit_grow_capacity()` / `_to()` / `dinit_checked_add()` | 扩容或加法溢出 | 返回 false，**不写输出参数** | 容器与容量原样 | `oom-tests`（32 处统一后） |
| `dvec_resize()` | 上述 helper | 返回 false | 向量长度不变 | `event-loop-tests`、`oom-tests` |
| 取服务名（`dinitctl` 的 `get_service_name()`） | 名字为空 | 返回 `strdup("")`；绝不把 `ha_string_cstr()` 的字面量交出去 | 调用点无条件 `free()` 返回值，字面量会 abort | 返回值恒为自有堆指针或 NULL | 端到端 `dinitctl` 脚本；clang 的 bad free 消失 |
| 环境索引表补建（`env_map_ensure_table()`） | `var_map_opaque == NULL`（`env_map_init()` 的分配失败） | 只调 `env_map_table_alloc()`，**绝不**再走 `env_map_init()` | 复位 `env_list` / 容量 / `failed` 只允许发生在不拥有内容的 map 上 | 补建失败由调用者 `env_map_fail()`，绝不返回一个更空的成功环境 | `envtests` 22、`env-oom-tests` 224/375；定向用例待补（第 182 条） |
| 卸载时搬迁排序依赖（`service_set_unload_service()`） | 无 placeholder / 预留失败 | 预留失败 → `false`，依赖图保持原样；成功后**只搬指针**，不再有可失败的步骤 | 依赖对象只存在于一个 `depends_on` 和目标的 `dependents` 里，**移动不复制**，反向链接无需改写 | `failed` 时图不变；成功后对象身份不变（同一个指针挂在 placeholder 上） | `load-tests` 的 identity 断言（旧复制实现 2 failures，新实现 0） |
| 卸载时清理剩余 `dependents`（`service_record_prepare_for_unload()`） | 目标服务的 `depends_on` 里找不到该依赖 | `DLOG_WARN` 并**保留原图**，绝不删除别的依赖 | 下标必须来自匹配成功的那一次，不能用 `0` 当默认值 | 图保持一致；空列表下不越界 | `proctests` / `load-tests`；第 183 条 |
| 依赖图不变量（全图） | 任一 `service_dep_t` 的所有者或引用者不是恰好 1 个 | `service_set_check_dependency_invariants()` 返回违规数，测试用 `CHECK_MSG` 断言 0 | 每链接一所有者（`from->depends_on`）+ 一引用（`to->dependents`） | 返回 0 才算图一致 | `load-tests` 401（逐类型 + 链式 + 身份断言）；ASan 无 `ERROR: AddressSanitizer` |
| 清理失效 placeholder（`prepare_for_unload()`） | placeholder 不再被引用 | `service_record_destroy_record()` **一次**释放记录（它内部已按 vtable 决定是否 `free`） | vtable destroy 自带 `free()`，外层不得再 `free()` | 无双重释放 | `case_unload_chain`（旧代码实测 `double free detected`，现 0） |
| 卸载请求（`service_set_unload_service()`） | 依赖图存在无法解释的链接 | `service_record_unload_preconditions_ok()` 全集合双向只读校验；不通过则返回 false，控制连接回 NAK | 记录即将被销毁，任何无法解释的链接都会连证据一起消失 | 图逐字节不变 | `case_unload_refuses_corrupt_graph`（取消拒绝 → 段错误） |
| 排序链接迁移（`service_record_migrate_ordering_links()`） | 预留容量不足 | 把已搬链接改回 `from`/`to` 并塞回原数组，返回 false（源数组只减不增，回滚不可能失败） | 要么全搬、要么一条不搬 | 调用前的图 | `case_migrate_short_reservation`（不回滚 → `target kept 4 links / core owns 1`） |
| 客户端工具早退（`dinitctl` / `dinit-monitor`） | 任意失败分支 | `rc = 1; goto finished;` | 容器由单点释放，不在每个 `return` 前复制 | 返回 `rc`，不返回硬编码的 0 | `meson test` 22 项 |
| `dinitctl -p` 的控制套接字参数 | 未指定（默认路径） | 不复制到堆，`control_socket_arg` 直接指向 `argv` | **不拥有**，因此任何出口都不需要释放 | 第 181 条：消除资源比管理资源便宜 | `dinitctl` 脚本测试；clang `unix.Malloc` 的 317 / 750 消失 |
| 控制套接字路径（`control_socket_path`） | 用户用 `-p` 指定时它指向 `argv` | 连接成功后立即 `free` 并置 NULL（仅在非用户指定时） | 两处 `free` 全在 `if (!user_specified_cs_path)` 内 | 连接之后的 30 多个 `return` 都不再涉及该指针 | 端到端连接测试；clang 750 消失 |
| 客户端工具中的 `ha_string_t`（`sd_dir` / `name` / `sdf_path`） | 块内多个 `return` 绕过块末 | 块末释放 + 块内每个出口逐个释放；最后一次使用后立即释放 | 按**资源**找全出口，不按报告行号打补丁 | 同一资源的所有路径都释放 | clang 1237 / 1261 / 1830 / 2017 消失 |
| 卸载时搬运 `DT_BEFORE` 依赖（`service.c`） | `n_before == 0` | 仍分配 1 个元素的指针数组 | 不依赖 `calloc(0)` 的返回值 | `new_deps` 在任何路径下都非空 | `oom-tests` 764 个注入点全过 |
| 向量扩容（`dvec_reserve()` / `dvec_push_back()`） | `elem_size == 0` 或 `new_cap * elem_size` 溢出 | 返回 `false`，调用者按 OOM 处理 | 不产生"零字节分配"的槽位，不写 `realloc(p, 0)` | `proctests` / `load-tests` / `oom-tests` 全绿；clang `unix.Malloc` 的 9 条由这一处解释 |
| 设置客户端的 `FD_CLOEXEC`（`bp_set_cloexec()`） | `F_GETFD` 或 `F_SETFD` 返回 -1 | 报错并**放弃启动**（control socket 手动清理 / notify pipe `goto out_cs_h`） | 服务停在 `SS_STOPPED`，不 fork | `proctests` `case_cloexec_fail_start()`（F_SETFD 注入失败） |
| `dinit_event_loop_add_timer()` 的**每一个**调用点 | 返回 `DINIT_WATCHER_INVALID`（分配失败 / id 耗尽 / 参数为空） | 见下 | 见下 | 除 daemon/shutdown 两处外均有覆盖 |

**定时器注册失败的统一规则**（第 29 轮收口，5 个调用点逐个核对）：

| 调用点 | 失败后必须做的事 |
|---|---|
| `proc-service.c` `proc_timer_arm_rel()` | 返回 `false`；调用者据此**自己推进状态机**（stop 超时直接 SIGKILL），不得等回调 |
| `dinit.c` `flush_log()` | 立即置 `log_flush_timer_expired`，不等 5 秒刷写定时器 |
| `dinit.c` `shutdown_watch_cb()` / `dinit_main()` | 打一条 WARN 后放弃；句柄保持 `INVALID`，**不重试**（回调入口先置 INVALID 保证幂等） |
| `shutdown.c` 关机超时 | 跳过等待，立即 `kill(-1, SIGKILL)`：等一个来不了的定时器等于卡死关机 |

"打日志后继续"和"直接走更激进的路径"的分界是**等待会不会自己结束**：只是少一条诊断报告
（`dinit.c` 两处）就继续；等待本身无法结束（`shutdown.c`、`proc_timer_arm_rel` 的 stop 超时）
就必须自己推进。

### 5. 控制协议与工具（`src/control/control.c`、`src/tools/`）

| 操作 | 失败条件 | 传播 | 失败后状态 | 覆盖 |
|---|---|---|---|---|
| QUERYENV 构建环境 | `environment_build()` 失败 | `control_conn_do_oom_close()` + `return false` | 连接关闭，不发残缺环境 | `cptests`（协议层）、`env-oom-tests` |
| SETENV 修改全局环境 | 五个 env 函数之一失败 | 回 `CERR_OOM` 之类的失败包，**不改** `main_env` | 守护进程环境原样 | `cptests`、`probe_atomic()` |
| `dinitctl` 协议读取 | 字符串追加失败 | `CERR_CSTR` + `EXIT_FAILURE` | 进程退出，不打印半行结果 | `dinitctl-enable-tests`、`oom-tests` |
| `dinit-check` 环境构建 | 同上 | 打印错误、返回 1 | 不产出"看似完整"的报告 | `check-tests` |
| LOADSERVICE 失败原因 | 加载失败且 `load_description_errors` 增加过 | `load_error_was_dep` 选 `CP_RPLY_SERVICE_DESC_ERR`（自身描述）或 `CP_RPLY_SERVICE_LOAD_ERR`（依赖/系统读取/循环依赖） | 两处都行，但**码必须对** | `oom-tests`（`error-class` 176 点） |

**加载失败的原因归类**（`load_error_was_dep`，唯一用途是选协议错误码）：

| 失败的来源 | 取值 | 协议码 | 覆盖 |
|---|---|---|---|
| 服务自身描述或配置存不下来（解析错误、`settings` 初始化、socket / chain-to / 描述目录复制、passwd 变量导出、export-service-name、环境合并、吸收占位记录、reload 时 log consumer 冲突） | `false` | `SERVICE_DESC_ERR` | `oom-tests` `error-class` |
| 依赖加载失败（`couldn't load dependency`） | `true` | `SERVICE_LOAD_ERR` | `oom-tests` |
| 循环依赖（加载栈重名、`dep_graph_reaches_self`） | `true` | `SERVICE_LOAD_ERR` | `oom-tests`、`load-tests` |
| 描述文件存在但读不了（`open` 失败；对应上游 `service_load_error`） | `true` | `SERVICE_LOAD_ERR` | 代码路径，未单独注入 |
| 描述文件不存在（`find_service_file` 失败，不增加 `load_description_errors`） | — | `NOSERVICE` | `cptests` |

上游判据是异常类型（`src/control.cc:182-204`：`service_description_exc` → DESC_ERR，
`service_not_found` → NOSERVICE，其余 `service_load_exc` → LOAD_ERR），本移植用同一条件。
注意：`control.c` 只在 `load_service_description_errors()` 变化时才回 DESC_ERR/LOAD_ERR，
所以"失败但不计数"的路径会被报成 `NOSERVICE` —— 新增失败分支时必须同时计入。

### 6. 服务记录配置提交（`src/service/service.c`、`load-service.c`）

服务记录上的字符串字段是"服务被配置成什么样"的唯一记录，丢掉一个就等于换了一个服务。
三个 setter 原来是 `void` + 先 `free` 再 `strdup`，失败既不报告也把旧值弄没了。

| 操作 | 失败条件 | 传播 | 资源 | 失败后状态 | 覆盖 |
|---|---|---|---|---|---|
| `service_record_set_socket_details()` | 路径 `strdup` | 返回 false → `create_service_from_settings()` 记 `load_description_errors`、销毁记录、`return nullptr` | 旧路径由 setter 释放，新路径归记录 | 旧的路径与权限/属主全部保留 | `case_record_config_oom()`、`oom-tests` 763 点 |
| `service_record_set_chain_to()` | `strdup` | 同上（**先**复制，成功才释放 `settings->chain_to_name`） | 同上 | 旧的 chain-to 目标保留 | 同上 |
| `service_record_set_service_dsc_dir()` | `strdup`；调用方 `path_copy` 分配失败 | 返回 false / 记录加载失败 | `path_copy` 本地释放，记录持有副本 | 旧目录保留 | 同上 |
| `service_record_init_loading()` | `service_record_init()` 失败（名字分配） | 返回 false，**不置** `is_loading` | 记录由调用方销毁 | 记录仍是"未初始化"，不会被当成加载中 | `case_record_config_oom()` 第 4 段 |

两条顺序约束（本轮由 `oom-tests` 的注入点位移暴露）：

1. **销毁前必须断链**。`load_reload_inner()` 里失败时记录已经进入依赖图（甚至吸收了占位记录），
   直接 `service_record_destroy()` 会让依赖方持有悬垂 `service_dep_t`。
   失败路径统一为 `service_record_prepare_for_unload()` → `service_set_remove_service()` →
   `service_record_destroy_record()`（用 `destroy_record`，否则记录本身泄漏）。
2. **会失败的配置提交要放在建链接之前**。记录目录（`service-dsc-dir`）的复制现在发生在
   consumer-of 链接与占位记录吸收之前，所以失败时记录还是"干净的"，销毁不需要还原任何关系。

已核实无需改动（否则会重复做同一件事）：`base_process_service_set_env_file()` 与
`process_service_set_utmp_id()/set_utmp_line()` 已经用 `setup_incomplete` 拒绝启动；
`process_service_line()` 里所有 settings 字段的 `strdup` 都走 `report_oom_in_description()`；
`control_conn_environ_event()` 分配失败直接 `control_conn_do_oom_close()`；
`service_record_get_dependents()` / `service_set_list_services()` 失败返回空快照（查询接口，
"没有依赖/没有服务"是可观察的空结果，不是半成品）。

## 三、故意偏离上游的五处

这些**不是**移植遗漏，是刻意选择，改回去之前请先读理由：

1. **`proc_timer_arm_rel()` 失败 = 立即 SIGKILL**。上游在定时器立不起来时继续等（等于无限等待）。
   我们选择"确定地杀掉"，因为"等一个永远不会触发的超时"会让停止流程永久挂住。
   见第 168 条与 §4 相关条目。
2. **环境构建失败 = 拒绝加载服务**。上游抛 `service_load_exc` 终止加载；我们早期版本选择
   "索引降级、列表照用"，第 25 轮证明那会让 undefine 的变量泄漏，因此改为显式失败。
3. **`dio_istream_get_line()` 分配失败不当作 EOF**。上游用异常，移植时若把它当 EOF，
   "描述文件截断一半"会变成"加载成功但少了一半设置" —— 静默的错误语义。
4. **子进程一退出就清 `pid`**：不再留下可被 `status` 读到的残留 PID。
   上游的 `get_pid()` 直接返回 `pid` 字段，该字段要到退出处理的后半才清零；因此在一个
   已退出但尚未清账的记录上（例如 restart 限流/延迟窗口里的 `STARTING`）`dinitctl status`
   会打印一个**已经退出的进程**的 PID。我们把 `pid` 清零放在退出处理的前面，所以不打印。
   判定：报一个不存在的 PID 只会误导排障，正确性 > 与上游逐字节一致。
   可观察窗口约 150 ms（实测：`restart-limit-count = 2` 时 `STARTING` 只持续到第三次尝试
   结束），差分夹具因此不在这条窗口上比对——`tests/run3.sh::restartlimit` 采样按时限之后的
   稳定态（`STOPPED (terminated)`），两侧逐行一致，不引入任何过滤。
5. **`shutdown` 里子进程 `dup2` 前清 `O_NONBLOCK`**。上游 `shutdown.cc` 不读该标志，
   子进程输出在非阻塞管道上可能被丢弃；这里清掉再 `dup2`。

## 四、变更流程

1. 改任何可能失败的路径 → 先确认它在本文哪一行。
2. 加了新的失败分支 → 必须有测试能变红（`oom-tests` / `env-oom-tests` / `proctests --oom`
   / 脚本测试之一），并在本文补一行。
3. 做了变异验证（把修复改回去）→ 记录"哪几条断言红"，写进 `CONVERSION-REPORT.md`。
4. 如果这条例外必须保留 → 写进第三节，并给出为什么"正确性 > 与上游一致"。

## 五、尚未纳入契约的部分（诚实清单）

- `environment_merge_from()` 整体非原子：逐条 `set_var`，中途失败会保留已合并的条目。
  三个调用方失败后都会销毁整条服务记录，对外无可观察影响，所以暂不引入整体回滚。
- `read_string_from_buffer()`（`dinitctl.c`）仍把 `ha_string_cstr()` 的内部指针交出去，
  string 本体泄漏（第 24 轮只补了失败分支）。属于所有权模型问题，不影响正确性。
- 真实 `fork` + `exec` 的子进程侧没有注入覆盖（假 fork 下子进程分支不执行）。
- 控制协议的在线 reload 没有注入器（逐字节协议测试，没有分配失败注入）。
- ASan 下测试侧既有泄漏（`proctests` / `load-tests` / `cptests` / `iostream`）未清理，
  它们会掩盖同量级的产品侧小泄漏。
- `dinit.c` 的两处 timer 注册失败、`shutdown.c` 的一处，**没有注入覆盖**：daemon / shutdown
  主流程不在单测目标内，注入需要精确 arm 到启动序里的那一次分配，收益低于噪声。目前只有
  编译 + 审查 + 集成测试覆盖（第 174 条已如实记录）。
- `bp_open_mode()` / `bp_openat_mode()` 目前没有调用点（全部 `bp_open`/`bp_openat` 调用都不带
  `O_CREAT`），只有 `proctests` 的 `case_baseproc_wrappers()` 在用；真正要走 mode 的调用必须
  改用它，不能退回两参版本。
- clang static analyzer 未执行（本机无 clang）；GCC `-fanalyzer` 用 `-Danalyzer=true` 跑过
  （第 175 条）。**注意方法**：必须真实编译（`-c`），`-fsyntax-only` 下 analysis pass 不会运行
  —— 第 174 条曾因此得出"0 条诊断"的假阴性。
- 静态分析的**门禁**是 `tests/analyzer-check.sh <builddir>` + `tests/analyzer-baseline.txt`
  （按"文件 + 诊断类别"比对，新增即失败）。`-Danalyzer=true` 里的 `-Wno-error=` 只是让已知
  误报不打断构建，不能当成门禁——按类别降级会连同类真问题一起放过（第 176 条）。
- 静态分析里四处**已裁定误报**（不是未修，是分析器精度所限，依据见第 175 条）：
  `move_fd()` 的 `dup2`（`-Wanalyzer-fd-leak`）、`add_service_dep()` 的 NULL 检查
  （`-Wanalyzer-null-dereference`）、`dinit-monitor` 的 `cargv` 双循环释放
  （`-Wanalyzer-malloc-leak`）。`-Danalyzer=true` 下这三类只降级为 warning，不关闭检查；
  由 `tests/analyzer-baseline.txt` 逐条登记。

### 描述文件里的数值越界（第 43 轮）

原则：能被解析但目标类型表示不了的值，**按解析错误拒绝**，绝不静默回绕。判定在转换之前完成——
"先转成目标类型再回读比较"本身就把越界值带进了实现定义行为。

| 操作 | 失败条件 | 传播 | 资源 | 失败后状态 | 覆盖 |
|---|---|---|---|---|---|
| `parse_timespec()` 秒 | 超过 `time_t` 能表示的最大值（`timespec_sec_max()`，从类型推导，非 `LLONG_MAX`） | `report_parse_error` → 该设置不生效、服务加载失败 | 无分配 | `ts` 保持解析前内容，不写入回绕值 | `case_timespec_seconds_range` |
| `parse_rlimit()` 软/硬 | 超过 `rlim_t` 能表示的最大值（`rlimit_max_value()`；`-` 仍代表 `RLIM_INFINITY`） | 同上 | 无分配 | 该 rlimit 项不写入 | `case_rlimit_type_max` |
| `parse_snum_param()` 负值 | 量级超过 `LLONG_MAX+1` | 同上 | 无分配 | 返回 0 且已报错（调用方以错误状态为准） | `case_snum_minimum` |
| `dinit_timeval_from_timespec()` | 无失败路径（纯转换） | — | — | 秒按 int64 直传，纳秒按 int32 窄化且 `timespec` 保证不越界 | `timer-heap-tests`（含反向对照） |

### 本轮新增的两条边界（第 44 轮）

| 操作 | 失败条件 | 传播 | 资源 | 失败后状态 | 覆盖 |
|---|---|---|---|---|---|
| 变参格式包装（`report_parse_error()` / `report_service_error()` / `log_fmt_unknown()` / 测试侧 `problem()` / `write_service()`） | 格式串与实参类型不匹配 | 编译期（`-Wformat=2` + `DINIT_PRINTF_FMT`；无属性时这类调用**完全不被检查**） | 无 | 不进入运行期 | 独立探针：有属性报 `-Wformat=`，无属性静默 |
| `getrlimit()`/`setrlimit()` 的资源 id | — | 不走失败路径；`rlimit_arg()` 只做 `int → __rlimit_resource_t` 的定点转换（glibc），非 glibc 恒等 | 无 | 记录里的 `resource_id` 仍是 `int`，设置加载代码不感知 libc 枚举 | `case_rlimit_bounds`、`case_rlimit_type_max` |

### 子进程启动失败时的 errno（第 45 轮）

`failure_out` 的语义是"把 errno 通过状态管道交给父进程"，所以**每个跳转分支都必须制造 errno**。

| 分支 | 失败条件 | errno 由谁产生 | 覆盖 |
|---|---|---|---|
| `notify_fd == -1` 而要求固定 fd 号 | 配置错误（当前不可达，见第 188 条） | 显式 `EBADF`（对齐上游 `dup2(-1,…)`） | 编译期路径，运行期不可达 |
| `environment_set_var()` ×3、`env_map_failed()` | 分配失败 | 显式 `ENOMEM`（不是失败的系统调用，`free()` 也不保证不动 errno） | `oom-tests` 763 点 |
| 其余 40 余处 | 系统调用失败 | 由该系统调用产生 | 既有 |
| watcher 注册失败 | 扩容/ID 耗尽 | `proc_child_watch_add()` 返回 false，父进程侧处理 | 无运行时注入（仅 OOM 可达） |

### 加载失败时回给客户端的回复码（第 46 轮）

`dinitctl` 的文案由回复码决定，所以"哪一类失败算哪一类码"是对外契约的一部分。

| 失败 | 回复码 | 客户端文案 | 上游依据 |
|---|---|---|---|
| 服务描述本身无效（未知设置、语法、环境构建失败…） | `SERVICE_DESC_ERR` | `error in service description.` | `service_description_exc` |
| 依赖装不进来（缺服务、依赖自己无效、ordering 环…） | `SERVICE_LOAD_ERR` | `error loading service (or dependency of service).` | 加载器把**任何**依赖失败重抛成 `service_load_exc` |
| 名字找不到 | `NOSERVICE` | `failed to find service description.` | `service_not_found` |
| 分配失败 | `SERVICE_DESC_ERR` + 日志 `out of memory …` | 同上 | 本移植版的选择：OOM 不是描述错误，但也没有更贴近的码 |

第 46 轮修的正是第二行被错放进第一行：`update_depenencies()` 的 false 不能一律当 OOM。
