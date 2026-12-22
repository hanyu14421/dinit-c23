# 差分回归套件

同一份 service 目录、同一串 `dinitctl` 命令，分别跑上游 C++ `dinit` 与本移植 `dinit`，
输出归一化后逐字节对比。

```bash
# 上游参考（构建一次即可）
git clone https://github.com/davmac314/dinit ref/dinit-master
cd ref/dinit-master && ./configure && make && cd -

# 本移植（每个变体一个构建目录，musl 与 glibc 可以同时存在）
meson setup meson-glibc && meson compile -C meson-glibc

# 运行（40 个用例）
export DINIT_REF=$PWD/ref/dinit-master/src
export DINIT_NEW=$PWD/build/glibc
for s in run.sh run2.sh run3.sh run4.sh; do bash tests/$s; done
```

`DINIT_REF` / `DINIT_NEW` 指向任意两份构建即可，因此同一套用例可以跑三种配对：
上游 vs glibc、上游 vs musl、glibc vs musl（两个 libc 互相对跑，专门用来暴露
"依赖 libc 具体实现"的 bug——比如早前日志文件权限被写成 000 那个问题就是这么发现的）。

- 每个用例的结果：`tests/run*/<case>.diff`（空即通过）
- 两侧完整输出：`tests/run*/<case>-{ref,new}.out`
- daemon stderr（含 ASan 报告）：`tests/run*/<case>-{ref,new}.log`

内存检查：把 `make` 换成 `-fsanitize=address` 构建并 `export ASAN_OPTIONS=detect_leaks=0`，再跑同一套用例。

## 服务状态机单元测试

`unit/state-tests.c` 是上游 `src/tests/tests.cc`（47 个用例）的白盒移植：直接构造
`service_record`/`service_set`，用替身服务类型驱动 start/stop/restart/依赖传播/失败重启判定。

```bash
meson test -C meson-glibc state-tests    # 47 用例 / 621 项断言
./meson-glibc/state-tests                # 直接跑，退出码 0 表示全通过
```

### 编译器矩阵（`compiler-matrix.sh`，需要 gcc ≥ 14 / clang ≥ 18）

```bash
tests/compiler-matrix.sh                # gcc/clang × c23/c2y 四行 + 分析器一行
tests/compiler-matrix.sh --with-tests    # 每行再跑 meson test
JOBS=8 tests/compiler-matrix.sh
```

每个组合一个 `build-<name>` 目录；某一行失败不会中断其余行，最后汇总并返回非零。
**分析器那一行的出口是 `tests/analyzer-check.sh`，不是"构建成功"** —— 之前矩阵只把
分析器输出 `tee` 到日志，没人比对，新诊断等于不存在。

本机（gcc 11.4）跑不了这个矩阵：`-std=c23`/`-std=c2y` 都不支持。矩阵脚本是给装有多版本
编译器的机器用的，本机只能跑单配置构建。

### 静态分析构建（`-Danalyzer=true`）

```bash
meson setup banalyzer . -Danalyzer=true -Dwerror=true
ninja -C banalyzer            # 慢很多：每个文件都跑一遍 -fanalyzer
```

`-fanalyzer` 是体检工具，不是正确性模式：`-Wanalyzer-too-complex`（"分析到此为止"）与三类
已裁定误报（fd-leak / null-dereference / malloc-leak，依据见 `CONVERSION-REPORT.md` 第 175 条）
在这个选项下只降级为 warning，不关闭检查，也不会因为 `-Dwerror=true` 把构建打挂。
新增诊断都要过基线：`tests/analyzer-check.sh <builddir>` 会把分析器输出和
`tests/analyzer-baseline.txt`（按"文件 + 类别"记录）比对，**基线外出现一条就 exit 1**。
基线不记行号（行号会漂移），也不收"改代码修好的"诊断——那些要是回来了，脚本必须红。

**不要用 `-fsyntax-only` 去跑 analyzer**：那条路径不生成 CFG，analysis pass 根本不运行，
得到的"0 条诊断"是假的（第 174 条踩过）。

### clang 静态分析（手工，需要 clang / scan-build）

```bash
scan-build -o scan-reports ninja -C build-clang-c2y 2>&1 | tee clang-analyzer.log
tests/analyzer-clang-check.sh clang-analyzer.log
```

clang 的 checker 集合与 gcc `-fanalyzer` 不同，门禁也分开：`tests/analyzer-clang-baseline.txt`
按 `文件 + 检查器 + 允许条数` 记录，超出或出现新组合即 exit 1。脚本只比对不构建。
改代码修掉的诊断**不要**写进基线 —— 回来了必须红。

### `cloexec-check.sh`（手工，端到端）

```bash
./tests/cloexec-check.sh /path/to/build   # 用该 build 目录里的 dinit / dinitctl
# dinit pid=...
# socket fds with CLOEXEC=2 without=0     ← rc=0 才算过
```

起一个真实 dinit，加载一个 `options = pass-cs-fd` 的 process 服务（control socket 只在声明了
该选项时才创建），然后逐个读 `/proc/<dinit-pid>/fdinfo/*` 的 `flags` 字段，要求**每个**
`socket:[...]` fd 都带 `O_CLOEXEC`。变异回"`bp_fcntl_arg` 丢掉 arg"会看到
`socket fds with CLOEXEC=1 without=1` 并 rc=1 —— 那正是修复前 daemon 把自己的控制 socket
交给每个被启动服务的状态。未注册进 meson（要起真 daemon、要 `pkill -x dinit`），与
`fd-leak-loop.sh` 同级。

## 进程服务器单元测试（上游 proctests 移植）

```bash
meson compile -C meson-glibc proctests && ./meson-glibc/proctests
# 1217 checks, 0 failures
```

按上游 `src/tests/proctests.cc` 逐用例搬运的 61 个用例，覆盖 process / bgprocess / scripted
的启动、通知、停止、超时、重启、平滑恢复与 stop 命令时序。

`proc_restart_limit` 是新增用例：`restart-limit-count = 2` + `restart-limit-interval = 10s`，
前两次意外退出各重启一次，**第三次直接停在 STOPPED**（不给第四次机会）。这一条把"计数在真正重启
时加、在检查时不加"钉死——把比较改成 `>` 差一位，整套 proctests 会红 19 条。

`case_baseproc_wrappers()`（第 29 轮新增，15 条断言）测的不是状态机，而是 `baseproc-sys.h` 里那几个
inline 系统调用包装**是否真的把参数转发了**：`F_SETFD` 必须让 `F_GETFD` 读回 `FD_CLOEXEC`；
`O_CREAT` 必须以 `0600` / `0640` 落盘（两个不同权限值，防止写死）；两参 `bp_open()` 仍然能打开
前者创建的文件。修前这三个包装是单个 `...` 函数、只转发前两个参数，`FD_CLOEXEC` 从未设上、
`mode` 从未到达 `open()`，这些断言会直接红。端到端由下面的 `cloexec-check.sh` 再校一次。

`case_cloexec_fail_start()`（第 30 轮）是 `case_baseproc_wrappers()` 的续：包装转发正确还不够，
**转发失败时调用者必须停手**。替身让 `F_SETFD` 返回 `-1`（`F_GETFD` 仍走真实实现），两段分别
覆盖 notification pipe 与 `pass-cs-fd` 的 control socket，断言服务停在 `SS_STOPPED`、`next_fake_pid`
没有变化（没有 fork 出子进程）。把调用点改回 `(void) bp_set_cloexec(...)` 会红 2 条。

`proc_restart_limit_while_stopping` 补的是另一条更容易漏的路径：服务在**重启过程中**
（`SS_STOPPING` + `waiting_for_deps`，目标仍是 `SS_STARTED`）进程自己先退出。修复前这里直接
`stopped()` → 自动重启，`restart-limit-count` 被绕过一次；修复后同样先 `check_restart()`。用例
用白盒把 `restart_interval_count` 顶到上限、`restart_interval_time` 设成"现在"，断言 A 停在
`SS_STOPPED`、没有再次 fork、无残留 timer。

`prepared_by_*` 这一组补的是 `prepared-by` 与别的机制**组合**时的行为（单独跑 `prepared_by_restart`
只有"重启时重新准备"这一条线）：`prepared_by_restart_limit`（主服务已到重启上限 → 不重启，准备服务
照常 cleanup）、`prepared_by_start_fail`（prepare 失败 → 主服务 `SRD_DEPFAILED`，一个进程都不多 fork）、
`prepared_by_two`（两个准备服务都要各自 prepare/cleanup）、`prepared_by_cancel_restart`（重启 delay
未到期就停止 → 时间推进 5 秒也没有任何新 fork）。`failure_cond_matrix` 把
`failure-conditions` × 4 种退出方式（exit 0 / 1、SIGTERM、SIGKILL）的 13 个组合跑一遍，
断言 stop reason 是 `SRD_TERMINATED` 还是 `SRD_TERMINATED_FAILED`，以及 `ARM_ON_FAILURE`
的 dependent 会不会因此重启。

`proc_notify_start` 额外把 readiness 通知**拆成三段喂进去**（`"ok"` → `" started"` → `"\n"`），
每段之后都断言仍是 `SS_STARTING`，只有换行到达才转 `SS_STARTED`。上游原本一次喂整行
`"ok started\n"`，那种写法对"有没有等换行"是不敏感的：把 `memchr(buf, '\n', r)` 换成
`r > 0` 上游也照样过，我们会红 2 条。依赖 `tests/unit/test-loop.c`
提供的假事件循环（可注入 fd 事件、子进程退出、推进时钟），以及 `bp_sys` 函数表上的
`fork`/`kill`/`read`/`close`/`open`/`waitid` 伪造实现。

## 环境变量 / 输入流 / 加载器单元测试

```bash
meson test -C meson-glibc envtests            # 22 checks（上游 envtests.cc，2 用例 + 本地 1 用例）
meson test -C meson-glibc iostreamtests       # 67 checks（上游 iostreamtests.cc，7 用例）
meson test -C meson-glibc load-tests          # 353 checks（上游 loadtests.cc，15 用例 + 本地补充）
```

`envtests.cc` / `iostreamtests.cc` 上游依赖 `bp_sys` 的假 fd（`allocfd` / `supply_read_data` /
`extract_written_data`），这里改用真实 pipe 产生同样的读写时序；测的仍是同一份 `dinit-env.c`
与 `dinit-iostream.c`。`load-tests.c` 是加载器的白盒测试，服务描述直接写在临时目录里再用真实加载路径解析。

`environment_get()` 的契约是"调用方拥有返回值"：`true` + `*out == NULL` 表示变量未定义，`true` +
非空 `*out` 是 `NAME=VALUE` 的新分配串（调用方必须 `free()`），`false` 是 OOM。`get_value()` 用
`static char *held` 持有上一次的结果并在下次调用前释放——旧契约（命中 set_vars 时借用 hashset 内部
指针、命中父环境时返回 `malloc` 串且不告诉调用方）让任何调用点都至少错一半。

## 控制协议单元测试（上游 cptests 移植）

```bash
meson compile -C meson-glibc cptests && ./meson-glibc/cptests
# 1221 checks, 0 failures（28 个用例）
```

按上游 `src/tests/cptests/cptests.cc` 逐用例搬运。上游用 `bp_sys::allocfd()` 伪造 fd 并手工注入
收发字节；这里改用**真实 `AF_UNIX` socketpair**：daemon 侧交给 `control_conn_create()`，测试侧直接
读写，事件投递调用 `control_conn_data_ready()`，然后循环 `control_conn_send_data()` 把 `outbuf` 排空
（等价于上游的 `extract_written_data`）。覆盖协议协商、服务列举/查找/加载/卸载、启停/重启/温和停止、
依赖增删、`WAKE`、发信号、状态查询（v5 与原格式）、非法命令、`ENVEVENT` 推送等。

25 个用例里有两个是本移植特有的，针对"包边界"和"名字校验"这两类只有协议层才能测的东西：

- `cptest_split_packets`：把一条 `FINDSERVICE` **逐字节**写进 socketpair，每写一个字节就 `pump` 一次，
  断言"包未完整时绝无任何回包、最后一个字节到达才出现唯一回包"；再测两条命令同一流、切点落在
  第二条的长度字段中间。变异验证：`control.c` 里 `rbuf.length >= chklen` 改成 `>= 1`，这个用例直接挂死。
- `cptest_instance_names`：`svc@arg` 必须走到加载器（未知服务回 `NOSERVICE`，不是 `BADREQ`），
  尾部 `@`（空参数）同样放行；而 `t/e`、`..`、`.hidden`、`@inst`、`with space` 必须回 `BADREQ` 并断连。
- `cptest_enable_v7`：协议 v7 的 `ENABLE_SERVICE_V7` / `REM_DEP_V7` 必须回
  `CP_RPLY_SERVICESTATUS` + `STATUS_BUFFER6_SIZE`，**不是**单字节 ACK；第 2 字节是
  `dep_exists`（enable："依赖本来就在"）/ `did_remove`（disable："真的删掉了"）——daemon 从不读回
  这个字节，写反了别处发现不了；第 3、4 字节是目标的 current / target 状态。同一连接上老命令
  `ENABLESERVICE` / `REM_DEP` 仍只回一个字节（`REM_DEP` 删不掉时回 NAK，而 v7 回状态包 +
  `did_remove == 0`，两种"失败"在线上长得完全不同）。变异验证：`pkt[1] = dep_exists ? 1 : 0`
  翻成 `!dep_exists`，两条断言立刻红。
  这条用例能断言长度，靠的是把 `STATUS_BUFFER_SIZE/5/6` 从三处（`control.c`、`dinitctl.c`、
  测试自己）统一到 `control/control.h`：协议常量写三遍，改一处忘两处就等于让客户端读串包。

注意：`control_conn_cb()` 在需要关闭连接时会 `control_conn_free(conn)`，测试若把 conn 当作稳定的
句柄继续使用就会 UAF；所以本套测试不用 `control_conn_cb()` 驱动，直接调 `control_conn_data_ready()`。

## 分配失败（OOM）注入

```bash
meson test -C meson-glibc oom-tests
LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/oom-tests -v      # 每一步
LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/oom-tests --arm 279 --trace
```

`tests/unit/failalloc.c` 编成 `libfailalloc.so`，用 `LD_PRELOAD` 只作用于测试进程，导出
`failalloc_arm(n)`：从此刻起第 n 次分配返回 NULL，**且只返回一次**。只失败一次是刻意的——失败之后
分配器恢复正常，同一个场景里既能看"操作失败得干净"，也能看"失败之后对象图还能用"。
`oom-tests` 先跑一遍无注入基线（顺便数出整个序列的分配次数，当前 763），再对每个分配点各起一个子进程
逐一注入，场景是加载 → 重载被消费的服务 → 卸载生产者（生成 placeholder）→ 重新加载 → 动态增删依赖；
每个子进程结束时检查：记录非 NULL、记录有名字、每个依赖的 `from`/`to` 与持有者一致、
**消费者链接双向一致**（`b` 消费 `a` 当且仅当 `a` 的 `log_consumer` 是 `b`）、以及
**没有任何记录指向集合外的消费者**（只比较指针、不解引用，所以记录已经被销毁时也能抓着）。
崩溃由 `SIGSEGV` 处理器打栈后重抛，父进程报 `died from signal`。

另外两段扫描各自独立 fork，不计入 763：`error-class`（176 点）对一个没有任何依赖的服务逐个注入，
要求"加载失败时 `load_error_was_dep == false`"（它自己的配置存不下来，控制协议应回
`CP_RPLY_SERVICE_DESC_ERR`）；`absorb`（103 点）用 `p` ← `c` ← `d` 的消费链卸载 `c` 再加载，
要求失败后没有人留着指向已销毁记录的 `log_consumer`。

`case_add_service_oom()` 单独测一条不变量，不参与上面的 arm 扫描：把 `service_set_t` 灌到容量
边界（`records_count == records_capacity`，初始 4），只让下一次扩容的 `realloc` 失败，要求
`service_set_add_service()` 返回 `false`、`records_count` 不变、已有记录顺序不变；解除注入后
同一条记录必须能加进去。它防的是"记录建好了但没进集合、依赖却已经连上"这一类静默失败——
函数返回 void 时，这个状态从外部根本看不出来。

`--trace` 让注入器在失败点打印调用栈。输出只用 `write(2)` 和手写的十六进制格式化——任何 stdio 调用
都会分配内存，把"第 n 次分配"错位到别的调用点，那就等于换了个测试。`oom-tests` 用 `-no-pie` 链接，
所以打印出来的是可以直接喂给 `addr2line -f -e oom-tests <地址>` 的绝对地址。

`known-inconsistent` 是允许存在的已知不一致点数量，现在是 **0**，只能下调不能上调：新增的不一致会
立刻让测试变红，而不是悄悄进一份"已知问题"名单。

不变式里有一条容易被忽略但很关键：**"加载报告成功 ⇒ 描述里写的设置必须都落实"**（`a` 的 `env-file`、
`working-dir` 非空，`setup_incomplete` 为假）。只加产品侧检查而不加这条不变式，变异验证是抓不到的——
把加载期检查关掉，扫描仍然全绿。

### 进程状态机的 OOM 扫描（`oom-proctests`）

```bash
LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/proctests --oom
LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/proctests --oom --arm 1
OOM_TRACE=1 LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/proctests --oom --arm 1
```

同一个注入器，扫的是 `proctests` 里"真的走进程状态机"的两段：`start-stop`
（start → exec 成功 → stop → 回收 → 再 start → exec 失败）和 `argv`（`separate_args()` +
`set_command()` + start/stop）。基线分配数分别是 **0** 和 **1**——记录建好之后 `start-stop` 一次分配
都不做，这本身就是结论；将来若有人往这条路上加了分配，扫描会自动把它纳进来。

三条实现约束（踩过才知道）：
- 注入窗口只在被测操作内：先建记录再 `ARM`，否则打的是测试脚手架（`make_offsets` 的 `malloc`）。
- `supply_read_data()` 用静态池，不用 `malloc`：否则"子进程写了错误"这一步会让脚手架自己崩。
- `oom_main()` 里先 `setvbuf(stdout, 静态缓冲)`：stdio 的首个 write 会分配，否则崩溃点是 `printf`。

## 控制台输出对比

`console-tests.sh` 单独检查最显眼、也最容易悄悄退化的部分：`[  OK  ] svc` / `[FAILED] svc`
这两行状态输出。它与上游逐字节对比（pid 归一化），覆盖成功、启动失败、`waits-for` 依赖失败
三个场景，另有一个 `logfile` 场景同时开 `-l` 并比较 **console + 主日志** 两个通道：

```bash
bash tests/console-tests.sh                            # 默认 DINIT_NEW=meson-glibc
DINIT_NEW=$PWD/meson-musl bash tests/console-tests.sh
meson test -C meson-glibc console-tests                # 需 -Dreference_bindir=<上游 src>
```

## dinitctl enable/disable

`dinitctl-enable-tests.sh` 覆盖 `enable`/`disable` 这两条**既动文件系统又必须跟守护进程说话**的
路径：`waits-for.d` 里的链接决定下一次启动读什么，活着的 `service_record` 决定现在有没有这条依赖，
少任何一半都会出现"命令成功、行为没变"。20 个用例：

- `online-propagates`：`boot` 已启动时在线 enable `foo`，再 `start boot`，`foo` 必须真的起来
  （把在线分支禁用后此例失败，其余通过）。
- `offline-no-propagate`：同一场景加 `--offline`，链接要建、守护进程必须**不知道**（互相对照）。
- `disable`：删链接，且重复 disable 必须报错。
- `service-arg`：`svc1@hello` 的条目名带参数、目标必须是 `../svc1` 且能解析到描述文件。
- `refusals`：固定依赖、缺 `waits-for.d`、超长服务名三种情况都要**拒绝**且不留垃圾条目。
- `loader-parse`：描述必须由**真加载器**读，六个子场景：`@include` 里的 `waits-for.d` 生效且
  链接落在被包含文件指定的目录；include 里的 `type = nonsense` 让命令失败且**不写**条目；
  `@meta enable-via bar` 改变默认持有者；`@meta enable-via` 缺参数报错而不是退回 `boot`；
  `@meta enable-via hold@inst` 与 `@meta enable-via = hold` 必须被拒（上游同样拒绝：读值用
  `read_config_name`，遇 `@` 截断后残留即报 malformed），且 `hold.d` / `wf.d` 都不许留下条目；
  两个 `waits-for.d` 报 "multiple waits-for.d"；纯文本描述照旧成功。
- `online-env-expand`：在线模式下 `waits-for.d = $WFD` 要用**守护进程**的环境展开（测试里给
  守护进程 `setenv WFD=...`，dinitctl 自己的环境里不设），链接要落在展开后的目录。
- `disable-waits-stop`：`disable` 必须等到目标真的停下才返回。目标是一个 `stop-command` 里
  `sleep 0.5` 的 scripted 服务，所以"没等"是可测的：去掉等待后此例在 16 ms 内返回并失败。
  这正是上游 `2b25539` 的行为，靠 `CP_CMD_REM_DEP_V7` 把目标状态跟命令回包一起带回来，
  避免"命令返回后再单独查状态"中间被服务事件插队的竞态。
- `disable-waits-stop-v6`：同一场景用 `DINITCTL_CP_VERSION_MAX=6` 强制走旧协议分支
  （旧 `REM_DEP` + 单独的 `SERVICESTATUS` 查询）。协议本身没有"客户端报版本"的字段，
  所以这个环境变量是在客户端侧把协商结果压低、改用旧命令说话；它存在的唯一目的就是让
  这条兼容分支**真的被执行到**——把状态包偏移写错一位，只有这个用例会红。
- `disable-not-stopping`：目标还被别的已启动服务 `waits-for` 时，`disable` 不能让它停，
  必须打印 "disabled service is not stopping"。这条只能靠跟命令一起回来的状态判断。
- `disable-fs-failure`：把 `waits-for.d` 改成 `chmod 555`，`unlink` 必失败。要求：命令非 0 退出、
  链接还在、**守护进程里的依赖也还在**（服务继续运行）。旧顺序（先告诉守护进程再删链接）会让
  服务照样被停掉，这条就会红——正是评审要求的"运行时图与磁盘不一致"场景。
- `enable-fs-failure`：同样 `chmod 555`，`symlink` 必失败。要求：命令非 0 退出、没有留下条目、
  之后 `start boot` 也不能把这个服务拉起来（守护进程没被告知）。
- `online-dir`：守护进程用 `$d/svc`，`dinitctl` 故意给 `-d $d/elsewhere`。链接必须落在
  **守护进程的** `waits-for.d` 里（`elsewhere/wf.d` 必须为空），而且 boot 早已启动的情况下
  `foo` 还真被拉起来——只有 `QUERYSERVICEDSCDIR` 这条协议侧路径生效才会同时满足。
- `inst-name`：`start arg@hello` / `is-started` / `status` 全程走通，`status arg@other` 必须是
  "另一个服务"（找不到），并且被启动的进程真的收到了 `$1`（描述文件把参数写进 `seen.txt`，
  要求内容恰为 `hello`，所以"参数被静默丢掉"过不了关）。
- `parity`：与上游比 `enable`/`disable`/`@arg` 的退出码（需要 `DINIT_REF`）。
- `loader-error-no-crash`：语法错误（`type = nonsense`）、未知设置名、`restart = nonsense`、
  `@include` 指向不存在的文件——四类坏描述都必须以 1..127 退出（≥128 是被信号打死，139 即段错误）
  且不留下半份依赖链接。上游对应的是一条 `service_load_exc` 的 try/catch（`7306910a`）；
  这里没有异常，要守的就是"失败的解析干净地退出"。
- `waits-for-d-var`：`waits-for.d = $WFDIR` 必须展开后再建链接（`WFDIR=wfvar` 时落在 `wfvar/`），
  并且**不能**出现一个名叫 `$WFDIR` 的目录。上游为此单独加过一遍预加载替换（`9944d48b`，Fixes #555）。
- `enable-failed-start`：`command` 指向不存在的程序时，enable 必须非 0 退出（不能因为"命令发出去了"
  就报成功），但链接照留——enable 不回滚，它报错。v7 把目标状态跟命令回包一起带回来，正是为了这个
  判断不落在竞态窗口里。
- `service-arg-roundtrip`：`svc1@hello` 的 enable → disable → 再 enable 全程走通；中间插一条
  `disable svc1`（无参数），**不能**动 `svc1@hello` 那条——它们不是同一条依赖。
- `online-service-arg`：同一往返放在在线模式下，`is-started svc1@hello` 只有把 v7 状态回包读对了
  才会成功（客户端按回包里的 target 状态去等，不另发状态查询）；disable 之后服务必须真的不在了。

```bash
DINIT_NEW=/path/to/build bash tests/dinitctl-enable-tests.sh
meson test -C build dinitctl-enable-tests
```

脚本开头把 `HERE` 取成**绝对路径**（`cd "$(dirname "$0")" && pwd`）。这不是洁癖：`$ROOT` 会被写进
服务描述里让服务进程写文件，而服务进程的 `working_dir` 默认是**描述文件所在目录**（上游同样如此），
相对 `$ROOT` 于是指向另一个目录。meson 传的是绝对脚本路径，所以 `meson test` 一直绿；手工
`bash tests/dinitctl-enable-tests.sh` 时 `inst-name` 会稳定报"参数没被替换"——查错方向完全错。

之所以要单独立一套，是因为差分套件为了输出稳定都带 `--quiet`，而 `--quiet` 恰好会把
状态行一起关掉。曾经有一个"console 级别被判了两次"的 bug 让所有 `[  OK  ]` 消失、
只留 `[FAILED]`，全部 40 个差分用例和 1,938 项单测断言都没发现它。同理，状态行漏进主日志
（每个事件在 `-l` 文件里出现两遍）也只有 `logfile` 用例能抓到。

## `prepared-by` / `smooth-recovery` 的检查器告警

`prepared-by-check-tests.sh` 检查两条设置的语义冲突：`prepared-by` 要求"重启前重新准备"，
`smooth-recovery` 却原地重启、服务从不进入停止状态，于是准备步骤被静默跳过。上游文档写了这条交互，
加载时却什么都不说；这里让 `dinit-check` 告警（守护进程行为不变，退出码仍为 0）。5 个断言组：
两条一起 → 有告警且退出 0；只有 `prepared-by` → 无告警；只有 `smooth-recovery` → 无告警；
参考实现在同一棵树上**不告警**（证明这是刻意偏离）；守护进程照样接受并启动这组服务。

```bash
DINIT_NEW=meson-glibc DINIT_REF=<上游 src> bash tests/prepared-by-check-tests.sh
```

## 事件循环单元测试

`unit/event-loop-tests.c`（meson `event-loop-tests`，120 checks）压四类只会被"写得太自然"的代码
弄坏的事：epoll 事件标签的位宽、watcher 在回调期间被增删时的遍历安全性、watcher ID
分配器的溢出与回绕，以及 timerfd 坏掉之后的降级唤醒。

- 标签回环：`(0,0)`、`(65535,65535)`、`(65536,65536)`、`(70000,100000)`、`(524288,INT_MAX)`
  必须还原成原值，且 `(1,2)` 与 `(2,1)` 不能碰撞。
- 真实高号描述符：`setrlimit` 抬 `RLIMIT_NOFILE`、`dup2` 把管道读端挪到 70000，注册 watcher
  后必须收到事件，回调里看到的号码必须还是 70000。抬不动上限时打印 SKIP（不是假装通过），
  上面的回环用例仍然生效。fd 0 + id 0 单独一例——旧实现用"标签等于 0"当已处理的墓碑。
- 信号：两个 watcher 监听同一信号、第一个注销自己，第二个仍须收到；中间那个注销后面那个，
  后面那个不得收到；回调里新增的 watcher 本轮不得收到、下一轮必须收到；同一信号连续两轮
  各收一次。注销用的是 `SIGUSR1` 的真实投递（`raise` + signalfd），不是模拟调用。
- timer：10 ms 的 timer 在回调里注销 400 ms 的那个、新加一个 20 ms 的，断言被注销的永不触发、
  新加的按时触发、堆序仍然合法。
- ID 分配器：计数器原本是 `int` 并用 `++` 递增，越过 `INT_MAX` 就是有符号溢出的未定义行为。
  现在直接测 `dinit_event_loop_alloc_watcher_id()`：从 `0x7fffffff` 出发下一个 ID 必须是 1
  （0 永不发放）、从 `0x80000000`/`0xffffffff` 出发连续 32 次分配的 ID 全部为正、回绕后仍被占用
  的 ID 必须跳过、以及"被占用的 ID 比存活 watcher 还多"这种不一致输入必须报
  `DINIT_WATCHER_INVALID` 而不是死循环。

- timerfd 降级：加一个 40 ms 的 timer，然后 `dinit_event_loop_break_timerfds()` 关掉两个 timerfd
  （等价于 `timerfd_settime` 之后再也成功不了），单轮 `dinit_event_loop_run()` 必须仍按时触发、
  且总耗时 `< 400 ms`。未修版本靠"1 秒兜底"会在 1001 ms 才醒——对 100 ms 级的启动超时，那就是另一
  个程序的行为。
- 扩容溢出：第 22 轮把所有容器的扩容收成三个 helper，测试也按 helper 分组。
  `dinit_grow_capacity()`：初始容量、正常翻倍、`SIZE_MAX/2`（仍可翻倍）、`SIZE_MAX/2+1` 与
  `SIZE_MAX`（拒绝且不写输出参数，调用方保持原指针）、两个元素乘法溢出边界、`elem_size == 0`（不得除零）。
  `dinit_checked_add()`：小值、空和、恰好等于 `SIZE_MAX`（接受）、`SIZE_MAX + 1` 与 `1 + SIZE_MAX`
  （拒绝且**不写**输出参数）。`dinit_grow_capacity_to()`：容量已够时幂等返回原值、一次翻倍、
  连续翻倍到覆盖 `needed`、以及 `needed == SIZE_MAX` 必须**返回 false 而不是永远翻倍下去**。
  最后是端到端的两条：`dvec_resize(&v, SIZE_MAX)` 与
  `dvec_resize(&v, SIZE_MAX / 2 + 1)` 必须立刻失败、向量内容不变——旧实现是
  `while (new_cap < new_count) new_cap *= 2;`，`new_cap` 回绕到 0 后这个循环**永不返回**
  （实测 `timeout 10` 报 124）。
  全仓 32 处 `realloc` 现已全部走这三个 helper，没有第二份翻倍/Add 算术。
- `log_msg_end(NULL)`：事件循环的四处错误路径用 `log_msg_end(nullptr)` 结束"没有尾段"的消息，而
  `log_msg_end()` 原来直接 `strlen(msg)`——`timerfd_settime` 一失败就把 daemon 打死在报告错误这一步。
  用例直接 `log_msg_begin(DLOG_ERROR, ...)` + `log_msg_end(NULL)` 断言不崩；把保护改回去立刻 SIGSEGV。

每个阶段都挂 `alarm()` 看门狗：这类回归的表现是"事件永远不来"，没有看门狗就是挂住测试套件。

```bash
meson test -C build event-loop-tests
./build/event-loop-tests        # 直接跑，输出 N checks, M failures
```

## 环境构建的分配失败扫描（`env-oom-tests`）

```bash
LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/env-oom-tests [-v] [--trace] [--arm N]
```

构建路径的失败语义：**要么给出完整环境，要么明确失败**，绝不交半成品。`env_map_t` 带 `failed`
标志（`env_map_failed()`），任何一步失败都会清空列表并置位，调用方必须检查。

四个场景（只 undefine / 只 set_vars / 两者 / 两者且父环境有条目），每个都扫全部单点注入和
相邻双点注入，共 **224 个注入点**（**375 checks**）。每个注入点断言三件事：构建返回（不崩）；
要么 `failed` 且列表为空、要么 `env_list` 里每个条目都能按名查到（列表与索引不脱节）；被成功
undefine 的变量**不得出现在结果里** —— 这条按名字扫列表，不经过索引，所以"索引没了就假装变量
不存在、于是没删"这种缺陷一定会被抓住（删掉拷贝阶段的 undefine 过滤 → 28 条红）。

`probe_build_direct(arm)`（arm = 1..8）单独打 `environment_build()`（即 `build_excluding()` 那条
路，settings 环境与父 map 都走它）：父环境有 `PDIRECT`、对象里 undefine 它，断言"要么整体失败
且空、要么不含 `PDIRECT`"。这条路原来有个空块漏掉了 undefine 检查，不需要 OOM 就能泄漏；
把检查删回空块 → 5 条红。

另有一组 arm = 1..8 的 `probe_atomic()`，断言的是**原子性**：对一个已经存在的变量做
"覆盖 / undefine / import from parent"，注入后要么是新状态、要么旧值原样，两者都不允许出现
"既不是新值也没有旧值"。验证用的是 `environment_build_from_parent()` 构建出的 map（子进程
真正看到的），不是内部集合。这一组是评审点名的：`environment_set_var()` 原来先删旧值再
`strdup`，`strdup` 失败时旧值已经没了，函数却只返回 false。

同组还有 `probe_set_var()`，断言的是"说了就做到"：`environment_set_var()` /
`environment_set_var_join()` / `environment_undefine_var()` 返回 true 时，构建出的 map 里必须
查得到该变量且值正确；返回 false 时不得留下半条记录。它扫前几个分配点而不是某一条代码路径，
所以"失败仍然返回 true"这种改法一定会被抓住（实测把 `strdup` 失败那条改成 `return true`，5 条断言红）。

"相邻双点"是必需的：单点注入之后重试一定拿到可用分配器，只有连续两次 OOM 才能让空索引真正走到
lookup。为此 `tests/unit/failalloc.c` 增加了 `failalloc_arm2(a, b)`（第 a 与第 b 个分配点各失败一次），
`failalloc_arm()` 的行为不变。

## 服务记录配置的失败契约（`oom-tests` 的 `case_record_config_oom`）

```bash
LD_PRELOAD=$PWD/meson-glibc/libfailalloc.so ./meson-glibc/oom-tests
```

服务记录上的配置字段（`socket-listen`、`chain-to`、描述目录）原来是 `void` setter：
先 `free` 旧值再 `strdup`，失败既不报告也把旧值弄没了。现在三个 setter 返回 `bool` 并且
先复制后提交，`service_record_init_loading()` 也会在 `service_record_init()` 失败时不置
`is_loading`。

`case_record_config_oom()` 对每个 setter 做：设旧值 → 注入一次分配失败 → 断言"要么新值完整提交、
要么旧值原样"（包括 socket 的权限与属主、chain-to 的目标），注入撤销后重试必须成功。
变异：把 `set_chain_to()` 改回旧顺序 → 红两条。

两条顺序约束也在这里守着：加载失败时记录必须**先断链再销毁**
（`service_record_prepare_for_unload()` → `service_set_remove_service()` →
`service_record_destroy_record()`），并且会失败的配置提交要发生在建立 consumer-of 链接与
吸收占位记录**之前**。破坏任一条都会让 `oom-tests` 在依赖深度更新或 `check_graph()` 里崩。

同上但**不靠注入**的一条：`case_reload_type_change()` 让占位记录还持有管道时把描述改成
`log-type = none`，重载必须被拒绝，且生产者不得留着指向已销毁记录的消费者；改回 `pipe` 后必须
能正常加载。变异（把拒绝路径的销毁改回 `service_record_destroy()`）→ 这一步和 `absorb` 的 103 个点
一起红。

## 安装路径一致性

`install-path-tests.sh`（meson `install-path-tests`）检查**软重启路径**：`dinit` 里烧进去的两个
绝对路径（`BINDIR/dinit` 用于 soft reboot 重新 exec 自己，`SBINDIR/shutdown` 用于关机）必须与
Meson 的安装布局一致。

起因：`BINDIR`/`SBINDIR` 原先只由 `src/mconfig.h` 的默认值决定（`/usr/bin`、`/usr/sbin`），而
`meson install` 把程序装到 `<prefix>/bin`、`<prefix>/sbin`；默认前缀 `/usr/local` 下两者不一致，
soft reboot 会去 `/usr/bin/dinit` 找自己。现在路径在配置阶段由 `prefix` + `bindir`/`sbindir`
生成 `dinit-paths.h`（用 `-include` 抢在 `mconfig.h` 的 `#ifndef` 之前），`shutdown` 也显式装进
`sbindir`。

测试用 `strings` 比对二进制里的目录字符串：配置值必须在、`mconfig.h` 的默认值（在两者不同的
情况下）必须不在。`-Dprefix=/opt/dinit` 这种自定义安装也能测，`meson install --destdir` 的落点
与二进制里的路径逐字一致。

## 环境文件读取失败

`env-file-tests.sh`（meson `env-file-tests`）只做一件事：把"环境文件读到一半失败"这条分支真的
走到。普通文件要么一次读完、要么一个字节都读不到，这个分支只能靠注入——`tests/read-inject.c`
是 `LD_PRELOAD` 的 `read()` 垫片，按 `/proc/self/fd` 的目标路径匹配一个文件，读到第 N 字节后
返回 `-1/EIO`。4 个用例：

- `check-clean`：干净的环境文件，`dinit-check` 不报读错误。
- `check-read-error`：注入后 `dinit-check` 必须非 0 退出并打印 `error reading environment file`。
- `daemon-read-error`：注入后守护进程必须非 0 退出、打印 `Cannot read environment file` 与
  `Input/output error`，并且**不能**把服务启动起来（旧行为会照常启动、一句错都不报）。
- `daemon-clean`：干净文件下变量照常传到服务进程。

垫片在测试里用 `cc` 现场编译；没有编译器时整个套件 `exit 77`（SKIP）而不是假装通过。

```bash
DINIT_NEW=/path/to/build bash tests/env-file-tests.sh
meson test -C build env-file-tests
```

## dinit-monitor 差分

`monitor-tests.sh` 检查 `dinit-monitor` 的两块契约：CLI（帮助文本、错误文案、退出码）和
事件驱动下的通知命令序列。它没有自己的状态可查，所以两侧各起一份 daemon，monitor 各跑一次，
比对 **stdout+stderr 字节**、**命令实际被调用的序列**（命令把 `%n:%s` 追加进日志文件）、**退出码**。

```bash
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-glibc bash tests/monitor-tests.sh
meson test -C meson-glibc monitor-tests      # 需 -Dreference_bindir
```

20 个用例：CLI 11（`--help`/`--version`/缺服务名/缺命令/缺参数/连不上 socket…），运行时 9
（started/stopped、failed、`-i` 初始状态、`-e` 首个命令后退出、`--str-*`、`%n %s %v` 与引号剥离、
`-E` 环境 set/unset、命令非零退出的提示、连接关闭）。现场在 `tests/monitor-out/<case>/{ref,new}/`。

未知格式符（`%x`）**刻意不比**：上游那里是越界读，结果随堆内容变化，没有稳定行为可对齐。

## 系统模式 / PID 1 / 交互菜单

`pid1-tests.sh` 在 `unshare -Urpfm` 的 user+PID+mount namespace 里让两侧各自作为 PID 1 运行。
namespace init 是一个 wrapper：先把"记录型 stub" bind mount 到 `/usr/sbin/shutdown`（宿主的
`/sbin/shutdown` 指向 systemctl，不遮蔽会真的关机），再 `exec dinit`。于是"重启/关机"变成
`SHUTDOWN-CALLED: <args>` 一行，同时 stub 把参数写进 `CALL_LOG`（exec 后 stdout 可能丢，
文件记录才可靠）。宿主侧用控制 socket 和信号驱动。

```bash
DINIT_REF=<upstream>/src DINIT_NEW=$PWD/meson-glibc bash tests/pid1-tests.sh -v
```

12 个用例：`dinitctl shutdown`→`-h`、SIGINT→`-r`、SIGQUIT、SIGTERM→`-h`、boot 失败无 tty 的
`Halting.`、boot 启动失败，以及 pty 驱动的菜单：`s`→`p`、非法键→`r`、`e`（有 recovery）、
`e`（无 recovery）、`--auto-recovery`（有/无 recovery 服务）。现场在
`tests/pid1-out/<case>/{ref,new}.{out,norm,calls}`。

菜单用例由 `pid1-pty.py` 驱动：dinit 的 stdin/stdout/stderr **全部**指向同一个 pty slave
（只给 stdin 时，dinit 改 termios 与外部读 master 会竞争卡在 `tcsetattr`），ECHO 关闭以免回显污染输出。
用例结束后会 `pkill` 残留的 namespace dinit——pty 脚本只能杀掉 namespace 外层进程，里面的 PID 1
如果不清理，下一轮会往同一个 `CALL_LOG` 里追加过期行。

## 真实内核上的 PID 1（QEMU）

namespace 里那一套测不到真 `/dev/console`、真 `reboot()`/`poweroff()` 系统调用和 utmp 文件。
这一套把二进制当作**真的 PID 1** 跑进 QEMU：内核 Alpine `vmlinuz-virt`，rootfs 是自建
initramfs，`/init` 最后 `exec /bin/dinit`。

```bash
bash tests/qemu/setup-qemu.sh                 # 一次性：无 root 拉 qemu 6.2 + 内核 + busybox
bash tests/qemu-pid1-tests.sh                 # musl 静态构建（utmp 用例自动跳过）
DINIT_NEW=$PWD/meson-glibc bash tests/qemu-pid1-tests.sh   # glibc 构建，含 utmp
meson test -C meson-glibc qemu-pid1-tests     # meson 里也注册了
```

环境默认落在 `/home/user/dinit-qemu`（`QEMU_DIR` 可覆盖）。QEMU 以 `-no-reboot` 运行，
所以 guest 真的重启时 VM 会退出——"系统调用真的成功了"从外面就能看见。

`tests/qemu/build-initramfs.sh <bindir> <out.cpio> static|dynamic` 单独用也可以；
`dynamic` 会把 glibc/libstdc++ 运行时一起拷进去，用来跑上游 C++ 参考实现。

10 个用例：`boot-ok`（list/start/status/is-started）、`sigint-reboot`（SIGINT→`-r`→真 reboot）、
`sigterm-halt`（SIGTERM→`-h`→真 halt）、`menu-reboot`/`menu-poweroff`/`menu-recovery`/
`menu-restart`/`menu-invalid`（真 `/dev/console` 上的菜单，按键从串口喂进去）、
`stop-timeout`（`stop-timeout = 2` 的服务启动失败再停止）、`utmp`（`inittab-id` 服务写
`INIT_PROCESS`，停止后变 `DEAD_PROCESS`；musl 没有 utmpx，自动跳过）。

driver 里的 `dinitctl` 调用统一走 `ctl()`，输出加 `CTL: ` 前缀；比对时这部分单独排序后附在
末尾，其余输出保持原顺序——两个进程往同一个 tty 写的交错顺序不参与比对。

每个用例的全部材料都在 `tests/qemu/cases/<name>/`：`driver.sh`（scripted 服务的动作脚本）、
`boot`（覆盖 boot 定义）、`services/`（附加服务）、`input`（按键，每行 `延迟 键`）、
`timeout`、`expect-exit`（必须自己关机退出，防止"两边都没收到按键所以一致"的假绿）。
失败现场在 `tests/.qemu-work/run.*/`，`.raw` 是未归一化的串口原文。

## 两套 libc 之间的差分（musl vs glibc）

同一份用例可以拿两份**不同 libc** 的构建互相对跑，用来发现"只在某个 libc 下才暴露"的问题
（日志文件默认权限被改成 000 这个 bug 就是这么抓到的）。

```bash
# 分别构建两个版本（产物落到不同目录）
meson compile -C meson-glibc && cp meson-glibc/{dinit,dinitctl,dinit-check,dinit-monitor,shutdown} /tmp/glibc-bin/
sh scripts/build-musl.sh FEATURES="SUPPORT_CAPABILITIES=0" && cp dinit dinitctl dinit-check dinit-monitor shutdown /tmp/musl-bin/

# 比对
export DINIT_REF=/tmp/glibc-bin DINIT_NEW=/tmp/musl-bin
for s in run.sh run2.sh run3.sh run4.sh; do bash tests/$s; done
```

`DINIT_REF` 也可以指向上游 C++ 构建，因此这三方（上游 / glibc 移植 / musl 移植）可以任意两两对比。

## 上游官方集成测试

最有说服力的是上游自带的 `igr-tests`：把 runner 指向本移植的二进制即可，不需要任何改动。

```bash
cd ref/dinit-master/src/igr-tests
DINIT_BINDIR=/path/to/dinit-c23 IGR_OUTPUT_BASE=/tmp/igr-out ./igr-runner          # 全部
DINIT_BINDIR=/path/to/dinit-c23 IGR_OUTPUT_BASE=/tmp/igr-out ./igr-runner reload1  # 单个用例
```

27 个带 `sd` 子目录的用例全部通过（其余是 `check-*` 子目录，由 `run-igr.sh` 单独驱动）。`check-*` 系列对比的是 `expected.txt` 全文，因此错误文案、lint 措辞、
依赖环输出格式都在被逐字校验。

## 加载器单元测试

`unit/load-tests.c` 不经 daemon，直接在临时目录里写服务描述、用 `dirload_service_set` 加载，
再断言 `type`/`exec` 参数/依赖/各类设置字段。期望值取自上游 `src/tests/loadtests.cc`。

```bash
meson test -C meson-glibc load-tests   # 构建 + 运行；353 项断言
meson compile -C meson-glibc load-tests   # 只构建，产物 meson-glibc/load-tests
./load-tests-bin           # 退出码 0 表示全通过
```

覆盖：基本解析、`$VAR`/`${VAR}`/`${VAR:-x}`/`${VAR:+x}`/`$/` 分词/`$$`/引号/注释/`+=`/`@include`/
`env-file`、`restart`/`stop-timeout`/`term-signal`/`nice`/`rlimit-nofile`/`socket-listen`、
依赖类型映射、缺失服务。

`case_include_failure` 单独覆盖 `@include` 的三种失败形态——它们长期是"半份描述被当成完整描述"的
入口：`@include` 指向不存在的文件必须让加载**失败**（不是打一行日志继续读），`@include-opt` 对
ENOENT 静默但对"文件在、读不了"仍然失败，而可读的 include 照旧工作。变异验证：把 `open_with_dir()`
失败分支的 `report_parse_error()` 换回 `log_fmt_unknown()`，`load("incf-a") == NULL` 立刻红。
这一条同时是 daemon 启动路径的回归——`dinitctl enable` 也走同一个加载器。

### 冒烟

`./test-build.sh` 会做：全量构建 → 加载器单测 → 用户模式冒烟（start/status/stop/shutdown）。
