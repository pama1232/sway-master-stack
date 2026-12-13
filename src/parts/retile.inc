/* retile.inc — Канонический ретайл и reconcile.
 *
 * retile_ws/retile_all и контрольные проходы до сходимости. */

#include "../sms.h"

/* Контейнер — прямой ребёнок стола? Нужен и ретайлу (обёртку вокруг
   стопки распускаем split none по самому контейнеру), и watchdog'у
   (обёрнутая стопка — структурный дрейф, даже если листья внутри
   собраны в правильный splitv). */
[[nodiscard]] static bool con_direct_child(json_object *ws,
                                           json_object *con) {
  if (ws == nullptr || con == nullptr)
    return false;
  int64_t cid = jint(con, "id");
  json_object *nodes = jarr(ws, "nodes");
  if (nodes == nullptr)
    return false;
  size_t cnt = json_object_array_length(nodes);
  for (size_t i = 0; i < cnt; i++)
    if (jint(json_object_array_get_idx(nodes, i), "id") == cid)
      return true;
  return false;
}

static bool all_tiles_on_ws(json_object *ws, const Tiled *t) {
  for (int i = 0; i < t->n; i++)
    if (t->parent[i] != ws)
      return false;
  return true;
}

/* То же для флипа мастера: после сырого move up/down Sway может
   оставить чужое окно в однослойной обёртке (n=2: [мастер,
   splith[окно]]). Такая обёртка прозрачна — move left вытащит окно,
   а следующий reconcile распустит пустой контейнер. Настоящая
   стопка (2+ ребёнка) флипом не считается. */
static bool flip_tiles_on_ws(json_object *ws, const Tiled *t) {
  for (int i = 0; i < t->n; i++) {
    if (t->parent[i] == ws)
      continue;
    json_object *p = t->parent[i];
    if (!con_direct_child(ws, p))
      return false;
    json_object *nodes = jarr(p, "nodes");
    if (nodes == nullptr || json_object_array_length(nodes) != 1)
      return false;
  }
  return true;
}

/* Выбор лучшего контейнера-стопки: с наибольшим числом тайлов
   (при равенстве — прямой ребёнок ws и splitv), чтобы в него ехали
   только одиночные блудные окна, а не вся стопка в 1-оконную обёртку. */
static int best_stack_anchor(json_object *ws, const Tiled *t) {
  int best_i = 1;
  int best_cnt = 0;
  bool best_direct = false;
  bool best_splitv = false;
  for (int i = 1; i < t->n; i++) {
    json_object *p = t->parent[i];
    if (p == ws)
      continue;
    int cnt = 0;
    for (int j = 1; j < t->n; j++)
      if (t->parent[j] == p)
        cnt++;
    bool direct = con_direct_child(ws, p);
    bool is_sv = layout_is(p, "splitv");
    if (cnt > best_cnt ||
        (cnt == best_cnt &&
         ((direct && !best_direct) ||
          (direct == best_direct && is_sv && !best_splitv)))) {
      best_i = i;
      best_cnt = cnt;
      best_direct = direct;
      best_splitv = is_sv;
    }
  }
  return best_i;
}

static bool retile_empty_ws(int fd, json_object *ws, int64_t wid,
                            const Act *act) {
  /* Стол опустел: pre-swap-токен мог уехать вместе с последним окном на
     другой выход и остаться на нём глобальной меткой. Тогда первый же
     спавн на этом столе свапнул бы новичка со старым окном через
     выходы. Снимаем метку и держателя — правило остаётся безвредным. */
  ps_unmark_token(fd, wid);
  snap_evict(wid);
  if (act->died_ws != wid || g_focus_ws != wid || g_focus_win != act->died_win)
    return false;
  char keep[WSNAME_MAX + 48];
  if (!ws_focus_cmd(keep, sizeof keep, jstr(ws, "name")))
    return false;
  send_standalone_cmd(fd, keep);
  return true;
}

/* Яд «крайних» движений (move up на верхнем / move down на нижнем):
   окно вырвалось на уровень ws, а ws перевернулся в splitv. */
static bool retile_edge_break(json_object *ws, const Tiled *t, int pi,
                              int64_t moved, const char *mk_s, CmdBatch *b) {
  if (pi < 0 || moved == t->master_id || t->n <= 1 || t->parent[pi] != ws ||
      layout_is(ws, "splith"))
    return false;

  if (g_debug)
    fprintf(stderr, "яд: pi=%d n=%d mid=%" PRId64 "\n", pi, t->n,
            t->master_id);
  if (pi == t->n - 1 && t->master_id > 0) {
    json_object *sc = nullptr;
    for (int i = t->n - 1; i >= 1; i--)
      if (i != pi && t->parent[i] != ws) {
        sc = t->parent[i];
        break;
      }
    int sn = -1;
    if (sc != nullptr)
      for (int i = t->n - 1; i >= 1; i--)
        if (i != pi && t->parent[i] == sc) {
          sn = i;
          break;
        }
    int mi = idx_of(t, t->master_id);
    if (sn > 0 && mi >= 0 && t->parent[mi] != sc) {
      if (g_debug)
        fprintf(stderr, "яд-T2: сн=%" PRId64 " мастер=%" PRId64 " на дно\n",
                t->id[sn], t->id[mi]);
      BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[sn], mk_s);
      BATCH_MOVEF(b, t->id[mi],
                  "[con_id=%" PRId64 "] move container to mark %s", t->id[mi],
                  mk_s);
    }
  }
  BATCH_MOVEF(b, t->id[pi], "[con_id=%" PRId64 "] move left", t->id[pi]);
  return true;
}

/* move right из стопки на соседний выход. */
static bool retile_output_right(json_object *root, json_object *ws,
                                int64_t wid, const Tiled *t, int pi,
                                int64_t moved, CmdBatch *b) {
  if (pi <= 0 || moved == t->master_id || t->n <= 1 || t->master_id <= 0 ||
      t->master_id != t->id[0] || t->parent[pi] != ws || pi != t->n - 1 ||
      !layout_is(ws, "splith"))
    return false;

  bool stack_ctx = false;
  for (int i = 1; i < t->n; i++)
    if (i != pi && t->parent[i] != ws) {
      stack_ctx = true;
      break;
    }
  if (!stack_ctx)
    return false;

  Snap *sn = snap_get(wid);
  bool from_stack = false;
  if (sn != nullptr && sn->master == t->id[0] && sn->n == t->n - 1) {
    for (int i = 0; i < sn->n; i++)
      if (sn->stack[i] == moved) {
        from_stack = true;
        break;
      }
  }
  if (!from_stack || !output_right_of(root, ws))
    return false;

  if (g_debug)
    fprintf(stderr, "выход вправо: %" PRId64 " → соседний выход\n", moved);
  BATCH_MOVE_SHORTF(b, moved, "[con_id=%" PRId64 "] move right", moved);
  return true;
}

/* Пачка меняет мастера, но Tiled собран из дерева до команд. Хвост
   retile_finish вешает pre-swap токен на t->id[0]; без переноса слота
   токен уехал бы на прежнего мастера, и отдельный reconcile тратил бы
   раунд на его возврат. В этом окне спавн успел бы свапнуться не с тем
   контейнером. Порядок стопки и геометрию не восстанавливаем: любая
   такая пачка структурная, снимок всё равно сбрасывается. */
static void retile_retarget_master(Tiled *t, int64_t master) {
  if (t == nullptr || master <= 0)
    return;
  int i = idx_of(t, master);
  if (i > 0) {
    int64_t id = t->id[0];
    t->id[0] = t->id[i];
    t->id[i] = id;
    int64_t rw = t->rw[0];
    t->rw[0] = t->rw[i];
    t->rw[i] = rw;
    json_object *p = t->parent[0];
    t->parent[0] = t->parent[i];
    t->parent[i] = p;
  }
  t->master_id = master;
}

/* Боковой драг мастера внутрь стопки создал вложенный контейнер sc
   внутри outer_sc (прямого ребёнка ws): выводим верх outer_sc в мастер,
   мастера вводим в outer_sc и распускаем опустевшую 2-оконную обёртку
   за одну пачку. */
static bool retile_demote_nested(json_object *ws, Tiled *t, int pi,
                                 json_object *sc, const char *mk_m,
                                 const char *mk_s, const char *mk_p,
                                 CmdBatch *b) {
  json_object *outer_sc = nullptr;
  int first_outer = -1;
  for (int i = 0; i < t->n; i++) {
    json_object *p = t->parent[i];
    if (p != ws && p != sc && con_direct_child(ws, p)) {
      outer_sc = p;
      first_outer = i;
      break;
    }
  }
  if (outer_sc == nullptr || first_outer < 0)
    return false;

  int ki = idx_of(t, t->partner_id);
  if (ki < 0 || ki == pi || t->partner_id == t->master_id ||
      t->parent[ki] != outer_sc)
    ki = -1;

  bool rot = (ki < 0);
  int who_i = rot ? first_outer : ki;
  int64_t who = t->id[who_i];

  int anch_i = -1;
  for (int i = 0; i < t->n; i++)
    if (i != who_i && t->parent[i] == outer_sc) {
      anch_i = i;
      break;
    }
  if (anch_i < 0)
    return false;

  int64_t anch = t->id[anch_i];
  if (g_debug)
    fprintf(stderr, "демо-влож: pi=%d who=%" PRId64 " anch=%" PRId64 "\n", pi,
            who, anch);

  if (!layout_is(outer_sc, "splitv"))
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] layout splitv", who);
  BATCH_MOVEF(b, who, "[con_id=%" PRId64 "] move left", who);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", who, mk_m);
  /* При rot ниже _p всё равно переедет mark --add (он снимает метку
     глобально), поэтому явный unmark нужен только на возврате. */
  if (t->partner_id == who && !rot)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] unmark %s", who, mk_p);
  if (t->stack_id != anch)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", anch, mk_s);
  BATCH_MOVEF(b, t->id[pi], "[con_id=%" PRId64 "] move container to mark %s",
              t->id[pi], mk_s);
  BATCH_STRUCTF(b, "[con_id=%" PRId64 "] swap container with mark %s",
                t->id[pi], mk_s);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[pi], mk_s);
  if (rot)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[pi], mk_p);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] resize set width %d ppt", who,
                MASTER_PCT);

  json_object *sc_nodes = jarr(sc, "nodes");
  if (sc_nodes != nullptr && json_object_array_length(sc_nodes) == 2) {
    for (int i = 0; i < t->n; i++)
      if (i != pi && t->parent[i] == sc) {
        BATCH_STRUCTF(b, "[con_id=%" PRId64 "] split none", t->id[i]);
        break;
      }
  }
  retile_retarget_master(t, who);
  return true;
}

/* Мастер ушёл в стопку (сырой move right / drag в стопку):
   возврат к партнёру _p или ротация с первым соседом контейнера. */
static bool retile_demote_master(json_object *ws, Tiled *t, int pi,
                                 int64_t moved, const char *mk_m,
                                 const char *mk_s, const char *mk_p,
                                 CmdBatch *b) {
  if (pi < 0 || moved != t->master_id || t->n < 2 || t->parent[pi] == ws)
    return false;

  json_object *sc = t->parent[pi];
  if (!con_direct_child(ws, sc) &&
      retile_demote_nested(ws, t, pi, sc, mk_m, mk_s, mk_p, b))
    return true;

  int first_other = -1;
  for (int i = 0; i < t->n; i++)
    if (i != pi && t->parent[i] == sc) {
      first_other = i;
      break;
    }
  if (first_other < 0)
    return false;

  int ki = idx_of(t, t->partner_id);
  if (ki < 0 || ki == pi || t->partner_id == t->master_id ||
      t->parent[ki] != sc)
    ki = -1;

  bool rot = (ki < 0);
  int64_t who = rot ? t->id[first_other] : t->partner_id;
  bool top_mark = rot || (ki == first_other);

  /* Sway после сырого move right вставляет мастер ровно перед
     держателем _p — это его точный слот зума. Если окна соседние,
     swap лишь переставит их перед тем же move left, и итоговое дерево
     не изменится: без swap меньше движений и промежуточных кадров. */
  bool slot_ready = !rot && ki == pi + 1 && t->parent[pi] == t->parent[ki];

  if (g_debug)
    fprintf(stderr, "демо/возврат: pi=%d ki=%d who=%" PRId64 "%s%s\n", pi, ki,
            who, rot ? " ротация" : " возврат",
            slot_ready ? " (слот готов)" : "");

  if (!slot_ready && (!rot || pi > first_other))
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                  t->id[pi], who);
  if (!layout_is(sc, "splitv"))
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] layout splitv", who);
  BATCH_MOVEF(b, who, "[con_id=%" PRId64 "] move left", who);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", who, mk_m);
  /* При rot ниже _p всё равно переедет mark --add (он снимает метку
     глобально), поэтому явный unmark нужен только на возврате. */
  if (t->partner_id == who && !rot)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] unmark %s", who, mk_p);
  if (rot)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[pi], mk_p);
  if (top_mark)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[pi], mk_s);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] resize set width %d ppt", who,
                MASTER_PCT);
  retile_retarget_master(t, who);
  return true;
}

/* Точный зум (сырой move left из глубины стопки): свап с _m + возврат
   бывшего мастера на точный слот зумированного по снимку. */
static bool retile_exact_zoom(int64_t wid, json_object *ws, Tiled *t,
                              int pi, int64_t moved, const char *mk_m,
                              const char *mk_s, const char *mk_p, CmdBatch *b) {
  if (pi <= 0 || moved == t->master_id || t->parent[pi] != ws ||
      t->master_id <= 0 || t->master_id != t->id[0])
    return false;

  Snap *sn = snap_get(wid);
  int j = -1;
  if (sn != nullptr)
    for (int i = 0; i < sn->n; i++)
      if (sn->stack[i] == t->id[pi]) {
        j = i;
        break;
      }
  if (j < 1)
    return false;
  int wi = idx_of(t, sn->stack[j - 1]);
  if (wi <= 0 || t->parent[wi] == ws)
    return false;

  bool use_s = (j == 1 && t->stack_id == sn->stack[0]);
  char mk_a[24];
  if (!use_s)
    snprintf(mk_a, sizeof mk_a, "_a%" PRId64, wid);
  if (g_debug)
    fprintf(stderr, "точный зум: j=%d над=%" PRId64 "%s\n", j,
            sn->stack[j - 1], use_s ? " (якорь _s)" : " (_a)");

  BATCH_STRUCTF(b, "[con_id=%" PRId64 "] swap container with mark %s",
                t->id[pi], mk_m);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[pi], mk_m);
  /* unmark _p не нужен: следующий mark --add снимает метку глобально. */
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->master_id, mk_p);
  if (!use_s)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", sn->stack[j - 1],
                  mk_a);
  BATCH_MOVEF(b, t->master_id, "[con_id=%" PRId64 "] move container to mark %s",
              t->master_id, use_s ? mk_s : mk_a);
  if (!use_s)
    BATCH_APPENDF(b, "unmark %s", mk_a);
  retile_retarget_master(t, moved);
  return true;
}

/* Диспетчер спец-веток для window::move. */
static bool retile_special(json_object *root, json_object *ws, int64_t wid,
                           Tiled *t, const Act *act, int pi,
                           const char *mk_m, const char *mk_s, const char *mk_p,
                           CmdBatch *b) {
  if (pi < 0)
    return false;
  if (retile_edge_break(ws, t, pi, act->moved, mk_s, b)) {
    /* Яд заканчивается move left вырвавшегося окна — мастером стал
       act->moved, а Tiled ещё помнит прежний слот 0. */
    retile_retarget_master(t, act->moved);
    return true;
  }
  if (retile_output_right(root, ws, wid, t, pi, act->moved, b))
    return true;
  if (retile_demote_master(ws, t, pi, act->moved, mk_m, mk_s, mk_p, b))
    return true;
  if (retile_exact_zoom(wid, ws, t, pi, act->moved, mk_m, mk_s, mk_p, b))
    return true;
  return false;
}

/* Прямой флип мастера
   Перехваченный move up/down на мастере не гоняет нативный move через
   весь стол (Sway успевает разложить его в полноширинные полосы и
   показать промежуточный кадр). Вместо этого меняем мастер и вершину/
   дно стопки одним swap: Sway переносит геометрию слотов, поэтому
   промежуточного кадра нет. Прямой путь — только канонический стол:
   мастер в слоте 0, ws splith, n=2 плоский или n>=3 со splitv-стопкой. */

typedef struct {
  bool down;          /* move down; false = move up */
  int64_t old_master; /* держатель _m до жеста */
  int64_t new_master; /* вершина (up) или дно (down) стопки */
  int64_t anchor;     /* кому останется _s после свопа */
} DirectFlip;

/* Канонический стол: мастер в слоте 0, ws splith, n=2 плоский или
   n>=3 со splitv-стопкой. Общий предикат для прямого флипа и для
   move right мастера — обе ветки требуют одного канона. */
[[nodiscard]] static bool retile_canonical(json_object *ws, const Tiled *t) {
  if (ws == nullptr || t == nullptr || t->n < 2 || t->master_id <= 0 ||
      t->master_id != t->id[0] || idx_of(t, t->master_id) != 0)
    return false;
  if (t->parent[0] != ws || !layout_is(ws, "splith"))
    return false;

  if (t->n == 2)
    return t->parent[1] == ws;

  json_object *sc = t->parent[1];
  if (sc == ws || !con_direct_child(ws, sc) || !layout_is(sc, "splitv"))
    return false;
  for (int i = 1; i < t->n; i++)
    if (t->parent[i] != sc)
      return false;
  return true;
}

[[nodiscard]] static bool retile_direct_flip_plan(json_object *ws,
                                                  const Tiled *t, bool down,
                                                  DirectFlip *out) {
  if (out == nullptr || !retile_canonical(ws, t))
    return false;

  out->down = down;
  out->old_master = t->id[0];
  out->new_master = down ? t->id[t->n - 1] : t->id[1];
  /* up: прежний мастер становится вершиной стопки;
     down: вершина остаётся, кроме n=2 — там в стопке только мастер. */
  out->anchor = (down && t->n > 2) ? t->id[1] : t->id[0];
  return out->new_master != out->old_master;
}

/* План move right для канонического мастера: нативный Sway свапает
   мастера с вершиной стопки на том же столе, даже если справа есть
   выход. Правый выход остаётся только для n=1 (fallback).
   Пригодную `_p` разбирает control_right: сначала возврат зума, а этот
   план — флип, если памяти нет или она устарела (метка на самом
   мастере, партнёр вне стопки). Не-мастер/неканон — fallback. */
typedef enum {
  RETILE_RIGHT_NONE = 0,
  RETILE_RIGHT_FLIP,
} RetileRight;

[[nodiscard]] static RetileRight retile_master_right_plan(
    json_object *root, json_object *ws, const Tiled *t, int64_t focused) {
  (void)root; /* выход вправо больше не приоритетнее стопки */
  if (ws == nullptr || t == nullptr || focused <= 0 ||
      focused != t->master_id)
    return RETILE_RIGHT_NONE;
  if (!retile_canonical(ws, t))
    return RETILE_RIGHT_NONE;
  return RETILE_RIGHT_FLIP;
}

/* Ширина зоны тайлинга (мастер + стопка): база для проверки доли.
   Нужна всем прямым swap'ам, меняющим мастера. */
[[nodiscard]] static int64_t retile_zone_width(const Tiled *t) {
  if (t == nullptr || t->n < 2)
    return 0;
  if (t->n == 2)
    return t->rw[1];
  json_object *sc = t->parent[1];
  json_object *zr = jget(sc, "rect");
  return (zr != nullptr) ? jint(zr, "width") : 0;
}

[[nodiscard]] static bool retile_direct_flip_batch(CmdBatch *b,
                                                   const Tiled *t,
                                                   const DirectFlip *p,
                                                   const char *mk_m,
                                                   const char *mk_s,
                                                   const char *mk_p) {
  BATCH_STRUCTF(b,
                "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                p->new_master, p->old_master);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", p->new_master, mk_m);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", p->old_master, mk_p);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", p->anchor, mk_s);

  if (!proportions_ok(t, retile_zone_width(t)))
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] resize set width %d ppt",
                  p->new_master, MASTER_PCT);
  return b->ok;
}

/* Перестроить Tiled под результат swap — для снимка стола. */
static void retile_direct_flip_apply(Tiled *t, const DirectFlip *p,
                                     json_object *ws) {
  json_object *sc = (t->n > 2) ? t->parent[1] : ws;
  int64_t old = p->old_master;
  int64_t fresh = p->new_master;
  if (p->down) {
    t->id[0] = fresh;
    t->id[t->n - 1] = old;
    int64_t rw = t->rw[0];
    t->rw[0] = t->rw[t->n - 1];
    t->rw[t->n - 1] = rw;
  } else {
    t->id[0] = fresh;
    t->id[1] = old;
    int64_t rw = t->rw[0];
    t->rw[0] = t->rw[1];
    t->rw[1] = rw;
  }
  t->master_id = fresh;
  t->stack_id = p->anchor;
  t->partner_id = old;
  t->parent[0] = ws;
  if (t->n == 2) {
    t->parent[1] = ws;
  } else {
    for (int i = 1; i < t->n; i++)
      t->parent[i] = sc;
  }
}

/* Флип мастера (сырой move up/down на мастере, когда Sway рассыпал
   стопку в плоскость ws или оставил в однослойной обёртке).
   Минимальная коррекция: один move left нового мастера + swap'ы
   порядка внутри уже собранной Sway обёртки. */
static bool retile_ws_flip(int64_t wid, json_object *ws, Tiled *t,
                           const Act *act, const char *mk_m, const char *mk_s,
                           const char *mk_p, CmdBatch *b) {
  if (act->moved <= 0 || act->moved != t->master_id || t->n < 2 ||
      !flip_tiles_on_ws(ws, t))
    return false;
  int mi = idx_of(t, act->moved);
  bool fup = (mi == 0);
  bool fdn = (mi == t->n - 1);
  if (!fup && !fdn)
    return false;

  int64_t pre[TILED_MAX];
  int pn = 0;
  Snap *sn = snap_get(wid);
  bool sok = sn != nullptr && sn->n == t->n - 1 && sn->master == act->moved;
  for (int i = 0; sok && i < sn->n; i++)
    if (idx_of(t, sn->stack[i]) < 0)
      sok = false;

  if (sok) {
    for (int i = 0; i < sn->n; i++)
      pre[pn++] = sn->stack[i];
  } else {
    int64_t flip[TILED_MAX];
    int fn = 0;
    for (int i = 0; i < t->n; i++)
      if (t->id[i] != act->moved)
        flip[fn++] = t->id[i];
    for (int i = fn - 1; i >= 0; i--)
      pre[pn++] = flip[i];
  }

  int64_t who = fup ? pre[0] : pre[pn - 1];
  if (idx_of(t, who) < 0)
    return false;

  int64_t anch = fup ? act->moved : (pn >= 2 ? pre[0] : act->moved);
  if (g_debug)
    fprintf(stderr, "флип мастера: %s, в мастер %" PRId64 "\n",
            fup ? "вверх" : "вниз", who);

  /* Желаемый порядок стопки. Вверх: прежний мастер — её вершина,
     остальные — как до жеста. Вниз: прежний порядок, мастер — в дно. */
  int64_t want[TILED_MAX];
  int wn = 0;
  if (fup) {
    want[wn++] = act->moved;
    for (int i = 1; i < pn; i++)
      want[wn++] = pre[i];
  } else {
    for (int i = 0; i < pn - 1; i++)
      want[wn++] = pre[i];
    want[wn++] = act->moved;
  }

  /* move left вытаскивает нового мастера и сам собирает остальных в
     splitv-обёртку, сохраняя их порядок из сырого дерева. Дальше
     переставляем окна внутри обёртки через swap: это не move-события
     и не отдельные перелёты окон. */
  int64_t rest[TILED_MAX];
  int rn = 0;
  for (int i = 0; i < t->n; i++)
    if (t->id[i] != who)
      rest[rn++] = t->id[i];
  if (rn != wn)
    return false;

  BATCH_MOVEF(b, who, "[con_id=%" PRId64 "] move left", who);
  for (int i = 0; i < wn; i++) {
    if (rest[i] == want[i])
      continue;
    int j = -1;
    for (int q = i + 1; q < wn; q++)
      if (rest[q] == want[i]) {
        j = q;
        break;
      }
    if (j < 0)
      return false;
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                  rest[i], want[i]);
    int64_t tmp = rest[i];
    rest[i] = rest[j];
    rest[j] = tmp;
  }
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", who, mk_m);
  /* Прежний держатель _p снимется сам следующим mark --add _p. */
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", act->moved, mk_p);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", anch, mk_s);
  if (wn == 1) /* n=2: обёртка с одним окном распускается */
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] split none", want[0]);
  BATCH_APPENDF(b, "[con_id=%" PRId64 "] resize set width %d ppt", who,
                MASTER_PCT);
  retile_retarget_master(t, who);
  t->stack_id = anch;
  t->partner_id = act->moved;
  return true;
}

static void retile_ws_restruct(json_object *ws, const Tiled *t,
                               CmdBatch *b) {
  /* Флип мастера уже пробовали в retile_ws до побега/реструктуризации.
     Если контейнер стопки жив (или ws tabbed/stacked), достаточно
     вернуть самому ws splith — без выдергивания и повторного сбора
     всех окон стопки. */
  if (layout_is(ws, "tabbed") || layout_is(ws, "stacked") ||
      !all_tiles_on_ws(ws, t)) {
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] layout splith", t->id[0]);
    return;
  }
  BATCH_MOVEF(b, t->id[0], "[con_id=%" PRId64 "] move left", t->id[0]);
}

/* Якорь вставки для DFS-порядка: первый лист стопки t->id[1], а если
   он лежит в контейнере — последний лист его непрерывного прогона.
   move container to mark вставляет окно сразу за меткой, поэтому
   якорь-последний добавляет «хвост» после прогона, сохраняя DFS. */
static int dfs_stack_anchor(const Tiled *t) {
  int first = 1;
  if (t->n <= first)
    return first;
  json_object *p = t->parent[first];
  int last = first;
  for (int i = first + 1; i < t->n; i++) {
    if (t->parent[i] != p)
      break;
    last = i;
  }
  return last;
}

/* Сборка splitv-стопки для n >= 3 и выравнивание ширины мастера.
   ai — слот якоря _s; обычный путь берёт best_stack_anchor, DFS-путь —
   dfs_stack_anchor. dfs_order также запрещает «вытеснение» старого
   мастера: его место в стопке задаёт сам DFS-порядок. */
static void retile_build_stack_at(json_object *ws, const Tiled *t, int64_t m,
                                  int ai, int64_t displaced, bool zoomed,
                                  bool escaped, uint64_t struct_before,
                                  bool dfs_order, const char *mk_s,
                                  const char *mk_p, CmdBatch *b) {
  int64_t a = t->id[ai];
  json_object *ac = t->parent[ai];
  bool flat = (ac == ws);

  if (!flat && !con_direct_child(ws, ac))
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] split none", jint(ac, "id"));

  if (!dfs_order && displaced < 0 && t->master_id > 0 &&
      t->master_id != m) {
    int mi = idx_of(t, t->master_id);
    if (mi > 0 && t->parent[mi] != ac)
      displaced = t->master_id;
  }

  if (t->stack_id != a)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", a, mk_s);
  if (flat)
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] split vertical", a);
  else if (!layout_is(ac, "splitv"))
    BATCH_STRUCTF(b, "[con_id=%" PRId64 "] layout splitv", a);

  for (int i = t->n - 1; i >= 1; i--) {
    if (i == ai || t->id[i] == displaced || (!flat && t->parent[i] == ac))
      continue;
    BATCH_MOVEF(b, t->id[i], "[con_id=%" PRId64 "] move container to mark %s",
                t->id[i], mk_s);
  }

  if (displaced > 0 && displaced != a) {
    int di = idx_of(t, displaced);
    if (di > 0) {
      if (t->parent[di] == ws)
        BATCH_MOVEF(b, displaced,
                    "[con_id=%" PRId64 "] move container to mark %s", displaced,
                    mk_s);
      BATCH_STRUCTF(b, "[con_id=%" PRId64 "] swap container with mark %s",
                    displaced, mk_s);
      BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", displaced, mk_s);
      if (zoomed)
        BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", displaced, mk_p);
    }
  }

  /* В DFS-режиме якорь вставки — низ прогона, а _s по канону стоит на
     вершине стопки (t->id[1]). Возвращаем метку наверх. */
  if (dfs_order && ai != 1 && t->id[1] != a)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] mark --add %s", t->id[1], mk_s);

  int64_t zone_w = 0;
  if (!flat) {
    json_object *zr = jget(ac, "rect");
    if (zr != nullptr)
      zone_w = jint(zr, "width");
  }
  /* resize обязателен после любой структурной пачки: move left/swap
     заставляют Sway пересчитать доли split'а уже после снимка, и
     proportions_ok по старому дереву врёт (наблюдали 55% → 52.6%
     после серии move up). Пустой ретайл счётчик не двигает — лишних
     команд в простое нет. Счётчик проверяем после своих move/swap. */
  if (escaped || g_struct_sent > struct_before || !proportions_ok(t, zone_w))
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] resize set width %d ppt", m,
                  MASTER_PCT);
}

static void retile_build_stack(json_object *ws, const Tiled *t, int64_t m,
                               int64_t displaced, bool zoomed, bool escaped,
                               uint64_t struct_before, bool dfs_order,
                               const char *mk_s, const char *mk_p,
                               CmdBatch *b) {
  int ai = dfs_order ? dfs_stack_anchor(t) : best_stack_anchor(ws, t);
  retile_build_stack_at(ws, t, m, ai, displaced, zoomed, escaped,
                        struct_before, dfs_order, mk_s, mk_p, b);
}

/* Пачка построена по снимку дерева, но Sway мог применить пользовательский
   space/drag между GET_TREE и отправкой: окно с меткой _s/_m уже плавает,
   и move/swap к этой метке утащит в float ещё одно тайловое окно. Перед
   отправкой сверяемся со свежим деревом; при расхождении пачку не шлём. */
static bool g_retile_retry = false;

/* Метки — единственный адрес в пачке, который Sway ищет сам: если
   держатель успел уплыть в floating, move/swap к метке утащит за ним
   ещё одно тайловое окно. Пачки без адресации по меткам сверять не
   нужно — они не создают этой гонки. */
[[nodiscard]] static bool batch_targets_mark(const CmdBatch *b) {
  return strstr(b->buf, "to mark ") != nullptr ||
         strstr(b->buf, "with mark ") != nullptr;
}

[[nodiscard]] static json_object *find_ws_by_id(json_object *n, int64_t wid);

[[nodiscard]] static bool tiled_same(const Tiled *a, const Tiled *b) {
  if (a->n != b->n || a->has_fs != b->has_fs ||
      a->master_id != b->master_id || a->stack_id != b->stack_id ||
      a->partner_id != b->partner_id)
    return false;
  for (int i = 0; i < a->n; i++) {
    if (a->id[i] != b->id[i])
      return false;
    int64_t pa = (a->parent[i] != nullptr) ? jint(a->parent[i], "id") : 0;
    int64_t pb = (b->parent[i] != nullptr) ? jint(b->parent[i], "id") : 0;
    if (pa != pb)
      return false;
  }
  return true;
}

[[nodiscard]] static bool retile_state_changed(int fd, const Tiled *before,
                                               int64_t wid) {
  json_object *tree = get_tree(fd);
  if (tree == nullptr)
    return true;
  json_object *ws = find_ws_by_id(tree, wid);
  bool changed = true;
  if (ws != nullptr) {
    char mk_m[24], mk_s[24], mk_p[24];
    snprintf(mk_m, sizeof mk_m, "_m%" PRId64, wid);
    snprintf(mk_s, sizeof mk_s, "_s%" PRId64, wid);
    snprintf(mk_p, sizeof mk_p, "_p%" PRId64, wid);
    Tiled now;
    memset(&now, 0, sizeof now);
    now.master_id = -1;
    now.stack_id = -1;
    now.partner_id = -1;
    collect(ws, ws, mk_m, mk_s, mk_p, &now);
    changed = !tiled_same(before, &now);
  }
  json_object_put(tree);
  return changed;
}

static bool retile_finish(int fd, int64_t wid, json_object *ws, const Tiled *t,
                          const Tiled *before, const Act *act,
                          uint64_t struct_before, CmdBatch *b) {
  if (act->died_ws == wid && act->died_win > 0 && t->master_id <= 0 &&
      g_focus_ws == wid && g_focus_win == act->died_win)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] focus", t->id[0]);

  /* Токен pre-swap едет за мастером: после успешной пачки t.id[0] —
     канонический мастер. Пустую пачку при уже стоящем на мастере
     токене не шлём: иначе каждая сверка рождает лишний mark и событие,
     а за ним ещё раунд reconcile. Если токен отстал (holder не мастер),
     метка всё равно уйдёт и починит его. */
  bool token_added = false;
  PsRule *pr = ps_find(wid);
  bool token_ok = pr != nullptr && pr->holder == t->id[0];
  if (t->n > 0 && t->id[0] > 0 && (b->off > 0 || !token_ok)) {
    char guard[GUARD_MAX];
    if (ws_guard(guard, sizeof guard, jstr(ws, "name")))
      token_added = ps_append_master_token(b, wid, t->id[0], guard);
  }

  /* Бросок мышью — тоже фокус за окном. Sway 1.9 при переносе на другой
     выход оставляет фокус на прежнем столе; команда focus в конце пачки
     возвращает его брошенному окну, не меняя раскладку. */
  if (act->dfs_order && act->moved > 0 && idx_of(t, act->moved) >= 0)
    BATCH_APPENDF(b, "[con_id=%" PRId64 "] focus", act->moved);

  if (!b->ok) {
    if (b->off == 0) {
      batch_abort(b);
      snap_evict(wid);
      return false;
    }
    /*
     * Пачка не влезла в RETILE_BATCH: первая же неудавшаяся команда
     * обрывает накопление, но валидный префикс уже собран. Отправляем
     * его, чтобы не терять полезную работу, а эхо откатываем целиком —
     * часть команд потеряна, и снимок по этой пачке недостоверен.
     * true обязателен: он заставляет reconcile повторить обход и
     * довести стол до канона следующими раундами.
     */
    if (batch_targets_mark(b) && retile_state_changed(fd, before, wid)) {
      batch_abort(b);
      snap_evict(wid);
      g_retile_retry = true;
      return true;
    }
    bool sent_ok;
    ps_unmark_token(fd, wid);
    sent_ok = batch_send(fd, b);
    echo_rollback(b->echo_lo);
    g_echo_batch_lo = g_echo_seq;
    fprintf(stderr,
            "sms: пачка ретайла переполнена (ws=%" PRId64 ", %zu байт%s) — "
            "отправлен префикс, нужен ещё раунд\n",
            wid, b->off, sent_ok ? "" : ", отправка не удалась");
    snap_evict(wid);
    return true;
  }
  if (b->off == 0) {
    snap_store_tiles(wid, ws, t);
    return false;
  }
  if (batch_targets_mark(b) && retile_state_changed(fd, before, wid)) {
    batch_abort(b);
    snap_evict(wid);
    g_retile_retry = true;
    if (g_debug)
      fprintf(stderr,
              "retile: ws=%" PRId64 " дерево изменилось — пачка отменена, "
              "повтор\n",
              wid);
    return true;
  }
  ps_unmark_token(fd, wid);
  bool sent_ok = batch_send(fd, b);
  if (token_added) {
    if (sent_ok)
      ps_set_holder(wid, t->id[0]);
    else
      ps_forget_holder(wid);
  }
  if (!sent_ok || g_struct_sent > struct_before)
    snap_evict(wid);
  else
    snap_store_tiles(wid, ws, t);
  return true;
}

/* Снять чужие метки демона с окон этого стола: окно, уехавшее на
   другой выход, уносит _m/_s/_p старого стола. Без чистки оно
   притворяется мастером/вершиной чужого воркспейса. */
static void retile_unmark_foreign(json_object *n, int64_t wid, CmdBatch *b) {
  json_object *nodes = jarr(n, "nodes");
  if (nodes != nullptr && json_object_array_length(nodes) > 0) {
    size_t cnt = json_object_array_length(nodes);
    for (size_t i = 0; i < cnt; i++)
      retile_unmark_foreign(json_object_array_get_idx(nodes, i), wid, b);
    return;
  }
  if (!is_tiled(n))
    return;
  json_object *marks = jarr(n, "marks");
  if (marks == nullptr)
    return;
  int64_t cid = jint(n, "id");
  size_t mc = json_object_array_length(marks);
  for (size_t i = 0; i < mc; i++) {
    json_object *m = json_object_array_get_idx(marks, i);
    const char *s = m != nullptr ? json_object_get_string(m) : nullptr;
    int64_t mws = 0;
    bool ps_temp = false;
    bool foreign_struct = parse_daemon_mark(s, nullptr, &mws) && mws != wid;
    /* Pre-swap-токен тоже привязан к столу: окно, приехавшее с другого
       выхода, не должно тянуть за собой правило чужого стола. Владельца
       ищем по строке метки: после пересоздания стола Sway выдаёт новый
       id, а токен переиспользуется вместе с правилом на имя. Временную
       метку `_psn` не трогаем — она живёт внутри одной команды правила. */
    bool foreign_token = parse_ps_mark(s, nullptr, nullptr, &ps_temp) &&
                         !ps_temp && !ps_owns_token(wid, s);
    if (foreign_struct || foreign_token)
      BATCH_APPENDF(b, "[con_id=%" PRId64 "] unmark %s", cid, s);
  }
}

/* Событие move пришло от броска мышью? У drag в событии ещё старый
   rect (Sway сериализует контейнер до раскладки), у команды move — новый.
   Допуск 2 px: рамки/округление не должны превращать команду в drag.
   Кросс-выходной бросок сюда тоже попадает: его rect остался в
   координатах источника, а живой слот уже на принимающем столе. Поэтому
   отдельной ветки «событие вне стола = команда» нет: иначе любой бросок
   на другой выход считался бы командой и новичок становился мастером
   вопреки точке броска. */
[[nodiscard]] static bool move_event_is_drag(const Tiled *t, int pi,
                                             const Act *act) {
  if (pi < 0 || !act->ev_rect)
    return false;
  int64_t dx = t->rx[pi] - act->ev_x;
  int64_t dy = t->ry[pi] - act->ev_y;
  int64_t dw = t->rw[pi] - act->ev_w;
  int64_t dh = t->rh[pi] - act->ev_h;
  if (dx < 0)
    dx = -dx;
  if (dy < 0)
    dy = -dy;
  if (dw < 0)
    dw = -dw;
  if (dh < 0)
    dh = -dh;
  return dx > 2 || dy > 2 || dw > 2 || dh > 2;
}

/* Retile: канонический ребилд одного воркспейса. */

static bool retile_ws(int fd, json_object *root, json_object *ws,
                      const Act *act) {
  int64_t wid = jint(ws, "id");
  if (wid <= 0)
    return false;
  char mk_m[24], mk_s[24], mk_p[24];
  snprintf(mk_m, sizeof mk_m, "_m%" PRId64, wid);
  snprintf(mk_s, sizeof mk_s, "_s%" PRId64, wid);
  snprintf(mk_p, sizeof mk_p, "_p%" PRId64, wid);

  Tiled t;
  memset(&t, 0, sizeof t);
  t.master_id = -1;
  t.stack_id = -1;
  t.partner_id = -1;
  json_object *wr = jget(ws, "rect");
  t.ws_x = (wr != nullptr) ? jint(wr, "x") : 0;
  t.ws_y = (wr != nullptr) ? jint(wr, "y") : 0;
  t.ws_w = (wr != nullptr) ? jint(wr, "width") : 0;
  t.ws_h = (wr != nullptr) ? jint(wr, "height") : 0;
  collect(ws, ws, mk_m, mk_s, mk_p, &t);
  Tiled before = t; /* снимок до построения пачки: для сверки перед send */
  if (t.has_fs) {
    /* swap container with con_id переносит fullscreen_mode на второй
       контейнер. Пока окно в fullscreen, стол не трогаем: раскладка
       под ним чинится событием fullscreen_mode=0. */
    snap_evict(wid);
    if (g_debug)
      fprintf(stderr, "retile: ws=%" PRId64 " fullscreen — пропуск\n", wid);
    return false;
  }
  if (t.n == 0)
    return retile_empty_ws(fd, ws, wid, act);

  if (g_debug)
    fprintf(stderr,
            "retile: ws=%" PRId64 " n=%d p0ws=%d splith=%d "
            "m=%" PRId64 " mid=%" PRId64 " sid=%" PRId64 "\n",
            wid, t.n, t.parent[0] == ws, layout_is(ws, "splith"), t.id[0],
            t.master_id, t.stack_id);

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  uint64_t struct_before = g_struct_sent;

  int pi = idx_of(&t, act->moved);
  /* Sway шлёт window::move и на команду move, и на бросок мышью. У
     drag в событии ещё старый rect (контейнер сериализован до
     раскладки), у команды — уже новый. Сверяем с живым слотом: драг
     канонизируем по DFS, команду — прежними спец-ветками. */
  bool dfs_order = act->dfs_order || move_event_is_drag(&t, pi, act);
  if (g_debug && dfs_order && act->ev_rect)
    fprintf(stderr,
            "drag: ws=%" PRId64 " moved=%" PRId64 " pi=%d ev=%" PRId64
            ",%" PRId64 " %" PRId64 "x%" PRId64 " live=%" PRId64 ",%" PRId64
            " %" PRId64 "x%" PRId64 "\n",
            wid, act->moved, pi, act->ev_x, act->ev_y, act->ev_w, act->ev_h,
            pi >= 0 ? t.rx[pi] : -1, pi >= 0 ? t.ry[pi] : -1,
            pi >= 0 ? t.rw[pi] : -1, pi >= 0 ? t.rh[pi] : -1);
  Act round = *act;
  round.dfs_order = dfs_order;
  act = &round;

  retile_unmark_foreign(ws, wid, &b);

  if (!dfs_order &&
      retile_special(root, ws, wid, &t, act, pi, mk_m, mk_s, mk_p, &b))
    return retile_finish(fd, wid, ws, &t, &before, act, struct_before, &b);

  /* Кандидат: зум или новое окно при живой _m в слоте 0. При drag
     порядок задаёт сам бросок: двигать окно в мастер нельзя. */
  int64_t displaced = -1;
  bool zoomed = false;
  if (!dfs_order) {
    int cand = -1;
    if (pi > 0 && act->moved != t.master_id && t.parent[pi] == ws)
      cand = pi;
    if (cand < 0 && act->promote > 0) {
      int ni = idx_of(&t, act->promote);
      if (ni > 0)
        cand = ni;
    }
    if (cand > 0 && (t.master_id <= 0 || t.master_id == t.id[0])) {
      displaced = t.id[0];
      zoomed = (cand == pi);
      /* Канонический стол адресуем меткой: если дерево успело
         измениться, метка всё равно указывает на мастера. Сырой стол
         без _m в слоте 0 — только по con_id: метки может не быть. */
      if (t.master_id == t.id[0])
        BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] swap container with mark %s",
                      t.id[cand], mk_m);
      else
        BATCH_STRUCTF(
            &b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
            t.id[cand], t.id[0]);
      int64_t tid = t.id[cand];
      t.id[cand] = t.id[0];
      t.id[0] = tid;
    }
  }

  /* Побег из плена / флип мастера / реструктуризация. */
  bool escaped = false;
  /* Флип идёт раньше побега: после сырого move down на n=2 окно стопки
     лежит в однослойной обёртке, и побег тратит на неё лишние
     reconcile-раунды. */
  if (!dfs_order && t.n > 1 && act->moved > 0 &&
      act->moved == t.master_id && !layout_is(ws, "splith") &&
      retile_ws_flip(wid, ws, &t, act, mk_m, mk_s, mk_p, &b))
    return retile_finish(fd, wid, ws, &t, &before, act, struct_before, &b);
  if (t.parent[0] != ws && t.n > 1) {
    json_object *pw = t.parent[0];
    json_object *pch = jarr(pw, "nodes");
    size_t pn = (pch != nullptr) ? json_object_array_length(pch) : 0;
    const char *pl = jstr(pw, "layout");
    if (pn <= 1) {
      BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] split none", t.id[0]);
    } else {
      if (pl == nullptr || strcmp(pl, "splitv") != 0)
        BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] layout splitv", t.id[0]);
      BATCH_MOVEF(&b, t.id[0], "[con_id=%" PRId64 "] move left", t.id[0]);
    }
    t.parent[0] = ws;
    escaped = true;
  } else if (t.parent[0] == ws && !layout_is(ws, "splith") && t.n > 1) {
    retile_ws_restruct(ws, &t, &b);
    return retile_finish(fd, wid, ws, &t, &before, act, struct_before, &b);
  }

  int64_t m = t.id[0];
  /* Кросс-выходной бросок на левый край: Sway ставит брошенное окно
     первым, а прежнего мастера может оставить в конце DFS. Позиция
     «левее мастера» означает промоушен, поэтому прежний мастер должен
     вернуться наверх стопки, как при обычном drag left. Бросок в стопку
     сюда не попадает: там первый лист DFS — действующий мастер. */
  if (dfs_order && displaced < 0 && act->moved > 0 && act->moved == m &&
      t.master_id > 0 && t.master_id != m)
    displaced = t.master_id;
  if (t.master_id != m) {
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", m, mk_m);
    if (t.partner_id > 0) {
      BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", t.partner_id, mk_p);
      /* _p снят — снимок не должен помнить прежнего держателя: иначе
         слепые spawn/death сочтут, что память на столе ещё есть. */
      t.partner_id = -1;
    }
  } else if (act->moved > 0 && act->moved == t.partner_id &&
             act->moved != t.master_id) {
    BATCH_APPENDF(&b, "unmark %s", mk_p);
    t.partner_id = -1;
  }

  if (t.n == 1) {
    if (act->died_ws == wid && act->died_win > 0 && t.master_id <= 0 &&
        t.parent[0] != ws)
      BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] split none", t.id[0]);
    /* Одинокое окно не может быть вершиной стопки. После drag мастера
       на другой выход на источнике остаётся _s без _m; если не снять
       её здесь, окно унесёт обе метки при следующем перемещении. */
    if (t.stack_id == t.id[0])
      BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", t.id[0], mk_s);
    return retile_finish(fd, wid, ws, &t, &before, act, struct_before, &b);
  }

  if (t.n == 2) {
    int64_t s = t.id[1];
    if (t.parent[1] != ws)
      BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] split none", s);
    if (t.stack_id != s)
      BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", s, mk_s);
    /* Как и для n>=3: структурные команды могли изменить долю уже
       после снимка — тогда resize нужен независимо от proportions_ok. */
    if (escaped || g_struct_sent > struct_before || !proportions_ok(&t, t.rw[1]))
      BATCH_APPENDF(&b, "[con_id=%" PRId64 "] resize set width %d ppt", m,
                    MASTER_PCT);
    return retile_finish(fd, wid, ws, &t, &before, act, struct_before, &b);
  }

  retile_build_stack(ws, &t, m, displaced, zoomed, escaped, struct_before,
                     dfs_order, mk_s, mk_p, &b);
  return retile_finish(fd, wid, ws, &t, &before, act, struct_before, &b);
}

/* есть ли в поддереве n узел с id == cid */
[[nodiscard]] static bool ws_has_cid(json_object *n, int64_t cid) {
  if (cid <= 0)
    return false;
  if (jint(n, "id") == cid)
    return true;
  json_object *nodes = jarr(n, "nodes");
  if (nodes != nullptr) {
    size_t cnt = json_object_array_length(nodes);
    for (size_t i = 0; i < cnt; i++)
      if (ws_has_cid(json_object_array_get_idx(nodes, i), cid))
        return true;
  }
  json_object *fl = jarr(n, "floating_nodes");
  if (fl != nullptr) {
    size_t cnt = json_object_array_length(fl);
    for (size_t i = 0; i < cnt; i++)
      if (ws_has_cid(json_object_array_get_idx(fl, i), cid))
        return true;
  }
  return false;
}

static bool retile_all(int fd, json_object *root, json_object *n,
                       const Act *act, int64_t target_cid) {
  bool any = false;
  const char *type = jstr(n, "type");
  if (type != nullptr && strcmp(type, "workspace") == 0) {
    if (target_cid > 0 && !ws_has_cid(n, target_cid))
      return false;
    return retile_ws(fd, root, n, act);
  }
  json_object *nodes = jarr(n, "nodes");
  if (nodes == nullptr)
    return false;
  size_t cnt = json_object_array_length(nodes);
  for (size_t i = 0; i < cnt; i++)
    any |= retile_all(fd, root, json_object_array_get_idx(nodes, i), act,
                      target_cid);
  return any;
}

static void reconcile_act(int fd, const Act *act, int64_t target_cid) {
  for (int i = 0; i < 4; i++) {
    json_object *tree = get_tree(fd);
    if (tree == nullptr)
      return;
    bool any = retile_all(fd, tree, tree, act, target_cid);
    json_object_put(tree);
    if (g_debug)
      fprintf(stderr, "reconcile: раунд %d, команды=%d\n", i, any ? 1 : 0);
    if (!any)
      break;
  }
}

static void reconcile(int fd) { reconcile_act(fd, &ACT_NONE, 0); }

[[nodiscard]] static bool master_out_of_slot(const Tiled *t) {
  return t->n >= 2 && t->master_id > 0 && t->master_id != t->id[0] &&
         idx_of(t, t->master_id) > 0;
}

[[nodiscard]] static bool structure_drift(const Tiled *t, json_object *ws) {
  if (t->n < 2 || t->master_id <= 0)
    return false;
  if (master_out_of_slot(t))
    return true;
  if (t->parent[0] != ws)
    return true;
  if (!layout_is(ws, "splith"))
    return true;
  /* _s — якорь вершины стопки. Если метка уехала вместе с брошенным
     окном на дно, структура ещё валидна, но следующий move/zoom
     возьмёт неверный якорь. Отсутствие _s не лечим здесь: этим
     занимаются пути спавна/ретайла. */
  if (t->stack_id > 0 && t->stack_id != t->id[1])
    return true;
  if (t->n == 2)
    return t->parent[1] != ws;
  json_object *sc = nullptr;
  for (int i = 1; i < t->n; i++) {
    if (t->parent[i] == ws)
      return true;
    if (sc == nullptr)
      sc = t->parent[i];
    else if (t->parent[i] != sc)
      return true;
  }
  if (sc == nullptr)
    return true;
  if (!con_direct_child(ws, sc))
    return true;
  return layout_is(sc, "splith");
}

/* Watchdog читает дерево раньше, чем демон получает window::new/close:
   Sway уже вставил или убрал узел, а событие ещё в очереди. Если число
   окон разошлось со снимком, это спавн или смерть в полёте — не лечим
   дрейф несколько тиков, чтобы событие успело отработать своим путём.
   После WATCHDOG_DEFER_TICKS лечим как обычно: потерянное событие не
   должно держать дрейф вечно. */
constexpr int WATCHDOG_DEFER_TICKS = 3;
constexpr int WATCHDOG_DEFER_SLOTS = 16;

/* Спавн/смерть в полёте и смена layout ждут window::move, но по разным
   причинам, поэтому счётчики не должны сбивать друг друга. */
typedef enum { WD_DEFER_COUNT = 0, WD_DEFER_LAYOUT } WdDeferKind;

typedef struct {
  int64_t ws;
  int n;
  int ticks;
  WdDeferKind kind;
} WdDefer;

static WdDefer g_wd_defer[WATCHDOG_DEFER_SLOTS];

static void wd_defer_forget(int64_t wid) {
  for (int i = 0; i < WATCHDOG_DEFER_SLOTS; i++)
    if (g_wd_defer[i].ws == wid)
      g_wd_defer[i] = (WdDefer){0};
}

/* Отложенный дрейф обязан досчитать тики, даже если дерево не меняется:
   иначе кэш сырого дерева навсегда скрывает стол за «деревья равны». */
[[nodiscard]] static bool wd_defer_pending(void) {
  for (int i = 0; i < WATCHDOG_DEFER_SLOTS; i++)
    if (g_wd_defer[i].ws > 0)
      return true;
  return false;
}

static WdDefer *wd_defer_slot(int64_t wid) {
  WdDefer *free_slot = nullptr;
  for (int i = 0; i < WATCHDOG_DEFER_SLOTS; i++) {
    if (g_wd_defer[i].ws == wid)
      return &g_wd_defer[i];
    if (free_slot == nullptr && g_wd_defer[i].ws == 0)
      free_slot = &g_wd_defer[i];
  }
  /* столы с дрейфом переживут один лишний тик */
  return (free_slot != nullptr) ? free_slot : &g_wd_defer[0];
}

static bool wd_defer_tick(int64_t wid, int n, WdDeferKind kind) {
  WdDefer *d = wd_defer_slot(wid);
  if (d->ws != wid || d->n != n || d->kind != kind) {
    d->ws = wid;
    d->n = n;
    d->kind = kind;
    d->ticks = 0;
  }
  if (d->ticks >= WATCHDOG_DEFER_TICKS)
    return false;
  d->ticks++;
  return true;
}

[[nodiscard]] static bool wd_defer_drift(int64_t wid, int n,
                                         const Snap *sn) {
  if (sn == nullptr) {
    wd_defer_forget(wid);
    return false;
  }
  /* Snap.n — окна стопки, Tiled.n — все окна; у снимка мастер всегда
     первый, поэтому всего окон на единицу больше. */
  int total = (sn->master > 0) ? sn->n + 1 : 0;
  if (n == total) {
    wd_defer_forget(wid);
    return false;
  }
  return wd_defer_tick(wid, n, WD_DEFER_COUNT);
}

/* move up/down мастера Sway применяет до доставки window::move: watchdog
   может увидеть уже перевёрнутый layout и починить его раньше события.
   Тогда восстановительные move-команды оставят эхо, которое съест сам
   жест. Даём очереди событий шанс отработать; если событие потерялось,
   обычное лечение случится после WATCHDOG_DEFER_TICKS. */
[[nodiscard]] static bool wd_defer_layout(int64_t wid, int n) {
  return wd_defer_tick(wid, n, WD_DEFER_LAYOUT);
}

/* Окно из снимка уже не на этом столе, но живо в дереве на другом —
   это перенос, а не close. Sway не шлёт window::move при броске на
   пустой стол, поэтому ждать событие бессмысленно: лечим сразу, иначе
   источник остаётся без мастера до трёх тиков. */
[[nodiscard]] static bool snap_window_moved_out(const Snap *sn,
                                                json_object *ws,
                                                json_object *root) {
  if (sn == nullptr || sn->master <= 0)
    return false;
  if (!ws_has_cid(ws, sn->master) && ws_has_cid(root, sn->master))
    return true;
  for (int i = 0; i < sn->n; i++) {
    int64_t id = sn->stack[i];
    if (id > 0 && !ws_has_cid(ws, id) && ws_has_cid(root, id))
      return true;
  }
  return false;
}

static bool heal_ws_drift(int fd, json_object *root, json_object *ws) {
  int64_t wid = jint(ws, "id");
  if (wid <= 0)
    return false;
  char mk_m[24], mk_s[24], mk_p[24];
  snprintf(mk_m, sizeof mk_m, "_m%" PRId64, wid);
  snprintf(mk_s, sizeof mk_s, "_s%" PRId64, wid);
  snprintf(mk_p, sizeof mk_p, "_p%" PRId64, wid);
  Tiled t;
  memset(&t, 0, sizeof t);
  t.master_id = -1;
  t.stack_id = -1;
  t.partner_id = -1;
  json_object *wr = jget(ws, "rect");
  t.ws_x = (wr != nullptr) ? jint(wr, "x") : 0;
  t.ws_y = (wr != nullptr) ? jint(wr, "y") : 0;
  t.ws_w = (wr != nullptr) ? jint(wr, "width") : 0;
  t.ws_h = (wr != nullptr) ? jint(wr, "height") : 0;
  collect(ws, ws, mk_m, mk_s, mk_p, &t);
  if (t.has_fs) {
    wd_defer_forget(wid);
    return false;
  }

  bool drifted = structure_drift(&t, ws);
  const Snap *sn = snap_peek(wid);
  /* Одинокое окно без _m — тоже дрейф: drag мастера на пустой выход
     Sway не шлёт как window::move, а прежний порог n>=2 оставлял такой
     стол без мастера навсегда. Чужую метку или снимок требуем, чтобы
     не опередить window::new у только что заспавненного окна. */
  if (!drifted && t.n >= 1 && t.master_id <= 0 &&
      (has_foreign_daemon_mark(ws, wid) || sn != nullptr))
    drifted = true;
  if (!drifted) {
    wd_defer_forget(wid);
    return false;
  }
  /* Дрейф только по layout при мастере в слоте 0 — это может быть
     move up/down, чьё event ещё в очереди. Не чиним раньше события. */
  int total = (sn != nullptr && sn->master > 0) ? sn->n + 1 : 0;
  bool count_drift = sn != nullptr && t.n != total;
  bool layout_only = t.n >= 2 && t.master_id == t.id[0] &&
                     t.parent[0] == ws && !layout_is(ws, "splith");
  /* Уехавшее окно не ждёт close-событие: оно уже на другом столе. */
  bool moved_out = snap_window_moved_out(sn, ws, root);
  bool defer = !moved_out &&
               (count_drift ? wd_defer_drift(wid, t.n, sn)
                            : layout_only && wd_defer_layout(wid, t.n));
  if (defer) {
    if (g_debug)
      fprintf(stderr, "watchdog: ws=%" PRId64 " n=%d — %s, пауза\n", wid, t.n,
              count_drift ? "спавн/смерть в полёте"
                          : "layout ждёт window::move");
    return false;
  }

  if (g_debug)
    fprintf(stderr,
            "watchdog: ws=%" PRId64 " дрейф структуры (n=%d p0ws=%d splith=%d "
            "_m=%" PRId64 " slot0=%" PRId64 ") — ретайл\n",
            wid, t.n, t.parent[0] == ws, layout_is(ws, "splith"), t.master_id,
            t.id[0]);
  /* Дрейф без события (в т.ч. нижний бросок мышью, который Sway не
     шлёт как window::move): порядок листьев уже нативный — сохраняем
     его, а не переставляем через best_stack_anchor. */
  Act act = ACT_NONE;
  act.dfs_order = true;
  g_retile_retry = false;
  bool sent = retile_ws(fd, root, ws, &act);
  if (g_retile_retry)
    return false;
  if (!sent)
    wd_raw_forget();
  return sent;
}

static bool heal_walk(int fd, json_object *root, json_object *n,
                      bool *structural) {
  const char *type = jstr(n, "type");
  if (type != nullptr && strcmp(type, "workspace") == 0) {
    uint64_t before = g_struct_sent;
    bool cmd = heal_ws_drift(fd, root, n);
    if (cmd && g_struct_sent > before)
      *structural = true;
    return cmd;
  }
  json_object *nodes = jarr(n, "nodes");
  if (nodes == nullptr)
    return false;
  bool any = false;
  size_t cnt = json_object_array_length(nodes);
  for (size_t i = 0; i < cnt; i++)
    any |= heal_walk(fd, root, json_object_array_get_idx(nodes, i), structural);
  return any;
}

static void watchdog_check(int fd) {
  /* Пока висит отложенный дрейф, кэш «деревья равны» не должен
     останавливать счёт тиков: читаем дерево заново. */
  json_object *tree = get_tree_watchdog(fd, wd_defer_pending());
  if (tree == nullptr)
    return;
  bool structural = false;
  bool any = heal_walk(fd, tree, tree, &structural);
  json_object_put(tree);
  if (!any)
    return;
  wd_raw_forget();
  if (structural) {
    Act act = ACT_NONE;
    act.dfs_order = true;
    reconcile_act(fd, &act, 0);
  }
}

[[nodiscard]] static json_object *find_ws_by_id(json_object *n, int64_t wid) {
  const char *type = jstr(n, "type");
  if (type != nullptr && strcmp(type, "workspace") == 0)
    return (jint(n, "id") == wid) ? n : nullptr;
  json_object *nodes = jarr(n, "nodes");
  if (nodes == nullptr)
    return nullptr;
  size_t cnt = json_object_array_length(nodes);
  for (size_t i = 0; i < cnt; i++) {
    json_object *r = find_ws_by_id(json_object_array_get_idx(nodes, i), wid);
    if (r != nullptr)
      return r;
  }
  return nullptr;
}

static void reconcile_ws(int fd, int64_t wsid) {
  if (wsid <= 0)
    return;
  for (int i = 0; i < 4; i++) {
    json_object *tree = get_tree(fd);
    if (tree == nullptr)
      return;
    json_object *ws = find_ws_by_id(tree, wsid);
    bool any = (ws != nullptr) && retile_ws(fd, tree, ws, &ACT_NONE);
    json_object_put(tree);
    if (!any)
      break;
  }
}
