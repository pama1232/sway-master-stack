# sway-mstack specification

This is the normative description of `sway-mstack` behavior. It describes
what a user and a test may rely on, independently of the implementation.
Internal design is in [ARCHITECTURE_en.md](ARCHITECTURE_en.md); the test
harness is in [tests/README.md](tests/README.md).

- [Русская версия](SPEC_ru.md)
- [README](README.md)
- [Architecture](ARCHITECTURE_en.md)

Status: applies to version **2.4.0**.

The key words **MUST**, **MUST NOT**, **SHOULD**, **SHOULD NOT** and
**MAY** are used as in RFC 2119. Requirement identifiers such as
`LAYOUT-3` are stable: use them in reviews, commits and test comments.
The specification describes current behavior; a normative change requires
updating this document and the tests in the same change.

---

## 1. Scope and terminology

- **Workspace** — a Sway workspace. A workspace belongs to exactly one
  output.
- **Tiled window** — a leaf `con` that is not floating and not in the
  scratchpad. Floating containers, scratchpad windows and fullscreen
  leaves are excluded from the count below.
- **Master** — the tiled window in the first slot of the workspace.
- **Stack** — the remaining tiled windows, top to bottom.
- **Zone** — the content area occupied by the master plus the stack.
- **Layout pass** (`retile`) — a canonicalization of one workspace: marks,
  split structure and master share. It is idempotent: a canonical
  workspace needs no structural command.
- **Daemon mark** — one of the reserved marks in §2.
- **Direct move** — a move handled by the daemon in one IPC batch, without
  the native Sway `move` command. **Fallback** means the native Sway
  command is used instead.
- **Canonical layout** — the stricter layout required by direct moves:
  `n == 2` flat, or `n >= 3` with a `splitv` stack container. See §3.

The daemon has no configuration file and no public library API. Its
interfaces are the command line, the environment, the Sway IPC tree and
the local control socket.

---

## 2. Reserved marks

`MARK-1` The daemon uses exactly these per-workspace marks, where `<id>`
is the positive decimal Sway workspace id with no leading zero:

| Mark | Meaning |
| --- | --- |
| `_m<id>` | current master |
| `_s<id>` | top of the stack, used as the insertion anchor |
| `_p<id>` | remembered previous master (zoom/return memory) |

`MARK-2` Only the exact syntax is recognized. For example `_m007`,
`_m0`, `_m-1`, `_m1_note`, `_music` and `_x4` are not daemon marks and
MUST be left alone.

`MARK-3` Pre-swap tokens `_ps<id>_<nonce>_<gen>` and
`_psn<id>_<nonce>_<gen>` are internal and reserved. The daemon may add
and remove them at any time, including during window mapping. Users
MUST NOT rely on their presence.

`MARK-4` The daemon MUST NOT change marks outside its reserved namespace.
A foreign `_m`/`_s`/`_p` mark carried by a window that arrives on another
workspace is removed by that workspace's layout pass.

---

## 3. Layout invariant

Let `n` be the number of tiled windows on a workspace.

`LAYOUT-1` `n == 0`: the workspace is empty. The daemon keeps no
snapshot or pre-swap token for it and does not send layout commands.

`LAYOUT-2` `n == 1`: the window occupies the workspace and is the master
(`_m`). There is no stack and no `_s`. A singleton wrapper around the
window is tolerated; it does not affect the visible full-workspace
geometry and is cleaned up by normal structural paths when it matters.

`LAYOUT-3` `n == 2`: the workspace layout is `splith`; the master and the
stack window are direct siblings under the workspace. The master is slot
0 (`_m`), the stack window is slot 1 (`_s`). There is no stack container.

`LAYOUT-4` `n >= 3`: the workspace layout is `splith`. The master is a
direct child in slot 0 (`_m`). The stack is a single container that is a
direct child of the workspace; all remaining tiled windows are children
of that container, in top-to-bottom order. `_s` is on the first stack
child. The stack container layout MUST NOT be `splith` (a row of narrow
stripes); `splitv`, `tabbed` and `stacked` are accepted as stable stack
layouts. An idle `tabbed`/`stacked` stack is not drift; any layout pass
triggered by an event normalizes it to `splitv`.

`LAYOUT-5` A workspace is **canonical for direct moves** when `n == 2`
and both windows are direct children, or when `n >= 3` and the stack
container is a direct child with layout `splitv`. Direct moves MUST
refuse any other shape and fall back to native Sway behavior.

`LAYOUT-6` The master width is the configured share of the zone:
`P` percent, default 55, allowed range 10..90. A width within
`P ± 3` percentage points is accepted. The share is corrected when it is
outside the tolerance and after structural commands that may have changed
Sway's proportions. `n < 2` has no share.

`LAYOUT-7` A layout pass MUST preserve the master identity (`_m`) and the
stack order unless the triggering action explicitly changes them. A
healthy workspace MUST NOT receive structural commands; the watchdog may
still issue one `GET_TREE` per tick.

---

## 4. Process, command line and environment

`PROC-1` `sway-mstack [N]` starts the daemon. `N` is the master share in
percent, 10..90. Without `N` the default is 55. An invalid argument prints
usage and exits with status 1.

`PROC-2` `sway-mstack move up|down|right|left` is the internal client used
by intercepted bindings. It does not start a daemon. Any other `move`
argument prints usage and exits with status 2.

`PROC-3` The daemon reads `SWAYSOCK`, or `I3SOCK` if `SWAYSOCK` is empty.
If neither is set, or the Sway subscription fails, it exits with status 1.
If the Sway IPC connection closes, it exits.

`PROC-4` Only one daemon instance may own a session. It takes an exclusive
lock at `$XDG_RUNTIME_DIR/sms.lock`, or `/tmp/sms-<uid>.lock` when
`XDG_RUNTIME_DIR` is unavailable or too long. The lock file is opened
with `O_NOFOLLOW` and mode `0600`. A restart from `exec_always` waits up
to one second for the previous process to release the lock. If the lock
is still held, the new process exits with status 1. A symlink at the lock
path is refused (exit 1). If the lock file cannot be opened for another
reason, the daemon warns and continues without the lock (best effort).

`PROC-5` The control socket path is `$SMS_SOCKET` when set, otherwise
`$XDG_RUNTIME_DIR/sway-mstack.sock`, otherwise
`/tmp/sway-mstack-<uid>.sock`. The path MUST be absolute. The daemon
refuses a non-socket path or a socket already served by another process,
removes a stale socket, and creates the new socket with mode `0600`. A
control-socket failure is non-fatal: the layout keeps working and bind
interception is disabled.

`PROC-6` `SMS_DEBUG` (set to any value, including an empty string) enables
diagnostic logging on stderr. Logging MUST NOT change layout decisions.

`PROC-7` The daemon MUST NOT write the user's Sway configuration. All
changes are runtime IPC commands. On graceful `SIGTERM`/`SIGINT` it
restores intercepted bindings, closes the control socket and exits.

---

## 5. Window and workspace events

### 5.1 `window::new`

`NEW-1` A floating window is centered and is not part of the layout.

`NEW-2` A tiled window becomes the master. The previous master goes to
the top of the stack. The final steady state is the same whether the
daemon used its fast path, the pre-swap rule or a full layout pass. The
fast paths aim to put the new master in slot 0 before the first frame,
but that timing is best effort and is not a correctness guarantee.

`NEW-3` If a fullscreen window is active, the new tiled window is queued
instead of swapped. At most 16 windows are queued; when the queue is
full, the oldest entry is dropped. The queue is promoted after the last
tracked fullscreen window exits. A window that itself asks for fullscreen
during mapping is also queued and must not be swapped with `_m`.

`NEW-4` If a `for_window`/`assign` rule moved the new window to another
workspace before the event is processed, the daemon MUST canonicalize the
workspace where the window actually is, not the workspace remembered in
the snapshot. A stale snapshot MUST NOT pull the newcomer across outputs.

`NEW-5` A floating window that becomes tiled is treated as a new tiled
window (`NEW-2`). If fullscreen is active, `NEW-3` applies.

### 5.2 `window::close`

`CLOSE-1` Closing a floating window does not change the layout.

`CLOSE-2` When the master closes, the top of the stack becomes the new
master and receives `_m`, the master share and the focus if the dead
master had focus. If the closed master was the only tiled window, the
workspace stays focused and may remain empty.

`CLOSE-3` When a stack window closes, Sway has already reflowed the
remaining stack. A middle or bottom window needs no structural command;
the daemon updates its snapshot and, if the top died, moves `_s` to the
new top. A closed `_p` holder removes the zoom memory.

`CLOSE-4` A window that was fullscreen is removed from the fullscreen
set. After the last fullscreen window is gone, queued spawns are promoted
in queue order.

`CLOSE-5` If the closed window carries several stale `_m` marks, the
daemon SHOULD prefer the workspace whose snapshot says this window was
the master, and otherwise use the first valid `_m`. This is a best-effort
recovery; stale marks from an earlier daemon run are not authoritative.

### 5.3 `window::floating`

`FLOAT-1` A window that becomes floating is centered. The remaining
tiled windows are canonicalized; the master stays the master when it
still exists.

`FLOAT-2` A window that returns from floating to tiling is treated as a
new tiled window. During fullscreen it is queued as in `NEW-3`.

### 5.4 `window::move`

`MOVE-EVT-1` The daemon distinguishes its own move echo from a user
move. An event matching a recorded echo is ignored.

`MOVE-EVT-2` A mouse drag is recognized when the event rectangle is
stale relative to the live slot by more than 2 px in x, y, width or
height. The event center may lie outside the receiving workspace: Sway
serializes cross-output drags and direct transfers before relayout, so
the stale rectangle is the only reliable discriminator. The final DFS
leaf order is authoritative for a drag. Command moves whose event
rectangle matches the live slot use the command semantics in §6.

`MOVE-EVT-3` If the moved window carries a daemon mark, the daemon MUST
canonicalize all workspaces, because the source may have lost its master
or anchor. Otherwise it canonicalizes the workspace containing the
window.

### 5.5 `window::focus` and `workspace::focus`

`FOCUS-1` `window::focus` updates the remembered focused window. It does
not change the layout.

`FOCUS-2` `workspace::focus` updates the remembered workspace and clears
the remembered window when the workspace changes. An empty focused
workspace is still a valid focus target.

### 5.6 Workspace events

`WS-1` `workspace::init` and `workspace::rename` install or refresh the
pre-swap rule for the workspace and canonicalize it. A renamed workspace
gets a new token generation; the old rule is left harmless in Sway. If no
rule can be installed (the name is at least `WSNAME_MAX` bytes, contains
`'`, `"` or `\`, or the rule table is full), this path skips
canonicalization: such a workspace has no pre-swap token to reclaim, and
rename does not change its layout.

`WS-2` `workspace::empty` clears the workspace's pre-swap token so a
window that left with the last container cannot pull a future spawn back
across outputs. The workspace is otherwise canonicalized by the close or
move path.

`WS-3` `workspace::move` (the workspace moved to another output) does not
change names, ids, marks or rules.

`WS-4` `workspace::reload` re-applies runtime bind interception and
pre-swap rules. Tokens that survived the reload remain valid.

### 5.7 Fullscreen

`FS-1` While a workspace contains a fullscreen tiled window, the daemon
MUST NOT swap or structurally retile that workspace. It evicts snapshots
for the workspace and clears pre-swap tokens, because a swap would carry
`fullscreen_mode` to another window.

`FS-2` On fullscreen exit, the daemon canonicalizes the workspace and,
after the last fullscreen window is gone, promotes queued spawns.

`FS-3` If a new window loses fullscreen within 500 ms of entering it
because of the daemon's own spawn swap, the daemon SHOULD restore
fullscreen to that window at most once. It MUST NOT reclaim fullscreen
after a transfer the daemon itself initiated.

`FS-4` Fullscreen state is tracked for at most 16 windows. The per-
workspace tree check (`has_fs`) remains authoritative for that
workspace; the global limit only affects cross-workspace blind paths.

### 5.8 Scratchpad

`SCRATCH-1` Scratchpad windows are floating and are not part of the
layout. A master that leaves for the scratchpad is replaced by the next
window; a window that returns from the scratchpad is promoted as a new
tiled window.

---

## 6. Move semantics

All rows assume a focused tiled window and the canonical layout from
`LAYOUT-5` unless stated otherwise. If a direct path refuses the case,
the client MUST fall back to the native Sway command; the key binding
still works.

| Action | Focused window | Behavior |
| --- | --- | --- |
| `move left` | stack | Direct zoom: the window becomes master; the old master takes its exact slot with `_p`; `_s` stays on the stack top. |
| `move left` | master | Fallback native move; the master may travel to the left output. |
| `move right` | master with valid `_p` | Direct return: the `_p` holder becomes master again; `_p` is cleared; the old master returns to the stack. |
| `move right` | master without valid `_p` | Direct flip with the stack top; the old master gets `_p`; output does not change. A lone master falls back and may travel to the right output. |
| `move right` | stack with a right output | Direct transfer to that output; the destination keeps its master and puts the moved window into its stack in DFS order; focus follows the window; `_s`/`_p` are removed from the moved window and the source stack gets a new top. |
| `move right` | stack without a right output | Direct zoom (same result as `move left` on a stack window), with `_p` on the old master. |
| `move up` | master | Direct flip with the stack top; the old master gets `_p` and becomes the stack top. |
| `move down` | master | Direct flip with the stack bottom; the old master gets `_p` and becomes the stack bottom. |
| `move up` | stack top | Direct swap with the master; the window becomes master, `_p` is cleared from it, and the old master becomes the stack top. |
| `move down` | stack bottom | Direct swap with the master; the window becomes master, `_p` is cleared from it, and the old master becomes the stack bottom. |
| `move up`/`move down` | inner stack | Direct swap with the adjacent stack window; the master does not change; if the top is affected, `_s` moves to the new top. |
| any | n=1, floating, fullscreen, non-canonical | Fallback native move. |

`MOVE-1` A direct move MUST be sent as one IPC batch where possible. The
daemon MUST NOT send an additional native `move` for a case it handled
directly.

`MOVE-2` `_p` is valid only when its holder is a stack window of the same
workspace and the workspace is canonical. A stale `_p` on the master or
outside the stack MUST NOT block `move right`; the daemon ignores it and
performs the normal flip.

`MOVE-3` `_p` is created by direct zooms and direct master flips; the
previous master becomes its holder. A successful `move right` return
consumes it. Sway marks are unique, so placing `_p` on a new holder
removes it from the old one; a direct move that makes the holder master
also removes `_p` from it. It is removed when its holder closes or moves
to another workspace.

`MOVE-4` A direct move updates the daemon's snapshot without waiting for
the corresponding `window::move` event, because Sway does not emit an
event for every swap. A later event that does arrive is matched by the
echo cache or is harmless.

`MOVE-5` If the control socket is unavailable or the daemon answers
`fallback`, the client sends the native move itself. The user's key MUST
remain functional even when the daemon is stopped.

`MOVE-6` A direct cross-output `move right` MUST move focus with the
window. The destination workspace keeps its current master when the
moved window joins its stack; the incoming window MUST NOT be promoted
over it. Only an empty destination, or a drop on the destination's left
edge, makes the incoming window master.

---

## 7. Mouse drag

`DRAG-1` Dropping a window on the left edge of the master promotes it to
master. Dropping to the right of the master puts it at the top of the
stack. Dropping on a stack edge reorders the stack. Dropping on the
center of another stack window swaps the two windows.

`DRAG-2` The final order is the DFS leaf order produced by Sway. The
daemon MUST NOT apply the command-specific promotion/demotion branches to
a drag. The only cross-output adjustment is `DRAG-6`: after a left-edge
drop the previous destination master is lifted to the top of the stack,
never installed as master.

`DRAG-3` A window that arrives on a workspace with foreign `_m`/`_s`/`_p`
marks loses those marks; the destination workspace keeps its own master
and stack anchors.

`DRAG-4` Sway 1.9 and newer do not emit `window::move` when a container
is dropped on an empty workspace. The daemon MUST recover both sides:
the destination's lone window becomes master, and the source promotes its
remaining top of stack. Recovery uses the watchdog in §8 and MUST NOT
wait for the three-tick close/spawn defer when the snapshot shows that
the window is still alive elsewhere.

`DRAG-5` Dragging the master to another output leaves the source without
a master. The next layout pass on the source selects the top of the
remaining stack and repairs `_s`. A later spawn on the source MUST NOT
pull the old master back across outputs.

`DRAG-6` A cross-output drop follows the same edge rules. A drop on the
left edge makes the moved window the destination master and lifts the
previous destination master to the top of its stack. A drop on the stack
side keeps the destination master and inserts the moved window into its
stack in DFS order. Focus follows the moved window.

---

## 8. Watchdog and recovery

`WD-1` The daemon checks all workspaces after `WATCHDOG_MS` (100 ms) of
`poll()` silence. A busy event stream can delay a tick; the daemon does
not run the watchdog concurrently with event handling.

`WD-2` A healthy watchdog tick costs one `GET_TREE` for the whole tree and
zero layout commands. A byte-identical `GET_TREE` reply MAY skip JSON
parsing.

`WD-3` The watchdog detects structural drift: master not in slot 0,
master not a direct child, workspace not `splith`, wrong stack container,
`_s` not on the top, or (for `n == 1`) a lone window without `_m` when a
foreign daemon mark or a snapshot proves the daemon was managing it.

`WD-4` Drift is healed with a layout pass in native DFS order. The pass
MUST preserve the visible leaf order where the tree already has one.

`WD-5` If the window count differs from the snapshot, the drift may be a
spawn or close whose event is still in flight. The watchdog MUST defer
the heal for three consecutive ticks (about 300 ms when idle), then heal
anyway if the event was lost. When the workspace layout itself is not
`splith` while the master is still correctly in slot 0 — the shape left
by `move up/down` before its event — the heal also gets the same
three-tick defer, so the pending event is not overtaken.

`WD-6` If a window listed in the snapshot is absent from the workspace
but still present elsewhere in the tree, it was moved, not closed. The
defer MUST be skipped and the source healed in the same watchdog pass as
the destination (about one 100 ms tick).

`WD-7` A lone window without `_m` MUST NOT be adopted merely because it
is new. The watchdog requires a foreign daemon mark or an existing
snapshot; this avoids racing `window::new` on a fresh workspace.

`WD-8` A failed heal MUST drop the raw-tree cache so the next tick
retries. A successful heal MUST also drop it so the next tick sees the
result.

`WD-9` The watchdog MUST NOT fight a fullscreen window. A workspace with
`has_fs` is skipped until fullscreen exits.

`WD-10` The watchdog MUST eventually converge: no drift may remain
deferred forever. If the window count changes, the defer counter resets;
once the same drift is stable for three ticks it is healed.

---

## 9. Control socket and bind interception

`CTL-1` The control protocol is a single Unix stream connection:

| Direction | Data |
| --- | --- |
| client → daemon | `move up\n`, `move down\n`, `move right\n` or `move left\n` |
| daemon → client | `direct\n`, `fallback\n` or `error\n` |

The verb `move` is lowercase; the direction is case-insensitive. One
connection carries one request. The server waits at most 100 ms for the
request; the client waits at most 100 ms for the answer.

`CTL-2` `direct` means the daemon changed the layout and the client MUST
NOT send a native move. `fallback` means the client MUST send the native
move. `error` and any transport failure are treated as fallback.

`BIND-1` On startup and on `workspace::reload`, the daemon reads
`GET_CONFIG` and considers top-level `bindsym`/`bindcode` lines whose
command, after trimming and quote removal, is exactly `move up`,
`move down`, `move right` or `move left` (case-insensitive). `set`
variables are expanded in the key, not in the command.
`--no-warn` does not affect binding identity; other flags are preserved.

`BIND-2` Later definitions win, as in Sway. A later non-move binding for
the same key and flags cancels an earlier interception. Bindings inside
any `mode`, `bar` or other block are not touched.

`BIND-3` An intercepted binding is replaced at runtime by
`exec --no-startup-id SMS_SOCKET=<path> <self> move <dir>`. `<self>` is
`/proc/self/exe`. The user's config file is never modified. On graceful
exit the original command is restored.

`BIND-4` A binding is left native when the control socket is unavailable,
when the socket or binary path contains whitespace or shell
metacharacters, or when its runtime command does not fit. Other bindings
are still intercepted.

`BIND-5` Sway's `GET_CONFIG` does not expand included files. Bindings
that exist only in an included file are therefore not intercepted; they
keep native Sway behavior. The daemon does not read include files
separately.

`BIND-6` At most 48 effective bindings are intercepted. Additional
bindings are left native.

---

## 10. Limits and degradation

The following limits are part of the contract. Exceeding them must not
crash the daemon; it degrades to a slower or less managed path.

| Limit | Value | Effect |
| --- | --- | --- |
| Master share | 10..90%, default 55 | Outside the range the CLI is rejected. |
| Tiled windows per workspace | 64 | Extra windows are not managed; one warning. |
| Workspace name for fast paths | < 96 bytes | Longer names still get the correct layout, but snapshots and pre-swap rules are disabled for them. |
| Pre-swap rules | 32 workspaces | Beyond the limit, new workspaces use the honest path until restart. |
| Workspace snapshots | 16 (LRU) | Evicted workspaces use the honest path. |
| Tracked fullscreen windows | 16 | Beyond the limit only per-workspace `has_fs` remains. |
| Deferred spawns | 16 | Oldest entries may be dropped. |
| Echo cache | 256 moves | Overflow skips the new echo; an extra layout pass is harmless. |
| Intercepted bindings | 48 | Extra bindings stay native. |
| Pending events | 128 | Overflow drops an event with one warning; the watchdog can recover. |
| Recent spawns for fullscreen race | 8 | Older spawns lose the one-time restore. |
| Sway IPC payload | 16 MiB | Larger replies are drained and ignored. |

`LIMIT-1` Workspace names containing `'`, `"`, `\` or control bytes
cannot be used in runtime `for_window` rules. They still get the normal
layout; only pre-swap and some blind commands are disabled. Names that
Sway parses as keywords are also rejected by the empty-workspace focus
helper.

`LIMIT-2` The daemon supports Sway 1.9 and newer, including SwayFX. Sway
1.9 may omit the `floating` field in JSON; the daemon detects floating
containers by `type: "floating_con"` in that case. Sway versions that do
not emit `window::move` for a drop on an empty workspace are handled by
the watchdog path in `DRAG-4`.

`LIMIT-3` Resource figures (for example 2–3 MB RSS in a release build)
are measurements, not guarantees.

---

## 11. Non-goals

`NONGOAL-1` No compositor patch, plugin, custom Sway build or user config
file is required or supported.

`NONGOAL-2` No new key bindings are added. The daemon only rewrites the
existing top-level move bindings at runtime.

`NONGOAL-3` No manual resize protocol. The master share is chosen at
startup and enforced by layout passes.

`NONGOAL-4` Only one layout is implemented: master/stack. `tabbed` and
`stacked` stack containers are accepted as stable until a layout pass
normalizes them; they are not a second layout.

`NONGOAL-5` Floating windows and scratchpad contents are not managed
beyond centering and promotion back to tiling.

`NONGOAL-6` The daemon does not persist state across restarts. Marks and
snapshots are rebuilt from the live tree; tokens from earlier runs are
removed at startup.

`NONGOAL-7` The control socket is not a general remote-control API and
is not authenticated beyond filesystem permissions.

---

## 12. Conformance and tests

`CONF-1` The executable form of this specification is the unit suite and
the E2E suite. The current baseline is:

| Suite | Count |
| --- | --- |
| Unit checks | 1222 |
| E2E scenarios | 34 |
| E2E checks | 424 |

`CONF-2` The main traceability groups are:

| Area | Requirements | Unit | E2E |
| --- | --- | --- | --- |
| Marks and guards | `MARK-*`, `LIMIT-1` | `test_parse_daemon_mark`, `test_ws_guard`, `test_ws_focus_cmd`, `test_parse_ps_mark_strict` | `long_names` |
| Layout and proportions | `LAYOUT-*` | `test_collect`, `test_proportions`, `test_structure_drift`, `test_master_out_of_slot`, `test_retile_small` | `spawn_geometry`, `master_close`, `n2_swap`, `tabbed_stack`, `proportion_stability`, `proportion_direct` |
| Spawn and close | `NEW-*`, `CLOSE-*` | `test_spawn_build_fast`, `test_spawn_verdicts`, `test_close_fast`, `test_close_fs_flushes_promote`, `test_dead_master_ws`, `test_snap_matches_preswapped` | `master_close`, `close_fast`, `master_scratchpad`, `scratchpad_toggle`, `scratch_spawn`, `move_empty_spawn` |
| Direct moves | `MOVE-*` | `test_direct_flip_plan`, `test_master_right_plan`, `test_control_parse_move`, `test_bind_plans` | `zoom`, `left_direct`, `edge_moves`, `stack_moves`, `n2_edges`, `master_right_rotates`, `master_right_swap`, `master_right_stale_p`, `n2_swap` |
| Drag | `DRAG-*` | `test_move_event_is_drag`, `test_dfs_stack_anchor`, `test_retile_unmark_foreign`, `test_retile_cross_output_drag_left` | `drag_center`, `drag_edges`, `drag_output_spawn`, `drag_output_stack`, `drag_master_empty_output` |
| Watchdog | `WD-*` | `test_watchdog_defer`, `test_watchdog_moved_out`, `test_watchdog_cache`, `test_stack_wrapper_heal` | `watchdog_lone_master`, `move_jitter` |
| Fullscreen | `FS-*` | `test_state_queues`, `test_spawn_fs_race`, `test_close_fs_flushes_promote` | `fullscreen` |
| Multi-output | `DRAG-5`, `DRAG-6`, `MOVE-*` | `test_output_right_of`, `test_retile_cross_output_drag_left` | `multi_output`, `multi_output_single_step`, `move_empty_spawn`, `master_output_right`, `bind_left_output`, `drag_output_spawn`, `drag_output_stack` |
| Pre-swap | `NEW-2`, `WS-1`, `WS-2` | `test_ps_boot_sync`, `test_ps_rule_guard`, `test_ps_clear_all`, `test_ps_unmark_token_live`, `test_ps_claim_name_reuse`, `test_retile_presend_cancel` | `move_jitter`, `scratch_spawn`, `bind_intercept` |
| Bind interception | `CTL-*`, `BIND-*` | `test_bind_plans`, `test_bind_edges`, `test_control_paths`, `test_control_parse_move` | `bind_intercept`, `bind_left_output`, `master_right_swap` |
| IPC and limits | `LIMIT-*` | `test_ipc`, `test_ipc_resync`, `test_socket_config`, `test_posix_io`, `test_retile_batch_overflow`, `test_watchdog_cache` | `close_fast`, `long_names` |

`CONF-3` CI runs the same suites in Release and Debug (ASan/UBSan) on
Sway 1.9. A behavior change MUST keep this specification, the unit tests
and the E2E scenarios consistent. A documentation-only change MUST NOT
require a test change.
