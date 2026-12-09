/* snapshot.inc — Пропорции, действие раунда и снимки столов.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Порядок включения повторяет прежний порядок объявлений в main.c.
 * Act, LRU-снимки здорового порядка, мёртвый мастер, соседний выход. */

#include "../sms.h"

/* ── Пропорции: мастер ≈ MASTER_PCT% зоны тайлинга? База — сумма
   ширин зон (мастер + контейнер стопки), а НЕ rect воркспейса:
   rect включает gaps, а «resize set … ppt» считается от контентной
   области — на конфигах с gaps rect-база расходилась с ppt и гоняла
   resize на каждом ретайле (снимки тогда не хранятся вовсе). ── */

[[nodiscard]] static bool proportions_ok(const Tiled *t, int64_t zone_w) {
  if (t->n < 2 || t->rw[0] <= 0)
    return true;
  int64_t base = (zone_w > 0) ? t->rw[0] + zone_w : t->ws_w;
  if (base <= 0)
    return true;
  int pct = (int)((t->rw[0] * 100) / base);
  return pct >= MASTER_PCT - PCT_TOLERANCE && pct <= MASTER_PCT + PCT_TOLERANCE;
}

/* ── Действие раунда (из события) ── */

typedef struct {
  int64_t promote;  /* новое окно → мастер; 0 = нет */
  int64_t moved;    /* окно от window::move; 0 = нет */
  int64_t died_ws;  /* ws, где умер держатель _m; 0 = нет */
  int64_t died_win; /* умерший держатель _m (для фокуса); 0 = нет */
  bool dfs_order;   /* канонизировать по нативному DFS-порядку */
  bool ev_rect;     /* rect из window::move пригоден для сверки */
  int64_t ev_x, ev_y, ev_w, ev_h; /* rect окна в событии move */
} Act;

static const Act ACT_NONE = {
    .promote = 0, .moved = 0, .died_ws = 0, .died_win = 0};

/* ── СНИМОК СТОЛА: последний ЗДОРОВЫЙ порядок (0 команд = снимок
   верен; порядок/структуру меняет только move/swap/split/layout —
   такая пачка гасит, чисто меточная сохраняет).
   Читают: слепой спавн (мастер/стопка), слепая смерть (верхушка),
   точный зум (порядок стопки). Это ускоритель, не истина: нет
   снимка — честный путь с get_tree. ── */

#define WS_SNAP 16
typedef struct {
  int64_t ws;               /* id воркспейса; 0 = слот свободен */
  char name[WSNAME_MAX];    /* имя ws для гварда workspace="…" */
  int64_t master;           /* мастер (для слепого спавна) */
  int64_t partner;          /* держатель _p<ws>, -1 = памяти нет */
  bool flat;                /* мастер — прямой ребёнок ws (слепой спавн) */
  bool stack_flat;          /* n == 2 и стопка без обёртки (parent[1] == ws) */
  int n;                    /* окон в стопке */
  int64_t stack[TILED_MAX]; /* порядок стопки сверху вниз */
  uint64_t tick;            /* LRU по ЧТЕНИЯМ */
} Snap;

static Snap g_snap[WS_SNAP];
static uint64_t g_snap_tick = 1;

static Snap *snap_get(int64_t ws) {
  if (ws <= 0)
    return nullptr;
  for (int i = 0; i < WS_SNAP; i++)
    if (g_snap[i].ws == ws) {
      g_snap[i].tick = ++g_snap_tick;
      return &g_snap[i];
    }
  return nullptr;
}

/* Проверка наличия снимка без сдвига LRU (для watchdog). */
static const Snap *snap_peek(int64_t ws) {
  if (ws <= 0)
    return nullptr;
  for (int i = 0; i < WS_SNAP; i++)
    if (g_snap[i].ws == ws)
      return &g_snap[i];
  return nullptr;
}

static void snap_evict(int64_t ws) {
  if (ws <= 0)
    return;
  for (int i = 0; i < WS_SNAP; i++)
    if (g_snap[i].ws == ws) {
      g_snap[i].ws = 0;
      return;
    }
}

/* Fullscreen несовместим со слепыми путями: пока он активен, ни один
   снимок не должен переживать событие, иначе spawn/death/close
   отправят swap/move с окном, которое Sway считает fullscreen. */
static void snap_evict_all(void) {
  for (int i = 0; i < WS_SNAP; i++)
    g_snap[i].ws = 0;
}

/* ── PRE-SWAP: метка-токен для runtime-правила for_window ──
   Правило ставится на имя стола и свапает новичка с держателем токена
   ещё внутри view_map, до первого кадра. Токен отличается от _m тем,
   что его можно снять при переименовании стола: старое правило остаётся
   в Sway (удалять критерии через IPC нельзя), но без держателя оно
   безвредно. nonce процесса не даёт правилам прошлых запусков ожить
   после перезапуска демона. */
#define PS_RULES_MAX 32

typedef struct {
  int64_t ws;            /* id стола; 0 = слот свободен */
  char name[WSNAME_MAX]; /* имя, под которым стоит правило */
  char token[64];        /* _ps<ws>_<nonce>_<gen> */
  char temp[64];         /* _psn<ws>_<nonce>_<gen> — на время map */
  int64_t holder;        /* где сейчас токен, 0 = неизвестно */
  int gen;
  bool installed;
  bool token_live; /* токен мог остаться на окне — нужен один unmark */
} PsRule;

static PsRule g_ps[PS_RULES_MAX];
static uint32_t g_ps_nonce;

static uint32_t ps_nonce(void) {
  if (g_ps_nonce == 0) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t n = (uint32_t)getpid() * 2654435761u ^ (uint32_t)ts.tv_sec ^
                 (uint32_t)ts.tv_nsec;
    g_ps_nonce = (n != 0) ? n : 1;
  }
  return g_ps_nonce;
}

static void ps_identity(PsRule *r) {
  snprintf(r->token, sizeof r->token, "_ps%" PRId64 "_%08" PRIx32 "_%d",
           r->ws, ps_nonce(), r->gen);
  snprintf(r->temp, sizeof r->temp, "_psn%" PRId64 "_%08" PRIx32 "_%d",
           r->ws, ps_nonce(), r->gen);
}

static PsRule *ps_find(int64_t ws) {
  if (ws <= 0)
    return nullptr;
  for (int i = 0; i < PS_RULES_MAX; i++)
    if (g_ps[i].ws == ws)
      return &g_ps[i];
  return nullptr;
}

/* Токен принадлежит столу? После пересоздания Sway выдаёт новый id, но
   правило и токен остаются на имя, поэтому сверка идёт по строке метки,
   а не по числу в ней. */
[[nodiscard]] static bool ps_owns_token(int64_t ws, const char *token) {
  PsRule *r = ps_find(ws);
  return r != nullptr && token != nullptr && strcmp(r->token, token) == 0;
}

static PsRule *ps_claim(int64_t ws) {
  PsRule *r = ps_find(ws);
  if (r != nullptr)
    return r;
  for (int i = 0; i < PS_RULES_MAX; i++)
    if (g_ps[i].ws == 0) {
      memset(&g_ps[i], 0, sizeof g_ps[i]);
      g_ps[i].ws = ws;
      g_ps[i].gen = 1;
      ps_identity(&g_ps[i]);
      return &g_ps[i];
    }
  return nullptr;
}

/* Разбор _ps/_psn: ws, nonce, gen. Строгий формат, чтобы не трогать
   пользовательские метки, начинающиеся с _ps. */
static bool parse_ps_mark(const char *s, int64_t *ws_out, uint32_t *nonce_out,
                          bool *temp_out) {
  if (s == nullptr || strncmp(s, "_ps", 3) != 0)
    return false;
  const char *p = s + 3;
  bool temp = false;
  if (*p == 'n') {
    temp = true;
    p++;
  }
  if (*p < '1' || *p > '9')
    return false;
  errno = 0;
  char *end = nullptr;
  long long ws = strtoll(p, &end, 10);
  if (errno != 0 || end == p || ws <= 0 || ws > INT64_MAX || *end != '_')
    return false;
  p = end + 1;
  /* Ровно наш %08x: восемь строчных hex-цифр, без знаков и 0x. */
  uint32_t nonce = 0;
  for (int k = 0; k < 8; k++, p++) {
    uint32_t d;
    if (*p >= '0' && *p <= '9')
      d = (uint32_t)(*p - '0');
    else if (*p >= 'a' && *p <= 'f')
      d = (uint32_t)(*p - 'a') + 10u;
    else
      return false;
    nonce = nonce * 16u + d;
  }
  if (nonce == 0 || *p != '_')
    return false;
  p++;
  /* Ровно наш %d: без пробелов, знаков и ведущих нулей. */
  if (*p < '1' || *p > '9')
    return false;
  errno = 0;
  long long gen = strtoll(p, &end, 10);
  if (errno != 0 || end == p || gen <= 0 || *end != '\0')
    return false;
  if (ws_out != nullptr)
    *ws_out = (int64_t)ws;
  if (nonce_out != nullptr)
    *nonce_out = (uint32_t)nonce;
  if (temp_out != nullptr)
    *temp_out = temp;
  return true;
}

/* Снять токен перед пачкой. `mark` вызывает view_execute_criteria, а
   окно, приехавшее на стол, ещё не исполняло for_window этого стола:
   первая же метка запустила бы pre-swap и вернула окно назад. `unmark`
   критерии не запускает, поэтому токен убираем до всех меток пачки, а
   хвостовая команда ps_append_master_token вернёт его мастеру.
   Повторный вызов без живого токена (retile_all обходит все столы на
   каждом событии) не шлёт no-op: token_live помнит, что метка могла
   остаться после частичной пачки. Ответ success:false («No matching
   node») здесь ожидаем и тоже гасит флаг: метки уже нет, повторять
   нечего. */
static void ps_unmark_token(int fd, int64_t ws) {
  if (fd < 0)
    return;
  PsRule *r = ps_find(ws);
  if (r == nullptr || r->token[0] == '\0' || (!r->token_live && r->holder == 0))
    return;
  char cmd[160];
  int n = snprintf(cmd, sizeof cmd, "[con_mark=%s] unmark %s", r->token,
                   r->token);
  if (n > 0 && (size_t)n < sizeof cmd)
    (void)send_standalone_cmd(fd, cmd);
  r->holder = 0;
  r->token_live = false;
}

/* Добавить метку токена в пачку. guard — уже собранный критерий
   workspace="^…$" (или пустая строка): без него окно, уехавшее на
   другой стол между GET_TREE и send, унесло бы токен с собой. true =
   команда добавлена; после успешной отправки нужен ps_set_holder.
   Токен добавляем и тогда, когда он уже на этом же окне: перед
   отправкой пачки ps_unmark_token всё равно его снимет, а хвостовая
   метка нужна, чтобы токен не потерялся после пачки. */
[[nodiscard]] static bool ps_append_master_token(CmdBatch *b, int64_t ws,
                                                 int64_t cid,
                                                 const char *guard) {
  if (b == nullptr || cid <= 0 || !b->ok)
    return false;
  PsRule *r = ps_find(ws);
  if (r == nullptr || !r->installed || r->token[0] == '\0')
    return false;
  /* Собираем команду заранее и проверяем точную длину. Запас «на глаз»
     (160) меньше худшего случая: guard занимает до GUARD_MAX, и
     неудачное добавление метки обрывало бы уже собранную структурную
     пачку. При нехватке места метку просто не добавляем — b->ok
     остаётся валидным, токен вернёт следующий ретайл. */
  char cmd[ONE_MAX];
  int n;
  if (guard != nullptr && guard[0] != '\0')
    n = snprintf(cmd, sizeof cmd,
                 "[con_id=%" PRId64 " %s tiling] mark --add %s", cid, guard,
                 r->token);
  else
    n = snprintf(cmd, sizeof cmd, "[con_id=%" PRId64 " tiling] mark --add %s",
                 cid, r->token);
  if (n < 0 || (size_t)n >= sizeof cmd)
    return false;
  /* Та же граница, что у cmd_append: строка должна влезть вместе с
     разделителем и NUL. */
  if (b->off + (size_t)n + 3 >= b->cap)
    return false;
  batch_push(b, CMD_PLAIN, 0, cmd);
  return b->ok;
}

static void ps_set_holder(int64_t ws, int64_t cid) {
  PsRule *r = ps_find(ws);
  if (r != nullptr) {
    r->holder = (cid > 0) ? cid : 0;
    r->token_live = true;
  }
}

/* Пачка с токеном отправлена, но reply с ошибкой: хвостовая метка могла
   выполниться, поэтому держателя забываем, а необходимость unmark — нет. */
static void ps_forget_holder(int64_t ws) {
  PsRule *r = ps_find(ws);
  if (r != nullptr) {
    r->holder = 0;
    r->token_live = true;
  }
}

/* ── Установка runtime-правила ──
   Правило свапает новичка с держателем токена ещё в view_map, до
   первого кадра. Метку токена правило НЕ перевешивает: при отсутствии
   держателя swap просто падает, и правило остаётся безвредным. Токен
   переставляет демон из spawn_fast/retile после успешного свапа.
   resize после swap сразу ставит долю мастера: иначе после закрытия
   fullscreen-новичка Sway оставляет доли, пересчитанные при вставке
   третьего окна (55% → 52.7%), и retile не трогает их из-за допуска.
   Внешние кавычки нужны, чтобы Sway сохранил в критерии весь список
   команд, а не только первую. Это ОДИНАРНЫЕ кавычки: внутри списка
   стоят критерии workspace="…" с двойными кавычками, и вложенные
   двойные кавычки рвут внешнюю строку — Sway начинает резать список
   по `;`, а `\ ` в имени стола ломает ещё и критерий. Одинарные
   кавычки переживают вложенные двойные; имена с `'`, `"` или `\`
   для pre-swap не поддерживаем (fallback — обычный ретайл). */
static bool ps_rule_cmd(char *out, size_t cap, const PsRule *r,
                        const char *guard) {
  if (out == nullptr || cap == 0 || r == nullptr || guard == nullptr ||
      guard[0] == '\0' || strpbrk(r->name, "'\\\"") != nullptr)
    return false;
  int n = snprintf(out, cap,
                   "for_window [%s tiling] 'mark --add %s; "
                   "[con_mark=%s %s tiling] swap container with mark %s; "
                   "[con_mark=%s %s tiling] resize set width %d ppt; "
                   "[con_mark=%s] unmark %s'",
                   guard, r->temp, r->temp, guard, r->token, r->temp, guard,
                   MASTER_PCT, r->temp, r->temp);
  return n > 0 && (size_t)n < cap;
}

static bool ps_install(int fd, PsRule *r, const char *name) {
  if (fd < 0 || r == nullptr || name == nullptr || name[0] == '\0')
    return false;
  if (r->installed && strcmp(r->name, name) == 0)
    return true;
  if (strlen(name) >= sizeof r->name)
    return false;
  char guard[GUARD_MAX];
  if (!ws_guard(guard, sizeof guard, name))
    return false;
  char cmd[GUARD_MAX * 3 + 320];
  if (!ps_rule_cmd(cmd, sizeof cmd, r, guard))
    return false;
  if (!send_standalone_cmd(fd, cmd)) {
    r->installed = false;
    return false;
  }
  snprintf(r->name, sizeof r->name, "%s", name);
  r->installed = true;
  if (g_debug)
    fprintf(stderr, "ps: правило для ws=%" PRId64 " \"%s\" gen=%d\n", r->ws,
            name, r->gen);
  return true;
}

/* Снять текущий токен с окна. Ищем по метке (а не по id): так чистится
   и метка, оставшаяся от прошлого запуска демона. Отсутствие метки —
   штатный отказ Sway, демону он не мешает. */
static void ps_clear_token(int fd, PsRule *r) {
  if (fd < 0 || r == nullptr || r->token[0] == '\0')
    return;
  if (!r->token_live && r->holder == 0)
    return;
  char cmd[128];
  int n = snprintf(cmd, sizeof cmd, "[con_mark=%s] unmark %s", r->token,
                   r->token);
  if (n > 0 && (size_t)n < sizeof cmd)
    (void)send_standalone_cmd(fd, cmd);
  r->holder = 0;
  r->token_live = false;
}

/* Все живые токены снять: любой активный fullscreen запрещает pre-swap —
   swap перенёс бы fullscreen_mode на соседнее окно. Вернуть токены
   сможет ближайший ретайл после выхода из fullscreen. token_live
   покрывает и holder == 0: частично выполненная пачка могла оставить
   метку на окне, а holder уже сброшен. Чистые слоты не трогаем — иначе
   вход в fullscreen шлёт unmark каждому столу. */
static void ps_clear_all(int fd) {
  for (int i = 0; i < PS_RULES_MAX; i++)
    if (g_ps[i].ws > 0 && (g_ps[i].token_live || g_ps[i].holder > 0))
      ps_clear_token(fd, &g_ps[i]);
}

/* Правило по имени: Sway пересоздаёт опустевший стол с новым id, а
   for_window остаётся на имя (удалить его через IPC нельзя). */
static PsRule *ps_find_name(const char *name) {
  if (name == nullptr || name[0] == '\0')
    return nullptr;
  for (int i = 0; i < PS_RULES_MAX; i++)
    if (g_ps[i].ws > 0 && strcmp(g_ps[i].name, name) == 0)
      return &g_ps[i];
  return nullptr;
}

/* Правило для стола: имя сменилось — старый токен снять, поколение
   поднять. Старое правило по прежнему имени останется в Sway (удалить
   его через IPC нельзя), но без держателя оно безвредно. */
static PsRule *ps_claim_ws(int fd, int64_t ws, const char *name) {
  if (fd < 0 || ws <= 0 || name == nullptr || name[0] == '\0')
    return nullptr;
  /* Имена, которые нельзя безопасно вставить в runtime-правило, слот не
     занимают: иначе churn таких столов исчерпает таблицу. */
  if (strlen(name) >= WSNAME_MAX || strpbrk(name, "'\\\"") != nullptr)
    return nullptr;
  PsRule *r = ps_find(ws);
  /* Пересоздание стола: Sway выдаёт новый id, а правило и токен остаются
     на имя. Слот по имени переиспользуем ДО выделения нового, иначе
     каждый цикл плодил бы дубликат for_window и новый токен. */
  if (r == nullptr) {
    r = ps_find_name(name);
    if (r != nullptr) {
      /* Тот же стол после пересоздания: id новый, имя и правило прежние.
         Токен снимаем на всякий случай и оставляем прежнюю строку —
         установленное правило ссылается именно на неё. */
      ps_clear_token(fd, r);
      r->ws = ws;
    }
  }
  if (r == nullptr)
    r = ps_claim(ws);
  if (r == nullptr) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      fprintf(stderr,
              "sms: pre-swap: нет слота для стола id=%" PRId64 " \"%s\" "
              "(PS_RULES_MAX=%d) — новые столы без pre-swap до перезапуска\n",
              ws, name, PS_RULES_MAX);
    }
    return nullptr;
  }
  bool renamed = r->name[0] != '\0' && strcmp(r->name, name) != 0;
  if (renamed) {
    ps_clear_token(fd, r);
    r->gen++;
    ps_identity(r);
    r->installed = false;
  }
  if (!r->installed && !ps_install(fd, r, name)) {
    /* Не оставляем слот за правилом, которое не встало. */
    memset(r, 0, sizeof *r);
    return nullptr;
  }
  return r;
}

/* Сверка с живым деревом: завести/обновить правила для всех столов.
   force_install — после reload Sway стёр все runtime-правила, их надо
   поставить заново; токены при этом остаются на местах. */
static void ps_sync_walk(int fd, json_object *n) {
  if (n == nullptr)
    return;
  const char *type = jstr(n, "type");
  if (type != nullptr && strcmp(type, "workspace") == 0) {
    int64_t ws = jint(n, "id");
    const char *name = jstr(n, "name");
    ps_claim_ws(fd, ws, name);
    return;
  }
  json_object *ch[2] = {jarr(n, "nodes"), jarr(n, "floating_nodes")};
  for (int k = 0; k < 2; k++) {
    if (ch[k] == nullptr)
      continue;
    size_t cnt = json_object_array_length(ch[k]);
    for (size_t i = 0; i < cnt; i++)
      ps_sync_walk(fd, json_object_array_get_idx(ch[k], i));
  }
}

static void ps_sync_tree(int fd, json_object *tree, bool force_install) {
  if (fd < 0 || tree == nullptr)
    return;
  if (force_install) {
    for (int i = 0; i < PS_RULES_MAX; i++)
      if (g_ps[i].ws > 0)
        g_ps[i].installed = false;
  }
  ps_sync_walk(fd, tree);
}

/* Обход дерева на старте: снять все _ps/_psn-метки прошлых запусков.
   Runtime-правила предыдущего демона остаются в Sway до reload, но без
   держателя токена они ничего не свапают. */
static void ps_boot_unmark(int fd, json_object *n) {
  if (n == nullptr)
    return;
  json_object *marks = jarr(n, "marks");
  if (marks != nullptr) {
    size_t mc = json_object_array_length(marks);
    for (size_t i = 0; i < mc; i++) {
      json_object *m = json_object_array_get_idx(marks, i);
      const char *s = m != nullptr ? json_object_get_string(m) : nullptr;
      if (s == nullptr || !parse_ps_mark(s, nullptr, nullptr, nullptr))
        continue;
      char cmd[160];
      int clen = snprintf(cmd, sizeof cmd, "[con_mark=%s] unmark %s", s, s);
      if (clen > 0 && (size_t)clen < sizeof cmd)
        (void)send_standalone_cmd(fd, cmd);
    }
  }
  json_object *ch[2] = {jarr(n, "nodes"), jarr(n, "floating_nodes")};
  for (int k = 0; k < 2; k++) {
    if (ch[k] == nullptr)
      continue;
    size_t cnt = json_object_array_length(ch[k]);
    for (size_t i = 0; i < cnt; i++)
      ps_boot_unmark(fd, json_object_array_get_idx(ch[k], i));
  }
}

/* Старт демона: не оживить правила прошлых запусков и поставить
   правила этому. Токены расставит первый retile_all. */
static void ps_boot(int fd, json_object *tree) {
  if (fd < 0 || tree == nullptr)
    return;
  ps_boot_unmark(fd, tree);
  ps_sync_tree(fd, tree, false);
}

/* ── Активные fullscreen-окна. Пока хотя бы одно живо, слепые пути
   молчат: Sway переносит fullscreen_mode при swap, а снимок стола
   этого не отражает. ── */

#define FS_MAX 16
static int64_t g_fs_ids[FS_MAX];
static int g_fs_n = 0;

static bool fs_has(int64_t cid) {
  for (int i = 0; i < g_fs_n; i++)
    if (g_fs_ids[i] == cid)
      return true;
  return false;
}

static void fs_add(int64_t cid) {
  if (cid <= 0 || fs_has(cid) || g_fs_n >= FS_MAX)
    return;
  g_fs_ids[g_fs_n++] = cid;
}

static void fs_del(int64_t cid) {
  for (int i = 0; i < g_fs_n; i++)
    if (g_fs_ids[i] == cid) {
      g_fs_ids[i] = g_fs_ids[--g_fs_n];
      return;
    }
}

static bool fs_any(void) { return g_fs_n > 0; }

/* name_len передаётся явно: длина уже известна (json_object_get_string_len)
   или из strlen в вызывающем — не делаем strlen второй раз */
static void snap_store(int64_t ws, const char *name, size_t name_len,
                       int64_t master, const int64_t *stack, int n) {
  if (ws <= 0 || n < 0 || n > TILED_MAX)
    return;
  Snap *s = nullptr;
  for (int i = 0; i < WS_SNAP; i++)
    if (g_snap[i].ws == ws) {
      s = &g_snap[i];
      break;
    }
  if (s == nullptr) {
    for (int i = 0; i < WS_SNAP; i++) {
      if (g_snap[i].ws == 0) {
        s = &g_snap[i];
        break;
      }
      if (s == nullptr || g_snap[i].tick < s->tick)
        s = &g_snap[i];
    }
    s->tick = ++g_snap_tick;
  }
  s->ws = ws;
  /* длинное имя не влезает в гвард — честнее отказаться от слепых
     путей для этого стола, чем ездить по обрезанному имени */
  if (name != nullptr && name_len > 0 && name_len < sizeof s->name) {
    memcpy(s->name, name, name_len);
    s->name[name_len] = '\0';
  } else {
    s->name[0] = '\0';
  }
  s->master = master;
  s->partner = -1; /* неизвестен: snap_store_tiles уточнит из Tiled */
  s->flat = false;
  s->stack_flat = false;
  s->n = n;
  if (n > 0)
    memcpy(s->stack, stack, (size_t)n * sizeof stack[0]);
}

/* снимок по уже собранному порядку Tiled: [мастер] + стопка сверху
   вниз. Имя берём из JSON без второго strlen. */
static void snap_store_tiles(int64_t wid, json_object *ws, const Tiled *t) {
  json_object *name_obj = jget(ws, "name");
  const char *wsname = nullptr;
  size_t wsname_len = 0;
  if (name_obj != nullptr) {
    wsname = json_object_get_string(name_obj);
    int nl = json_object_get_string_len(name_obj);
    if (nl > 0)
      wsname_len = (size_t)nl;
  }
  snap_store(wid, wsname, wsname_len, t->id[0], &t->id[1], t->n - 1);
  /* _pN ставится только нашими структурными пачками (они гасят
     снимок), а retile_ws, отправивший unmark _p, обнуляет t.partner_id —
     значит, здесь partner всегда отражает реальную память стола:
     слепые spawn/death могут не тратить команду unmark, когда её нет. */
  Snap *s = snap_get(wid);
  if (s != nullptr) {
    s->partner = t->partner_id;
    /* слепой спавн свапает новичка с mark _m: пачка безопасна,
       только если мастер — прямой ребёнок ws. Обёртка-singleton
       (уход мастера в скретчпад и т.п.) ловит новичка внутрь,
       и слепая пачка только усугубляет вложенность. */
    s->flat = (t->n > 0 && t->parent[0] == ws);
    s->stack_flat = (t->n == 2 && t->parent[1] == ws);
  }
}

/* Снимок всё ещё описывает этот стол? После drag мастера на другой
   выход метка _m уезжает вместе с окном, а снимок источника остаётся
   прежним. Слепой spawn в таком состоянии свапнул бы новичка с чужим
   мастером и увёл его на второй выход. Сверяем держателя _m, его
   родителя и относительный порядок стопки по свежему Tiled.
   `ignore` — новичок: window::new приходит уже после вставки в дерево,
   поэтому его слота в снимке нет; остальные окна должны идти ровно в
   прежнем порядке. Не совпало — честный ретайл. */
[[nodiscard]] static bool snap_matches_tiled(const Snap *e, const Tiled *t,
                                             json_object *ws, int64_t ignore) {
  if (e == nullptr || t == nullptr || e->master <= 0)
    return false;
  if (t->master_id != e->master)
    return false;
  int mi = -1;
  for (int i = 0; i < t->n; i++)
    if (t->id[i] == e->master) {
      mi = i;
      break;
    }
  if (mi < 0 || t->parent[mi] != ws)
    return false;
  int si = 0;
  for (int i = 0; i < t->n; i++) {
    int64_t id = t->id[i];
    if (id == e->master || id == ignore)
      continue;
    if (si >= e->n || id != e->stack[si])
      return false;
    si++;
  }
  return si == e->n;
}

/* Снимок уже отработал pre-swap-правилом: новичок стоит в слоте 0,
   старый мастер всё ещё держит _m, остальные окна — ровно в прежнем
   порядке. Старый мастер может оказаться в любом месте стопки: Sway
   вставляет новичка не всегда наверх, и swap переносит мастера в слот
   новичка. Слепая пачка поэтому не делает первый swap, но всё равно
   переносит мастера наверх и чинит метки; позиция уже конечная, и
   анимация стартует слева. */
[[nodiscard]] static bool snap_matches_preswapped(const Snap *e,
                                                  const Tiled *t,
                                                  json_object *ws,
                                                  int64_t nid) {
  if (e == nullptr || t == nullptr || e->master <= 0 || nid <= 0)
    return false;
  if (t->n != e->n + 2 || t->id[0] != nid || t->master_id != e->master)
    return false;
  if (t->parent[0] != ws || !layout_is(ws, "splith"))
    return false;
  int si = 0;
  for (int i = 0; i < t->n; i++) {
    int64_t id = t->id[i];
    if (id == nid || id == e->master)
      continue;
    if (si >= e->n || id != e->stack[si])
      return false;
    si++;
  }
  return si == e->n;
}

/* ws, на котором умер держатель _m — из marks закрытого окна; 0 = нет.
   После отказа от --replace окно может нести и СТАРЫЕ _m чужих столов
   (метка уникальна и слезает лишь когда там родится новый мастер):
   выбираем стол, где ЭТО окно — мастер по снимку, иначе первый. */
static int64_t dead_master_ws(json_object *con, int64_t cid) {
  json_object *marks = jarr(con, "marks");
  if (marks == nullptr)
    return 0;
  size_t cnt = json_object_array_length(marks);
  int64_t first = 0;
  for (size_t i = 0; i < cnt; i++) {
    json_object *m = json_object_array_get_idx(marks, i);
    const char *s = m != nullptr ? json_object_get_string(m) : nullptr;
    char kind = 0;
    int64_t v = 0;
    if (parse_daemon_mark(s, &kind, &v) && kind == 'm') {
      Snap *sn = snap_get(v);
      if (sn != nullptr && sn->master == cid)
        return v;
      if (first == 0)
        first = v;
    }
  }
  return first;
}

/* Есть ли в поддереве ws тайл с чужой меткой демона (_m/_s/_p<other_ws>):
   признак кросс-мониторного drag, после которого стол потерял свои метки
   и требует пересчёта в watchdog. Новичок спавна таких меток не несёт,
   поэтому watchdog не путает его с перенесённым окном. */
static bool has_foreign_daemon_mark(json_object *n, int64_t wid) {
  json_object *marks = jarr(n, "marks");
  if (marks != nullptr) {
    size_t mc = json_object_array_length(marks);
    for (size_t mi = 0; mi < mc; mi++) {
      json_object *m = json_object_array_get_idx(marks, mi);
      const char *s = m != nullptr ? json_object_get_string(m) : nullptr;
      int64_t mw = 0;
      if (parse_daemon_mark(s, nullptr, &mw) && mw != wid)
        return true;
    }
  }
  json_object *nodes = jarr(n, "nodes");
  if (nodes == nullptr)
    return false;
  size_t cnt = json_object_array_length(nodes);
  for (size_t i = 0; i < cnt; i++)
    if (has_foreign_daemon_mark(json_object_array_get_idx(nodes, i), wid))
      return true;
  return false;
}

/* ── Есть ли выход заметно правее того, на котором стоит ws (с
   перекрытием по вертикали, если известна высота).
   Нужно ветке «move right из стопки»: с соседним выходом Sway после
   второго move right уносит окно туда, без него — оставляет плоский
   ряд на том же столе. Выходы лежат в корне дерева (type=output),
   rect — в общих координатах. ── */
static bool output_right_of(json_object *root, json_object *ws) {
  const char *name = jstr(ws, "output");
  json_object *outs = jarr(root, "nodes");
  if (name == nullptr || outs == nullptr)
    return false;
  size_t cnt = json_object_array_length(outs);
  json_object *cur = nullptr;
  for (size_t i = 0; i < cnt; i++) {
    json_object *o = json_object_array_get_idx(outs, i);
    const char *t = jstr(o, "type");
    if (t == nullptr || strcmp(t, "output") != 0)
      continue;
    const char *on = jstr(o, "name");
    if (on != nullptr && strcmp(on, name) == 0) {
      cur = o;
      break;
    }
  }
  json_object *cr = jget(cur, "rect");
  if (cr == nullptr)
    return false;
  int64_t cx = jint(cr, "x");
  int64_t cy = jint(cr, "y");
  int64_t cw = jint(cr, "width");
  int64_t ch = jint(cr, "height");
  if (cw <= 0)
    return false;
  for (size_t i = 0; i < cnt; i++) {
    json_object *o = json_object_array_get_idx(outs, i);
    if (o == nullptr || o == cur)
      continue;
    const char *t = jstr(o, "type");
    if (t == nullptr || strcmp(t, "output") != 0)
      continue;
    json_object *r = jget(o, "rect");
    if (r == nullptr)
      continue;
    int64_t rx = jint(r, "x");
    int64_t ry = jint(r, "y");
    int64_t rw = jint(r, "width");
    int64_t rh = jint(r, "height");
    if (rw > 0 && rx >= cx + cw / 2 &&
        (ch <= 0 || rh <= 0 || (ry < cy + ch && ry + rh > cy)))
      return true;
  }
  return false;
}
