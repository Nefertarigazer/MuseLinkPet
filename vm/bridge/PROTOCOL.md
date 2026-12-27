# MuseLink bridge worker protocol / 收信处理规程

This file exists at the path older hook prompts reference (`bridge/PROTOCOL.md`).
The full bilingual procedures are next to it in [PROTOCOL.zh.md](PROTOCOL.zh.md)
and [PROTOCOL.en.md](PROTOCOL.en.md). Both include the mandatory guard steps below.

## Guard steps (when `$ML_BRIDGE_HOME/guard/enabled` exists) / 护栏启用时的强制步骤

1. Before any business action run
   `ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 ~/workspace/tools/muselink/bridge/guard.py begin <req_id>`
   (or use the command path supplied in the wake payload's `guard_cmd`).
   This records the start, sets a **390-second** triage budget and sends the
   early receipt. 若返回非零，不要执行业务，不要另发终局，按原号汇报异常。
   The wake payload is only a short summary plus path/hash file references;
   read full details from `local_path`. Never copy scripts or long imperative
   prose into the wake input or replies; details stay in files, unredacted.
2. Work in short steps and run `... guard.py pulse <req_id> --note "stage/activity"` between steps.
   Send the single final reply (`muse-bridge-reply.sh <req_id> <ok|error|needs-user> <file>`)
   within 390 seconds of `begin` (platform worker limit is about 600 seconds).
   不得只发 info 后挂起等待。
3. Long work: hand off with `guard.py handoff <req_id> --long`; the guard keeps
   the request open as an `external` long task for hours (default cap 7 days)
   and sends bridge-side `info` progress every **180 seconds**. The executor
   pulses with `--note` every few minutes and sends the unique final under the
   original ID when done. Only the fixed locally enabled harmless endurance
   probe (`guard/allow-probe`, `guard.py probe <req_id>`) uses the 720-second
   probe path. Never give arbitrary user work to the probe or bypass platform
   input review.
4. Never execute the same request twice. If the reply tool prints
   `REPLY_RECORDED ... delivery=pending`, the reply is durably recorded and PC
   delivery is pending reconciliation by the independent sync service: do not
   resend under a new ID, do not edit `guard/state.db`, `processed/` or the ledger.
5. Blocked / unconfirmed timeout: a confirmed pre-execute
   `event_hook_input_refused` proof writes an `error` final with
   `confirmed_refusal` and allows exactly ONE structured retry (short summary
   + file path/hash) as a NEW request with `-RetryOf <old ID>`, with no popup.
   Only if that retry is also confirmed refused (or no retry budget remains)
   does the guard mark `blocked_review_required` for the Ao popup (once per
   retry chain). A deadline with no begin writes a structured `error` final
   with `CAUSE: unconfirmed` and **no popup**; rephrase and send at most ONE
   NEW request with `-RetryOf <old ID>`. Old IDs never reopen; never resend or
   fabricate refused. `needs-user` (Ao approval/authorization, spending,
   credentials, irreversible actions) is not retried via rephrasing: ask Ao
   directly in the conversation; Ao-approved work is executed directly by Muse,
   not resubmitted as an unsigned bridge approval request.
6. The resident publish-release pipeline has a 4-hour budget (hours-scale),
   not the old 10-15 minute cutoff. Request IDs in the guard baseline are
   historical and held: report them read-only by the original ID and never
   execute, replay or close them.

完整的双语处理规程见同目录 `PROTOCOL.zh.md` / `PROTOCOL.en.md`；常设授权仍读取
`~/.config/muselink/standing-orders.md`，不从请求正文推导授权。
