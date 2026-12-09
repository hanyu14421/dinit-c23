# src 目录结构

按功能分层，头文件与实现放在同一个目录里（不再有 `includes/` 大杂烩）。
所有 `#include` 都带层前缀，从 `src/` 根算起，例如：

```c
#include "core/dinit-util.h"
#include "service/service.h"
#include <service/proc-service.h>
```

`meson.build` 里只有一条 `include_directories('src')`，前缀因此可解析。

```
src/
├── mconfig.h            构建期能力开关（SUPPORT_CGROUPS / USE_UTMPX / ...）
├── core/                基础设施，不依赖服务模型
│   ├── dinit-util.{c,h}     ha_string、分词、文件读写、位运算等工具
│   ├── dinit-compat.h       C18 兼容层（nullptr / static_assert / alignas），强制 include
│   ├── dinit-ll.h           侵入式链表
│   ├── cpbuffer.h           环形字节缓冲（控制协议用）
│   ├── dinit-socket.h       socket 辅助
│   ├── dinit-iostream.{c,h} 异步 iostream（文件 / 管道）
│   ├── dinit-log.{c,h}      日志缓冲、日志文件
│   ├── event-loop.{c,h}     事件循环（fd / 定时器 / 信号，dasynq 的替代）
│   ├── signal-map.{c,h}     信号名 ↔ 信号值
│   └── file-input-stack.h   服务描述的输入栈（支持 @include 嵌套）
│
├── env/                 环境变量
│   └── dinit-env.{c,h}      env_map、env-file 解析、变量替换 ($VAR / ${VAR:-x} / $/)
│
├── service/             服务模型与加载器
│   ├── service.{c,h}        服务记录基类、状态机、依赖、监听器
│   ├── proc-service.{c,h}   进程服务（fork/exec、pid 跟踪、stop/restart 策略）
│   ├── baseproc-sys.{c,h}   进程侧系统调用薄封装（可替换，便于测试）
│   ├── cgroups-state.{c,h}  cgroup v1/v2 探测与 run-in-cgroup
│   ├── service-dir.h        服务集合（目录加载器）接口
│   ├── service-constants.h  状态/事件枚举常量
│   ├── service-listener.h   监听器回调定义
│   ├── load-service.{c,h}   服务描述解析（设置表、依赖、rlimit、+= 校验、ring 检测）
│   ├── settings.c           全局设置（--help / 日志等）
│   └── dinit-settings.h     设置名常量
│
├── control/             控制协议
│   ├── control.{c,h}        daemon 侧连接、命令分发
│   ├── control-cmds.h       命令字节定义
│   ├── control-datatypes.h  协议数据类型
│   └── dinit-client.c       客户端侧：连接、握手、收发（dinitctl/check/monitor 共用）
│
├── daemon/              PID 1 / 用户实例主程序
│   ├── dinit-main.c         main()，只调用 dinit_main()
│   ├── dinit.c              启动、服务集装配、信号、控制 socket、主循环
│   ├── dinit.h              daemon 全局（信号掩码、active_control_conns 等）
│   ├── shutdown.c           关机/重启/halt/kexec 与 --console 交互菜单
│   ├── options-processing.{c,h}  命令行选项
│   └── dinit-utmp.h         utmp/utmpx 记录
│
└── tools/               独立可执行
    ├── dinitctl.c           控制客户端
    ├── dinit-check.c        离线/在线服务描述检查
    ├── dinit-check-stubs.c  让 dinit-check 能链接 daemon 侧符号的空实现
    └── dinit-monitor.c      事件监视
```

## 依赖方向

```
tools ──► control(client) ──┐
                            ├──► service ──► core
daemon ─► control(server) ──┘        │
   └────────────────────────────────►env
```

`core` 不依赖 `service`，`service` 不依赖 `control`，`tools` 不碰 `control/control.c`
（daemon 侧实现），三条约束在 `meson.build` 的目标划分里直接体现：

- `dinitctl` = `tools/dinitctl.c` + `control/dinit-client.c` + `core_base` + `env` + `settings` + `baseproc-sys`
- `dinit-check` = `tools/dinit-check.c` + `dinit-check-stubs.c` + `dinit-client.c` + `core` + `env` + `service`
- `dinit-monitor` = `tools/dinit-monitor.c` + `core` + `env` + `baseproc-sys`
- `dinit` = `daemon/*` + `control/control.c` + `core` + `env` + `service`
- `shutdown` = `daemon/shutdown.c` + `core` + `baseproc-sys`

## 新增文件时

1. 按功能选目录，不要新建"公共"目录；头文件跟着实现走。
2. `#include` 写 `<层>/<名字>.h`。
3. 在 `meson.build` 里把源文件加到对应的 `*_src` 变量；如果只属于某个可执行，
   加进它自己的 `files()` 列表。

没有 Makefile：构建只有 Meson（`meson setup build && meson compile -C build`）。