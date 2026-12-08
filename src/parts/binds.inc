/* binds.inc — runtime-перехват move up/down/right/left в биндах Sway.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Конфиг юзера не трогаем: читаем GET_CONFIG, находим top-level
 * bindsym/bindcode с командой ровно «move up»/«move down»/«move right»/
 * «move left» и заменяем их на runtime-бинды, ведущие в control-сокет
 * демона. На выходе возвращаем исходные команды, на reload — перечитываем
 * конфиг.
 *
 * Только эффективные бинды (last-wins, как у Sway): более поздний
 * бинд с той же клавишей и флагами отменяет наш перехват. Бинды внутри
 * mode/bar и прочих блоков не трогаем. */

#include "../sms.h"

#define BIND_MAX 48
#define BIND_VARS 64
#define BIND_KEY_MAX 160
#define BIND_FLAGS_MAX 128

typedef enum {
  BIND_UP = 0,
  BIND_DOWN = 1,
  BIND_RIGHT = 2,
  BIND_LEFT = 3,
} BindDir;

typedef struct {
  char keyword[16]; /* bindsym / bindcode */
  char flags[BIND_FLAGS_MAX];
  char key[BIND_KEY_MAX]; /* переменные уже раскрыты */
  BindDir dir;
} BindEntry;

typedef struct {
  BindEntry item[BIND_MAX];
  int n;
} BindPlan;

typedef struct {
  char name[32];
  char value[BIND_KEY_MAX];
} BindVar;

static BindEntry g_binds[BIND_MAX];
static int g_binds_n = 0;

/* Определения в control.inc: binds.inc включается раньше, а применять
   перехват имеет смысл только когда control-сокет уже слушает. */
static bool control_endpoint(char *out, size_t cap);
static bool control_ready(void);

static char *bind_skip_ws(char *p) {
  while (*p == ' ' || *p == '\t')
    p++;
  return p;
}

static const char *bind_skip_ws_c(const char *p) {
  while (*p == ' ' || *p == '\t')
    p++;
  return p;
}

static void bind_trim_tail(char *s) {
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
    s[--n] = '\0';
}

/* Комментарий Sway: # вне кавычек. Кавычки уважаем, иначе строки
   exec с «#» в аргументах потеряют хвост. */
static void bind_strip_comment(char *s) {
  char quote = 0;
  bool esc = false;
  for (char *p = s; *p != '\0'; p++) {
    if (esc) {
      esc = false;
      continue;
    }
    if (quote != 0) {
      if (*p == '\\')
        esc = true;
      else if (*p == quote)
        quote = 0;
      continue;
    }
    if (*p == '\'' || *p == '"') {
      quote = *p;
      continue;
    }
    if (*p == '#') {
      *p = '\0';
      return;
    }
  }
}

/* Глубина блоков mode/bar/{...}. Считаем только вне кавычек. */
static void bind_count_braces(const char *s, int *depth) {
  char quote = 0;
  bool esc = false;
  for (const char *p = s; *p != '\0'; p++) {
    if (esc) {
      esc = false;
      continue;
    }
    if (quote != 0) {
      if (*p == '\\')
        esc = true;
      else if (*p == quote)
        quote = 0;
      continue;
    }
    if (*p == '\'' || *p == '"') {
      quote = *p;
      continue;
    }
    if (*p == '{')
      (*depth)++;
    else if (*p == '}' && *depth > 0)
      (*depth)--;
  }
}

static const char *bind_var_find(const BindVar *vars, int nv,
                                 const char *name, size_t len) {
  for (int i = 0; i < nv; i++)
    if (strlen(vars[i].name) == len && memcmp(vars[i].name, name, len) == 0)
      return vars[i].value;
  return nullptr;
}

static void bind_var_put(BindVar *vars, int *nv, const char *name, size_t len,
                         const char *value) {
  if (len == 0 || len >= sizeof vars[0].name)
    return;
  for (int i = 0; i < *nv; i++)
    if (strlen(vars[i].name) == len &&
        memcmp(vars[i].name, name, len) == 0) {
      snprintf(vars[i].value, sizeof vars[i].value, "%s", value);
      return;
    }
  if (*nv >= BIND_VARS)
    return;
  memcpy(vars[*nv].name, name, len);
  vars[*nv].name[len] = '\0';
  snprintf(vars[*nv].value, sizeof vars[*nv].value, "%s", value);
  (*nv)++;
}

/* set $name value — значение может ссылаться на другие переменные. */
static void bind_parse_set(char *line, BindVar *vars, int *nv) {
  char *p = bind_skip_ws(line);
  if (strncmp(p, "set", 3) != 0 || (p[3] != ' ' && p[3] != '\t'))
    return;
  p = bind_skip_ws(p + 3);
  if (*p != '$')
    return;
  char *name = p + 1;
  p = name;
  while (isalnum((unsigned char)*p) || *p == '_')
    p++;
  if (p == name)
    return;
  char *value = bind_skip_ws(p);
  bind_trim_tail(value);
  if (*value == '\0')
    return;
  bind_var_put(vars, nv, name, (size_t)(p - name), value);
}

/* Раскрытие $var в ключе. Значение переменной само может содержать
   $var — несколько проходов. Неизвестная переменная = отказ: лучше
   оставить нативный бинд, чем поставить заведомо неверный. */
[[nodiscard]] static bool bind_expand_key(const char *in, const BindVar *vars,
                                          int nv, char *out, size_t cap) {
  char a[BIND_KEY_MAX * 2];
  char b[BIND_KEY_MAX * 2];
  size_t len = strlen(in);
  if (len >= sizeof a)
    return false;
  memcpy(a, in, len + 1);
  char *src = a;
  char *dst = b;
  for (int pass = 0; pass < 8; pass++) {
    bool changed = false;
    size_t o = 0;
    for (size_t i = 0; src[i] != '\0';) {
      if (src[i] == '$') {
        size_t j = i + 1;
        while (isalnum((unsigned char)src[j]) || src[j] == '_')
          j++;
        if (j > i + 1) {
          const char *v = bind_var_find(vars, nv, src + i + 1, j - i - 1);
          if (v == nullptr)
            return false;
          size_t vl = strlen(v);
          if (o + vl >= sizeof b)
            return false;
          memcpy(dst + o, v, vl);
          o += vl;
          i = j;
          changed = true;
          continue;
        }
      }
      if (o + 1 >= sizeof b)
        return false;
      dst[o++] = src[i++];
    }
    dst[o] = '\0';
    if (!changed) {
      if (o >= cap)
        return false;
      memcpy(out, dst, o + 1);
      return true;
    }
    char *tmp = src;
    src = dst;
    dst = tmp;
  }
  return false;
}

/* Токен без кавычек/эскейпов; нужен для флагов и ключа. */
[[nodiscard]] static bool bind_next_token(const char **pp, char *out,
                                          size_t cap) {
  const char *p = bind_skip_ws_c(*pp);
  if (*p == '\0')
    return false;
  char quote = 0;
  bool esc = false;
  size_t o = 0;
  while (*p != '\0') {
    if (esc) {
      if (o + 1 >= cap)
        return false;
      out[o++] = *p;
      esc = false;
      p++;
      continue;
    }
    if (*p == '\\') {
      esc = true;
      p++;
      continue;
    }
    if (quote != 0) {
      if (*p == quote)
        quote = 0;
      else {
        if (o + 1 >= cap)
          return false;
        out[o++] = *p;
      }
      p++;
      continue;
    }
    if (*p == '\'' || *p == '"') {
      quote = *p;
      p++;
      continue;
    }
    if (*p == ' ' || *p == '\t' || *p == '\r')
      break;
    if (o + 1 >= cap)
      return false;
    out[o++] = *p;
    p++;
  }
  out[o] = '\0';
  *pp = p;
  return o > 0;
}

/* Ровно два слова move up/down/right/left, без хвоста. Регистр Sway не важен. */
[[nodiscard]] static bool bind_move_dir(const char *cmd, BindDir *out) {
  const char *p = bind_skip_ws_c(cmd);
  char a[16], b[16];
  if (!bind_next_token(&p, a, sizeof a))
    return false;
  if (!bind_next_token(&p, b, sizeof b))
    return false;
  p = bind_skip_ws_c(p);
  if (*p != '\0')
    return false;
  if (strcasecmp(a, "move") != 0)
    return false;
  if (strcasecmp(b, "up") == 0)
    *out = BIND_UP;
  else if (strcasecmp(b, "down") == 0)
    *out = BIND_DOWN;
  else if (strcasecmp(b, "right") == 0)
    *out = BIND_RIGHT;
  else if (strcasecmp(b, "left") == 0)
    *out = BIND_LEFT;
  else
    return false;
  return true;
}

static const char *bind_dir_name(BindDir dir) {
  switch (dir) {
  case BIND_DOWN:
    return "down";
  case BIND_RIGHT:
    return "right";
  case BIND_LEFT:
    return "left";
  case BIND_UP:
  default:
    return "up";
  }
}

[[nodiscard]] static bool bind_key_safe(const char *s) {
  if (s == nullptr || s[0] == '\0')
    return false;
  for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++)
    if (!(isalnum(*p) || *p == '+' || *p == '_' || *p == '-' || *p == ':'))
      return false;
  return true;
}

[[nodiscard]] static bool bind_path_safe(const char *s) {
  if (s == nullptr || s[0] == '\0' || s[0] != '/')
    return false;
  for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
    if (*p <= 0x20 || *p == 0x7f)
      return false;
    if (strchr(";|&$`\\\"'()<>*?[]{}~!#", (int)*p) != nullptr)
      return false;
  }
  return true;
}

/* Последний бинд с той же клавишей/флагами отменяет ранний, как в
   конфиге Sway. Сравнение по нормализованным флагам. */
[[nodiscard]] static bool bind_same_ident(const BindEntry *a,
                                          const BindEntry *b) {
  return strcmp(a->keyword, b->keyword) == 0 &&
         strcasecmp(a->key, b->key) == 0 && strcmp(a->flags, b->flags) == 0;
}

static void bind_plan_drop_ident(BindPlan *plan, const BindEntry *e) {
  int w = 0;
  for (int i = 0; i < plan->n; i++)
    if (!bind_same_ident(&plan->item[i], e))
      plan->item[w++] = plan->item[i];
  plan->n = w;
}

static void bind_parse_line(char *line, BindPlan *plan, BindVar *vars, int *nv) {
  const char *p = bind_skip_ws_c(line);
  if (*p == '\0')
    return;
  if (strncmp(p, "set", 3) == 0 && (p[3] == ' ' || p[3] == '\t')) {
    bind_parse_set(line, vars, nv);
    return;
  }

  char keyword[16];
  const char *q = p;
  if (!bind_next_token(&q, keyword, sizeof keyword))
    return;
  if (strcmp(keyword, "bindsym") != 0 && strcmp(keyword, "bindcode") != 0)
    return;

  char flags[BIND_FLAGS_MAX] = {0};
  size_t flags_len = 0;
  char key_raw[BIND_KEY_MAX];
  for (;;) {
    q = bind_skip_ws_c(q);
    if (*q == '\0')
      return;
    char token[BIND_KEY_MAX];
    if (!bind_next_token(&q, token, sizeof token))
      return;
    if (token[0] == '-' && token[1] == '-') {
      if (strcmp(token, "--no-warn") == 0)
        continue; /* на идентичность бинда не влияет */
      size_t tl = strlen(token);
      if (flags_len + tl + 2 >= sizeof flags)
        return;
      if (flags_len > 0)
        flags[flags_len++] = ' ';
      memcpy(flags + flags_len, token, tl);
      flags_len += tl;
      flags[flags_len] = '\0';
      continue;
    }
    snprintf(key_raw, sizeof key_raw, "%s", token);
    break;
  }

  char key[BIND_KEY_MAX];
  if (!bind_expand_key(key_raw, vars, *nv, key, sizeof key) ||
      !bind_key_safe(key))
    return;

  q = bind_skip_ws_c(q);
  char cmd[256];
  size_t cl = strlen(q);
  if (cl >= sizeof cmd)
    return;
  memcpy(cmd, q, cl + 1);
  bind_trim_tail(cmd);
  BindDir dir;
  bool is_move = bind_move_dir(cmd, &dir);

  BindEntry e;
  memset(&e, 0, sizeof e);
  snprintf(e.keyword, sizeof e.keyword, "%s", keyword);
  snprintf(e.flags, sizeof e.flags, "%s", flags);
  snprintf(e.key, sizeof e.key, "%s", key);

  /* более поздний бинд с той же клавишей отменяет ранний; обычная
     команда тоже вытесняет наш перехват (last-wins, как у Sway) */
  bind_plan_drop_ident(plan, &e);
  if (!is_move)
    return;

  e.dir = dir;
  if (plan->n < BIND_MAX)
    plan->item[plan->n++] = e;
}

static void bind_plan_parse(const char *text, BindPlan *plan) {
  plan->n = 0;
  BindVar vars[BIND_VARS];
  int nv = 0;
  char *copy = strdup(text != nullptr ? text : "");
  if (copy == nullptr)
    return;
  char *line = copy;
  int depth = 0;
  while (line != nullptr) {
    char *nl = strchr(line, '\n');
    if (nl != nullptr)
      *nl = '\0';
    bind_strip_comment(line);
    bind_trim_tail(line);
    if (depth == 0)
      bind_parse_line(line, plan, vars, &nv);
    bind_count_braces(line, &depth);
    line = (nl != nullptr) ? nl + 1 : nullptr;
  }
  free(copy);
}

[[nodiscard]] static bool bind_build_apply_cmd(const BindEntry *e,
                                               const char *sock,
                                               const char *self, char *out,
                                               size_t cap) {
  int n;
  if (e->flags[0] != '\0')
    n = snprintf(out, cap,
                 "%s %s %s exec --no-startup-id SMS_SOCKET=%s %s move %s",
                 e->keyword, e->flags, e->key, sock, self,
                 bind_dir_name(e->dir));
  else
    n = snprintf(out, cap, "%s %s exec --no-startup-id SMS_SOCKET=%s %s move %s",
                 e->keyword, e->key, sock, self, bind_dir_name(e->dir));
  return n > 0 && (size_t)n < cap;
}

[[nodiscard]] static bool bind_build_restore_cmd(const BindEntry *e, char *out,
                                                 size_t cap) {
  int n;
  if (e->flags[0] != '\0')
    n = snprintf(out, cap, "%s %s %s move %s", e->keyword, e->flags, e->key,
                 bind_dir_name(e->dir));
  else
    n = snprintf(out, cap, "%s %s move %s", e->keyword, e->key,
                 bind_dir_name(e->dir));
  return n > 0 && (size_t)n < cap;
}

/* Свой бинарник: /proc/self/exe, а не argv[0] — bind стартует из sh,
   где относительный argv[0] мог бы не найтись. */
[[nodiscard]] static bool bind_self_path(char *out, size_t cap) {
  ssize_t n = readlink("/proc/self/exe", out, cap - 1);
  if (n <= 0 || (size_t)n >= cap - 1)
    return false;
  out[n] = '\0';
  return true;
}

static bool bind_send(int fd, const char *cmd) {
  g_echo_batch_lo = g_echo_seq;
  return send_cmd(fd, cmd);
}

/* Применить перехват по текущему GET_CONFIG. Возвращает число
   успешно заменённых биндов. */
static int binds_apply(int cmd_fd) {
  if (!control_ready())
    return 0;
  char sock[108], self[PATH_MAX];
  if (!control_endpoint(sock, sizeof sock) || !bind_self_path(self, sizeof self)) {
    fprintf(stderr, "sms: bind: не удалось определить сокет/бинарник\n");
    return 0;
  }
  if (!bind_path_safe(sock) || !bind_path_safe(self)) {
    fprintf(stderr,
            "sms: bind: путь с пробелами/метасимволами — перехват выключен "
            "(%s, %s)\n",
            sock, self);
    return 0;
  }
  char *cfg = get_config_text(cmd_fd);
  if (cfg == nullptr) {
    fprintf(stderr, "sms: bind: GET_CONFIG не удался\n");
    return 0;
  }
  BindPlan plan;
  bind_plan_parse(cfg, &plan);
  free(cfg);

  /* reload уже вернул конфиг Sway: старые runtime-бинды не восстанавливаем */
  g_binds_n = 0;
  for (int i = 0; i < plan.n; i++) {
    char cmd[512];
    if (!bind_build_apply_cmd(&plan.item[i], sock, self, cmd, sizeof cmd)) {
      fprintf(stderr, "sms: bind: команда перехвата не влезла в буфер\n");
      continue;
    }
    if (!bind_send(cmd_fd, cmd)) {
      fprintf(stderr, "sms: bind: Sway отверг перехват %s\n",
              plan.item[i].key);
      continue;
    }
    g_binds[g_binds_n++] = plan.item[i];
  }
  if (g_debug && g_binds_n > 0)
    fprintf(stderr, "bind: перехвачено %d\n", g_binds_n);
  return g_binds_n;
}

/* Вернуть исходные команды перед выходом демона. */
static void binds_restore(int cmd_fd) {
  if (g_binds_n <= 0)
    return;
  int sent = 0;
  for (int i = 0; i < g_binds_n; i++) {
    char cmd[256];
    if (bind_build_restore_cmd(&g_binds[i], cmd, sizeof cmd) &&
        bind_send(cmd_fd, cmd))
      sent++;
  }
  if (g_debug)
    fprintf(stderr, "bind: восстановлено %d из %d\n", sent, g_binds_n);
  g_binds_n = 0;
}
