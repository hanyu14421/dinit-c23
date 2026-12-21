# 可提取的工程代码

这份清单按"工程资产"归档，用于将来在新仓库里复用。上游 dinit 是 C++ 项目，
本仓库没有任何一行上游源码；下面区分的是**工程实现**与**行为规格**，不是许可归属。

## A. 完全自有的工程代码 —— 可直接复用，许可随意

没有任何上游对应物，纯粹是这次做移植时写出来的工程设施：

- `tests/qemu/build-initramfs.sh`、`run-qemu.sh`、`mkcpio.py` —— 自拼 initramfs、
  自算 newc cpio、QEMU 以 `rdinit` 跑真 PID 1
- `tests/qemu-pid1-tests.sh` —— 差分框架：用例目录约定（`driver.sh`/`services/`/
  `boot`/`timeout`/`dinit-args`）、`ctl()` 输出前缀与排序后比对、transcript 归一化
  （pid、`Process ID:`、时间戳、ANSI、`reboot: errno`）
- `tests/longrun-tests.sh` —— 长跑探针：500 次起停、自动重启 churn、启动中取消，
  采样 `/proc/PID/fd` 与 `VmRSS`，判趋势而非单点
- `tests/console-tests.sh`、`monitor-tests.sh`、`check-online-tests.sh`、`pid1-tests.sh`
  —— 四个对照测试的脚手架（驱动方式、pty 交互、字符级比对）
- `meson.build` 的源集合分组、`meson-musl.ini` 交叉文件、`meson_options.txt`
- `test-build.sh`、`scripts/build-musl.sh`
- `src/core/event-loop.c` —— epoll + signalfd + timerfd 的封装（先派发 signalfd 再派发 fd
  这个顺序是自己定的，理由是让退出状态在失败上报前可见）
- 容器与工具：动态数组、依赖链表、队列、字符串处理、`src/core/dinit-compat.h` 的
  C18 兼容宏、日志格式化底层

## B. 自有 C 实现，对应上游的一项行为 —— 复用建议：改命名与注释

代码本身是这次写的，但函数划分、状态机组织沿用上游的结构，注释也多是说明
"上游此处如何处理"。搬到新仓库时建议重命名、重写注释，让表达跟新设计走：

- `src/service/service.c` —— 服务记录、状态机、依赖调度、重启决策
- `src/service/proc-service.c` —— 进程启停、console 交接、readiness、退出收割
- `src/service/load-service.c` —— 服务描述解析（`key = value` 全部设置项）
- `src/service/service-constants.h`、`service.h` —— 状态/事件/依赖类型枚举
- `src/control/control.c`、`src/daemon/dinit.c` —— 控制协议与控制 socket
- `src/tools/dinitctl.c`、`dinit-check.c`、`dinit-monitor.c` —— 三个命令行前端
- `src/env/` —— 环境变量块与替换

## C. 上游资产的移植 —— 保留文件头声明

- `tests/unit/proctests.c`、`load-tests.c`、`state-tests.c`、`envtests.c`、
  `iostreamtests.c`、`cptests.c` —— 对应上游同名 C++ 单元测试，属于上游作品
- `tests/igr/` 与 `run-igr.sh` —— 跑的是上游官方集成测试套件，未修改

`src/` 与自写测试的文件头是 `SPDX-License-Identifier: 0BSD`（见 `LICENSE`）：
随便用，不需要署名，不担保。A 类、B 类都是这种。

C 类不同：`tests/unit/` 里那六个是从上游 C++ 单测逐例翻译过来的，翻译就是
受保护的表达，换不掉，所以它们保留 `Apache-2.0` 与上游版权声明；
`NOTICE` 里点名了具体是哪六个文件。用它们的人只需保留那份声明。
上游官方集成测试不随仓库分发，是验证时单独 checkout 跑的。

## 附：行为规格文档（可直接参考，不含代码）

- `CONVERSION-REPORT.md` —— 69 条差异，每条记录上游行为、移植踩的坑、修法
- `NOTES-for-a-future-init.md` —— 从零写 init 时该避开的坑