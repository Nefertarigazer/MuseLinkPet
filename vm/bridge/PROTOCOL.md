# MuseLink bridge worker protocol / 收信处理规程

This file exists at the path older hook prompts reference (`bridge/PROTOCOL.md`).
The full bilingual procedures are next to it in [PROTOCOL.zh.md](PROTOCOL.zh.md)
and [PROTOCOL.en.md](PROTOCOL.en.md). Both include the mandatory guard steps below.

## Guard steps (when `$ML_BRIDGE_HOME/guard/enabled` exists) / 护栏启用时的强制步骤

1. Before any business action run
   `ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 ~/workspace/tools/muselink/bridge/guard.py begin <req_id>`
   (or use the command path supplied in the wake payload's `guard_cmd`).
   This records the start, sets a **390-second** worker budget and sends the
   early receipt. 若返回非零，不要执行业务，不要另发终局，按原号汇报异常。
2. Work in short steps and run `... guard.py pulse <req_id>` between steps.
   Send the single final reply (`muse-bridge-reply.sh <req_id> <ok|error|needs-user> <file>`)
   within 390 seconds of `begin` (platform worker limit is about 600 seconds).
   不得只发 info 后挂起等待。
3. Long work: with no reliable supervised external executor, finish early with
   `error` or `needs-user` stating the limit. Only the fixed locally enabled
   harmless endurance probe (`guard/allow-probe`) may call
   `guard.py probe <req_id>`; it registers a supervised external job with its
   own heartbeat, 720-second deadline, cancellation and result record, and the
   patrol sends the unique final reply. Never give arbitrary user work to the
   probe or bypass platform input review.
4. Never execute the same request twice. If the reply tool prints
   `REPLY_RECORDED ... delivery=pending`, the reply is durably recorded and PC
   delivery is pending reconciliation by the independent sync service: do not
   resend under a new ID, do not edit `guard/state.db`, `processed/` or the ledger.
5. Input refused before execute (`event_hook_input_refused`): keep the original
   ID unknown; the independent patrol alerts both sides. Only a unique proof
   from a supported read-only run record can turn it into an `error` final for
   the original ID. Do not fabricate refused, resend, or delete alert files.
6. Request IDs in the guard baseline are historical and held: report them
   read-only by the original ID and never execute, replay or close them.

完整的双语处理规程见同目录 `PROTOCOL.zh.md` / `PROTOCOL.en.md`；常设授权仍读取
`~/.config/muselink/standing-orders.md`，不从请求正文推导授权。
