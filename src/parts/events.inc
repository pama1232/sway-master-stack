/* events.inc — Обработчики событий окна и воркспейса.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Порядок включения повторяет прежний порядок объявлений в main.c.
 * Эхо/спавн/смерть/move, трекинг стола и поиск фокуса. */

#include "../sms.h"

static bool is_marked_daemon(json_object *con) {
  json_object *marks = jarr(con, "marks");
  if (marks == nullptr)
    return false;
  size_t mc = json_object_array_length(marks);
  for (size_t mi = 0; mi < mc; mi++) {
    json_object *m = json_object_array_get_idx(marks, mi);
    const char *s = m != nullptr ? json_object_get_string(m) : nullptr;
    if (parse_daemon_mark(s, nullptr, nullptr))
      return true;
  }
  return false;
}

static void run_retile(int cmd_fd, const Act *act, int64_t target_cid) {
  json_object *tree = get_tree(cmd_fd);
  if (tree == nullptr)
    return;
  uint64_t struct_before = g_struct_sent;
  bool any = retile_all(cmd_fd, tree, tree, act, target_cid);
  json_object_put(tree);
  if (any && g_struct_sent > struct_before)
    reconcile(cmd_fd);
}

static void center_win(int cmd_fd, int64_t cid) {
  if (cid <= 0)
    return;
  char cmd[64];
  snprintf(cmd, sizeof cmd, "[con_id=%" PRId64 "] move position center", cid);
  send_standalone_cmd(cmd_fd, cmd);
}

/* ── Отложенное промоутирование спавна ──
   Новое окно, пришедшее во время fullscreen (само или чужого), нельзя
   свапать с _m: Sway унесёт fullscreen_mode. Запоминаем его и
   канонизируем, когда fullscreen-окон не останется. Последний
   спавн побеждает — как и в обычном пути. ── */

#define PROMOTE_MAX 16
static int64_t g_promote[PROMOTE_MAX];
static int g_promote_n = 0;

static void promote_add(int64_t cid) {
  if (cid <= 0)
    return;
  for (int i = 0; i < g_promote_n; i++)
    if (g_promote[i] == cid)
      return;
  if (g_promote_n >= PROMOTE_MAX) {
    memmove(g_promote, g_promote + 1,
            (size_t)(PROMOTE_MAX - 1) * sizeof g_promote[0]);
    g_promote_n--;
  }
  g_promote[g_promote_n++] = cid;
}

static void promote_del(int64_t cid) {
  for (int i = 0; i < g_promote_n; i++)
    if (g_promote[i] == cid) {
      memmove(g_promote + i, g_promote + i + 1,
              (size_t)(g_promote_n - i - 1) * sizeof g_promote[0]);
      g_promote_n--;
      return;
    }
}

static void promote_flush(int cmd_fd) {
  int n = g_promote_n;
  if (n == 0)
    return;
  g_promote_n = 0;
  for (int i = 0; i < n; i++) {
    int64_t cid = g_promote[i];
    Act act = {.promote = cid, .moved = 0, .died_ws = 0, .died_win = 0};
    run_retile(cmd_fd, &act, cid);
  }
}

static void on_win_new(int sub_fd, int cmd_fd, json_object *con, int64_t cid) {
  if (is_floating(con)) {
    center_win(cmd_fd, cid);
    return;
  }
  int v = SV_UNKNOWN;
  Snap *pre = snap_get(g_focus_ws);
  if (pre != nullptr && pre->master > 0 && pre->name[0] != '\0')
    v = spawn_verdict(sub_fd, cid);
  if (v == SV_FLOAT || v == SV_DEAD)
    return;
  if (v == SV_FULLSCREEN) {
    fs_add(cid);
    promote_add(cid);
    snap_evict_all();
    return;
  }
  spawn_note(cid);
  if (v == SV_TILED && spawn_fast(cmd_fd, cid))
    return;
  if (fs_any()) {
    /* ретайл сейчас ничего не сделает (has_fs), но окно надо
       запомнить, иначе после выхода из fullscreen оно останется
       в стопке вопреки обычному «новичок — мастер» */
    promote_add(cid);
    snap_evict_all();
  }
  Act act = {.promote = cid, .moved = 0, .died_ws = 0, .died_win = 0};
  /* Медленный спавн: снимок мог разъехаться с деревом (drag мастера
     на другой выход, assign-правило). Обходим все столы, иначе
     источник останется без _m, а новичок уедет не туда. */
  run_retile(cmd_fd, &act, 0);
}

static void on_win_close(int cmd_fd, json_object *con, int64_t cid) {
  echo_forget(cid);
  bool was_fs = fs_has(cid) || jint(con, "fullscreen_mode") > 0;
  if (was_fs) {
    fs_del(cid);
    promote_del(cid);
    snap_evict_all();
  }
  if (!is_floating(con) && !was_fs) {
    int64_t dws = dead_master_ws(con, cid);
    if (dws > 0) {
      if (!death_fast(cmd_fd, dws, cid)) {
        Act act = {
            .promote = 0,
            .moved = 0,
            .died_ws = dws,
            .died_win = cid,
        };
        run_retile(cmd_fd, &act, 0);
      }
    } else if (!close_fast(cmd_fd, cid)) {
      run_retile(cmd_fd, &ACT_NONE, 0);
    }
  } else if (!is_floating(con) && was_fs) {
    /* окно вышло из дерева вместе с fullscreen: сначала собираем
       канон из сырого дерева, затем промоутируем отложенные спавны */
    run_retile(cmd_fd, &ACT_NONE, 0);
    if (!fs_any())
      promote_flush(cmd_fd);
  }
  if (g_focus_win == cid)
    g_focus_win = 0;
}

static void on_win_floating(int cmd_fd, json_object *con, int64_t cid) {
  if (is_floating(con)) {
    center_win(cmd_fd, cid);
    run_retile(cmd_fd, &ACT_NONE, 0);
    return;
  }
  /* Окно вернулось из плавающего в тайл — для пользователя это
     обычное новое окно: оно должно встать мастером, а не в стопку.
     Во время fullscreen промоутирование откладываем до выхода. */
  if (fs_any()) {
    promote_add(cid);
    snap_evict_all();
  }
  Act act = {.promote = cid, .moved = 0, .died_ws = 0, .died_win = 0};
  run_retile(cmd_fd, &act, cid);
}

static void on_win_move(int cmd_fd, json_object *con, int64_t cid) {
  if (is_floating(con))
    return;
  bool con_focused = jbool(con, "focused");
  if (cid > 0 && con_focused)
    g_focus_win = cid;
  bool ev_focused = (cid > 0 && cid == g_focus_win) || con_focused;
  echo_dump("move-event");
  if (echo_consume_focused(cid, ev_focused))
    return;
  Act act = {.promote = 0, .moved = cid, .died_ws = 0, .died_win = 0};
  /* Sway шлёт window::move и для команды move, и для броска мышью.
     У drag в событии ещё старый rect (Sway сериализует контейнер до
     раскладки), у команды — уже новый. Сверяем в retile_ws с живым
     деревом: расхождение = drag, его порядок берём из DFS. */
  json_object *er = jget(con, "rect");
  if (er != nullptr) {
    act.ev_rect = true;
    act.ev_x = jint(er, "x");
    act.ev_y = jint(er, "y");
    act.ev_w = jint(er, "width");
    act.ev_h = jint(er, "height");
  }
  run_retile(cmd_fd, &act, is_marked_daemon(con) ? 0 : cid);
}

/* fullscreen_mode: вход — гасим все снимки и не трогаем стол; выход —
   канонизируем его, а после последнего fullscreen промоутируем
   отложенные спавны. */
static void on_win_fullscreen(int cmd_fd, json_object *con, int64_t cid) {
  if (cid <= 0)
    return;
  if (jint(con, "fullscreen_mode") > 0) {
    fs_add(cid);
    snap_evict_all();
    if (spawn_fs_candidate(cid, 1000))
      spawn_fs_entry(cid);
    if (g_debug)
      fprintf(stderr, "fs: вход id=%" PRId64 " (активных=%d)\n", cid, g_fs_n);
    return;
  }
  fs_del(cid);
  snap_evict_all();
  /* Гонка спавна: клиент успел попросить fullscreen до применения
     нашего swap. Sway погасил флаг у новичка (или унёс его на
     прежний мастер) и присылает выход почти сразу после входа.
     Возвращаем режим новичку один раз; его повторный вход уже
     нормально переживёт swap. */
  if (spawn_fs_candidate(cid, 1000) && spawn_fs_entry_recent(cid, 500) &&
      !spawn_fs_restored(cid)) {
    spawn_fs_mark_restored(cid);
    char cmd[64];
    int n = snprintf(cmd, sizeof cmd, "[con_id=%" PRId64 "] fullscreen enable",
                     cid);
    if (n > 0 && (size_t)n < sizeof cmd) {
      if (g_debug)
        fprintf(stderr, "fs: гонка спавна — возвращаю fullscreen id=%" PRId64
                        "\n",
                cid);
      send_standalone_cmd(cmd_fd, cmd);
    }
    return;
  }
  if (g_debug)
    fprintf(stderr, "fs: выход id=%" PRId64 " (активных=%d)\n", cid, g_fs_n);
  /* Сначала канонизируем сырое дерево, оставшееся от fullscreen (иначе
     старый мастер и отложенные окна окажутся в стопке в порядке, в
     котором Sway их бросил), затем промоутируем спавны по очереди. */
  run_retile(cmd_fd, &ACT_NONE, cid);
  if (!fs_any())
    promote_flush(cmd_fd);
}

/* ── События окон: плоский диспетчер по типу события. ── */

static void handle_event(int sub_fd, int cmd_fd, json_object *ev) {
  if (ev == nullptr)
    return;
  const char *change = jstr(ev, "change");
  if (change == nullptr)
    return;
  json_object *con = jget(ev, "container");
  int64_t cid = (con != nullptr) ? jint(con, "id") : -1;

  if (g_debug)
    fprintf(stderr, "ev: %s id=%" PRId64 "\n", change, cid);

  if (strcmp(change, "new") == 0)
    on_win_new(sub_fd, cmd_fd, con, cid);
  else if (strcmp(change, "close") == 0)
    on_win_close(cmd_fd, con, cid);
  else if (strcmp(change, "floating") == 0)
    on_win_floating(cmd_fd, con, cid);
  else if (strcmp(change, "move") == 0)
    on_win_move(cmd_fd, con, cid);
  else if (strcmp(change, "fullscreen_mode") == 0)
    on_win_fullscreen(cmd_fd, con, cid);
  else if (strcmp(change, "focus") == 0 && cid > 0)
    g_focus_win = cid;
}

/* Тайминг события в debug-режиме: закрытие пачки окон не должно
   тонуть в полном обходе столов. Замер — только под SMS_DEBUG. */
static void timed_handle_event(int sub_fd, int cmd_fd, json_object *ev) {
  if (!g_debug) {
    handle_event(sub_fd, cmd_fd, ev);
    return;
  }
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  handle_event(sub_fd, cmd_fd, ev);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  int64_t us = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000 +
               (t1.tv_nsec - t0.tv_nsec) / 1000;
  const char *ch = jstr(ev, "change");
  json_object *con = jget(ev, "container");
  int64_t cid = (con != nullptr) ? jint(con, "id") : -1;
  fprintf(stderr, "ev-time: %s id=%" PRId64 " us=%" PRId64 "\n",
          ch != nullptr ? ch : "?", cid, us);
}

/* ── workspace-события: только focus — трекинг стола для слепых путей. ── */

static void handle_ws_event(int cmd_fd, json_object *ev) {
  if (ev == nullptr)
    return;
  const char *change = jstr(ev, "change");
  if (change != nullptr && strcmp(change, "reload") == 0) {
    /* Sway перечитал конфиг: runtime-бинды сброшены, ставить заново. */
    if (g_debug)
      fprintf(stderr, "ws: reload — перехват биндов заново\n");
    (void)binds_apply(cmd_fd);
    return;
  }
  if (change != nullptr && strcmp(change, "focus") == 0) {
    json_object *cur = jget(ev, "current");
    int64_t id = (cur != nullptr) ? jint(cur, "id") : 0;
    if (id > 0) {
      if (id != g_focus_ws)
        g_focus_win = 0;
      g_focus_ws = id;
    }
    if (g_debug)
      fprintf(stderr, "ws: focus=%" PRId64 "\n", g_focus_ws);
  }
}

/* ── Сфокусированный лист (тайл или плавающее) + его воркспейс;
   пустой сфокусированный стол отдаёт сам узел ws (focused:true) ── */

static json_object *find_focused(json_object *n, json_object *ws,
                                 json_object **ws_out) {
  const char *type = jstr(n, "type");
  if (type != nullptr && strcmp(type, "workspace") == 0) {
    ws = n;
    if (*ws_out == nullptr && jbool(n, "focused"))
      *ws_out = n;
  } else if (type != nullptr &&
             (strcmp(type, "con") == 0 || strcmp(type, "floating_con") == 0)) {
    json_object *nodes = jarr(n, "nodes");
    if ((nodes == nullptr || json_object_array_length(nodes) == 0) &&
        jbool(n, "focused")) {
      *ws_out = ws;
      return n;
    }
  }
  json_object *ch[2] = {jarr(n, "nodes"), jarr(n, "floating_nodes")};
  for (int k = 0; k < 2; k++) {
    if (ch[k] == nullptr)
      continue;
    size_t cnt = json_object_array_length(ch[k]);
    for (size_t i = 0; i < cnt; i++) {
      json_object *r =
          find_focused(json_object_array_get_idx(ch[k], i), ws, ws_out);
      if (r != nullptr)
        return r;
    }
  }
  return nullptr;
}
