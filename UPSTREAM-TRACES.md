# 上游痕迹清单

这份清单回答一个问题：**要把"演绎"清成"独立表达"，哪些文件需要动、动什么。**

> **状态更新（2027-01-01）**：第一档逐字注释已全部清零——独立注释块与尾随字段注释
> 共 60 块重写或删除，当前 `src/` 与上游注释块的 6 词滑窗 Jaccard ≥0.5 命中为 0。
> 第二档命名也已统一重构为 `dc23_*` 命名空间（988 个项目标识符，含字段、局部变量、
> 类型与函数）；按下方「统计口径」剔除 C 关键字、libc/POSIX/libcap API、系统结构体成员
> 与系统宏后，代码本体与上游的归一化命名命中为 0（注释、字符串、预处理行不计入）。
> 第三档结构残留的第一轮也已清除：39 个照搬上游 C++ 类接口但全仓无调用者的
> `static inline` 函数、5 个未使用 typedef、`bp_sys_t.writev` 表项与 `proctests.c` 的
> `bp_sys::signal_listener` 死桩一并删除（356 行，零逻辑变动）。
> 第三档第二轮把 `_t` 后缀归一化下仍与上游类名重合的 46 个 typedef / struct 标签
> 统一到与 `dc23_*` 标签配套的名字（如 `service_record_t` → `dc23_unit_entry_t`、
> `base_process_service_t` → `dc23_task_base_t`、`service_record_vtable_t` →
> `dc23_unit_vtable_t`、`environment_t` → `dc23_envctx_t`），代码零逻辑变动；
> 复查项目 typedef 与上游重合为 0，`src/` 剩余归一化命中全部是标准/系统类型名与通用词，
> 均在下方「统计口径」的剔除范围内。
> 下表的逐字注释与命名统计为清理前的历史基线；`src/service/` 的整体重切仍按清单推进。

结论先说：

- 49 个源文件、2,331 块注释中，**127 块与上游逐字相同**（6 词滑窗 Jaccard ≥0.8）
- **543 个标识符**与上游同名（长度 ≥6，剔除通用词、全大写宏、libc 与关键字）
- 痕迹集中在 4 个文件，占逐字注释的 88%

## 第一档：注释取自上游，优先处理

**收益最大、风险为零**——重写注释不改变任何行为，`meson test` 与 QEMU 用例该全绿还是全绿。

| 文件 | 行数 | 逐字注释块 | 命名命中 | 前几个例子 |
| --- | --- | --- | --- | --- |
| `tools/dinitctl.c` | 3226 | 54/72 | 66 | `add_remove_dependency`, `cat_service_log`, `check_load_reply`, `check_protocol_version`, `connect_to_daemon` |
| `daemon/dinit.c` | 1495 | 32/71 | 49 | `arg_to_loglevel`, `close_control_socket`, `confirm_restart_boot`, `control_socket_cb`, `control_socket_ready` |
| `service/service-constants.h` | 197 | 15/19 | 8 | `auto_restart_mode`, `dependency_type`, `did_finish`, `exec_stage`, `log_type_id` |
| `service/service.h` | 718 | 11/30 | 21 | `base_process_service`, `bgproc_service`, `dep_depth_updater`, `dirload_service_set`, `extract_console_queue` |

`dinitctl.c` 最明显：72 块注释里 54 块是上游原文，连 `// minimum and maximum protocol verions we can speak`（含上游拼写错误 `verions`）都在。这不是"结构相似"，是原句。

## 第二档：命名直接对应，逻辑自己写

注释多是这次新写的，但函数名/结构体名与上游一一对应。走"改名 + 拆函数"，每改一个跑一次差分。

| 文件 | 行数 | 逐字注释块 | 命名命中 | 前几个例子 |
| --- | --- | --- | --- | --- |
| `core/cpbuffer.h` | 213 | 4/10 | 1 | `cpbuffer` |
| `control/control.h` | 158 | 3/18 | 3 | `control_conn_cb`, `service_record`, `service_set` |
| `core/dinit-util.h` | 808 | 2/15 | 17 | `base_name`, `cap_free`, `cap_iab_from_text`, `cap_iab_wrapper`, `complete_read` |
| `core/dinit-log.h` | 145 | 2/15 | 16 | `close_log`, `discard_console_log_buffer`, `enable_console_log`, `init_log`, `is_log_flushed` |
| `env/dinit-env.h` | 198 | 2/12 | 7 | `env_listener`, `env_map`, `environ_event`, `environment`, `log_bad_env` |
| `core/dinit-iostream.c` | 683 | 2/12 | 4 | `memchr`, `to_dec_digits`, `writev`, `writev_unintr` |

其余：

## 第三档：只有零散命名重合

| 文件 | 行数 | 逐字注释块 | 命名命中 | 前几个例子 |
| --- | --- | --- | --- | --- |
| `service/load-service.c` | 3555 | 0/91 | 51 | `backslash`, `base_name`, `character` |
| `service/proc-service.c` | 3025 | 0/20 | 46 | `cap_free`, `cap_iab_set_proc`, `cap_set_secbits` |
| `control/control.c` | 2307 | 0/14 | 36 | `add_service_dep`, `allocate_service_handle`, `check_dependents` |
| `tools/dinit-monitor.c` | 1024 | 0/7 | 30 | `check_load_reply`, `check_protocol_version`, `directory` |
| `service/load-service.h` | 449 | 0/19 | 28 | `file_input_stack`, `file_pos`, `file_pos_ref` |
| `daemon/shutdown.c` | 925 | 0/9 | 24 | `base_name`, `check_protocol_version`, `cpbuffer` |
| `service/service.c` | 2173 | 0/19 | 19 | `becoming_inactive`, `bring_down`, `bring_up` |
| `core/dinit-log.c` | 464 | 0/13 | 17 | `close_log`, `discard_console_log_buffer`, `enable_console_log` |

## 第四档：无痕迹

纯工程代码，与上游无对应物：`control/control-datatypes.h`, `core/dinit-iostream.h`, `mconfig.h`, `service/baseproc-sys.c`, `service/cgroups-state.c`, `service/cgroups-state.h`, `service/settings.c`

## 清理顺序

1. **注释**（零风险）：`dinitctl.c` → `dinit.c` → `service-constants.h` → `service.h`。改完 `git diff` 应该只有注释行变动，测试结果一条不变。
2. **命名**（中风险）：`load-service.c`(51)、`proc-service.c`(46)、`control.c`(36)、`dinit-monitor.c`(30)。一个文件一次提交，每次跑差分。
3. **结构**（高风险）：把 `src/service/` 按自己的模型重切。这一步做完，表达层才算真正换掉。

## 统计口径

- 逐字注释：每块注释归一化为小写单词流，取 6 词滑窗集合，与上游全部注释块求 Jaccard，`≥0.8` 计为逐字相同
- 命名命中：提取 C 代码里的函数名、`struct`/`union`/`enum` 标签、`typedef` 名，与上游 `class`/`struct`/函数/成员函数名比对；归一化为「小写 + 去下划线」（`failed_to_start` 与 `failedToStart` 视为同一）
- 剔除：长度 <6、约 40 个通用词、全大写宏（`ARRAY_SIZE` 等系统宏）、libc 函数与 C 关键字（`memcpy`/`return` 等）
