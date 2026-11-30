/* echo.inc — Кэш эха собственных move-команд.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Порядок включения повторяет прежний порядок объявлений в main.c.
 * TTL, откат неудачных пачек и точечное снятие записей. */

#include "../sms.h"

/* ── Кэш эха: окна, которые ДВИГАЛИ наши команды. Их window::move —
   наше собственное эхо (одна move-команда = один window::move,
   замерено; swap/mark/resize эха не дают) — глотаем без пересчёта.
   Провалившаяся команда не эхает: её записи откатываются по reply
   ("success": false), иначе застрявший id проглотил бы будущий ход
   юзера. Close окна гасит записи (echo_forget), протухшее
   echo_consume стряхивает на месте.

   TTL — параметр записи, а не глобальная константа:
   - обычные наши move-команды — 500мс (эхо приходит за мс);
   - короткая move-команда «переброс на соседний выход» — 100мс:
     если Sway её проигнорировал, запись не должна долго висеть
     и глотать следующий жест юзера.
   Событие по окну под фокусом с короткой записью НЕ глотаем:
   move у Sway действует по фокусу, поэтому это скорее быстрый
   жест юзера (см. echo_consume_focused).
   Событие по окну под фокусом со СТАРОЙ записью — тоже не глотаем:
   эхо приходит за 2–4мс, а запись, которой больше ECHO_FRESH_MS,
   уже не доказывает, что событие наше. Так протухший дубль (две
   move-команды → одно событие) или не отработавшая команда больше
   не съедают жест юзера через полсекунды.
   ── */

constexpr int64_t ECHO_TTL_EXPLICIT_MS = 500;
constexpr int64_t ECHO_TTL_SHORT_MS = 100;

/* сколько эху позволено идти до своего события; замерено 2–4мс.
   50мс — запас на загруженную машину и всё ещё много меньше
   человеческого «нажал через четверть секунды после float». */
constexpr int64_t ECHO_FRESH_MS = 50;

static int64_t g_focus_ws = 0;  /* ws сфокусированного окна */
static int64_t g_focus_win = 0; /* сфокусированное окно (window::focus):
                                   смерть мастера отдаёт фокус новому,
                                   только если умерший его держал;
                                   сбрасывается при смене стола — на
                                   невидимом столе «фокус» неактуален,
                                   а window::focus при возврате
                                   восстановит */

typedef struct {
  int64_t id;
  int64_t t;    /* now_ms() записи */
  int64_t ttl;  /* explicit/short — разные окна */
  uint64_t seq; /* порядковый номер записи (откат неудачной пачки) */
} Echo;

static Echo g_echo[ECHO_MAX];
static int echo_n = 0;
static uint64_t g_echo_seq = 0;      /* счётчик записей */
static uint64_t g_echo_batch_lo = 0; /* seq до первой команды пачки */

static int64_t now_ms(void) {
  struct timespec ts = {0, 0};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0; /* монотонные часы не должны падать; без мусора в ts */
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void echo_prune(void) {
  int64_t now = now_ms();
  int w = 0;
  for (int i = 0; i < echo_n; i++)
    if (now - g_echo[i].t < g_echo[i].ttl)
      g_echo[w++] = g_echo[i];
  echo_n = w;
}

static void echo_track_ttl(int64_t id, int64_t ttl) {
  if (id <= 0)
    return;
  if (echo_n >= ECHO_MAX)
    echo_prune(); /* стряхнуть протухшее */
  if (echo_n >= ECHO_MAX) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      fprintf(stderr,
              "sms: переполнение кэша эха (%d) — лишнее "
              "эхо даст лишний ретайл, самолечится\n",
              ECHO_MAX);
    }
    return;
  }
  g_echo[echo_n].id = id;
  g_echo[echo_n].t = now_ms();
  g_echo[echo_n].ttl = ttl;
  g_echo[echo_n].seq = ++g_echo_seq;
  echo_n++;
  if (g_debug)
    fprintf(stderr, "echo+: id=%" PRId64 " ttl=%" PRId64 " seq=%" PRIu64 "\n",
            id, ttl, g_echo_seq);
}

/* Sway отклонил команды пачки — их window::move не придут. Записи,
   добавленные этой пачкой, иначе провисят TTL и могут съесть
   следующий жест юзера (та самая редкая поломка сетки). */
static void echo_rollback(uint64_t lo) {
  int w = 0;
  for (int i = 0; i < echo_n; i++)
    if (g_echo[i].seq <= lo)
      g_echo[w++] = g_echo[i];
  if (g_debug && w != echo_n)
    fprintf(stderr, "echo-rollback: lo=%" PRIu64 " снято=%d\n", lo,
            echo_n - w);
  echo_n = w;
}

/* Обычная move-команда отменяет короткую запись про это же окно:
   две записи на один id = два ожидаемых события, но Sway шлёт одно
   (наше), и вторая съедает СЛЕДУЮЩИЙ жест юзера. */
static void echo_drop_implicit(int64_t id) {
  for (int i = echo_n - 1; i >= 0; i--)
    if (g_echo[i].id == id && g_echo[i].ttl != ECHO_TTL_EXPLICIT_MS)
      g_echo[i] = g_echo[--echo_n];
}

static void echo_track(int64_t id) {
  echo_drop_implicit(id);
  echo_track_ttl(id, ECHO_TTL_EXPLICIT_MS);
}

/* С КОНЦА: записи одного id идут подряд (несколько move по одному
   окну); swap-remove кладёт последний элемент на место i, поэтому
   прямой цикл его бы пропустил. Съедаем РОВНО ОДНУ запись (одна
   команда = одно эхо) и заодно стряхиваем протухшие. focused передаётся
   снаружи, чтобы handle_event учитывал ещё и container.focused из
   самого window::move (когда g_focus_win обнулился при смене стола). */
static bool echo_consume_focused(int64_t id, bool focused) {
  int64_t now = now_ms();
  for (int i = echo_n - 1; i >= 0; i--) {
    if (now - g_echo[i].t >= g_echo[i].ttl) {
      if (g_debug)
        fprintf(stderr, "echo-expire: id=%" PRId64 " age=%" PRId64 "\n",
                g_echo[i].id, now - g_echo[i].t);
      g_echo[i] = g_echo[--echo_n]; /* протухло — стряхиваем */
      continue;
    }
    if (g_echo[i].id != id)
      continue;
    /* Окно под фокусом — единственное, на которое подействует жест
       юзера (move у Sway идёт по фокусу). Короткая запись не факт,
       что отработала; старая — уже не доказательство нашего эха.
       Оба случая не глотаем: лишний ретайл идемпотентен, а
       пропущенный жест оставил бы сетку сломанной до следующего
       события. Снимаем все старые/короткие записи этого id, чтобы
       лишний хвост не съел следующее движение. */
    bool short_rec = g_echo[i].ttl != ECHO_TTL_EXPLICIT_MS;
    bool stale = now - g_echo[i].t >= ECHO_FRESH_MS;
    if (focused && (short_rec || stale)) {
      if (g_debug)
        fprintf(stderr,
                "echo-: id=%" PRId64 " %s/фокус — не глотаем\n", id,
                short_rec ? "short" : "stale");
      for (int j = i; j >= 0; j--) {
        if (g_echo[j].id == id &&
            (g_echo[j].ttl != ECHO_TTL_EXPLICIT_MS ||
             now - g_echo[j].t >= ECHO_FRESH_MS))
          g_echo[j] = g_echo[--echo_n];
      }
      return false;
    }
    if (g_debug)
      fprintf(stderr,
              "echo-: id=%" PRId64 " age=%" PRId64 "мс ttl=%" PRId64
              " seq=%" PRIu64 "\n",
              id, now - g_echo[i].t, g_echo[i].ttl, g_echo[i].seq);
    g_echo[i] = g_echo[--echo_n];
    return true;
  }
  return false;
}

[[maybe_unused]] static bool echo_consume(int64_t id) {
  return echo_consume_focused(id, id == g_focus_win);
}

/* отладка: что лежит в кэше на момент события */
static void echo_dump(const char *tag) {
  if (!g_debug || echo_n == 0)
    return;
  int64_t now = now_ms();
  fprintf(stderr, "echo* %s n=%d:", tag, echo_n);
  for (int i = 0; i < echo_n; i++)
    fprintf(stderr, " %" PRId64 "(age=%" PRId64 ",ttl=%" PRId64 ")",
            g_echo[i].id, now - g_echo[i].t, g_echo[i].ttl);
  fputc('\n', stderr);
}

/* окно умерло — его эха уже не будет, записи гасим; с конца — по той
   же причине: swap-remove + подряд идущие дубли */
static void echo_forget(int64_t id) {
  int before = echo_n;
  for (int i = echo_n - 1; i >= 0; i--)
    if (g_echo[i].id == id)
      g_echo[i] = g_echo[--echo_n];
  if (g_debug && before != echo_n)
    fprintf(stderr, "echo-forget: id=%" PRId64 " снято=%d\n", id,
            before - echo_n);
}
