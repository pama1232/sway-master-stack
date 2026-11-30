#!/usr/bin/env bash
# run.sh — E2E-сценарии sway-mstack в приватной headless-сессии Sway.
#
# Каждый сценарий поднимает свой Sway (HEADLESS-1, 1280x720), свой
# демон и свои окна foot; живая сессия пользователя не затрагивается.
#
# Запуск:
#   tests/e2e/run.sh                      # все сценарии
#   tests/e2e/run.sh --keep               # сохранить логи и workdir
#   tests/e2e/run.sh --skip-multi         # без второго выхода
#   tests/e2e/run.sh --binary build-debug/sway-mstack
#   E2E_FILTER=zoom tests/e2e/run.sh      # только сценарии с подстрокой
#
# Требования: sway, swaymsg, foot, jq, собранный демон.
# Для сценария drag_center нужен ещё wlrctl (virtual pointer).
set -uo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=lib.sh
source "$HERE/lib.sh"

usage() {
  cat <<'EOF'
Использование: tests/e2e/run.sh [опции]

  -b, --binary PATH   путь к собранному sway-mstack
                      (по умолчанию build/sway-mstack)
  -k, --keep          не удалять workdir и логи после прогона
      --skip-multi    пропустить сценарий со вторым выходом
  -h, --help          эта справка

Переменные окружения:
  E2E_BIN             то же, что --binary
  E2E_FILTER          подстрока имени сценария (например, zoom)
  E2E_KEEP=1          то же, что --keep
  E2E_SKIP_MULTI=1    то же, что --skip-multi
  E2E_SETTLE          пауза после действий, сек (по умолчанию 0.45)
EOF
}

while [ $# -gt 0 ]; do
  case $1 in
    -b | --binary)
      shift
      [ $# -gt 0 ] || {
        printf '%s\n' '--binary требует путь' >&2
        exit 2
      }
      E2E_BIN=$1
      ;;
    -k | --keep) E2E_KEEP=1 ;;
    --skip-multi) E2E_SKIP_MULTI=1 ;;
    -h | --help)
      usage
      exit 0
      ;;
    *)
      printf 'неизвестный аргумент: %s\n' "$1" >&2
      usage >&2
      exit 2
      ;;
  esac
  shift
done

e2e_init || exit 2

# ── Сценарии ──

# Спавн и геометрия: мастер 55%, стопка 45% справа, ряды поровну.
t_spawn_geometry() {
  e2e_spawn_until 1 1 || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "n=1: мастер — единственное окно"
  e2e_check_rect "$(e2e_app 1)" x 0 2 "n=1: x"
  e2e_check_rect "$(e2e_app 1)" width 1280 2 "n=1: ширина"
  e2e_check_rect "$(e2e_app 1)" height 720 2 "n=1: высота"

  e2e_spawn_until 2 2 || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "n=2: мастер — новое окно"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 1)" "n=2: стопка"
  e2e_check_eq "$(e2e_stack_layout)" none "n=2: layout стопки (плоский канон)"
  e2e_check_rect "$(e2e_app 2)" x 0 2 "n=2: мастер x"
  e2e_check_rect "$(e2e_app 2)" width 704 2 "n=2: мастер ширина (55%)"
  e2e_check_rect "$(e2e_app 2)" height 720 2 "n=2: мастер высота"
  e2e_check_rect "$(e2e_app 1)" x 704 2 "n=2: стопка x"
  e2e_check_rect "$(e2e_app 1)" width 576 2 "n=2: стопка ширина (45%)"
  e2e_check_rect "$(e2e_app 1)" height 720 2 "n=2: стопка высота"

  e2e_spawn_until 3 3 || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 3)" "n=3: мастер — новое окно"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "n=3: порядок стопки сверху вниз"
  e2e_check_eq "$(e2e_leaf_count)" 3 "n=3: окон на столе"
  e2e_check_rect "$(e2e_app 3)" width 704 2 "n=3: мастер ширина"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "n=3: верх стопки x"
  e2e_check_rect "$(e2e_app 2)" y 0 2 "n=3: верх стопки y"
  e2e_check_rect "$(e2e_app 2)" width 576 2 "n=3: верх стопки ширина"
  e2e_check_rect "$(e2e_app 2)" height 360 2 "n=3: верх стопки высота"
  e2e_check_rect "$(e2e_app 1)" y 360 2 "n=3: низ стопки y"
  e2e_check_rect "$(e2e_app 1)" height 360 2 "n=3: низ стопки высота"
}

# Смерть мастера: n=3 → n=2 (новый мастер из вершины стопки),
# затем n=2 → n=1 (singleton распускается, окно во весь стол).
t_master_close() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  e2e_close_app "$(e2e_app 3)" || return 1
  e2e_wait_leaf 2 || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "n=3→2: мастер — вершина стопки"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 1)" "n=3→2: стопка"
  e2e_check_eq "$(e2e_stack_layout)" none "n=3→2: layout стопки (плоский канон)"
  e2e_check_rect "$(e2e_app 2)" width 704 2 "n=3→2: мастер ширина"

  e2e_close_app "$(e2e_app 2)" || return 1
  e2e_wait_leaf 1 || return 1
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "n=2→1: мастер — выжившее окно"
  e2e_check_rect "$(e2e_app 1)" x 0 2 "n=2→1: x"
  e2e_check_rect "$(e2e_app 1)" width 1280 2 "n=2→1: окно во всю ширину"
  e2e_check_rect "$(e2e_app 1)" height 720 2 "n=2→1: окно во всю высоту"
}

# Закрытие обычного окна стопки — слепой путь: Sway сам переразложил
# splitv, демону не нужен GET_TREE. Верх стопки держит `_s`: его смерть
# выбрасывает снимок (метку пришлось бы перевешивать), но тоже без
# чтения дерева. Следующий спавн идёт честным путём.
t_close_fast() {
  local log=$E2E_DAEMON_LOG lines evs n mid top after slice
  for n in 1 2 3 4 5 6 7 8 9 10; do
    e2e_spawn_until "$n" "$n" || return 1
  done
  e2e_wait_master "$(e2e_app 10)" || return 1
  e2e_settle 0.3

  log_has() {
    E2E_CHECKS=$((E2E_CHECKS + 1))
    if grep -q -- "$1" <<<"$2"; then
      e2e_pass "$3"
    else
      e2e_fail "$3: нет '$1'"
    fi
  }
  log_lacks() {
    E2E_CHECKS=$((E2E_CHECKS + 1))
    if grep -q -- "$1" <<<"$2"; then
      e2e_fail "$3: найден '$1'"
    else
      e2e_pass "$3"
    fi
  }
  # Только тело обработчика одного close: от "ev: close" до его
  # "ev-time: close". Watchdog-чтения в этот интервал попасть не могут
  # (демон однопоточный), поэтому проверка детерминированная.
  handler_slice() {
    awk '
      /^ev: close id=/ { buf = ""; inb = 1 }
      inb { buf = buf $0 ORS }
      /^ev-time: close id=/ { if (inb) { printf "%s", buf; exit } }
    ' <<<"$1"
  }

  # Середина стопки: обычное окно, не `_s` и не мастер.
  mid=$(e2e_stack_apps | tr ' ' '\n' | sed -n '5p')
  if [ -z "$mid" ]; then
    e2e_fail "close_fast: не нашлось среднего окна стопки"
    return 1
  fi
  lines=$(wc -l <"$log")
  evs=$(e2e_ev_count close)
  e2e_close_app "$mid" || return 1
  e2e_wait_ev close "$evs" || return 1
  e2e_wait_leaf 9 || return 1
  after=$(tail -n +$((lines + 1)) "$log")
  slice=$(handler_slice "$after")

  log_has 'close-fast:' "$slice" "close: слепой путь"
  log_lacks 'tree: read' "$slice" "close: без GET_TREE"
  log_lacks 'retile:' "$slice" "close: без полного ретайла"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 10)" "close: мастер не тронут"
  e2e_check_eq "$(e2e_leaf_count)" 9 "close: окон на столе"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 9) $(e2e_app 8) $(e2e_app 7) $(e2e_app 6) $(e2e_app 4) $(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" \
    "close: порядок стопки без среднего"
  e2e_check_rect "$(e2e_app 10)" width 704 2 "close: ширина мастера"
  e2e_check_eq "$(e2e_stack_layout)" splitv "close: layout стопки"

  # Верх стопки — держатель `_s`.
  top=$(e2e_stack_apps | cut -d' ' -f1)
  lines=$(wc -l <"$log")
  evs=$(e2e_ev_count close)
  e2e_close_app "$top" || return 1
  e2e_wait_ev close "$evs" || return 1
  e2e_wait_leaf 8 || return 1
  after=$(tail -n +$((lines + 1)) "$log")
  slice=$(handler_slice "$after")
  log_has 'close-fast:' "$slice" "close верха: слепой путь"
  log_lacks 'tree: read' "$slice" "close верха: без GET_TREE"
  log_lacks 'retile:' "$slice" "close верха: без полного ретайла"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 10)" "close верха: мастер не тронут"
  e2e_check_rect "$(e2e_app 10)" width 704 2 "close верха: ширина мастера"
  e2e_check_eq "$(e2e_stack_layout)" splitv "close верха: layout стопки"

  # Снимок выброшен: спавн идёт полным путём, но канон держит.
  e2e_spawn_until 11 9 || return 1
  e2e_wait_master "$(e2e_app 11)" || return 1
  e2e_check_eq "$(e2e_leaf_count)" 9 "spawn после close: окон на столе"
  e2e_check_rect "$(e2e_app 11)" width 704 2 "spawn после close: ширина мастера"
  e2e_check_eq "$(e2e_stack_layout)" splitv "spawn после close: layout стопки"

  # Снимок восстановлен ретайлом — следующее закрытие снова слепое.
  mid=$(e2e_stack_apps | tr ' ' '\n' | sed -n '4p')
  lines=$(wc -l <"$log")
  evs=$(e2e_ev_count close)
  e2e_close_app "$mid" || return 1
  e2e_wait_ev close "$evs" || return 1
  e2e_wait_leaf 8 || return 1
  after=$(tail -n +$((lines + 1)) "$log")
  slice=$(handler_slice "$after")
  log_has 'close-fast:' "$slice" "close после spawn: слепой путь"
  log_lacks 'tree: read' "$slice" "close после spawn: без GET_TREE"
  log_lacks 'retile:' "$slice" "close после spawn: без полного ретайла"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 11)" "close после spawn: мастер не тронут"
  e2e_check_rect "$(e2e_app 11)" width 704 2 "close после spawn: ширина мастера"

  # Смерть мастера — тоже слепой путь: новый мастер — верх стопки,
  # структурная пачка предсказуема, GET_TREE не нужен.
  lines=$(wc -l <"$log")
  evs=$(e2e_ev_count close)
  e2e_close_app "$(e2e_app 11)" || return 1
  e2e_wait_ev close "$evs" || return 1
  e2e_wait_leaf 7 || return 1
  after=$(tail -n +$((lines + 1)) "$log")
  slice=$(handler_slice "$after")
  log_has 'death-fast:' "$slice" "close мастера: слепой путь"
  log_lacks 'tree: read' "$slice" "close мастера: без GET_TREE"
  log_lacks 'retile:' "$slice" "close мастера: без полного ретайла"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 10)" \
    "close мастера: мастер — верх стопки"
  e2e_check_rect "$(e2e_app 10)" width 704 2 "close мастера: ширина мастера"
  e2e_check_eq "$(e2e_stack_layout)" splitv "close мастера: layout стопки"
}

# Мастер ушёл в скретчпад: вершина стопки сразу становится мастером,
# стопка остаётся справа, а не растягивается на весь экран.
t_master_scratchpad() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1

  e2e_focus_app "$(e2e_app 4)" || return 1
  swaymsg 'move scratchpad' >/dev/null 2>&1 || true
  e2e_wait_leaf 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 3)" \
    "scratchpad: новый мастер — вершина стопки"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "scratchpad: порядок стопки"
  e2e_wait_stack_layout splitv || return 1
  e2e_check_eq "$(e2e_stack_layout)" splitv "scratchpad: layout стопки"
  e2e_check_rect "$(e2e_app 3)" x 0 2 "scratchpad: мастер x"
  e2e_check_rect "$(e2e_app 3)" width 704 2 "scratchpad: мастер ширина"
  e2e_check_rect "$(e2e_app 3)" height 720 2 "scratchpad: мастер высота"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "scratchpad: стопка x"
  e2e_check_rect "$(e2e_app 2)" width 576 2 "scratchpad: стопка ширина"
  e2e_check_rect "$(e2e_app 2)" height 360 2 "scratchpad: верх стопки высота"
  e2e_check_rect "$(e2e_app 1)" y 360 2 "scratchpad: низ стопки y"

  # Возврат из скретчпада: окно плавающее, раскладка не меняется.
  swaymsg 'scratchpad show' >/dev/null 2>&1 || true
  e2e_settle
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 3)" \
    "scratchpad show: мастер не изменился"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "scratchpad show: стопка не изменилась"
}

# Fullscreen-спавн: Sway применяет for_window до focus, а swap переносит
# fullscreen_mode на второй контейнер. Демон обязан не трогать стол, пока
# окно в fullscreen, сохранить канон под ним и промоутировать окно после
# выхода из режима.
t_fullscreen() {
  local photo='sms-fullscreen-photo' master stack
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  master=$(e2e_app 4)
  stack="$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)"
  e2e_check_eq "$(e2e_master_app)" "$master" "fullscreen: исходный мастер"

  foot -a "$photo" -e sleep 3600 >/dev/null 2>&1 &
  E2E_FOOT_PIDS+=("$!")
  e2e_wait_app "$photo" || return 1
  e2e_settle 0.6

  e2e_check_eq "$(e2e_app_json_any "$photo" | jq -r '.fullscreen_mode')" 1 \
    "fullscreen: фото во весь экран"
  e2e_check_eq "$(e2e_master_app)" "$master" \
    "fullscreen: мастер не переехал"
  # fullscreen-лист Sway временно держит в дереве стола, поэтому из
  # списка не-мастеров его исключаем; порядок остальных не должен
  # измениться.
  e2e_check_eq "$(e2e_stack_apps | tr ' ' '\n' |
    grep -v "^$photo$" | paste -sd ' ' -)" "$stack" \
    "fullscreen: стопка не изменилась"
  e2e_check_eq "$(e2e_app_json_any "$master" | jq -r '.fullscreen_mode')" 0 \
    "fullscreen: режим не утёк на мастера"
  e2e_check_eq "$(e2e_app_json_any "$(e2e_app 3)" | jq -r '.fullscreen_mode')" 0 \
    "fullscreen: режим не утёк на вершину стопки"

  e2e_close_app "$photo" || return 1
  e2e_wait_master "$master" || return 1
  e2e_check_eq "$(e2e_master_app)" "$master" \
    "fullscreen close: мастер прежний"
  e2e_check_eq "$(e2e_stack_apps)" "$stack" \
    "fullscreen close: стопка прежняя"
  e2e_wait_stack_layout splitv || return 1
  e2e_check_eq "$(e2e_stack_layout)" splitv \
    "fullscreen close: layout splitv"
  e2e_wait_rect "$master" width 704 2 "fullscreen close: мастер 55%"

  # Выход из режима: отложенный спавн промоутируется одним swap'ом,
  # прежний мастер встаёт наверх стопки.
  foot -a "$photo" -e sleep 3600 >/dev/null 2>&1 &
  E2E_FOOT_PIDS+=("$!")
  e2e_wait_app "$photo" || return 1
  e2e_settle 0.6
  e2e_check_eq "$(e2e_app_json_any "$photo" | jq -r '.fullscreen_mode')" 1 \
    "fullscreen exit: фото снова fullscreen"
  swaymsg fullscreen disable >/dev/null 2>&1 || true
  e2e_wait_master "$photo" || return 1
  e2e_check_eq "$(e2e_master_app)" "$photo" \
    "fullscreen exit: спавн стал мастером"
  e2e_check_eq "$(e2e_stack_apps)" "$master $(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" \
    "fullscreen exit: прежний мастер наверху стопки"
  e2e_wait_stack_layout splitv || return 1
  e2e_check_eq "$(e2e_stack_layout)" splitv \
    "fullscreen exit: layout splitv"
  e2e_wait_rect "$photo" width 704 2 "fullscreen exit: мастер 55%"
}

# Зум: move left на окне стопки делает его мастером, move right
# возвращает прежний порядок. Проверяем низ и вершину стопки.
t_zoom() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_move left
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "зум низа: мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 3)" \
    "зум низа: порядок стопки"
  e2e_move right
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "возврат низа: порядок восстановлен"

  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move left
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "зум вершины: мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3) $(e2e_app 1)" \
    "зум вершины: порядок стопки"
  e2e_move right
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "возврат вершины: порядок восстановлен"
}

# Канон n=2 — два прямых соседа без обёртки стопки. Оба направления
# (master->stack и stack->master) должны менять окна местами нативным
# горизонтальным swap, без промежуточного полноэкранного splitv.
t_n2_swap() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_stack_layout)" none "n=2 swap: плоский канон"

  # мастер -> стопка
  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move right
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "n=2: мастер->стопка"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2)" "n=2: стопка после swap"
  e2e_check_eq "$(e2e_stack_layout)" none "n=2: layout после swap"
  e2e_check_rect "$(e2e_app 1)" x 0 2 "n=2: мастер x после swap"
  e2e_check_rect "$(e2e_app 1)" width 704 2 "n=2: мастер ширина после swap"
  e2e_check_rect "$(e2e_app 1)" height 720 2 "n=2: мастер высота после swap"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "n=2: стопка x после swap"
  e2e_check_rect "$(e2e_app 2)" width 576 2 "n=2: стопка ширина после swap"
  e2e_check_rect "$(e2e_app 2)" height 720 2 "n=2: стопка высота после swap"

  # стопка -> мастер: возврат
  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move left
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "n=2: стопка->мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 1)" "n=2: стопка после возврата"
  e2e_check_eq "$(e2e_stack_layout)" none "n=2: layout после возврата"
  e2e_check_rect "$(e2e_app 2)" x 0 2 "n=2: мастер x после возврата"
  e2e_check_rect "$(e2e_app 2)" width 704 2 "n=2: мастер ширина после возврата"
  e2e_check_rect "$(e2e_app 1)" x 704 2 "n=2: стопка x после возврата"
  e2e_check_rect "$(e2e_app 1)" width 576 2 "n=2: стопка ширина после возврата"
}

# Мастер ушёл в скретчпад (n=2 -> 1), затем спавн: выжившее окно
# становится стопкой, новое — мастером, оба прямые соседи. Регрессия
# на «стол схлопнулся в вертикальный стек» после spawn.
t_scratch_spawn() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1

  e2e_focus_app "$(e2e_app 2)" || return 1
  swaymsg 'move scratchpad' >/dev/null 2>&1 || true
  e2e_wait_leaf 1 || return 1
  e2e_wait_master "$(e2e_app 1)" || return 1

  e2e_spawn_until 3 2 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 3)" \
    "скретчпад+spawn: новое окно — мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 1)" \
    "скретчпад+spawn: выжившее окно — стопка"
  e2e_check_eq "$(e2e_stack_layout)" none \
    "скретчпад+spawn: плоский канон n=2"
  e2e_check_rect "$(e2e_app 3)" x 0 2 "скретчпад+spawn: мастер x"
  e2e_check_rect "$(e2e_app 3)" width 704 2 "скретчпад+spawn: мастер ширина"
  e2e_check_rect "$(e2e_app 3)" height 720 2 "скретчпад+spawn: мастер высота"
  e2e_check_rect "$(e2e_app 1)" x 704 2 "скретчпад+spawn: стопка x"
  e2e_check_rect "$(e2e_app 1)" width 576 2 "скретчпад+spawn: стопка ширина"
  e2e_check_rect "$(e2e_app 1)" height 720 2 "скретчпад+spawn: стопка высота"
}

# Спавн с for_window: окно сначала фокусируется на текущем столе
# (window::new + focus), затем правило уводит его на стол 2. Пачка для
# стола снимка срывается частично: команды с workspace-гвардом не
# матчатся, а команды по con_id старого мастера матчатся. Демон обязан
# при отказе обойти ВСЕ столы сразу и вернуть эхо собственных move;
# иначе watchdog лечит стол 1 позже и пишет «дрейф структуры».
t_spawn_away() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1

  e2e_spawn 3 || return 1
  e2e_wait_app_ws "$(e2e_app 3)" 2 || return 1
  e2e_settle 0.3

  e2e_check_eq "$(e2e_leaf_count 1)" 2 "чужой стол: окон на столе 1"
  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 2)" "чужой стол: мастер стола 1"
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 1)" "чужой стол: стопка стола 1"
  e2e_check_eq "$(e2e_stack_layout 1)" none "чужой стол: плоский канон стола 1"
  e2e_check_eq "$(e2e_leaf_count 2)" 1 "чужой стол: окон на столе 2"
  e2e_check_eq "$(e2e_master_app 2)" "$(e2e_app 3)" \
    "чужой стол: новичок — мастер своего стола"

  if grep -q 'дрейф структуры' "$E2E_DAEMON_LOG"; then
    E2E_CHECKS=$((E2E_CHECKS + 1))
    e2e_fail "чужой стол: watchdog лечил дрейф — полный reconcile не сработал"
  else
    E2E_CHECKS=$((E2E_CHECKS + 1))
    e2e_pass "чужой стол: watchdog не понадобился"
  fi
}

# Крайние движения мастера: up отправляет мастера наверх стопки и
# поднимает её вершину; down — вниз (мастером становится низ стопки).
t_edge_moves() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  e2e_focus_app "$(e2e_app 3)" || return 1
  e2e_move up
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "move up: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3) $(e2e_app 1)" \
    "move up: мастер ушёл наверх стопки"

  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move down
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "move down: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3) $(e2e_app 2)" \
    "move down: мастер ушёл вниз стопки"

  # n=4: прежний порядок стопки должен сохраниться вокруг старого
  # мастера — флип переставляет её окна swap'ами, а не серией move.
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 1) $(e2e_app 3) $(e2e_app 2)" \
    "n=4 спавн: порядок стопки"

  e2e_focus_app "$(e2e_app 4)" || return 1
  e2e_move up
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "n=4 move up: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 4) $(e2e_app 3) $(e2e_app 2)" \
    "n=4 move up: прежний мастер сверху, порядок сохранён"

  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_move down
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "n=4 move down: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 4) $(e2e_app 3) $(e2e_app 1)" \
    "n=4 move down: прежний мастер внизу, порядок сохранён"
}

# Прямые движения окна стопки: внутренний up/down — swap соседей,
# край стопки — swap с мастером без `_p`, move right — зум с `_p` на
# старом мастере. Всё одним пакетом, без нативного move и развала
# стопки на промежуточные кадры.
t_stack_moves() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" "стопка: старт"

  local wsid mark_s mark_p log=$E2E_DAEMON_LOG lines
  wsid=$(e2e_ws_id)
  mark_s="_s$wsid"
  mark_p="_p$wsid"
  lines=$(wc -l <"$log")

  # ── внутренние swap'ы ──
  e2e_focus_app "$(e2e_app 3)" || return 1
  e2e_direct_move down
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 2) $(e2e_app 3) $(e2e_app 1)" "стопка: верх вниз"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" "стопка: мастер при сдвиге"
  e2e_check_true "$(grep -qw "$mark_s" <<<"$(e2e_app_marks "$(e2e_app 2)")" \
    && echo true)" "стопка: _s на новом верхе"

  e2e_focus_app "$(e2e_app 3)" || return 1
  e2e_direct_move up
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" "стопка: верх обратно"

  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_direct_move up
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 1) $(e2e_app 2)" "стопка: низ на шаг вверх"
  e2e_check_true "$(grep -qw "$mark_s" <<<"$(e2e_app_marks "$(e2e_app 3)")" \
    && echo true)" "стопка: _s не съехал при внутреннем swap"

  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_direct_move down
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" "стопка: низ обратно"

  # ── край стопки ──
  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_direct_move down
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 4)" \
    "стопка down: прежний мастер на дне"
  e2e_check_true "$(grep -qw "$mark_s" <<<"$(e2e_app_marks "$(e2e_app 3)")" \
    && echo true)" "стопка down: _s остался на верхе"
  e2e_check_true "$(! grep -qw "$mark_p" \
    <<<"$(e2e_app_marks "$(e2e_app 1)")" && echo true)" \
    "стопка down: без памяти зума"

  e2e_focus_app "$(e2e_app 4)" || return 1
  e2e_direct_move up
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 4) $(e2e_app 2)" \
    "стопка: прежний мастер на шаг вверх"

  e2e_focus_app "$(e2e_app 3)" || return 1
  e2e_direct_move up
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 1) $(e2e_app 4) $(e2e_app 2)" \
    "стопка up: прежний мастер наверху"
  e2e_check_true "$(grep -qw "$mark_s" <<<"$(e2e_app_marks "$(e2e_app 1)")" \
    && echo true)" "стопка up: _s на прежнем мастере"
  e2e_check_true "$(! grep -qw "$mark_p" \
    <<<"$(e2e_app_marks "$(e2e_app 3)")" && echo true)" \
    "стопка up: новый мастер без _p"

  # ── move right без правого выхода: точный зум ──
  e2e_focus_app "$(e2e_app 4)" || return 1
  e2e_direct_move right
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 1) $(e2e_app 3) $(e2e_app 2)" \
    "right: прежний мастер в свой слот"
  e2e_check_true "$(grep -qw "$mark_p" <<<"$(e2e_app_marks "$(e2e_app 3)")" \
    && echo true)" "right: у прежнего мастера _p"
  e2e_check_true "$(grep -qw "$mark_s" <<<"$(e2e_app_marks "$(e2e_app 1)")" \
    && echo true)" "right: _s остался на верхе"

  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_direct_move right
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 4) $(e2e_app 3) $(e2e_app 2)" \
    "right с верха: прежний мастер наверх"
  e2e_check_true "$(grep -qw "$mark_p" <<<"$(e2e_app_marks "$(e2e_app 4)")" \
    && echo true)" "right с верха: _p на прежнем мастере"
  e2e_check_true "$(grep -qw "$mark_s" <<<"$(e2e_app_marks "$(e2e_app 4)")" \
    && echo true)" "right с верха: _s на прежнем мастере"

  local after
  after=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'край стопки' <<<"$after" && echo true)" \
    "стопка: прямой край"
  e2e_check_true "$(grep -q 'сдвиг стопки' <<<"$after" && echo true)" \
    "стопка: прямой внутренний сдвиг"
  e2e_check_true "$(grep -q 'прямой зум' <<<"$after" && echo true)" \
    "стопка: прямой зум"
  e2e_check_true "$(! grep -q 'cmd: .*] move \(up\|down\|right\)' <<<"$after" \
    && echo true)" "стопка: нативных move нет"
}

# n=2: после move up Sway оставляет окно стопки в однослойной обёртке
# (splith внутри splitv). Флип обязан видеть такую обёртку насквозь —
# иначе up на мастере молча ничего не делает, а down работает.
t_n2_edges() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1

  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move up
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 1)" "n=2 move up: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2)" \
    "n=2 move up: мастер ушёл в стопку"
  e2e_check_eq "$(e2e_stack_layout)" none "n=2 move up: плоский канон"

  e2e_focus_app "$(e2e_app 1)" || return 1
  e2e_move down
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "n=2 move down: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 1)" \
    "n=2 move down: мастер ушёл в стопку"
}

# Без выхода справа move right на мастере — ротация: мастер уходит
# наверх стопки, её вершина становится мастером.
t_master_right_rotates() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  e2e_focus_app "$(e2e_app 3)" || return 1
  e2e_move right
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" "ротация: новый мастер"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3) $(e2e_app 1)" \
    "ротация: прежний мастер наверху стопки"
}

# Стопка в tabbed: спавн перестраивает её в splitv (иначе новое окно
# получило бы вертикальный «мастер»), смерть мастера работает как обычно.
t_tabbed_stack() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  e2e_focus_app "$(e2e_app 2)" || return 1
  swaymsg 'layout tabbed' >/dev/null 2>&1 || true
  e2e_wait_stack_layout tabbed || return 1
  e2e_check_eq "$(e2e_stack_layout)" tabbed "tabbed: стопка переключена"

  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" "tabbed: новое окно — мастер"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" "tabbed: стопка после спавна"
  e2e_wait_stack_layout splitv || return 1
  e2e_check_eq "$(e2e_stack_layout)" splitv "tabbed: стопка снова splitv"

  e2e_close_app "$(e2e_app 4)" || return 1
  e2e_wait_leaf 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 3)" "tabbed: мастер после close"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "tabbed: стопка после close"
}

# Имена workspace: длинные, с пробелами/спецсимволами/UTF-8 и за
# пределом WSNAME_MAX — спавн всё равно даёт канонический layout.
t_long_names() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1

  local name1='dev workspace with spaces : and / dashes - and UTF-8 рабочий'
  e2e_rename_ws "$name1" || return 1
  e2e_check_eq "$(e2e_current_ws)" "$name1" "имя со спецсимволами сохранено"
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "спецсимволы: порядок стопки"

  local name2
  name2=$(printf 'x%.0s' $(seq 1 120))
  e2e_rename_ws "$name2" || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" ">WSNAME_MAX: порядок стопки"
  e2e_check_eq "$(e2e_stack_layout)" splitv ">WSNAME_MAX: layout стопки"

  local name3
  name3=$(printf 'y%.0s' $(seq 1 96))
  e2e_rename_ws "$name3" || return 1
  e2e_spawn_until 5 5 || return 1
  e2e_wait_master "$(e2e_app 5)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 4) $(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" \
    "ровно WSNAME_MAX: порядок стопки"
  e2e_check_eq "$(e2e_stack_layout)" splitv "ровно WSNAME_MAX: layout стопки"
}

# Второй выход: move right из стопки уносит окно на соседний выход
# мастером; повторный move right — no-op; move left возвращает его
# мастером на исходный стол.
t_multi_output() {
  local out ws2
  out=$(e2e_create_output) || return 1
  ws2=$(swaymsg -t get_workspaces -r 2>/dev/null |
    jq -r --arg o "$out" \
      '[.[] | select(.output == $o)][0].name // empty' 2>/dev/null)
  if [ -z "$ws2" ]; then
    e2e_fail "не удалось определить workspace на выходе '$out'"
    return 1
  fi

  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move right
  e2e_wait_app_ws "$(e2e_app 2)" "$ws2" || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 3)" \
    "move right: мастер на исходном столе"
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 1)" \
    "move right: стопка на исходном столе"
  e2e_check_eq "$(e2e_master_app "$ws2")" "$(e2e_app 2)" \
    "move right: окно стало мастером на втором выходе"

  e2e_move right
  e2e_check_eq "$(e2e_app_ws_name "$(e2e_app 2)")" "$ws2" \
    "повторный move right: окно осталось на втором выходе"

  e2e_move left
  e2e_wait_app_ws "$(e2e_app 2)" 1 || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 2)" \
    "move left: окно вернулось мастером"
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 3) $(e2e_app 1)" \
    "move left: прежний мастер ушёл наверх стопки"
}

# Повторные move up без перефокуса — как при удержании бинда: фокус
# остаётся на прежнем мастере, Sway вытаскивает его из стопки, а демон
# обязан вернуть долю 55/45. Раньше fallback-ветка edge_break не слала
# resize, и ширина мастера сползала 704 → 674 (52.6%).
t_proportion_stability() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_wait_rect "$(e2e_app 4)" width 704 2 "пропорции: старт 55%"

  e2e_focus_app "$(e2e_app 4)" || return 1
  local i cur
  for ((i = 0; i < 10; i++)); do
    e2e_move up
    e2e_settle 0.05
    cur=$(e2e_master_app)
    if [ -z "$cur" ]; then
      e2e_fail "пропорции up #$((i + 1)): мастер не найден"
      return 1
    fi
    e2e_wait_rect "$cur" width 704 2 "up #$((i + 1)): мастер 55%"
  done
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" \
    "up x10: прежний мастер вернулся в слот"

  # Вниз без перефокуса: мастер уходит в дно стопки и остаётся
  # фокусным; доля не должна меняться ни на одном шаге.
  e2e_focus_app "$(e2e_master_app)" || return 1
  for ((i = 0; i < 4; i++)); do
    e2e_move down
    e2e_settle 0.05
    cur=$(e2e_master_app)
    if [ -z "$cur" ]; then
      e2e_fail "пропорции down #$((i + 1)): мастер не найден"
      return 1
    fi
    e2e_wait_rect "$cur" width 704 2 "down #$((i + 1)): мастер 55%"
    e2e_focus_app "$cur" || return 1
  done
}

# Тот же инвариант для перехваченного direct-флипа: бинды демон
# подменяет в runtime, окно мастера меняется swap'ами без нативного
# move. Нажатия идут без перефокуса, поэтому чётные/нечётные шаги
# чередуют direct-флип и нативный fallback — оба обязаны держать 55%.
t_proportion_direct() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_wait_rect "$(e2e_app 4)" width 704 2 "direct: старт 55%"

  e2e_focus_app "$(e2e_app 4)" || return 1
  local i cur log=$E2E_DAEMON_LOG lines direct=0
  lines=$(wc -l <"$log")
  for ((i = 0; i < 10; i++)); do
    wtype -M logo -M shift -k Up -m shift -m logo
    e2e_settle 0.08
    cur=$(e2e_master_app)
    if [ -z "$cur" ]; then
      e2e_fail "direct up #$((i + 1)): мастер не найден"
      return 1
    fi
    e2e_wait_rect "$cur" width 704 2 "direct up #$((i + 1)): мастер 55%"
    tail -n +$((lines + 1)) "$log" | grep -q 'прямой флип' && direct=$((direct + 1))
    lines=$(wc -l <"$log")
  done
  e2e_check_true "$([ "$direct" -gt 0 ] && echo true)" \
    "direct up: хотя бы один шаг прошёл прямым флипом"
}


# Кросс-выходные перемещения по одному окну: за шаг выход меняет ровно
# одно окно, второй стол не пересобирается пачкой и не теряет соседей.
# Три окна стопки уходят вправо (4→3→2→1), затем возвращаются (1→2→3→4).
t_multi_output_single_step() {
  local out ws2 app n1 n2
  out=$(e2e_create_output) || return 1
  ws2=$(swaymsg -t get_workspaces -r 2>/dev/null |
    jq -r --arg o "$out" \
      '[.[] | select(.output == $o)][0].name // empty' 2>/dev/null)
  if [ -z "$ws2" ]; then
    e2e_fail "не удалось определить workspace на выходе '$out'"
    return 1
  fi

  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1

  e2e_spawn_on 10 "$ws2" || return 1
  e2e_spawn_on 11 "$ws2" || return 1
  e2e_wait_master "$(e2e_app 11)" "$ws2" || return 1

  e2e_switch_ws 1 || return 1

  for app in 3 2 1; do
    n1=$(e2e_leaf_count 1)
    n2=$(e2e_leaf_count "$ws2")
    e2e_focus_app "$(e2e_app "$app")" || return 1
    e2e_move right
    e2e_wait_app_ws "$(e2e_app "$app")" "$ws2" || return 1
    e2e_wait_leaf_ws 1 $((n1 - 1)) || return 1
    e2e_wait_leaf_ws "$ws2" $((n2 + 1)) || return 1
    e2e_check_eq "$(e2e_leaf_count 1)" $((n1 - 1)) \
      "right app$app: исходный стол ровно -1"
    e2e_check_eq "$(e2e_leaf_count "$ws2")" $((n2 + 1)) \
      "right app$app: правый стол ровно +1"
    e2e_wait_master "$(e2e_app "$app")" "$ws2" || return 1
    e2e_wait_rect "$(e2e_app "$app")" width 704 2 \
      "right app$app: мастер 55% на правом выходе"
  done

  for app in 1 2 3; do
    n1=$(e2e_leaf_count 1)
    n2=$(e2e_leaf_count "$ws2")
    e2e_focus_app "$(e2e_app "$app")" || return 1
    e2e_move left
    e2e_wait_app_ws "$(e2e_app "$app")" 1 || return 1
    e2e_wait_leaf_ws 1 $((n1 + 1)) || return 1
    e2e_wait_leaf_ws "$ws2" $((n2 - 1)) || return 1
    e2e_check_eq "$(e2e_leaf_count 1)" $((n1 + 1)) \
      "left app$app: исходный стол ровно +1"
    e2e_check_eq "$(e2e_leaf_count "$ws2")" $((n2 - 1)) \
      "left app$app: правый стол ровно -1"
    e2e_wait_master "$(e2e_app "$app")" 1 || return 1
    e2e_wait_rect "$(e2e_app "$app")" width 704 2 \
      "left app$app: мастер 55% на исходном выходе"
  done

  e2e_check_eq "$(e2e_leaf_count 1)" 4 "финал: исходный стол восстановлен"
  e2e_check_eq "$(e2e_leaf_count "$ws2")" 2 "финал: правый стол восстановлен"
  e2e_check_eq "$(e2e_master_app "$ws2")" "$(e2e_app 11)" \
    "финал: мастер правого стола"
}

# Свап центра при drag за заголовок: Sway's finalize_move зовёт
# container_swap без единого события. Watchdog (WATCHDOG_MS) обязан
# привести метки и долю 55/45 сразу после drop, не дожидаясь
# следующего move. Проверяем оба направления: стопка→мастер и
# мастер→стопка.
t_drag_center() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  # app2 (верх стопки) → центр мастера app3
  e2e_drag_center "$(e2e_app 2)" "$(e2e_app 3)" || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_wait_rect "$(e2e_app 2)" x 0 2 "drag стопка→мастер: мастер x"
  e2e_wait_rect "$(e2e_app 2)" width 704 2 "drag стопка→мастер: мастер 55%"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" \
    "drag стопка→мастер: мастер — перетащенное окно"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3) $(e2e_app 1)" \
    "drag стопка→мастер: порядок стопки"
  e2e_check_eq "$(e2e_leaf_count)" 3 "drag стопка→мастер: окон на столе"
  e2e_check_rect "$(e2e_app 2)" x 0 2 "drag стопка→мастер: мастер x"
  e2e_check_rect "$(e2e_app 2)" width 704 2 "drag стопка→мастер: мастер 55%"
  e2e_check_rect "$(e2e_app 3)" x 704 2 "drag стопка→мастер: стопка x"
  e2e_check_rect "$(e2e_app 3)" width 576 2 "drag стопка→мастер: стопка 45%"

  # app2 (мастер) → центр app3 (верх стопки): места меняются,
  # мастером становится app3, app2 уходит наверх стопки.
  e2e_drag_center "$(e2e_app 2)" "$(e2e_app 3)" || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_wait_rect "$(e2e_app 3)" x 0 2 "drag мастер→стопка: мастер x"
  e2e_wait_rect "$(e2e_app 3)" width 704 2 "drag мастер→стопка: мастер 55%"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 3)" \
    "drag мастер→стопка: мастер — окно-цель"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "drag мастер→стопка: порядок стопки"
  e2e_check_eq "$(e2e_leaf_count)" 3 "drag мастер→стопка: окон на столе"
  e2e_check_rect "$(e2e_app 3)" x 0 2 "drag мастер→стопка: мастер x"
  e2e_check_rect "$(e2e_app 3)" width 704 2 "drag мастер→стопка: мастер 55%"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "drag мастер→стопка: стопка x"
  e2e_check_rect "$(e2e_app 2)" width 576 2 "drag мастер→стопка: стопка 45%"
}

# Свежий канон n=4 на текущем столе: мастер app4, стопка [3,2,1].
drag_reset4() {
  local n app
  for n in 1 2 3 4; do
    app=$(e2e_app "$n")
    if [ -n "$(e2e_app_json_any "$app")" ]; then
      e2e_close_app "$app" || return 1
    fi
  done
  e2e_wait_leaf 0 || return 1
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1
  return 0
}

# Краевые drag: нативное дерево Sway зависит от точки броска, демон
# канонизирует его по DFS. Проверяем левый край мастера, правый край
# мастера, правый и нижний край стопки, а также бросок на центр
# соседнего окна стопки (вставка между окнами). После каждого броска
# _m в слоте 0, _s на вершине, 55/45.
t_drag_edges() {
  local wsid mk_s mx my mw mh sx sw ay ah bx by bw bh

  # Левый край мастера: app2 становится мастером, app4 — вершиной стопки.
  drag_reset4 || return 1
  mx=$(e2e_app_rect "$(e2e_app 4)" x)
  my=$(e2e_app_rect "$(e2e_app 4)" y)
  mw=$(e2e_app_rect "$(e2e_app 4)" width)
  mh=$(e2e_app_rect "$(e2e_app 4)" height)
  e2e_drag_to "$(e2e_app 2)" $((mx + 4)) $((my + mh / 2)) || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_wait_stack_apps "$(e2e_app 4) $(e2e_app 3) $(e2e_app 1)" || return 1
  wsid=$(e2e_ws_id)
  mk_s="_s$wsid"
  e2e_wait_mark "$(e2e_app 4)" "$mk_s" || return 1
  e2e_wait_rect "$(e2e_app 2)" width 704 2 "drag left: мастер 55%"
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" \
    "drag left: мастер — перетащенное окно"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 4) $(e2e_app 3) $(e2e_app 1)" "drag left: порядок стопки"
  e2e_check_eq "$(e2e_leaf_count)" 4 "drag left: окон на столе"
  e2e_check_rect "$(e2e_app 2)" x 0 2 "drag left: мастер x"
  e2e_check_rect "$(e2e_app 4)" x 704 2 "drag left: стопка x"
  e2e_check_mark "$(e2e_app 4)" "$mk_s" "drag left: _s на вершине"
  e2e_check_no_mark "$(e2e_app 3)" "$mk_s" "drag left: у прежней вершины нет _s"

  # Правый край мастера: app2 — вершина стопки, мастер не меняется.
  drag_reset4 || return 1
  mx=$(e2e_app_rect "$(e2e_app 4)" x)
  my=$(e2e_app_rect "$(e2e_app 4)" y)
  mw=$(e2e_app_rect "$(e2e_app 4)" width)
  mh=$(e2e_app_rect "$(e2e_app 4)" height)
  e2e_drag_to "$(e2e_app 2)" $((mx + mw - 4)) $((my + mh / 2)) || return 1
  e2e_wait_stack_apps "$(e2e_app 2) $(e2e_app 3) $(e2e_app 1)" || return 1
  wsid=$(e2e_ws_id)
  mk_s="_s$wsid"
  e2e_wait_mark "$(e2e_app 2)" "$mk_s" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" \
    "drag right of master: мастер не сменился"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 2) $(e2e_app 3) $(e2e_app 1)" \
    "drag right of master: app2 наверху стопки"
  e2e_check_eq "$(e2e_leaf_count)" 4 "drag right of master: окон на столе"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "drag right of master: стопка x"
  e2e_check_mark "$(e2e_app 2)" "$mk_s" "drag right of master: _s на вершине"

  # Правый край стопки: app2 уходит на дно стопки.
  drag_reset4 || return 1
  sx=$(e2e_app_rect "$(e2e_app 3)" x)
  sw=$(e2e_app_rect "$(e2e_app 3)" width)
  ay=$(e2e_app_rect "$(e2e_app 2)" y)
  ah=$(e2e_app_rect "$(e2e_app 2)" height)
  e2e_drag_to "$(e2e_app 2)" $((sx + sw - 4)) $((ay + ah / 2)) || return 1
  e2e_wait_stack_apps "$(e2e_app 3) $(e2e_app 1) $(e2e_app 2)" || return 1
  wsid=$(e2e_ws_id)
  mk_s="_s$wsid"
  e2e_wait_mark "$(e2e_app 3)" "$mk_s" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" \
    "drag right of stack: мастер не сменился"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 1) $(e2e_app 2)" \
    "drag right of stack: app2 на дне стопки"
  e2e_check_eq "$(e2e_leaf_count)" 4 "drag right of stack: окон на столе"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "drag right of stack: стопка x"
  e2e_check_mark "$(e2e_app 3)" "$mk_s" "drag right of stack: _s на вершине"

  # Нижний край стопки: app2 тоже уходит на дно.
  drag_reset4 || return 1
  bx=$(e2e_app_rect "$(e2e_app 1)" x)
  by=$(e2e_app_rect "$(e2e_app 1)" y)
  bw=$(e2e_app_rect "$(e2e_app 1)" width)
  bh=$(e2e_app_rect "$(e2e_app 1)" height)
  e2e_drag_to "$(e2e_app 2)" $((bx + bw / 2)) $((by + bh - 4)) || return 1
  e2e_wait_stack_apps "$(e2e_app 3) $(e2e_app 1) $(e2e_app 2)" || return 1
  wsid=$(e2e_ws_id)
  mk_s="_s$wsid"
  e2e_wait_mark "$(e2e_app 3)" "$mk_s" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" \
    "drag bottom of stack: мастер не сменился"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 1) $(e2e_app 2)" \
    "drag bottom of stack: app2 на дне стопки"
  e2e_check_eq "$(e2e_leaf_count)" 4 "drag bottom of stack: окон на столе"
  e2e_check_rect "$(e2e_app 2)" x 704 2 "drag bottom of stack: стопка x"
  e2e_check_mark "$(e2e_app 3)" "$mk_s" "drag bottom of stack: _s на вершине"

  # Бросок вершины стопки на центр нижнего окна: Sway меняет их
  # местами; _s обязан переехать на новую вершину (app1), а не
  # остаться на брошенном app3.
  drag_reset4 || return 1
  bx=$(e2e_app_rect "$(e2e_app 1)" x)
  by=$(e2e_app_rect "$(e2e_app 1)" y)
  bw=$(e2e_app_rect "$(e2e_app 1)" width)
  bh=$(e2e_app_rect "$(e2e_app 1)" height)
  e2e_drag_to "$(e2e_app 3)" $((bx + bw / 2)) $((by + bh / 2)) || return 1
  e2e_wait_stack_apps "$(e2e_app 1) $(e2e_app 2) $(e2e_app 3)" || return 1
  wsid=$(e2e_ws_id)
  mk_s="_s$wsid"
  e2e_wait_mark "$(e2e_app 1)" "$mk_s" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 4)" \
    "drag between: мастер не сменился"
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 1) $(e2e_app 2) $(e2e_app 3)" \
    "drag between: окна поменялись местами"
  e2e_check_eq "$(e2e_leaf_count)" 4 "drag between: окон на столе"
  e2e_check_rect "$(e2e_app 1)" x 704 2 "drag between: стопка x"
  e2e_check_mark "$(e2e_app 1)" "$mk_s" "drag between: _s на новой вершине"
  e2e_check_no_mark "$(e2e_app 3)" "$mk_s" \
    "drag between: у брошенного окна нет _s"
}

# Кросс-выходной drag мастера + спавн: снимок источника не должен
# утащить новичка на чужой выход. После броска app3 — мастер правого
# стола; новый app4 на левом становится мастером, app3 остаётся справа.
t_drag_output_spawn() {
  local out ws2 ws1id ws2id mk1 mk2 sk1 sk2 ax ay ah
  out=$(e2e_create_output) || return 1
  ws2=$(swaymsg -t get_workspaces -r 2>/dev/null |
    jq -r --arg o "$out" '[.[] | select(.output == $o)][0].name // empty' 2>/dev/null)
  if [ -z "$ws2" ]; then
    e2e_fail "не удалось определить workspace на выходе '$out'"
    return 1
  fi

  e2e_spawn_on 10 "$ws2" || return 1
  e2e_spawn_on 11 "$ws2" || return 1
  e2e_wait_master "$(e2e_app 11)" "$ws2" || return 1

  e2e_switch_ws 1 || return 1
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1

  # Бросок мастера app3 на левый край правого выхода.
  ax=$(e2e_app_rect "$(e2e_app 11)" x)
  ay=$(e2e_app_rect "$(e2e_app 11)" y)
  ah=$(e2e_app_rect "$(e2e_app 11)" height)
  e2e_drag_to "$(e2e_app 3)" $((ax + 4)) $((ay + ah / 2)) || return 1
  e2e_wait_app_ws "$(e2e_app 3)" "$ws2" || return 1
  e2e_wait_master "$(e2e_app 3)" "$ws2" || return 1
  e2e_wait_stack_apps "$(e2e_app 11) $(e2e_app 10)" "$ws2" || return 1
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_wait_stack_apps "$(e2e_app 1)" || return 1

  ws1id=$(e2e_ws_id 1)
  ws2id=$(e2e_ws_id "$ws2")
  mk1="_m$ws1id"
  mk2="_m$ws2id"
  sk1="_s$ws1id"
  sk2="_s$ws2id"

  e2e_check_eq "$(e2e_leaf_count 1)" 2 "drag output: окон на левом"
  e2e_check_eq "$(e2e_leaf_count "$ws2")" 3 "drag output: окон на правом"
  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 2)" \
    "drag output: мастер левого — app2"
  e2e_check_eq "$(e2e_master_app "$ws2")" "$(e2e_app 3)" \
    "drag output: мастер правого — app3"
  e2e_check_mark "$(e2e_app 3)" "$mk2" "drag output: app3 держит _m правого"
  e2e_check_no_mark "$(e2e_app 3)" "$mk1" "drag output: у app3 нет _m левого"
  e2e_check_mark "$(e2e_app 11)" "$sk2" "drag output: _s правого на app11"

  # Новичок на левом: остаётся на левом, app3 — на правом.
  e2e_switch_ws 1 || return 1
  e2e_spawn 4 || return 1
  e2e_wait_master "$(e2e_app 4)" 1 || return 1
  e2e_wait_stack_apps "$(e2e_app 2) $(e2e_app 1)" 1 || return 1
  e2e_wait_mark "$(e2e_app 4)" "$mk1" || return 1

  e2e_check_eq "$(e2e_app_ws_name "$(e2e_app 4)")" 1 \
    "spawn after drag: новичок на левом"
  e2e_check_eq "$(e2e_app_ws_name "$(e2e_app 3)")" "$ws2" \
    "spawn after drag: app3 на правом"
  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 4)" \
    "spawn after drag: новичок — мастер левого"
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 2) $(e2e_app 1)" \
    "spawn after drag: стопка левого"
  e2e_check_eq "$(e2e_master_app "$ws2")" "$(e2e_app 3)" \
    "spawn after drag: мастер правого не уехал"
  e2e_check_eq "$(e2e_stack_apps "$ws2")" \
    "$(e2e_app 11) $(e2e_app 10)" "spawn after drag: стопка правого"
  e2e_check_mark "$(e2e_app 4)" "$mk1" \
    "spawn after drag: _m левого на новичке"
  e2e_check_no_mark "$(e2e_app 4)" "$mk2" \
    "spawn after drag: у новичка нет _m правого"
  e2e_check_no_mark "$(e2e_app 3)" "$mk1" \
    "spawn after drag: у app3 нет _m левого"
  e2e_check_mark "$(e2e_app 2)" "$sk1" \
    "spawn after drag: _s левого на app2"
  e2e_check_no_mark "$(e2e_app 2)" "$sk2" \
    "spawn after drag: у app2 нет _s правого"
}

# Перехват обычных move up/down: демон подменяет runtime-бинды,
# мастер и край стопки меняются прямым swap (без нативного move и
# промежуточного кадра), reload перехватывает заново, а конфиг юзера
# и GET_CONFIG не меняются.
t_bind_intercept() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_spawn_until 4 4 || return 1
  e2e_wait_master "$(e2e_app 4)" || return 1

  local log=$E2E_DAEMON_LOG conf_before cfg_before lines
  conf_before=$(sha256sum "$E2E_WORK/sway.conf" | awk '{print $1}')
  cfg_before=$(swaymsg -t get_config -r | sha256sum | awk '{print $1}')
  e2e_check_eq "$(grep -c 'bind: перехвачено 2' "$log")" 1 \
    "bind: перехват двух верхнеуровневых биндов"

  # мастер app4, move up → мастером становится вершина стопки app3,
  # прежний мастер уходит на её верх.
  e2e_focus_app "$(e2e_app 4)" || return 1
  lines=$(wc -l < "$log")
  wtype -M logo -M shift -k Up -m shift -m logo
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 4) $(e2e_app 2) $(e2e_app 1)" \
    "bind move up: прежний мастер наверху стопки"
  e2e_check_eq "$(e2e_stack_layout)" splitv "bind move up: layout splitv"
  local direct_log
  direct_log=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'прямой флип' <<<"$direct_log" && echo true)" \
    "bind move up: прямой флип без нативного move"
  e2e_check_true "$(grep -q 'swap container with con_id' <<<"$direct_log" \
    && echo true)" "bind move up: одна swap-пачка"
  e2e_check_true "$(grep -q 'cmd: .*] move up' <<<"$direct_log" \
    || echo true)" "bind move up: нативного move в демоне нет"

  # вершина стопки, move up → прямой swap с мастером, без нативного
  # move и промежуточной раскладки.
  e2e_focus_app "$(e2e_app 4)" || return 1
  lines=$(wc -l < "$log")
  wtype -M logo -M shift -k Up -m shift -m logo
  e2e_wait_master "$(e2e_app 4)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 1)" \
    "bind stack edge: прежний мастер наверху стопки"
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" | grep -q 'край стопки' \
    && echo true)" "bind stack edge: прямой swap края стопки"
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" \
    | grep -q 'cmd: .*\] move up' || echo true)" \
    "bind stack edge: нативного move нет"

  # reload возвращает конфиг Sway и снимает runtime-перехват; демон
  # обязан поставить его заново.
  lines=$(wc -l < "$log")
  swaymsg reload >/dev/null 2>&1 || true
  local i
  for ((i = 0; i < E2E_TRIES; i++)); do
    tail -n +$((lines + 1)) "$log" | grep -q 'bind: перехвачено 2' && break
    sleep "$E2E_POLL"
  done
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" \
    | grep -q 'bind: перехвачено 2' && echo true)" \
    "bind reload: перехват поставлен заново"

  e2e_focus_app "$(e2e_app 4)" || return 1
  lines=$(wc -l < "$log")
  wtype -M logo -M shift -k Down -m shift -m logo
  e2e_wait_master "$(e2e_app 1)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" \
    "$(e2e_app 3) $(e2e_app 2) $(e2e_app 4)" \
    "bind reload: move down после reload"
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" \
    | grep -q 'прямой флип' && echo true)" \
    "bind reload: прямой флип после reload"

  # выход демона возвращает исходные бинды.
  e2e_stop_daemon
  e2e_check_true "$(grep -q 'bind: восстановлено 2 из 2' "$log" \
    && echo true)" "bind exit: исходные бинды восстановлены"

  e2e_check_eq "$(sha256sum "$E2E_WORK/sway.conf" | awk '{print $1}')" \
    "$conf_before" "bind: sway.conf не изменён"
  e2e_check_eq "$(swaymsg -t get_config -r | sha256sum | awk '{print $1}')" \
    "$cfg_before" "bind: GET_CONFIG не изменён"
}

# Мастер при живом правом выходе: move right по канону Sway свапает
# мастера с вершиной стопки на том же столе, а правый выход не трогает.
# Окно стопки по-прежнему уезжает на выход. Проверяем оба стола и
# возврат нативного move left.
t_master_output_right() {
  local out ws2 log lines after
  out=$(e2e_create_output) || return 1
  ws2=$(swaymsg -t get_workspaces -r 2>/dev/null |
    jq -r --arg o "$out" '[.[] | select(.output == $o)][0].name // empty' 2>/dev/null)
  if [ -z "$ws2" ]; then
    e2e_fail "не удалось определить workspace на выходе '$out'"
    return 1
  fi

  # На правом выходе уже есть мастер и стопка.
  e2e_spawn_on 10 "$ws2" || return 1
  e2e_spawn_on 11 "$ws2" || return 1
  e2e_wait_master "$(e2e_app 11)" "$ws2" || return 1
  e2e_check_eq "$(e2e_stack_apps "$ws2")" "$(e2e_app 10)" \
    "правый выход: исходная стопка"

  e2e_switch_ws 1 || return 1
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 2) $(e2e_app 1)" \
    "исходный стол: стопка до move right"

  log=$E2E_DAEMON_LOG
  e2e_check_eq "$(grep -c 'bind: перехвачено 1' "$log")" 1 \
    "bind move right: перехвачен один бинд"

  # Память зума `_p` приоритетнее выхода: move left поднимает app2,
  # move right обязан вернуть прежний порядок и не трогать правый выход.
  e2e_focus_app "$(e2e_app 2)" || return 1
  e2e_move left
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 3) $(e2e_app 1)" \
    "зум: app3 ушёл в стопку"
  e2e_check_eq "$(e2e_leaf_count "$ws2")" 2 "зум: правый выход не тронут"
  e2e_focus_app "$(e2e_app 2)" || return 1
  lines=$(wc -l < "$log")
  wtype -M logo -M shift -k Right -m shift -m logo
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 2) $(e2e_app 1)" \
    "зум: move right вернул прежний порядок"
  e2e_check_eq "$(e2e_app_ws_name "$(e2e_app 2)")" 1 \
    "зум: окно осталось на исходном столе"
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" \
    | grep -q 'ctl: move right → прямой возврат зума' && echo true)" \
    "зум: прямой возврат без нативного move"
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" \
    | grep -qE 'cmd: .*] move right' || echo true)" \
    "зум: нативного move right нет"
  e2e_check_true "$(tail -n +$((lines + 1)) "$log" \
    | grep -q 'move container to output right' || echo true)" \
    "зум: переброса на выход нет"

  # Мастер move right: swap с верхом стопки на своём столе. Правый
  # выход остаётся нетронутым — это нативное поведение Sway.
  e2e_focus_app "$(e2e_app 3)" || return 1
  lines=$(wc -l < "$log")
  wtype -M logo -M shift -k Right -m shift -m logo
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 2)" \
    "master right: новый мастер — верх стопки"
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 3) $(e2e_app 1)" \
    "master right: прежний мастер наверху стопки"
  e2e_check_eq "$(e2e_leaf_count "$ws2")" 2 \
    "master right: правый выход не тронут"
  after=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'ctl: move right → прямой флип' <<<"$after" \
    && echo true)" "master right: прямой swap"
  e2e_check_true "$(grep -q 'move container to output right' <<<"$after" \
    || echo true)" "master right: переброса на выход нет"

  # Окно стопки move right: один переброс на соседний выход.
  e2e_focus_app "$(e2e_app 3)" || return 1
  lines=$(wc -l < "$log")
  wtype -M logo -M shift -k Right -m shift -m logo
  e2e_wait_app_ws "$(e2e_app 3)" "$ws2" || return 1
  e2e_wait_master "$(e2e_app 3)" "$ws2" || return 1

  e2e_check_eq "$(e2e_master_app 1)" "$(e2e_app 2)" \
    "move right: новый мастер исходного стола"
  e2e_check_eq "$(e2e_stack_apps 1)" "$(e2e_app 1)" \
    "move right: исходный стол пересобран"
  e2e_check_eq "$(e2e_leaf_count 1)" 2 "move right: окон на исходном столе"
  e2e_check_eq "$(e2e_stack_layout 1)" none "move right: плоский канон n=2"

  e2e_check_eq "$(e2e_master_app "$ws2")" "$(e2e_app 3)" \
    "move right: мастер на правом выходе"
  e2e_check_eq "$(e2e_stack_apps "$ws2")" \
    "$(e2e_app 11) $(e2e_app 10)" "move right: прежний мастер ушёл в стопку"
  e2e_check_eq "$(e2e_leaf_count "$ws2")" 3 "move right: окон на правом выходе"
  e2e_check_eq "$(e2e_stack_layout "$ws2")" splitv \
    "move right: layout правого стола"

  after=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'ctl: move right → соседний выход' <<<"$after" \
    && echo true)" "move right: демон выбрал прямой путь"
  e2e_check_true "$(grep -q 'move container to output right' <<<"$after" \
    && echo true)" "move right: один переброс на выход"
  e2e_check_true "$(grep -q 'демо/возврат' <<<"$after" || echo true)" \
    "move right: без промежуточной ротации"

  # Возврат нативным move left: правый стол отдаёт окно и сам
  # пересобирается, исходный снова получает его мастером.
  e2e_focus_app "$(e2e_app 3)" || return 1
  e2e_move left
  e2e_wait_app_ws "$(e2e_app 3)" 1 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps 1)" \
    "$(e2e_app 2) $(e2e_app 1)" "move left: исходная стопка"
  e2e_check_eq "$(e2e_master_app "$ws2")" "$(e2e_app 11)" \
    "move left: правый стол вернул мастера"
  e2e_check_eq "$(e2e_stack_apps "$ws2")" "$(e2e_app 10)" \
    "move left: правый стол вернул стопку"
}

# Мастер без правого выхода: move right меняется с первым окном стопки
# (верхом) тем же прямым swap'ом, что и move up. Память зума `_p`
# остаётся приоритетной: повторный move right возвращает прежний
# порядок нативным путём. n=2 проверяется отдельно — обёртки быть не
# должно.
t_master_right_swap() {
  e2e_spawn_until 1 1 || return 1
  e2e_spawn_until 2 2 || return 1
  e2e_spawn_until 3 3 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "swap right: исходная стопка"
  e2e_wait_rect "$(e2e_app 3)" width 704 2 "swap right: исходный мастер 55%"

  local log=$E2E_DAEMON_LOG lines after
  e2e_focus_app "$(e2e_app 3)" || return 1
  lines=$(wc -l <"$log")
  wtype -M logo -M shift -k Right -m shift -m logo
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_master_app)" "$(e2e_app 2)" \
    "swap right: новый мастер — верх стопки"
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3) $(e2e_app 1)" \
    "swap right: прежний мастер наверху стопки"
  e2e_check_eq "$(e2e_stack_layout)" splitv "swap right: layout splitv"
  e2e_check_eq "$(e2e_leaf_count)" 3 "swap right: окон на столе"
  e2e_wait_rect "$(e2e_app 2)" width 704 2 "swap right: мастер 55%"

  after=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'ctl: move right → прямой флип' <<<"$after" \
    && echo true)" "swap right: демон выбрал прямой swap"
  e2e_check_true "$(grep -q 'move container to output right' <<<"$after" \
    || echo true)" "swap right: переброса на выход нет"

  # `_p` приоритетнее: повторный move right не меняет мастер со
  # следующей вершиной, а возвращает прежний порядок прямым swap'ом.
  e2e_focus_app "$(e2e_app 2)" || return 1
  lines=$(wc -l <"$log")
  wtype -M logo -M shift -k Right -m shift -m logo
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 2) $(e2e_app 1)" \
    "swap right: _p вернул зум"
  after=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'прямой возврат зума' <<<"$after" \
    && echo true)" "swap right: при _p прямой возврат"
  e2e_check_true "$(grep -qE 'cmd: .*] move right' <<<"$after" \
    || echo true)" "swap right: при _p нативного move нет"

  # n=2: мастер и одно окно стопки меняются местами без обёртки.
  e2e_close_app "$(e2e_app 1)" || return 1
  e2e_wait_leaf 2 || return 1
  e2e_wait_master "$(e2e_app 3)" || return 1
  e2e_wait_stack_layout none || return 1
  e2e_check_eq "$(e2e_stack_layout)" none "swap right n=2: плоский канон"
  e2e_focus_app "$(e2e_app 3)" || return 1
  lines=$(wc -l <"$log")
  wtype -M logo -M shift -k Right -m shift -m logo
  e2e_wait_master "$(e2e_app 2)" || return 1
  e2e_check_eq "$(e2e_stack_apps)" "$(e2e_app 3)" \
    "swap right n=2: прежний мастер в стопке"
  e2e_check_eq "$(e2e_stack_layout)" none \
    "swap right n=2: обёртки нет"
  e2e_wait_rect "$(e2e_app 2)" width 704 2 "swap right n=2: мастер 55%"
  after=$(tail -n +$((lines + 1)) "$log")
  e2e_check_true "$(grep -q 'ctl: move right → прямой флип' <<<"$after" \
    && echo true)" "swap right n=2: прямой swap"
}

# ── Прогон ──

E2E_RUN=0
E2E_SKIPPED=0

run_case() {
  local name=$1 fn=$2
  if [ -n "${E2E_FILTER:-}" ]; then
    case $name in
      *"$E2E_FILTER"*) ;;
      *)
        E2E_SKIPPED=$((E2E_SKIPPED + 1))
        return 0
        ;;
    esac
  fi
  E2E_RUN=$((E2E_RUN + 1))
  if e2e_case_begin "$name"; then
    "$fn"
  else
    e2e_fail "сценарий '$name' не стартовал"
  fi
  e2e_case_end
}

run_case spawn_geometry t_spawn_geometry
run_case master_close t_master_close
run_case close_fast t_close_fast
run_case master_scratchpad t_master_scratchpad
E2E_SWAY_EXTRA='for_window [app_id="^sms-fullscreen-photo$"] fullscreen enable'
run_case fullscreen t_fullscreen
E2E_SWAY_EXTRA=
if command -v wlrctl >/dev/null 2>&1; then
  E2E_SWAY_EXTRA='default_border normal
default_floating_border normal'
  run_case drag_center t_drag_center
  run_case drag_edges t_drag_edges
  run_case drag_output_spawn t_drag_output_spawn
  E2E_SWAY_EXTRA=
else
  e2e_info "E2E: drag_center пропущен (нет wlrctl)"
fi
run_case zoom t_zoom
run_case n2_swap t_n2_swap
run_case scratch_spawn t_scratch_spawn
E2E_SWAY_EXTRA='for_window [app_id="^sms-spawn_away-3$"] focus
for_window [app_id="^sms-spawn_away-3$"] move container to workspace 2'
run_case spawn_away t_spawn_away
E2E_SWAY_EXTRA=
run_case edge_moves t_edge_moves
run_case stack_moves t_stack_moves
run_case proportion_stability t_proportion_stability
run_case n2_edges t_n2_edges
run_case master_right_rotates t_master_right_rotates
run_case tabbed_stack t_tabbed_stack
run_case long_names t_long_names
if command -v wtype >/dev/null 2>&1; then
  E2E_SWAY_EXTRA='set $mod Mod4
bindsym $mod+Shift+Up move up
bindsym $mod+Shift+Down move down'
  run_case bind_intercept t_bind_intercept
  E2E_SWAY_EXTRA=
else
  e2e_info "E2E: bind_intercept пропущен (нет wtype)"
fi
if command -v wtype >/dev/null 2>&1; then
  E2E_SWAY_EXTRA='set $mod Mod4
bindsym $mod+Shift+Up move up
bindsym $mod+Shift+Down move down'
  run_case proportion_direct t_proportion_direct
  E2E_SWAY_EXTRA=
else
  e2e_info "E2E: proportion_direct пропущен (нет wtype)"
fi
if command -v wtype >/dev/null 2>&1; then
  E2E_SWAY_EXTRA='set $mod Mod4
bindsym $mod+Shift+Right move right'
  run_case master_right_swap t_master_right_swap
  E2E_SWAY_EXTRA=
else
  e2e_info "E2E: master_right_swap пропущен (нет wtype)"
fi
if [ "$E2E_SKIP_MULTI" != 1 ]; then
  if command -v wtype >/dev/null 2>&1; then
    E2E_SWAY_EXTRA='set $mod Mod4
bindsym $mod+Shift+Right move right'
    run_case master_output_right t_master_output_right
    E2E_SWAY_EXTRA=
  else
    e2e_info "E2E: master_output_right пропущен (нет wtype)"
  fi
else
  e2e_info "E2E: master_output_right пропущен (E2E_SKIP_MULTI=1)"
fi
if [ "$E2E_SKIP_MULTI" = 1 ]; then
  e2e_info "E2E: multi_output пропущен (E2E_SKIP_MULTI=1)"
else
  run_case multi_output_single_step t_multi_output_single_step
  run_case multi_output t_multi_output
fi

if [ "$E2E_RUN" -eq 0 ]; then
  e2e_info "E2E: ни один сценарий не выбран (E2E_FILTER='${E2E_FILTER:-}')"
  exit 2
fi

e2e_info ""
e2e_info "E2E: сценариев $E2E_RUN, пропущено $E2E_SKIPPED"
e2e_summary
