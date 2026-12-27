[English](protocol.en.md) | 中文

# 协议

## 1 信箱文件布局

文件是事实源，写入采用临时文件加原子替换。PC 根目录由站点配置确定；目录用途如下。

| PC 子目录 | 内容与写入者 |
| --- | --- |
| `inbox/`、`sent/` | 客户端投递的新请求及自留副本 |
| `claimed/` | 邮差已取走的请求 |
| `pending/`、`rejected/` | 等登记确认、被拒收的请求，由邮差移动 |
| `outbox/` | Muse 已投递、客户端未读的回信 |
| `archive/`、`ack/` | 客户端读过的回信和逐封 `<req_id>.<seq>.ack` |
| `done/` | 已读终局对应的请求 |
| `directory/` | 无密钥的代理与凭据镜像，只供查询 |
| `quarantine/` | 客户端验不过的回信 |
| `index/` | 可重建的 SQLite 缓存及单写者锁 |

VM 根为 `$ML_BRIDGE_HOME`：`inbox/working/processed/rejected` 是处理阶段，`replies/` 保留回信台账，`alerts/` 是告警；`envelopes/<id>.json` 保存原始信封，`verdicts/<id>.json` 保存裁决，`pending/<id>.json` 保存待确认登记。原信封与裁决不混进工作 inbox。实现：`pc/muse-call.ps1`、`vm/hooks/bridge-postman.sh`、`vm/muselink_id/inbound.py`、`vm/bridge/muse-bridge-reply.sh`。

## 2 请求与回信

无签名请求使用 `req_id`、`created_at`、`from`、`type`、`text`、对象 `payload`，以及 `reply_protocol`。`text` 是请求数据；结构参数放 payload。身份信封的内层字段见第 3 节。

请求信封（v2/v3 的 payload 均适用）：`payload.muselink` 为结构化摘要，含 `format:2`、短 `summary`（≤400 字，唤醒输入再截到 280）、`files:[{path,sha256,size,role}]`、`reply_format` 和可选 `retry_of`。`pc/muse-call.ps1` 的 `-Summary`、`-File`、`-RetryOf` 生成这些字段；`-TextFile` 自动登记文件路径/SHA-256。完整 `text`/`payload` 保留在请求文件中供 worker 读，hook 唤醒载荷只带 `summary`/`text` 短摘要、`payload_keys`、文件路径/哈希和 `local_path`，不再复制完整 payload、脚本全文或长祈使散文；细节不丢失、不脱敏。回信采用短结构化摘要（`SUMMARY`/`FILES`/`EVIDENCE` 等），长报告与脚本放文件按路径/哈希交接。

| 类型 | 含义 |
| --- | --- |
| `ping` | 通道往返确认 |
| `message` | 传递消息 |
| `question` | 提问 |
| `task` | 请求办理任务，具体动作仍按授权判断 |
| `publish-release` | 由常驻服务交给发版流水线 |

发版 payload：`version`、`package_path`、`sha256`、`package_size`、`notes`；可选 `setup_path`、`setup_sha256`、`setup_size`、`test`。事实由执行点在目标机器测量。`pc/muse-call.ps1` 提供对应参数；流水线在 `vm/bridge/pipelines/publish-release.py`。

`latest.json` 是冻结的 6 字段契约，只允许 `version`、`publishedAt`、`url`、`sha256`、`size`、`notes`；安装程序信息只写入回信，不进入清单。流水线在翻转前和公网复核时都校验字段集合，多字段或缺字段会拒绝翻转/回滚，避免已安装客户端更新检查失败。配置 `RELEASE_PAGE_URL` 时，发版后额外检查下载页是否链接本次文件名，缺失或页面不可达只在回信/日志给 WARNING，不回滚已通过公网复核的发版。

停用名 `publish-voicebridge` 映射为 `publish-release`。PC 入口先归一再签名；VM 的 `RETIRED_TYPES` / `current_type()`、策略入口和排队请求读取处兼容旧输入。原始签名文本保持原字节，业务处理使用归一类型。新请求只发当前名称；删除兼容的条件见 [RULES E9](../RULES.zh.md#二工程规矩改这个项目的人和代理)。

回信字段：`req_id`、递增 `seq`、布尔 `final`、`status`、`replied_at`、`from:"muse"`、`reply_protocol`、`text`。`seq` 从 1 起，每封在 VM 台账独立保存。显式 final 优先；没有 final 时 `info` 为中间回信，`ok/error/needs-user` 为终局。客户端输出中间回信后继续等待终局。

v1 没有版本信封，回信名 `<req_id>.reply.json`；请求声明 reply_protocol ≥ 2 时，PC 使用 `<req_id>.<seq:03>.reply.json`。v2 引入编号与终局语义；v3 保留编号并添加身份签名。旧版读入仍兼容，登记代理不能退回无签名请求。

`muse-call` 默认等待 1800 秒，`-NoWait` 只投递，`-Check <id>` 续取。`bridge-reply-status.sh <id>` 按台账与 PC 位置报告 `FINAL_READ`、`FINAL_DELIVERED_UNREAD`、`INTERIM_ONLY`、`FINAL_MISSING_ON_PC`、`NOT_SENT` 或 `PC_PROBE_FAILED`。等待纪律见 [RULES O9](../RULES.zh.md#一操作规矩操作电脑的代理)。

## 3 身份 v3

请求外层恰有五个键：

```json
{"v":3,"req_id":"agent_20261113_120000_ab12cd","agent_id":"agent","signed":"<内层 JSON 文本>","auth":{"alg":"HMAC-SHA256","key_id":"agent#1","sig":"<base64>"}}
```

内层必填 `req_id/agent_id/ts/type/text/payload/reply_protocol`；reply_protocol 为 3，ts 为整数 epoch 秒。可选 `created_at/grant_id/thread_id/reply_to/client`；client 只含字符串 `display_name/product/model/host/session_id`，各不超过 200 字。自报信息用于显示。未知字段、重复 JSON 键和非有限数拒收；读取 UTF-8，容忍 BOM。

签名为 `base64(HMAC-SHA256(key, UTF-8(domain + signed)))`，标准 base64 带填充。密钥随机 32 字节，签名 32 字节。请求域 `muselink-req-v3\n`，回信域 `muselink-reply-v3\n`，记录封印域 `muselink-seal-v1\n`。验签使用 signed 原文，不重序列化，因而两侧无需约定 JSON 空格和键顺序。向量：`spec/test-vectors/identity.json`。

校验顺序由 `envelope.py` 与 `inbound.py` 实现：

| 顺序 | 检查 | 错误码 |
| --- | --- | --- |
| 1 | 文件体积、UTF-8 JSON 对象 | `oversize/unparsable` |
| 2 | 外层键和类型、文件名等于 req_id | `bad_outer/id_mismatch` |
| 3 | legacy、登记、签名分支 | `legacy_disabled/downgrade/unsigned` |
| 4 | 算法、key_id 前缀、严格 base64 和长度 | `bad_alg/bad_key_id/bad_encoding` |
| 5 | 登记状态、封印、当前密钥 | `unknown_agent/agent_revoked/registry_tampered/unknown_key/retired_key` |
| 6 | 常数时间比较 MAC | `bad_signature` |
| 7 | 解析内层、字段类型、内外 ID 一致 | `bad_inner/id_mismatch` |
| 8 | 新鲜度 | `stale/future` |
| 9 | seen 表按 ID 与摘要去重 | 同摘要 `duplicate`，不同摘要 `conflict` |

对已登记主体，疑似冒名的错误（`bad_alg`、`bad_key_id`、`bad_encoding`、`unknown_key`、`retired_key`、`bad_signature`、`registry_tampered`）写告警、不回信；已验证请求的内层、新鲜度或冲突错误回签名 error。duplicate 不再次投递。登记限流错误为 `enroll_rate_limited`，内部失败为 `internal`。完整错误集合在 `vm/muselink_id/__init__.py`。

登记是唯一 auth=null 的 v3 请求，内层 type 为 enroll，经用户卡确认后才发密钥。未获批准时代理没有钥匙，VM 只能发未签名回信；`muse-call -Enroll` 把本单本序号、非信封格式、终局 error 的未签名回信视为“未获批准”结束等待，该回信仍留在 quarantine，不带来任何权限。已撤销的代理再登记时出换钥卡，卡上写明已撤销；用户同意后换新钥并恢复为 active，原有凭据保持撤销。普通无版本请求按 legacy_unsigned 的 transition/reject 处理，from 若已登记则拒绝降级。

v3 回信外层为 `v/req_id/seq/agent_id/signed/auth`；内层为 `req_id/seq/agent_id/final/status/replied_at/from/reply_protocol/text`。客户端检查算法、key_id、MAC、键集合与预期 ID/序号；失败显示 UNVERIFIED、移入 quarantine，不算终局。实现：`pc/muselink-identity.ps1`。

身份存储在 `$MUSELINK_ID_HOME`（默认 `~/.config/muselink/identity/`）：`agents.json`、`grants.json` 含封印记录；`seal.key`；`state.sqlite` 保存 seen、用量、预留、吊销；`audit.jsonl` 保存结构审计。POSIX 目录 700、文件 600，账户或权限不合要求拒绝运行。PC 身份文件 `<工具目录>/identities/<agent_id>.json` 为 `{v:1,agent_id,key_id,key,enrolled_at}`，经文件传输并限制 ACL；密钥不进信箱或命令行。镜像没有密钥且不用于授权判断。

## 4 策略与授权

策略由站点配置生成，`policy.py` 校验全部键；未知键或非法取值使加载失败。类型先归一再归类。类为 conversation、task、privileged、red_line；代理档为 whitelist、ask-first、legacy。

| 类 | whitelist | ask-first | legacy |
| --- | --- | --- | --- |
| conversation | allow | allow | allow |
| task | allow | ask | allow |
| privileged | grant_or_ask | grant_or_ask | ask |
| red_line | ask | ask | ask |

表为模板策略；实际安装以已生成策略为准。红线包括 payment、delete-data、credential-change、third-party-message、network-change；加载器只接受 ask/reject，未知类型也只接受 ask/reject。裁决名为 `allow/allow_with_grant/delay/ask_user/reject`。执行点重新验证保留的原信封，不能仅凭 verdict 或请求里的 auth 标记放行。

凭据字段包括 `grant_id/agent_id/action/conditions/not_before/expires_at/max_uses/mode/auto_match/note/status/seal` 及提案、批准记录。只给 privileged 动作发凭据，条件全部为 AND；运算为 `equals/iequals/prefix/in/min/max/path_under`，缺事实不匹配，布尔不作数值。Windows path_under 按分隔符边界，只折叠 ASCII 大小写，拒绝相对路径、UNC/设备路径、上级跳转、数据流和含糊尾字符。事实来自执行点测量。

凭据通过 `muselink-id.sh grants propose` 提案并出结构化卡创建。正常 CLI 不提供直接激活通道。用量按凭据×req_id 去重；同号同动作同事实可重试，不同动作或事实报 `request_reused`。delay 先预留，执行前再确认时效、吊销和代理状态；取消释放用量，预留到期报 `reservation_expired`。JSON 状态与数据库吊销任一生效即阻止使用；吊销代理同时吊销其凭据。代码：`grants.py/flows.py/registry.py`。

询问卡只有明确允许选项放行，关闭、超时或卡片未出现不放行。迟延卡成功出现后，期限内可立即放行或取消，超时按 delay 机制放行；卡位忙、PC 不通不启动迟延放行。登记卡为“拒绝 / 先问我 / 白名单”，自报文字清控制字符、限长并标注来源。登记逐单处理，owned 卡可恢复等待；卡位忙不消耗尝试次数。可选同类免问由 grant_templates 生成结构化凭据。

默认数值与格式集中第 8 节。命令退出码：0 成功或放行，2 用法错误，10 需问用户，11 迟延，20 拒绝，30 内部错误。常设授权的具体内容读取用户私有文件，通用处理见 `vm/bridge/PROTOCOL.zh.md`。

## 5 线程

请求的 thread_id 决定归组，reply_to 指向被回复的 req_id；v3 两者在 signed 内，无签名请求在顶层。线程 ID 不合法时索引按缺省处理，客户端则拒绝发送。默认键 `<agent>/<topic>`：agent 取身份 agent_id 或旧 from，publish-* 的 topic 为 release，其余 chat；回信跟请求。

消息身份为 req_id，回信为 req_id#seq（v1 无序号记 0）。多目录副本只算一条，请求正文优先 sent。请求状态按文件计算：inbox=delivered，claimed/pending=claimed，中间回信=acked，终局= replied 或 needs_user，rejected=拒绝。done 证明终局已读，即使回信已移除；final_read 也可由 archive 终局证明。线程有待用户项则 waiting_user，否则有未终局项则进行中，其余完结。

索引只读文件、不验签；archive 回信标 read，outbox 标 unread_unverified，quarantine 标 rejected_by_client。索引不是授权依据。代码：`pc/mlindex/model.py/sources.py/indexer.py`；窗口机制见架构第 7 节。

## 6 弹窗文件协议

工具目录中的 `popup-text.txt/mode.txt/options.txt/expected-hash.txt` 是 staging 输入，mode 为 info/choice/input；`popup-expires-in.txt` 为可选相对到期秒数。stage 核对文件 SHA-256 后才准备卡片。`popup-reqid.txt` 与 `popup-pending.txt` 绑定本单 ReqId；`popup-armed.json` 给桌宠提供 `{req_id,mode,summary,at}`，与本机任务等待区分。

完成写 `popup-result.txt`、`popup-kind.txt`，最后写 `popup-done.txt`：首行时间戳、第二行 `REQ:<id>`。文本按 UTF-8；完成文本无 BOM。完成器校验 ReqId 并在互斥内“先到先得”；已有本单 done 不重写，退出 3。主等待与兜底通过 pending 原子认领互斥读取。结果输出包含 STATUS、RESULT、KIND 等行，解析按标签分界，后面的 DELIVERED 状态不是答案正文。

kind 区分 info/choice/typed/input、pet_done/pet_typed、expired、web_ai_done、任务结果等来源。通用桌宠完成不会被授权器误读为一个明确授权选项。双端展示响应见架构第 8 节。代码：`Complete-MuseWait.ps1/wait-popup.ps1/check-popup.ps1`、`vm/popup-send.sh/popup-wait.sh`。

VM inflight 标记在状态目录中，按字段解析而不 source；包含请求、时刻、模式、摘要和可选 owner。owned 卡由所有者续等，兜底不代收其答案。普通卡主路未交付时由兜底认领或报告到期。

## 7 钩子契约

每 tick 一个终止决策，每次唤醒一单或一个告警。平台适配器声明 `ML_HOOK_ADAPTER_CONTRACT=2`；有平台 runtime 时调用 silent/wake/log，否则输出 `SILENT: ...` / `WAKE: ...`。`HATCH_HOOK_DRY_RUN=1` 或 `MUSELINK_HOOK_DRY_RUN=1` 只报告，不写状态、不认领、不移动、不重拉、不清理。

| 检测器 → 平台 hook | 唤醒原因 | payload |
| --- | --- | --- |
| bridge-postman → codex-bridge-watch | codex_message | req_id、local_path、type、created_at、短摘要 summary/text（≤280）、payload_keys、files 路径/哈希、可选 retry_of/reply_format 或 parse_error；身份扩展 agent_id/auth/decision/reason/verdict_path；guard 扩展 guard_enabled/guard_cmd/bridge_home/budgets/guard_protocol。不复制完整 payload 或长正文 |
| popup-fallback → popup-wake-fallback | popup_recovered | req_id/mode/summary/kind/done_at/result |
| 同上 | popup_expired | req_id/mode/summary |
| bridge-alert-watch → bridge-alert-watch | bridge_alert | alert_id/path/text 前 600 字/written_at/more/attempt/max_attempts/ack |
| bridge-selfheal（独立部署时） | selfheal_failed | log |

邮差无信、PC 不通、拉取失败、坏名、路由失败、拒收、重复、待登记、流水线接管时静默；弹窗无标记、坏标记、宽限期、已消费、仍在等待、owned、探测失败时静默；告警首次基线、无新增、等待确认、扫描失败时静默。告警须确认：处理者向用户报告后执行载荷里的 ack 命令（`vm/alert-ack.sh <alert_id>`，`--list` 列未确认项），之后才算完成；未确认的告警每 600 秒重新唤醒，共最多 3 次，最后一次再等 600 秒仍未确认则记为完成并在钩子日志写 gave_up，告警文件不动。状态在 `$ML_STATE_DIR/bridge-alert-watch.seen` 与 `.pending.json`，两个脚本共用一把锁；`MUSELINK_ALERT_RETRY_S`、`MUSELINK_ALERT_MAX_WAKES` 可改间隔与次数。唤醒字段兼容既有平台 prompt，新字段只能追加。包装器、检测器和适配函数在 `vm/hooks/`，安装对应见安装第 5 节。

## 8 协议常量

| 项目 | 值与唯一代码出处 |
| --- | --- |
| agent_id | `^[a-z][a-z0-9-]{1,31}$`，保留名见 `muselink_id/__init__.py` |
| key_id / grant_id | `<agent_id>#<1..6 位正整数>` / `g-<12 位十六进制>`，同上 |
| req_id | `^[A-Za-z0-9][A-Za-z0-9_-]{2,95}$`，两侧完整匹配 |
| thread_id | `^[A-Za-z0-9][A-Za-z0-9_.:/-]{0,127}$`，`mlindex/model.py` |
| 信封与新鲜度默认值 | 1 MiB；最大年龄 604800 秒，未来偏移 600 秒；seen 保留 691200 秒，`policy.py` |
| 授权默认上限 | 凭据 30 天 / 20 次；登记每小时 3 次；登记及询问卡 1800 秒，模板 policy |
| 迟延窗口 | 默认 120 秒，加载器允许 10–120；预留额外保留 300 秒，`policy.py/grants.py` |
| 执行器 kind | ping/info/phase/ad/sem/uia/seq/script/shell，`executor-host.py` |
| 截图门 | 超过 400 KB 转 JPEG，质量 80 到 50，`muse-shot.ps1` |

站点字段是安装配置，协议字段和文件名是两侧共享契约；变更时同步实现、向量与契约测试。工程流程见 RULES。

## 9 新请求护栏与独立观察器

护栏启用时（存在 `$ML_BRIDGE_HOME/guard/enabled`），新请求以 `req_id` 和不可替换的请求摘要绑定到 `guard/state.db`（SQLite WAL）。启用前采集的全部请求号组成只读基线：绝不路由、领取、重跑、告警或自动关单；延迟到达的基线旧号回信也会被拒绝。每个新请求按路由 → wake/pipeline/refused/external → 终态流转，保存截止时间且只有唯一回信序号；同号第二终局或改动回信字节会被拒绝（已跟踪的终态请求再由 `muse-bridge-reply.sh` 回信时退出 4）。处理者在业务动作前执行 `guard.py begin <req_id>`，入站等待 180 秒后发出早回执 `info` 并取得 390 秒分诊预算；短活用 `guard.py pulse <req_id> --note` 续报并在 begin 后 390 秒内给唯一终局。重活必须用 `guard.py handoff <req_id> --long` 交接：护栏登记 `external` 长任务（默认上限 7 天，可运行数小时）、job 目录和 intent，回 handoff info，worker 退出后平台约 600 秒上限不再约束该工作；执行者每隔几分钟用 `guard.py pulse <req_id> --note "阶段/活动"` 心跳（或写 `progress.json` 的 `heartbeat/stage/note`），巡检每 180 秒自动回 `info` 进度（job、阶段、已运行时间、心跳年龄），完成后由执行者按原号发唯一终局。心跳失联只记录可见告警 `long_job_stale`，不杀任务、不伪造终局。固定无害探针仍走 `guard/allow-probe` + `guard.py probe <req_id>`，保留 720 秒固定预算/取消/结果文件并由巡检发终局；任意用户任务不得交给探针。

入站等待到期仍未 begin 时，护栏写入结构化 `error` 终局并设 `blocked_kind=not_started_unconfirmed`（`CAUSE: unconfirmed`，不设 `blocked_review_required`、不弹窗）；若检测到迟到的 `begin` 则分类 `late_worker`（慢启动，非审查拦截）；请求方按回信提示把脚本/长散文落文件、用短摘要结构重发新请求号并以 `-RetryOf <原号>` 关联。换说法重试最多 1 次（链路最多 2 个请求号）；原号为终局，迟到 worker 不能再 begin，避免双执行。重试用尽后不再重试：未确证只保留可见状态 `retry_exhausted_unconfirmed`；只有唯一绑定、干净且确为 execute 前 `event_hook_input_refused` 的只读证明（可经 `guard.py observe` 或 `guard/proofs/<id>.json` 投递）才写 `error` 终局并设置 `blocked_kind=confirmed_refusal`。首次确证不弹窗，回信含 `RETRYABLE: yes` 与一次结构化 `-RetryOf` 重试指引；只有该重试仍被确证拦截（或无重试额度）时才标记 `blocked_review_required` 并弹窗一次 Ao 审核。`needs-user`（需 Ao 审批/授权、花钱、改凭据、不可逆动作）不靠换说法重试，直接在对话请 Ao 拍板；Ao 已批准的事由 Muse 在对话侧直接执行，不再经未签名桥请求转述审批。

独立巡检在受监督的 `muse-bridge` 服务内每 10 秒运行一次（`guard.py tick`）并同步已记录回执；路由/摘要冲突、回执确认失败、worker 消失、截止未知、流水线崩溃或没有终局、外部 job 丢失/超期/取消、长任务心跳失联、台账冲突和送达未确认都写入 `alerts/<req_id>.txt`。告警文件只记录需要核实；未确证结果保持可见状态，绝不误报成平台审查拦截。VM 为 PC 观察器写只含元数据的 `<id>.vm` 快照（含 job_kind/note/retry/blocked_kind）；送达按既有 v3 签名校验在 PC 侧核对字节。`REPLY_RECORDED ... delivery=pending` 表示回信已进持久台账但尚未确认到达 PC，由独立回执同步重试，绝不靠重发业务请求。

PC 侧 `pc/bridge_watch.py` 除自己的 `observer/` 目录外全是只读观察。每个新请求有 300 秒首截止、收到 `info` 后 390 秒（发版请求按护栏流水线 4 小时预算、PC 侧约 4 小时 6 分）和 720 秒固定探针预算；长任务按护栏 7 天上限、900 秒心跳告警运行，不会被 600/720 秒预算截断。普通超时、慢启动、长任务心跳告警、证据问题、请求文件缺失或时钟倒退只写 `<id>.notice` 与可见状态（不弹窗）；**只有** `blocked_review_required`（平台输入审查已确证拦截、需 Ao 审核/放行）才弹出双语 `MuseLink | <req_id>` 窗口，点击确定写 `<id>.seen` 并对同一原因去重。`muse-call -Status <req_id>` 对确证拦截打印 `WATCH:BLOCKED_REVIEW_REQUIRES_AO`，其余原因打印 `WATCH:NEEDS_REVIEW ... DO_NOT_RESEND`。`daemon`/`supervise` 每 10 秒刷新 `observer/heartbeat.json`；`health` 在心跳超过 45 秒时非零退出并写 `watchdog_pc` 可见通知（不弹窗，避免常规通知打扰 Ao）。PC 与 VM 巡检都不依赖事件 worker、不依赖告警文件先生成，也不依赖告警 hook 成功。

边界：平台输入审查不能由本工程关闭或绕过；被拒输入在没有唯一绑定证据时只走可见状态与换说法重试，不误弹窗，也不承诺消除平台误拒。长任务交接让已通过审查的分诊轮次把工作交给常驻服务/Muse 对话/派单执行者，避免约 600 秒 worker 上限约束工作时长；平台输入审查仍作用于每个新唤醒。网络全断时 PC 仍能本地显示截止与可见通知、持久排队新请求；恢复后远端可见性与告警按原号补达核对，但离线期间不承诺远端即时可见。代码：`vm/bridge/guard.py/probe_job.py/sync_guard.py/transport.sh/guard-ctl.sh`、`pc/bridge_watch.py/bridge-watch.ps1/verify-bridge-reply.ps1`；安装与回退见安装第 9 节。

### 恢复与执行时限

只有首次成功的 `begin` 才允许执行业务。即使原 worker 刚发完收件回执就崩溃，第二次调用也必须停下，按原号核实外部操作。取件失败时保留该项并继续检查下一项。回执同步轮流核查各个待处理号，独立于业务执行。

只有本机显式启用的固定耐久探针走常驻服务子进程交接：通过审查的 worker 调用一次 `guard.py probe <req_id>`，回报作业号后退出。常驻服务先记启动意图，再在自己的服务进程组内启动固定子进程，不接受用户命令。720 秒总时限取代短任务时限，心跳不能续期。用 `guard.py cancel <req_id>` 取消，用 `guard.py status <req_id>` 查询。失联或迟到保留待核实。无需用户级服务管理器。

通用重活走 `guard.py handoff <req_id> --long`：护栏只登记外部长任务与 job 目录，不执行请求中的任意命令；实际工作由通过审查后的常驻服务、Muse 本人对话或派单执行者承担（默认 7 天安全上限，按小时计），执行者用 `guard.py pulse <req_id> --note` 或 `progress.json` 报心跳/阶段，护栏独立巡检每 180 秒发一封 `info` 进度回信，直到执行者按原号发唯一终局。心跳超过 900 秒只记可见告警 `long_job_stale`，不取消、不终局；7 天到期记 `long_job_overdue`。长任务不会因约 600 秒 worker 上限或 720 秒探针预算被截断。

发版流水线总时限为 4 小时（护栏预算 4 小时 5 分、常驻服务子进程超时 4 小时、PC 发版预算约 4 小时 6 分），不再用 10–15 分钟截断；普通重活按上一节 `handoff --long` 交接。每轮巡检结束后等待 10 秒。忽略处理耗时，PC 发现请求和发现到期各最多约 10 秒，本地 300 秒首截止覆盖 hook 轮询（最多 60 秒）+ VM 180 秒入站等待 + 传输延迟。休眠、负载、验签耗时、桌面未登录都会增加延迟。弹窗尝试不代表用户已确认。VM 和 PC 分别按本机时钟计时。
