/* control.inc — control-сокет демона и клиентский режим move up/down/right/left.
 *
 * Демон слушает Unix-сокет в $XDG_RUNTIME_DIR (override SMS_SOCKET).
 * Runtime-бинд запускает `<self> move up|down|right|left`; клиент спрашивает
 * демон, можно ли сделать прямой шаг. Демон отвечает direct/fallback:
 * на direct клиент молчит, на fallback (или недоступном демоне) сам
 * шлёт нативный move в Sway — клавиша не перестаёт работать. */

#include "../sms.h"

static int g_ctl_fd = -1;
static char g_ctl_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static bool control_endpoint(char *out, size_t cap) {
  const char *ov = getenv("SMS_SOCKET");
  if (ov != nullptr && ov[0] != '\0') {
    int n = snprintf(out, cap, "%s", ov);
    return n > 0 && (size_t)n < cap;
  }
  const char *dir = getenv("XDG_RUNTIME_DIR");
  int n;
  if (dir != nullptr && dir[0] != '\0')
    n = snprintf(out, cap, "%s/sway-mstack.sock", dir);
  else
    n = snprintf(out, cap, "/tmp/sway-mstack-%u.sock", (unsigned)getuid());
  return n > 0 && (size_t)n < cap;
}

static bool control_ready(void) { return g_ctl_fd >= 0; }

[[nodiscard]] static bool control_fill_addr(struct sockaddr_un *sa,
                                            const char *path) {
  memset(sa, 0, sizeof *sa);
  sa->sun_family = AF_UNIX;
  if (strlen(path) >= sizeof sa->sun_path)
    return false;
  strcpy(sa->sun_path, path);
  return true;
}

static void control_close(void) {
  if (g_ctl_fd >= 0) {
    close(g_ctl_fd);
    g_ctl_fd = -1;
  }
  if (g_ctl_path[0] != '\0') {
    (void)unlink(g_ctl_path);
    g_ctl_path[0] = '\0';
  }
}

/* Занятый сокет не трогаем. Мёртвый (connect не удался) — снимаем,
   иначе демон после SIGKILL не сможет подняться. */
[[nodiscard]] static bool control_prepare_path(const char *path) {
  struct stat st;
  if (lstat(path, &st) != 0) {
    if (errno == ENOENT)
      return true;
    fprintf(stderr, "sms: control: lstat %s: %s\n", path, strerror(errno));
    return false;
  }
  if (!S_ISSOCK(st.st_mode)) {
    fprintf(stderr, "sms: control: %s существует и не сокет — отказ\n", path);
    return false;
  }
  struct sockaddr_un sa;
  if (!control_fill_addr(&sa, path))
    return false;
  int probe = socket(AF_UNIX, SOCK_STREAM, 0);
  if (probe >= 0) {
    int rc = connect(probe, (struct sockaddr *)&sa, sizeof sa);
    int err = errno;
    close(probe);
    if (rc == 0) {
      fprintf(stderr, "sms: control: %s уже слушает другой процесс\n", path);
      return false;
    }
    if (err != ECONNREFUSED && err != ENOENT) {
      fprintf(stderr, "sms: control: connect %s: %s\n", path, strerror(err));
      return false;
    }
  }
  if (unlink(path) != 0 && errno != ENOENT) {
    fprintf(stderr, "sms: control: unlink %s: %s\n", path, strerror(errno));
    return false;
  }
  return true;
}

[[nodiscard]] static bool control_listen(void) {
  control_close();
  char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
  if (!control_endpoint(path, sizeof path)) {
    fprintf(stderr, "sms: control: путь сокета не влез\n");
    return false;
  }
  if (path[0] != '/') {
    fprintf(stderr, "sms: control: путь сокета должен быть абсолютным\n");
    return false;
  }
  if (!control_prepare_path(path))
    return false;

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    fprintf(stderr, "sms: control: socket: %s\n", strerror(errno));
    return false;
  }
  struct sockaddr_un sa;
  if (!control_fill_addr(&sa, path) ||
      bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
    fprintf(stderr, "sms: control: bind %s: %s\n", path, strerror(errno));
    close(fd);
    return false;
  }
  if (chmod(path, 0600) != 0) {
    fprintf(stderr, "sms: control: chmod %s: %s\n", path, strerror(errno));
    close(fd);
    (void)unlink(path);
    return false;
  }
  if (listen(fd, 16) != 0) {
    fprintf(stderr, "sms: control: listen: %s\n", strerror(errno));
    close(fd);
    (void)unlink(path);
    return false;
  }
  int fl = fcntl(fd, F_GETFL);
  if (fl >= 0)
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
  g_ctl_fd = fd;
  snprintf(g_ctl_path, sizeof g_ctl_path, "%s", path);
  if (g_debug)
    fprintf(stderr, "control: слушает %s\n", path);
  return true;
}

/* Снимок текущего фокуса: дерево, стол, окно и собранные тайлы.
   Оба прямых шага (флип и мастер на выход) начинают одинаково, поэтому
   общая сборка живёт здесь, а не дублируется в каждой ветке. */
typedef struct {
  json_object *tree;
  json_object *ws;
  int64_t ws_id;
  int64_t con_id;
  Tiled tiles;
  char mk_m[24];
  char mk_s[24];
  char mk_p[24];
} ControlFocus;

/* true — фокус пригоден для прямого шага. Даже при false дерево
   остаётся в f->tree, если оно прочиталось: освобождать всегда. */
static bool control_focus(int cmd_fd, ControlFocus *f) {
  memset(f, 0, sizeof *f);
  f->tiles.master_id = -1;
  f->tiles.stack_id = -1;
  f->tiles.partner_id = -1;
  f->tree = get_tree(cmd_fd);
  if (f->tree == nullptr)
    return false;

  json_object *leaf = find_focused(f->tree, nullptr, &f->ws);
  if (leaf == nullptr || f->ws == nullptr || is_floating(leaf))
    return false;
  f->ws_id = jint(f->ws, "id");
  f->con_id = jint(leaf, "id");
  if (f->ws_id <= 0 || f->con_id <= 0)
    return false;

  snprintf(f->mk_m, sizeof f->mk_m, "_m%" PRId64, f->ws_id);
  snprintf(f->mk_s, sizeof f->mk_s, "_s%" PRId64, f->ws_id);
  snprintf(f->mk_p, sizeof f->mk_p, "_p%" PRId64, f->ws_id);
  json_object *wr = jget(f->ws, "rect");
  f->tiles.ws_x = (wr != nullptr) ? jint(wr, "x") : 0;
  f->tiles.ws_y = (wr != nullptr) ? jint(wr, "y") : 0;
  f->tiles.ws_w = (wr != nullptr) ? jint(wr, "width") : 0;
  f->tiles.ws_h = (wr != nullptr) ? jint(wr, "height") : 0;
  collect(f->ws, f->ws, f->mk_m, f->mk_s, f->mk_p, &f->tiles);
  /* fullscreen-окно нельзя двигать swap'ом: режим переедет на соседа */
  return !f->tiles.has_fs;
}

static void control_focus_free(ControlFocus *f) {
  if (f->tree != nullptr)
    json_object_put(f->tree);
  f->tree = nullptr;
}

/* Прямой флип из уже собранного фокуса: мастер меняется с вершиной
   (down=false) или дном (down=true) стопки. Общий шаг для move up/down
   и для move right без правого выхода — там мастер тоже уходит в
   вершину стопки, поэтому путь тот же. */
static bool control_flip_focus(int cmd_fd, ControlFocus *f, bool down) {
  DirectFlip p;
  if (f->con_id != f->tiles.master_id ||
      !retile_direct_flip_plan(f->ws, &f->tiles, down, &p))
    return false;

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  bool done = false;
  if (retile_direct_flip_batch(&b, &f->tiles, &p, f->mk_m, f->mk_s, f->mk_p)) {
    char guard[GUARD_MAX];
    bool token_added = false;
    if (ws_guard(guard, sizeof guard, jstr(f->ws, "name")))
      token_added =
          ps_append_master_token(&b, f->ws_id, p.new_master, guard);
    ps_unmark_token(cmd_fd, f->ws_id);
    if (batch_send(cmd_fd, &b)) {
      if (token_added)
        ps_set_holder(f->ws_id, p.new_master);
      Tiled after = f->tiles;
      retile_direct_flip_apply(&after, &p, f->ws);
      snap_store_tiles(f->ws_id, f->ws, &after);
      done = true;
    } else {
      if (token_added)
        ps_forget_holder(f->ws_id);
      snap_evict(f->ws_id);
    }
  } else {
    batch_abort(&b);
  }
  return done;
}

/* Прямые движения окна стопки: край меняется с мастером одним swap,
   внутренний сдвиг — swap'ом соседей в splitv. Нативный move рассыпал
   бы стопку в полосы на 3–5 кадров. */

/* Снимок: id и ширина едут со слотом, marks остаются на контейнерах. */
static void control_swap_slots(Tiled *t, int i, int j) {
  int64_t id = t->id[i];
  t->id[i] = t->id[j];
  t->id[j] = id;
  int64_t rw = t->rw[i];
  t->rw[i] = t->rw[j];
  t->rw[j] = rw;
}

static bool control_send(int cmd_fd, ControlFocus *f, CmdBatch *b,
                         int64_t token_master) {
  bool token_added = false;
  if (token_master > 0) {
    char guard[GUARD_MAX];
    if (ws_guard(guard, sizeof guard, jstr(f->ws, "name")))
      token_added =
          ps_append_master_token(b, f->ws_id, token_master, guard);
  }
  if (!b->ok) {
    batch_abort(b);
    return false;
  }
  ps_unmark_token(cmd_fd, f->ws_id);
  if (!batch_send(cmd_fd, b)) {
    if (token_added)
      ps_forget_holder(f->ws_id);
    snap_evict(f->ws_id);
    return false;
  }
  if (token_added)
    ps_set_holder(f->ws_id, token_master);
  return true;
}

/* move up на вершине / move down на дне стопки: swap с мастером без
   `_p` — окно стопки не создаёт память зума. */
static bool control_stack_edge_focus(int cmd_fd, ControlFocus *f, bool down) {
  Tiled *t = &f->tiles;
  if (!retile_canonical(f->ws, t))
    return false;
  int idx = down ? t->n - 1 : 1;
  if (idx <= 0 || t->id[idx] != f->con_id)
    return false;

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                f->con_id, t->id[0]);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", f->con_id, f->mk_m);
  /* _p могло остаться на окне от прежнего зума; мастер с _p сломал бы
     приоритет move right, поэтому снимаем только с него. */
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", f->con_id, f->mk_p);
  int64_t anchor = (!down || t->n == 2) ? t->id[0] : t->id[1];
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", anchor, f->mk_s);
  if (!proportions_ok(t, retile_zone_width(t)))
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] resize set width %d ppt",
                  f->con_id, MASTER_PCT);
  if (!control_send(cmd_fd, f, &b, f->con_id))
    return false;

  int64_t old = t->id[0];
  control_swap_slots(t, 0, idx);
  t->master_id = f->con_id;
  if (t->partner_id == f->con_id)
    t->partner_id = -1;
  t->stack_id = (!down || t->n == 2) ? old : t->id[1];
  snap_store_tiles(f->ws_id, f->ws, t);
  return true;
}

/* move up/down внутри стопки: swap с соседом; _s переезжает на новый
   верх, если swap задел вершину. */
static bool control_stack_inner_focus(int cmd_fd, ControlFocus *f, bool down) {
  Tiled *t = &f->tiles;
  if (!retile_canonical(f->ws, t))
    return false;
  int idx = idx_of(t, f->con_id);
  int j = idx + (down ? 1 : -1);
  if (idx <= 0 || j <= 0 || j >= t->n)
    return false;
  int64_t dst = t->id[j];

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                f->con_id, dst);
  if (idx == 1)
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", dst, f->mk_s);
  else if (j == 1)
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", f->con_id, f->mk_s);
  if (!control_send(cmd_fd, f, &b, t->master_id))
    return false;

  control_swap_slots(t, idx, j);
  t->stack_id = t->id[1];
  snap_store_tiles(f->ws_id, f->ws, t);
  return true;
}

/* Зум окна стопки: Sway поднимает окно в мастер, а прежний мастер
   встаёт на его точное место с памятью _p. Общий прямой путь для
   move left (нативный зум) и move right без правого выхода.
   Тот же результат одним swap'ом, без нативного move. */
static bool control_stack_zoom_focus(int cmd_fd, ControlFocus *f) {
  Tiled *t = &f->tiles;
  if (!retile_canonical(f->ws, t))
    return false;
  int idx = idx_of(t, f->con_id);
  if (idx <= 0)
    return false;
  int64_t old = t->id[0];

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                f->con_id, old);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", f->con_id, f->mk_m);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", old, f->mk_p);
  if (idx == 1)
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", old, f->mk_s);
  else
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", old, f->mk_s);
  if (!proportions_ok(t, retile_zone_width(t)))
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] resize set width %d ppt",
                  f->con_id, MASTER_PCT);
  if (!control_send(cmd_fd, f, &b, f->con_id))
    return false;

  control_swap_slots(t, 0, idx);
  t->master_id = f->con_id;
  t->partner_id = old;
  t->stack_id = (idx == 1) ? old : t->id[1];
  snap_store_tiles(f->ws_id, f->ws, t);
  return true;
}

/* Память `_p` пригодна для прямого возврата зума: мастер в слоте 0,
   стол канонический, партнёр лежит в стопке. Устаревшая метка на самом
   мастере или вне стопки сюда не проходит — для неё control_right
   делает обычный флип с вершиной. */
[[nodiscard]] static bool control_return_ready(const ControlFocus *f) {
  const Tiled *t = &f->tiles;
  return f->con_id == t->master_id && t->partner_id > 0 &&
         t->partner_id != t->master_id && retile_canonical(f->ws, &f->tiles) &&
         idx_of(t, t->partner_id) > 0;
}

/* move right на мастере с памятью зума `_p`: возврат к прежнему
   порядку одним swap'ом. Sway при нативном move right свапает мастера
   с вершиной стопки, а демон затем ловит событие и собирает стол
   заново — это и давало дрожание. Здесь мастер меняется местами
   ровно с держателем `_p`: тот возвращается в свой прежний слот,
   `_s` переезжает на нового верха, память `_p` снимается. */
static bool control_master_return_focus(int cmd_fd, ControlFocus *f) {
  Tiled *t = &f->tiles;
  if (!control_return_ready(f))
    return false;
  int ki = idx_of(t, t->partner_id);

  int64_t old = t->id[0];
  int64_t partner = t->partner_id;
  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] swap container with con_id %" PRId64,
                f->con_id, partner);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", partner, f->mk_m);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", partner, f->mk_p);
  if (ki == 1)
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", old, f->mk_s);
  if (!proportions_ok(t, retile_zone_width(t)))
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] resize set width %d ppt", partner,
                  MASTER_PCT);
  if (!control_send(cmd_fd, f, &b, partner))
    return false;

  control_swap_slots(t, 0, ki);
  t->master_id = partner;
  t->partner_id = -1;
  t->stack_id = (ki == 1) ? old : t->id[1];
  snap_store_tiles(f->ws_id, f->ws, t);
  return true;
}

/* move right из стопки при живом правом выходе: ровно один переброс,
   без промежуточной ротации. Метки уезжающего окна снимаем, _s
   перевешиваем на новый верх; исходный стол сразу канонизируем.
   `move container to output` в Sway возвращает фокус исходному столу,
   поэтому окно догоняем явным focus: клавиша уносит фокус с собой. */
static bool control_stack_output_focus(int cmd_fd, ControlFocus *f) {
  Tiled *t = &f->tiles;
  if (!retile_canonical(f->ws, t))
    return false;
  int idx = idx_of(t, f->con_id);
  if (idx <= 0)
    return false;

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_STRUCTF(&b, "[con_id=%" PRId64 "] move container to output right",
                f->con_id);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", f->con_id, f->mk_s);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] unmark %s", f->con_id, f->mk_p);
  int64_t top = (idx == 1) ? ((t->n >= 3) ? t->id[2] : 0) : t->id[1];
  if (top > 0)
    BATCH_APPENDF(&b, "[con_id=%" PRId64 "] mark --add %s", top, f->mk_s);
  BATCH_APPENDF(&b, "[con_id=%" PRId64 "] focus", f->con_id);
  if (!control_send(cmd_fd, f, &b, t->master_id))
    return false;

  snap_evict(f->ws_id);
  reconcile_ws(cmd_fd, f->ws_id);
  return true;
}

/* Прямой флип канонического мастера: swap с вершиной/дном стопки,
   метки, при необходимости resize. Без нативного move и его эха. */
static bool control_direct_move(int cmd_fd, bool down) {
  ControlFocus f;
  bool done = false;
  const char *how = "fallback";
  if (control_focus(cmd_fd, &f)) {
    if (f.con_id == f.tiles.master_id) {
      done = control_flip_focus(cmd_fd, &f, down);
      if (done)
        how = "прямой флип";
    } else {
      int idx = idx_of(&f.tiles, f.con_id);
      bool edge = (idx > 0) &&
                  ((!down && idx == 1) || (down && idx == f.tiles.n - 1));
      if (edge)
        done = control_stack_edge_focus(cmd_fd, &f, down);
      else
        done = control_stack_inner_focus(cmd_fd, &f, down);
      if (done)
        how = edge ? "край стопки" : "сдвиг стопки";
    }
  }
  control_focus_free(&f);
  if (g_debug)
    fprintf(stderr, "ctl: move %s → %s\n", down ? "down" : "up", how);
  return done;
}

/* move right. На мастере — прямой возврат зума по пригодной `_p` либо
   swap с вершиной стопки (как у нативного Sway); правый выход на это не
   влияет. Устаревшая/непригодная `_p` не блокирует флип. На окне
   стопки — один переброс на правый выход, если он есть, иначе прямой
   зум swap'ом. Не-мастер/неканон/floating и n=1 — fallback. */
static bool control_right(int cmd_fd) {
  ControlFocus f;
  bool done = false;
  const char *how = "fallback";
  if (control_focus(cmd_fd, &f)) {
    if (f.con_id == f.tiles.master_id) {
      if (control_return_ready(&f)) {
        if (control_master_return_focus(cmd_fd, &f)) {
          done = true;
          how = "прямой возврат зума";
        }
      } else if (retile_master_right_plan(f.tree, f.ws, &f.tiles, f.con_id) ==
                     RETILE_RIGHT_FLIP &&
                 control_flip_focus(cmd_fd, &f, false)) {
        done = true;
        how = "прямой флип";
      }
    } else if (idx_of(&f.tiles, f.con_id) > 0 &&
               retile_canonical(f.ws, &f.tiles)) {
      if (output_right_of(f.tree, f.ws)) {
        if (control_stack_output_focus(cmd_fd, &f)) {
          done = true;
          how = "соседний выход";
        }
      } else if (control_stack_zoom_focus(cmd_fd, &f)) {
        done = true;
        how = "прямой зум";
      }
    }
  }
  control_focus_free(&f);
  if (g_debug)
    fprintf(stderr, "ctl: move right → %s\n", how);
  return done;
}

/* move left. На окне стопки — прямой зум swap'ом, как нативный Sway:
   окно становится мастером, прежний мастер встаёт на его точный слот
   с памятью _p. Мастер, n=1, неканон/floating/fullscreen — fallback:
   нативный move left уносит мастер на левый выход, и прямой путь не
   должен это блокировать. */
static bool control_left(int cmd_fd) {
  ControlFocus f;
  bool done = false;
  const char *how = "fallback";
  if (control_focus(cmd_fd, &f)) {
    if (f.con_id != f.tiles.master_id &&
        control_stack_zoom_focus(cmd_fd, &f)) {
      done = true;
      how = "прямой зум";
    }
  }
  control_focus_free(&f);
  if (g_debug)
    fprintf(stderr, "ctl: move left → %s\n", how);
  return done;
}

typedef enum {
  CONTROL_MOVE_NONE = 0,
  CONTROL_MOVE_UP,
  CONTROL_MOVE_DOWN,
  CONTROL_MOVE_RIGHT,
  CONTROL_MOVE_LEFT,
} ControlMove;

static ControlMove control_parse_move(const char *req) {
  char dir[8];
  int used = 0;
  if (sscanf(req, "move %7s%n", dir, &used) != 1)
    return CONTROL_MOVE_NONE;
  const char *p = req + used;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    p++;
  if (*p != '\0')
    return CONTROL_MOVE_NONE;
  if (strcasecmp(dir, "up") == 0)
    return CONTROL_MOVE_UP;
  if (strcasecmp(dir, "down") == 0)
    return CONTROL_MOVE_DOWN;
  if (strcasecmp(dir, "right") == 0)
    return CONTROL_MOVE_RIGHT;
  if (strcasecmp(dir, "left") == 0)
    return CONTROL_MOVE_LEFT;
  return CONTROL_MOVE_NONE;
}

static void control_client(int cmd_fd, int cfd) {
  struct pollfd p;
  memset(&p, 0, sizeof p);
  p.fd = cfd;
  p.events = POLLIN;
  char req[64] = {0};
  ssize_t got = -1;
  if (poll(&p, 1, 100) > 0) {
    do {
      got = read(cfd, req, sizeof req - 1);
    } while (got < 0 && errno == EINTR && !g_stop);
    if (got > 0)
      req[got] = '\0';
  }
  ControlMove mv = (got > 0) ? control_parse_move(req) : CONTROL_MOVE_NONE;
  bool direct = false;
  switch (mv) {
  case CONTROL_MOVE_UP:
    direct = control_direct_move(cmd_fd, false);
    break;
  case CONTROL_MOVE_DOWN:
    direct = control_direct_move(cmd_fd, true);
    break;
  case CONTROL_MOVE_RIGHT:
    direct = control_right(cmd_fd);
    break;
  case CONTROL_MOVE_LEFT:
    direct = control_left(cmd_fd);
    break;
  case CONTROL_MOVE_NONE:
    break;
  }
  if (mv != CONTROL_MOVE_NONE) {
    const char *ans = direct ? "direct\n" : "fallback\n";
    (void)write_all(cfd, ans, strlen(ans));
  } else {
    const char ans[] = "error\n";
    (void)write_all(cfd, ans, sizeof ans - 1);
  }
}

static void control_accept(int cmd_fd) {
  for (;;) {
    int cfd = accept(g_ctl_fd, nullptr, nullptr);
    if (cfd < 0) {
      if (errno == EINTR && !g_stop)
        continue;
      return; /* EAGAIN/EWOULDBLOCK или реальная ошибка */
    }
    (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
    control_client(cmd_fd, cfd);
    close(cfd);
  }
}

[[nodiscard]] static int control_connect(void) {
  char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
  if (!control_endpoint(path, sizeof path) || path[0] != '/')
    return -1;
  struct sockaddr_un sa;
  if (!control_fill_addr(&sa, path))
    return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

/* Нативный move в Sway — путь без демона/для неканонических случаев. */
static int control_native_move(const char *dir) {
  int fd = sway_connect();
  if (fd < 0)
    return 1;
  char cmd[24];
  int n = snprintf(cmd, sizeof cmd, "move %s", dir);
  bool ok = n > 0 && (size_t)n < sizeof cmd &&
            ipc_send(fd, RUN_COMMAND, cmd, strlen(cmd));
  if (ok) {
    uint32_t type = RUN_COMMAND;
    uint8_t *reply = ipc_recv(fd, &type, nullptr);
    if (reply == nullptr || type != RUN_COMMAND)
      ok = false;
    else if (strstr((const char *)reply, "\"success\": false") != nullptr ||
             strstr((const char *)reply, "\"success\":false") != nullptr)
      ok = false;
    free(reply);
  }
  close(fd);
  return ok ? 0 : 1;
}

/* Клиент runtime-бинда: прямой путь через демон, иначе нативный move. */
static int control_client_move(const char *dir) {
  bool direct = false;
  int fd = control_connect();
  if (fd >= 0) {
    char req[16];
    int n = snprintf(req, sizeof req, "move %s\n", dir);
    if (n > 0 && (size_t)n < sizeof req && write_all(fd, req, (size_t)n)) {
      struct pollfd p;
      memset(&p, 0, sizeof p);
      p.fd = fd;
      p.events = POLLIN;
      if (poll(&p, 1, 100) > 0) {
        char ans[32];
        ssize_t k;
        do {
          k = read(fd, ans, sizeof ans - 1);
        } while (k < 0 && errno == EINTR && !g_stop);
        if (k > 0) {
          ans[k] = '\0';
          direct = strncmp(ans, "direct", 6) == 0;
        }
      }
    }
    close(fd);
  }
  if (direct)
    return 0;
  return control_native_move(dir);
}
