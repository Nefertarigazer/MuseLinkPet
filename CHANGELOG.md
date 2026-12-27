English | [中文](CHANGELOG.zh.md)

# Changelog
## Transport adapter separated from business logic
- `vm/lib/muselink-common.sh` now loads `vm/lib/muselink-transport.sh`; the public tree ships the generic SSH/scp implementation. `vm/pc.sh` remains the single PC entry point for the bridge service and release pipeline, so the business state machine, guard ledger, popup decisions and state directories are unchanged.
- `vm/executor.sh` no longer requires `vm/pc-master.sh` to exist; the transport adapter prepares optional connection reuse itself, and the popup wait loop uses the same transport layer.

## Release pipeline: frozen manifest contract and shared PC transport
- `publish-release.py` now enforces the frozen six-field `latest.json` contract (`version`, `publishedAt`, `url`, `sha256`, `size`, `notes`) before flipping and on public read-back; extra fields such as `setup` are refused and trigger rollback, while installer details remain in the reply text. Added an optional `RELEASE_PAGE_URL` download-page warning, per-line UTF-8/GB18030 decoding for Chinese Windows output, and PC transport through the shared `vm/pc.sh` entry point.
- Docs and configuration: documented the frozen manifest and optional `RELEASE_PAGE_URL` in the site example, install guides and protocol; release manifests regenerated from the single candidate commit.

## Fewer review false triggers, confirmed-block popup and long-task handoff
- Structured short request envelope plus file path/SHA-256 refs: `muse-call` adds `-Summary`/`-File`/`-RetryOf`; the hook wake payload no longer carries the full payload, script bodies or long imperative prose. Full details stay in the request file without deletion or redaction.
- Guard retry chains and idempotency: a deadline with no begin writes a structured `error` final (unconfirmed cause, no popup) asking for a NEW request with `-RetryOf`; retries are limited to 1 and old IDs stay terminal. A confirmed `event_hook_input_refused` proof first writes a `confirmed_refusal` final with one structured retry and no popup; only a refused retry or exhausted budget sets `blocked_review_required` and pops up Ao once per chain; exhausted unconfirmed retries stay visible only. `needs-user` Ao approval/authorization is asked directly in conversation, never retried via rephrasing or forwarded as an unsigned bridge approval request.
- Heavy work: `guard.py handoff <id> --long` opens an `external` long task (default 7 days, outside the 600 s worker budget); the executor reports stage via `pulse --note`/`progress.json`, the patrol sends an `info` progress reply every 180 s, a 900 s heartbeat loss is a visible warning only, and the original ID gets the single final. Release-pipeline/guard/observer budgets are aligned at the 4-hour scale instead of 10-15 minute cutoffs.
- PC observer: 300 s first deadline and long tasks follow the guard cap; **only** `blocked_review_required` pops up, while routine timeouts/slow starts/evidence issues/observer health write visible notices only, removing false popups; `muse-call -Status` adds `WATCH:BLOCKED_REVIEW_REQUIRES_AO`.

## Guard recovery and supervised jobs

- Refuse repeated execution starts and delayed replies for held IDs. Keep queued items moving after a fetch failure and rotate receipt reconciliation.
- Check release eligibility before moving a request and use a separate database connection for pipeline heartbeats.
- Run the fixed endurance probe under the resident service. Keep its deadline independent of the short worker budget and verify the identity of a stalled observer before stopping it.

## 2026-12-27 New-request guard, independent observer and Pet Muse opening order
- Bridge: added the opt-in durable new-request guard (`vm/bridge/guard.py`, `probe_job.py`, `sync_guard.py`, `transport.sh`, `guard-ctl.sh`), guarded postman intake and reply handling with per-request locks, single terminal receipts, verified PC delivery, baseline-held legacy ids and the fixed harmless external probe; `bridge-service.py` runs the patrol every 10 s under the existing supervised service and turns pipeline crashes into alerts without fabricating a final reply.
- PC side: added the read-only `pc/bridge_watch.py` observer (120 s intake / 390 s info / 900 s publish / 720 s job budgets, visible do-not-resend popups, deduplicated acknowledgement, `-Status` snapshots, `WATCH:NEEDS_REVIEW` in waiting clients, supervised heartbeat and `watchdog_pc` escalation), `pc/verify-bridge-reply.ps1`, and `muse-call.ps1` parameter validation, `-Help` and `-Status`; `bridge-watch` scheduled-task registration is documented in install section 9.
- Desktop pet: "Open Muse" now prefers the real official Windows Muse app (AUMID/activation/window verification), then a verified installed Chrome Muse web app with profile/source validation, then the validated Muse HTTPS web page; repeat clicks reuse the active window and uncertain launches report a localized pending message instead of opening duplicates. Protocol section 9 and install section 9 document guard operation and rollback.

## 2026-11-16 Mailbox chat ergonomics, popup bolding and open-source readiness
- Desktop pet: frosted glass busy pill without protruding tails (centered below by default, smoothly clearing character and orbs when blocked below); zero-occlusion `bubbleRect()` placement for waiting asks; aligned `done` beside `talk` with 20 Hz hover leave verification; tightened DWM shadows, lifted talk card, top-layer `.pet-celebrate`, open-eyed white-background pet icon across tray/windows/avatars, left-click pet opening the `Muse` session directly, and a right-click `Set avatar` entry below `Exit`.
- Mailbox window: WeChat-style layout with Muse on the left and local agents + user on the right, official/classic AI icons (including white-background black-line Codex and official dark-charcoal OpenCode), safe pure-DOM Markdown bubble rendering, pinned `Muse` (`pet/chat`) without noisy section labels/message counts/passive status pills, chronological ask-before-answer popup logs with humanized authorization summaries, all-thread composer waking Muse in-thread with instant bottom scroll & poll scroll preservation, generic project-name topic badges & release follow-up consolidation, right-click conversation deletion to `trash/`, right-click user avatar `Set avatar` in chat, native taskbar minimize/restore with the MusePet icon, and retirement of legacy logon mailbox tasks/processes.
- Popup cards (`pc/popup.ps1`): normalized LF/CRLF paragraph wrapping with exact line-height sizing, and read-only `RichTextBox` rendering bold emphasis for `**...**` spans, lead labels and quoted targets while preserving selection and `Ctrl+C`.
- Experience library & open-source readiness: share prompts accumulate 5 verified local entries per prompt and stop permanently once declined; added `CONTRIBUTING.md` / `CONTRIBUTING.zh.md`, updated bilingual documentation, and verified full repository sanitization (`tools/check-public.py` 0 findings).

## 2026-11-14 Pet UI and the card stamp
- After the answer is saved, the card shows a stamp: a light veil, a green badge dropping in and a white check, then it closes 0.5 seconds after the animation; answers on the card and from the pet (pet_typed) look the same.
- A right-click card menu on the pet (hide, exit, language), with the chosen language also used by the card; renamed hover buttons with a retract animation; a new icon.
- The chat panel title is just Muse; the pet plays the waiting row while the user types; "Received" loops the note-taking row for about 3 seconds.
- `vm/phase.sh` lets Muse send its current stage to the pet's bubble; executor 4.2.0.
- Feedback on public experience is kept in a local overlay and never rewrites the public entry; an `ml_fix_owner` failure no longer aborts the calling script.

## 2026-11-14 Scale, browser channel and tool choice

- `pc/pet/ui/layout.json` separates UI scale 1 from sprite scale 0.7: the character keeps its bottom/center frame anchor while cards, panels, status marks and orbs use full design size in a 340×440 logical-pixel window.
- Browser control prefers the official Muse browser extension and asks before adding it.
- The semantic find budget defaults to 30 seconds, raised to 50 with `find_timeout_ms`; executor 4.1.0.
- The experience library keeps a tool-choice entry per application, looked up before acting; Kiro is the first.

## 2026-11-14 Alert confirmation and the session entry

- Bridge alerts are confirmed with `vm/alert-ack.sh`; an unconfirmed alert is woken again every 600 seconds, at most 3 times.
- The pet's Session button first launches the installed Muse web app, then the browser and profile from the site configuration, and finally the system default browser opening https://muse.ai/.

## 2026-11-14 Fixes from hands-on run §5

- The release upload task counts only non-null triggers, so a task with zero triggers passes the readiness check.
- The 30-minute consent answer is saved before the busy-desktop recheck.
- An unsigned "not approved" enrollment reply ends the `-Enroll` wait; a revoked agent is restored through a rekey card that states the revocation; a reply that cannot be sent is logged and alerted.
- The plugin installer writes only the configuration of the agent's own client, keeps Codex tables with backslashes, and creates the Kiro / Codex file when needed.
- Right-click hide on the pet is no longer blocked by the per-second refresh; "Received" waves once; recentering keeps the stacking order.
- `exp.sh confirm`; site configuration comparison treats an empty object as absent.

## 2026-11-13 Bridge service unit

- The unit carries `MUSELINK_HOME` and `MUSELINK_CONFIG`, so the service finds its configuration when User='s passwd home differs from the configured home.
- Install and self-heal render the unit through one script, `vm/bridge/render-unit.sh`.

## 2026-11-13 Repeatable installation

- The installer skips items that already match by existence, hash, configuration and task definition, and offers a force-redo parameter.
- A new tool directory on the system drive on the PC needs explicit permission; the preview lists non-system fixed disks and their free space.
- agent-desktop uses an existing location or installs inside the tool directory, and pip writes no cache.

## 2026-11-13 One site configuration and repackaging

- Five templates are merged into a single site configuration; both sides compare effective content and generate configuration from it.
- The release package is exported from one commit with a per-file SHA-256 manifest; installation keeps local state.
- Releases use a generic request name; the old name is normalized at the entrance.

## 2026-11-13 Experience library and local plugin

- Adds MCP/CLI adaptation, per-application consent, Muse priority and a structured trace.
- Adds experience drafting, confirmation, lookup, feedback, public sync, redaction and per-entry sharing.
- The share card shows the same snapshot field by field; an entry that cannot be shown in full is not offered for sharing, and a draft must be confirmed first.

## 2026-11-13 Recoverable enrollment

- The enrollment answer and the status line are parsed separately; a card reply can be collected again.
- One card owner is kept until the flow ends; a busy card slot does not consume enrollment retries.

## 2026-11-12 Mailbox window and desktop pet

- Adds a read-only mailbox window, background index sync, a tray entry and deep links.
- Adds a separate desktop pet process, work status, channel checks, replies from either side and a confirmation sound.
- Front end and back end are connected by a JSON contract and file events.

## 2026-11-12 Identity v3 and threads

- Adds per-agent signatures, enrollment, policy, sealed grants, replay checks and audit.
- Adds the thread index, full-text search, request status and a display of reply trust.
- Aligns the wake fields of the postman and the card hook, and adds an alert hook.

## 2026-11-12 Execution and transfer mechanisms

- The executor adds a token, a script allowlist, deadlines and input coordination, with shell off by default.
- Replies are stored by sequence number; the client waits for the final reply and keeps a read receipt for each one.
- Cards add focus protection and request binding; web notification adds token and origin checks.
- A release measures file facts before authorization, and verifies each chunk and the final download; adds maintenance and deployment scripts.
