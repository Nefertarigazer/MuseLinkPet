# MuseLink C++17 原生核心

本目录是 MuseLink 的 C++17 原生核心模块，提供本机执行器、身份路由与信箱检索等基础能力的原生实现。它是 MuseLink 系统的核心组件之一；桌面界面、宿主集成、MCP 工具和部署脚本等由仓库其他部分组成。

代码使用 C++17 与 CMake 构建，生产模块只依赖 OpenSSL Crypto 与 SQLite（以及各平台的系统库），测试依赖 GoogleTest。

## 模块划分

| 模块 | 位置 | 职责 |
| --- | --- | --- |
| common | `include/muselink/common/`、`src/common/` | 严格 JSON 解析与规范化输出、SHA-256 / HMAC-SHA256 / Base64 / 恒定时间比较、原子文件替换、持久化移动、目录同步、私有文件权限、文件锁、UTF-8 与路径边界校验 |
| executor | `include/muselink/executor/`、`src/executor/` | 本机回环 RPC 执行器、令牌鉴权、请求队列与空闲仲裁、语义判定、受控子进程执行、事件日志 |
| identity | `include/muselink/identity/`、`src/identity/` | v3 信封解析与验签、回复签名、策略裁决、封印校验、持久投递意图、启动恢复与冲突处理 |
| mlindex | `include/muselink/mlindex/`、`src/mlindex/` | 信箱目录增量索引、SQLite WAL / FTS5 trigram 中文检索、影子重建、在线备份发布、只读查询与抽样核验 |

应用入口位于 `src/apps/`：`executor-host`（执行器宿主）、`executor-call`（执行器客户端）、`muselink-id-core`（身份路由与回复签名 CLI）、`mlindex-core`（信箱索引 CLI）。`tests/` 包含 4 个 GoogleTest 测试套件，`benchmarks/` 包含原生基准程序。

## 架构与关键机制

- **本机执行器**：宿主仅监听回环地址，默认要求令牌鉴权并使用恒定时间比较。执行器支持单实例运行、有界工作线程与队列、空闲仲裁、请求截止时间与进程截止时间、三态执行结果和事件日志。子进程执行默认禁止 shell，只接受白名单脚本；Windows 上使用 Job Object 回收进程树并限制子进程仅继承三条标准流句柄，Linux 上使用进程组回收。慢请求由独立回环接收线程隔离，锁内重新检查截止时间。执行器兼容已安装的 agent-desktop 与 uia-helper 工具链。
- **身份路由**：v3 信封使用请求、回复和封印三个独立域进行 HMAC-SHA256 域分离签名，配合严格 JSON 解析、Base64 严格解码、时效检查与策略分级裁决。路由记录保存在 SQLite 中，原文、裁决与工作副本写入私有 `.staging` 目录并记录三个 SHA-256 摘要，`seen` 与 `delivery_intents` 在同一事务提交，提交后再原子改名到工作队列。进程在提交后异常退出时，重启扫描可以安全续投；若工作已被领取则只销账，避免重复执行。旧式无签名信封、注册与授权流程按策略兼容处理，并兼容既有数据库布局与私有暂存恢复路径。
- **信箱索引**：沿用以 `index/threads.sqlite` 与 `sync.lock` 为核心的目录布局和 schema v2 字段，同时增加原生生命周期、来源属性与发版卡字段。FTS5 trigram 支持中文短词检索。缓存清单按文件路径、纳秒修改时间和大小识别变化，关联请求与线程在同一 SQLite 事务内更新。全量重建先构建影子库，目标库已存在时通过 [SQLite Online Backup API](https://www.sqlite.org/backup.html) 提交新版本，使仍打开旧 WAL 的读者可以继续查询；源目录不可访问时保留原索引。
- **基础安全约束**：严格 JSON 拒绝重复键、`NaN` / `Infinity`、非法 UTF-8、尾随数据和超限嵌套；私有文件在创建时即限制访问权限，Windows 使用仅当前用户与 SYSTEM 的 DACL；路径包含判断覆盖 NTFS 大小写与 Unicode 折叠边界。回环请求统一返回 `ok`、`ms`、`out`，客户端退出码 0、1、2、3、4 分别表示成功、业务拒绝或失败、连接失败、请求格式错误和结果未知。原生 `info` 在顶层和 `out` 同时提供 `locale`；原生 `phase` 事件继续用 `text` 向桌宠传递短语，并保留空 `job`。

## 构建与运行

依赖：

- CMake 3.16 或更高版本
- C++17 编译器（Windows MSVC / MinGW-w64，Linux GCC / Clang）
- OpenSSL Crypto 开发库
- SQLite 3.34 或更高版本，且启用 FTS5 trigram（配置阶段会实际编译运行探测）；不可用时自动通过 FetchContent 构建官方 SQLite 3.51.3 amalgamation 并校验下载哈希。离线构建可用 `-DFETCHCONTENT_SOURCE_DIR_SQLITE_SRC=PATH` 指向已校验并解压的同版源码目录
- GoogleTest（构建测试时；未找到时使用系统源码或 FetchContent 获取 1.14.0）

在仓库根目录执行：

```sh
cmake -S core -B core/build -DCMAKE_BUILD_TYPE=Release
cmake --build core/build --config Release
ctest --test-dir core/build -C Release --output-on-failure
python core/scripts/run_core_checks.py
```

`core/scripts/run_core_checks.py` 会在临时目录和备用回环端口运行原生宿主与既有宿主，在 Linux 另建 ASan/UBSan 测试目录，并输出进程内存、RPC 延迟与原生基准结果。依赖位于非默认目录时，可重复传入 `--cmake-arg=-DNAME=VALUE`；跨工具链同时构建时为每个工具链指定独立的 `--build-dir`。Windows 上可在 Visual Studio 开发者命令行使用 Ninja 构建，并把 OpenSSL、SQLite 动态库所在目录加入运行环境的 `PATH`。Windows 桌面回归依赖 `pc/mailbox/requirements.txt` 中的依赖，静态检查还使用 Git Bash、PowerShell 和 Node.js；Linux 执行根测试、身份、多语言及索引套件，Windows 执行全部 Python 套件。关闭测试与基准可传 `-DMUSELINK_BUILD_TESTS=OFF`；Linux 上可启用 `-DMUSELINK_ENABLE_ASAN=ON` 或 `-DMUSELINK_ENABLE_TSAN=ON`。

### 集成入口与兼容契约

| 入口 | 选择方式与兼容行为 |
| --- | --- |
| PC 宿主 | `pc/executor-host-run.ps1` 依次探测工具目录和 checkout 的 Release 构建；设置 `MUSELINK_EXECUTOR_ENGINE=python` 可选择既有 Python 实现 |
| VM 到 PC | 在 VM 环境设置 `PC_EXECUTOR_CALL_EXE` 指向已构建的 PC 客户端，接受 PC 绝对路径或工具目录内文件名；可执行文件不存在时使用 Python 实现。保持 argv 与 stdin 两种传输方式，以及连接失败一次自愈 |
| 身份路由 | `vm/muselink-id.sh` 对 route、sign-reply、recover 使用可执行的 `MUSELINK_ID_CORE_BIN` 或默认构建产物；设置 `MUSELINK_ID_ENGINE=python` 可选择既有实现，交互登记和授权仍由 Python 提供 |
| 信箱索引 | `mlindex-core --root PATH rebuild` 建库，`sync` 增量更新，`search QUERY` 检索，`verify --sample 5` 或 `--all` 核验；为现有桌宠信箱或 CLI 进程设置 `MUSELINK_MLINDEX_CORE_BIN` 可选择原生写入器，设为 `python` 或清除此变量可使用既有实现 |
| MCP | `python -m plugin.mcp_server --agent AGENT` 使用 stdio，基础工具面含 14 个工具，额外经验库工具随安装可用；现有注册与输入授权门禁连接相同的 PC RPC |

## 测试

CTest 包含 4 个测试套件，共 26 个 GoogleTest 用例：

- `test_json_and_crypto`：严格 JSON 规则与规范化输出、固定身份协议向量、私密原子替换、文件锁与 NTFS 路径边界
- `test_executor_and_faults`：执行器鉴权、回环协议、满队列、过期请求零副作用、5 MiB 管道洪泛、650 ms 后父子孙进程树回收、两阶段截止、语义判定与事件日志
- `test_identity_crash_recovery`：三域签名、策略裁决、注册限流、封印与记录复制检测、重放冲突、提交后崩溃恢复、元数据先于队列文件、已领取工作恢复及启动扫描
- `test_mlindex_fts5`：SQLite WAL、FTS5 trigram、中文短词检索、增量同步、影子重建故障、只读连接写入拒绝、目录迁移、180 份以上合成信件与 15 张发版卡

已实测的工具链与结果（x64 Release）：Windows MSVC 19.29、Windows MinGW-w64 GCC 16.2.0、Linux GCC 13.3、Linux Clang 18.1.3 均通过 4/4 套 CTest，合计 26 个 GoogleTest 用例；Linux ASan/UBSan 构建通过 4/4 套 CTest；Windows 与 Linux 使用静态构建的 SQLite 3.51.3 均通过 4/4 套 CTest。集成回归方面，Windows 现有 Python 套件共发现 404 项（2 项按平台跳过），Linux 共 235 项（5 项按平台跳过）；PowerShell 静态校验与 34 项 Node.js 回归通过；原生启动检测、回环协议、身份互操作、信箱互操作和 14 个 MCP 基础工具在隔离场景下通过。Windows 端还验证了既有索引升级、跨实现索引双向读取与写入器交替接管、PowerShell 启动器令牌文件权限，以及原生宿主调用桌面工具的场景。

## 基准数据

以下数据于 2026 年 12 月 1 日在同一台电脑的 Windows x64 与 Ubuntu 24.04 WSL2 上，以各自 Release 构建在独立进程中采样。对比对象为既有 Python 宿主；两版宿主均使用临时工具目录和回环备用端口，先以 `info`、`ping` 预热，再交替对每个宿主发送 1,000 次 `ping`。空闲和负载后各读取五次内存并取中位数，Windows 使用 `WorkingSetSize`，Linux 使用 `VmRSS`。测量范围为跨进程本机回环 RPC。

| 平台与宿主 | 空闲 MiB | 1,000 次后 MiB | Ping P50 µs | Ping P99 µs |
| --- | ---: | ---: | ---: | ---: |
| Windows Python 3.10 | 22.71 | 22.72 | 14,765.10 | 16,282.90 |
| Windows C++17 | 10.70 | 10.71 | 14,552.60 | 16,521.80 |
| WSL2 Python 3.12 | 22.58 | 22.58 | 288.03 | 500.19 |
| WSL2 C++17 | 8.50 | 8.53 | 154.95 | 266.86 |

Windows 原生独立宿主空闲工作集实测为 **11,218,944 字节（11.2 MB）**，同轮既有实现为 23,818,240 字节，工作集下降约 53%。空闲私有提交为 2,224,128 字节，既有实现为 14,221,312 字节。

原生工作负载实测：

| 原生工作负载 | Windows | Ubuntu 24.04 WSL2 |
| --- | ---: | ---: |
| 1,000 次本机 ping/info P50 / P99 | 14,595.8 / 16,400.1 µs | 95.37 / 231.63 µs |
| 200 份合成文件（554,680 字节）影子重建 | 80.79 ms，2,476 份/s | 44.04 ms，4,541 份/s |
| 1,000 次中文 trigram 检索 P50 / P99 | 106.20 / 223.40 µs | 67.22 / 207.34 µs |
| 10,000 次 HMAC-SHA256 验签与严格 JSON 解析 | 150,907 次/s，P50 6.20 µs | 198,428 次/s，P50 4.73 µs |

## 许可证

本仓库使用 [Apache License 2.0](../../LICENSE) 许可证。
