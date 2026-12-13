/* test_main.c — unit-тесты для sway-mstack.
 *
 * Файл включает src/main.c напрямую: демон — один статический
 * translation unit, и тестировать его внутренние помощники иначе
 * нельзя, не вынося их в отдельную библиотеку. `main` демона
 * переименовывается препроцессором, тестовый `main` остаётся свой.
 *
 * Запуск: meson compile -C build sms_unit && meson test -C build --suite unit
 * или напрямую: ./build/sms_unit
 *
 * Стиль: без фреймворков. CHECK печатает файл/строку и выражение,
 * в конце — сводка; ненулевой код возврата = провал.
 */

#define main sms_main
#include "../../src/main.c"
#undef main

#include <sys/socket.h>
#include <sys/wait.h>

/* Мини-фреймворк */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    g_checks++;                                                                \
    if (!(cond)) {                                                             \
      g_failures++;                                                            \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                          \
  } while (0)

#define CHECK_STR(actual, expected)                                            \
  do {                                                                         \
    const char *a_ = (actual);                                                 \
    const char *e_ = (expected);                                               \
    g_checks++;                                                                \
    if (a_ == nullptr || strcmp(a_, e_) != 0) {                                \
      g_failures++;                                                            \
      fprintf(stderr, "FAIL %s:%d: %s\n  ожидалось: \"%s\"\n  получено:  %s\n", \
              __FILE__, __LINE__, #actual, e_, a_ != nullptr ? a_ : "NULL");   \
    }                                                                          \
  } while (0)

static json_object *json(const char *text) {
  json_object *o = parse_json_exact(text, strlen(text));
  if (o == nullptr) {
    fprintf(stderr, "FATAL: тестовая JSON-строка не разбирается: %s\n", text);
    exit(2);
  }
  return o;
}

static void reset_runtime(void) {
  memset(g_snap, 0, sizeof g_snap);
  g_snap_tick = 1;
  memset(g_echo, 0, sizeof g_echo);
  echo_n = 0;
  g_echo_seq = 0;
  g_echo_batch_lo = 0;
  g_struct_sent = 0;
  g_focus_ws = 0;
  g_focus_win = 0;
  g_debug = false;
  MASTER_PCT = 55;
  g_fs_n = 0;
  g_promote_n = 0;
  g_retile_retry = false;
  g_recent_spawn_n = 0;
}

static void reset_snapshots(void) {
  memset(g_snap, 0, sizeof g_snap);
  g_snap_tick = 1;
}

static void reset_echo(void) {
  memset(g_echo, 0, sizeof g_echo);
  echo_n = 0;
  g_echo_seq = 0;
  g_echo_batch_lo = 0;
  g_focus_win = 0;
}

static Tiled empty_tiled(void) {
  Tiled t;
  memset(&t, 0, sizeof t);
  t.master_id = -1;
  t.stack_id = -1;
  t.partner_id = -1;
  return t;
}

/* Готовый успешный ответ Sway в очереди fd: send_cmd обязан его
   вычитать, иначе следующий обмен разъедется. */
static bool ipc_preload_ok(int fd) {
  const char *reply = "[{\"success\": true}]";
  return ipc_send(fd, RUN_COMMAND, reply, strlen(reply));
}

/* Прочитать отправленную демоном пачку с парной стороны socketpair. */
static char *ipc_read_cmd(int fd) {
  uint32_t type = 0;
  size_t len = 0;
  uint8_t *buf = ipc_recv(fd, &type, &len);
  if (buf == nullptr || type != RUN_COMMAND) {
    free(buf);
    return nullptr;
  }
  return (char *)buf;
}

/* ws_guard */

static void test_ws_guard(void) {
  char out[GUARD_MAX];

  CHECK(ws_guard(out, sizeof out, "1"));
  CHECK_STR(out, "workspace=\"^1$\"");

  CHECK(ws_guard(out, sizeof out, "my ws"));
  CHECK_STR(out, "workspace=\"^my\\ ws$\"");

  CHECK(ws_guard(out, sizeof out, "a:b/c.d"));
  CHECK_STR(out, "workspace=\"^a\\:b\\/c\\.d$\"");

  /* не-алнумерический ASCII — ровно один бэкслэш */
  CHECK(ws_guard(out, sizeof out, "a-b!c"));
  CHECK_STR(out, "workspace=\"^a\\-b\\!c$\"");

  /* UTF-8 идёт байт-в-байт: PCRE2_UTF не должен получить разорванный
     символ */
  CHECK(ws_guard(out, sizeof out, "рабочий"));
  CHECK_STR(out, "workspace=\"^рабочий$\"");

  CHECK(ws_guard(out, sizeof out, "a\"b"));
  CHECK_STR(out, "workspace=\"^a\\\"b$\"");

  CHECK(ws_guard(out, sizeof out, "a\\b"));
  CHECK_STR(out, "workspace=\"^a\\\\b$\"");

  /* хвостовой бэкслэш ломает поиск закрывающей кавычки */
  CHECK(!ws_guard(out, sizeof out, "bad\\"));
  /* бэкслэш перед кавычкой неоднозначен */
  CHECK(!ws_guard(out, sizeof out, "bad\\\"x"));
  /* контроль-байты */
  CHECK(!ws_guard(out, sizeof out, "bad\nname"));
  CHECK(!ws_guard(out, sizeof out, "bad\tname"));
  /* пустое/NULL имя */
  CHECK(!ws_guard(out, sizeof out, ""));
  CHECK(!ws_guard(out, sizeof out, nullptr));
  /* слишком маленький буфер */
  char tiny[16];
  CHECK(!ws_guard(tiny, 15, "1"));
  /* имя не влезает в буфер */
  CHECK(!ws_guard(tiny, 16, "0123456789"));
  /* ровно помещается: 12 байт префикса + 1 имя + $ " NUL = 16 */
  CHECK(ws_guard(tiny, 16, "1"));
  CHECK_STR(tiny, "workspace=\"^1$\"");
}

/* ws_focus_cmd */

static void test_ws_focus_cmd(void) {
  char out[WSNAME_MAX + 64];

  CHECK(ws_focus_cmd(out, sizeof out, "1"));
  CHECK_STR(out, "workspace --no-auto-back-and-forth \"1\"");

  CHECK(ws_focus_cmd(out, sizeof out, "мой стол"));
  CHECK_STR(out, "workspace --no-auto-back-and-forth \"мой стол\"");

  CHECK(ws_focus_cmd(out, sizeof out, "a b"));
  CHECK_STR(out, "workspace --no-auto-back-and-forth \"a b\"");

  static const char *const kw[] = {
      "next", "prev", "current", "back_and_forth", "next_on_output",
      "prev_on_output", "number", "output", "gaps",
      "--no-auto-back-and-forth", "NEXT", "Output", nullptr};
  for (int i = 0; kw[i] != nullptr; i++)
    CHECK(!ws_focus_cmd(out, sizeof out, kw[i]));

  CHECK(!ws_focus_cmd(out, sizeof out, "a\"b"));
  CHECK(!ws_focus_cmd(out, sizeof out, "a'b"));
  CHECK(!ws_focus_cmd(out, sizeof out, "a\\b"));
  CHECK(!ws_focus_cmd(out, sizeof out, "a\nb"));
  CHECK(!ws_focus_cmd(out, sizeof out, "a\tb"));
  CHECK(!ws_focus_cmd(out, sizeof out, ""));
  CHECK(!ws_focus_cmd(out, sizeof out, nullptr));

  /* буфер меньше команды — честный отказ, не обрезок */
  char small[16];
  CHECK(!ws_focus_cmd(small, sizeof small, "1"));
  CHECK(!ws_focus_cmd(out, 0, "1"));

  /* точный размер: длина + NUL */
  char exact[sizeof("workspace --no-auto-back-and-forth \"1\"")];
  CHECK(ws_focus_cmd(exact, sizeof exact, "1"));
  CHECK_STR(exact, "workspace --no-auto-back-and-forth \"1\"");
}

/* JSON-доступоры */

static void test_json_helpers(void) {
  json_object *o = json("{\"i\":42,\"big\":9007199254740993,"
                        "\"b\":true,\"f\":false,\"s\":\"x\","
                        "\"a\":[1,2],\"o\":{\"k\":1},\"n\":null}");

  CHECK(jint(o, "i") == 42);
  CHECK(jint(o, "big") == 9007199254740993LL);
  CHECK(jint(o, "missing") == -1);
  CHECK(jint(o, "s") == 0); /* json-c конвертирует, это не ошибка */

  CHECK(jstr(o, "s") != nullptr && strcmp(jstr(o, "s"), "x") == 0);
  CHECK(jstr(o, "missing") == nullptr);

  CHECK(jbool(o, "b"));
  CHECK(!jbool(o, "f"));
  CHECK(!jbool(o, "missing"));

  CHECK(jarr(o, "a") != nullptr);
  CHECK(json_object_array_length(jarr(o, "a")) == 2);
  CHECK(jarr(o, "o") == nullptr); /* объект — не массив */
  CHECK(jget(o, "o") != nullptr);
  /* json-c не хранит null-члены: ключ с JSON null исчезает */
  CHECK(jget(o, "n") == nullptr);
  CHECK(jget(o, "missing") == nullptr);

  CHECK(jget(nullptr, "a") == nullptr);
  CHECK(jarr(nullptr, "a") == nullptr);
  CHECK(jstr(nullptr, "a") == nullptr);
  CHECK(jint(nullptr, "a") == -1);
  CHECK(!jbool(nullptr, "a"));

  json_object_put(o);

  json_object *l = json("{\"layout\":\"splith\"}");
  CHECK(layout_is(l, "splith"));
  CHECK(!layout_is(l, "splitv"));
  CHECK(!layout_is(l, ""));
  json_object_put(l);
  CHECK(!layout_is(nullptr, "splith"));

  json_object *f = json("{\"floating\":\"auto_on\"}");
  CHECK(is_floating(f));
  json_object_put(f);
  f = json("{\"floating\":\"user_on\"}");
  CHECK(is_floating(f));
  json_object_put(f);
  f = json("{\"floating\":\"auto_off\"}");
  CHECK(!is_floating(f));
  json_object_put(f);
  f = json("{\"floating\":\"user_off\"}");
  CHECK(!is_floating(f));
  json_object_put(f);
  f = json("{}");
  CHECK(!is_floating(f));
  json_object_put(f);
  /* Sway 1.9: поля "floating" нет, только type */
  f = json("{\"type\":\"floating_con\"}");
  CHECK(is_floating(f));
  json_object_put(f);
  f = json("{\"type\":\"con\"}");
  CHECK(!is_floating(f));
  json_object_put(f);
  CHECK(!is_floating(nullptr));
}

/* is_tiled */

static void test_is_tiled(void) {
  struct {
    const char *text;
    bool want;
  } cases[] = {
      {"{\"type\":\"con\"}", true},
      {"{\"type\":\"con\",\"nodes\":[]}", true},
      {"{\"type\":\"con\",\"nodes\":[{}]}", false},
      {"{\"type\":\"con\",\"floating\":\"auto_on\"}", false},
      {"{\"type\":\"con\",\"floating\":\"user_on\"}", false},
      {"{\"type\":\"con\",\"floating\":\"auto_off\"}", true},
      {"{\"type\":\"con\",\"scratchpad_state\":\"fresh\"}", false},
      {"{\"type\":\"con\",\"scratchpad_state\":\"changed\"}", false},
      {"{\"type\":\"con\",\"scratchpad_state\":\"none\"}", true},
      {"{\"type\":\"workspace\"}", false},
      {"{\"type\":\"floating_con\"}", false},
      {"{}", false},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    json_object *o = json(cases[i].text);
    bool got = is_tiled(o);
    g_checks++;
    if (got != cases[i].want) {
      g_failures++;
      fprintf(stderr, "FAIL is_tiled(%s): ожидалось %d, получено %d\n",
              cases[i].text, (int)cases[i].want, (int)got);
    }
    json_object_put(o);
  }
}

/* collect / idx_of */

static const char *TREE_FIXTURE =
    "{"
    "\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
    "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},"
    "\"nodes\":["
    "{\"id\":10,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
    "\"rect\":{\"x\":0,\"y\":0,\"width\":704,\"height\":720},"
    "\"marks\":[\"_m4\"],\"nodes\":[]},"
    "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
    "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},"
    "\"marks\":[],\"nodes\":["
    "{\"id\":20,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
    "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":360},"
    "\"marks\":[\"_s4\"],\"nodes\":[]},"
    "{\"id\":30,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
    "\"rect\":{\"x\":704,\"y\":360,\"width\":576,\"height\":360},"
    "\"marks\":[\"_p4\"],\"nodes\":[]}"
    "]}"
    "]}";

static void test_collect(void) {
  json_object *ws = json(TREE_FIXTURE);
  Tiled t = empty_tiled();
  t.ws_w = jint(jget(ws, "rect"), "width");
  collect(ws, ws, "_m4", "_s4", "_p4", &t);

  CHECK(t.n == 3);
  CHECK(t.ws_w == 1280);
  CHECK(t.id[0] == 10 && t.id[1] == 20 && t.id[2] == 30);
  CHECK(t.rw[0] == 704 && t.rw[1] == 576 && t.rw[2] == 576);
  CHECK(t.master_id == 10);
  CHECK(t.stack_id == 20);
  CHECK(t.partner_id == 30);
  CHECK(t.parent[0] == ws);
  CHECK(t.parent[1] != ws && t.parent[1] == t.parent[2]);
  CHECK(!t.has_fs);

  CHECK(idx_of(&t, 10) == 0);
  CHECK(idx_of(&t, 20) == 1);
  CHECK(idx_of(&t, 30) == 2);
  CHECK(idx_of(&t, 40) == -1);
  CHECK(idx_of(&t, 0) == -1);
  CHECK(idx_of(&t, -1) == -1);

  Tiled empty = empty_tiled();
  CHECK(idx_of(&empty, 10) == -1);

  json_object_put(ws);

  /* Метка на контейнере без окон тоже находится: collect смотрит
     marks до проверки is_tiled. */
  json_object *odd = json("{\"id\":5,\"type\":\"workspace\","
                          "\"nodes\":[{\"id\":50,\"type\":\"con\","
                          "\"nodes\":[{\"id\":51,\"type\":\"con\"}]}]}");
  Tiled o = empty_tiled();
  collect(odd, odd, "_m5", "_s5", "_p5", &o);
  CHECK(o.n == 1 && o.id[0] == 51);
  json_object_put(odd);

  /* fullscreen-лист помечает весь стол: swap перенёс бы режим. */
  json_object *fs = json("{\"id\":6,\"type\":\"workspace\",\"nodes\":["
                         "{\"id\":60,\"type\":\"con\",\"fullscreen_mode\":1,"
                         "\"nodes\":[]}]}");
  Tiled ft = empty_tiled();
  collect(fs, fs, "_m6", "_s6", "_p6", &ft);
  CHECK(ft.n == 1 && ft.id[0] == 60);
  CHECK(ft.has_fs);
  json_object_put(fs);

  /* Переполнение TILED_MAX: лишние окна не управляются, но память
     не разъезжается. Предупреждение печатается один раз на процесс. */
  json_object *big = json_object_new_object();
  json_object_object_add(big, "id", json_object_new_int64(9));
  json_object_object_add(big, "type", json_object_new_string("workspace"));
  json_object *nodes = json_object_new_array();
  for (int i = 0; i < TILED_MAX + 4; i++) {
    json_object *c = json_object_new_object();
    json_object_object_add(c, "id", json_object_new_int64(100 + i));
    json_object_object_add(c, "type", json_object_new_string("con"));
    json_object_object_add(c, "nodes", json_object_new_array());
    json_object_array_add(nodes, c);
  }
  json_object_object_add(big, "nodes", nodes);
  Tiled b = empty_tiled();
  collect(big, big, "_m9", "_s9", "_p9", &b);
  CHECK(b.n == TILED_MAX);
  CHECK(b.id[0] == 100);
  CHECK(b.id[TILED_MAX - 1] == 100 + TILED_MAX - 1);
  json_object_put(big);
}

/* proportions_ok */

static void test_proportions(void) {
  Tiled t = empty_tiled();

  /* меньше двух окон — понятие доли не применяется */
  t.n = 0;
  CHECK(proportions_ok(&t, 0));
  t.n = 1;
  CHECK(proportions_ok(&t, 0));

  t.n = 2;
  t.rw[0] = 0;
  CHECK(proportions_ok(&t, 100)); /* ширина ещё не измерена */

  t.rw[0] = 55;
  CHECK(proportions_ok(&t, 45)); /* 55% */
  t.rw[0] = 52;
  CHECK(proportions_ok(&t, 48)); /* нижняя граница допуска */
  t.rw[0] = 58;
  CHECK(proportions_ok(&t, 42)); /* верхняя граница */
  t.rw[0] = 51;
  CHECK(!proportions_ok(&t, 49));
  t.rw[0] = 59;
  CHECK(!proportions_ok(&t, 41));

  /* zone_w <= 0 — база берётся из ширины воркспейса */
  t.ws_w = 100;
  t.rw[0] = 55;
  CHECK(proportions_ok(&t, 0));
  t.rw[0] = 51;
  CHECK(!proportions_ok(&t, 0));
  t.ws_w = 0;
  CHECK(proportions_ok(&t, 0)); /* базы нет — не трогаем */

  /* округление вниз: 549/1000 = 54% — в допуске */
  t.ws_w = 0;
  t.rw[0] = 549;
  CHECK(proportions_ok(&t, 451));
  t.rw[0] = 519;
  CHECK(!proportions_ok(&t, 481));

  /* MASTER_PCT меняется аргументом запуска — проверяем с 60 */
  MASTER_PCT = 60;
  t.rw[0] = 57;
  CHECK(proportions_ok(&t, 43));
  t.rw[0] = 56;
  CHECK(!proportions_ok(&t, 44));
  t.rw[0] = 63;
  CHECK(proportions_ok(&t, 37));
  t.rw[0] = 64;
  CHECK(!proportions_ok(&t, 36));
  MASTER_PCT = 55;
}

/* master_out_of_slot (watchdog свапа) */

static void test_master_out_of_slot(void) {
  json_object *ws = json(TREE_FIXTURE);
  Tiled t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(!master_out_of_slot(&t)); /* канон: _m в слоте 0 */
  json_object_put(ws);

  /* свап центра: мастер уехал в стопку, на его месте — её вершина */
  json_object *sw = json("{\"id\":4,\"type\":\"workspace\","
                         "\"nodes\":["
                         "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"]},"
                         "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
                         "\"nodes\":["
                         "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
                         "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled s = empty_tiled();
  collect(sw, sw, "_m4", "_s4", "_p4", &s);
  CHECK(s.n == 3);
  CHECK(s.master_id == 10 && s.id[0] == 20);
  CHECK(master_out_of_slot(&s));
  json_object_put(sw);

  Tiled one = empty_tiled();
  one.n = 1;
  one.id[0] = 10;
  one.master_id = 10;
  CHECK(!master_out_of_slot(&one)); /* одно окно — свапа нет */
  one.master_id = -1;
  CHECK(!master_out_of_slot(&one)); /* метки нет — не спорим */
  one.n = 2;
  one.id[1] = 11;
  one.master_id = 11;
  CHECK(master_out_of_slot(&one)); /* мастер в стопке */
  one.master_id = 10;
  CHECK(!master_out_of_slot(&one)); /* мастер на месте */
  one.master_id = 99;
  CHECK(!master_out_of_slot(&one)); /* метка на не-слоте — не спорим */
}

/* structure_drift (расширенный watchdog) */

static void test_structure_drift(void) {
  json_object *ws = json(TREE_FIXTURE);
  Tiled t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(!structure_drift(&t, ws)); /* канон */
  json_object_put(ws);

  /* свап центра: _m уехал в стопку */
  json_object *sw = json("{\"id\":4,\"type\":\"workspace\","
                         "\"layout\":\"splith\",\"nodes\":["
                         "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"]},"
                         "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
                         "\"nodes\":["
                         "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
                         "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled s = empty_tiled();
  collect(sw, sw, "_m4", "_s4", "_p4", &s);
  CHECK(structure_drift(&s, sw));
  json_object_put(sw);

  /* мастер заперт в singleton-обёртке (скретчпад/смерть соседа) */
  json_object *wrap =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":65,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":62,\"type\":\"con\",\"marks\":[\"_m4\"]}]},"
           "{\"id\":66,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":63,\"type\":\"con\",\"marks\":[\"_s4\"]}]}]}");
  Tiled w = empty_tiled();
  collect(wrap, wrap, "_m4", "_s4", "_p4", &w);
  CHECK(w.parent[0] != wrap && structure_drift(&w, wrap));
  json_object_put(wrap);

  /* n==2 канон плоский: два прямых соседа */
  json_object *flat =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"]}]}");
  Tiled f = empty_tiled();
  collect(flat, flat, "_m4", "_s4", "_p4", &f);
  CHECK(!structure_drift(&f, flat));
  json_object_put(flat);

  /* _s уехал на дно стопки вместе с брошенным окном: структура
     канонична, но якорь вершины потерян — дрейф */
  json_object *sdrift =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[]},"
           "{\"id\":30,\"type\":\"con\",\"marks\":[\"_s4\"]}]}]}");
  Tiled sd = empty_tiled();
  collect(sdrift, sdrift, "_m4", "_s4", "_p4", &sd);
  CHECK(structure_drift(&sd, sdrift));
  json_object_put(sdrift);

  /* та же стопка, но _s на её вершине — канон */
  json_object *stop =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"]},"
           "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled stp = empty_tiled();
  collect(stop, stop, "_m4", "_s4", "_p4", &stp);
  CHECK(!structure_drift(&stp, stop));
  json_object_put(stop);

  /* n==2, но окно стопки заперто в singleton-обёртке — дрейф */
  json_object *wrap2 =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":21,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"]}]}]}");
  Tiled w2 = empty_tiled();
  collect(wrap2, wrap2, "_m4", "_s4", "_p4", &w2);
  CHECK(w2.parent[1] != wrap2 && structure_drift(&w2, wrap2));
  json_object_put(wrap2);

  /* стол перевёрнут в splitv */
  json_object *vws =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled v = empty_tiled();
  collect(vws, vws, "_m4", "_s4", "_p4", &v);
  CHECK(structure_drift(&v, vws));
  json_object_put(vws);

  /* стопка-ряд splith: узкие полосы (n=3, чтобы был контейнер) */
  json_object *stripe =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[]},"
           "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled st = empty_tiled();
  collect(stripe, stripe, "_m4", "_s4", "_p4", &st);
  CHECK(structure_drift(&st, stripe));
  json_object_put(stripe);

  /* стопка разъехалась по двум контейнерам — дрейф */
  json_object *splitstack =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[]}]},"
           "{\"id\":12,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled ss = empty_tiled();
  collect(splitstack, splitstack, "_m4", "_s4", "_p4", &ss);
  CHECK(structure_drift(&ss, splitstack));
  json_object_put(splitstack);

  /* стопка собрана в splitv, но заперта в singleton-обёртке: листья
     выглядят канонично, top-level shape — нет */
  json_object *nested =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":12,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"]},"
           "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}]}");
  Tiled nw = empty_tiled();
  collect(nested, nested, "_m4", "_s4", "_p4", &nw);
  json_object *nwrap = json_object_array_get_idx(jarr(nested, "nodes"), 1);
  json_object *nstack = json_object_array_get_idx(jarr(nwrap, "nodes"), 0);
  CHECK(!con_direct_child(nested, nstack));
  CHECK(con_direct_child(nwrap, nstack));
  CHECK(structure_drift(&nw, nested));
  json_object_put(nested);

  /* tabbed/stacked стопки — легальный выбор юзера (n=3) */
  json_object *tabs =
      json("{\"id\":4,\"type\":\"workspace\",\"layout\":\"splith\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]},"
           "{\"id\":11,\"type\":\"con\",\"layout\":\"tabbed\",\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[]},"
           "{\"id\":30,\"type\":\"con\",\"marks\":[]}]}]}");
  Tiled tb = empty_tiled();
  collect(tabs, tabs, "_m4", "_s4", "_p4", &tb);
  CHECK(!structure_drift(&tb, tabs));
  json_object_put(tabs);

  /* одно окно / нет метки — watchdog не спорит */
  Tiled one = empty_tiled();
  one.n = 1;
  one.id[0] = 10;
  one.master_id = 10;
  CHECK(!structure_drift(&one, nullptr));
  one.n = 2;
  one.id[1] = 20;
  one.master_id = -1;
  CHECK(!structure_drift(&one, nullptr));
}

/* Watchdog не лечит дрейф, пока число окон не совпало со снимком:
   так window::new/close успевает отработать. После нескольких тиков
   потерянное событие всё равно лечится. */
static void test_watchdog_defer(void) {
  memset(g_snap, 0, sizeof g_snap);
  memset(g_wd_defer, 0, sizeof g_wd_defer);
  Snap *a = &g_snap[0];
  a->ws = 4;
  a->master = 5;
  a->n = 2; /* снимок: мастер + два окна стопки, всего 3 */
  Snap *b = &g_snap[1];
  b->ws = 7;
  b->master = 9;
  b->n = 3; /* всего 4 */
  CHECK(!wd_defer_drift(4, 3, nullptr)); /* нет снимка — не ждём */
  CHECK(!wd_defer_pending());
  /* Два стола со спавнами в полёте не сбивают счётчики друг друга. */
  CHECK(wd_defer_drift(4, 4, a)); /* окно появилось — пауза */
  CHECK(wd_defer_pending());
  CHECK(wd_defer_drift(7, 5, b));
  CHECK(wd_defer_drift(4, 4, a));
  CHECK(wd_defer_drift(7, 5, b));
  CHECK(wd_defer_drift(4, 4, a));
  CHECK(wd_defer_drift(7, 5, b));
  CHECK(!wd_defer_drift(4, 4, a)); /* событие потерялось — лечим */
  CHECK(!wd_defer_drift(7, 5, b));
  CHECK(!wd_defer_drift(4, 3, a)); /* всего 3 — совпало, сброс */
  CHECK(wd_defer_drift(4, 2, a)); /* смерть в полёте — снова пауза */
  CHECK(wd_defer_drift(4, 2, a));
  CHECK(wd_defer_drift(4, 2, a));
  CHECK(!wd_defer_drift(4, 2, a));
  /* Смена layout ждёт event столько же тиков, но своим счётчиком:
     иначе она сбрасывала бы паузу спавна и наоборот. */
  CHECK(wd_defer_layout(9, 4));
  CHECK(wd_defer_pending());
  CHECK(wd_defer_layout(9, 4));
  CHECK(wd_defer_layout(9, 4));
  CHECK(!wd_defer_layout(9, 4));
  wd_defer_forget(9);
  /* После лечения/форgetа счётчик не должен висеть вечно: иначе
     watchdog заново парсит неизменное дерево каждый тик. */
  wd_defer_forget(4);
  CHECK(wd_defer_pending());
  wd_defer_forget(7);
  CHECK(!wd_defer_pending());
  memset(g_snap, 0, sizeof g_snap);
  memset(g_wd_defer, 0, sizeof g_wd_defer);
}

/* Уехавшее на другой стол окно не должно ждать три тика, как close:
   Sway не шлёт window::move при броске на пустой стол. */
static void test_watchdog_moved_out(void) {
  json_object *root =
      json("{\"type\":\"root\",\"nodes\":["
           "{\"id\":4,\"type\":\"workspace\",\"nodes\":["
           "{\"id\":7,\"type\":\"con\"}]},"
           "{\"id\":6,\"type\":\"workspace\",\"nodes\":["
           "{\"id\":8,\"type\":\"con\"}]}]}");
  json_object *ws4 = json_object_array_get_idx(jarr(root, "nodes"), 0);
  Snap sn;
  memset(&sn, 0, sizeof sn);
  sn.ws = 4;
  sn.n = 1;
  sn.master = 8; /* мастер уехал на стол 6 */
  sn.stack[0] = 7;
  CHECK(snap_window_moved_out(&sn, ws4, root));
  sn.master = 7; /* окно стопки уехало, мастер остался */
  sn.stack[0] = 8;
  CHECK(snap_window_moved_out(&sn, ws4, root));
  sn.stack[0] = 99; /* окно закрылось — его нет в дереве */
  CHECK(!snap_window_moved_out(&sn, ws4, root));
  sn.master = 99; /* мастер закрылся */
  sn.stack[0] = 7;
  CHECK(!snap_window_moved_out(&sn, ws4, root));
  CHECK(!snap_window_moved_out(nullptr, ws4, root));
  json_object_put(root);
}

/* лечение обёртки вокруг стопки */

static void test_stack_wrapper_heal(void) {
  reset_runtime();
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  json_object *ws =
      json("{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
           "\"layout\":\"splith\",\"rect\":{\"width\":1280,\"height\":720},"
           "\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"],"
           "\"rect\":{\"x\":0,\"y\":0,\"width\":704,\"height\":720}},"
           "{\"id\":12,\"type\":\"con\",\"layout\":\"splitv\","
           "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},"
           "\"nodes\":["
           "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
           "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},"
           "\"nodes\":["
           "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"],"
           "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":360}},"
           "{\"id\":30,\"type\":\"con\",\"marks\":[],"
           "\"rect\":{\"x\":704,\"y\":360,\"width\":576,\"height\":360}}]}]}]}");

  /* ответ на пачку кладём заранее: send_cmd после отправки читает его */
  CHECK(ipc_send(sv[1], RUN_COMMAND, "[]", 2));
  CHECK(retile_ws(sv[0], ws, ws, &ACT_NONE));

  uint32_t type = 0;
  size_t len = 0;
  uint8_t *cmd = ipc_recv(sv[1], &type, &len);
  CHECK(cmd != nullptr && type == RUN_COMMAND);
  if (cmd != nullptr)
    CHECK(strstr((const char *)cmd, "[con_id=11] split none") != nullptr);
  free(cmd);

  json_object_put(ws);
  close(sv[0]);
  close(sv[1]);
}

/* Кросс-выходной бросок на левый край: Sway ставит брошенное окно
   первым, а прежний мастер остаётся ниже по DFS. Ретил обязан вернуть
   прежнего мастера наверх стопки — как при обычном drag left. */
static void test_retile_cross_output_drag_left(void) {
  reset_runtime();
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  const char *tree =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":1280,\"y\":0,\"width\":1280,\"height\":720},"
      "\"nodes\":["
      "{\"id\":11,\"type\":\"con\",\"app_id\":\"moved\",\"layout\":\"none\","
      "\"rect\":{\"x\":1280,\"y\":0,\"width\":704,\"height\":720},"
      "\"marks\":[],\"nodes\":[]},"
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"old\",\"layout\":\"none\","
      "\"rect\":{\"x\":1984,\"y\":0,\"width\":576,\"height\":240},"
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"s1\",\"layout\":\"none\","
      "\"rect\":{\"x\":1984,\"y\":240,\"width\":576,\"height\":240},"
      "\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"s2\",\"layout\":\"none\","
      "\"rect\":{\"x\":1984,\"y\":480,\"width\":576,\"height\":240},"
      "\"marks\":[],\"nodes\":[]}]}";
  json_object *ws = json(tree);
  CHECK(ws != nullptr);
  if (ws == nullptr) {
    close(sv[0]);
    close(sv[1]);
    return;
  }

  /* Сначала ответ на сверку дерева (пачка адресует _s), затем reply. */
  CHECK(ipc_send(sv[1], GET_TREE, tree, strlen(tree)));
  CHECK(ipc_preload_ok(sv[1]));

  Act act = ACT_NONE;
  act.moved = 11;
  act.dfs_order = true;
  CHECK(retile_ws(sv[0], ws, ws, &act));

  uint32_t type = 0;
  size_t len = 0;
  uint8_t *req = ipc_recv(sv[1], &type, &len);
  CHECK(req != nullptr && type == GET_TREE);
  free(req);
  char *cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr);
  if (cmd != nullptr) {
    CHECK(strstr(cmd, "[con_id=11] mark --add _m4") != nullptr);
    CHECK(strstr(cmd, "[con_id=10] swap container with mark _s4") != nullptr);
    CHECK(strstr(cmd, "[con_id=11] swap container with mark _m4") == nullptr);
    CHECK(strstr(cmd, "[con_id=11] focus") != nullptr);
    free(cmd);
  }

  json_object_put(ws);
  close(sv[0]);
  close(sv[1]);
}

/* dead_master_ws */

static void test_dead_master_ws(void) {
  reset_snapshots();

  json_object *c = json("{\"id\":10,\"marks\":[\"_m4\"]}");
  CHECK(dead_master_ws(c, 10) == 4);
  json_object_put(c);

  c = json("{\"id\":10,\"marks\":[\"_s4\",\"_p4\",\"foo\"]}");
  CHECK(dead_master_ws(c, 10) == 0);
  json_object_put(c);

  c = json("{\"id\":10}");
  CHECK(dead_master_ws(c, 10) == 0);
  json_object_put(c);

  CHECK(dead_master_ws(nullptr, 10) == 0);

  /* мусорные метки: 0, отрицательные и не-числа отбрасываются */
  c = json("{\"id\":10,\"marks\":[\"_m0\",\"_m-3\",\"_mx\",\"_m\"]}");
  CHECK(dead_master_ws(c, 10) == 0);
  json_object_put(c);

  /* несколько _m: выбирается стол, где это окно — мастер по снимку */
  snap_store(4, "1", 1, 10, nullptr, 0);
  c = json("{\"id\":10,\"marks\":[\"_m5\",\"_m4\"]}");
  CHECK(dead_master_ws(c, 10) == 4);
  json_object_put(c);

  /* без снимка — первая валидная метка */
  reset_snapshots();
  c = json("{\"id\":10,\"marks\":[\"_m5\",\"_m4\"]}");
  CHECK(dead_master_ws(c, 10) == 5);
  json_object_put(c);

  /* снимок есть, но мастер в нём — другое окно: первая метка */
  snap_store(4, "1", 1, 99, nullptr, 0);
  c = json("{\"id\":10,\"marks\":[\"_m5\",\"_m4\"]}");
  CHECK(dead_master_ws(c, 10) == 5);
  json_object_put(c);

  /* marks не массив — молча 0 */
  c = json("{\"id\":10,\"marks\":\"_m4\"}");
  CHECK(dead_master_ws(c, 10) == 0);
  json_object_put(c);
}

/* Снимки столов */

static void test_snapshots(void) {
  reset_snapshots();

  CHECK(snap_get(0) == nullptr);
  CHECK(snap_get(-1) == nullptr);
  CHECK(snap_get(4) == nullptr);

  int64_t stack[] = {20, 30};
  snap_store(4, "1", 1, 10, stack, 2);
  Snap *s = snap_get(4);
  CHECK(s != nullptr);
  if (s != nullptr) {
    CHECK(s->ws == 4);
    CHECK_STR(s->name, "1");
    CHECK(s->master == 10);
    CHECK(s->partner == -1);
    CHECK(s->n == 2);
    CHECK(s->stack[0] == 20 && s->stack[1] == 30);
  }

  snap_evict(4);
  CHECK(snap_get(4) == nullptr);
  snap_evict(4); /* повторно — no-op */
  snap_evict(0);
  snap_evict(-5);

  /* границы длины имени: 95 влезает, 96 — уже нет */
  char name[WSNAME_MAX + 1];
  memset(name, 'a', sizeof name);
  name[WSNAME_MAX - 1] = '\0';
  snap_store(5, name, WSNAME_MAX - 1, 10, nullptr, 0);
  s = snap_get(5);
  CHECK(s != nullptr && s->name[0] == 'a');
  CHECK(s != nullptr && strlen(s->name) == WSNAME_MAX - 1);

  name[WSNAME_MAX - 1] = 'a';
  name[WSNAME_MAX] = '\0';
  snap_store(6, name, WSNAME_MAX, 10, nullptr, 0);
  s = snap_get(6);
  CHECK(s != nullptr && s->name[0] == '\0');

  /* NULL/пустое имя — слепые пути для стола отключаются */
  snap_store(7, nullptr, 0, 10, nullptr, 0);
  s = snap_get(7);
  CHECK(s != nullptr && s->name[0] == '\0');
  snap_store(8, "", 0, 10, nullptr, 0);
  s = snap_get(8);
  CHECK(s != nullptr && s->name[0] == '\0');

  /* невалидные ws/n не создают снимок */
  reset_snapshots();
  snap_store(0, "1", 1, 10, nullptr, 0);
  snap_store(-1, "1", 1, 10, nullptr, 0);
  snap_store(4, "1", 1, 10, nullptr, -1);
  snap_store(4, "1", 1, 10, nullptr, TILED_MAX + 1);
  CHECK(snap_get(4) == nullptr);

  /* LRU: snap_get обновляет tick, поэтому вытесняется самый давний
     по чтению, а не по записи */
  reset_snapshots();
  for (int i = 1; i <= WS_SNAP; i++)
    snap_store(i, "x", 1, 100 + i, nullptr, 0);
  CHECK(snap_get(1) != nullptr); /* 1 — теперь самая свежая */
  snap_store(WS_SNAP + 1, "y", 1, 999, nullptr, 0);
  CHECK(snap_get(2) == nullptr); /* 2 — самая старая */
  CHECK(snap_get(1) != nullptr);
  CHECK(snap_get(WS_SNAP + 1) != nullptr);

  /* снапшот по Tiled: имя из JSON, порядок стопки, partner */
  reset_snapshots();
  json_object *ws = json(TREE_FIXTURE);
  Tiled t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  snap_store_tiles(4, ws, &t);
  s = snap_get(4);
  CHECK(s != nullptr);
  if (s != nullptr) {
    CHECK_STR(s->name, "1");
    CHECK(s->master == 10);
    CHECK(s->partner == 30);
    CHECK(s->n == 2);
    CHECK(s->stack[0] == 20 && s->stack[1] == 30);
    CHECK(s->flat); /* мастер — прямой ребёнок ws */
  }

  /* Снимок сверяется с живым Tiled: порядок, мастер и его метка.
     Расхождение означает, что слепой spawn свапнул бы новичка с
     чужим/переехавшим окном. */
  CHECK(snap_matches_tiled(s, &t, ws, 0));
  /* новичок в дереве уже есть — его слот не должен ломать сверку */
  Tiled with_new = empty_tiled();
  with_new.n = 4;
  with_new.id[0] = 10;
  with_new.id[1] = 99;
  with_new.id[2] = 20;
  with_new.id[3] = 30;
  with_new.parent[0] = ws;
  with_new.parent[1] = ws;
  with_new.parent[2] = t.parent[1];
  with_new.parent[3] = t.parent[2];
  with_new.master_id = 10;
  CHECK(snap_matches_tiled(s, &with_new, ws, 99));
  CHECK(!snap_matches_tiled(s, &with_new, ws, 0));
  Tiled changed = t;
  changed.id[1] = 30;
  changed.id[2] = 20;
  CHECK(!snap_matches_tiled(s, &changed, ws, 0));
  changed = t;
  changed.master_id = 30;
  CHECK(!snap_matches_tiled(s, &changed, ws, 0));
  changed = t;
  changed.n = 2;
  CHECK(!snap_matches_tiled(s, &changed, ws, 0));
  changed = t;
  changed.parent[0] = changed.parent[1];
  CHECK(!snap_matches_tiled(s, &changed, ws, 0));
  CHECK(!snap_matches_tiled(nullptr, &t, ws, 0));
  CHECK(!snap_matches_tiled(s, nullptr, ws, 0));
  json_object_put(ws);

  /* t.n == 1: стопка пуста, partner всё равно проставляется */
  reset_snapshots();
  json_object *single =
      json("{\"id\":4,\"name\":\"dev\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"],\"nodes\":[]}]}");
  Tiled one = empty_tiled();
  collect(single, single, "_m4", "_s4", "_p4", &one);
  snap_store_tiles(4, single, &one);
  s = snap_get(4);
  CHECK(s != nullptr && s->n == 0 && s->master == 10);
  CHECK(s != nullptr && s->partner == -1);
  CHECK(s != nullptr && s->flat);
  json_object_put(single);

  /* мастер в singleton-обёртке: слепой спавн должен отказаться */
  reset_snapshots();
  json_object *wrapped =
      json("{\"id\":4,\"name\":\"dev\",\"nodes\":["
           "{\"id\":65,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
           "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"]}]}]}");
  Tiled wr = empty_tiled();
  collect(wrapped, wrapped, "_m4", "_s4", "_p4", &wr);
  snap_store_tiles(4, wrapped, &wr);
  s = snap_get(4);
  CHECK(s != nullptr && !s->flat);
  json_object_put(wrapped);

  /* t.n == 0: снимок не создаётся (n = -1 отбрасывается) */
  reset_snapshots();
  json_object *none = json("{\"id\":4,\"name\":\"empty\",\"nodes\":[]}");
  Tiled zero = empty_tiled();
  collect(none, none, "_m4", "_s4", "_p4", &zero);
  snap_store_tiles(4, none, &zero);
  CHECK(snap_get(4) == nullptr);
  json_object_put(none);

  /* длинное имя в JSON — снимок без имени, честный путь */
  reset_snapshots();
  char longname[WSNAME_MAX + 8];
  memset(longname, 'n', sizeof longname - 1);
  longname[sizeof longname - 1] = '\0';
  json_object *lw = json_object_new_object();
  json_object_object_add(lw, "id", json_object_new_int64(4));
  json_object_object_add(lw, "name", json_object_new_string(longname));
  json_object_object_add(lw, "nodes", json_object_new_array());
  Tiled lt = empty_tiled();
  lt.n = 1;
  lt.id[0] = 10;
  snap_store_tiles(4, lw, &lt);
  s = snap_get(4);
  CHECK(s != nullptr && s->name[0] == '\0');
  json_object_put(lw);
}

/* pre-swap: новичок уже в слоте мастера */

static void test_snap_matches_preswapped(void) {
  reset_snapshots();
  json_object *ws = json(TREE_FIXTURE);
  Tiled t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  snap_store_tiles(4, ws, &t);
  Snap *s = snap_get(4);
  CHECK(s != nullptr);
  if (s == nullptr) {
    json_object_put(ws);
    return;
  }

  /* Правильный pre-swap: новичок 50 в слоте 0, старый мастер 10
     держит _m4 и стоит сразу за ним. */
  json_object *pre = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":50,\"type\":\"con\",\"app_id\":\"new\",\"layout\":\"none\","
      "\"marks\":[],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"marks\":[],"
      "\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"marks\":[\"_p4\"],\"nodes\":[]}]}]}");
  Tiled pt = empty_tiled();
  collect(pre, pre, "_m4", "_s4", "_p4", &pt);
  CHECK(pt.n == 4);
  CHECK(pt.id[0] == 50 && pt.id[1] == 10);
  CHECK(pt.master_id == 10);
  CHECK(snap_matches_preswapped(s, &pt, pre, 50));

  /* Старый мастер может остаться в любом месте стопки: Sway вставляет
     новичка не всегда наверх, и swap переносит мастера в слот новичка.
     Это всё ещё валидный pre-swap — пачка затем перенесёт мастера
     наверх, поэтому первый swap пропускается. */
  json_object *gap = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":50,\"type\":\"con\",\"app_id\":\"new\",\"layout\":\"none\","
      "\"marks\":[],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"marks\":[],"
      "\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"marks\":[\"_p4\"],\"nodes\":[]}]}]}");
  Tiled gt = empty_tiled();
  collect(gap, gap, "_m4", "_s4", "_p4", &gt);
  CHECK(gt.n == 4);
  CHECK(gt.id[0] == 50 && gt.id[1] == 20 && gt.master_id == 10);
  CHECK(snap_matches_preswapped(s, &gt, gap, 50));

  /* Порядок стопки под мастером тоже должен совпадать. */
  json_object *rev = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":50,\"type\":\"con\",\"app_id\":\"new\",\"layout\":\"none\","
      "\"marks\":[],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\",\"marks\":[],"
      "\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"marks\":[\"_p4\"],\"nodes\":[]},"
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"marks\":[\"_s4\"],\"nodes\":[]}]}]}");
  Tiled rt = empty_tiled();
  collect(rev, rev, "_m4", "_s4", "_p4", &rt);
  CHECK(!snap_matches_preswapped(s, &rt, rev, 50));

  /* Не тот размер/мастер/слот — обычный путь. */
  CHECK(!snap_matches_preswapped(s, &t, ws, 50));
  Tiled bad = pt;
  bad.master_id = 20;
  CHECK(!snap_matches_preswapped(s, &bad, pre, 50));
  bad = pt;
  bad.id[0] = 20;
  bad.id[1] = 50;
  CHECK(!snap_matches_preswapped(s, &bad, pre, 50));
  CHECK(!snap_matches_preswapped(nullptr, &pt, pre, 50));
  CHECK(!snap_matches_preswapped(s, nullptr, pre, 50));
  CHECK(!snap_matches_preswapped(s, &pt, pre, 0));

  json_object_put(ws);
  json_object_put(pre);
  json_object_put(gap);
  json_object_put(rev);
}

/* Слепое закрытие окна стопки */

static void test_close_fast(void) {
  reset_snapshots();
  int64_t stack[] = {20, 30, 40};
  snap_store(4, "1", 1, 10, stack, 3);
  Snap *s = snap_get(4);
  CHECK(s != nullptr);
  if (s != nullptr)
    s->flat = true;

  /* середина стопки: снимок сдвигается, мастер не меняется */
  CHECK(close_fast(-1, 30));
  s = snap_get(4);
  CHECK(s != nullptr && s->n == 2);
  CHECK(s != nullptr && s->stack[0] == 20 && s->stack[1] == 40);
  CHECK(s != nullptr && s->master == 10);

  /* верх стопки держит _s: метка умирает с окном, снимок сдвигается,
     _s перевешивается на новый верх (close_fast шлёт mark --add) */
  CHECK(close_fast(-1, 20));
  s = snap_get(4);
  CHECK(s != nullptr && s->n == 1 && s->stack[0] == 40);

  /* мастер — не наш случай: полный ретайл */
  reset_snapshots();
  snap_store(4, "1", 1, 10, stack, 2);
  CHECK(!close_fast(-1, 10));

  /* держатель _p — тоже полный ретайл, снимок цел */
  reset_snapshots();
  snap_store(4, "1", 1, 10, stack, 2);
  s = snap_get(4);
  if (s != nullptr)
    s->partner = 30;
  CHECK(!close_fast(-1, 30));
  s = snap_get(4);
  CHECK(s != nullptr && s->n == 2 && s->stack[0] == 20 && s->stack[1] == 30);

  /* последнее окно стопки: стопка пуста, мастер на месте */
  reset_snapshots();
  int64_t only[] = {20};
  snap_store(4, "1", 1, 10, only, 1);
  CHECK(close_fast(-1, 20));
  s = snap_get(4);
  CHECK(s != nullptr && s->n == 0 && s->master == 10);

  /* чужое/неизвестное окно — не наш случай */
  CHECK(!close_fast(-1, 999));
  CHECK(!close_fast(-1, 0));
  CHECK(!close_fast(-1, -1));
}

/* Кэш эха */

static void test_echo(void) {
  reset_echo();

  echo_track(10);
  CHECK(echo_n == 1);
  CHECK(g_echo[0].id == 10);
  CHECK(g_echo[0].ttl == ECHO_TTL_EXPLICIT_MS);
  CHECK(echo_consume(10));
  CHECK(echo_n == 0);
  CHECK(!echo_consume(10));

  /* короткая запись под фокусом — вероятно, жест юзера: не глотаем,
     но запись снимаем */
  reset_echo();
  g_focus_win = 12;
  echo_track_ttl(12, ECHO_TTL_SHORT_MS);
  CHECK(!echo_consume(12));
  CHECK(echo_n == 0);

  /* явная запись под фокусом — наше эхо, глотаем */
  reset_echo();
  g_focus_win = 12;
  echo_track(12);
  CHECK(echo_consume(12));
  CHECK(echo_n == 0);

  /* протухшая явная запись на окне под фокусом — уже не наше эхо:
     move идёт по фокусу, а запись от прошлой пачки могла пережить
     своё событие (дубль/команда, которую Sway не отработал) и
     дождаться жеста юзера через сотни мс.
     Не глотаем; запись снимаем, чтобы она не съела следующее. */
  reset_echo();
  g_focus_win = 21;
  echo_track(21);
  g_echo[0].t = now_ms() - (ECHO_FRESH_MS + 100);
  CHECK(!echo_consume(21));
  CHECK(echo_n == 0);

  /* та же протухшая запись на нефокусном окне — обычное эхо: глотаем,
     жест юзера по нему не пройдёт (move действует по фокусу) */
  reset_echo();
  g_focus_win = 22;
  echo_track(23);
  g_echo[0].t = now_ms() - (ECHO_FRESH_MS + 100);
  CHECK(echo_consume(23));
  CHECK(echo_n == 0);

  /* свежая запись под фокусом (замеренное эхо 2–4мс) глотается */
  reset_echo();
  g_focus_win = 21;
  echo_track(21);
  g_echo[0].t = now_ms() - 1;
  CHECK(echo_consume(21));
  CHECK(echo_n == 0);

  /* обычный move отменяет короткую запись про то же окно: на одно
     действие — одно событие */
  reset_echo();
  echo_track_ttl(13, ECHO_TTL_SHORT_MS);
  echo_track(13);
  CHECK(echo_n == 1);
  CHECK(g_echo[0].ttl == ECHO_TTL_EXPLICIT_MS);
  CHECK(echo_consume(13));
  CHECK(!echo_consume(13));

  /* close гасит все записи окна */
  reset_echo();
  echo_track(14);
  echo_track(14);
  CHECK(echo_n == 2);
  echo_forget(14);
  CHECK(echo_n == 0);
  echo_forget(99); /* чужое окно — no-op */
  CHECK(echo_n == 0);

  /* откат неудачной пачки: остаются записи до lo */
  reset_echo();
  echo_track(15);
  uint64_t lo = g_echo_seq;
  echo_track(16);
  echo_track(17);
  echo_rollback(lo);
  CHECK(echo_n == 1);
  CHECK(g_echo[0].id == 15);
  echo_rollback(0);
  CHECK(echo_n == 0);

  /* протухание: consume стряхивает просроченное */
  reset_echo();
  echo_track_ttl(18, 100);
  g_echo[0].t = now_ms() - 200;
  CHECK(!echo_consume(18));
  CHECK(echo_n == 0);

  /* prune чистит всё просроченное, свежее оставляет */
  reset_echo();
  echo_track_ttl(19, 100);
  echo_track_ttl(20, 500);
  g_echo[0].t = now_ms() - 200;
  echo_prune();
  CHECK(echo_n == 1);
  CHECK(g_echo[0].id == 20);

  /* идемпотентность: невалидные id игнорируются */
  reset_echo();
  echo_track(0);
  echo_track(-5);
  echo_track_ttl(0, ECHO_TTL_SHORT_MS);
  CHECK(echo_n == 0);

  /* переполнение: лишняя запись отбрасывается, массив не разъезжается.
     Один warning в stderr — ожидаемо. */
  reset_echo();
  for (int i = 0; i < ECHO_MAX; i++)
    echo_track(1000 + i);
  CHECK(echo_n == ECHO_MAX);
  echo_track(9999);
  CHECK(echo_n == ECHO_MAX);
  CHECK(g_echo[ECHO_MAX - 1].id == 1000 + ECHO_MAX - 1);
}

/* cmd_append / cmd_struct / cmd_move */

static void test_cmd_builders(void) {
  reset_runtime();

  char buf[64];
  size_t off = 0;
  buf[0] = '\0';

  CHECK(cmd_append(buf, sizeof buf, &off, "one"));
  CHECK_STR(buf, "one");
  CHECK(off == 3);
  CHECK(g_echo_batch_lo == g_echo_seq);

  echo_track(5); /* имитируем команду между append'ами */
  uint64_t batch_lo = g_echo_batch_lo;
  CHECK(cmd_append(buf, sizeof buf, &off, "two"));
  CHECK_STR(buf, "one; two");
  CHECK(off == 8);
  CHECK(g_echo_batch_lo == batch_lo); /* граница пачки не сдвинулась */

  /* не влезает — false, буфер и off не тронуты */
  char small[8];
  size_t soff = 0;
  small[0] = '\0';
  CHECK(cmd_append(small, sizeof small, &soff, "abcd")); /* 4+3 < 8 */
  CHECK_STR(small, "abcd");
  CHECK(!cmd_append(small, sizeof small, &soff, "ef")); /* 4+2+3 >= 8 */
  CHECK(soff == 4);
  CHECK_STR(small, "abcd");

  /* ровно допустимая граница: off + len + 3 < cap, здесь 5+3 = 8 < 9 */
  char exact[9];
  size_t eoff = 0;
  exact[0] = '\0';
  CHECK(cmd_append(exact, sizeof exact, &eoff, "abcde"));
  CHECK_STR(exact, "abcde");

  /* структурная команда считается, провалившаяся — нет */
  reset_runtime();
  char sbuf[16];
  size_t soff2 = 0;
  sbuf[0] = '\0';
  CHECK(cmd_struct(sbuf, sizeof sbuf, &soff2, "abcd"));
  CHECK(g_struct_sent == 1);
  CHECK(!cmd_struct(sbuf, sizeof sbuf, &soff2, "0123456789"));
  CHECK(g_struct_sent == 1);

  char tiny[8];
  size_t toff = 0;
  tiny[0] = '\0';
  CHECK(cmd_struct(tiny, sizeof tiny, &toff, "abcd"));
  CHECK(g_struct_sent == 2);
  CHECK(!cmd_struct(tiny, sizeof tiny, &toff, "ef"));
  CHECK(g_struct_sent == 2);

  /* move: структура + эхо; move_short: короткий TTL */
  reset_runtime();
  char mbuf[64];
  size_t moff = 0;
  mbuf[0] = '\0';
  CHECK(cmd_move(mbuf, sizeof mbuf, &moff, "move left", 42));
  CHECK(g_struct_sent == 1);
  CHECK(echo_n == 1 && g_echo[0].id == 42);
  CHECK(g_echo[0].ttl == ECHO_TTL_EXPLICIT_MS);

  reset_runtime();
  size_t shoff = 0;
  mbuf[0] = '\0';
  CHECK(cmd_move_short(mbuf, sizeof mbuf, &shoff, "move right", 43));
  CHECK(g_struct_sent == 1);
  CHECK(echo_n == 1 && g_echo[0].id == 43);
  CHECK(g_echo[0].ttl == ECHO_TTL_SHORT_MS);

  /* провал move не оставляет эха */
  reset_runtime();
  char mtiny[8];
  size_t mtoff = 0;
  mtiny[0] = '\0';
  CHECK(!cmd_move(mtiny, sizeof mtiny, &mtoff, "abcdef", 44));
  CHECK(echo_n == 0);
  CHECK(g_struct_sent == 0);
}

/* parse_json_exact */

static void test_parse_json_exact(void) {
  const char *text = "{\"a\":1}";
  json_object *o = parse_json_exact(text, strlen(text));
  CHECK(o != nullptr);
  if (o != nullptr) {
    CHECK(jint(o, "a") == 1);
    json_object_put(o);
  }

  /* длина точная, NUL-терминатор не обязателен */
  char *raw = malloc(7);
  CHECK(raw != nullptr);
  if (raw != nullptr) {
    memcpy(raw, "{\"a\":1}", 7);
    o = parse_json_exact(raw, 7);
    CHECK(o != nullptr);
    if (o != nullptr)
      json_object_put(o);
    free(raw);
  }

  CHECK(parse_json_exact(nullptr, 10) == nullptr);
  CHECK(parse_json_exact("", 0) == nullptr);
  CHECK(parse_json_exact("{\"a\":", 5) == nullptr);
  CHECK(parse_json_exact("garbage", 7) == nullptr);
  /* API json-c принимает int; больше — отказ до чтения буфера */
  CHECK(parse_json_exact("x", (size_t)INT_MAX + 1) == nullptr);

  o = parse_json_exact("[1,2,3]", 7);
  CHECK(o != nullptr && json_object_is_type(o, json_type_array));
  if (o != nullptr)
    json_object_put(o);
}

/* output_right_of */

static void test_output_right_of(void) {
  json_object *root = json(
      "{\"nodes\":["
      "{\"type\":\"output\",\"name\":\"HEADLESS-1\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720}},"
      "{\"type\":\"output\",\"name\":\"HEADLESS-2\","
      "\"rect\":{\"x\":1280,\"y\":0,\"width\":1920,\"height\":1080}},"
      "{\"type\":\"con\",\"name\":\"not-output\","
      "\"rect\":{\"x\":5000,\"y\":0,\"width\":100,\"height\":100}}"
      "]}");

  json_object *ws1 = json("{\"output\":\"HEADLESS-1\"}");
  json_object *ws2 = json("{\"output\":\"HEADLESS-2\"}");
  json_object *wsx = json("{\"output\":\"NOPE\"}");
  json_object *wsm = json("{}");

  CHECK(output_right_of(root, ws1));
  CHECK(!output_right_of(root, ws2)); /* правее ничего нет */
  CHECK(!output_right_of(root, wsx));
  CHECK(!output_right_of(root, wsm));
  CHECK(!output_right_of(root, nullptr));
  CHECK(!output_right_of(nullptr, ws1));

  json_object_put(ws1);
  json_object_put(ws2);
  json_object_put(wsx);
  json_object_put(wsm);
  json_object_put(root);

  /* порог: кандидат должен начинаться не левее cx + cw/2 */
  json_object *edge = json(
      "{\"nodes\":["
      "{\"type\":\"output\",\"name\":\"L\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1000,\"height\":500}},"
      "{\"type\":\"output\",\"name\":\"R\","
      "\"rect\":{\"x\":500,\"y\":0,\"width\":500,\"height\":500}}"
      "]}");
  json_object *wsl = json("{\"output\":\"L\"}");
  CHECK(output_right_of(edge, wsl));
  json_object_put(edge);

  edge = json(
      "{\"nodes\":["
      "{\"type\":\"output\",\"name\":\"L\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1000,\"height\":500}},"
      "{\"type\":\"output\",\"name\":\"R\","
      "\"rect\":{\"x\":499,\"y\":0,\"width\":500,\"height\":500}}"
      "]}");
  CHECK(!output_right_of(edge, wsl));
  json_object_put(edge);

  /* нулевая ширина кандидата/текущего — не считается */
  edge = json(
      "{\"nodes\":["
      "{\"type\":\"output\",\"name\":\"L\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":0,\"height\":500}},"
      "{\"type\":\"output\",\"name\":\"R\","
      "\"rect\":{\"x\":100,\"y\":0,\"width\":500,\"height\":500}}"
      "]}");
  json_object *wsl2 = json("{\"output\":\"L\"}");
  CHECK(!output_right_of(edge, wsl2));
  json_object_put(edge);

  edge = json(
      "{\"nodes\":["
      "{\"type\":\"output\",\"name\":\"L\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1000,\"height\":500}},"
      "{\"type\":\"output\",\"name\":\"R\","
      "\"rect\":{\"x\":2000,\"y\":0,\"width\":0,\"height\":500}}"
      "]}");
  CHECK(!output_right_of(edge, wsl2));
  json_object_put(edge);

  /* выход вертикально над текущим — не «правее» */
  edge = json(
      "{\"nodes\":["
      "{\"type\":\"output\",\"name\":\"L\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1000,\"height\":500}},"
      "{\"type\":\"output\",\"name\":\"TOP\","
      "\"rect\":{\"x\":0,\"y\":-600,\"width\":1000,\"height\":500}}"
      "]}");
  CHECK(!output_right_of(edge, wsl2));
  json_object_put(edge);

  json_object_put(wsl);
  json_object_put(wsl2);

  /* нет nodes / rect — false, не падение */
  edge = json("{}");
  json_object *wsl3 = json("{\"output\":\"L\"}");
  CHECK(!output_right_of(edge, wsl3));
  json_object_put(edge);
  edge = json("{\"nodes\":[{\"type\":\"output\",\"name\":\"L\"}]}");
  CHECK(!output_right_of(edge, wsl3));
  json_object_put(edge);
  json_object_put(wsl3);
}

/* is_marked_daemon */

static void test_is_marked_daemon(void) {
  struct {
    const char *text;
    bool want;
  } cases[] = {
      {"{\"marks\":[\"_m4\"]}", true},
      {"{\"marks\":[\"_s4\"]}", true},
      {"{\"marks\":[\"_p4\"]}", true},
      {"{\"marks\":[\"foo\",\"_p4\"]}", true},
      {"{\"marks\":[\"foo\",\"_x4\"]}", false},
      {"{\"marks\":[\"M4\"]}", false},
      {"{\"marks\":[\"_\"]}", false},
      {"{\"marks\":[\"_q4\"]}", false},
      {"{\"marks\":[]}", false},
      {"{\"marks\":\"_m4\"}", false},
      {"{}", false},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    json_object *o = json(cases[i].text);
    bool got = is_marked_daemon(o);
    g_checks++;
    if (got != cases[i].want) {
      g_failures++;
      fprintf(stderr, "FAIL is_marked_daemon(%s): ожидалось %d, получено %d\n",
              cases[i].text, (int)cases[i].want, (int)got);
    }
    json_object_put(o);
  }
  CHECK(!is_marked_daemon(nullptr));
}

/* find_focused */

static void test_find_focused(void) {
  json_object *ws_out = nullptr;

  json_object *tree = json(
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
      "\"nodes\":[]}"
      "]}");
  CHECK(find_focused(tree, nullptr, &ws_out) == nullptr);
  CHECK(ws_out != nullptr && jint(ws_out, "id") == 4);
  json_object_put(tree);

  ws_out = nullptr;
  tree = json(
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
      "\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"focused\":false,\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"focused\":true,\"nodes\":[]}]}"
      "]}"
      "]}");
  json_object *leaf = find_focused(tree, nullptr, &ws_out);
  CHECK(leaf != nullptr && jint(leaf, "id") == 6);
  CHECK(ws_out != nullptr && jint(ws_out, "id") == 4);
  json_object_put(tree);

  /* плавающее окно — тоже лист */
  ws_out = nullptr;
  tree = json(
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
      "\"nodes\":[],\"floating_nodes\":["
      "{\"id\":7,\"type\":\"floating_con\",\"focused\":true,\"nodes\":[]}]}"
      "]}");
  leaf = find_focused(tree, nullptr, &ws_out);
  CHECK(leaf != nullptr && jint(leaf, "id") == 7);
  json_object_put(tree);

  /* несфокусированный стол и окна — ничего */
  ws_out = nullptr;
  tree = json(
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":false,"
      "\"nodes\":[{\"id\":5,\"type\":\"con\",\"focused\":false,\"nodes\":[]}]}"
      "]}");
  CHECK(find_focused(tree, nullptr, &ws_out) == nullptr);
  CHECK(ws_out == nullptr);
  json_object_put(tree);

  /* контейнер с детьми не может быть листом, даже если focused */
  ws_out = nullptr;
  tree = json(
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
      "\"nodes\":[{\"id\":5,\"type\":\"con\",\"focused\":true,"
      "\"nodes\":[{\"id\":6,\"type\":\"con\",\"focused\":false,\"nodes\":[]}]}]}"
      "]}");
  CHECK(find_focused(tree, nullptr, &ws_out) == nullptr);
  json_object_put(tree);
}

/* workspace-события */

static void test_handle_ws_event(void) {
  reset_runtime();

  json_object *ev = json("{\"change\":\"focus\",\"current\":{\"id\":4}}");
  handle_ws_event(-1, ev);
  CHECK(g_focus_ws == 4);
  json_object_put(ev);

  /* тот же стол — память окна сохраняется */
  g_focus_win = 99;
  ev = json("{\"change\":\"focus\",\"current\":{\"id\":4}}");
  handle_ws_event(-1, ev);
  CHECK(g_focus_ws == 4);
  CHECK(g_focus_win == 99);
  json_object_put(ev);

  /* смена стола гасит память окна */
  ev = json("{\"change\":\"focus\",\"current\":{\"id\":5}}");
  handle_ws_event(-1, ev);
  CHECK(g_focus_ws == 5);
  CHECK(g_focus_win == 0);
  json_object_put(ev);

  /* не-focus и пустой current игнорируются */
  g_focus_ws = 5;
  g_focus_win = 77;
  ev = json("{\"change\":\"rename\",\"current\":{\"id\":9}}");
  handle_ws_event(-1, ev);
  CHECK(g_focus_ws == 5 && g_focus_win == 77);
  json_object_put(ev);
  ev = json("{\"change\":\"focus\"}");
  handle_ws_event(-1, ev);
  CHECK(g_focus_ws == 5 && g_focus_win == 77);
  json_object_put(ev);
  handle_ws_event(-1, nullptr);
  CHECK(g_focus_ws == 5 && g_focus_win == 77);
}

/* IPC-фрейминг */

static void test_ipc(void) {
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  CHECK(ipc_send(sv[0], RUN_COMMAND, "hello", 5));
  uint32_t type = 0;
  size_t len = 0;
  uint8_t *buf = ipc_recv(sv[1], &type, &len);
  CHECK(buf != nullptr);
  CHECK(type == RUN_COMMAND);
  CHECK(len == 5);
  if (buf != nullptr) {
    CHECK(memcmp(buf, "hello", 5) == 0);
    CHECK(buf[5] == '\0');
    free(buf);
  }

  /* пустой payload — только заголовок; recv отдаёт пустую строку */
  CHECK(ipc_send(sv[0], GET_TREE, nullptr, 0));
  buf = ipc_recv(sv[1], &type, &len);
  CHECK(buf != nullptr);
  CHECK(type == GET_TREE);
  CHECK(len == 0);
  if (buf != nullptr) {
    CHECK(buf[0] == '\0');
    free(buf);
  }

  /* out_len == nullptr допустим */
  CHECK(ipc_send(sv[0], SUBSCRIBE, "[]", 2));
  buf = ipc_recv(sv[1], &type, nullptr);
  CHECK(buf != nullptr && type == SUBSCRIBE);
  free(buf);

  /* битая магия — nullptr */
  uint8_t bad[14] = {'B', 'A', 'D', 'I', 'P', 'C', 0, 0, 0, 0, 0, 0, 0, 0};
  CHECK(write_all(sv[0], bad, sizeof bad));
  CHECK(ipc_recv(sv[1], &type, &len) == nullptr);

  /* payload длиннее IPC_MAX_LEN дренируется; при обрыве — nullptr */
  uint32_t huge = IPC_MAX_LEN + 1;
  uint8_t head[14] = {'i', '3', '-', 'i', 'p', 'c'};
  memcpy(head + 6, &huge, 4);
  uint32_t zero = 0;
  memcpy(head + 10, &zero, 4);
  CHECK(write_all(sv[0], head, sizeof head));
  close(sv[0]);
  sv[0] = -1;
  CHECK(ipc_recv(sv[1], &type, &len) == nullptr);

  /* слишком длинный payload не отправляется */
  CHECK(!ipc_send(sv[1], RUN_COMMAND, "", (size_t)UINT32_MAX + 1));

  close(sv[1]);
}

/* кэш сырого дерева watchdog */

static void test_watchdog_cache(void) {
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  free(g_wd_raw);
  g_wd_raw = nullptr;
  g_wd_raw_len = 0;
  wd_raw_forget();

  const char *a = "{\"id\":4}";
  const char *b = "{\"id\":5}";

  /* первый ответ разбирается и попадает в кэш */
  CHECK(ipc_send(sv[1], GET_TREE, a, strlen(a)));
  json_object *t = get_tree_watchdog(sv[0], false);
  CHECK(t != nullptr);
  if (t != nullptr) {
    CHECK(jint(t, "id") == 4);
    json_object_put(t);
  }

  /* байт в байт тот же ответ — разбор пропущен */
  CHECK(ipc_send(sv[1], GET_TREE, a, strlen(a)));
  CHECK(get_tree_watchdog(sv[0], false) == nullptr);

  /* force: отложенный дрейф обязан перечитать то же дерево */
  CHECK(ipc_send(sv[1], GET_TREE, a, strlen(a)));
  t = get_tree_watchdog(sv[0], true);
  CHECK(t != nullptr);
  if (t != nullptr) {
    CHECK(jint(t, "id") == 4);
    json_object_put(t);
  }

  /* дерево изменилось — снова разбираем */
  CHECK(ipc_send(sv[1], GET_TREE, b, strlen(b)));
  t = get_tree_watchdog(sv[0], false);
  CHECK(t != nullptr);
  if (t != nullptr) {
    CHECK(jint(t, "id") == 5);
    json_object_put(t);
  }

  /* сброс после лечения: те же байты обязаны перечитаться */
  wd_raw_forget();
  CHECK(ipc_send(sv[1], GET_TREE, b, strlen(b)));
  t = get_tree_watchdog(sv[0], false);
  CHECK(t != nullptr);
  if (t != nullptr) {
    CHECK(jint(t, "id") == 5);
    json_object_put(t);
  }

  /* другая длина — сравнение байт не должно зацепиться за старый хвост */
  const char *longer = "{\"id\":4000,\"layout\":\"splith\"}";
  CHECK(ipc_send(sv[1], GET_TREE, longer, strlen(longer)));
  t = get_tree_watchdog(sv[0], false);
  CHECK(t != nullptr);
  if (t != nullptr) {
    CHECK(jint(t, "id") == 4000);
    json_object_put(t);
  }

  /* битый ответ — одна повторная попытка, затем валидное дерево */
  wd_raw_forget();
  CHECK(ipc_send(sv[1], GET_TREE, "not-json", 8));
  CHECK(ipc_send(sv[1], GET_TREE, a, strlen(a)));
  t = get_tree_watchdog(sv[0], false);
  CHECK(t != nullptr);
  if (t != nullptr) {
    CHECK(jint(t, "id") == 4);
    json_object_put(t);
  }

  free(g_wd_raw);
  g_wd_raw = nullptr;
  g_wd_raw_len = 0;
  wd_raw_forget();
  close(sv[0]);
  close(sv[1]);
}

static void test_posix_io(void) {
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  struct iovec iov[2] = {
      {.iov_base = (void *)"abc", .iov_len = 3},
      {.iov_base = (void *)"def", .iov_len = 3},
  };
  CHECK(writev_all(sv[0], iov, 2));
  char out[8] = {0};
  CHECK(read_all(sv[1], out, 6));
  CHECK(memcmp(out, "abcdef", 6) == 0);

  /* EOF после закрытия пишущей стороны */
  CHECK(write_all(sv[0], "z", 1));
  close(sv[0]);
  sv[0] = -1;
  CHECK(read_all(sv[1], out, 1));
  CHECK(out[0] == 'z');
  CHECK(!read_all(sv[1], out, 1));

  /* нулевая длина — успех без syscall */
  CHECK(write_all(sv[1], "", 0));
  CHECK(read_all(sv[1], out, 0));

  close(sv[1]);
}

/* now_ms */

static void test_now_ms(void) {
  int64_t a = now_ms();
  int64_t b = now_ms();
  CHECK(a > 0);
  CHECK(b >= a);
}

/* exec_always делает killall -9 и сразу запускает новый экземпляр.
   Старый процесс может ещё держать flock — grab_lock обязан дождаться
   освобождения, иначе после reload демон не поднимется. */
static void test_grab_lock_retry(void) {
  char dir[] = "/tmp/sms-lock-test.XXXXXX";
  if (mkdtemp(dir) == nullptr) {
    CHECK(false);
    return;
  }
  char lock[512];
  int n = snprintf(lock, sizeof lock, "%s/sms.lock", dir);
  CHECK(n > 0 && (size_t)n < sizeof lock);

  const char *old = getenv("XDG_RUNTIME_DIR");
  char oldbuf[512] = {0};
  if (old != nullptr)
    snprintf(oldbuf, sizeof oldbuf, "%s", old);
  CHECK(setenv("XDG_RUNTIME_DIR", dir, 1) == 0);

  int pfd[2];
  CHECK(pipe(pfd) == 0);
  close_lock();
  pid_t pid = fork();
  if (pid == 0) {
    close(pfd[0]);
    int fd = open(lock, O_CREAT | O_RDWR, 0600);
    if (fd < 0 || flock(fd, LOCK_EX) != 0)
      _exit(1);
    (void)write(pfd[1], "x", 1);
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 200 * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
      ;
    _exit(0); /* закрытие fd снимает flock */
  }
  CHECK(pid > 0);
  close(pfd[1]);
  char c = 0;
  CHECK(read(pfd[0], &c, 1) == 1);
  close(pfd[0]);

  if (pid > 0) {
    int64_t t0 = now_ms();
    bool got = grab_lock();
    int64_t dt = now_ms() - t0;
    CHECK(got);
    CHECK(g_lock_fd >= 0);
    CHECK(dt >= 150); /* дождались, а не сдались сразу */
    close_lock();

    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }

  (void)unlink(lock);
  (void)rmdir(dir);
  if (oldbuf[0] != '\0')
    (void)setenv("XDG_RUNTIME_DIR", oldbuf, 1);
  else
    (void)unsetenv("XDG_RUNTIME_DIR");
}

/* слепая пачка спавна */

static void check_spawn_fast_case(const char *label, int n, int64_t partner,
                                  int64_t stack0, int64_t stack1,
                                  const char *want) {
  Snap e;
  memset(&e, 0, sizeof e);
  e.ws = 4;
  e.master = 10;
  e.partner = partner;
  e.flat = true;
  e.n = n;
  e.stack[0] = stack0;
  e.stack[1] = stack1;

  char buf[FAST_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  spawn_build_fast(&b, &e, 50, "1", "_m4", "_s4", "_p4", false);

  g_checks++;
  if (!b.ok || strcmp(b.buf, want) != 0) {
    g_failures++;
    fprintf(stderr,
            "FAIL spawn_build_fast[%s]\n  ожидалось: %s\n  получено:  %s\n",
            label, want, b.ok ? b.buf : "<переполнение>");
  }
}

static void test_spawn_build_fast(void) {
  reset_runtime();

  /* n == 0: после swap новичок — прямой сосед; плоский канон. */
  check_spawn_fast_case(
      "n=0", 0, -1, 0, 0,
      "[con_id=50 1 tiling] swap container with mark _m4; "
      "[con_id=50 1 tiling] mark --add _m4; "
      "[con_id=10 1] mark --add _s4; "
      "[con_id=50 1] resize set width 55 ppt");

  /* n == 1: 2 -> 3. Мастер метится _s до split, затем единственное
     окно стопки переезжает под него. */
  check_spawn_fast_case(
      "n=1", 1, 30, 20, 0,
      "[con_id=50 1 tiling] swap container with mark _m4; "
      "[con_id=50 1 tiling] mark --add _m4; "
      "[con_mark=_p4] unmark _p4; "
      "[con_id=10 1] mark --add _s4; "
      "[con_id=10 1] split vertical; "
      "[con_id=20 1] move container to mark _s4; "
      "[con_id=50 1 tiling] resize set width 55 ppt");

  /* n >= 2: прежний мастер уходит в стопку и становится её вершиной. */
  check_spawn_fast_case(
      "n=2", 2, 30, 20, 30,
      "[con_id=50 1 tiling] swap container with mark _m4; "
      "[con_id=50 1 tiling] mark --add _m4; "
      "[con_mark=_p4] unmark _p4; "
      "[con_id=10 1] move container to mark _s4; "
      "[con_id=10 1] swap container with mark _s4; "
      "[con_id=10 1] mark --add _s4");

  /* без памяти _p лишней команды unmark нет */
  check_spawn_fast_case(
      "n=2 без _p", 2, -1, 20, 30,
      "[con_id=50 1 tiling] swap container with mark _m4; "
      "[con_id=50 1 tiling] mark --add _m4; "
      "[con_id=10 1] move container to mark _s4; "
      "[con_id=10 1] swap container with mark _s4; "
      "[con_id=10 1] mark --add _s4");
}

/* DFS-порядок при drag и чистка чужих меток */

static void test_dfs_stack_anchor(void) {
  json_object *ws = json("{\"id\":4,\"type\":\"workspace\",\"nodes\":[]}");
  json_object *sc = json("{\"id\":8,\"type\":\"con\",\"nodes\":[]}");
  Tiled t = empty_tiled();

  /* right-of-master: moved лежит до стопки, прогон из одного слота. */
  t.n = 4;
  t.id[0] = 9;
  t.parent[0] = ws;
  t.id[1] = 7;
  t.parent[1] = ws;
  t.id[2] = 6;
  t.parent[2] = sc;
  t.id[3] = 5;
  t.parent[3] = sc;
  CHECK(dfs_stack_anchor(&t) == 1);

  /* right-of-stack: прогон стопки [6,5], moved после него. */
  t.id[1] = 6;
  t.parent[1] = sc;
  t.id[2] = 5;
  t.parent[2] = sc;
  t.id[3] = 7;
  t.parent[3] = ws;
  CHECK(dfs_stack_anchor(&t) == 2);

  /* канон: все окна стопки в одном контейнере — якорь последний. */
  t.parent[3] = sc;
  CHECK(dfs_stack_anchor(&t) == 3);

  /* n=2: единственное окно стопки — и якорь, и вершина. */
  t.n = 2;
  t.id[1] = 7;
  t.parent[1] = ws;
  CHECK(dfs_stack_anchor(&t) == 1);

  json_object_put(ws);
  json_object_put(sc);
}

static void test_move_event_is_drag(void) {
  Tiled t = empty_tiled();
  t.n = 1;
  t.id[0] = 7;
  t.rx[0] = 454;
  t.ry[0] = 25;
  t.rw[0] = 454;
  t.rh[0] = 695;

  Act act = ACT_NONE;
  CHECK(!move_event_is_drag(&t, 0, &act));

  act.ev_rect = true;
  act.ev_x = 704;
  act.ev_y = 25;
  act.ev_w = 576;
  act.ev_h = 215;
  CHECK(move_event_is_drag(&t, 0, &act)); /* бросок: rect старый */

  /* команда move: событие уже с новым rect (допуск 2 px). */
  act.ev_x = 454;
  act.ev_y = 25;
  act.ev_w = 454;
  act.ev_h = 695;
  CHECK(!move_event_is_drag(&t, 0, &act));
  act.ev_x = 452;
  CHECK(!move_event_is_drag(&t, 0, &act));
  act.ev_x = 451;
  CHECK(move_event_is_drag(&t, 0, &act));

  /* Кросс-выходной бросок: событие осталось в координатах источника,
     вне прямоугольника принимающего стола, но живой слот уже здесь.
     Это drag, а не команда: иначе новичок становился бы мастером. */
  t.ws_x = 1280;
  t.ws_y = 0;
  t.ws_w = 1280;
  t.ws_h = 720;
  act.ev_x = 100;
  act.ev_y = 100;
  act.ev_w = 454;
  act.ev_h = 695;
  CHECK(move_event_is_drag(&t, 0, &act));

  CHECK(!move_event_is_drag(&t, -1, &act));
}

static void test_retile_unmark_foreign(void) {
  reset_runtime();
  json_object *ws = json(
      "{\"id\":6,\"type\":\"workspace\",\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"floating\":\"auto_off\","
      "\"scratchpad_state\":\"none\",\"marks\":[\"_m4\",\"_s6\",\"_music\"],"
      "\"nodes\":[]}]}");

  char buf[512];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  retile_unmark_foreign(ws, 6, &b);

  CHECK(b.ok);
  CHECK(strstr(b.buf, "unmark _m4") != nullptr);
  CHECK(strstr(b.buf, "unmark _s6") == nullptr);
  CHECK(strstr(b.buf, "unmark _music") == nullptr);
  json_object_put(ws);
}

/* гонка fullscreen при спавне */

static void test_spawn_fs_race(void) {
  reset_runtime();

  /* Кандидат — только последний спавн в окне свежести. */
  spawn_note(70);
  spawn_note(71);
  CHECK(spawn_fs_candidate(71, 1000));
  CHECK(!spawn_fs_candidate(70, 1000));
  CHECK(!spawn_fs_candidate(72, 1000));
  CHECK(!spawn_fs_candidate(71, 0));

  /* Вход в fullscreen у прежнего спавна не взводит окно гонки: Sway
     может придержать событие, но исправлять нужно только новичка. */
  json_object *old_fs = json("{\"id\":70,\"fullscreen_mode\":1}");
  on_win_fullscreen(-1, old_fs, 70);
  json_object_put(old_fs);
  CHECK(g_fs_n == 1);
  CHECK(!spawn_fs_entry_recent(70, 1000));
  fs_del(70);

  /* Полный цикл: вход новичка запоминается, выход сразу после него
     возвращает fullscreen одним enable и больше не повторяется. */
  reset_runtime();
  spawn_note(80);
  json_object *fs_in = json("{\"id\":80,\"fullscreen_mode\":1}");
  on_win_fullscreen(-1, fs_in, 80);
  json_object_put(fs_in);
  CHECK(g_fs_n == 1);
  CHECK(spawn_fs_entry_recent(80, 1000));
  CHECK(!spawn_fs_restored(80));

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  CHECK(ipc_preload_ok(sv[1]));
  json_object *fs_out = json("{\"id\":80,\"fullscreen_mode\":0}");
  on_win_fullscreen(sv[0], fs_out, 80);
  json_object_put(fs_out);
  CHECK(g_fs_n == 0);
  CHECK(spawn_fs_restored(80));
  char *sent = ipc_read_cmd(sv[1]);
  CHECK(sent != nullptr);
  if (sent != nullptr) {
    CHECK_STR(sent, "[con_id=80] fullscreen enable");
    free(sent);
  }
  close(sv[0]);
  close(sv[1]);

  /* Кольцо недавних спавнов не растёт: самые старые вытесняются. */
  reset_runtime();
  for (int i = 0; i < RECENT_SPAWN_MAX + 2; i++)
    spawn_note(100 + i);
  CHECK(g_recent_spawn_n == RECENT_SPAWN_MAX);
  CHECK(recent_spawn_idx(100) < 0);
  CHECK(recent_spawn_idx(101) < 0);
  CHECK(spawn_fs_candidate(100 + RECENT_SPAWN_MAX + 1, 1000));
}

/* закрытие fullscreen */

static void test_close_fs_flushes_promote(void) {
  reset_runtime();

  /* Последнее fullscreen-окно плавающее: очередь отложенных спавнов
     обязана опустеть, хотя тайловый канон трогать не нужно. */
  fs_add(11);
  promote_add(22);
  json_object *con =
      json("{\"id\":11,\"type\":\"floating_con\",\"floating\":\"user_on\","
           "\"fullscreen_mode\":1}");
  on_win_close(-1, con, 11);
  json_object_put(con);
  CHECK(g_fs_n == 0);
  CHECK(!fs_has(11));
  CHECK(g_promote_n == 0);

  /* Пока остаётся другое fullscreen-окно, очередь не трогаем. */
  reset_runtime();
  fs_add(11);
  fs_add(33);
  promote_add(22);
  con = json("{\"id\":11,\"type\":\"floating_con\",\"floating\":\"user_on\","
             "\"fullscreen_mode\":1}");
  on_win_close(-1, con, 11);
  json_object_put(con);
  CHECK(g_fs_n == 1);
  CHECK(fs_has(33));
  CHECK(g_promote_n == 1);
}

/* переполнение пачки ретайла (B2) */

static void test_retile_batch_overflow(void) {
  reset_runtime();
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  CHECK(ipc_preload_ok(sv[1]));

  snap_store(4, "1", 1, 10, nullptr, 0);
  CHECK(snap_get(4) != nullptr);

  json_object *ws =
      json("{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"nodes\":[]}");
  Tiled t = empty_tiled();
  t.n = 1;
  t.id[0] = 10;
  t.master_id = 10;
  t.parent[0] = ws;

  char buf[48];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_MOVEF(&b, 20, "[con_id=20] move left");
  if (!b.ok) {
    /* размер ONE_MAX/формат команд поменялись — тест надо пересчитать */
    fprintf(stderr, "FAIL: первая команда не влезла в тестовый буфер\n");
    g_checks++;
    g_failures++;
  }
  BATCH_APPENDF(&b, "[con_id=10] mark --add _m4");
  CHECK(!b.ok);
  CHECK(b.off > 0);

  uint64_t before = g_struct_sent;
  bool ret = retile_finish(sv[0], 4, ws, &t, &t, &ACT_NONE, before, &b);
  CHECK(ret); /* true обязателен: reconcile повторит обход */

  char *sent = ipc_read_cmd(sv[1]);
  CHECK(sent != nullptr);
  if (sent != nullptr) {
    CHECK_STR(sent, "[con_id=20] move left");
    free(sent);
  }
  CHECK(snap_get(4) == nullptr); /* снимок недостоверен — выкинут */
  CHECK(echo_n == 0);            /* эхо всей пачки откатилось */
  CHECK(g_echo_batch_lo == g_echo_seq);

  json_object_put(ws);
  close(sv[0]);
  close(sv[1]);
}

/* сверка перед send: метка уже уплыла (B4) */

static void test_retile_presend_cancel(void) {
  reset_runtime();
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  snap_store(4, "1", 1, 10, nullptr, 0);
  CHECK(snap_get(4) != nullptr);

  json_object *ws =
      json("{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
           "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},"
           "\"nodes\":[{\"id\":10,\"type\":\"con\",\"app_id\":\"a\","
           "\"layout\":\"none\",\"rect\":{\"x\":0,\"y\":0,"
           "\"width\":1280,\"height\":720},\"marks\":[\"_m4\"],"
           "\"nodes\":[]}]}");
  Tiled t = empty_tiled();
  t.n = 1;
  t.id[0] = 10;
  t.master_id = 10;
  t.parent[0] = ws;

  /* Свежее дерево уже другое: второе окно появилось, пока пачка
     строилась. Адресация по _s теперь опасна — пачку слать нельзя. */
  const char *fresh =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"layout\":\"splith\",\"rect\":{\"x\":0,\"y\":0,"
      "\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":640,\"height\":720},"
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"x\":640,\"y\":0,\"width\":640,\"height\":720},"
      "\"nodes\":[]}]}";
  CHECK(ipc_send(sv[1], GET_TREE, fresh, strlen(fresh)));

  char buf[96];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  BATCH_MOVEF(&b, 20, "[con_id=20] move container to mark _s4");
  CHECK(b.ok);

  bool ret = retile_finish(sv[0], 4, ws, &t, &t, &ACT_NONE, 0, &b);
  CHECK(ret);
  CHECK(g_retile_retry);
  CHECK(!b.ok); /* пачка отменена, а не отправлена префиксом */

  uint32_t type = 0;
  size_t len = 0;
  uint8_t *req = ipc_recv(sv[1], &type, &len);
  CHECK(req != nullptr);
  CHECK(type == GET_TREE);
  free(req);

  struct pollfd pfd = {.fd = sv[1], .events = POLLIN, .revents = 0};
  CHECK(poll(&pfd, 1, 0) == 0); /* RUN_COMMAND с меткой не ушёл */

  CHECK(snap_get(4) == nullptr); /* снимок по старому дереву выкинут */
  CHECK(echo_n == 0);

  json_object_put(ws);
  close(sv[0]);
  close(sv[1]);
}

/* снимок не помнит снятый _p (B3) */

static void test_retile_partner_snapshot(void) {
  reset_runtime();
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  CHECK(ipc_preload_ok(sv[1]));

  /* Мастер в слоте 1, а метка _m — у второго окна: retile_ws назначит
     нового мастера и обязан снять _p со старого держателя. */
  json_object *ws = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":640,\"height\":720},"
      "\"marks\":[\"_p4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"x\":640,\"y\":0,\"width\":640,\"height\":720},"
      "\"marks\":[\"_m4\"],\"nodes\":[]}]}");

  CHECK(retile_ws(sv[0], ws, ws, &ACT_NONE));

  char *sent = ipc_read_cmd(sv[1]);
  CHECK(sent != nullptr);
  if (sent != nullptr) {
    CHECK(strstr(sent, "unmark _p4") != nullptr);
    free(sent);
  }

  Snap *s = snap_get(4);
  CHECK(s != nullptr);
  if (s != nullptr) {
    CHECK(s->master == 10);
    CHECK(s->partner == -1);
  }

  json_object_put(ws);
  close(sv[0]);
  close(sv[1]);
}

/* точный зум не шлёт лишний unmark (M2) */

static void test_exact_zoom_no_unmark(void) {
  reset_runtime();

  json_object *ws = json("{\"id\":4,\"type\":\"workspace\",\"name\":\"1\"}");
  json_object *sc = json("{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\"}");

  Tiled t = empty_tiled();
  t.n = 3;
  t.id[0] = 10;
  t.id[1] = 20;
  t.id[2] = 30;
  t.master_id = 10;
  t.stack_id = 30;
  t.partner_id = 20; /* moved сам держит _p — прежний unmark был лишним */
  t.parent[0] = ws;
  t.parent[1] = ws;
  t.parent[2] = sc;

  int64_t stack[] = {30, 20};
  snap_store(4, "1", 1, 10, stack, 2);

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_exact_zoom(4, ws, &t, 1, 20, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK(strstr(b.buf, "unmark") == nullptr);
  CHECK_STR(b.buf,
            "[con_id=20] swap container with mark _m4; "
            "[con_id=20] mark --add _m4; "
            "[con_id=10] mark --add _p4; "
            "[con_id=10] move container to mark _s4");
  /* Пачка уже сделала 20 мастером: t обязан это отражать, иначе
     retile_finish повесит pre-swap токен на 10 и потребует reconcile. */
  CHECK(t.id[0] == 20);
  CHECK(t.master_id == 20);

  json_object_put(ws);
  json_object_put(sc);
}

/* возврат мастера: соседний слот без swap */

static void test_retile_demote_return_noswap(void) {
  reset_runtime();

  /* Сырой move right после точного зума: Sway вставил мастера 7 ровно
     перед держателем _p (10). Swap соседей не нужен — move left 10
     оставляет 7 на том же месте. */
  json_object *adj = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"4\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"app_id\":\"3\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"5\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[\"_p4\"],\"nodes\":[]},"
      "{\"id\":8,\"type\":\"con\",\"app_id\":\"2\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"app_id\":\"1\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[],\"nodes\":[]}]}]}");
  Tiled t = empty_tiled();
  collect(adj, adj, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 5);
  CHECK(t.master_id == 7);
  CHECK(t.partner_id == 10);

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_demote_master(adj, &t, 1, 7, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK(strstr(b.buf, "swap container") == nullptr);
  CHECK_STR(b.buf,
            "[con_id=10] move left; "
            "[con_id=10] mark --add _m4; "
            "[con_id=10] unmark _p4; "
            "[con_id=10] resize set width 55 ppt");
  CHECK(t.id[0] == 10);
  CHECK(t.master_id == 10);
  json_object_put(adj);

  /* _p не соседний с мастером: swap по-прежнему нужен. */
  json_object *gap = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"4\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"app_id\":\"3\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":8,\"type\":\"con\",\"app_id\":\"2\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[],\"nodes\":[]},"
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"5\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[\"_p4\"],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"app_id\":\"1\",\"layout\":\"none\","
      "\"rect\":{\"width\":628,\"height\":170},\"marks\":[],\"nodes\":[]}]}]}");
  t = empty_tiled();
  collect(gap, gap, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 5);
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_demote_master(gap, &t, 1, 7, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK_STR(b.buf,
            "[con_id=7] swap container with con_id 10; "
            "[con_id=10] move left; "
            "[con_id=10] mark --add _m4; "
            "[con_id=10] unmark _p4; "
            "[con_id=10] resize set width 55 ppt");
  json_object_put(gap);
}

/* флип видит однослойную обёртку (n=2 move up) */

static void test_flip_tiles_on_ws(void) {
  /* Плоский канон: оба окна — прямые дети стола. */
  json_object *flat = json(
      "{\"id\":4,\"type\":\"workspace\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"s\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]}]}");
  Tiled t = empty_tiled();
  collect(flat, flat, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 2);
  CHECK(all_tiles_on_ws(flat, &t));
  CHECK(flip_tiles_on_ws(flat, &t));
  json_object_put(flat);

  /* Сырой move up на n=2: окно стопки в однослойной splith-обёртке. */
  json_object *wrapped = json(
      "{\"id\":4,\"type\":\"workspace\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"s\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]}]}]}");
  t = empty_tiled();
  collect(wrapped, wrapped, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 2);
  CHECK(!all_tiles_on_ws(wrapped, &t));
  CHECK(flip_tiles_on_ws(wrapped, &t));
  json_object_put(wrapped);

  /* Настоящая стопка (2+ ребёнка) — не флип, её чинит реструктуризация. */
  json_object *stack = json(
      "{\"id\":4,\"type\":\"workspace\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":8,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[],\"nodes\":[]}]}]}");
  t = empty_tiled();
  collect(stack, stack, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 3);
  CHECK(!flip_tiles_on_ws(stack, &t));
  json_object_put(stack);

  /* Обёртка не прямой ребёнок стола — флип не угадывает. */
  json_object *nested = json(
      "{\"id\":4,\"type\":\"workspace\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":9,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"s\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]}]}]}]}");
  t = empty_tiled();
  collect(nested, nested, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 2);
  CHECK(!flip_tiles_on_ws(nested, &t));
  json_object_put(nested);
}

/* флип: один move + swap вместо серии move */

static void test_flip_batch_minimal(void) {
  reset_runtime();

  /* n=4, сырой move up: Sway рассыпал стол в [M, низ..верх].
     move left вытаскивает верхнего, остальных Sway сам собирает в
     splitv; порядок стопки чинится одним swap. */
  json_object *up = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"d\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]}]}");
  Tiled t = empty_tiled();
  collect(up, up, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 4);
  CHECK(t.master_id == 9);
  int64_t pre[] = {7, 6, 5};
  snap_store(4, "1", 1, 9, pre, 3);

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  Act act = {.promote = 0, .moved = 9, .died_ws = 0, .died_win = 0};
  CHECK(retile_ws_flip(4, up, &t, &act, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK_STR(b.buf,
            "[con_id=7] move left; "
            "[con_id=5] swap container with con_id 6; "
            "[con_id=7] mark --add _m4; "
            "[con_id=9] mark --add _p4; "
            "[con_id=9] mark --add _s4; "
            "[con_id=7] resize set width 55 ppt");
  CHECK(strstr(b.buf, "move container to mark") == nullptr);
  CHECK(t.id[0] == 7);
  CHECK(t.master_id == 7);
  json_object_put(up);

  /* n=4, сырой move down: новый мастер уже первый, но порядок
     остальных в сыром дереве обратный — один swap. */
  json_object *down = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"d\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":9,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]}]}");
  t = empty_tiled();
  collect(down, down, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 4);
  snap_store(4, "1", 1, 9, pre, 3);

  batch_init(&b, buf, sizeof buf);
  CHECK(retile_ws_flip(4, down, &t, &act, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK_STR(b.buf,
            "[con_id=5] move left; "
            "[con_id=6] swap container with con_id 7; "
            "[con_id=5] mark --add _m4; "
            "[con_id=9] mark --add _p4; "
            "[con_id=7] mark --add _s4; "
            "[con_id=5] resize set width 55 ppt");
  CHECK(strstr(b.buf, "move container to mark") == nullptr);
  CHECK(t.id[0] == 5);
  CHECK(t.master_id == 5);
  json_object_put(down);

  /* n=2, сырой move up: окно стопки в однослойной обёртке.
     Один move left вытаскивает его, split none снимает обёртку. */
  json_object *n2up = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"s\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]}]}]}");
  t = empty_tiled();
  collect(n2up, n2up, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 2);
  int64_t one[] = {5};
  snap_store(4, "1", 1, 6, one, 1);

  batch_init(&b, buf, sizeof buf);
  act.moved = 6;
  CHECK(retile_ws_flip(4, n2up, &t, &act, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK_STR(b.buf,
            "[con_id=5] move left; "
            "[con_id=5] mark --add _m4; "
            "[con_id=6] mark --add _p4; "
            "[con_id=6] mark --add _s4; "
            "[con_id=6] split none; "
            "[con_id=5] resize set width 55 ppt");
  CHECK(t.id[0] == 5);
  CHECK(t.master_id == 5);
  json_object_put(n2up);

  /* n=2, сырой move down: обёртка вокруг нижнего окна. Результат
     тот же — move left + split none в одной пачке. */
  json_object *n2down = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"s\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_s4\"],\"nodes\":[]}]},"
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]}]}");
  t = empty_tiled();
  collect(n2down, n2down, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 2);
  snap_store(4, "1", 1, 6, one, 1);

  batch_init(&b, buf, sizeof buf);
  CHECK(retile_ws_flip(4, n2down, &t, &act, "_m4", "_s4", "_p4", &b));
  CHECK(b.ok);
  CHECK_STR(b.buf,
            "[con_id=5] move left; "
            "[con_id=5] mark --add _m4; "
            "[con_id=6] mark --add _p4; "
            "[con_id=6] mark --add _s4; "
            "[con_id=6] split none; "
            "[con_id=5] resize set width 55 ppt");
  CHECK(t.id[0] == 5);
  CHECK(t.master_id == 5);
  json_object_put(n2down);
}

/* прямой флип мастера */

static void test_direct_flip_plan(void) {
  reset_runtime();

  json_object *ws = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":576},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"nodes\":[]},"
      "{\"id\":8,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"nodes\":[]}]}]}");
  Tiled t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 4);
  CHECK(retile_canonical(ws, &t));

  DirectFlip up;
  CHECK(retile_direct_flip_plan(ws, &t, false, &up));
  CHECK(!up.down);
  CHECK(up.old_master == 9);
  CHECK(up.new_master == 5);
  CHECK(up.anchor == 9);

  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_direct_flip_batch(&b, &t, &up, "_m4", "_s4", "_p4"));
  CHECK_STR(b.buf,
            "[con_id=5] swap container with con_id 9; "
            "[con_id=5] mark --add _m4; "
            "[con_id=9] mark --add _p4; "
            "[con_id=9] mark --add _s4");

  Tiled after = t;
  retile_direct_flip_apply(&after, &up, ws);
  CHECK(after.id[0] == 5 && after.id[1] == 9 && after.id[2] == 6 &&
        after.id[3] == 8);
  CHECK(after.master_id == 5);
  CHECK(after.stack_id == 9);
  CHECK(after.partner_id == 9);
  CHECK(after.parent[0] == ws && after.parent[1] != ws);

  DirectFlip down;
  CHECK(retile_direct_flip_plan(ws, &t, true, &down));
  CHECK(down.down && down.old_master == 9 && down.new_master == 8 &&
        down.anchor == 5);
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_direct_flip_batch(&b, &t, &down, "_m4", "_s4", "_p4"));
  CHECK_STR(b.buf,
            "[con_id=8] swap container with con_id 9; "
            "[con_id=8] mark --add _m4; "
            "[con_id=9] mark --add _p4; "
            "[con_id=5] mark --add _s4");

  after = t;
  retile_direct_flip_apply(&after, &down, ws);
  CHECK(after.id[0] == 8 && after.id[1] == 5 && after.id[2] == 6 &&
        after.id[3] == 9);
  CHECK(after.master_id == 8 && after.stack_id == 5 && after.partner_id == 9);

  /* n=2 плоский канон: up/down — один и тот же swap соседей. */
  json_object *flat = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"s\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]}]}");
  Tiled t2 = empty_tiled();
  collect(flat, flat, "_m4", "_s4", "_p4", &t2);
  CHECK(retile_canonical(flat, &t2));
  DirectFlip n2up, n2down;
  CHECK(retile_direct_flip_plan(flat, &t2, false, &n2up));
  CHECK(retile_direct_flip_plan(flat, &t2, true, &n2down));
  CHECK(n2up.new_master == 5 && n2up.anchor == 6);
  CHECK(n2down.new_master == 5 && n2down.anchor == 6);
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_direct_flip_batch(&b, &t2, &n2up, "_m4", "_s4", "_p4"));
  CHECK_STR(b.buf,
            "[con_id=5] swap container with con_id 6; "
            "[con_id=5] mark --add _m4; "
            "[con_id=6] mark --add _p4; "
            "[con_id=6] mark --add _s4");

  /* Нарушенные пропорции — resize в той же пачке. */
  json_object *wide = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":900},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":300},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":300},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":300},\"nodes\":[]}]}]}");
  Tiled tw = empty_tiled();
  collect(wide, wide, "_m4", "_s4", "_p4", &tw);
  DirectFlip wp;
  CHECK(retile_direct_flip_plan(wide, &tw, false, &wp));
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_direct_flip_batch(&b, &tw, &wp, "_m4", "_s4", "_p4"));
  CHECK(strstr(b.buf, "[con_id=5] resize set width 55 ppt") != nullptr);
  json_object_put(wide);

  /* Неканонические случаи — только fallback. */
  json_object *flat_stack = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":5,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"nodes\":[]}]}");
  Tiled tf = empty_tiled();
  collect(flat_stack, flat_stack, "_m4", "_s4", "_p4", &tf);
  CHECK(!retile_canonical(flat_stack, &tf));
  CHECK(!retile_direct_flip_plan(flat_stack, &tf, false, &up));
  json_object_put(flat_stack);

  json_object *wrapped = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":6,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":576},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]}]}]}");
  Tiled tn = empty_tiled();
  collect(wrapped, wrapped, "_m4", "_s4", "_p4", &tn);
  CHECK(!retile_direct_flip_plan(wrapped, &tn, false, &up)); /* n=2 обёртка */
  json_object_put(wrapped);

  json_object *single = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":1280},\"marks\":[\"_m4\"],\"nodes\":[]}]}");
  Tiled t1 = empty_tiled();
  collect(single, single, "_m4", "_s4", "_p4", &t1);
  CHECK(!retile_direct_flip_plan(single, &t1, false, &up));
  json_object_put(single);

  /* Мастер не в слоте 0 (метка _m ушла в стопку) — fallback. */
  json_object *shifted = json(
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":576},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"nodes\":[]}]}]}");
  Tiled ts = empty_tiled();
  collect(shifted, shifted, "_m4", "_s4", "_p4", &ts);
  CHECK(!retile_direct_flip_plan(shifted, &ts, false, &up));
  json_object_put(shifted);

  json_object_put(ws);
  json_object_put(flat);
}

/* мастер на правый выход */

static json_object *make_root_with_ws(const char *ws_json, bool second_out) {
  char buf[4096];
  snprintf(buf, sizeof buf,
           "{\"type\":\"root\",\"nodes\":["
           "{\"id\":100,\"type\":\"output\",\"name\":\"HEADLESS-1\","
           "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},"
           "\"nodes\":[%s]}"
           "%s]}",
           ws_json,
           second_out
               ? ",{\"id\":101,\"type\":\"output\",\"name\":\"HEADLESS-2\","
                 "\"rect\":{\"x\":1280,\"y\":0,\"width\":1280,"
                 "\"height\":720},\"nodes\":[]}"
               : "");
  return json(buf);
}

static json_object *ws_of_root(json_object *root) {
  json_object *outs = jarr(root, "nodes");
  json_object *out = (outs != nullptr) ? json_object_array_get_idx(outs, 0)
                                       : nullptr;
  json_object *nodes = jarr(out, "nodes");
  return (nodes != nullptr) ? json_object_array_get_idx(nodes, 0) : nullptr;
}

static void test_master_right_plan(void) {
  const char *canon =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"output\":\"HEADLESS-1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"width\":576},\"nodes\":["
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"nodes\":[]}]}]}";

  json_object *root = make_root_with_ws(canon, true);
  json_object *ws = ws_of_root(root);
  Tiled t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(t.n == 3);
  /* Нативный Sway на каноне свапает мастера с вершиной стопки, даже
     когда справа есть выход: правый выход больше не приоритетнее. */
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_FLIP);
  CHECK(retile_master_right_plan(root, ws, &t, 5) == RETILE_RIGHT_NONE);
  CHECK(retile_master_right_plan(root, ws, &t, 7) == RETILE_RIGHT_NONE);
  CHECK(retile_master_right_plan(root, ws, &t, 0) == RETILE_RIGHT_NONE);
  json_object_put(root);

  /* Без выхода справа — прямой swap с вершиной стопки, как move up. */
  root = make_root_with_ws(canon, false);
  ws = ws_of_root(root);
  t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_FLIP);
  DirectFlip fp;
  CHECK(retile_direct_flip_plan(ws, &t, false, &fp));
  CHECK(fp.new_master == t.id[1]);
  json_object_put(root);

  /* Неканонический плоский стол — fallback. */
  const char *flat =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"output\":\"HEADLESS-1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":6,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"nodes\":[]}]}";
  root = make_root_with_ws(flat, true);
  ws = ws_of_root(root);
  t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_NONE);
  json_object_put(root);

  /* n=2 — плоский канон: независимо от выхода swap с окном стопки. */
  const char *n2 =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"output\":\"HEADLESS-1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":9,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"width\":704},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":5,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"width\":576},\"marks\":[\"_s4\"],\"nodes\":[]}]}";
  root = make_root_with_ws(n2, true);
  ws = ws_of_root(root);
  t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_FLIP);
  json_object_put(root);
  root = make_root_with_ws(n2, false);
  ws = ws_of_root(root);
  t = empty_tiled();
  collect(ws, ws, "_m4", "_s4", "_p4", &t);
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_FLIP);

  /* Память `_p` не отменяет план: приоритет возврата зума живёт в
     control_right, а устаревшая/непригодная метка не должна отдавать
     жест нативному move. Флип сам перевесит `_p` на прежнего мастера. */
  t.partner_id = 5;
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_FLIP);
  t.partner_id = 9;
  CHECK(retile_master_right_plan(root, ws, &t, 9) == RETILE_RIGHT_FLIP);
  json_object_put(root);
}

/* разбор биндов и перехват */

static void test_bind_plans(void) {
  BindPlan p;

  const char *cfg =
      "set $mod Mod4\n"
      "set $alt $mod+Shift\n"
      "bindsym $mod+Shift+Up move up\n"
      "bindsym $mod+Shift+Down move down # хвост\n"
      "bindsym --release --no-warn $alt+k move up\n"
      "bindcode 82 move up\n"
      "bindsym $mod+Shift+Right move right\n"
      "bindsym $mod+Shift+Left move left\n"
      "bindsym $mod+Shift+x exec foo\n"
      "mode \"resize\" {\n"
      "  bindsym $mod+Shift+Up move up\n"
      "}\n";
  bind_plan_parse(cfg, &p);
  CHECK(p.n == 6);
  CHECK_STR(p.item[0].keyword, "bindsym");
  CHECK_STR(p.item[0].key, "Mod4+Shift+Up");
  CHECK_STR(p.item[0].flags, "");
  CHECK(p.item[0].dir == BIND_UP);
  CHECK_STR(p.item[1].key, "Mod4+Shift+Down");
  CHECK(p.item[1].dir == BIND_DOWN);
  CHECK_STR(p.item[2].key, "Mod4+Shift+k");
  CHECK_STR(p.item[2].flags, "--release");
  CHECK(strcmp(p.item[3].keyword, "bindcode") == 0);
  CHECK_STR(p.item[3].key, "82");
  CHECK_STR(p.item[4].key, "Mod4+Shift+Right");
  CHECK(p.item[4].dir == BIND_RIGHT);
  CHECK_STR(p.item[5].key, "Mod4+Shift+Left");
  CHECK(p.item[5].dir == BIND_LEFT);

  /* last-wins: поздний обычный бинд отменяет перехват, поздний move —
     перекрывает ранний. move left перехватывается наравне с остальными. */
  bind_plan_parse("bindsym X move up\nbindsym X exec foo\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("bindsym X exec foo\nbindsym X move down\n", &p);
  CHECK(p.n == 1 && p.item[0].dir == BIND_DOWN);
  bind_plan_parse("bindsym X move up\nbindsym X move down\n", &p);
  CHECK(p.n == 1 && p.item[0].dir == BIND_DOWN);
  bind_plan_parse("bindsym X move up\nbindsym X move left\n", &p);
  CHECK(p.n == 1 && p.item[0].dir == BIND_LEFT);
  bind_plan_parse("bindsym X move right\nbindsym X move right\n", &p);
  CHECK(p.n == 1 && p.item[0].dir == BIND_RIGHT);

  /* Точная команда: хвост, список, лишние слова — не перехватываем. */
  bind_plan_parse("bindsym X move up, exec foo\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("bindsym X move up;\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("bindsym X move\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("bindsym X move up extra\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("bindsym X Move   Up\n", &p);
  CHECK(p.n == 1 && p.item[0].dir == BIND_UP);
  bind_plan_parse("bindsym X move up # comment\n", &p);
  CHECK(p.n == 1);

  /* Переменные: порядок set важен, неизвестная/небезопасная — отказ. */
  bind_plan_parse("bindsym $mod+X move up\nset $mod Mod4\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("set $mod Mod4\nbindsym $mod+X move up\n", &p);
  CHECK(p.n == 1);
  bind_plan_parse("bindsym $missing+X move up\n", &p);
  CHECK(p.n == 0);
  bind_plan_parse("set $bad Mod4 X\nbindsym $bad move up\n", &p);
  CHECK(p.n == 0);

  /* Блоки bar/mode не трогаем; строка после закрытия — снова top-level. */
  bind_plan_parse("bar {\n bindsym X move up\n}\nbindsym Y move down\n", &p);
  CHECK(p.n == 1);
  CHECK_STR(p.item[0].key, "Y");
  CHECK(p.item[0].dir == BIND_DOWN);

  /* Сборка runtime-команды. */
  BindEntry e;
  memset(&e, 0, sizeof e);
  snprintf(e.keyword, sizeof e.keyword, "%s", "bindsym");
  snprintf(e.flags, sizeof e.flags, "%s", "--release");
  snprintf(e.key, sizeof e.key, "%s", "Mod4+Shift+Up");
  e.dir = BIND_UP;
  char cmd[512];
  CHECK(bind_build_apply_cmd(&e, "/run/sms.sock", "/usr/bin/sms", cmd,
                             sizeof cmd));
  CHECK_STR(cmd,
            "bindsym --release Mod4+Shift+Up exec --no-startup-id "
            "SMS_SOCKET=/run/sms.sock /usr/bin/sms move up");
  CHECK(bind_build_restore_cmd(&e, cmd, sizeof cmd));
  CHECK_STR(cmd, "bindsym --release Mod4+Shift+Up move up");

  e.dir = BIND_RIGHT;
  CHECK(bind_build_apply_cmd(&e, "/run/sms.sock", "/usr/bin/sms", cmd,
                             sizeof cmd));
  CHECK_STR(cmd,
            "bindsym --release Mod4+Shift+Up exec --no-startup-id "
            "SMS_SOCKET=/run/sms.sock /usr/bin/sms move right");
  CHECK(bind_build_restore_cmd(&e, cmd, sizeof cmd));
  CHECK_STR(cmd, "bindsym --release Mod4+Shift+Up move right");

  e.dir = BIND_LEFT;
  CHECK(bind_build_apply_cmd(&e, "/run/sms.sock", "/usr/bin/sms", cmd,
                             sizeof cmd));
  CHECK_STR(cmd,
            "bindsym --release Mod4+Shift+Up exec --no-startup-id "
            "SMS_SOCKET=/run/sms.sock /usr/bin/sms move left");
  CHECK(bind_build_restore_cmd(&e, cmd, sizeof cmd));
  CHECK_STR(cmd, "bindsym --release Mod4+Shift+Up move left");

  CHECK(!bind_path_safe("/run/with space.sock"));
  CHECK(!bind_path_safe("relative.sock"));
  CHECK(!bind_path_safe("/run/$(id).sock"));
  CHECK(bind_path_safe("/run/sms.sock"));
  CHECK(bind_key_safe("Mod4+Shift+Cyrillic_o"));
  CHECK(!bind_key_safe("Mod4+Shift Up"));
}

/* разбор move-запроса control-сокета */

static void test_control_parse_move(void) {
  CHECK(control_parse_move("move up") == CONTROL_MOVE_UP);
  CHECK(control_parse_move("move down") == CONTROL_MOVE_DOWN);
  CHECK(control_parse_move("move right") == CONTROL_MOVE_RIGHT);
  CHECK(control_parse_move("move left") == CONTROL_MOVE_LEFT);
  CHECK(control_parse_move("move LEFT") == CONTROL_MOVE_LEFT);
  CHECK(control_parse_move("move left\n") == CONTROL_MOVE_LEFT);
  CHECK(control_parse_move("move   left  \n") == CONTROL_MOVE_LEFT);
  CHECK(control_parse_move("move left extra") == CONTROL_MOVE_NONE);
  CHECK(control_parse_move("move left;") == CONTROL_MOVE_NONE);
  CHECK(control_parse_move("move") == CONTROL_MOVE_NONE);
  CHECK(control_parse_move("") == CONTROL_MOVE_NONE);
  CHECK(control_parse_move("left") == CONTROL_MOVE_NONE);
}

/* разбор меток демона */

static void test_ps_rule_guard(void) {
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  PsRule *r = ps_claim(4);
  CHECK(r != nullptr);
  if (r == nullptr)
    return;
  snprintf(r->name, sizeof r->name, "1");
  r->installed = true;
  r->holder = 50;

  char rule[GUARD_MAX * 3 + 320];
  CHECK(ps_rule_cmd(rule, sizeof rule, r, "workspace=\"^1$\""));
  /* Внешняя строка — одинарные кавычки: внутри лежат workspace="…". */
  CHECK(strstr(rule, "tiling] 'mark --add") != nullptr);
  CHECK(rule[strlen(rule) - 1] == '\'');
  /* swap и resize перепроверяют стол: окно могло уехать между
     сбором критериев и исполнением правила. */
  CHECK(strstr(rule, " workspace=\"^1$\" tiling] swap container with mark") !=
        nullptr);
  CHECK(strstr(rule, " workspace=\"^1$\" tiling] resize set width") != nullptr);
  /* unmark без гварда: временная метка снимается всегда. */
  char unmark[160];
  snprintf(unmark, sizeof unmark, "[con_mark=%s] unmark %s", r->temp, r->temp);
  CHECK(strstr(rule, unmark) != nullptr);

  /* Имя с пробелами: внешние одинарные кавычки держат вложенные
     двойные, правило собирается. */
  snprintf(r->name, sizeof r->name, "lab renamed workspace");
  CHECK(ps_rule_cmd(rule, sizeof rule, r,
                    "workspace=\"^lab\\ renamed\\ workspace$\""));
  CHECK(strstr(rule, "workspace=\"^lab\\ renamed\\ workspace$\"") != nullptr);

  /* Имя с кавычкой или бэкслэшем ломает внешнюю строку — pre-swap
     отключается, остаётся обычный ретайл. */
  snprintf(r->name, sizeof r->name, "bad'name");
  CHECK(!ps_rule_cmd(rule, sizeof rule, r, "workspace=\"^bad'name$\""));
  snprintf(r->name, sizeof r->name, "bad\\name");
  CHECK(!ps_rule_cmd(rule, sizeof rule, r, "workspace=\"^bad\\\\name$\""));
  snprintf(r->name, sizeof r->name, "bad\"name");
  CHECK(!ps_rule_cmd(rule, sizeof rule, r, "workspace=\"^bad\\\"name$\""));

  /* Даже если токен уже на этом окне, хвостовая метка добавляется:
     batch_send сначала снимает токен, потом пачка возвращает его. */
  char buf[512];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  CHECK(ps_append_master_token(&b, 4, 50, "workspace=\"^1$\""));
  CHECK(strstr(buf, r->token) != nullptr);
  CHECK(b.ok);

  /* Метка не влезает — пачка остаётся целой, структурные команды не
     отменяются. Старый запас в 160 байт пропускал такую попытку и
     ронял b->ok, хотя команде с длинным гвардом нужно больше. */
  char tight[512];
  CmdBatch tb;
  batch_init(&tb, tight, sizeof tight);
  BATCH_APPENDF(&tb, "[con_id=20] move left");
  CHECK(tb.ok);
  size_t filler = tb.off;
  char long_guard[GUARD_MAX];
  memset(long_guard, 'a', 200);
  long_guard[200] = '\0';
  tb.cap = tb.off + 200; /* старая проверка считала, что места хватает */
  CHECK(!ps_append_master_token(&tb, 4, 50, long_guard));
  CHECK(tb.ok);
  CHECK(tb.off == filler);
  CHECK_STR(tight, "[con_id=20] move left");

  /* Ровно впритык (без запаса на разделитель и NUL) — отказ без порчи
     пачки. */
  char want[ONE_MAX];
  int need = snprintf(want, sizeof want,
                      "[con_id=50 workspace=\"^1$\" tiling] mark --add %s",
                      r->token);
  CHECK(need > 0);
  CmdBatch eb;
  char exact[ONE_MAX];
  batch_init(&eb, exact, sizeof exact);
  eb.cap = (size_t)need + 3;
  CHECK(!ps_append_master_token(&eb, 4, 50, "workspace=\"^1$\""));
  CHECK(eb.ok);
  CHECK(eb.off == 0);

  /* С запасом в один байт — влезает и ставится. */
  CmdBatch fb;
  char fit[ONE_MAX];
  batch_init(&fb, fit, sizeof fit);
  fb.cap = (size_t)need + 4;
  CHECK(ps_append_master_token(&fb, 4, 50, "workspace=\"^1$\""));
  CHECK(fb.ok);
  CHECK(strstr(fit, r->token) != nullptr);

  memset(g_ps, 0, sizeof g_ps);
}

/* Снятие всех токенов перед fullscreen: даже если holder уже сброшен,
   метка могла остаться после частично выполненной пачки. */
static void test_ps_clear_all(void) {
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  PsRule *a = ps_claim(4);
  PsRule *b = ps_claim(7);
  PsRule *c = ps_claim(9);
  CHECK(a != nullptr && b != nullptr && c != nullptr);
  if (a == nullptr || b == nullptr || c == nullptr)
    return;
  snprintf(a->name, sizeof a->name, "1");
  snprintf(b->name, sizeof b->name, "2");
  snprintf(c->name, sizeof c->name, "3");
  a->installed = true;
  b->installed = true;
  c->installed = true;
  a->holder = 50;
  a->token_live = true;
  /* Пачка частично выполнилась: holder забыт, но метка могла остаться. */
  b->holder = 0;
  b->token_live = true;
  /* c — чистый слот: unmark ему не нужен. */

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_preload_ok(sv[1]));

  ps_clear_all(sv[0]);
  CHECK(a->holder == 0 && b->holder == 0 && c->holder == 0);
  CHECK(!a->token_live && !b->token_live && !c->token_live);

  char *ca = ipc_read_cmd(sv[1]);
  CHECK(ca != nullptr);
  if (ca != nullptr) {
    CHECK(strstr(ca, a->token) != nullptr);
    free(ca);
  }
  /* Вторая команда должна быть, хотя holder у b уже 0. */
  struct pollfd pfd = {.fd = sv[1], .events = POLLIN, .revents = 0};
  CHECK(poll(&pfd, 1, 0) == 1);
  if (pfd.revents & POLLIN) {
    char *cb = ipc_read_cmd(sv[1]);
    CHECK(cb != nullptr);
    if (cb != nullptr) {
      CHECK(strstr(cb, b->token) != nullptr);
      free(cb);
    }
  }
  /* Чистый c не должен получить третью команду. */
  pfd.revents = 0;
  CHECK(poll(&pfd, 1, 0) == 0);

  close(sv[0]);
  close(sv[1]);
  memset(g_ps, 0, sizeof g_ps);
}

/* Разбор _ps/_psn — ровно наши форматы: без пробелов, знаков, 0x,
   верхнего регистра и ведущих нулей. */
static void test_parse_ps_mark_strict(void) {
  int64_t ws = 0;
  uint32_t nonce = 0;
  bool temp = false;
  CHECK(parse_ps_mark("_ps4_0000abcd_1", &ws, &nonce, &temp));
  CHECK(ws == 4 && nonce == 0xabcd && !temp);
  CHECK(parse_ps_mark("_psn12_1a2b3c4d_7", &ws, &nonce, &temp));
  CHECK(ws == 12 && nonce == 0x1a2b3c4d && temp);

  CHECK(!parse_ps_mark("_ps4_+1_1", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_ 1_1", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_0x10_1", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_0000ABCD_1", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_0_1", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_1_+2", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_1_ 2", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_1_02", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_1_0", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps04_1_1", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_ps4_1_1x", nullptr, nullptr, nullptr));
  CHECK(!parse_ps_mark("_psomething", nullptr, nullptr, nullptr));
}

/* Пустой unmark не должен повторяться на каждом ретайле: token_live
   взводится, когда метка могла остаться, и гасится после одной попытки. */
static void test_ps_unmark_token_live(void) {
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  PsRule *r = ps_claim(4);
  CHECK(r != nullptr);
  if (r == nullptr)
    return;
  snprintf(r->name, sizeof r->name, "1");
  r->installed = true;

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  struct pollfd pfd = {.fd = sv[1], .events = POLLIN, .revents = 0};
  ps_unmark_token(sv[0], 4);
  CHECK(poll(&pfd, 1, 0) == 0); /* чисто — команды нет */

  r->token_live = true;
  CHECK(ipc_preload_ok(sv[1]));
  ps_unmark_token(sv[0], 4);
  CHECK(!r->token_live && r->holder == 0);
  char *cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr);
  if (cmd != nullptr) {
    CHECK(strstr(cmd, r->token) != nullptr);
    free(cmd);
  }
  pfd.revents = 0;
  ps_unmark_token(sv[0], 4);
  CHECK(poll(&pfd, 1, 0) == 0); /* повторный вызов молчит */

  /* holder без token_live — тоже повод снять (метка от прошлой пачки). */
  r->holder = 50;
  CHECK(ipc_preload_ok(sv[1]));
  ps_unmark_token(sv[0], 4);
  CHECK(r->holder == 0);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr);
  free(cmd);

  close(sv[0]);
  close(sv[1]);
  memset(g_ps, 0, sizeof g_ps);
}

/* Sway пересоздаёт пустой стол с новым id: слот и токен переиспользуются
   по имени, иначе после 32 пересозданий pre-swap молча выключается. */
static void test_ps_claim_name_reuse(void) {
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  /* Имя, которое нельзя вставить в правило, не занимает слот. */
  CHECK(ps_claim_ws(sv[0], 42, "bad'name") == nullptr);
  CHECK(ps_find(42) == nullptr);

  /* Пересоздание при свободной таблице: слот и правило переиспользуются
     по имени, дубликат for_window не ставится. */
  CHECK(ipc_preload_ok(sv[1]));
  PsRule *a = ps_claim_ws(sv[0], 3000, "reborn");
  CHECK(a != nullptr);
  if (a == nullptr)
    return;
  char *inst = ipc_read_cmd(sv[1]);
  CHECK(inst != nullptr);
  if (inst != nullptr) {
    CHECK(strstr(inst, "for_window") != nullptr);
    free(inst);
  }
  PsRule *b = ps_claim_ws(sv[0], 3001, "reborn");
  CHECK(b == a);
  CHECK(b != nullptr && b->ws == 3001);
  CHECK(b != nullptr && b->installed);
  struct pollfd p0 = {.fd = sv[1], .events = POLLIN, .revents = 0};
  CHECK(poll(&p0, 1, 0) == 0); /* новых правил не ставили */
  memset(g_ps, 0, sizeof g_ps);

  bool filled = true;
  for (int i = 0; i < PS_RULES_MAX; i++)
    filled = (ps_claim(1000 + i) != nullptr) && filled;
  CHECK(filled);
  PsRule *old = ps_find(1000);
  CHECK(old != nullptr);
  if (old == nullptr)
    return;
  snprintf(old->name, sizeof old->name, "3");
  old->installed = true;
  char tok[64];
  snprintf(tok, sizeof tok, "%s", old->token);

  PsRule *r = ps_claim_ws(sv[0], 2000, "3");
  CHECK(r == old);
  CHECK(r != nullptr && r->ws == 2000);
  if (r != nullptr)
    CHECK_STR(r->token, tok);
  CHECK(r != nullptr && r->installed);
  struct pollfd pfd = {.fd = sv[1], .events = POLLIN, .revents = 0};
  CHECK(poll(&pfd, 1, 0) == 0); /* новых правил не ставили */

  /* Новое имя при полной таблице — отказ (с одноразовым warning). */
  CHECK(ps_claim_ws(sv[0], 2001, "brand-new") == nullptr);

  close(sv[0]);
  close(sv[1]);
  memset(g_ps, 0, sizeof g_ps);
}

static void test_parse_daemon_mark(void) {
  struct {
    const char *text;
    bool want;
    char kind;
    int64_t ws;
  } cases[] = {
      {"_m4", true, 'm', 4},
      {"_s17", true, 's', 17},
      {"_p123", true, 'p', 123},
      {"_m9223372036854775807", true, 'm', INT64_MAX},
      {"_m0", false, 0, 0},
      {"_m00", false, 0, 0},
      {"_m007", false, 0, 0},
      {"_m-1", false, 0, 0},
      {"_m9223372036854775808", false, 0, 0},
      {"_m1_note", false, 0, 0},
      {"_music", false, 0, 0},
      {"_x4", false, 0, 0},
      {"m4", false, 0, 0},
      {"_", false, 0, 0},
      {"", false, 0, 0},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    char kind = 0;
    int64_t ws = 0;
    bool got = parse_daemon_mark(cases[i].text, &kind, &ws);
    g_checks++;
    if (got != cases[i].want ||
        (got && (kind != cases[i].kind || ws != cases[i].ws))) {
      g_failures++;
      fprintf(stderr,
              "FAIL parse_daemon_mark(%s): got=%d kind=%c ws=%" PRId64 "\n",
              cases[i].text, (int)got, kind, ws);
    }
  }
  /* nullptr-вход и nullptr-выходы допустимы */
  CHECK(!parse_daemon_mark(nullptr, nullptr, nullptr));
  CHECK(parse_daemon_mark("_m5", nullptr, nullptr));
}

/* граничные и отказные пути */

#include "test_guards.inc"

/* main */

int main(void) {
  test_ws_guard();
  test_ws_focus_cmd();
  test_json_helpers();
  test_is_tiled();
  test_collect();
  test_proportions();
  test_master_out_of_slot();
  test_structure_drift();
  test_watchdog_defer();
  test_watchdog_moved_out();
  test_stack_wrapper_heal();
  test_retile_cross_output_drag_left();
  test_dead_master_ws();
  test_snapshots();
  test_snap_matches_preswapped();
  test_close_fast();
  test_echo();
  test_cmd_builders();
  test_spawn_build_fast();
  test_dfs_stack_anchor();
  test_move_event_is_drag();
  test_retile_unmark_foreign();
  test_spawn_fs_race();
  test_close_fs_flushes_promote();
  test_retile_batch_overflow();
  test_retile_presend_cancel();
  test_retile_partner_snapshot();
  test_exact_zoom_no_unmark();
  test_retile_demote_return_noswap();
  test_flip_tiles_on_ws();
  test_flip_batch_minimal();
  test_direct_flip_plan();
  test_master_right_plan();
  test_bind_plans();
  test_control_parse_move();
  test_parse_daemon_mark();
  test_ps_rule_guard();
  test_ps_clear_all();
  test_parse_ps_mark_strict();
  test_ps_unmark_token_live();
  test_ps_claim_name_reuse();
  test_parse_json_exact();
  test_output_right_of();
  test_is_marked_daemon();
  test_find_focused();
  test_handle_ws_event();
  test_ipc();
  test_watchdog_cache();
  test_posix_io();
  test_now_ms();
  test_grab_lock_retry();
  test_state_queues();
  test_event_verdicts();
  test_spawn_verdicts();
  test_ps_boot_sync();
  test_retile_small();
  test_bind_edges();
  test_control_paths();
  test_control_moves();
  test_control_failure();
  test_socket_config();
  test_ipc_resync();

  printf("unit: %d проверок, %d провалов\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
