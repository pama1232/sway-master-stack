/* spawn.inc — Слепые перехваты и вердикт спавна.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Порядок включения повторяет прежний порядок объявлений в main.c.
 * spawn_fast, death_fast, очередь подглядывания и вердикты. */

#include "../sms.h"

/* ── СЛЕПОЙ ПЕРЕХВАТ СПАВНА ── */

/* Сборка слепой пачки спавна вынесена из spawn_fast: её проверяют
   юнит-тесты (точный порядок команд важен — от него зависит, куда
   сядет снятый мастер). */
static void spawn_build_fast(CmdBatch *b, const Snap *e, int64_t nid,
                             const char *g, const char *mk_m, const char *mk_s,
                             const char *mk_p, bool preswapped) {
  /* pre-swap-правило уже поставило новичка в слот 0: повторный swap
     вернул бы его в стопку. Остальные команды те же — они чинят метки
     и структуру вокруг уже готового мастера. */
  if (!preswapped)
    BATCH_STRUCTF(b,
                  "[con_id=%" PRId64 " %s tiling] swap container with mark %s",
                  nid, g, mk_m);
  BATCH_APPENDF(b, "[con_id=%" PRId64 " %s tiling] mark --add %s", nid, g, mk_m);
  if (e->partner > 0)
    BATCH_APPENDF(b, "[con_mark=%s] unmark %s", mk_p, mk_p);
  if (e->n == 1) {
    /* 2 -> 3: снятый мастер — вершина стопки. Метим его _s ДО split:
       mark --add сам снимает метку с прежнего держателя (Sway:
       container_find_and_unmark), отдельный unmark не нужен. split
       vertical оборачивает именно мастера, поэтому неважно, лежит ли
       единственное окно стопки плоско или уже в singleton-обёртке. */
    BATCH_APPENDF(b, "[con_id=%" PRId64 " %s] mark --add %s", e->master, g,
                  mk_s);
    BATCH_STRUCTF(b, "[con_id=%" PRId64 " %s] split vertical", e->master, g);
    BATCH_MOVEF(b, e->stack[0],
                "[con_id=%" PRId64 " %s] move container to mark %s",
                e->stack[0], g, mk_s);
    BATCH_APPENDF(b, "[con_id=%" PRId64 " %s tiling] resize set width %d ppt",
                  nid, g, MASTER_PCT);
  } else if (e->n >= 2) {
    BATCH_MOVEF(b, e->master,
                "[con_id=%" PRId64 " %s] move container to mark %s", e->master,
                g, mk_s);
    BATCH_STRUCTF(b, "[con_id=%" PRId64 " %s] swap container with mark %s",
                  e->master, g, mk_s);
    BATCH_APPENDF(b, "[con_id=%" PRId64 " %s] mark --add %s", e->master, g,
                  mk_s);
  } else {
    /* e->n == 0: X был один; после swap X справа от N — прямой сосед.
       Канон n==2 плоский: только метка _s, без split vertical (обёртка
       вокруг одного окна ломает нативный swap). Затем пропорция N. */
    BATCH_APPENDF(b, "[con_id=%" PRId64 " %s] mark --add %s", e->master, g,
                  mk_s);
    BATCH_APPENDF(b, "[con_id=%" PRId64 " %s] resize set width %d ppt", nid, g,
                  MASTER_PCT);
  }
}

static void promote_add(int64_t cid); /* events.inc: очередь отложенного спавна */

static bool spawn_fast(int fd, int64_t nid) {
  if (nid <= 0)
    return false;
  Snap *e = snap_get(g_focus_ws);
  if (e == nullptr || e->master <= 0 || e->name[0] == '\0' || !e->flat)
    return false;
  char g[GUARD_MAX];
  if (!ws_guard(g, sizeof g, e->name))
    return false;
  char mk_m[24], mk_s[24], mk_p[24];
  snprintf(mk_m, sizeof mk_m, "_m%" PRId64, g_focus_ws);
  snprintf(mk_s, sizeof mk_s, "_s%" PRId64, g_focus_ws);
  snprintf(mk_p, sizeof mk_p, "_p%" PRId64, g_focus_ws);

  /* Слепая пачка свапает новичка с держателем _m. Если мастер уехал
     на другой выход (drag), снимок источника устарел: _m теперь на
     чужом столе. Свап утащил бы новичка туда, а прежний мастер
     вернулся бы на источник. Сверяем снимок с живым деревом; при
     расхождении — полный честный ретайл всех столов.

     Отдельно ловим pre-swap: правило уже поставило новичка в слот 0,
     старый мастер остался с _m. Тогда первый swap пачки лишний. */
  json_object *tree = get_tree(fd);
  if (tree == nullptr)
    return false;
  json_object *ws = find_ws_by_id(tree, g_focus_ws);
  bool have = false;
  bool fresh = false;
  bool preswapped = false;
  bool ws_fs = false;
  bool fs_moved = false;
  int64_t fs_after = 0;
  if (ws != nullptr) {
    Tiled t;
    memset(&t, 0, sizeof t);
    t.master_id = -1;
    t.stack_id = -1;
    t.partner_id = -1;
    collect(ws, ws, mk_m, mk_s, mk_p, &t);
    have = true;
    ws_fs = t.has_fs;
    preswapped = snap_matches_preswapped(e, &t, ws, nid);
    fresh = !ws_fs && snap_matches_tiled(e, &t, ws, nid);
    /* swap перенёс fullscreen_mode на второй контейнер. Если флаг
       оказался на старом мастере (fs-правило новичка) или на новичке
       (старый мастер был в fullscreen), возвращаем окна на места:
       демон обработает спавн как обычный fullscreen-случай. */
    if (preswapped && t.has_fs &&
        (t.fs_id == nid || t.fs_id == e->master)) {
      fs_moved = true;
      fs_after = (t.fs_id == nid) ? e->master : nid;
    }
  }
  json_object_put(tree);
  if (fs_moved) {
    char cmd[128];
    int n = snprintf(cmd, sizeof cmd,
                     "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                     nid, e->master);
    if (n > 0 && (size_t)n < sizeof cmd)
      (void)send_standalone_cmd(fd, cmd);
    /* Пока fullscreen жив, pre-swap запрещён: токены снимаем, ретайл
       вернёт их после выхода. */
    ps_clear_all(fd);
    fs_add(fs_after);
    promote_add(nid);
    snap_evict_all();
    if (g_debug)
      fprintf(stderr,
              "spawn-fast: ws=%" PRId64 " окно=%" PRId64
              " fullscreen перенесён — swap отменён\n",
              g_focus_ws, nid);
    return true;
  }
  if (!have || ws_fs || fs_any())
    return false;
  if (!preswapped && !fresh) {
    if (g_debug)
      fprintf(stderr,
              "spawn-fast: ws=%" PRId64 " снимок устарел — честный ретайл\n",
              g_focus_ws);
    snap_evict(g_focus_ws);
    Act act = {.promote = nid, .moved = 0, .died_ws = 0, .died_win = 0};
    reconcile_act(fd, &act, 0);
    return true;
  }

  char buf[FAST_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  spawn_build_fast(&b, e, nid, g, mk_m, mk_s, mk_p, preswapped);
  bool token_added = ps_append_master_token(&b, g_focus_ws, nid, g);
  if (!b.ok) {
    batch_abort(&b);
    return false;
  }
  if (g_debug)
    fprintf(stderr, "spawn-fast: ws=%" PRId64 " окно=%" PRId64 "%s\n",
            g_focus_ws, nid, preswapped ? " (pre-swap)" : "");
  /*
   * Пачка могла сорваться ЧАСТИЧНО: окно уехало на другой воркспейс
   * между вердиктом и выполнением (assign — до window::new,
   * for_window — после). Команды с workspace-гвардом тогда не
   * сматчатся, а команды с con_id старого мастера — сматчатся, и
   * _m/_s окажутся на одном узле. При отказе (sway вернул
   * success:false хотя бы на одной команде) обходим ВСЕ столы без
   * адресного фильтра: заодно промоутим nid на его фактическом столе.
   * При успехе — быстрый адресный обход.
   */
  ps_unmark_token(fd, g_focus_ws);
  bool sent = batch_send(fd, &b);
  if (token_added)
    ps_set_holder(g_focus_ws, sent ? nid : 0);
  if (!sent) {
    /*
     * Часть команд всё же выполнилась и пришлёт window::move. Эхо всей
     * пачки откатилось, поэтому эти события выглядели бы как жест
     * юзера и могли развернуть только что вылеченный стол. Возвращаем
     * записи ровно для move-команд пачки: остальные (swap/mark/split/
     * resize) эха не дают.
     */
    if (e->n == 1)
      echo_track(e->stack[0]);
    else if (e->n >= 2)
      echo_track(e->master);
  }
  snap_evict(g_focus_ws);
  Act act = {.promote = nid, .moved = 0, .died_ws = 0, .died_win = 0};
  reconcile_act(fd, &act, sent ? nid : 0);
  return true;
}

/* ── СЛЕПАЯ СМЕРТЬ МАСТЕРА ── */

static bool death_fast(int fd, int64_t wsid, int64_t dead_id) {
  if (wsid <= 0 || dead_id <= 0)
    return false;
  Snap *e = snap_get(wsid);
  if (e == nullptr || e->n < 1 || e->name[0] == '\0' || e->master <= 0 ||
      e->master != dead_id)
    return false;
  char g[GUARD_MAX];
  if (!ws_guard(g, sizeof g, e->name))
    return false;
  char mk_m[24], mk_s[24], mk_p[24];
  snprintf(mk_m, sizeof mk_m, "_m%" PRId64, wsid);
  snprintf(mk_s, sizeof mk_s, "_s%" PRId64, wsid);
  snprintf(mk_p, sizeof mk_p, "_p%" PRId64, wsid);

  char buf[FAST_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  int64_t top = e->stack[0];
  if (e->n >= 2) {
    BATCH_MOVEF(&b, top, "[con_id=%" PRId64 " %s] move left", top, g);
    BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] mark --add %s", top, g, mk_m);
    BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] resize set width %d ppt", top, g,
                  MASTER_PCT);
    BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] mark --add %s", e->stack[1], g,
                  mk_s);
    if (e->n == 2)
      BATCH_STRUCTF(&b, "[con_id=%" PRId64 " %s] split none", e->stack[1], g);
  } else {
    BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] mark --add %s", top, g, mk_m);
    BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] unmark %s", top, g, mk_s);
    if (!e->stack_flat)
      BATCH_STRUCTF(&b, "[con_id=%" PRId64 " %s] split none", top, g);
  }
  if (e->partner > 0 && e->partner != dead_id)
    BATCH_APPENDF(&b, "[con_mark=%s] unmark %s", mk_p, mk_p);
  if (g_focus_ws == wsid && g_focus_win == dead_id)
    BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] focus", top, g);
  bool token_added = ps_append_master_token(&b, wsid, top, g);

  if (!b.ok) {
    batch_abort(&b);
    return false;
  }
  ps_unmark_token(fd, wsid);
  bool sent = batch_send(fd, &b);
  if (token_added)
    ps_set_holder(wsid, sent ? top : 0);
  if (g_debug)
    fprintf(stderr, "death-fast: ws=%" PRId64 "%s\n", wsid,
            sent ? "" : " (отказ)");
  /* Пачка прошла целиком — структура предсказуема по снимку: верх
     стопки встал в слот мастера, _s перевешен на следующий, splitv
     при e->n==2 распущен. Обновляем снимок без GET_TREE; нежданный
     дрейф поймает watchdog. Обёрнутый мастер (flat=0) в снимке не
     канон — там честный ретайл. */
  if (!sent || (e->n >= 2 && !e->flat)) {
    snap_evict(wsid);
    reconcile_ws(fd, wsid);
    return true;
  }
  memmove(e->stack, e->stack + 1, (size_t)(e->n - 1) * sizeof e->stack[0]);
  e->n--;
  e->master = top;
  e->partner = -1;
  e->flat = true;
  e->stack_flat = (e->n == 1);
  return true;
}

/* ── БЫСТРОЕ ЗАКРЫТИЕ ОКНА СТОПКИ ── */

/* Обычное окно стопки закрылось: Sway уже убрал его и сам переразложил
   splitv, структурных команд не нужно. Правим только снимок, чтобы
   слепые пути не адресовались к мёртвому окну.
   Верх стопки держит _s: метка умирает вместе с окном, поэтому её
   надо перевесить на новый верх (следующий в снимке). Раньше снимок
   в этом случае просто выбрасывался — и стол оставался без _s до
   первого честного ретайла: слепой спавн падал на move to mark _s,
   шёл полный обход, а следующий close терял слепой путь и закрывался
   с задержкой.
   false = случай не наш (мастер, держатель _p, чужое окно) → полный
   ретайл, как раньше. */
static bool close_fast(int fd, int64_t cid) {
  if (cid <= 0 || fs_any())
    return false;
  bool found = false;
  int64_t wid = 0;
  for (int i = 0; i < WS_SNAP; i++) {
    Snap *e = &g_snap[i];
    if (e->ws <= 0)
      continue;
    /* Мастер и зум-партнёр требуют пересчёта меток/фокуса. */
    if (e->master == cid || e->partner == cid)
      return false;
    int si = -1;
    for (int j = 0; j < e->n; j++)
      if (e->stack[j] == cid) {
        si = j;
        break;
      }
    if (si < 0)
      continue;
    found = true;
    wid = e->ws;
    if (si == 0 && e->n > 1 && fd >= 0) {
      int64_t top = e->stack[1];
      char g[GUARD_MAX];
      if (!ws_guard(g, sizeof g, e->name))
        return false;
      /* `mark` запускает for_window. Токен pre-swap убираем до метки,
         иначе правило свапнуло бы новый верх стопки с мастером; после
         метки возвращаем токен мастеру и чиним долю. */
      char buf[ONE_MAX * 2];
      CmdBatch b;
      batch_init(&b, buf, sizeof buf);
      BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] mark --add _s%" PRId64, top, g,
                    wid);
      bool token_added = ps_append_master_token(&b, wid, e->master, g);
      if (e->master > 0)
        BATCH_APPENDF(&b, "[con_id=%" PRId64 " %s] resize set width %d ppt",
                      e->master, g, MASTER_PCT);
      if (!b.ok) {
        batch_abort(&b);
        return false;
      }
      ps_unmark_token(fd, wid);
      bool sent = batch_send(fd, &b);
      if (token_added)
        ps_set_holder(wid, sent ? e->master : 0);
      if (!sent) {
        snap_evict(wid);
        return false;
      }
    }
    memmove(&e->stack[si], &e->stack[si + 1],
            (size_t)(e->n - si - 1) * sizeof e->stack[0]);
    e->n--;
    if (si == 0)
      e->stack_flat = (e->n == 1);
  }
  if (found && g_debug)
    fprintf(stderr, "close-fast: ws=%" PRId64 " окно=%" PRId64 "\n", wid, cid);
  return found;
}

/* ── ВЕРДИКТ СПАВНА (трей-окна и for_window-правила). ── */

/* Недавние тайловые спавны: нужны проверке fullscreen. Клиент может
   запросить полный экран в тот момент, когда наш слепой свап уже
   отправлен, но ещё не применён Sway. Тогда Sway либо гасит
   fullscreen у новичка, либо уносит флаг на прежний мастер — в полный
   экран встаёт чужое окно. Событие входа приходит с cid новичка,
   поэтому запоминаем его и время входа: если вскоре приходит выход
   без действия пользователя, возвращаем fullscreen новичку. */
#define RECENT_SPAWN_MAX 8
static int64_t g_recent_spawn[RECENT_SPAWN_MAX];
static int64_t g_recent_spawn_ms[RECENT_SPAWN_MAX];
static int64_t g_recent_spawn_fs_ms[RECENT_SPAWN_MAX];
static bool g_recent_spawn_restored[RECENT_SPAWN_MAX];
static int g_recent_spawn_n = 0;

static int recent_spawn_idx(int64_t cid) {
  for (int i = 0; i < g_recent_spawn_n; i++)
    if (g_recent_spawn[i] == cid)
      return i;
  return -1;
}

static void spawn_note(int64_t cid) {
  if (cid <= 0)
    return;
  if (g_recent_spawn_n >= RECENT_SPAWN_MAX) {
    memmove(g_recent_spawn, g_recent_spawn + 1,
            (size_t)(RECENT_SPAWN_MAX - 1) * sizeof g_recent_spawn[0]);
    memmove(g_recent_spawn_ms, g_recent_spawn_ms + 1,
            (size_t)(RECENT_SPAWN_MAX - 1) * sizeof g_recent_spawn_ms[0]);
    memmove(g_recent_spawn_fs_ms, g_recent_spawn_fs_ms + 1,
            (size_t)(RECENT_SPAWN_MAX - 1) * sizeof g_recent_spawn_fs_ms[0]);
    memmove(g_recent_spawn_restored, g_recent_spawn_restored + 1,
            (size_t)(RECENT_SPAWN_MAX - 1) * sizeof g_recent_spawn_restored[0]);
    g_recent_spawn_n--;
  }
  int i = g_recent_spawn_n++;
  g_recent_spawn[i] = cid;
  g_recent_spawn_ms[i] = now_ms();
  g_recent_spawn_fs_ms[i] = 0;
  g_recent_spawn_restored[i] = false;
}

static bool spawn_fs_candidate(int64_t cid, int64_t within_ms) {
  if (g_recent_spawn_n <= 0)
    return false;
  int i = g_recent_spawn_n - 1;
  return g_recent_spawn[i] == cid &&
         now_ms() - g_recent_spawn_ms[i] < within_ms;
}

/* Вход в fullscreen у недавнего спавна: запоминаем время. Выход в
   пределах окна гонки — почти наверняка следствие нашего swap, а не
   жест пользователя. */
static void spawn_fs_entry(int64_t cid) {
  int i = recent_spawn_idx(cid);
  if (i >= 0)
    g_recent_spawn_fs_ms[i] = now_ms();
}

static bool spawn_fs_entry_recent(int64_t cid, int64_t within_ms) {
  int i = recent_spawn_idx(cid);
  return i >= 0 && g_recent_spawn_fs_ms[i] > 0 &&
         now_ms() - g_recent_spawn_fs_ms[i] < within_ms;
}

static bool spawn_fs_restored(int64_t cid) {
  int i = recent_spawn_idx(cid);
  return i >= 0 && g_recent_spawn_restored[i];
}

static void spawn_fs_mark_restored(int64_t cid) {
  int i = recent_spawn_idx(cid);
  if (i >= 0)
    g_recent_spawn_restored[i] = true;
}

enum {
  SV_TILED = 0,
  SV_FLOAT = 1,
  SV_DEAD = 2,
  SV_UNKNOWN = 3,
  SV_FULLSCREEN = 4
};

#define PEND_MAX 128
static json_object *g_pend[PEND_MAX];
static uint32_t g_pend_type[PEND_MAX];
static int g_pend_n = 0;

static void pend_push(uint32_t type, json_object *ev) {
  if (ev == nullptr)
    return;
  if (g_pend_n >= PEND_MAX) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      fprintf(stderr, "sms: очередь подглядываний переполнена — "
                      "событие потеряно (не должно случаться)\n");
    }
    json_object_put(ev);
    return;
  }
  g_pend[g_pend_n] = ev;
  g_pend_type[g_pend_n] = type;
  g_pend_n++;
}

static int event_verdict(json_object *ev, int64_t nid) {
  if (nid <= 0)
    return -1;
  const char *ch = jstr(ev, "change");
  json_object *con = jget(ev, "container");
  if (ch == nullptr || con == nullptr || jint(con, "id") != nid)
    return -1;
  /* for_window fullscreen срабатывает до focus: уже в событии new/focus
     контейнер несёт fs=1. Такой спавн нельзя свапать с _m — Sway
     перенесёт fullscreen_mode на прежний мастер. */
  if (jint(con, "fullscreen_mode") > 0)
    return SV_FULLSCREEN;
  if (strcmp(ch, "floating") == 0 && is_floating(con))
    return SV_FLOAT;
  if (strcmp(ch, "close") == 0)
    return SV_DEAD;
  if (strcmp(ch, "focus") == 0)
    return SV_TILED;
  return -1;
}

static int pend_verdict(int64_t nid) {
  int out = -1;
  for (int i = 0; i < g_pend_n; i++) {
    if (g_pend_type[i] != EV_WINDOW)
      continue;
    int v = event_verdict(g_pend[i], nid);
    if (v == SV_FULLSCREEN)
      return v;
    if (v >= 0 && out < 0)
      out = v;
  }
  return out;
}

static int spawn_drain(int sub_fd, int64_t nid) {
  struct pollfd pf;
  memset(&pf, 0, sizeof pf);
  pf.fd = sub_fd;
  pf.events = POLLIN;
  int out = -1;
  for (;;) {
    if (g_pend_n >= PEND_MAX)
      break;
    pf.revents = 0;
    if (poll(&pf, 1, 0) <= 0 || !(pf.revents & POLLIN))
      break;
    uint32_t type;
    size_t len;
    uint8_t *payload = ipc_recv(sub_fd, &type, &len);
    if (payload == nullptr)
      break;
    json_object *ev = parse_json_exact((const char *)payload, len);
    free(payload);
    if (ev == nullptr)
      continue;
    int v = (type == EV_WINDOW) ? event_verdict(ev, nid) : -1;
    pend_push(type, ev);
    if (v == SV_FULLSCREEN)
      return v;
    if (v >= 0 && out < 0)
      out = v;
  }
  return out;
}

static int spawn_verdict(int sub_fd, int64_t nid) {
  if (nid <= 0)
    return SV_UNKNOWN;
  int v = pend_verdict(nid);
  if (v < 0)
    v = spawn_drain(sub_fd, nid);
  if (v >= 0)
    goto out;
  struct pollfd pf;
  memset(&pf, 0, sizeof pf);
  pf.fd = sub_fd;
  pf.events = POLLIN;
  for (int i = 0; i < 3; i++) {
    pf.revents = 0;
    if (poll(&pf, 1, 1) <= 0 || !(pf.revents & POLLIN))
      break;
    v = spawn_drain(sub_fd, nid);
    if (v >= 0)
      goto out;
  }
  v = SV_UNKNOWN;
out:
  if (g_debug)
    fprintf(stderr, "spawn-verdict: окно=%" PRId64 " → %s\n", nid,
            v == SV_FLOAT      ? "плавающий"
            : v == SV_DEAD     ? "умер"
            : v == SV_UNKNOWN  ? "неизвестно"
            : v == SV_FULLSCREEN ? "fullscreen"
                                 : "тайловый");
  return v;
}
