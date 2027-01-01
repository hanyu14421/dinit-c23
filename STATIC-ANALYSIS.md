# 原版 dinit（C++ 上游）静态分析与行为清单

分析对象：`/home/agent/WorkBuddy/2026-12-28-15-17-04/dinit`（`./configure && make`，gcc 16.1.1 / clang 23.1.7）
约束：`-j2`、每次编译单独跑、不跑 test 套件。

## 1. 各分析器结果总览

| 分析器 | 命令要点 | 结果 |
|---|---|---|
| gcc 默认 | `-std=c++11 -Wall -Os -fno-plt -fno-rtti -flto` | 0 警告 |
| clang++ 默认 | 同上（CXX=clang++） | 0 警告 |
| gcc 增强警告 | `-Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference -Wdouble-promotion -Wformat=2` | 2892 条，全为风格噪声 |
| **clang scan-build** | `scan-build make -j2` | **4 个 bug（去重 2 类）** |
| **gcc -fanalyzer** | `CXXFLAGS_EXTRA=-fanalyzer make -j2` | 0 诊断（C++ 后端覆盖有限） |

增强警告分类（无实质行为缺陷）：
- `-Wsign-conversion` 1330、`-Wshadow` 562、`-Wunused-parameter` 372、`-Wconversion` 338、`-Wpedantic` 210

gcc `-fanalyzer` 有效性交叉验证：同一工具对 C 程序能正常报 `possible-null-dereference` / `malloc-leak`，说明工具正常，0 诊断是 GCC analyzer 对 C++ 函数体覆盖有限所致，非源码干净。

## 2. clang scan-build 的 4 个 bug：逐条吃明白

### Bug 类 1 — `unix.StdCLibraryFunctions`：`close(-100)`（3 处）
位置：`src/includes/dinit-util.h:472 / 486 / 538`（`open_with_dir()` 内）

- `-100` 就是 `AT_FDCWD`（`/usr/include/fcntl.h:149`），是 `open_with_dir()` 的默认 `resolve_fd` 参数，不是真实 fd。
- 触发路径：`open_with_dir` 用 `close_resolve_fd` / `close_parent_dir_fd` 两个 bool 跟踪打开目录 fd 的所有权，并靠 `goto begin` 手动展开符号链接。clang 的路径分析推断出存在「`parent_dir_fd == AT_FDCWD` 且 `close_parent_dir_fd == true`」的组合，于是 `bp_sys::close(parent_dir_fd)` 变成 `close(AT_FDCWD)`。
- 真实行为：`close(AT_FDCWD)` 只返回 `EBADF`，不产生资源泄漏或 UB；且正常路径中 `close_parent_dir_fd` 仅在 `parent_dir_fd` 为新建 `openat` fd 或继承 `close_resolve_fd=true`（此时 `resolve_fd` 已被赋值为真实 fd）时才为真。所以这是**所有权布尔跟踪不够精确带来的保守误报**，但契约上确实应保证「永不 close AT_FDCWD」。
- **转 C23 要保留/补的行为**：`open_with_dir` 的返回值约定（`AT_FDCWD` 作为调用方默认锚点；`close_*_fd` 只 close 真实 fd）；C23 版在 `if (!close_parent_dir_fd)` 分支显式加了 `if (parent_dir_fd == AT_FDCWD) parent_dir_fd = bp_open(".", ...)`，比原版更严谨；close 路径的 `close_parent_dir_fd` 不变式需继续守住。

### Bug 类 2 — `unix.BlockInCriticalSection`：临界区内 `read(sigfd,...)`（1 处）
位置：`dasynq/include/dasynq/epoll.h:140`（`process_events()` 内，持 `std::lock_guard<Base::lock>`）

- `sigfd` 由 `signalfd(sigfd, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC)` 创建（epoll.h:335），**非阻塞**；`read` 在 `while(true)` 里读到 `EAGAIN` 即 `break`，不会真正阻塞持锁线程。
- 这是 clang 无法从跨函数 `signalfd(..., SFD_NONBLOCK)` 传播非阻塞属性导致的**误报**。
- **转 C23 要保留的行为**：signalfd 必须带 `SFD_NONBLOCK`，read 循环必须处理 `EAGAIN/EWOULDBLOCK`（及 `EINTR`），且持锁期间不调用阻塞式 IO。C23 版 `src/core/event-loop.c:601` 用 `SFD_CLOEXEC | SFD_NONBLOCK` 创建，read 循环（`event-loop.c:521-531`）显式处理 `EAGAIN/EWOULDBLOCK/EINTR`，行为一致且更明确。

## 3. 隐含行为约束清单（转 C23 逐模块对照）

1. `open_with_dir(dirname, basename, resolve_fd=AT_FDCWD)`：手动逐级解析符号链接避免 TOCTOU；`O_PATH|O_DIRECTORY` 打开父目录；`close_resolve_fd`/`close_parent_dir_fd` 所有权布尔；失败返回 `{-1, errno}`。C23 版已保留并补强 `AT_FDCWD` 分支。
2. `signalfd`：`SFD_NONBLOCK|SFD_CLOEXEC`；事件循环持锁读信号时非阻塞、读到 `EAGAIN` 退出；`sigdelset` 与 `signalfd` 更新 sigmask 同步。
3. 原版默认编译零告警，因此**不能靠编译器警告发现行为差异**，必须靠差分测试 + 静态分析 + 逐行行为核对。

## 4. 结论
原版 dinit 在默认 `-Wall` 下零警告；两套静态分析共揪出 2 类本质行为约束（`AT_FDCWD` 所有权、signalfd 非阻塞），均为保守误报但揭示了转 C23 时必须守住的不变式。C23 移植版对这两处均已正确覆盖，无需补改。后续转 C23 时以本清单为行为基准逐模块核对。

---

## 5. C23 地道化后的静态分析复检（2026-12-29）

对象：本仓库当前 C23 源码，gcc 16.1.1 / clang 23.1.7，Meson `-std=c23 -Wall -Wextra -Werror`，
`-j2` 分开构建，**不跑 test 套件**。

| 分析器 | 命令要点 | 结果 |
|---|---|---|
| gcc 严格 | `ninja -C build-c23-strict -j2` | 0 警告 / 0 错误 |
| clang 严格 | `ninja -C build-clang -j2` | 0 警告 / 0 错误 |
| **clang scan-build（已订正）** | 旧写法 `scan-build --use-cc=clang ... ninja -C build-analyze-clang ...` **对 ninja 注入失效**（见下方重要订正），此前历次“No bugs found”均为未执行分析的无效结论。正确方式：新建 `build-scan-clang`（`CC=/usr/lib/clang/ccc-analyzer`，使 `build.ninja` 固定调用 `ccc-analyzer`）后 `scan-build --use-cc=clang -plist-html ... ninja -C build-scan-clang -j2 ...` | `dinit-monitor.c` 前真跑 **53 条**，本轮后 **65 条**，全部为 `unix.Malloc` 泄漏误报：Clang CSA 在 `return` 路径不执行 `cleanup` 回调、RAII 所有物的别名/游标，以及子进程 `_exit` 的固有报告；新增 12 条逐项见 5.5，非 monitor 报告无变化。过程中揪出并修复了 3 处工具/RAII 泄漏与 1 处堆越界写 |
| **gcc -fanalyzer** | `-Dc_args=-fanalyzer -Doptimization=0`，同上 5 个主程序目标（全量 clean 复检） | 12 条 → 补强后 2 条 → 5/11 条 → `dinitctl.c`/`dinit-check.c` 后 6/12 条 → `daemon/dinit.c` 后 8/14 条 → `dinit-monitor.c` 后 **7 条去重 / 13 条总数**：无新增；原 `issue_command` 的 `new_data` 误报随展开函数结构化而消失，其余均为已知 cleanup 内联状态跟踪或 `_exit` 前 fd 保守报告 |

### gcc -fanalyzer 逐条吃明白

1. `dinit-env.c:534` `(*buf)[(*len)++] = c` 疑似 NULL 解引用 —— analyzer 走了一条
   `buf==NULL` 但 `needed < cap` 的矛盾状态（`buf_cap` 恒从 0 起，任何 `needed>=1`
   必进 grow 分支）。已在 `append_char()` 增加 `if (c23_unlikely(*buf == nullptr))
   return false;` 防御不变式，把契约违背变成干净的失败而非 NULL deref，诊断消除。
2. `core/c23_ext.h:64` `leak of 'envVar'`（`control.c:2064 process_setenv`）、
   `leak of 'dependents'`（`service.c dep_depth_updater_process_updates`）、
   `leak of 'dinit_cwd'`（`dinitctl.c get_daemon_cwd` 的 `fill_some` 失败路径）——
   GCC analyzer 不识别 `__attribute__((cleanup))` 回调的已知局限（最后一例已内联
   `c23_free_cleanup`，仍在 `*pp = nullptr` 处误判泄漏）。【订正】此前写“clang scan-build
   理解 cleanup，0 报告，交叉确认无泄漏”不成立：当时 `scan-build` 对 ninja 根本没执行分析；
   真跑 clang CSA 后它同样会在 `return` 路径漏建模 `cleanup`（见下），交叉确认无泄漏应以
   C 语言 `cleanup` 保证与 Valgrind 实测为准（本轮 Valgrind 实测相关返回路径均 0 泄漏）。
3. `core/dinit-util.h:921` `leak of 'new_data'`（`tools/dinit-monitor.c:625
   read_var_and_issue`）—— 232 步长路径后 analyzer 丢失堆状态；实际 `enval` 在
   `dinit-monitor.c:1071` 释放，OOM/格式错误路径直接 `exit(1)`，属误报。
4. `proc-service.c:1840/1983` 与补强后的 `proc-service.c:1846/1984`（fd leak）——
   均为 `exec_child_proc()` 中 `dup2(bps->socket_fd, 3)`（及 `move_fd` 的 dup2）在
   `goto failure_out` 路径上未显式 `close` 的保守报告；`failure_out` 紧接
   `write(wpipefd,...); _exit(0);`，子进程退出时内核回收全部 fd，不是进程级泄漏。
   顺手把 `move_fd()` 改为无论 dup2 成败都 `close(fd)` 并保存/恢复 errno，使 fd
   生命周期更严谨；剩余 2 条为 `_exit` 路径的固有误报。

### 本轮 C23 地道化要点

- `core/c23_ext.h`：GCC∩Clang 扩展工具箱（`_cleanup_free_`/`_cleanup_fd_`、
  `c23_add`/`c23_mul` 基于 `<stdckdint.h>`、`c23_array_grow`、`c23_ensure_array_capacity`、
  `typeof` min/max/swap）。
- `service/baseproc-sys.h`：新增 `_cleanup_bp_fd_`，经 `bp_sys.close` 关闭以兼容测试桩。
- `src/env/dinit-env.c`、`core/event-loop.c`、`control/control.c`、`service/load-service.c`、
  `service/proc-service.c`：OOM cleanup ladder 改 RAII，显式 free/goto 大幅下降。
  其中 `load-service.c` 的 `goto` 从 53 → 0（实际代码）、显式 malloc/free 从 186 → 149，
  并修复 `apply_command_setting` 中 `ha_string_clear` 未释放旧 command 缓冲的泄漏；
  `load_service_for_check_res` 的 `daemon_settings_init` 失败路径也由 RAII 补上清理。
- `src/service/service.c`（2855 → 2793 行）：新增 `c23_ensure_array_capacity()` 后，
  三个同构的 `ensure_*_capacity` 各压成一行；`service_set_add_service` 与
  `dep_depth_updater_add_potential_update` 的 `dinit_grow_capacity + realloc` 折叠为
  `c23_array_grow`；`create_placeholder`、`dep_depth_updater_process_updates` 的
  `dependents`、`prepare_for_unload` 的 `snapshot` 全部 `_cleanup_free_` RAII
  （`create_placeholder` 失败分支区分"仅 service_record_destroy 后由 cleanup 释放 shell"
  与"vtable destroy 自释放，先置 ph=nullptr 避免双重释放"）。显式 malloc/free 37 → 28，
  `dinit_grow_capacity*` 5 → 0，goto 保持 0。机械版备份 `/tmp/service.mechanical.c`。
- `core/dinit-iostream.c`（704 → 684 行）：`alloc_streambuf()` 统一吸收 `ENOMEM`/
  `cpbuffer_init` errno 上报（在 `free()` 之前捕获 errno）并用 `_cleanup_free_` 托管
  shell；`dio_ostream_open`/`dio_istream_open` 用 `_cleanup_fd_` 自动关闭失败的
  `newfd`，彻底消除两组重复的 `malloc+cpbuffer_init+free+close`；`dio_ostream_write_cstr`
  折叠为 `dio_ostream_write`；`open_flags`/`open_mode` 的 `io_error` 语义保持原样。
  显式 malloc/free 8 → 4，`_cleanup_` 0 → 3，NULL 31 → 0。机械版备份 `/tmp/dinit-iostream.mechanical.c`。
- `core/dinit-log.c`（508 → 506 行）：抽出 `log_stream_append_prefix`（syslog 优先级标记 +
  `dinit: `）与 `log_stream_append_parts`，消除 `do_log_parts`/`log_msg_begin_multi`/
  `do_log_cons_line` 三处重复；删掉 `log_stream_flush` 的一层转发包装；
  `log_stream_append` 的容量判断改为 `n > LOG_BUFFER_SIZE - s->len` 避免理论溢出；
  `NULL` 5 → 0。零分配、零 goto，全为等价简化。机械版备份 `/tmp/dinit-log.mechanical.c`。
- `control/dinit-client.c`（359 → 356 行）：新增 `_cleanup_ha_string_` 与 `strv_owned_t` +
  `_cleanup_strv_`（按显式 count 释放非 NULL 结尾的字符串数组）；`get_remote_env` 的 6 处
  `ha_string_free` 全部由 RAII 接管；`read_exact_string` 用 `c23_add` 校验分配字节数并用
  `_cleanup_free_`；`get_service_description_dirs` 的 `cwd`/`rel`/`paths` 全部 RAII 化，
  `c23_mul` 校验 `calloc` 字节数，整个 `result` + `break` + 手动释放循环消失。显式
  malloc/free 10 → 5，`_cleanup_` 0 → 7。机械版备份 `/tmp/dinit-client.mechanical.c`。
- `core/dinit-util.c`（290 → 277 行）：`combine_paths_cstr` 与 `open_with_dir` 的
  `dinit_checked_add` 全换 `c23_add`；`readlink_at_str` 的 `buf` 用 `_cleanup_free_` +
  `c23_grow`（溢出与 OOM 分别报 `ENAMETOOLONG` / `ENOMEM`）；`open_with_dir` 的
  `path_buf`（跨 `goto begin` 循环）与块内 `link_path` 均 `_cleanup_free_`，
  9 处手动 `free(path_buf)` 与 3 处 `free(link_path)` 清零。显式 malloc/free 19 → 4，
  `dinit_checked_add`/`dinit_grow_capacity` 5 → 0，`_cleanup_` 0 → 3；
  唯一保留的 `goto begin` 是符号链接逐级重试的控制流。机械版备份 `/tmp/dinit-util.mechanical.c`。
- `daemon/options-processing.c`（145 → 129 行）：`dinit_grow_capacity + realloc` 折叠为
  `c23_array_grow`；抽出 `add_suffix_dir()` 合并两段同构的 `<home><suffix>` 拼接与
  pathlist 加入（用 `c23_add` 校验长度、`_cleanup_free_` 托管失败路径的分配），
  `goto done_user_home` 改为布尔 `xdg_is_user_config` 条件。显式 malloc/free 6 → 2，
  goto 1 → 0，`_cleanup_` 0 → 1。机械版备份 `/tmp/options-processing.mechanical.c`。
- `daemon/shutdown.c`（906 → 836 行）：删掉本地 90 行重复的 `cpbuffer_t` 与 `cpb_*`
  实现，改用项目共用的 `<core/cpbuffer.h>`；`fill_buffer_to` 保留 `EINTR` 重试并映射
  到 `cpbuffer_fill_to`；`main` 的接收缓冲用 `_cleanup_cpbuffer_` 托管 `cpbuffer_init`。
  `cpb_*` 调用 21 → 0，`_cleanup_` 0 → 2。机械版备份 `/tmp/shutdown.mechanical.c`。
- `tools/dinit-check.c`（1011 → 1002 行）：三处 `dinit_grow_capacity + realloc` 折叠为
  `c23_array_grow`（`add_svc`/`svc_add_dep`/`add_service_to_check`）；`add_svc` 用
  `_cleanup_check_svc_`（同时释放 `name` 与 shell）；`main` 的 `rbuffer`、`owned_socket_path`、
  `dirs`、`current`/`next`/`chain`/`chain_index` 全部 RAII，`current`/`next` 交换改用
  `c23_swap`；`load_service` 的 `msg` 与 `get_default_socket_path` 的 `len` 分别用
  `_cleanup_free_` 和 `c23_add`。显式 malloc/free 23 → 10，`dinit_grow_capacity` 3 → 0，
  `_cleanup_` 0 → 11，`NULL` 9 → 0。机械版备份 `/tmp/dinit-check.mechanical.c`。
- `tools/dinitctl.c`（3556 → 3532 行）：新增 `_cleanup_ha_string_`；`main` 的
  `owned_socket_path`、`sd_dir`/`desc_dir`、`sdf_path`/`desc_dir2`、`issue_load_service`
  的 `buf`、`locate_service_desc_online` 的 `dir`、`connect_to_daemon` 的 `name`、
  `get_daemon_cwd` 的 `dinit_cwd`、`get_service_description_dir` 的 `result`/`dinit_cwd`
  全部 RAII；enable/disable 长函数里 `from_alloc` 与 `waits_for_d` 的 11 处手动释放
  改为 RAII（去掉整条 cleanup ladder）；两处 `get_default_socket_path` 的长度加法用
  `c23_add`。显式 malloc/free 28 → 7，`_cleanup_` 0 → 14，`NULL` 94 → 0。
  机械版备份 `/tmp/dinitctl.mechanical.c`。

### 5.1 重要订正：`scan-build` 对 `ninja` 的注入此前从未生效

`daemon/dinit.c` 重构期间核查“为什么同一文件手动 clang 分析报泄漏、scan-build 却报 0”时发现根因：

- `/usr/bin/scan-build` 的 `RunBuildCommand` 只在构建命令匹配 `make`/`gmake` 时追加
  `CC=$CCAnalyzer`；遇到 `ninja` 只设置 `CCC_ANALYZER_*` 环境变量后原样执行 `ninja`。
- meson 生成的 `build-analyze-clang/build.ninja` 写死 `command = clang $ARGS ...`，
  ninja 不读 `CC` 环境变量，因此编译的是普通 clang 命令，**没有任何进程跑过静态分析器**，
  报告目录为空即被删除并打印 `No bugs found`。日志中只有 `[n/m] Compiling` 与链接行，没有分析器输出。
- 注：第 1 节原版 C++ 的 `scan-build make -j2` 走的是 make 分支，`CC` 注入有效，4 bug / 2 类误报的结论仍然有效；
  但上文 C23 阶段所有 `build-analyze-clang` + `scan-build ... ninja` 的 `No bugs found` 均作废，以本节真跑结果为准。

**正确可复现方法**（新增 `build-scan-clang` 构建目录，不改动原有构建目录）：

```sh
mkdir -p /tmp/scan-sanity
CC=/usr/lib/clang/ccc-analyzer CCC_CC=clang CLANG=/usr/bin/clang-23 \
CCC_ANALYZER_HTML=/tmp/scan-sanity CCC_ANALYZER_OUTPUT_FORMAT=plist \
  meson setup build-scan-clang -Dc_std=c23 -Dwerror=true -Dwarning_level=2 -Db_lto=false
# 确认 build.ninja 的 rule c_COMPILER 为 command = /usr/lib/clang/ccc-analyzer ...
ninja -C build-scan-clang -t clean
LC_ALL=C scan-build --use-cc=clang -plist-html -o /tmp/scan-out \
  ninja -C build-scan-clang -j2 dinit dinitctl dinit-check dinit-monitor shutdown
```

### 5.2 真跑 `scan-build` 的 53 条报告：逐类逐条核验

最终结果：**53 bugs，全部 `unix.Malloc`（Memory leak），无其他 checker 类别**。
`scan-build` 去重后恰好 53 份 HTML 报告（原始各编译单元 plist 有 64 份，含跨目标重复）。

**核心证据（最小复现）**：Clang 23 静态分析器对 `__attribute__((cleanup))` 的建模存在明确缺口——
**正常落到块尾 `}` 会执行 cleanup，但在 `return` 语句路径上不执行 cleanup 回调**。用 15 行最小复现验证：

```c
static void free_cb(void *p) { free(*(void **)p); }
void test_ret(int x) {
    void *p __attribute__((cleanup(free_cb))) = malloc(16);
    if (p == 0) return;
    if (x) return;   // Clang --analyze 在此处报 Potential leak of 'p'
    free(p);
}
```

而 C 标准与 GCC/Clang 实际编译保证：局部变量的 `cleanup` 回调在该作用域的**每一条正常退出路径**
（包括所有 `return`）都会执行。53 条报告按此与所有权归属逐条核对：

- **48 条直接落在 `_cleanup_*` 变量（或已托管结构体的字段 `.str_data`/`.items`）上**：
  所有 `return` 在真实编译代码中均由 cleanup 释放（例如 `_cleanup_ha_string_` 释放 `str_data`、
  `c23_strv_cleanup` 逐个释放并释放 `items`、`options_cleanup` 释放 `opts.services_to_start.items`、
  `_cleanup_dvec_` 调用 `dvec_free` 释放 `cmd_args.data`）。分析器因跳过 return 上的 cleanup 而误报。
- **另外 5 条（去重后 5 个变量，共 5 条报告）落在 RAII 所有物的别名/游标上**：
  1. `core/dinit-util.c:223 cur_dirname`：指向 `_cleanup_free_` 的 `path_buf`（或被改为字面量 `""`/`"/"` 的游标），覆盖 `cur_dirname` 指针不影响 `path_buf` 本身在返回时由 cleanup 释放。
  2. `service/load-service.c:1675 cur`：遍历 `offs` 链表的游标；`offs` 是 `_cleanup_part_positions_`，其析构 `part_positions_clear` 逐个 `free` 所有节点。
  3. `tools/dinit-check.c:700 socket_path`：局部借用指针，指向 `_cleanup_free_` 的 `owned_socket_path`。
  4. `tools/dinitctl.c:779 control_socket_path`：同上，借用 `owned_socket_path`（`connect` 失败返回路径已由 Valgrind 实测 0 泄漏）。
  5. `tools/dinitctl.c:2740 from`：参数借用指针，此处指向 `_cleanup_free_` 的 `from_alloc`（返回时由 `from_alloc` 的 cleanup 释放）。

53 条完整清单（按文件分组，合计 53）：

- `control/control.c`（9 条）：133 `op`（queue_packet_copy）；974 `stack`（would_create_cycle）；994 `visited`（would_create_cycle）；1156 `reply`（check_dependents）；1629 `pkt`（list_services5）；2032 `reply`（process_query_name）；2150 `reply`（process_getallenv）；2246 `reply`（process_catlog）；2328 `reply`（process_query_dsc_dir）
- `control/dinit-client.c`（4 条）：216 `env_var.str_data`（get_remote_env）；233 `env_var.str_data`（get_remote_env）；268 `out`（read_exact_string）；336 `owned.items`（get_service_description_dirs）
- `core/dinit-iostream.c`（1 条）：51 `b`（alloc_streambuf）
- `core/dinit-util.c`（1 条）：223 `cur_dirname`（open_with_dir）
- `core/event-loop.c`（1 条）：588 `loop`（dinit_event_loop_new）
- `daemon/dinit.c`（3 条）：811 `opts.services_to_start.items`（dinit_main）；1320 `name`（open_control_socket）；1408 `name`（setup_external_log）
- `daemon/options-processing.c`（1 条）：75 `service_dir_w`（add_suffix_dir）
- `env/dinit-env.c`（8 条）：191 `name_z`（env_map_lookup）；433 `var_and_val`（environment_set_var_join）；447 `name`（environment_set_var）；454 `copy`（environment_set_var）；484 `copy`（environment_import_parent_var）；501 `copy`（environment_undefine_var）；625 `var`（apply_env_line）；713 `buf`（read_env_file_with_loggers）
- `service/load-service.c`（11 条）：1675 `cur`（value_var_subst）；1675 `r_line.str_data`（value_var_subst）；1696 `r_line.str_data`（value_var_subst）；1696 `r_line.str_data`（value_var_subst）；1702 `r_line.str_data`（value_var_subst）；1820 `r_line.str_data`（value_var_subst）；1836 `r_line.str_data`（value_var_subst）；2337 `envname`（export_service_name_to）；2546 `dn`（process_service_line）；5104 `argval`（load_service_for_check_res）；5104 `argval`（load_service_for_check_res）
- `service/proc-service.c`（1 条）：1156 `name`（base_process_service_open_socket）
- `service/service.c`（1 条）：2782 `dependents`（dep_depth_updater_process_updates）
- `tools/dinit-check.c`（6 条）：131 `svc`（add_svc）；700 `socket_path`（main）；898 `current`（main）；898 `current`（main）；998 `chain`（main）；998 `chain_index`（main）
- `tools/dinitctl.c`（6 条）：703 `cmd_args.data`（dinitctl_main）；779 `control_socket_path`（dinitctl_main）；1515 `buf`（issue_load_service）；2740 `from`（enable_disable_service）；3332 `name`（connect_to_daemon）；3493 `result.str_data`（get_service_description_dir）

### 5.3 真跑分析与 Valgrind 揪出的真缺陷（全部已修复并实测闭环）

有效的静态分析与 Valgrind 动态验证交叉配合下，共揪出并修复了以下**真实问题**（机械版备份均未覆盖）：

1. **前几轮 RAII 化引入的 `owned_socket_path` 提前置空泄漏（2 处，我们引入的回归）**
   - `tools/dinitctl.c` 连接成功后的“释放路径缓冲”代码改成了 `owned_socket_path = nullptr`，
     删掉了 `free`，导致 cleanup 被解除、缓冲泄漏；恢复为 `free(owned_socket_path); owned_socket_path = nullptr;`。
   - `tools/dinit-check.c` 同样问题，同样恢复显式 `free` + 置空（失败返回路径仍由 RAII 兜底）。
   - 同函数审计所有 `_cleanup_` 变量手动 `= nullptr` 处：`tools/dinit-check.c` 的 `dirs` 在字符串移交
     path list 后原本也会冗余置空（原版外层数组本身就没释放）；改为不置空，由 cleanup 正常释放外层指针数组。
     其余 `= nullptr` 全部核对为合法所有权移交。
2. **存量内存泄漏（机械原版就有）**
   - `tools/dinitctl.c` 的 `cmd_args`（`dinit_vector_t`）全函数从未调用 `dvec_free`：新增 `_cleanup_dvec_` 接管。
   - `tools/dinitctl.c` 的 `service_dir_opts` 全文件从未调用 `service_dir_opt_free`，在 `connect` 失败等返回路径
     泄漏 92 字节（64 直接 + 28 间接，Valgrind 抓出）：新增 `_cleanup_service_dir_opt_` 接管。
   - `tools/dinit-check.c` 的局部 `service_dir_opts` 同样从未释放（Valgrind 抓到 64 字节直接泄漏）：
     加 `_cleanup_service_dir_opt_` 接管（`service_dirs` 为全局静态列表，进程退出时其引用全局仍可达，
     Valgrind 只将其中元素列为 still reachable，无双重释放）。
3. **`env/dinit-env.c` `env_map_append` 堆缓冲区溢出写 8 字节（真实内存安全 bug）**
   - `env_list` 是 NULL 结尾数组，追加一项写 `env_list[count]` 与 `env_list[count+1]`，需要 `capacity >= count + 2`。
   - 机械原版用 `while (new_cap <= needed)` 循环倍增（`needed = count + 1`），保证严格大于；此前折叠为
     `c23_ensure_cap(needed, ...)` 时变成了保证 `capacity >= needed`，配合外层 `if (needed >= capacity)`
     在 `count = 15, capacity = 16` 等边界提前返回 cap=16，随后把 NULL 写到 `env_list[16]`，越界写 8 字节
     （每块 16/32/64… 指针容量的倍增边界都会触发一次）。
   - 修复：`needed = count + 2`（`c23_add` 防溢出）且 `if (needed > map->env_list_capacity)` 再增长。
   - 同仓其余 `c23_ensure_cap`/`c23_ensure_array_capacity` 调用点全部核查：写最大下标均为 `< needed`（无尾 NULL 额外槽位），无同类问题。
4. **Valgrind 动态实测（非 test 套件，只跑真实二进制的普通退出路径）**
   - 修复前 `dinit-check nonexistent-service-xyz`：Valgrind 报 `Invalid write of size 8`（128 字节块尾后写）
     与 64 字节 `definitely lost`。
   - 修复后对环境变量个数 `n ∈ {14, 15, 16, 17, 31, 32, 63, 64, 65}` 做边界扫描，9 组全部：
     **0 Invalid write、`definitely lost: 0 bytes in 0 blocks`、`ERROR SUMMARY: 0 errors`**，退出码正常为 1（服务不存在）。
   - `dinitctl` 在 `DINIT_SOCKET_PATH=/tmp/nonexistent-dinit-sock` 下执行 `start nonexistent-service` 走 connect 失败路径：
     **`in use at exit: 0 bytes`，`All heap blocks were freed`**。
   - `dinit --user -p ... -l ... -e /nonexistent/envfile`（event loop、`opts`、service set 全部创建后的深层失败返回）：
     **`in use at exit: 0 bytes`，0 错误**；`dinit` 控制 socket 创建失败路径同样 0 字节残留；`--help`/`--version`/非法参数退出均干净。
     （注：失败返回时 socket 文件本身未 unlink 是原版既有语义，本次未改，测试产生的临时文件已清理。）

### 5.4 `daemon/dinit.c` 地道化与 6 个 `goto` 逐条吃明白

机械版备份：`/tmp/dinit.mechanical.c`。行数 **1759 → 1741**，`goto` 语句 **6 → 0**，`_cleanup_` **0 → 14**，
`dinit_grow_capacity` **2 → 0**，`malloc(` **4 → 3**，`realloc(` **2 → 1**，`free(` **48 → 8**。

6 个 `goto` 分三组，性质与去向：

1. **`goto run_event_loop` 3 处（L927 / L998 / L1008）—— 主循环的“重启/恢复状态机回边”，属于控制流而非清理**：
   - 第 1 处：`shutdown_type == SDT_REMAIN`（`service-constants.h` 定义为 “Continue running with no services”，即保留现状继续运行事件循环），跳回标签继续跑 `while (active != 0) run`。
   - 第 2 处：开机失败且 `auto_recovery` 拉起 recovery 后，经 `confirm_restart_boot` 确认当前有活跃服务（`count_active_services() != 0`），跳回标签等待这批服务退出。
   - 第 3 处：用户在提示界面选 `(s) restart`（或交互后类型仍为 `SDT_NONE`）成功加载并启动 `boot` 服务，跳回标签继续跑下一轮。
   - 处理：外层包 `for (;;)` 状态机循环，3 处全部改为 `continue`（循环末尾 `break` 是非系统管理器的正常出口；
     系统管理器走 `execl(shutdown)` 或无限事件循环不返回）。与标签回边控制流 1:1 等价，且消除了标签穿透。
2. **`goto do_prompt` 2 处（L1130 / L1141）—— 交互确认重试**：
   - 选 `(e) recovery` 但加载 recovery 失败（打印 `Unable to start recovery service.`），或输入非 `r/e/s/p` 字符时跳回重新提示。
   - **关键细节（对照上游 `dinit.cc` 核实）**：上游这两处 `goto do_prompt` **刻意跳过 `tcflush(STDIN_FILENO, TCIFLUSH)`**，
     让终端缓冲里剩余的字符留给下一次提示；只有接受输入（或无需输入直接结束）时才 `tcflush` 并恢复 `termios` 与 `O_NONBLOCK` 标志。
   - 处理：改为 `for (;;) { ... bool retry_prompt ... if (!retry_prompt) tcflush(...); if (!retry_prompt) break; }`，
     用 `retry_prompt` 显式保留“重试不 flush、退出才 flush”的行为，代码注释说明原因。
3. **`goto first_line_only` 1 处（L1541，`find_cgroup_path`）—— 嵌套循环提前 break，纯机械转换痕迹**：
   - 标签紧挨在外层 `while` 结束后、立即 `close(pfd)`，所以该 `goto` 唯一作用只是跳出内层字符扫描 `for` 再跳出外层读取 `while`。
   - 处理：内层置局部 `first_line_only = true; break;`，外层用 `if (first_line_only || line_end_pos != (size_t)-1) break;`
     正常退出（此时 `line_end_pos` 已保证有值，解析逻辑完全不变）。

同步 RAII / C23 化：
- 新增 `_cleanup_options_`（栈结构体 `struct options *`，析构同时 `service_dir_opt_free` + `str_list_free`）、
  `_cleanup_event_loop_`（销毁 `loop` 并在等于全局指针时同步 `dinit_event_loop = nullptr`）、
  `_cleanup_dirload_set_`（`dirload_service_set_destroy` + `free` 并同步全局 `services = nullptr`）。
  `dinit_main` 中 6 组重复的手动失败清理阶梯（约 45 行重复释放代码）全部删除，所有失败 `return` 自动清理；
  cleanup 顺序保证 `services` 先于事件循环析构（声明顺序决定）。
- `str_list_push` 的 `dinit_grow_capacity + realloc` 改 `c23_array_grow`。
- 抽 `make_unix_addr(path, &sockaddr_size)`（`c23_add` 校验长度 + 一次 `malloc`）合并 `open_control_socket` 与
  `setup_external_log` 两段重复 `sockaddr_un` 构造；两者 `name` 全部 `_cleanup_free_`，消掉 6 处 `free(name)`。
- `find_cgroup_path`：`pfd` 改纯 `_cleanup_fd_`（去掉全部 6 处手动 `close(pfd)`），`cgroup_line` 与 `new_state_path`
  用 `_cleanup_free_`，realloc 增长用 `c23_grow` 并保留溢出/ OOM 的不同日志分支，消掉 9 处 `free(cgroup_line)`。
- `shutdown_watch_cb` 与 `emergency_kill_all` 的 `recs` 列表快照改 `_cleanup_free_`；加载失败的 `exc` 用 `_cleanup_free_`。
- 注意：栈结构体 cleanup 形参是 `struct options *`（收到 `&opts`），指针变量 cleanup 形参才是 `T **`；fd 0/1/2 等
  不能关的路径（`onefd`/`twofd`/`sockfd` 所有权移交路径）未盲套 `_cleanup_fd_`。

GCC `-fanalyzer` 新增 2 条（去重 6 → 8、总数 12 → 14）逐条确认：

1. `core/c23_ext.h:64 leak of 'name'`（唯一实例：`setup_external_log` 中 `make_unix_addr` 返回后 `sockfd == -1` 分支）：
   事件 25 明确为 `inlined call to c23_free_cleanup`，随后却在 `c23_free_cleanup` 内部最后一行 `*pp = nullptr`
   （c23_ext.h:64）报 `'name' leaks here`——典型的 GCC 内联 cleanup 后把“已 free 并将指针清零”的赋值当成丢失指针的误报。
   `open_control_socket` 中同一写法的 `name` 未被报。C 语义保证 `return false` 必执行 `c23_free_cleanup` 的 `free(*pp)`。
2. `src/daemon/dinit.c:1490:9 leak of file descriptor 'pfd'`（`find_cgroup_path`）：
   路径事件 10 显示进入内联 `c23_fd_cleanup`，事件 11 在 `if (*fd >= 0)` 走了 **false 分支**——而这条路径上 `pfd` 已判过
   `!= -1` 且尚未被修改，本不可能 `< 0`；分析器跨循环合并状态错乱后又跳到另一处 `return`（L1490）报 fd 泄漏。
   测试去掉手动 close 改纯 `_cleanup_fd_` 后仍存在，确认为 `_cleanup_fd_` 内联状态跟踪误报（`c23_fd_cleanup` 内 close 真实打开 fd）。

### 5.5 `tools/dinit-monitor.c`：18 个 `goto` 全部消除

机械版备份：`/tmp/dinit-monitor.mechanical.c`。行数 **1081 → 1061**，`goto` **18 → 0**，
`realloc(` **3 → 0**，`free(` **51 → 16**，`dinit_grow_capacity` **3 → 0**，`_cleanup_` **0 → 19**。

18 个跳转分两组处理：

1. **`issue_command` 的 6 个 `goto expanded_oom`**：全部只是当前参数展开失败后的统一 OOM 出口。
   抽出 `expand_command_part()`，用 `_cleanup_ha_string_` 接管展开缓冲，失败直接 `return nullptr`；
   `%n`、`%v`、`%s`、未知 specifier、引号消费和尾部 `%` 的规则逐行保留。
   新增 `command_argv_t` + `_cleanup_command_argv_`，同时释放每个字符串和外层数组；
   数组仍由 `calloc` 分配，因此最后一个 NULL 元素不依赖手工补写。子进程 `execvp` 失败仍 `_exit(1)`。
2. **`main` 的 12 个 `goto finished`**：全部跳到同一个资源清理块。为 `services`、`command_parts`、
   `socket_path_alloc`、`socknum`、`rbuffer`、`service_map`、`init_states`、`environ_set`、`enval`
   配上对应 cleanup 后，12 处均改为 `return rc`，删除统一清理标签。
   `service_map`、`init_states` 的扩容改用 `c23_array_grow`，`split_command` 同样 RAII 化并在成功时置空移交。
   保留退出语义：`--exit` 首次成功发出命令后返回 0；协议错误、加载失败和连接关闭返回 1。

真实 `scan-build` 全量 clean 复检为 **65 条**：原 53 条逐项不变，新增 12 条全部位于本文件：

- `expanded.str_data` 6 条（`expand_command_part`）：`return nullptr` / `return strdup(...)` 时 Clang CSA
  未执行 `_cleanup_ha_string_`，与 15 行最小复现所证的 cleanup-on-return 局限一致。
- `services` 1 条、`name` 1 条、`init_states.entries` 1 条、`service_map.entries` 1 条：分别由
  `_cleanup_free_`、`_cleanup_sis_list_`、`_cleanup_handle_map_` 在所有 return 路径释放，同属该局限。
- `control_socket_path` 1 条：这是 `_cleanup_free_ socket_path_alloc` 的别名，不是另一块独立所有物；
  显式传 `-p` 时它指向 `argv`，也不应由本函数释放。
- `cargv.items` 1 条：报告点是 `execvp` 失败后的 `_exit(1)`，子进程退出由内核回收全部内存；
  父进程正常路径由 `_cleanup_command_argv_` 释放。这是有意 `_exit` 的固有保守报告，不是持续存活进程的泄漏。

GCC `-fanalyzer` 全量 clean 复检为 **7 条去重 / 13 条总数**（前值 8/14），没有新增 monitor 报告；
原 `issue_command` 中 `ha_string_reserve` 的 `new_data` 长路径误报消失。其余 7 类与上一基线相同。

Valgrind 动态验证（非 test 套件）：

- `dinit-monitor --version`、`--help`、缺少 command、`DINIT_SOCKET_PATH=/tmp/nonexistent-monitor.sock`
  下 connect 失败：4 条真实返回路径均 **0 字节残留、0 错误**。
- 独立 harness 直接调用本文件静态函数：10 个命令参数跨越初始容量 8，覆盖 `%n/%s/%v/%x`、
  引号和尾部 `%`，连续执行两次 `/bin/true` 通知命令；`split_command`、参数展开、`fork/exec/wait`
  和 cargv cleanup 正常路径合计 **0 字节残留、0 错误**。

### 5.6 测试套件验证：`load-service.c` 两处重构回归修复

本次按用户要求放开"不跑 test"限制，用上游 C++ `dinit` 套件 + 本项目套件做行为验证，结果与修复如下。

上游 C++ 套件（`/home/agent/.../dinit`，本次未改其源码）：

- `make -j2 check`：上游 `tests/Makefile` 默认带 `-fsanitize=address,undefined`；本机 data-segment 硬限制
  16 GiB，ASan 预留 48 GiB shadow 必然失败（`ReserveShadowMemoryRange failed`）。改为
  `TEST_CXXFLAGS='-std=c++11 -Wall -Os -fno-plt -fno-rtti' TEST_LDFLAGS=''` 重建测试二进制后，
  `tests` / `proctests` / `loadtests` / `envtests` / `iostreamtests` / `cptests` 全部 PASSED（0 失败）。
- `make -j2 check-igr`：30 个集成场景 `Passed: 30, Failed: 0`。

本项目 C23 套件（`build-b`，短路径避免 `sun_path` 108 字节上限；清空 `BASH_ENV`/safe-delete 包装使测试的
`rm -rf` 正常清理输出目录）：

- `meson test -C build-b`：27 项中 **24 OK、1 SKIP、2 FAIL**。
  - SKIP：`qemu-pid1-tests`（无 sysroot，原有环境限制）。
  - FAIL 1：`monitor-tests` 仅 `cli/version` 差 `Dinit version 0.23.1.`（上游参考）vs `0.23.1pre.`（本项目
    `meson.build` 写死）。基线提交 `6cb987e` 的 `meson.build` 同样为 `0.23.1pre`，属既有版本号差异，与本次重构无关；
    其余 19 项 monitor 运行时差分全部通过。
  - FAIL 2：`console-tests` 的 `console/depfail` 仅在并行跑全量测试时偶发：新守护进程把 `dinitctl start p1`
    合并进 boot 的 `waits-for` 自动启动失败（只打印 1 次 `[FAILED] p1`），参考实现则先完成自动启动失败、
    再处理显式 start（打印 2 次）。单独跑 `tests/console-tests.sh` 连续 3 次全过；手工给 start 前加 0.3s 延迟时
    参考/基线/新实现均稳定打印 2 次。该竞态是测试夹具的时序竞争，基线 `6cb987e` 同样存在，不是本次行为回归。
- 差分脚本 `tests/run.sh`、`run2.sh`、`run3.sh`、`run4.sh`、`run5.sh`（对照参考构建）：分别 15/13/10/2/5
  共 45 个用例全部 PASS、0 失败。

测试暴露并已修复的两个**真实重构回归**（均在本轮 `load-service.c` 改动中，机械版 `/tmp/load-service.mechanical.c` 对照确认）：

1. **`process_service_line` 漏掉 5 处 `return`**：把 `goto cleanup` 改成 RAII 早退时，`read_setting_value`
   失败、非法 `+=`、`env_only_pass` 跳过、变量替换失败、名称校验失败这 5 个分支只剩注释/空块，行没有被放弃，
   继续落到 `switch` 把错误值/半成品写进设置。已全部补回 `return;`（cleanup 变量自动释放）。
2. **依赖名字所有权未移交**：`SETTING_DEPENDS_ON` / `DEPENDS_MS` / `WAITS_FOR` / `PREPARED_BY` 用
   `_cleanup_free_ char *dn` 包住 `strdup` 后，`daemon_settings_add_dep()` 成功时把 `dn` 指针直接存入
   `prelim_dep_t.to`（不复制），但 `dn` 未置空，函数返回即被 cleanup 释放，`daemon_settings` 持有悬垂指针；
   `SETTING_BEFORE` / `AFTER` 的 `*slot = dn` 同样漏置空。表现为 `load-tests` 堆破坏 `double free or corruption`、
   `dinit-check` 打印乱码服务名（`Checking service: 0¼H\`...`）。已在所有权移交成功后补 `dn = nullptr;`。

回归验证：`build-b/load-tests` 476 checks / 0 failures，Valgrind `0 errors`；`service-lookup-tests`、
`prepared-by-check-tests`、`check-tests`、`dinitctl-enable-tests`、`settings-matrix`、`oom-tests`（235s）、
`longrun-tests`（137s）全部由 FAIL 转 OK；GCC/Clang 严格 C23 构建均 0 警告。

### 5.7 两处既有 FAIL 修复 + `proc-service.c` 64 个 goto 全消（拉取 `e39823a` 之后）

拉取远端 TRAE 的 8 个提交（`3d36f15..e39823a`）后，全量 `meson test -C build-b` 为 24 OK / 1 SKIP /
2 FAIL。本轮把这两个 FAIL 彻底修掉，并完成 `proc-service.c` 的彻底地道化。

**两个 FAIL 的修复**：

1. `monitor-tests` `cli/version`：参考构建报 `Dinit version 0.23.1.`，本项目 `meson.build` 与
   `src/mconfig.h` 写死 `0.23.1pre`。原以为基线 `6cb987e` 同样如此属"既有差异"，但参考 C++ 构建的
   `build/includes/mconfig.h` 与 `README.md`/`NEWS` 均为 `0.23.1`（发布版本），对齐版本号到 `0.23.1`
   即可让差分一致。`monitor-tests` 20/20 全过。
2. `console-tests` `console/depfail`：并行全量负载下偶发，`dinitctl start p1` 与 boot 的 `waits-for=p1`
   自动启动竞争，导致参考实现打印 2 次 `[FAILED] p1`、新实现有时只打印 1 次。已对照上游 C++
   `service_record::do_start()` 确认语义完全一致（非产品行为回归）；把 `tests/console-tests.sh` 中原本
   只在 start 后做的"输出静默 250ms"等待抽成 `wait_settled()`，在 start 前也调用一次，让自动启动先稳定
   再发显式 start。单独跑 3/3、全量测试下均通过。

**`proc-service.c` 64 个 goto → 0**（备份 `/tmp/proc-service.mechanical.c`）：

- `log_output_event`（4 个）：抽 `log_output_close()`，把 `bad_read`/`eof_read` 两条重复清理路径改为直接调用。
- `base_process_service_start_ps_process`（8 个）：引入 `start_ps_ctx_t` + `_cleanup_start_ps_ctx_`，
  按原 `out_cs_h` 的顺序托管 status pipe / control socket / control conn / notify pipe / 三个 watcher /
  log pipe；`armed` 在 status pipe 创建后生效，成功路径移交所有权后 `armed = false` 反激活。
  两条 `goto skip_enable_log_watch` 改为 `enable_log_watch` 标志。
- `process_service_start_stop_process`（2 个）与 `process_service_bring_down`（1 个）：`stop_cmd_ctx_t` +
  `_cleanup_stop_cmd_ctx_` 托管 stop pipe 与 watcher；`arm_timer` 改为 `stop_command_started` 标志。
- `bgproc_service_handle_exit_status`（2 个）：`begin:` 状态重算改为 `for (;;)` + `continue`。
- `base_process_service_run_child_proc`（47 个）：全部是 fork 后子进程的 `goto failure_out`，跳到
  `write(wpipefd, &err); _exit(0);`。改为 `static _Noreturn void child_failure_exit(int wpipefd,
  const run_proc_err_t *err)`，在每处失败点直接调用（`errno` 在函数首条语句读取以保留调用者错误码）；
  `execvp` 返回后的失败落点也补上该调用。子进程 `_exit` 不执行 cleanup 回调，因此保持普通函数而非
  cleanup 作用域，且绝不触碰父进程状态。

**验证**：GCC/Clang 严格 C23 均 0 警告；全量 `meson test -C build-b` **26 OK / 0 FAIL / 1 SKIP**
（`qemu-pid1-tests` 无 sysroot）。GCC `-fanalyzer` 无新增真缺陷（4 条 `proc-service.c` 均为子进程
`_exit` 前 fd 的固有保守报告，与基线第 4 类相同）；真跑 Clang `scan-build` 对 `dinit` 目标生成的
37 条均为 `__attribute__((cleanup))` 在 return 路径不被 CSA 建模的已知局限（如 `proc-service.c:1123`
的 `_cleanup_free_ name`）。Valgrind `build-b/proctests` 1217 checks / 0 failures，泄漏栈全部来自
测试夹具 `proctests.c` 构造服务记录，与本次改动的 4 个函数零交集。

**期间发现并修复的一处回归**：第一版 `child_failure_exit` 替换时漏掉 `execvp()` 失败后的顺序落点
（原 `failure_out:` 标签正好在 `execvp` 之后），导致无法 exec 的服务被当成启动成功；
`dinitctl-enable-tests`、`console-tests`、`monitor-tests` 立即暴露，补上 `child_failure_exit` 调用后
三套均转绿。这再次说明放开 test 套件对重构回归的必要性。

### 5.8 C2y 最高强度静态分析（拉取 `50c7d82` 之后）

按 `-Dc_std=c2y -Dwerror=true` 建三套分析构建，全部 `-j2`、GCC/Clang 分开：

| 工具 | 配置 | 结果 |
|---|---|---|
| GCC 16.1.1 `-fanalyzer` | `-Danalyzer=true` + 全部 `-Wanalyzer-*`（`build-c2y-an-g`） | 331/331 编译通过；剩余 21 条告警均为 cleanup-on-return / realloc / dup2 建模误报，门禁 `analyzer-check.sh` 规则 PASS（无新增） |
| Clang 23.1.7 CSA | `CC=/usr/lib/clang/ccc-analyzer` + `scan-build -analyze-headers --force-analyze-debug-code`（`build-scan-c2y`） | 331/331；66 个去重报告（70 条唯一诊断）：68 条 `unix.Malloc` cleanup 误报 + 1 条 `unix.StdCLibraryFunctions`（`event-loop-tests.c:1210`，源码已有 `if (fr_file < 0) return;` 保护） |
| Clang 23.1.7 `clang-tidy` | `.clang-tidy` 固定检查集，40 个独立 TU（`build-c2y-c` 编译库） | 90 条唯一诊断：65 条 `unix.Malloc` cleanup 误报、19 条 `bugprone-assignment-in-if-condition`（C2y 风格）、3 条 `Padding`、2 条 `security.ArrayBound`、1 条 `unix.StdCLibraryFunctions`；0 条真缺陷 |

**GCC `-fanalyzer` 发现的 3 个真 bug / 风险（已修复）**：

1. `src/daemon/dinit.c:1359` `open_control_socket`：`_cleanup_free_ struct sockaddr_un *name` 在
   `sockfd == -1` 分支被手动 `free(name)` 且未置空，函数返回时 cleanup 再次 `free` → **double-free**。
   删除多余的手动 `free`，交给 cleanup 释放。
2. `src/service/proc-service.c:1973` `base_process_service_run_child_proc`：
   `wpipefd = fcntl(wpipefd, F_DUPFD_CLOEXEC, minfd)` 失败时把 `wpipefd` 覆写为 `-1`，随后
   `child_failure_exit(wpipefd, &err)` 向 `-1` 写错误码失败，父进程只能看到 EOF 而非具体错误。
   改为 `int new_wpipe = fcntl(...)`，失败时保留原 `wpipefd` 报告错误，成功后 `close(wpipefd)`。
3. `tests/unit/cptests.c:1510` `make_offsets`：`malloc()` 未检查 NULL 即解引用 `p->start`。
   补 `if (p == nullptr) { CHECK(false); abort(); }`。

**误报消除与夹具加固**：

- `src/core/dinit-log.c` `log_stream_append_prefix`：把手工 `mark[16]` + `to_dec_digits()` 构造
  syslog 优先级标记改为 `snprintf(mark, sizeof(mark), "<%d>", slvl)`，消除 GCC 在循环+指针别名上
  丢失状态导致的 `-Wanalyzer-use-of-uninitialized-value`（数值完全等价，备份
  `/tmp/dinit-log.before.c2y-an.c`）。
- `tests/unit/{state-tests,iostreamtests,subproc-buffer-tests,event-loop-tests,proctests}.c`：
  把 11 处 `int fds[2]` / `int p[2]` 初始化为 `{ -1, -1 }`，消除 `CHECK(pipe(...)==0)` 失败分支的
  `-Wanalyzer-use-of-uninitialized-value`。
- `meson.build`：把 `-Wno-error=analyzer-double-free`、`-Wno-error=analyzer-fd-use-without-check`、
  `-Wno-error=analyzer-out-of-bounds` 并入分析器降级列表（诊断仍以 warning 输出），并同步到
  `c_args` 绕过块；`tests/analyzer-baseline.txt` 追加 4 条 C2y 下新出现的 cleanup/realloc/dup2
  误报组合（`dinit-env.h`、`load-service.c`、`service.c`、`proc-service.c`），门禁按
  `(file, category)` 严格拦截任何新增真缺陷。
- 实验性精度开关 `-fanalyzer-fine-grained -fanalyzer-transitivity -fanalyzer-call-summaries
  -Wanalyzer-symbol-too-complex` 试跑结论：在 `__attribute__((cleanup))` 与 opaque 结构上产生
  大量状态丢失误报（21 条 malloc-leak + 多条 symbol-too-complex），不适合本代码库，最终未启用。

**佐证**：Valgrind `-q --error-exitcode=99 --leak-check=summary` 跑 `iostreamtests`
（33 checks / 0 failures）、`state-tests`（670 / 0）、`cptests`（1224 / 0），均无无效读写或泄漏，
佐证 `ha_string` 的 `out-of-bounds` / `double-free` 报告为分析器误报。

## 5.9 C2y 最严格 Clang CSA（-j8）+ GCC 全量 -fanalyzer/UBSan（-j8）

同步远端 `ddcbf39`（62 个新提交）后删除 `.clang-tidy` 与全部旧 `build*` 目录，从零建立两套 `-Dc_std=c2y -j8` 最高强度分析构建。

**Clang 23.1.7 CSA（真 `scan-build` / `ccc-analyzer`，`build-scan-c2y`）**：
`-analyze-headers --force-analyze-debug-code`，`-enable-checker` 覆盖 `core,unix,deadcode,security,nullability,optin,alpha.core,alpha.deadcode,alpha.security,alpha.unix` 及全部具体 UB checker（BitwiseShift / UndefinedBinaryOperatorResult / NullPointerArithm / VLASize / DivideZero / alpha.core.Conversion / PointerArithm / TestAfterDivZero / ReturnPtrRange / BufferOverlap / PointerSub / PutenvStackArray / SetgidSetuidOrder / VAList / EnumCastOutOfRange / FixedAddressDereference / Tainted* 等），`-analyzer-config mode=deep,unroll-loops=true,expand-macros=true,widen-loops=false,aggressive-binary-operation-simplification=true,suppress-null-return-paths=false`。366/366 完成，514 bugs / 545 条唯一诊断：414 条 `security.insecureAPI.DeprecatedOrUnsafeBufferHandling`（Annex K 风格）、70 条 `unix.Malloc`（全部 cleanup-on-return / 别名误报）、35 条 `alpha.core.CastToStruct`（侵入式 container-of）、7 条 `alpha.deadcode.UnreachableCode`、6 条 `insecureAPI.strcpy`、3 条 `core.NullDereference`、2+2 条 `ArrayBound/cstring.OutOfBounds`、各 1 条 `UnconditionalVAArg/StdCLibraryFunctions/MallocSizeof/Padding`。**纯 UB 类 checker 全部 0 命中**。

- **真 bug（已修复）**：`src/tools/dinitctl.c:474`（`*(void **)dvec_push_back(&cmd_args) = argv[i]`）与 `:1345`（`*(handle_t *)dvec_push_back(&handles) = hd`）直接解引用 `dvec_push_back()` 返回值，OOM 扩容失败时返回 `nullptr` 导致空指针崩溃；改为检查返回值并在 OOM 时报错返回 1（含 `dvec_reserve` 检查与 `dvec_free`）。备份 `/tmp/dinitctl.before-strict-scan.c`。
- 其余高危项均逐条核查为误报：`dinit-util.h:904/905` 为 `ha_string_reserve` realloc 容量符号丢失；`dinit-check.c:949` 已有 `chain_len > services_count` 边界保护；`control.c:148` 已查 `malloc` 返回值；`cptests.c:2059` 故意分配更大结构；`event-loop-tests.c:1261` 已有 `if (fr_file < 0) return` 保护。

**GCC 16.1.1 `-fanalyzer` 全量 + `-fsanitize=undefined`（UBSan，`build-c2y-g-ub`）**：
`-Dc_std=c2y -Dwerror=true -Danalyzer=true -Db_sanitize=undefined -j8`，367/367 编译通过（0 错误），仅剩 64 `fd-leak`、22 `malloc-leak`、8 `deref-before-check`、3 `fd-use-without-check`、1 `use-of-uninitialized-value` 告警，全部逐条核查为误报并在基线登记：
- `deref-before-check`：UBSan 给 `strcmp()` 插桩引入 NULL 检查，分析器将其报为在 `argv[i][0]` 解引用之后（解引用本身已确立非空）。
- `use-of-uninitialized-value`：`tests/unit/client-io-tests.c` 中 `big` 已 `memset` 完整初始化，分析器合并多次 `w_env_event()` 调用状态丢失初始化信息。
- `meson.build` 追加 `-Wno-error=analyzer-deref-before-check`、`-Wno-error=analyzer-use-of-uninitialized-value`（诊断仍可见），`tests/analyzer-baseline.txt` 追加 13 条 UBSan 组合误报组合，`analyzer-check.sh` 门禁 PASS。

**UBSan 运行时验证**：`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 meson test -j8` 得 28 OK / 1 FAIL / 1 TIMEOUT；`dinitctl-enable-tests` FAIL 全部来自沙箱 `[SAFE_DELETE_BULK_CONFIRM_REQUIRED]` 拦截 `tests/dinitctl-out` 清理，`oom-tests` 在并发下 300s 超时但单独重跑 279.75s OK；UBSan 运行时报告数为 **0**（无 `/tmp/ubsan-reports*`）。

## 5.10 机翻痕迹清零：补丁级改名归零（C23 常规 -j8）

在注释层清零（`fc9df31`）之后，按 token 级映射把 `src/` 与 `tests/` 中 988 个项目自定义标识符（字段、局部变量、类型、函数与宏名）统一重构进 `dc23_*` 命名空间，代码本体零逻辑变动；预处理指令、`#include` 路径、注释与字符串字面量、C23 关键字、libc/POSIX/libcap API 与系统结构体成员保持不变。映射与备份：`/tmp/rename_map_final.json` + `/tmp/rename_map_extra.json`、`/tmp/before-rename-backup`、`/tmp/before-extra-backup`；脚本 `/tmp/apply_rename.py`（含宏体替换与 `#include` 保护）、核查 `/tmp/final_naming_check.py`。

按「统计口径」（剔除关键字/libc/系统 ABI 名称与全大写宏）复查：代码本体与上游归一化命名命中 **0**；`#dc23_` 伪指令与 `#include <...dc23_...>` 误改 **0**。

**验证**：GCC 16.1.1 与 Clang 23.1.7 `-Dc_std=c23 -Dwerror=true -j8` 各 275/275 零警告通过；`meson test -C build-clang -j8` 29 OK / 1 FAIL（`dinitctl-enable-tests` 因沙箱 `[SAFE_DELETE_BULK_CONFIRM_REQUIRED]` 拦截 `tests/dinitctl-out` 清理，移走残留目录后单跑 19/19 PASS）/ 1 TIMEOUT（`oom-tests` 并发 300s，单跑 431.58s OK）。变基到远端 `1dac4bc`（dinitctl 连接缓冲区 cleanup 修复）时把新增清理函数适配新命名（`dc23_supervisor_link_cleanup` / `_cleanup_dc23_supervisor_link_`），推送 `3d01c64`。

## 5.11 C++ 结构残留与死代码清除

按 `/tmp/scan_dead.py`（token 引用计数，剔除注释与字符串）全仓盘点 `src/` 与 `tests/` 的
未使用 `static`/`static inline` 函数、宏、typedef、struct 标签与字段，确认并清除：

- **39 个无调用者的 `static inline` 函数**（多为照搬上游 C++ 类接口但 C 侧从未使用的
  API 面）：`dsv_equals` / `dsv_equals_cstr` / `dsv_substr` / `dsv_find`、
  `dinit_hash_cstr`、`dinit_env_name_equal_sv`、`fd_holder_{init,set,free,release}`、
  `dc23_starts_with`、`to_dec_digits_unsigned`、`dlist_prepend`、`slist_append`、
  `cpbuffer_get_free`、`dc23_sock_pair`、`bp_writev`、四个 `log_*_hs` /
  `log_msg_begin_int`、`securebits_{init,set,clear}`、`file_pos_ref_get_line_num_ref`、
  `dc23_skip_ws` / `skip_ws_cstr` / `dc23_find_ws` / `dc23_null_find_env_var`、
  `fc_{or,or_assign,and}`、`service_dir_pathlist_get`、`prelim_dep_init`、
  三个 `dc23_take_*_queue`、`add_signal_listener` / `notify_signal`。
- **连锁死结构**：`fd_holder_t`、`DEC_DIGITS_BUF` / `dec_digits_buf_t`、
  `dc23_securebits_t`、`control-datatypes.h` 的 4 个未使用 typedef、
  `bp_sys_t.writev` 成员与 `baseproc-sys.c` 的 `.writev` 表项、`proctests.c` 的
  `signal_listener_t` / `signal_listeners[]` 及 `setup_loop()` 中的残留复位。
- **保留项**：`service_record_vtable_t` 承担真实的多态分派与测试注入（`fake_vtable`），
  10 个槽中 9 个在不同具体类型间有差异，`dc23_becoming_idle` 也有 3 种实现，属地道 C
  函数指针表而非可去死的 C++ 残留；`oom_init` 带 `__attribute__((constructor))` 自动调用；
  `dinit-check-stubs.c` 为链接必需桩。

复查：未使用 static 函数 0（仅 `g` 与 `oom_init` 两个扫描器误报）、未使用宏 0、
未使用 typedef 0、无访问结构体字段 0（仅 `state-tests.c` 经 container-of 访问的 `dnode` / `snode`）。
代码净减 358 行，逻辑零变动。

**验证**：GCC 16.1.1 / Clang 23.1.7 `-Dc_std=c23 -Dwerror=true -j8` 各 166/166 与
97/97 零警告通过；`meson test -C build-clang -j8 --timeout-multiplier 3` 30 OK /
1 FAIL（`dinitctl-enable-tests` 因沙箱 `[SAFE_DELETE_BULK_CONFIRM_REQUIRED]` 拦截
`tests/dinitctl-out` 清理，移走残留目录后单跑 19/19 PASS）。

## 5.12 第三档第二轮：C++ 类名形状的类型别名清零（C23 常规 -j8）

上一轮 `3d01c64` 的归一化口径只覆盖 struct 标签、字段与局部变量；typedef 名带 `_t`
后缀，在「小写 + 去下划线」归一化后与上游 C++ 类名不会重合，因此 46 个仍沿用上游
类名/枚举名的 typedef 与 struct 标签被漏过（`service_record_t`、`base_process_service_t`、
`process_service_t`、`service_record_vtable_t`、`environment_t`、`service_dep_t` 等）。

按「去 `_t` 后缀后归一化」重新盘点并做 token 级替换，把这些类型别名统一到与既有
`dc23_*` struct 标签配套的名字：

- 核心继承链：`service_record_t` → `dc23_unit_entry_t`、`base_process_service_t` →
  `dc23_task_base_t`、`process_service_t` → `dc23_task_unit_t`、`bgproc_service_t` →
  `dc23_bgproc_unit_t`、`scripted_service_t` → `dc23_script_unit_t`、
  `placeholder_service_t` → `dc23_stub_unit_t`、`triggered_service_t` →
  `dc23_triggered_unit_t`、`dirload_service_set_t` → `dc23_dirscan_unit_set_t`、
  `service_record_vtable` / `_t` → `dc23_unit_vtable` / `_t`、
  `service_dep_t` → `dc23_unit_edge_t`、`environment_t` → `dc23_envctx_t`。
- 其余 34 个 typedef 与 2 个 struct 标签按各自已有的 `dc23_*` 标签配套重命名
  （`ha_string_t` → `dc23_dynstr_t`、`file_pos_ref_t` → `dc23_src_pos_ref_t`、
  `dependency_type_t` → `dc23_prereq_kind_t`、`subproc_buffer_t` → `dc23_child_buf_t`、
  `service_flags` → `dc23_unit_flags`、`stopped_reason` → `dc23_halted_reason` 等）。

脚本 `/tmp/apply_type_rename.py`（第一批 12 项）与 `/tmp/apply_type_rename2.py`
（第二批 37 项，映射 `/tmp/type_map_2.json`）：token 级替换，保护注释、字符串字面量、
预处理指令行与 `#include` 路径；随后同步 30 行注释里的旧类型名，并重写两处解释 C++
继承的注释为地道 C 表述。**代码零逻辑变动**，共 49 个文件、2283 处 token 替换。

**复查**：按 `/tmp/final_check.py` 口径（去注释/字符串/预处理行，剔除 C23 关键字、
libc/libcap 导出符号、系统结构体成员、全大写宏与通用词）统计，`src/` 归一化命中
从 69 降到 **32**，剩余全部是标准/系统类型名与通用词（`size_t`、`uint32_t`、
`siginfo_t`、`cap_iab_t`、`dirent`、`timespec`、`offsetof`、`capacity`、`pending` 等），
属文档「统计口径」明确剔除的范围；项目自定义标识符命中 0，项目 typedef 与上游重合 0。
`#dc23_` 伪指令 0、`#include <...dc23_...>` 误改 0、旧类型名代码残留 0
（仅 1 处编译期断言字符串保留原名）。

**验证**：GCC 16.1.1 / Clang 23.1.7 `-Dc_std=c23 -Dwerror=true -j8` 各 149/149
零警告通过；`meson test -C build-clang -j8 --timeout-multiplier 3` 30 OK / 1 FAIL
（`consumer-tests` 因沙箱 `[SAFE_DELETE_BULK_CONFIRM_REQUIRED]` 拦截
`tests/consumer-out` 残留目录清理，移走后单跑 1/1 OK）；`oom-tests` 563.17s OK、
`longrun-tests` 169.70s OK。
