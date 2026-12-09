# 上游痕迹清单

这份清单回答一个问题：**要按文件把"演绎"清成"独立表达"，哪些文件需要动、动什么。**

结论先说：

- 49 个源文件、2,331 块注释中，**127 块与上游逐字相同**（6 词滑窗 Jaccard ≥0.8）
- **637 个标识符**与上游同名（长度 ≥6，剔除通用词与全大写宏）
- 痕迹集中在 4 个文件，占了逐字注释的 88%

## 第一档：注释取自上游，优先处理

这部分**收益最大、风险为零**——重写注释不改变任何行为，`meson test` 与 QEMU 用例该全绿还是全绿。

| 文件 | 行数 | 逐字注释块 | 命名命中 | 前几个例子 |
| --- | --- | --- | --- | --- |
| `tools/dinitctl.c` | 3226 | 54/72 | 74 | `add_remove_dependency`, `cat_service_log`, `check_load_reply`, `check_protocol_version`, `connect_to_daemon` |
| `daemon/dinit.c` | 1495 | 32/71 | 54 | `arg_to_loglevel`, `close_control_socket`, `confirm_restart_boot`, `control_socket_cb`, `control_socket_ready` |
| `service/service-constants.h` | 197 | 15/19 | 10 | `auto_restart_mode`, `dependency_type`, `did_finish`, `exec_stage`, `log_type_id` |
| `service/service.h` | 718 | 11/30 | 21 | `base_process_service`, `bgproc_service`, `dep_depth_updater`, `dirload_service_set`, `extract_console_queue` |

`dinitctl.c` 最明显：72 块注释里 54 块是上游原文，连 `// minimum and maximum protocol verions we can speak`（含上游的拼写错误 `verions`）都在。这不是"结构相似"，是原句。

## 第二档：命名直接对应，逻辑自己写

注释多是这次新写的说明，但函数名/结构体名与上游一一对应。清理走"改名 + 拆函数"，每改一个跑一次差分。

| 文件 | 行数 | 逐字注释块 | 命名命中 | 前几个例子 |
| --- | --- | --- | --- | --- |
| `core/cpbuffer.h` | 213 | 4/10 | 3 | `cpbuffer`, `memcpy`, `return` |
| `control/control.h` | 158 | 3/18 | 3 | `control_conn_cb`, `service_record`, `service_set` |
| `core/dinit-util.h` | 808 | 2/15 | 20 | `base_name`, `cap_free`, `cap_iab_from_text`, `cap_iab_wrapper`, `complete_read` |
| `core/dinit-log.h` | 145 | 2/15 | 16 | `close_log`, `discard_console_log_buffer`, `enable_console_log`, `init_log`, `is_log_flushed` |
| `env/dinit-env.h` | 198 | 2/12 | 8 | `env_listener`, `env_map`, `environ_event`, `environment`, `log_bad_env` |
| `core/dinit-iostream.c` | 683 | 2/12 | 6 | `memchr`, `return`, `sizeof`, `to_dec_digits`, `writev` |

其余：

## 第三档：只有零散命名重合

| 文件 | 行数 | 逐字注释块 | 命名命中 | 前几个例子 |
| --- | --- | --- | --- | --- |
| `service/load-service.c` | 3555 | 0/91 | 61 | `backslash`, `base_name`, `character` |
| `service/proc-service.c` | 3025 | 0/20 | 54 | `cap_free`, `cap_iab_set_proc`, `cap_set_secbits` |
| `control/control.c` | 2307 | 0/14 | 42 | `add_service_dep`, `allocate_service_handle`, `check_dependents` |
| `tools/dinit-monitor.c` | 1024 | 0/7 | 36 | `check_load_reply`, `check_protocol_version`, `directory` |
| `service/load-service.h` | 449 | 0/19 | 30 | `file_input_stack`, `file_pos`, `file_pos_ref` |
| `daemon/shutdown.c` | 925 | 0/9 | 29 | `base_name`, `check_protocol_version`, `cpbuffer` |
| `service/service.c` | 2173 | 0/19 | 25 | `becoming_inactive`, `bring_down`, `bring_up` |
| `tools/dinit-check.c` | 898 | 0/17 | 22 | `add_service_to_check`, `check_protocol_version`, `connect_to_daemon` |

## 第四档：无痕迹

纯工程代码，与上游没有对应物：
`control/control-datatypes.h`, `core/dinit-iostream.h`, `mconfig.h`, `service/baseproc-sys.c`, `service/cgroups-state.c`, `service/cgroups-state.h`

## 清理顺序

1. **注释**（零风险）：`dinitctl.c` → `dinit.c` → `service-constants.h` → `service.h`。改完 `git diff` 应该只有注释行变动，测试结果一条不变。
2. **命名**（中风险）：`load-service.c`（61）、`proc-service.c`（54）、`control.c`（42）、`dinit-monitor.c`（36）。一个文件一次提交，每次跑差分。
3. **结构**（高风险）：把 `src/service/` 按自己的模型重切。做完这一步，表达层才算真正换掉。

## 统计口径

- 逐字注释：每块注释归一化为小写单词流，取 6 词滑窗集合，与上游全部注释块求 Jaccard，`≥0.8` 计为逐字相同
- 命名命中：提取 C 代码里的函数名、`struct`/`union`/`enum` 标签、`typedef` 名，与上游 `class`/`struct`/函数/成员函数名比对；归一化为「小写 + 去下划线」（`failed_to_start` 与 `failedToStart` 视为同一）；剔除长度 <6、约 40 个通用词，以及全大写宏（`ARRAY_SIZE`、`WEXITSTATUS` 等属系统宏，不是痕迹）
- 总数 127 块逐字注释 / 637 个命名命中，可用二十行 Python 复算
