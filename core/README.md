# MuseLink C++17 内核实施与验收记录

工作分支为 **codex/cpp17-core**，改造起点为 **35a2333**。验收以相邻 MuseLinkPet-rebuild-docs 目录的 README-MuseLink-goal.md 中的 A 版和 02-muselink-cpp17-core-blueprint.md 第 8 章为准。每一阶段在工作区实现、编译、测试并单独提交，再开始下一阶段。可从本页和 git log 恢复工作。

## 分阶段验收

| 阶段 | 文件任务 | 验收内容 | 当前记录 |
| --- | --- | --- | --- |
| 1 公共底座 | 01、03–09、28 | 严格 JSON、OpenSSL 固定向量、原子文件、私有权限、NTFS 路径 | Windows MSVC 19.29、Linux GCC 13.3 Release 均已编译。两端 CTest 均 1/1 套通过，含 5 个 GoogleTest 用例 |
| 2 执行器 | 10–19、29 | 本机单实例、空闲仲裁、受控子进程、双管道、进程树回收、双截止、三态、9 类请求 | Windows 与 Linux Release 均编译通过，CTest 均 2/2 套通过，累计 12 个 GoogleTest 用例 |
| 3 身份路由 | 20–24、30 | 三域原文认证、封印、策略、持久投递意图、启动扫描 | Windows 与 Linux Release 均编译通过，CTest 均 3/3 套通过，累计 20 个 GoogleTest 用例。Windows 跨语言验签到回信全链路通过 |
| 4 信箱检索 | 25–27、31 | SQLite WAL、FTS5 trigram、短词查询、增量、影子重建、只读连接 | Windows 与 Linux Release 均编译通过，CTest 4/4 套通过，累计 26 个 GoogleTest 用例。Windows 通过新旧索引切换测试 |
| 5 外围与基准 | 02、32–36 | 启动与回退、完整回归、14 工具 MCP 和授权门禁、新旧进程基准、Linux ASan | Windows MSVC 与 Linux GCC 的一键验收均通过，已回填 Windows 常驻内存实测值 |

## 源码契约与实现决定

- PC 仅监听回环地址。VM 管理身份密钥和授权。执行器继续使用已安装的 agent-desktop 与 uia-helper.ps1。现有 Python、PowerShell、UI、MCP、桌宠和信箱均有现役调用者。
- 当前 Python 宿主版本为 4.2.0。它已实现 phase 并把短语写入事件的 text 字段。info 已在 out 内发布 locale。原生实现还需发布顶层 locale，保留内层字段及桌宠读取的事件格式。
- 当前 Python 路由已有每封信重投时的恢复逻辑，磁盘标记为 seen.route 的 staged: 前缀。原生实现在此基础上增加 delivery_intents 和全局启动扫描，并需兼容现有数据库。
- 当前项目的示例策略在 config/muselink.site.example.json 的 policy 节。信箱 UI 直接查询 Python 索引 schema v2，不能只按蓝图的展示列建立同名数据库。
- pc/plugin/mcp_server.py 已提供 stdio MCP 与工具枚举，pc/plugin/gate.py 负责注册、按应用授权、Muse 优先级及审计。阶段 5 通过真实 MCP 握手、工具枚举及现有门禁回归核实 A 版要求。

## 阶段 1 运行记录

Windows 使用本机 VS 2019 x64 的 MSVC、Ninja，以及 Anaconda Library 目录的 OpenSSL、SQLite3、GoogleTest。Visual Studio 的 MSBuild 在查询 VCTargetsPath 时异常，已改用同一编译器的 Ninja 生成器。SQLite 探测实际建了内存中的 FTS5 trigram 表。Windows 最近一次在私有文件和文件锁用例加入后运行 CTest，1/1 套通过。

Ubuntu 24.04 运行在 WSL2。系统已有 GCC 和 GoogleTest，缺少 OpenSSL、SQLite 的开发头文件。已将发行版开发包校验 SHA-256 并解包到 /tmp/mlcore-deps，链接现有系统运行库。Linux 构建目录为 /tmp/mlcore-build，Windows 构建目录为 core/build。

阶段 1 额外修复与验证包括非法原始 UTF-8 拒绝、按码点截断、私有临时文件创建时即限制访问、相同文件锁的互斥检验。后续编译失败或测试中断应从本页最后一项已通过的门槛继续。

## 阶段 2 运行记录

执行器测试使用临时目录、临时回环端口和自带子进程测试程序。两端通过 5 MiB 管道洪泛、650 ms 后父子孙进程树回收、过期请求零副作用、满队列、鉴权、请求响应和语义判定用例。Linux 首轮发现输入锁等待向下取整会过早返回 busy，改用向上取整后的单调时钟截止后复测通过。持久 Linux 构建目录为 `/root/.cache/muselink-core/build`，开发头文件在同父目录的 `deps`。

阶段 2 额外加固包括 Windows 子进程只继承三条标准流句柄、严格限制 Job Object 逃逸、回环接收线程隔离慢请求、锁内重新检查截止、拒绝非白名单及链接脚本，批次在投递结果未知时停止自动尝试备用动作。

## 阶段 3 运行记录

继续使用 Python 路由的 inbound.lock、seen 表和私有 .route 暂存名。原生路由将原文、裁决及工作副本写入 .staging，记录三个 SHA-256 摘要，并在同一 SQLite 事务内提交 seen 和 delivery_intents。进程只在提交后将私有工作文件原子改名到工作队列。旧脚本可沿其 .route 恢复路径接手，原生启动扫描也能接手续投旧版暂存。若私有改名源已被消费，恢复仅销账，避免已领取工作被再次执行。

两端通过独立进程在 COMMIT 后直接退出、重启续投、元数据先于队列文件及已领取后恢复测试。Windows 实际运行 Python 注册与签名、C++ 路由与签署回信、Python 验证回复收件人及签名。

阶段 3 额外修复包括保留已投递裁决、隔离损坏的待投递项、拒绝 Unicode 空白包围已注册用户名的旧信封，并保存启动扫描补投后尚待邮差发出的唤醒结果。

## 阶段 4 运行记录

原生核沿用默认 index/threads.sqlite 和同一 sync.lock。保留现有信箱使用的 schema v2 字段，同时增加原生生命周期、来源属性与发版卡字段。缓存清单按文件路径、纳秒修改时间和大小识别变化，关联请求与线程在同一 SQLite 事务内更新。全量重建先完成影子库。目标库已存在时，通过 SQLite 在线备份提交新版本，使仍打开旧 WAL 的读者可以继续查询。[SQLite Online Backup API](https://www.sqlite.org/backup.html)

两端通过 180 份以上合成信件、15 张发版卡、中文短词检索、只读写入拒绝、目录迁移与影子重建故障测试。Windows 还验证旧 Python 生成的索引可升级，既有 Python 信箱能查询原生生成的索引，旧写入器可在回退时更新数据库，原生核可随后重新接管。

阶段 4 额外修复包括来源目录不可访问时保留原索引、使用 SQLite 事务更新仍有读者打开的 WAL 数据库，以及显式 `final` 类型错误时阻止误判终局。

## 基准数据

2026 年 12 月 1 日在同一台电脑的 Windows x64 与 Ubuntu 24.04 WSL2 上，用各自 Release 构建与旧 Python 宿主在独立进程中采样。两版宿主均使用临时工具目录和回环备用端口。先用 info、ping 预热，交替对每个宿主发送 1,000 次 ping。空闲和负载后各读取五次内存并取中位数。Windows 使用 WorkingSetSize，Linux 使用 VmRSS。

| 平台与宿主 | 空闲 MiB | 1,000 次后 MiB | Ping P50 µs | Ping P99 µs |
| --- | ---: | ---: | ---: | ---: |
| Windows Python 3.10 | 22.71 | 22.72 | 14,765.10 | 16,282.90 |
| Windows C++17 | 10.70 | 10.71 | 14,552.60 | 16,521.80 |
| WSL2 Python 3.12 | 22.58 | 22.58 | 288.03 | 500.19 |
| WSL2 C++17 | 8.50 | 8.53 | 154.95 | 266.86 |

简历回填使用 Windows 原生独立宿主空闲工作集 **11,218,944 字节（11.2 MB）**。同轮旧版是 23,818,240 字节，工作集下降约 53%。旧版空闲私有提交为 14,221,312 字节，原生空闲私有提交为 2,224,128 字节。Windows 原始样本位于 `core/build/core-checks-windows-sample.json`，WSL2 原始样本位于 `core/build/core-checks-linux.json`。历史 SSH ControlMaster 数字来自目标文件，本轮测量范围是本机回环 RPC。

| 原生工作负载 | Windows | Ubuntu 24.04 WSL2 |
| --- | ---: | ---: |
| 1,000 次本机 ping/info P50 / P99 | 14,595.8 / 16,400.1 µs | 95.37 / 231.63 µs |
| 200 份合成文件（554,680 字节）影子重建 | 80.79 ms，2,476 份/s | 44.04 ms，4,541 份/s |
| 1,000 次中文 trigram 检索 P50 / P99 | 106.20 / 223.40 µs | 67.22 / 207.34 µs |
| 10,000 次 HMAC-SHA256 验签与严格 JSON 解析 | 150,907 次/s，P50 6.20 µs | 198,428 次/s，P50 4.73 µs |

## 阶段 5 运行记录

Windows MSVC 19.29、Windows MinGW-w64 GCC 16.2.0、Linux GCC 13.3 和 Linux Clang 18.1.3 的 x64 Release 构建各通过 4/4 套 CTest，共 26 个 GoogleTest 用例。Windows 现有 Python 套件共发现 404 项，其中 2 项按平台跳过。PowerShell 静态校验与 34 项 Node.js 回归通过。Linux ASan/UBSan 通过 4/4 套 CTest。Windows 和 Linux 均用已校验的 SQLite 3.51.3 源码强制静态构建，各通过 4/4 套 CTest。Windows 验证时连接下载站点超时，改用本地源包完成构建。Linux 现有 Python 套件共发现 235 项，其中 5 项按平台跳过。原生端启动检测、回环协议、身份互操作、信箱互操作和 14 个 MCP 基础工具已完成隔离场景验收。

Windows 沙箱验证了 PowerShell 启动器优先原生和缺少可执行文件时的 Python 回退，同时核对了令牌文件只授予当前用户和 SYSTEM 的访问权。原生宿主还成功启动已安装的 agent-desktop 查询版本，并通过只读 locate 请求调用现有 UIA 助手和清理临时文件。两份外部简历的 MuseLink 词条和改造目标均已回填，Word 渲染对比确认两份文档仍各两页。Windows 工作区中的一键验收结果位于 `core/build/core-checks-results.json`，独立的代表样本见上方基准数据。

阶段 5 额外修复包括 Linux MCP 状态文件锁、旧 PowerShell 宿主中的流式 SHA-256 校验、弹窗文件原子覆盖及其探针读入竞态、VM 选项缺少参数时退出，以及 Python 索引器重建时保持 WAL 读者的旧快照。静态回退固定至修复 WAL 重置问题的 SQLite 版本，并校验下载包哈希。[SQLite 3.51.3 发布说明](https://sqlite.org/releaselog/3_51_3.html)

## 构建与运行

使用 CMake 3.16 或以上、C++17 编译器及 OpenSSL Crypto 开发库。构建会实际探测系统 SQLite 的 trigram 分词器。没有可用版本时会构建官方 SQLite 3.51.3 源码。离线构建可用 `-DFETCHCONTENT_SOURCE_DIR_SQLITE_SRC=PATH` 指向已校验并解压的同版 amalgamation。测试依赖 GoogleTest。

```sh
cmake -S core -B core/build -DCMAKE_BUILD_TYPE=Release
cmake --build core/build --config Release
ctest --test-dir core/build -C Release --output-on-failure
python core/scripts/run_core_checks.py
```

脚本在临时目录和备用回环端口运行两版宿主，在 Linux 另建 ASan/UBSan 测试目录。依赖在非默认目录时，可重复传入 `--cmake-arg=-DNAME=VALUE`。跨工具链同时构建时为每个工具链指定独立的 `--build-dir`。Windows 可在 Visual Studio 开发者命令行使用 Ninja，并把 OpenSSL、SQLite 动态库加入运行环境的 PATH。Windows 的现有桌面回归需要 `pc/mailbox/requirements.txt` 中的依赖，静态检查还使用 Git Bash、PowerShell 和 Node.js。Linux 执行根测试、身份、多语言及索引套件，Windows 执行全部 Python 套件。

| 入口 | 激活方式与兼容契约 |
| --- | --- |
| PC 宿主 | `pc/executor-host-run.ps1` 依次探测工具目录和 checkout 的 Release 构建。设置 `MUSELINK_EXECUTOR_ENGINE=python` 可选择旧版 |
| VM 到 PC | 在 VM 环境设置 `PC_EXECUTOR_CALL_EXE` 指向已构建的 PC 客户端。可接受 PC 绝对路径或工具目录内文件名。可执行文件不存在时走 Python。保持 argv 与 stdin 两种传输，以及连接失败一次自愈 |
| 身份路由 | `vm/muselink-id.sh` 对 route、sign-reply、recover 使用可执行的 `MUSELINK_ID_CORE_BIN` 或默认构建产物。设置 `MUSELINK_ID_ENGINE=python` 可回退，交互登记和授权继续由 Python 提供 |
| 信箱索引 | `mlindex-core --root PATH rebuild` 建库，`sync` 增量，`search QUERY` 检索，`verify --sample 5` 核验。为现有桌宠信箱或 CLI 的进程设置 `MUSELINK_MLINDEX_CORE_BIN` 可选原生写入器，设为 `python` 或清除此变量可回退 |
| MCP | `python -m plugin.mcp_server --agent AGENT` 仍使用 stdio。完整基础工具面含 14 个工具，额外经验库工具随安装可用。现有注册与输入授权门禁连接相同的 PC RPC |

所有回环请求仍返回 `ok`、`ms` 和 `out`。客户端退出码 0、1、2、3、4 分别对应成功、业务拒绝或失败、连接失败、请求格式错误以及结果未知。原生 `info` 在顶层和 `out` 同时提供 locale。原生 `phase` 事件继续用 `text` 给桌宠传递短语，保留空 `job` 以免影响本地代理优先级。
