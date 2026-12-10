# Contributing to sway-mstack

[Русская версия](CONTRIBUTING_ru.md)

Thanks for your interest in the project. This page describes the minimum process
that keeps the layout and compatibility intact.

## Scope

`sway-mstack` implements one layout well: master/stack for Sway over the
standard IPC. Changes that add compositor patches, new keybindings or a second
layout are out of scope unless discussed in an issue first.

## Before you start

- Open an issue for large changes. The daemon is small but has many invariants;
  an obvious refactor can break zoom or closing the master.
- One pull request, one logical change. Keep infrastructure, tests and behavior
  in separate commits.
- Keep demo media out of git. The only demo asset embedded in the README is
  the optimized `demo.gif`; source recordings and variants stay outside the
  repository. If the demo changes, replace `demo.gif` with a compressed GIF.

## Build

```sh
CC=clang meson setup build --buildtype=release
meson compile -C build -j

# For logic work, use Debug with ASan/UBSan:
CC=clang meson setup build-debug --buildtype=debug \
  -Db_lto=false -Db_sanitize=address,undefined
meson compile -C build-debug -j
```

Requirements: Meson >= 1.3, Ninja, clang >= 19 (C23), lld, json-c, pkgconf.
For a portable binary, add `-Dnative=false` to `meson setup`.

## Source layout

The daemon is one translation unit: `src/main.c` includes `src/sms.h` and the
fragments in `src/parts/*.inc` in declaration order. Meson compiles only
`src/main.c`.

- Put new code in the matching fragment under `src/parts/`.
- If you need a new fragment, include it in `src/main.c` after its dependencies
  and update the table in `ARCHITECTURE_ru.md` and `ARCHITECTURE_en.md`.
- Do not compile `.inc` files separately or turn them into standalone `.c` files
  without discussion. Unit tests include `src/main.c` and check static helpers.
- The split is for navigation. It must not change the preprocessed token stream
  or code generation. Verify with a Release build.

## Code style

- **C23**, no GNU extensions (`c_std=c2x`).
- Two spaces per indent, 80 columns.
- Use `nullptr`, `bool`, `constexpr` and `[[nodiscard]]` as in the existing
  code.
- **Comments in `src/` are in Russian.** Do not translate them to English or
  remove invariant explanations. They record measured Sway behavior.
- Mark new static functions `[[nodiscard]]` when ignoring the result is a bug.
- Do not add dependencies without a reason. The project uses `json-c` and POSIX
  only.
- Compiler warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wshadow`) must stay
  clean.

## Tests

Before a pull request:

```sh
# Unit tests (Release and Debug)
meson test -C build --suite unit --print-errorlogs
meson test -C build-debug --suite unit --print-errorlogs

# E2E in a private headless Sway session
tests/e2e/run.sh
```

If you change layout behavior, add a scenario to `tests/e2e/run.sh` and, where
possible, a check to `tests/unit/test_main.c`. The test includes `src/main.c`,
so new `src/parts/*.inc` fragments are picked up automatically. See
[tests/README.md](tests/README.md) for the harness and debugging tips.

E2E must not touch the live Sway session. Every scenario must start its own
`XDG_RUNTIME_DIR`, `SWAYSOCK` and `WAYLAND_DISPLAY`.

## Commits

- Use a short imperative subject with a prefix: `fix:`, `feat:`, `docs:`,
  `test:`, `build:`, `ci:`, `refactor:`.
- Explain **why** in the body, not only what. For fixes, include the
  reproduction and the measured Sway behavior.
- Record user-facing changes in `CHANGELOG.md` under `[Unreleased]`. Do not bump
  the version or release date without agreement.

Example:

```text
fix: keep focus on the workspace when the last master dies

Sway moves focus to another output when the final window of a
workspace disappears. Guard the focus path with g_focus_ws so the
user stays on the emptied workspace.
```

## Pull request

- [ ] Release and Debug builds pass without warnings.
- [ ] `meson test` (unit) is green in both configurations.
- [ ] `tests/e2e/run.sh` is green; new scenarios are added when behavior
  changes.
- [ ] `CHANGELOG.md` is updated for user-facing changes.
- [ ] Comments in `src/` are still in Russian.
- [ ] New `src/parts/*.inc` fragments are included in `src/main.c`.
- [ ] The diff has no new demo media (except an updated `demo.gif`), build
  directories or personal files.

## Documentation

- `README.md` and `README_ru.md`: user-facing overview, installation, usage
  and features. Keep both versions concise; internal details belong in the
  architecture docs.
- `ARCHITECTURE_ru.md` and `ARCHITECTURE_en.md`: internal design. When you
  change the event pipeline, fast paths, state or `src/` layout, update both
  versions.
- `SPEC.md` and `SPEC_ru.md`: normative, externally observable behavior.
  When behavior changes, update the spec and the tests together.
- `tests/README.md`: test harness.
- `CHANGELOG.md`: user-facing history.

## Git history

The repository history still contains older demo recordings. Do not rewrite
history or force-push without explicit agreement: it breaks clones and tags for
other contributors. Keep new demo media out of commits, apart from the
optimized `demo.gif`.
