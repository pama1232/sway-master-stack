# sway-mstack

[![CI](https://github.com/pama1232/sway-master-stack/actions/workflows/ci.yml/badge.svg)](https://github.com/pama1232/sway-master-stack/actions/workflows/ci.yml)
[![Version](https://img.shields.io/badge/version-2.3.0-blue.svg)](https://github.com/pama1232/sway-master-stack/releases/tag/v2.3.0)
[![Standard](https://img.shields.io/badge/C23-ISO%2FIEC%209899%3A2024-00599C.svg)](https://en.wikipedia.org/wiki/C23_(C_standard_revision))
[![Platform](https://img.shields.io/badge/Sway%20%7C%20SwayFX-orange.svg)](https://swaywm.org/)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)

[English](#english) | [Русский](#русский)

![Demo](demo.gif)

> [!NOTE]
> **About visual smoothness in the demo:**
> The recording uses **SwayFX** with `animation_duration_ms 250`. In Sway,
> the compositor maps and renders a window surface (`view_map`) before
> emitting the `window::new` IPC event. Any external daemon can only reorder
> containers after receiving that event. In vanilla Sway (without
> animations), you may see a brief 1-frame repositioning step when opening
> windows. Enabling window animations in SwayFX smooths out this transition.

---

## English

Automatic master/stack tiling for Sway, implemented as a small IPC daemon.

Sway has manual tiling: you split, move and resize containers yourself.
`sway-mstack` adds the missing layout. One window becomes the master on the
left, the rest go into a stack on the right, and the standard `move left` /
`move right` bindings give you dwm-style zoom. The daemon runs as a normal Sway
client, talks over `$SWAYSOCK`, and does not patch the compositor or require new
keybindings.

```text
+---------------------------+----------------------+
|                           |       Stack 1        |
|                           +----------------------+
|         Master            |       Stack 2        |
|                           +----------------------+
|                           |       Stack 3        |
|           55%             |         45%          |
+---------------------------+----------------------+
```

### Features

- Automatic master/stack layout on every workspace. The newest window becomes
  the master immediately; the previous master joins the top of the stack.
  Floating windows that become tiled are promoted the same way.
- Zoom with standard bindings. `move left` promotes a stacked window to master;
  `move right` on the master first restores a remembered zoom (`_p`) by
  swapping it back with its partner. Without that memory it swaps the master
  with the stack top, exactly like stock Sway. Only a lone master falls back to
  the native move and can travel to the output on the right. On a stacked
  window `move right` moves it to the right output when one exists, otherwise
  zooms it to master.
- Mouse drag keeps the layout. Dropping a window on the left edge of the master
  makes it the master; dropping to the right of the master puts it on top of
  the stack; dropping on the right or bottom edge of the stack puts it at the
  bottom; dropping onto another stack window swaps their places. A real drag is
  recognised by the stale `rect` in `window::move`, and the table is rebuilt in
  native DFS order without an intermediate full-width frame.
- Standard `move up`/`move down`/`move right` bindings are intercepted at
  runtime: the daemon reads `GET_CONFIG`, temporarily replaces only the
  effective top-level binds whose command is exactly `move up`/`move down`/
  `move right`, and restores them on exit. The user config is never modified.
  On a canonical master `move up`/`move down` becomes a single swap with the
  stack top/bottom, so Sway does not show an intermediate full-width frame;
  `move right` restores `_p` directly or swaps the master with the stack top,
  without a native move. Other windows fall back to the native move.
- Fullscreen windows are left out of moves and retiles. A window spawned during
  fullscreen is queued and promoted when the last fullscreen exits. If a new
  client asks for fullscreen while the spawn swap is still in flight, the
  daemon detects Sway dropping or transferring the flag and restores it on the
  newcomer once.
- Survives Sway reloads. An `exec_always` line that kills and immediately
  restarts the daemon no longer leaves the session without a daemon: startup
  waits briefly for the old instance to release its lock.
- No compositor patch, plugin, custom Sway build or config file.
- Layout changes are sent as one IPC batch, usually without a `get_tree` round
  trip.
- Floating windows, trays and popups are left alone. The floating verdict is
  read from the event stream before a new window is touched.
- Works well with multiple monitors. The daemon was designed and tested with
  several outputs. Windows stay on their output when the master closes, and
  focus stays on the workspace. After a master is dragged to another output, a
  newcomer still appears on the focused workspace: the spawn snapshot is
  validated against the live tree before it is used.
- When only one stacked window remains, the workspace returns to a horizontal
  master/stack instead of leaving a lone vertical container.
- About 2–3 MB RSS in a release build. While idle, the center-drop watchdog
  reads the tree every 100 ms but parses the JSON only when the reply
  changed: with five windows that is about 0.1% of one core in a Debug build
  with logging, and practically 0 in Release. Without a pending swap it
  sends no commands. Clean under AddressSanitizer and UndefinedBehaviorSanitizer.
- 609 unit checks and 25 E2E scenarios (317 checks), run in CI in Release and
  Debug.

### Install

No package yet. The build is small and takes a couple of seconds on a
typical machine.

Requirements: clang >= 19 (C23), Meson >= 1.3, Ninja, lld, json-c, pkgconf.

Arch Linux:

```sh
sudo pacman -S --needed clang lld meson ninja json-c pkgconf
```

Ubuntu 24.04 ships clang 18, which lacks C23 `constexpr`. Install clang 19 or
newer from [apt.llvm.org](https://apt.llvm.org/).

Build and install:

```sh
git clone https://github.com/pama1232/sway-master-stack.git
cd sway-master-stack

CC=clang meson setup build --buildtype=release
meson compile -C build
sudo meson install -C build
```

`meson install` also creates the `sway-master-stack` compatibility symlink.
The canonical binary is `sway-mstack`.

For a portable x86-64 binary that is not tied to the build host CPU, add
`-Dnative=false` to `meson setup`.

If you want to maintain an AUR or distro package, open an issue.

### Setup

Add to `~/.config/sway/config`:

```sway
exec sway-mstack
```

Optional master share:

```sway
exec sway-mstack 60
```

Range 10..90, default 55.

### Troubleshooting

Run the daemon with debug logging:

```sh
SMS_DEBUG=1 sway-mstack
```

Make sure it starts inside a Sway session, so `$SWAYSOCK` is set.

### How it works

`sway-mstack` subscribes to Sway's `window` and `workspace` events. On each
event it computes the canonical tree for the affected workspace:

```text
splith {
    master _m<ws>
    splitv stack _s<ws>
}
```

For exactly two windows the stack container is omitted: the master and the
stack window are direct siblings under `splith`. This keeps both swap
directions native and smooth; from three windows on, the stack is a `splitv`
container.

It sends the required commands as one `run_command` batch, with workspace guards
so a window moved to another workspace is never touched by mistake. Healthy
layouts are stored as snapshots, and a short `reconcile` pass verifies the
result after structural changes. The daemon keeps no state outside Sway: the
tree is the source of truth, and marks record the master, stack anchor and zoom
partner.

### Scope

One layout, one process, Sway IPC only. No compositor patches, no plugin API, no
runtime layout switching. The user does not need new keybindings: standard
`move up`/`move down`/`move right` binds are replaced at runtime and restored
on exit, so the config file stays untouched. This is a design choice, not a
missing feature. If
you need grid, spiral or monocle layouts, use a tool that provides them.

### How it compares

- **Stock Sway** has manual splits and containers. It does not maintain a master
  area, stack order or zoom memory. `sway-mstack` adds those without replacing
  Sway.
- **autotiling** flips the split orientation as windows open. It does not
  maintain a master/stack invariant, stack order or zoom state.
- **swayr** is a window and workspace switcher, not an automatic layout daemon.
- **SwayFX** is a Sway fork with animations, blur and rounded corners.
  `sway-mstack` runs on both stock Sway and SwayFX; use SwayFX if you want
  animated transitions.
- Older master/stack tools for Sway and i3, such as layman and stacki3, are
  archived. This project is maintained for Sway.

### Development

```sh
# Unit tests (Release)
meson test -C build --suite unit --print-errorlogs

# E2E: a private headless Sway per scenario
tests/e2e/run.sh
```

Unit tests are plain C with no framework. Debug builds run them under
AddressSanitizer and UndefinedBehaviorSanitizer. The E2E suite starts its own
headless Sway with an isolated `XDG_RUNTIME_DIR`, socket and lock, so your live
session is not touched. See [tests/README.md](tests/README.md).

The daemon is one translation unit. Meson compiles only `src/main.c`, which
includes `src/sms.h` and ten fragments in `src/parts/`. The split is for
navigation and does not change code generation. Start with
[ARCHITECTURE_en.md](ARCHITECTURE_en.md) for the state model and event pipeline,
and [CONTRIBUTING.md](CONTRIBUTING.md) for the contribution rules.

### License

[MIT](LICENSE) © 2026 pama1232

### Acknowledgements

AI assistance: GLM 5.3 / GLM 5.4 and DeepSeek V4.1 Flash.

---

## Русский

Master/stack для Sway в стиле dwm, реализованный как небольшой IPC-демон.

В Sway тайлинг ручной: контейнеры делятся, двигаются и ресайзятся вручную.
`sway-mstack` добавляет недостающую раскладку. Первое окно становится мастером
слева, остальные уходят в стопку справа, а штатные `move left` / `move right`
дают зум в стиле dwm. Демон работает как обычный клиент Sway, общается через
`$SWAYSOCK`, не патчит композитор и не требует новых биндов.

```text
+---------------------------+----------------------+
|                           |       Стопка 1       |
|                           +----------------------+
|         Мастер            |       Стопка 2       |
|                           +----------------------+
|                           |       Стопка 3       |
|           55%             |         45%          |
+---------------------------+----------------------+
```

### Возможности

- Автоматическая раскладка master/stack на каждом воркспейсе. Новое окно
  сразу становится мастером, прежний мастер уходит наверх стопки. Плавающее
  окно, ставшее тайловым, промоутируется так же.
- Зум штатными биндами. `move left` поднимает окно из стопки в мастер,
  `move right` на мастере сначала возвращает запомненный зум (`_p`) прямым
  swap'ом с партнёром. Без этой памяти мастер меняется с вершиной стопки —
  ровно как в нативном Sway. Только одинокий мастер уходит нативным move и
  может переехать на правый выход. На окне стопки `move right` отправляет
  его на правый выход, если тот есть, иначе зумит в мастер.
- Мышью раскладка сохраняется. Бросок на левый край мастера делает окно
  мастером; правее мастера — ставит наверх стопки; на правый или нижний край
  стопки — в её дно; на центр другого окна стопки — меняет их местами.
  Настоящий бросок демон отличает по устаревшему `rect` в `window::move` и
  пересобирает стол в нативном DFS-порядке без промежуточного полноширинного
  кадра.
- Штатные бинды `move up`/`move down`/`move right` перехватываются в runtime:
  демон читает `GET_CONFIG`, временно подменяет только эффективные
  top-level-бинды с командой ровно `move up`/`move down`/`move right` и
  возвращает их при выходе. Конфиг пользователя не меняется. На каноническом
  мастере `move up`/`move down` становится одним swap мастера с
  вершиной/дном стопки — Sway не показывает промежуточный кадр с
  полноширинными полосами; `move right` напрямую возвращает `_p` или меняет
  мастера с вершиной стопки, без нативного move. Остальные окна идут нативным
  fallback'ом.
- Fullscreen-окна не участвуют в перемещениях и ретайле. Окно, спавненное во
  время fullscreen, ставится в очередь и промоутируется после выхода из
  последнего fullscreen. Если новый клиент просит fullscreen, пока swap спавна
  ещё в полёте, демон замечает, что Sway сбросил или перенёс флаг, и один раз
  возвращает его новичку.
- Переживает reload Sway. Если `exec_always` убивает и сразу запускает
  демон заново, сессия не остаётся без демона: старт ждёт, пока прежний
  экземпляр отпустит блокировку.
- Без патча композитора, плагина, кастомной сборки Sway и конфигурационного
  файла.
- Изменения раскладки уходят одной IPC-пачкой, обычно без обратного `get_tree`.
- Плавающие окна, треи и попапы не трогаются. Вердикт по плаванию читается из
  потока событий до того, как демон тронет новое окно.
- Отлично работает с несколькими мониторами. Демон проектировался и
  тестировался под несколько выходов. Окна остаются на своём выходе при закрытии
  мастера, а фокус не перескакивает на другой монитор. После броска мастера на
  другой выход новичок всё равно появляется на сфокусированном столе: снимок
  спавна сверяется с живым деревом до применения.
- Если в стопке осталось одно окно, воркспейс возвращается к горизонтальной
  раскладке, а не оставляет одинокий вертикальный контейнер.
- Около 2–3 МБ RSS в релизной сборке. В простое watchdog свапа центра
  читает дерево раз в 100 мс, но разбирает JSON только когда ответ
  изменился: на пяти окнах это около 0.1% одного ядра в Debug с
  логированием и практически 0 в Release. Без свапа он не отправляет
  команд. Чисто под AddressSanitizer и UndefinedBehaviorSanitizer.
- 609 unit-проверок и 25 E2E-сценариев (317 проверок), в CI на каждый
  push, в Release и Debug.

### Установка

Пакета пока нет. Сборка небольшая и занимает пару секунд на среднем
компьютере.

Зависимости: clang >= 19 (C23), Meson >= 1.3, Ninja, lld, json-c, pkgconf.

Arch Linux:

```sh
sudo pacman -S --needed clang lld meson ninja json-c pkgconf
```

В Ubuntu 24.04 пакетный clang 18, в нём нет C23 `constexpr`. Поставьте clang 19
или новее из [apt.llvm.org](https://apt.llvm.org/).

Сборка и установка:

```sh
git clone https://github.com/pama1232/sway-master-stack.git
cd sway-master-stack

CC=clang meson setup build --buildtype=release
meson compile -C build
sudo meson install -C build
```

`meson install` также создаёт совместимую ссылку `sway-master-stack`. Основное
имя бинарника: `sway-mstack`.

Для переносимого x86-64-бинарника, не привязанного к CPU сборочной машины,
добавьте `-Dnative=false` в `meson setup`.

Если хотите поддерживать пакет в AUR или дистрибутиве, откройте issue.

### Подключение

Добавьте в `~/.config/sway/config`:

```sway
exec sway-mstack
```

Если нужна другая доля мастера:

```sway
exec sway-mstack 60
```

Диапазон 10..90, по умолчанию 55.

### Отладка

Запустите демон с подробным логом:

```sh
SMS_DEBUG=1 sway-mstack
```

Демон должен запускаться внутри сессии Sway, чтобы `$SWAYSOCK` был установлен.

### Как это работает

`sway-mstack` подписывается на события `window` и `workspace` Sway. На каждом
событии он вычисляет каноническое дерево затронутого воркспейса:

```text
splith {
    мастер _m<ws>
    splitv-стопка _s<ws>
}
```

При двух окнах контейнер стопки не создаётся: мастер и окно стопки — прямые
соседи под `splith`. Так оба направления swap остаются нативными и плавными;
начиная с трёх окон стопка живёт в `splitv`-контейнере.

Затем нужные команды уходят одной пачкой `run_command` с гвардами по имени
воркспейса: окно, которое успели перенести на другой стол, не будет задето по
ошибке. Здоровые раскладки запоминаются как снимки, а после структурных
изменений короткий проход `reconcile` проверяет результат. Своего состояния вне
Sway у демона нет. Источник истины: само дерево, а метки хранят мастера, якорь
стопки и партнёра зума.

### Границы проекта

Одна раскладка, один процесс, только Sway IPC. Без патчей композитора, плагинов,
новых биндов и переключения раскладок на ходу. Это осознанное решение, а не
недостающая функция. Если нужны grid, spiral или monocle, используйте
инструмент, который их поддерживает.

### Чем отличается от соседей

- **Штатный Sway** даёт ручные сплиты и контейнеры. Он не поддерживает
  мастер-зону, порядок стопки и память зума. `sway-mstack` добавляет это, не
  заменяя Sway.
- **autotiling** переключает направление сплита при открытии окон. Он не держит
  инвариант master/stack, порядок стопки и состояние зума.
- **swayr** переключает окна и воркспейсы, а не управляет раскладкой.
- **SwayFX**: форк Sway с анимациями, блюром и скруглениями. `sway-mstack`
  работает и на штатном Sway, и на SwayFX; SwayFX нужен, если хочется плавных
  переходов.
- Старые master/stack-инструменты для Sway и i3, например layman и stacki3,
  архивированы. Этот проект поддерживается для Sway.

### Разработка

```sh
# Unit-тесты (Release)
meson test -C build --suite unit --print-errorlogs

# E2E: приватная headless-сессия Sway на каждый сценарий
tests/e2e/run.sh
```

Unit-тесты: обычный C без фреймворка. В Debug они гоняются под AddressSanitizer
и UndefinedBehaviorSanitizer. E2E поднимает свой headless Sway с изолированными
`XDG_RUNTIME_DIR`, сокетом и lock-файлом, поэтому живая сессия не затрагивается.
Подробности в [tests/README.md](tests/README.md).

Демон остаётся одним translation unit. Meson собирает только `src/main.c`,
который включает `src/sms.h` и десять фрагментов в `src/parts/`. Разбиение нужно
для навигации и не меняет кодогенерацию. Начните с
[ARCHITECTURE_ru.md](ARCHITECTURE_ru.md): там модель состояния и конвейер
событий. Правила участия в [CONTRIBUTING_ru.md](CONTRIBUTING_ru.md).

### Лицензия

[MIT](LICENSE) © 2026 pama1232

### Благодарности

Помощь ИИ: GLM 5.3 / GLM 5.4 и DeepSeek V4.1 Flash.
