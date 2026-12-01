# MuseLink C++17 内核实施与验收记录

工作分支为 **codex/cpp17-core**，改造起点为 **35a2333**。验收以相邻 MuseLinkPet-rebuild-docs 目录的 README-MuseLink-goal.md 中的 A 版和 02-muselink-cpp17-core-blueprint.md 第 8 章为准。每一阶段在工作区实现、编译、测试并单独提交，再开始下一阶段。可从本页和 git log 恢复工作。

## 当前交接点

| 阶段 | 文件任务 | 验收内容 | 当前记录 |
| --- | --- | --- | --- |
| 1 公共底座 | 01、03–09、28 | 严格 JSON、OpenSSL 固定向量、原子文件、私有权限、NTFS 路径 | Windows MSVC 19.29、Linux GCC 13.3 Release 均已编译。两端 CTest 均 1/1 套通过，含 5 个 GoogleTest 用例 |
| 2 执行器 | 10–19、29 | 本机单实例、空闲仲裁、受控子进程、双管道、进程树回收、双截止、三态、9 类请求 | Windows 与 Linux Release 均编译通过，CTest 均 2/2 套通过，累计 12 个 GoogleTest 用例 |
| 3 身份路由 | 20–24、30 | 三域原文认证、封印、策略、持久投递意图、启动扫描 | Windows 与 Linux Release 均编译通过，CTest 均 3/3 套通过，累计 20 个 GoogleTest 用例。Windows 跨语言验签到回信全链路通过 |
| 4 信箱检索 | 25–27、31 | SQLite WAL、FTS5 trigram、短词查询、增量、影子重建、只读连接 | Windows 与 Linux Release 均编译通过，CTest 4/4 套通过，累计 26 个 GoogleTest 用例。Windows 通过新旧索引切换测试 |
| 5 外围与基准 | 02、32–36 | 启动与回退、完整回归、14 工具 MCP 和授权门禁、新旧进程基准、Linux ASan | 待实现。常驻内存、延迟和吞吐均待测量 |

## 源码契约与实现决定

- PC 仅监听回环地址。VM 管理身份密钥和授权。执行器继续使用已安装的 agent-desktop 与 uia-helper.ps1。现有 Python、PowerShell、UI、MCP、桌宠和信箱均有现役调用者。
- 当前 Python 宿主版本为 4.2.0。它已实现 phase 并把短语写入事件的 text 字段。info 已在 out 内发布 locale。原生实现还需发布顶层 locale，保留内层字段及桌宠读取的事件格式。
- 当前 Python 路由已有每封信重投时的恢复逻辑，磁盘标记为 seen.route 的 staged: 前缀。原生实现在此基础上增加 delivery_intents 和全局启动扫描，并需兼容现有数据库。
- 当前项目的示例策略在 config/muselink.site.example.json 的 policy 节。信箱 UI 直接查询 Python 索引 schema v2，不能只按蓝图的展示列建立同名数据库。
- pc/plugin/mcp_server.py 已提供 stdio MCP 与工具枚举，pc/plugin/gate.py 负责注册、按应用授权、Muse 优先级及审计。阶段 5 需以真实 MCP 握手、工具枚举及现有门禁回归核实 A 版要求。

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

原生核沿用默认 index/threads.sqlite 和同一 sync.lock。保留现有信箱使用的 schema v2 字段，同时增加原生生命周期、来源属性与发版卡字段。缓存清单按文件路径、纳秒修改时间和大小识别变化，关联请求与线程在同一 SQLite 事务内更新。全量重建先完成影子库。目标库已存在时，通过 SQLite 在线备份提交新版本，使仍打开旧 WAL 的读者可以继续查询。

两端通过 180 份以上合成信件、15 张发版卡、中文短词检索、只读写入拒绝、目录迁移与影子重建故障测试。Windows 还验证旧 Python 生成的索引可升级，既有 Python 信箱能查询原生生成的索引，旧写入器可在回退时更新数据库，原生核可随后重新接管。

阶段 4 额外修复包括来源目录不可访问时保留原索引、使用 SQLite 事务更新仍有读者打开的 WAL 数据库，以及显式 `final` 类型错误时阻止误判终局。

## 基准数据

待阶段 5 填入本机 Windows 工作集、可用的私有字节数、Linux RSS、采样次数和新旧基线。目标文件中的历史行数、单测计数及 SSH 时延需与本轮新测数据分别注明来源。
