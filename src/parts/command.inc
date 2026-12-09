/* command.inc — Сборка и отправка команд.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Порядок включения повторяет прежний порядок объявлений в main.c.
 * Пачки через «;», критерии перед каждой командой, get_tree. */

#include "../sms.h"

/* ── Команды: пачка через «;», критерии перед КАЖДОЙ командой ── */

static bool cmd_append(char *buf, size_t cap, size_t *off, const char *cmd) {
  if (*off == 0) /* первая команда новой пачки — низкая граница эха */
    g_echo_batch_lo = g_echo_seq;
  size_t len = strlen(cmd);
  if (*off + len + 3 >= cap) {
    fprintf(stderr, "sms: команда не влезла в пачку: %s\n", cmd);
    return false; /* обрезанная пачка — лучше кричать */
  }
  if (*off > 0) {
    buf[(*off)++] = ';';
    buf[(*off)++] = ' ';
  }
  memcpy(buf + *off, cmd, len);
  *off += len;
  buf[*off] = '\0';
  return true;
}

/* структурная команда: меняет порядок/иерархию (swap/split/layout).
   Отделена от чисто меточных, чтобы retile_ws знал, можно ли сохранить
   снимок после пачки. */
static bool cmd_struct(char *buf, size_t cap, size_t *off, const char *cmd) {
  if (!cmd_append(buf, cap, off, cmd))
    return false;
  g_struct_sent++;
  return true;
}

/* move-команда: пачка + запоминание эха. Swap/mark/resize
   window::move не дают, поэтому их пачки идут через cmd_append/
   cmd_struct и контрольный reconcile им не нужен. */
static bool cmd_move(char *buf, size_t cap, size_t *off, const char *cmd,
                     int64_t id) {
  if (!cmd_struct(buf, cap, off, cmd))
    return false;
  echo_track(id);
  return true;
}

/* move, который обязан отработать сразу (переброс на соседний выход).
   Обычное эхо живёт 500мс; если Sway команду проигнорировал (no-op),
   такая запись провисит полсекунды и может съесть следующий жест
   юзера. Здесь хватает 100мс: событие приходит за миллисекунды,
   а no-op быстро протухает. */
static bool cmd_move_short(char *buf, size_t cap, size_t *off, const char *cmd,
                           int64_t id) {
  if (!cmd_struct(buf, cap, off, cmd))
    return false;
  echo_track_ttl(id, ECHO_TTL_SHORT_MS);
  return true;
}

typedef enum {
  CMD_PLAIN = 0,
  CMD_STRUCT,
  CMD_MOVE,
  CMD_MOVE_SHORT,
} CmdKind;

typedef struct {
  char *buf;
  size_t cap;
  size_t off;
  uint64_t echo_lo;
  bool ok;
} CmdBatch;

static void batch_init(CmdBatch *b, char *buf, size_t cap) {
  b->buf = buf;
  b->cap = cap;
  b->off = 0;
  b->echo_lo = g_echo_seq;
  b->ok = true;
  if (cap > 0)
    b->buf[0] = '\0';
}

static void batch_push(CmdBatch *b, CmdKind kind, int64_t id, const char *cmd) {
  if (!b->ok)
    return;
  bool ok = false;
  switch (kind) {
  case CMD_PLAIN:
    ok = cmd_append(b->buf, b->cap, &b->off, cmd);
    break;
  case CMD_STRUCT:
    ok = cmd_struct(b->buf, b->cap, &b->off, cmd);
    break;
  case CMD_MOVE:
    ok = cmd_move(b->buf, b->cap, &b->off, cmd, id);
    break;
  case CMD_MOVE_SHORT:
    ok = cmd_move_short(b->buf, b->cap, &b->off, cmd, id);
    break;
  }
  if (!ok)
    b->ok = false;
}

static void batch_abort(CmdBatch *b) {
  echo_rollback(b->echo_lo);
  g_echo_batch_lo = g_echo_seq;
  b->ok = false;
}

/* Единый макрос форматирования на чистом C23: строковый литерал идёт
   прямо в snprintf — полная проверка -Wformat=2 без GNU-атрибутов. */
#define BATCH_PUSHF(b, kind, id, ...)                                          \
  do {                                                                         \
    CmdBatch *cmd_b_ = (b);                                                    \
    if (cmd_b_->ok) {                                                          \
      char cmd_buf_[ONE_MAX];                                                  \
      int cmd_len_ = snprintf(cmd_buf_, sizeof cmd_buf_, __VA_ARGS__);         \
      if (cmd_len_ < 0 || (size_t)cmd_len_ >= sizeof cmd_buf_) {               \
        fprintf(stderr, "sms: команда превысила буфер\n");                     \
        cmd_b_->ok = false;                                                    \
      } else {                                                                 \
        batch_push(cmd_b_, (kind), (id), cmd_buf_);                            \
      }                                                                        \
    }                                                                          \
  } while (0)

#define BATCH_APPENDF(b, ...) BATCH_PUSHF((b), CMD_PLAIN, 0, __VA_ARGS__)
#define BATCH_STRUCTF(b, ...) BATCH_PUSHF((b), CMD_STRUCT, 0, __VA_ARGS__)
#define BATCH_MOVEF(b, id, ...) BATCH_PUSHF((b), CMD_MOVE, (id), __VA_ARGS__)
#define BATCH_MOVE_SHORTF(b, id, ...)                                          \
  BATCH_PUSHF((b), CMD_MOVE_SHORT, (id), __VA_ARGS__)

static bool send_cmd(int fd, const char *cmd) {
  if (g_debug)
    fprintf(stderr, "cmd: %s\n", cmd);
  if (!ipc_send(fd, RUN_COMMAND, cmd, strlen(cmd))) {
    echo_rollback(g_echo_batch_lo);
    g_echo_batch_lo = g_echo_seq;
    return false;
  }
  uint32_t type = RUN_COMMAND;
  uint8_t *reply = ipc_recv(
      fd, &type, nullptr); /* вычитать обязаны — не рассинхронить сокет */
  if (reply == nullptr || type != RUN_COMMAND) {
    echo_rollback(g_echo_batch_lo);
    g_echo_batch_lo = g_echo_seq;
    free(reply);
    return false;
  }
  if (g_debug) /* отказы sway (критерий не сматчился) иначе не видны */
    fprintf(stderr, "reply: %s\n", (const char *)reply);
  /* Дешёвая проверка без парсера: sway печатает success с пробелом,
     но принимаем и компактную форму. Ложное срабатывание лишь
     откатит эхо — лишний ретайл, не поломка. */
  bool ok = true;
  if (strstr((const char *)reply, "\"success\": false") != nullptr ||
      strstr((const char *)reply, "\"success\":false") != nullptr) {
    echo_rollback(g_echo_batch_lo);
    ok = false;
  }
  g_echo_batch_lo = g_echo_seq;
  free(reply);
  return ok;
}

/* Одиночная команда вне CmdBatch/cmd_append: не должна трогать
   эхо предыдущей пачки при отказе. Возвращает успех Sway — установка
   runtime-правила for_window проверяет его, чтобы не считать правило
   поставленным после отказа парсера. */
static bool send_standalone_cmd(int fd, const char *cmd) {
  g_echo_batch_lo = g_echo_seq;
  return send_cmd(fd, cmd);
}

static bool batch_send(int fd, CmdBatch *b) {
  g_echo_batch_lo = b->echo_lo;
  return send_cmd(fd, b->buf);
}

/* Один GET_TREE: отправка и чтение сырого ответа. Разбор отдельно —
   watchdog умеет пропускать его, если дерево байт в байт прежнее. */
[[nodiscard]] static uint8_t *get_tree_payload(int fd, size_t *len_out) {
  uint32_t type = GET_TREE;
  if (!ipc_send(fd, GET_TREE, nullptr, 0))
    return nullptr;
  uint8_t *buf = ipc_recv(fd, &type, len_out);
  if (buf == nullptr || type != GET_TREE) {
    free(buf);
    return nullptr;
  }
  if (g_debug)
    fprintf(stderr, "tree: read\n");
  return buf;
}

[[nodiscard]] static json_object *get_tree(int fd) {
  for (int attempt = 0; attempt < 2; attempt++) {
    size_t len;
    uint8_t *buf = get_tree_payload(fd, &len);
    if (buf == nullptr)
      return nullptr;
    json_object *tree = parse_json_exact((const char *)buf, len);
    free(buf);
    if (tree != nullptr)
      return tree;
    /* пустой/битый ответ — одна повторная попытка */
  }
  return nullptr;
}

/* Текст текущего конфига (GET_CONFIG): нужен перехвату биндов.
   Sway отдаёт JSON {"config":"...","includes":[...]}; include'ы он
   не разворачивает — это осознанно, см. binds.inc. */
[[nodiscard]] static char *get_config_text(int fd) {
  uint32_t type = GET_CONFIG;
  if (!ipc_send(fd, GET_CONFIG, nullptr, 0))
    return nullptr;
  size_t len = 0;
  uint8_t *reply = ipc_recv(fd, &type, &len);
  if (reply == nullptr || type != GET_CONFIG) {
    free(reply);
    return nullptr;
  }
  json_object *obj = parse_json_exact((const char *)reply, len);
  free(reply);
  if (obj == nullptr)
    return nullptr;
  const char *cfg = jstr(obj, "config");
  char *copy = (cfg != nullptr) ? strdup(cfg) : nullptr;
  json_object_put(obj);
  if (g_debug)
    fprintf(stderr, "config: read\n");
  return copy;
}

/* ── Кэш сырого дерева для watchdog. В простое Sway отдаёт один и
   тот же JSON каждые WATCHDOG_MS; разбор json-c (~90 мкс на дереве из
   5 окон) дороже сравнения байт (~1 мкс). Если ответ не изменился,
   layout заведомо тот же — парсим только изменения. Кэш живёт только
   в watchdog: после лечения он сбрасывается, чтобы следующий тик
   честно перечитал результат команд. ── */

static uint8_t *g_wd_raw = nullptr;
static size_t g_wd_raw_len = 0;
static bool g_wd_raw_valid = false;

static void wd_raw_forget(void) { g_wd_raw_valid = false; }

static void wd_raw_free(void) {
  free(g_wd_raw);
  g_wd_raw = nullptr;
  g_wd_raw_len = 0;
  g_wd_raw_valid = false;
}

[[nodiscard]] static json_object *get_tree_watchdog(int fd, bool force) {
  for (int attempt = 0; attempt < 2; attempt++) {
    size_t len;
    uint8_t *buf = get_tree_payload(fd, &len);
    if (buf == nullptr)
      return nullptr;
    if (!force && g_wd_raw_valid && len == g_wd_raw_len &&
        memcmp(buf, g_wd_raw, len) == 0) {
      free(buf);
      if (g_debug)
        fprintf(stderr, "tree: same\n");
      return nullptr;
    }
    json_object *tree = parse_json_exact((const char *)buf, len);
    if (tree == nullptr) {
      free(buf);
      continue; /* битый ответ — та же повторная попытка */
    }
    free(g_wd_raw);
    g_wd_raw = buf; /* владение переходит кэшу, без копии */
    g_wd_raw_len = len;
    g_wd_raw_valid = true;
    return tree;
  }
  return nullptr;
}
