# Тесты sway-mstack

Сейчас в репозитории 1221 unit-проверка, 34 E2E-сценария (424 проверки),
fuzz-раскладка и воспроизводимый бенчмарк. Нормативное поведение описано
в [SPEC_ru.md](../SPEC_ru.md).

| Уровень | Каталог | Что проверяет | Требования |
| --- | --- | --- | --- |
| Unit | `tests/unit/` | статические функции демона | Meson, clang, json-c |
| E2E | `tests/e2e/` | поведение в живом headless Sway | sway, swaymsg, foot, jq; `wlrctl` — для drag-сценариев, `wtype` — для перехвата биндов |
| Fuzz | `tests/fuzz/` | случайные операции и канон после каждой | те же, что для E2E |
| Bench | `tests/bench/` | CPU/RSS/латентность на 5 окнах | те же + python3 |

Unit входит в `meson test` (`meson test -C build --suite unit`). E2E
запускается скриптом (или через `meson test`, если проект сконфигурирован
с `-De2e=true`).

## Всё одной командой

```sh
tests/run-all.sh              # полный прогон
tests/run-all.sh --quick      # Release unit + E2E + один seed fuzz
tests/run-all.sh --e2e-debug  # плюс полный E2E в Debug (ASan/UBSan)
tests/run-all.sh --no-fuzz    # без fuzz
tests/run-all.sh --no-bench   # без бенчмарка
tests/run-all.sh --keep       # сохранить логи после успеха
```

Полный прогон собирает Release и Debug, гоняет unit в обеих сборках
(Debug — с `detect_leaks=1`), E2E в Release, fuzz на seed'ах
`42 7 99 1` и бенчмарк. E2E в Debug (с проверкой отчётов ASan/UBSan)
включается отдельно — `--e2e-debug` или `SMS_E2E_DEBUG=1`: это второй
полный прогон Sway-сценариев. Логи складываются во временный каталог;
при провале он сохраняется, при успехе удаляется (если не указан
`--keep`).

---

## Unit-тесты

Файл `tests/unit/test_main.c` включает `src/main.c` целиком:

```c
#define main sms_main
#include "../../src/main.c"
#undef main
```

Демон — один translation unit: `src/main.c` подтягивает `src/sms.h` и
фрагменты `src/parts/*.inc`. Выносить статические помощники в отдельную
библиотеку ради тестов не нужно. Переименование `main` позволяет
оставить тестовый `main` свой.

Покрытие:

- `ws_guard`, `ws_focus_cmd` — экранирование имён воркспейсов;
- JSON-доступоры (`jget`, `jarr`, `jstr`, `jint`, `jbool`), `layout_is`,
  `is_floating`, `is_tiled`, `parse_json_exact`;
- `collect`, `idx_of`, `proportions_ok`, `dead_master_ws`,
  `master_out_of_slot`, `con_direct_child`, `structure_drift` (канон
  мастера, плоский n=2, контейнер стопки, его обёртка и layout, `_s` на
  вершине стопки для watchdog), `wd_defer_drift` (пауза лечения при
  расхождении числа окон со снимком — спавн/смерть в полёте, отдельные
  счётчики на столы, лечение после трёх тиков), `snap_window_moved_out`
  (окно уехало на другой стол — лечим сразу, без паузы как при close);
- drag-канонизация: `move_event_is_drag` (устаревший `rect`, допуск
  2 px, отсечение события с другого выхода), `dfs_stack_anchor`
  (последний лист первого непрерывного прогона стопки),
  `retile_unmark_foreign` (снятие чужих `_m`/`_s`/`_p`);
- свежесть снимка спавна (`snap_matches_tiled`): держатель `_m`, его
  слот и порядок стопки, игнор новичка;
- кэш сырого дерева watchdog (`get_tree_watchdog`, `wd_raw_forget`):
  повторный ответ пропускает разбор, изменённый и другой длины —
  парсится, битый ответ повторяется, сброс после лечения перечитывает;
- снимки воркспейсов (`snap_store`, `snap_get`, LRU, границы имён);
- кэш эха (`echo_track`, `echo_consume`, TTL, откат, переполнение);
- построение команд (`cmd_append`, `cmd_struct`, `cmd_move`);
- слепая пачка спавна (`spawn_build_fast`): порядок команд для n=0,
  2→3 и n≥2, наличие `unmark _p` только при живой памяти; при
  pre-swap первый swap пропускается;
- pre-swap-правило (`ps_rule_cmd`): внешние одинарные кавычки,
  `workspace`-гвард на swap и resize, снятие временной метки; имена с
  `'`, `"` или `\` отвергаются и уходят в обычный ретайл;
- жизненный цикл токена (`ps_claim`, `ps_install`, `ps_append_master_token`,
  `ps_unmark_token`, `ps_claim_ws`): nonce/поколение, снятие старого
  токена при переименовании, возврат метки на мастера, пустая пачка
  без лишнего `mark`, точная проверка места под метку (не влезла —
  структурная пачка не отменяется), `token_live` (повторный пустой
  `unmark` не отправляется, а частичная пачка оставляет одну попытку),
  переиспользование слота по имени после пересоздания стола без
  дубликата `for_window`, строгий разбор `_ps`/`_psn` (ровно 8 hex,
  поколение без ведущих нулей);
- распознавание уже сработавшего pre-swap (`snap_matches_preswapped`):
  новичок в слоте 0, старый мастер с `_m` остаётся в стопке (позиция
  может быть любой — пачка переносит его наверх);
- гонка fullscreen при спавне: кандидат — только последний спавн,
  вход запоминается, выход в окне 500 мс один раз возвращает
  `fullscreen enable`; старые спавны и повторные выходы не срабатывают;
- переполнение пачки ретайла: отправка валидного префикса, полный
  откат эха и повторный обход через `reconcile`;
- снимок после снятия `_p` не помнит прежнего держателя;
- точный зум не шлёт избыточный `unmark _p`;
- возврат из точного зума не шлёт swap, если мастер уже вплотную перед
  `_p`; при разрыве соседства swap остаётся;
- разбор меток демона (`parse_daemon_mark`): `_m007`/`_m00` и
  переполнение `int64` отвергаются;
- `output_right_of`, `is_marked_daemon`, `find_focused`;
- обработка `window::focus` и `workspace::focus`; вердикты
  `event_verdict`/`pend_verdict`/`spawn_verdict` и переполнение очереди
  подглядываний;
- очереди fullscreen/promote и LRU-снимки: дубли, границы, вытеснение,
  `snap_peek` без сдвига LRU;
- IPC-фрейминг и POSIX I/O на `socketpair`: короткий заголовок и
  payload, oversize-дренаж и чтение следующего кадра после него;
- pre-swap: `ps_boot`, `ps_boot_unmark`, `ps_sync_tree`, владение
  токеном и состояние держателя;
- control-сокет: безопасные пути, `listen`, stale/live сокеты,
  `control_focus`, прямые `move up/down/left/right` (флип мастера, край
  и внутренний сдвиг стопки, зум, возврат по `_p`, переброс на правый
  выход) и отказ Sway;
  ошибки `sway_connect`, `subscribe_events`, `get_config_text`;
- ретил: пустой стол, крайнее движение, выход вправо;
- разбор runtime-биндов (`bind_plan_parse`, last-wins, `bind_move_dir`,
  `bind_expand_key`, границы таблиц, сборка apply/restore-команд) и
  план прямого флипа мастера;
- общий предикат канона (`retile_canonical`) для n=2 и n≥3, плоского и
  неканонического стола;
- план «мастер вправо»: канонический мастер без `_p` →
  `RETILE_RIGHT_FLIP` (swap с верхом стопки), floating/не-мастер/
  неканон/n=1/`_p` → `RETILE_RIGHT_NONE`; память `_p` обрабатывается
  отдельным прямым возвратом в `control_right`.

Запуск:

```sh
meson compile -C build sms_unit
meson test -C build --suite unit --print-errorlogs
```

Или напрямую:

```sh
./build/sms_unit
```

Сборка Debug включает AddressSanitizer и UndefinedBehaviorSanitizer —
именно так тесты гоняются в CI. Отдельная ручная сборка с санитайзерами:

```sh
clang -std=c23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -Wall -Wextra -Wpedantic \
  -Wno-unused-function -Wno-unused-variable -Wno-conversion \
  tests/unit/test_main.c -o /tmp/sms_unit $(pkg-config --cflags --libs json-c)
/tmp/sms_unit
```

Тест печатает `unit: N проверок, M провалов`; ненулевой код возврата —
провал. При добавлении проверок используйте `CHECK`, `CHECK_STR` и
существующие хелперы; для JSON — `json(...)`, который печатает фатальную
ошибку, если тестовая строка не разбирается.

Новые тесты стоит добавлять в тот же файл: отдельный translation unit
не увидит статические функции без изменения структуры демона. Если
добавляете новый фрагмент `src/parts/*.inc`, просто включите его в
`src/main.c` — тест подхватит его автоматически.

---

## E2E-тесты

`tests/e2e/run.sh` поднимает **приватную** headless-сессию Sway на
каждый сценарий. Изоляция:

- свой `XDG_RUNTIME_DIR` внутри временного каталога;
- свой `SWAYSOCK`, `WAYLAND_DISPLAY`, `I3SOCK`;
- свой `sms.lock` — демон не конфликтует с запущенным в живой сессии;
- `WLR_BACKENDS=headless`, `WLR_LIBINPUT_NO_DEVICES=1`,
  `WLR_RENDERER=pixman`;
- окна — `foot` с уникальными `app_id` вида `sms-<сценарий>-N`.

Критерии Sway (`[app_id="..."]`) — это PCRE, а не точная строка, поэтому
харнесс всегда якорит их как `^...$`: иначе `case-1` совпадёт с
`case-10`.

Живая сессия пользователя не затрагивается: переменные окружения
выставляются только внутри процесса теста и его детей.

Запуск:

```sh
tests/e2e/run.sh
tests/e2e/run.sh --keep               # сохранить логи и workdir
tests/e2e/run.sh --skip-multi         # без второго выхода
tests/e2e/run.sh --binary build-debug/sway-mstack
E2E_FILTER=zoom tests/e2e/run.sh      # только подходящие сценарии
E2E_REQUIRE_ALL=1 tests/e2e/run.sh    # пропуск сценария — провал
```

Сценарии:

| Имя | Что проверяет |
| --- | --- |
| `spawn_geometry` | геометрия n=1/2/3, мастер 55%, стопка 45%, ряды поровну |
| `master_close` | смерть мастера n=3→2→1, singleton распускается |
| `master_scratchpad` | уход мастера в скретчпад: новый мастер, стопка 45% |
| `scratchpad_toggle` | возврат из скретчпада в тайлинг: плавает только вернувшееся окно, лишних плавающих нет |
| `drag_center` | drag за заголовок в центр: свап без событий, watchdog лечит метки и 55/45 |
| `drag_edges` | drag на левый/правый край мастера, правый/нижний край стопки и центр соседнего окна: канон, `_s` на вершине |
| `drag_output_spawn` | drag мастера на другой выход, затем спавн: новичок остаётся на своём столе, чужие метки не уезжают |
| `drag_output_stack` | бросок мастера в стопку другого выхода: мастер приёмника не меняется, окно встаёт в стопку, фокус едет с ним |
| `drag_master_empty_output` | drag мастера на пустой выход: новый мастер и на приёмнике, и на источнике без `window::move` |
| `watchdog_lone_master` | одинокое окно без `_m` после ухода мастера: watchdog восстанавливает стол без `wlrctl` |
| `zoom` | зум низа и вершины стопки, возврат `move right` |
| `left_direct` | прямой `move left` без нативного move: n=2, низ и верх стопки, `_m`/`_p`/`_s`, возврат `move right` |
| `n2_swap` | плоский канон n=2: swap мастер↔стопка в обе стороны, 55/45 |
| `scratch_spawn` | мастер в скретчпаде, затем спавн: плоский канон n=2 |
| `spawn_away` | `for_window` focus+move на другой стол: полный reconcile без watchdog |
| `edge_moves` | `move up`/`move down` на мастере n=3..4, порядок стопки |
| `stack_moves` | внутренние swap'ы стопки n=4, крайние окна, прямой зум вправо, `_s`/`_p` |
| `move_jitter` | сырая перестановка внутри стопки не шлёт команд; крайний `move up` мастера — одна пачка, `_ps` сразу на новом мастере |
| `n2_edges` | `move up`/`move down` на мастере при n=2, обёртка Sway |
| `master_right_rotates` | ротация мастера без памяти `_p` |
| `master_right_swap` | без правого выхода мастер меняется с верхом стопки прямым swap'ом (n=3 и n=2), при `_p` — прямой возврат зума без нативного move |
| `master_right_stale_p` | устаревшая `_p` на мастере или вне стопки не блокирует флип вправо |
| `move_empty_spawn` | последнее окно уехало на другой выход: спавн на опустевшем столе не возвращает его, у каждого стола свой мастер и токен |
| `tabbed_stack` | tabbed-стопка, спавн перестраивает её в splitv |
| `long_names` | пробелы, спецсимволы, UTF-8, длина > `WSNAME_MAX` |
| `bind_intercept` | runtime-перехват `move up/down`, прямой флип, fallback, reload, восстановление |
| `master_output_right` | окно стопки уходит в стопку правого выхода и уносит фокус, мастер приёмника не меняется; мастер без `_p` остаётся на столе и меняется с вершиной; при `_p` — прямой возврат зума |
| `bind_left_output` | runtime-бинт `move left` на двух выходах: окно стопки зумит на месте, мастер нативным fallback'ом уезжает на левый выход; повтор после зума |
| `multi_output` | `create_output`, переброс и возврат окна стопки |
| `multi_output_single_step` | закрытие/возврат по одному окну на двух выходах |
| `fullscreen` | режим не утекает на мастера/стопку, спавн после выхода становится мастером |
| `close_fast` | обычное окно и мастер закрываются без `GET_TREE`/ретайла в теле обработчика |
| `proportion_stability` / `proportion_direct` | 10× `move up` без перефокуса держат ширину мастера 704±2 px |

### Переменные окружения

| Переменная | По умолчанию | Смысл |
| --- | --- | --- |
| `E2E_BIN` | `build/sway-mstack` | путь к демону |
| `E2E_WORK` | `mktemp -d` | каталог для логов и сокетов |
| `E2E_SETTLE` | `0.2` | пауза после действий, сек |
| `E2E_POLL` | `0.02` | шаг опроса состояния, сек |
| `E2E_TRIES` | `200` | максимум опросов на одно ожидание |
| `E2E_KEEP` | `0` | не удалять workdir |
| `E2E_SKIP_MULTI` | `0` | пропустить `move_empty_spawn`, `master_output_right`, `bind_left_output`, `multi_output_single_step` и `multi_output` |
| `E2E_FILTER` | пусто | подстрока имени сценария |
| `E2E_REQUIRE_ALL` | `0` | `1` — пропущенный сценарий считается провалом (CI) |
| `E2E_SWAY_ANIM` | пусто | дополнительные строки конфига Sway (например, `animation_duration_ms 200`) для лабораторий первого кадра |

### Если сценарий упал

Перезапустите с `--keep` и посмотрите:

```text
$E2E_WORK/sway.log              — лог compositor
$E2E_WORK/daemon-<case>.log     — лог демона (SMS_DEBUG=1)
```

В логе демона видны решения быстрых путей:

```text
spawn-verdict: окно=9 → тайловый
spawn-fast: ws=4 окно=9
death-fast: ws=4
retile: ws=4 n=3 ...
reconcile: раунд 1, команды=0
```

Частые причины:

- **`sway` не найден** — установите `sway`, `swaymsg`, `foot`, `jq`;
- **drag-сценарии пропущены** — установите `wlrctl`: без него нельзя
  подать настоящее движение указателя (IPC `cursor set/move` только
  варпает курсор и не запускает drag);
- **`create_output` не поддерживается** — запустите с
  `--skip-multi`; на старых сборках Sway команда может отсутствовать;
- **таймауты на медленной машине** — увеличьте `E2E_SETTLE` и
  `E2E_TRIES`;
- **демон не стартует** — проверьте, что бинарник собран и что
  `$XDG_RUNTIME_DIR` доступен только владельцу (тест сам выставляет
  `0700`).

### Через meson test

```sh
meson setup build-e2e -De2e=true
meson compile -C build-e2e
meson test -C build-e2e --suite e2e --print-errorlogs
```

E2E помечен таймаутом 900 секунд и не входит в конфигурацию по
умолчанию: для него нужны Sway, foot, jq и (для drag-сценариев) `wlrctl`.

---

## Fuzz-раскладка

`tests/fuzz/layout.sh [итерации] [seed]` поднимает отдельную
headless-сессию, создаёт 3 окна и выполняет случайные операции: спавн и
закрытие (включая мастера), `move left/right/up/down`, скретчпад,
ручной layout, смену стола. После каждой операции проверяется канон:
`_m` в слоте 0, мастер прямым ребёнком, `splith`, плоские n=2,
контейнер стопки и его layout. Допуск ширины — как у демона
(`MASTER_PCT ± 3%`). `splitv`/`tabbed`/`stacked` — допустимые раскладки
стопки; `splith` и прочий дрейф перепроверяются, пока watchdog не
починит стол, поэтому WARN печатается только если дрейф не ушёл.

```sh
tests/fuzz/layout.sh 60 42
FUZZ_WORK=/tmp/fuzz-42 FUZZ_SETTLE=0.5 tests/fuzz/layout.sh 80 42
```

По умолчанию используется `build/sway-mstack`; другой бинарник — через
`E2E_BIN`. Фиксированной паузы на итерацию нет: fuzz ждёт тишины
событий демона и повторяет проверку канона. `FUZZ_SETTLE` добавляет
явную паузу (например, `0.5` на медленной машине). Логи остаются в
`FUZZ_WORK` (по умолчанию `mktemp`).

---

## Бенчмарк

`tests/bench/bench.sh` запускает 5 окон, 20 циклов «зум второго окна
стопки → возврат», затем 10 с простоя с debug-логом и 10 с без него,
и меряет задержку `move → смена мастера`. Печатает IPC-пачки/команды,
`GET_TREE`, байты лога, CPU, RSS и p50/p95.

```sh
tests/bench/bench.sh
CYCLES=0 tests/bench/bench.sh                  # только простой
E2E_BIN=build-debug/sway-mstack tests/bench/bench.sh
```

Это информационный стенд, а не pass/fail-тест: цифры зависят от
машины. Бенчмарк не входит в `meson test`.

---

## CI

`.github/workflows/ci.yml` собирает матрицу Release и Debug
(ASan/UBSan), гоняет unit-тесты и E2E в headless Sway на Ubuntu.
Локально CI не воспроизводится один в один, но команды те же:

```sh
CC=clang meson setup build --buildtype=release -Dnative=false -De2e=true
meson compile -C build -j
meson test -C build --suite unit --print-errorlogs
meson test -C build --suite e2e --print-errorlogs
```
