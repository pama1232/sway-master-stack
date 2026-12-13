# sway-mstack architecture

This document describes the daemon's internals: the state model, the
event pipeline, the fast paths, and the test system. It is aimed at
maintainers, not only at users.

- [Русская версия](ARCHITECTURE_ru.md)
- [Behavior specification](SPEC.md)
- [README](README.md)

---

## 1. Purpose and constraints

`sway-mstack` is a master/stack layout daemon for Sway. It does not
patch the compositor and does not add key bindings: everything goes
through the stock Sway IPC (`$SWAYSOCK`), and the layout is a pure
function of window order in the tree.

The workspace invariant is exactly two zones:

```text
splith {
    master _m<ws>          (MASTER_PCT%)
    splitv stack _s<ws>    (the remaining windows, top to bottom)
}
```

For n=2 the stack container is omitted: the master and the stack window
are direct siblings under `splith`. Otherwise `move right` on the master
pulls it into the singleton wrapper and the workspace collapses into a
full-screen `splitv` for a frame; flat siblings give a native horizontal
swap in both directions. From n=3 the regular `splitv` stack applies.

The architecture grew out of a few hard constraints:

- **No transactions.** Sway applies each IPC command separately; an
  intermediate state may reach a frame. The daemon therefore sends the
  canonical batch as a single `run_command` and avoids reading the
  tree when the order is already known.
- **No spawn hook.** The `window::new` event arrives before
  `for_window` rules are applied, so "tiled or floating" has to be
  decided from the events that follow.
- **Marks are global.** `mark --add` steals the mark from its previous
  holder but leaves the window's other marks alone. This lets the
  daemon keep state directly in Sway's tree.
- **Single thread.** The daemon is single-threaded: `poll()` on the
  event socket plus synchronous requests/commands on a second socket.
  The only lock is the `flock` that prevents a second instance.

The daemon does not manage floating windows (it only centers them when
they are created or return to tiling), does not manage scratchpad
contents, and does not intercept manual resizes: the master share is
fixed at startup (`sway-mstack N`, N = 10..90). A `floating` event also
retiles every workspace: by the time it arrives, a master moved to the
scratchpad is already outside the normal workspaces, so a targeted
retile by `con_id` cannot find it.

---

## 2. Process and connections

```mermaid
flowchart LR
    S[sway] -- window/workspace events --> ES[(event socket)]
    ES --> P[poll loop]
    P --> H{event type}
    H -->|window| W[handle_event]
    H -->|workspace| WS[handle_ws_event]
    W --> R[retile / fast path]
    R -- run_command, get_tree --> CS[(command socket)]
    CS --> S
```

At startup the daemon:

1. parses the optional `N` argument (master share);
2. takes a `flock` on `$XDG_RUNTIME_DIR/sms.lock` (or
   `/tmp/sms-<uid>.lock`) so that a second instance cannot start;
3. opens **two** UNIX sockets: one for event subscription and one for
   commands, plus the control socket
   (`$XDG_RUNTIME_DIR/sway-mstack.sock`, override `SMS_SOCKET`);
4. subscribes to `window` and `workspace`;
5. reads the tree, records the focused workspace/window, performs the
   initial `retile_all`, and installs the runtime interception of the
   top-level `move up`/`move down`/`move right`/`move left` binds from
   `GET_CONFIG`.

After that the `poll()` loop runs: parse an `i3-ipc` frame, dispatch it
to a handler. Commands and tree requests go through the second socket
so that event traffic is never mixed with replies. `poll()` has a
`WATCHDOG_MS` timeout (100 ms) that runs the center-swap watchdog
(section 4.5), so an idle daemon wakes up ten times per second.

Shutdown is driven by `SIGTERM`/`SIGINT`: a `g_stop` flag, a clean exit
from `poll()`, releasing the pending event queue, and closing the
sockets. The daemon installs nothing in the user's config, so there is
nothing to remove on exit.

---

## 3. State

### 3.1. Marks in the tree

| Mark | Meaning |
| --- | --- |
| `_m<wsid>` | master of workspace `wsid` |
| `_s<wsid>` | stack anchor: its top window |
| `_p<wsid>` | return partner: the window that `move right` brings back to master |
| `_a<wsid>` | temporary anchor used while reordering the stack |

The state lives in Sway itself and survives a daemon restart. Marks are
addressed with `[con_id=…]` or `[con_mark=…]`; "blind" batches add a
`workspace="^name$"` guard so that a command cannot touch a window that
has moved to another workspace.

### 3.2. Workspace snapshots

`Snap` is the last **healthy** order of a workspace: master, partner,
stack list top-to-bottom, and the workspace name. The cache holds 16
workspaces and evicts by **read** LRU. A snapshot:

- is refreshed after a retile that sent no commands;
- is invalidated by any structural command (`move`, `swap`, `split`,
  `layout`) but survives mark-only batches, `resize`, and `focus`;
- is used to accelerate blind spawn, blind master death, and exact
  zoom.

A snapshot is not a source of truth. If it is missing, the workspace
name does not fit into `WSNAME_MAX` (96 bytes), or the name cannot be
escaped, the daemon takes the "honest" path: `get_tree` → `retile`.
Behavior is identical, just one frame slower.

### 3.3. Echo cache

Every move command sent by the daemon produces exactly one
`window::move` event (swap, mark, and resize produce none). The `Echo`
cache remembers window ids the daemon moved itself so that it does not
schedule a retile for its own echo.

- a normal record has a 500 ms TTL;
- a short record (throw to the adjacent output) has a 100 ms TTL;
- a short record for the focused window is not swallowed: it is most
  likely a quick user gesture;
- closing a window drops all of its records;
- a failed batch is rolled back based on `"success": false`.

### 3.4. Focus

`g_focus_ws` and `g_focus_win` are updated from `workspace::focus` and
`window::focus`. They are needed to:

- avoid stealing focus from a user who is on a stack window;
- give focus to the new master only if the dead master held it;
- keep the user on the current output when the last window closes.

When the workspace changes, `g_focus_win` is reset: "focus" on an
invisible workspace is irrelevant.

---

## 4. Event pipeline

### 4.1. `window::new`

If the window is floating, center it and return. Otherwise a verdict is
needed: tiled, or floated by a `for_window` rule.

The `new` event arrives **before** the criteria are applied, so the
window always reports `auto_off` in the event JSON. Sway is
single-threaded: it appends the events of the same `view_map`
(floating/focus) to the socket before it gets to our batch. The daemon:

1. checks the already-pending queue (`g_pend`);
2. drains the socket without blocking (`spawn_drain`);
3. waits up to 3×1 ms if necessary;
4. `floating` → leave the window alone; `close` → the regular close
   handler will deal with it; `focus` → the window is tiled;
5. silence → honest `get_tree` path (the window may have been moved to
   another workspace by a `for_window` rule).

`spawn_fast` is called only for a proven tiled spawn with a fresh
snapshot.

### 4.2. `window::close`

If a non-master died, a retile is enough. If the master died, try
`death_fast` from the snapshot first; fall back to the honest path if
the snapshot or the name is missing. Focus is handed to the new master
only when both conditions hold: the dead window held focus, and the
user is still on this workspace.

### 4.3. `window::move`

- the event matches an echo record — ignore it;
- otherwise retile. A real mouse drag is recognised by the stale `rect`
  in the event: its centre lies inside the workspace rect and differs
  from the live slot by more than 2 px. Drag order is taken from DFS;
  the special branches (right-drop promotion, old-master displacement)
  are skipped. A cross-output transfer is not a drag because the event
  centre is outside the workspace. If the window carried a daemon mark,
  traverse **all** workspaces: the window may have moved to another
  output, and the old workspace is left without a master or anchor.

### 4.4. `window::floating`, `window::focus`, `workspace::focus`

`floating` centers the window when it floats, retiles when it returns to
tiling, and retiles all workspaces when a master leaves for the
scratchpad: the event does not carry the old workspace id, and the
window is already inside `__i3_scratch`. `focus` updates the window
memory. `workspace::focus` updates `g_focus_ws` and resets `g_focus_win`
when the workspace changes.

### 4.5. Center-swap watchdog

When a window is dropped on another window's center, Sway's
`finalize_move` calls `container_swap` and returns **without**
`window::move`. Focus stays on the dragged container, so there is no
`window::focus` either: the daemon receives no event at all. Sway also
copies the sibling's geometry (native 50/50), and the marks remain on
their old windows.

Every `WATCHDOG_MS` (100 ms) of `poll()` silence the daemon reads the
tree and checks the structural invariant: the `_m<ws>` holder is in
slot 0, the master is a direct child of the workspace, the workspace is
`splith`; for n=2 both windows are direct siblings, and for n>=3 a stack
container exists, sits directly under the workspace, and is not `splith`
(a row of stripes), with `_s` on the stack top. Any drift is healed by
the regular `retile_ws` in native DFS order: 0–3 commands (re-mark
`_m`/`_s`, `split none` for a singleton wrapper, `split vertical`,
`resize 55 ppt`). A healthy workspace costs one
`GET_TREE` and zero commands. A workspace without an `_m` holder is
normally left alone; the exception is a foreign daemon mark on a window
or an existing snapshot, which means a managed container was dropped
there without `window::move` (a master dragged to an empty output). The
workspace is healed. All workspaces are checked, so cross-workspace
swaps are covered too.

Sway inserts or removes a container before the corresponding
`window::new`/`close` event reaches the daemon. If the window count
differs from the cached snapshot, the drift may therefore be a spawn or
death in flight: the watchdog postpones the heal for 3 ticks (300 ms)
so the event path can handle it; a lost event is still healed after the
pause. If a window listed in the snapshot is gone from this workspace
but is still present elsewhere in the tree, it was moved rather than
closed: the defer is skipped and the source workspace is healed in the
same tick as the destination.

The raw `GET_TREE` reply is cached: when the next tick receives a
byte-identical JSON payload, `json_tokener_parse` is skipped, since
comparing bytes is about two orders of magnitude cheaper than parsing.
After a healing batch the cache is dropped so the next tick re-reads the
result of those commands; if drift is found but no commands could be
built, the cache is dropped too and the next tick retries the heal.
Measured with five windows: 0–10 ms of CPU per
10 s of idling in a Debug build with logging (up to ~0.1% of one core),
0 ms in Release without logs; in a workload of 280 `GET_TREE` calls, 159
replies matched and were not parsed.

---

## 5. Layout: `retile_ws`

`retile_ws` is the central function. It collects a `Tiled` structure
with a single DFS (`collect`), finds marks and parents, and then builds
a batch of commands.

Window order in the tree is visual order: master first, then the stack
top-to-bottom. For each workspace it computes:

- `n` — number of tiles;
- `master_id`, `stack_id`, `partner_id`;
- `parent[i]` — the window's container (used to distinguish a flat
  workspace from a stack);
- `rw[i]` — widths for the proportion check.

Main branches:

1. **Edge moves.** `move up` on the top window or `move down` on the
   bottom one breaks the invariant: the window escapes to workspace
   level and the workspace flips to `splitv`. The fix is a
   restructuring `[window] move left`: the window becomes the first
   child, and the workspace becomes `splith`.
2. **Zoom.** The removed master becomes the top of the stack, while the
   zoomed window inherits its place and geometry. The `_p` memory is
   placed on the removed master. On the native return Sway inserts the
   master immediately before `_p`; the redundant swap is then skipped,
   and `move left` yields the same slot with fewer intermediate frames.
3. **Master death.** The top of the stack becomes master; if it was the
   only stack window, `move left` is not used (on a singleton it warps
   the window to the adjacent output) — `split none` is used instead to
   dissolve Sway's singleton wrapper.
4. **n=2 canon.** The stack is not wrapped in a container: the master
   and the stack window are direct siblings. A singleton wrapper is
   dissolved with `split none` (a parent with one child, so the window
   does not warp), `_s` is set, and `resize 55 ppt` is sent if needed.
   This keeps both swap directions native.
5. **Proportions.** If the master width is outside `MASTER_PCT ± 3%`,
   or a window has "escaped" its container, send
   `resize set width N ppt`.
6. **Stack (n>=3).** The `_s` anchor is placed on the first non-master;
   a flat workspace is wrapped in `split vertical`; stray windows are
   moved to the anchor.

A mark-only batch is not structural: the snapshot remains valid after
it. Any `move/swap/split/layout` command increments `g_struct_sent`,
and the caller must run `reconcile`.

A batch is built from the tree *before* its commands. When a raw
master-changing branch (flip, exact zoom, demotion, edge break) installs
a new master, the daemon retargets `Tiled` to it before `retile_finish`.
The trailing `_ps` mark therefore lands on the new master in the same
batch instead of on the old one, which would need a separate reconcile
round to relay it; a spawn arriving in that window no longer swaps with
the wrong holder. Reconcile still runs for structural work that the
first batch deliberately leaves to it, such as the stack rebuild after
an edge break.

---

## 6. Fast paths

### 6.1. `spawn_fast`

The goal is to beat the first frame. The snapshot knows the master and
the top of the stack, so the batch goes out **without** `get_tree`:

```text
swap the newcomer with _m
mark _m on the newcomer
remove _p (if present)
move the previous master into the stack and mark it _s
resize the newcomer to MASTER_PCT
```

Every command is guarded with `workspace="^name$"`; commands that
target the newcomer also carry `tiling` so that a window that has
already floated is not touched. After the batch, an addressed
`reconcile` runs for the newcomer's id.

Before the batch the snapshot is validated against the live tree
(`snap_matches_tiled`): the `_m` holder, its slot, and the relative
stack order must match. If the master was dragged to another output
while the snapshot still remembers the old mark, the blind batch would
take the newcomer with it. On a mismatch the snapshot is dropped and a
full retile runs with the newcomer promoted, so the newcomer stays on
the focused workspace.

Special case `n == 0` (the master was alone): after the swap the
previous master is on the right; the batch immediately sets `_s`,
`split vertical`, and the proportion, avoiding a second frame.

Promotion does not depend on `_m` already sitting in slot 0: if the
snapshot lacks the mark or it is on another window, the spawn still
becomes master — a canonical workspace gets `swap ... with mark _m`, a
raw one gets `swap ... with con_id` of the first window. A floating
window that becomes tiled is promoted the same way. During fullscreen
its id is queued in `promote` and processed after the last fullscreen
exits; while a fullscreen window exists on the workspace, swaps and
retiles are skipped.

Spawn race: a client may request fullscreen between sending the blind
batch and applying it. Sway either drops the flag on the newcomer or
transfers it to the previous master. The daemon remembers the latest
spawn and its fullscreen entry time; if an exit arrives within 500 ms,
it re-enables fullscreen on the newcomer once. Older spawns and
repeated exits do not trigger this check.

**Pre-swap runtime rule.** The first frame is handled not by the batch
but by a `for_window` rule installed over IPC for each workspace:

```text
for_window [workspace="^name$" tiling] 'mark --add <temp>;
  [con_mark=<temp> workspace="^name$" tiling] swap container with mark <token>;
  [con_mark=<temp> workspace="^name$" tiling] resize set width <N> ppt;
  [con_mark=<temp>] unmark <temp>'
```

The rule runs in `view_map` before the first frame: the newcomer lands
in the master slot immediately, so the SwayFX open animation starts
from its final position. The outer quotes are **single** quotes: the
list contains `workspace="…"` criteria, and nested double quotes would
break the outer string (Sway starts splitting the list at `;`, and
`\ ` in a workspace name breaks the criterion). Names containing `'`,
`"` or `\` cannot be embedded safely, so pre-swap is disabled for them
and the normal retile remains.

The token `_ps<ws>_<nonce>_<gen>` is a regular mark on the canonical
master. Before a batch with `mark --add` the daemon removes it: `mark`
calls `view_execute_criteria`, and a window moved into the workspace
has not executed that workspace's rule yet. After the batch the token
is restored on the new master. An empty batch with the token already
in place is not sent. If the token is absent, the swap finds no holder,
the resize applies to the newcomer, and the following spawn/retile
batch canonicalises the workspace anyway — the normal fallback for a
fullscreen or rename race.

`spawn_fast` detects that the rule already ran
(`snap_matches_preswapped`): the newcomer is in slot 0 and the old
master with `_m` remains in the stack — at any position, because Sway
does not always insert the newcomer at the top, and the swap moves the
master into the newcomer's old slot. The first swap of the batch is
then skipped, while marks, `_s` and the proportion are still fixed by
the same commands; the batch itself moves the master to the top. If a client's fullscreen rule fired first, the swap
transfers `fullscreen_mode` to the old master; the daemon swaps the
windows back and defers promotion until the exit, as in the usual
fullscreen spawn.

The nonce is per process: runtime rules from a previous run stay in
Sway (they cannot be removed over IPC), but at startup all `_ps`/`_psn`
marks are removed, so old rules find no holder. `reload` clears runtime
rules — the daemon installs them again with the same nonce and
generation. `rename` removes the old token, bumps the generation,
installs the rule for the new name and immediately canonicalises the
workspace so the token returns to the master. While any fullscreen
window is active the tokens are removed: a swap would transfer the
mode to a neighbour.

The slot table is keyed by workspace id, but Sway destroys an empty
workspace and recreates it with a new id while the `for_window` rule
stays bound to the name. A recreated workspace is therefore matched by
name before a new slot is allocated: the token string is kept, so the
already installed rule keeps working, and only the id is rewritten.
Foreign `_ps` marks are matched by the exact token string, not by the
number embedded in it. This avoids duplicate rules and keeps pre-swap
alive across arbitrary empty/recreate cycles instead of exhausting the
32 slots.

`PsRule.token_live` records that the token may still sit on a window:
it is set when a batch places it, or when a partially executed batch
may have left it. Before a batch the token is unmarked and the flag is
cleared; an absent mark returns `success:false` with "No matching
node", which is expected. A full retile pass over clean workspaces
therefore sends no `unmark` at all.

### 6.2. `death_fast`

The snapshot knows the top of the stack and its size:

- `n >= 2`: the top gets `move left`, `_m`, and the proportion; the
  `_s` anchor moves to the next window;
- `n == 1`: the last window is **not moved** (it would warp to the
  adjacent output); only `_m`, removal of `_s`, and `split none` are
  issued;
- `_p` is cleared if the snapshot knows a live holder;
- focus is given only if the dead master held it and the user is on
  this workspace.

### 6.3. Exact zoom and rotation

`move left` on a stack window is a direct zoom with one swap: the
window becomes master, the previous master takes its exact slot, `_m`
moves to the new window and `_p` to the previous master. The native
path with `retile_exact_zoom` reaches the same final state, but without
a native move and an intermediate frame. The `_p` memory lets `move
right` restore everything with one direct swap with the memory holder:
the partner returns to master, the removed master takes the partner's
exact slot, and `_s` moves to the new top. A right output does not
affect this path.

Without the memory, `move right` on a canonical master is a direct swap
with the stack top — the same semantics as stock Sway. The removed
master stays at the top of the stack, with no native move and no
intermediate frame. A right output does not take priority over the
stack; it remains only for a lone master (n=1), where the native
fallback runs.

### 6.4. Multiple outputs

For `move right` from the stack, the daemon checks whether an output
lies noticeably to the right of the current one (`output_right_of`). If
so, the window moves there as master; if not, the direct zoom happens
inside the workspace. `move left` on a stack window always zooms inside
the workspace: its left neighbour is the master, not another output. On
return, the native `move left` brings the window from the right output
to the left workspace as master, and the previous master goes to the top
of the stack.

The master's `move right` follows the direct rule without the native
`move right`: that path would first pull it into the `splitv` stack (an
intermediate frame and a false demotion). For a canonical workspace the
client gets `direct` from the daemon. A master without `_p` swaps with
the stack top directly, like `move up`; a right output does not affect
this. Only a lone master (n=1) keeps the native fallback and can travel
to the right output. With `_p` the daemon restores the zoom by a direct
swap with the partner, also without a native move.

The master's `move left` always keeps the native fallback: if an output
exists on the left, Sway moves the window there as master; if not, the
native move leaves the workspace unchanged. A direct interception of the
master here would block moving it to the left monitor. A non-master
window, a non-canonical workspace, floating windows and n=1 without a
direct path keep the native fallback.

---

### 6.5. Move-bind interception and the control socket

At startup and after `workspace::reload` the daemon reads `GET_CONFIG`
and looks for effective top-level `bindsym`/`bindcode` entries whose
command is exactly `move up`, `move down`, `move right` or `move left`.
`mode`/`bar` blocks are skipped, `set $...` variables are expanded, and
last-wins applies. Matches are replaced at runtime with
`exec --no-startup-id SMS_SOCKET=<socket> <self> move <dir>`. The
original commands are kept in memory and restored on exit; the user
config file and `GET_CONFIG` stay unchanged.

The `sway-mstack move <dir>` client connects to the control socket
(`$XDG_RUNTIME_DIR/sway-mstack.sock`, fallback
`/tmp/sway-mstack-<uid>.sock`, override `SMS_SOCKET`, mode `0600`). The
daemon answers `direct` when it performed the move itself, or
`fallback`; if the daemon is unavailable the client sends the native
`move <dir>` to Sway IPC itself. This is why a drag or an unrelated
command is never mistaken for a key press.

---

## 7. Control `reconcile`

After any structural batch, the tree may be left unfinished even
without move commands (for example, a single `split vertical` on a flat
`n == 2`, or `layout splith` out of tabbed). Therefore:

1. `retile_all` walks every workspace (or one addressed workspace);
2. if structural commands were sent, `reconcile` re-reads the tree and
   repeats the retile;
3. the loop repeats until a round sends zero commands (converges in 1–2
   rounds);
4. on a healthy workspace `reconcile` sends nothing and refreshes the
   snapshots.

---

## 8. Safety and robustness

- **Single instance** — `flock` with `O_NOFOLLOW`, file mode `0600`.
- **Workspace names** are escaped for Sway criteria (`ws_guard`):
  spaces, quotes, colons, slashes, UTF-8; control bytes and a trailing
  backslash are rejected.
- **IPC length** is capped at 16 MB; an oversized payload is drained
  rather than sent.
- **Read/write** use full loops with `EINTR` handling; `SIGPIPE` is
  ignored.
- **JSON** is parsed with an exact-length parser; all accessors are
  NULL-safe.
- **Memory** uses fixed arrays for 64 tiles, 256 echo records, and 16
  snapshots; overflow degrades predictably instead of corrupting
  memory.
- **Floating windows and scratchpad contents** are not managed.

---

## 9. Build

### 9.1. Source layout

The daemon remains a **single translation unit**: `src/main.c` includes
`src/sms.h` and the `src/parts/*.inc` fragments in declaration order.
This preserves static functions, global state, and the existing unit
tests that include `src/main.c` as a whole.

| File | Contents |
| --- | --- |
| `src/main.c` | entry point, signals, include order |
| `src/sms.h` | feature macros, system includes, tuning, shared flags |
| `src/parts/ipc.inc` | POSIX I/O and Sway IPC frames |
| `src/parts/json.inc` | NULL-safe json-c accessors |
| `src/parts/layout.inc` | workspace guards, tile collection, `idx_of` |
| `src/parts/echo.inc` | echo cache for move commands |
| `src/parts/command.inc` | command building and sending |
| `src/parts/snapshot.inc` | proportions, `Act`, workspace snapshots |
| `src/parts/retile.inc` | `retile_ws`, `retile_all`, reconcile, center-swap watchdog |
| `src/parts/spawn.inc` | `spawn_fast`, `death_fast`, verdicts |
| `src/parts/binds.inc` | `GET_CONFIG` parsing and runtime `move up/down/right/left` interception |
| `src/parts/control.inc` | control socket, direct master flip, master-right (output/swap), direct left zoom, fallback |
| `src/parts/events.inc` | event handlers and focus lookup |
| `src/parts/socket.inc` | socket, subscription, `sms.lock` |

The fragments are not compiled separately: Meson still builds only
`src/main.c`. The split is purely navigational — the preprocessed token
stream and the Release binary match the former monolith.

Meson >= 1.3 with Ninja, C23, `json-c`. Release: `-O3`,
LTO (when supported), `-march=native` by default (disable with
`-Dnative=false`), hardening (`-fstack-protector-strong`,
`-fstack-clash-protection`, RELRO, BIND_NOW, FORTIFY). Debug: `-O0 -g3`
plus AddressSanitizer and UndefinedBehaviorSanitizer.

`meson install` installs the binary, the documentation, and the
`sway-master-stack` compatibility symlink for 2.0.x configs.

---

## 10. Tests

### Unit

`tests/unit/test_main.c` includes `src/main.c` directly with
`#define main sms_main`. This makes static functions testable without
extracting them into a separate library. There are 1222 checks now.
Covered: name escaping, JSON accessors, tile collection, proportions,
snapshots, echo cache, command building, IPC framing, POSIX I/O, focus
lookup, event handling, the master invariant used by the center-swap
watchdog, the moved-out check that skips the close/spawn defer, the
raw-tree cache (an identical reply is not parsed, a
changed one is), runtime bind parsing, the shared `retile_canonical`
predicate, the direct master flip, the "master right" plan
(`flip`/`none`; the `_p` memory is handled by a separate direct return
in `control_right`), the pre-swap rule and token lifecycle, spawn
promotion with a missing or out-of-slot `_m`, the fullscreen spawn
race (entry/exit, one-time restore), and promotion after closing the last
fullscreen window. Error paths are covered separately: truncated and
oversized IPC frames (including resynchronization after a drained frame),
queue bounds for fullscreen/promotion/pending events, pre-swap boot and
unmark, control-socket path/listen/focus failures, bind parser and command
buffer limits, and Sway connect/subscribe/`GET_CONFIG` failures.

Run:

```sh
meson compile -C build sms_unit
meson test -C build --suite unit --print-errorlogs
```

### E2E

`tests/e2e/` starts a **private** headless Sway session per scenario:

- its own `XDG_RUNTIME_DIR`, `SWAYSOCK`, `WAYLAND_DISPLAY`;
- its own `sms.lock`;
- windows are `foot` with unique `app_id`s;
- assertions go through `swaymsg -t get_tree` and `jq`.

The live user session is never touched. Scenarios: n=1/2/3 geometry,
native n=2 swap, master death, master to scratchpad followed by a spawn,
scratchpad return into tiling, center drop drag (requires `wlrctl`),
zoom, direct `move left` without a native move, edge moves, raw
stack-reorder batch accounting, rotation, tabbed stack, long names,
runtime `move up/down` interception (requires `wtype`), master to the
right output (including the direct `_p` zoom return), a stack window
transferred to the right output's stack with focus, a master dropped into
another output's stack, master-right swap without an output (n=3 and
n=2, including stale `_p`), the `move left` bind on two outputs (requires
`wtype`), an empty source workspace after a cross-output move followed by
a spawn, a master dragged to an empty output, a lone-master watchdog
regression (also runs without `wlrctl`), and a second output. That is 34
scenarios / 424 checks in total.

```sh
tests/e2e/run.sh
E2E_SKIP_MULTI=1 tests/e2e/run.sh   # without create_output
```

### All levels

`tests/run-all.sh` builds Release and Debug, runs unit and E2E in both,
checks sanitizer reports, runs layout fuzzing on several seeds
(`tests/fuzz/layout.sh`) and an informational benchmark
(`tests/bench/bench.sh`). The quick mode is `tests/run-all.sh --quick`.

### CI

GitHub Actions builds Release and Debug (ASan/UBSan), runs the unit
tests, and runs E2E in headless Sway on Ubuntu. See
`.github/workflows/ci.yml`.

---

## 11. Deliberate non-goals

- No manual resize or dynamic master share: it would break the pure
  layout function and the snapshots.
- No management of floating windows or scratchpad contents.
- No ARM-specific optimizations; `-march=native` can be disabled.
- No attempt to smooth vanilla Sway flicker: IPC has no animation
  layer; use SwayFX for that.
