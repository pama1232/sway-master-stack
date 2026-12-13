/* test_guards.inc — граничные и отказные пути.
 *
 * Включается из test_main.c после основных тестов: здесь проверяются
 * не happy-path сценарии, а защитные ветки — битые IPC-кадры, очередь
 * fullscreen/спавна, жизненный цикл pre-swap-токенов, отказные пути
 * control-сокета и разбора биндов. Тесты держат поведение, на которое
 * опираются редкие гонки, чтобы рефакторинг не выключил защиту молча. */

static char *env_save(const char *name) {
  const char *v = getenv(name);
  return v != nullptr ? strdup(v) : nullptr;
}

static void env_restore(const char *name, char *saved) {
  if (saved != nullptr) {
    (void)setenv(name, saved, 1);
    free(saved);
  } else {
    (void)unsetenv(name);
  }
}

/* На парной стороне socketpair не осталось невычитанных команд. */
static bool peer_has_no_data(int fd) {
  int fl = fcntl(fd, F_GETFL);
  if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0)
    return false;
  char c = 0;
  ssize_t n = read(fd, &c, 1);
  bool empty = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
  (void)fcntl(fd, F_SETFL, fl);
  return empty;
}

/* Прочитать кадр заданного типа (запрос GET_CONFIG/SUBSCRIBE тоже
   приходит на парную сторону — его надо вычитывать, как это делает Sway). */
static char *ipc_read_frame(int fd, uint32_t want) {
  uint32_t type = 0;
  size_t len = 0;
  uint8_t *buf = ipc_recv(fd, &type, &len);
  if (buf == nullptr || type != want) {
    free(buf);
    return nullptr;
  }
  return (char *)buf;
}

static void add_test_ws(json_object *nodes, int64_t id, const char *name) {
  json_object *ws = json_object_new_object();
  json_object_object_add(ws, "id", json_object_new_int64(id));
  json_object_object_add(ws, "type", json_object_new_string("workspace"));
  json_object_object_add(ws, "name", json_object_new_string(name));
  json_object_array_add(nodes, ws);
}

/* IPC: обрыв кадра и ресинхронизация */

static void test_ipc_resync(void) {
  int sv[2] = {-1, -1};
  uint32_t type = 0;
  size_t len = 0;

  /* Короткий заголовок: read_all упирается в EOF. */
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  CHECK(write_all(sv[0], "i3-i", 4));
  close(sv[0]);
  sv[0] = -1;
  CHECK(ipc_recv(sv[1], &type, &len) == nullptr);
  close(sv[1]);

  /* Заголовок обещает 8 байт, пришло 3: кадр отбрасывается. */
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  {
    uint32_t n = 8, t = GET_TREE;
    uint8_t h[14] = {'i', '3', '-', 'i', 'p', 'c'};
    memcpy(h + 6, &n, 4);
    memcpy(h + 10, &t, 4);
    CHECK(write_all(sv[0], h, sizeof h));
    CHECK(write_all(sv[0], "abc", 3));
  }
  close(sv[0]);
  sv[0] = -1;
  CHECK(ipc_recv(sv[1], &type, &len) == nullptr);
  close(sv[1]);

  /* Oversize-кадр дренируется целиком: следующий кадр читается, а не
     принимается за хвост предыдущего. Таймауты не дают регрессии
     подвесить весь прогон. */
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  struct timeval rcv_to = {.tv_sec = 5};
  CHECK(setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &rcv_to, sizeof rcv_to) ==
        0);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid < 0) {
    close(sv[0]);
    close(sv[1]);
    return;
  }
  if (pid == 0) {
    close(sv[0]);
    signal(SIGPIPE, SIG_IGN);
    struct timeval snd_to = {.tv_sec = 5};
    (void)setsockopt(sv[1], SOL_SOCKET, SO_SNDTIMEO, &snd_to,
                     sizeof snd_to);
    uint32_t huge = IPC_MAX_LEN + 1, t = GET_TREE;
    uint8_t h[14] = {'i', '3', '-', 'i', 'p', 'c'};
    memcpy(h + 6, &huge, 4);
    memcpy(h + 10, &t, 4);
    static const uint8_t filler[65536];
    bool ok = write_all(sv[1], h, sizeof h);
    uint32_t left = huge;
    while (ok && left > 0) {
      size_t chunk = left < sizeof filler ? left : sizeof filler;
      ok = write_all(sv[1], filler, chunk);
      left -= (uint32_t)chunk;
    }
    if (ok)
      ok = ipc_send(sv[1], RUN_COMMAND, "ok", 2);
    close(sv[1]);
    _exit(ok ? 0 : 1);
  }
  close(sv[1]);
  sv[1] = -1;
  CHECK(ipc_recv(sv[0], &type, &len) == nullptr);
  uint8_t *buf = ipc_recv(sv[0], &type, &len);
  CHECK(buf != nullptr);
  CHECK(type == RUN_COMMAND && len == 2);
  if (buf != nullptr) {
    CHECK(memcmp(buf, "ok", 2) == 0);
    free(buf);
  }
  close(sv[0]);
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  /* Дренаж обрывается на коротком payload — nullptr, без зависания. */
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  {
    uint32_t huge = IPC_MAX_LEN + 1, t = GET_TREE;
    uint8_t h[14] = {'i', '3', '-', 'i', 'p', 'c'};
    memcpy(h + 6, &huge, 4);
    memcpy(h + 10, &t, 4);
    CHECK(write_all(sv[0], h, sizeof h));
    CHECK(write_all(sv[0], "short", 5));
  }
  close(sv[0]);
  sv[0] = -1;
  CHECK(ipc_recv(sv[1], &type, &len) == nullptr);
  close(sv[1]);
}

/* Очереди fullscreen/promote и LRU-снимки */

static void test_state_queues(void) {
  reset_runtime();

  /* FS-набор: дубли не плодятся, лишние сверх FS_MAX отбрасываются,
     удаление не теряет соседей. */
  g_fs_n = 0;
  CHECK(!fs_any());
  fs_add(0);
  fs_add(-5);
  CHECK(!fs_any());
  fs_add(10);
  fs_add(10);
  CHECK(fs_any() && fs_has(10) && g_fs_n == 1);
  for (int i = 0; i < FS_MAX - 1; i++)
    fs_add(100 + i);
  CHECK(g_fs_n == FS_MAX);
  fs_add(999);
  CHECK(g_fs_n == FS_MAX && !fs_has(999));
  fs_del(999);
  CHECK(g_fs_n == FS_MAX);
  fs_del(10);
  CHECK(!fs_has(10) && g_fs_n == FS_MAX - 1);
  g_fs_n = 0;

  /* Очередь промоушена: невалидные/дубли игнорируются, переполнение
     вытесняет самый старый, удаление сохраняет порядок. */
  g_promote_n = 0;
  promote_add(0);
  promote_add(-2);
  CHECK(g_promote_n == 0);
  promote_add(10);
  promote_add(10);
  promote_add(20);
  promote_add(30);
  CHECK(g_promote_n == 3);
  promote_del(99);
  CHECK(g_promote_n == 3);
  promote_del(20);
  CHECK(g_promote_n == 2 && g_promote[0] == 10 && g_promote[1] == 30);
  for (int i = 0; i < PROMOTE_MAX; i++)
    promote_add(1000 + i);
  CHECK(g_promote_n == PROMOTE_MAX);
  CHECK(g_promote[0] == 1000 && g_promote[PROMOTE_MAX - 1] == 1015);
  promote_add(1016);
  CHECK(g_promote_n == PROMOTE_MAX);
  CHECK(g_promote[0] == 1001 && g_promote[PROMOTE_MAX - 1] == 1016);
  /* Дубль в полной очереди не вытесняет соседа. */
  promote_add(1016);
  CHECK(g_promote[0] == 1001 && g_promote[PROMOTE_MAX - 1] == 1016);
  g_promote_n = 0;

  /* snap_peek не двигает LRU, snap_get двигает. */
  reset_snapshots();
  int64_t stack[] = {20};
  snap_store(4, "1", 1, 10, stack, 1);
  const Snap *p = snap_peek(4);
  CHECK(p != nullptr && p->master == 10);
  uint64_t tick = (p != nullptr) ? p->tick : 0;
  CHECK(snap_peek(4) == p);
  CHECK(p != nullptr && p->tick == tick);
  CHECK(snap_peek(0) == nullptr && snap_peek(-1) == nullptr);
  CHECK(snap_peek(5) == nullptr);
  CHECK(snap_get(4) == p);
  CHECK(p != nullptr && p->tick > tick);

  /* Владение pre-swap-токеном и состояние держателя. */
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  PsRule *r = ps_claim(4);
  CHECK(r != nullptr);
  if (r != nullptr) {
    snprintf(r->token, sizeof r->token, "%s", "tok4");
    r->installed = true;
    CHECK(ps_owns_token(4, "tok4"));
    CHECK(!ps_owns_token(4, nullptr));
    CHECK(!ps_owns_token(4, "other"));
    CHECK(!ps_owns_token(5, "tok4"));
    CHECK(!ps_owns_token(0, "tok4"));
    CHECK(ps_find(-1) == nullptr && ps_find(0) == nullptr);
    CHECK(ps_find_name(nullptr) == nullptr);
    CHECK(ps_find_name("") == nullptr);
    snprintf(r->name, sizeof r->name, "%s", "1");
    CHECK(ps_find_name("1") == r);
    CHECK(ps_find_name("2") == nullptr);

    ps_set_holder(4, 50);
    CHECK(r->holder == 50 && r->token_live);
    ps_set_holder(4, -1);
    CHECK(r->holder == 0 && r->token_live);
    ps_forget_holder(4);
    CHECK(r->holder == 0 && r->token_live);
    r->token_live = false;
    ps_forget_holder(4);
    CHECK(r->token_live); /* метка могла остаться — unmark нужен */
    ps_forget_holder(99); /* чужой стол — no-op */
    CHECK(r->token_live);
  }
  memset(g_ps, 0, sizeof g_ps);

  /* Чужая метка демона в поддереве — признак переноса через выход. */
  json_object *n = json(
      "{\"id\":10,\"marks\":[\"_m4\"],\"nodes\":["
      "{\"id\":11,\"marks\":[\"_s4\"],\"nodes\":[]}]}");
  CHECK(!has_foreign_daemon_mark(n, 4));
  json_object_put(n);
  n = json(
      "{\"id\":10,\"marks\":[\"_m4\"],\"nodes\":["
      "{\"id\":11,\"marks\":[\"_p5\"],\"nodes\":[]}]}");
  CHECK(has_foreign_daemon_mark(n, 4));
  json_object_put(n);
  n = json("{\"id\":10,\"marks\":[\"_p5\"],\"nodes\":[]}");
  CHECK(has_foreign_daemon_mark(n, 4));
  json_object_put(n);
  n = json("{\"id\":10,\"marks\":[\"user\"],\"nodes\":[]}");
  CHECK(!has_foreign_daemon_mark(n, 4));
  json_object_put(n);
  n = json("{\"id\":10}");
  CHECK(!has_foreign_daemon_mark(n, 4));
  json_object_put(n);
}

/* pre-swap: загрузка и сверка с деревом */

static void test_ps_boot_sync(void) {
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  /* Старт: снять _ps/_psn прошлых запусков, не трогая _m и юзерские
     метки. Оба unmark уходят до установки правил. */
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  json_object *tree = json(
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"marks\":["
      "\"_ps4_00000001_1\",\"_psn7_deadbeef_2\",\"_m4\",\"user\"],"
      "\"nodes\":[]},"
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"nodes\":[]}]}");
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_preload_ok(sv[1]));
  ps_boot(sv[0], tree);
  char *cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "unmark") != nullptr &&
        strstr(cmd, "_ps4_00000001_1") != nullptr);
  free(cmd);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "unmark") != nullptr &&
        strstr(cmd, "_psn7_deadbeef_2") != nullptr);
  free(cmd);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "for_window") != nullptr &&
        strstr(cmd, "workspace=\"^1$\"") != nullptr);
  free(cmd);
  CHECK(peer_has_no_data(sv[1]));
  json_object_put(tree);

  /* Сверка: правила ставятся только для безопасных имён; кривое и
     слишком длинное имя не занимают слот и не шлют команду. */
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  json_object *root = json_object_new_object();
  json_object_object_add(root, "type", json_object_new_string("root"));
  json_object *nodes = json_object_new_array();
  json_object_object_add(root, "nodes", nodes);
  add_test_ws(nodes, 4, "1");
  add_test_ws(nodes, 7, "bad'name");
  char longname[WSNAME_MAX + 1];
  memset(longname, 'a', WSNAME_MAX);
  longname[WSNAME_MAX] = '\0';
  add_test_ws(nodes, 9, longname);
  add_test_ws(nodes, 11, "dev");

  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_preload_ok(sv[1]));
  ps_sync_tree(sv[0], root, false);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "for_window") != nullptr &&
        strstr(cmd, "workspace=\"^1$\"") != nullptr);
  free(cmd);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "for_window") != nullptr &&
        strstr(cmd, "workspace=\"^dev$\"") != nullptr);
  free(cmd);
  CHECK(peer_has_no_data(sv[1]));
  CHECK(ps_find(7) == nullptr && ps_find(9) == nullptr);
  int installed = 0;
  for (int i = 0; i < PS_RULES_MAX; i++)
    if (g_ps[i].ws > 0 && g_ps[i].installed)
      installed++;
  CHECK(installed == 2);

  /* force_install: после reload правила снова ставятся, хотя слоты
     уже помечены installed. */
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_preload_ok(sv[1]));
  ps_sync_tree(sv[0], root, true);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "for_window") != nullptr);
  free(cmd);
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "for_window") != nullptr);
  free(cmd);
  CHECK(peer_has_no_data(sv[1]));
  json_object_put(root);

  /* Невалидные аргументы — no-op без обращений к сокету. */
  ps_sync_tree(-1, nullptr, false);
  ps_sync_tree(sv[0], nullptr, false);
  ps_sync_walk(sv[0], nullptr);
  ps_boot_unmark(sv[0], nullptr);
  CHECK(peer_has_no_data(sv[1]));

  memset(g_ps, 0, sizeof g_ps);
  close(sv[0]);
  close(sv[1]);
}

/* Вердикты событий окна */

static void pend_clear(void) {
  for (int i = 0; i < g_pend_n; i++)
    json_object_put(g_pend[i]);
  g_pend_n = 0;
}

static void test_event_verdicts(void) {
  CHECK(event_verdict(nullptr, 5) == -1);
  json_object *ev = json("{\"change\":\"new\",\"container\":{\"id\":5}}");
  CHECK(event_verdict(ev, 0) == -1);
  CHECK(event_verdict(ev, 6) == -1);
  CHECK(event_verdict(ev, 5) == -1);
  json_object_put(ev);

  ev = json("{\"change\":\"new\"}");
  CHECK(event_verdict(ev, 5) == -1);
  json_object_put(ev);
  ev = json("{\"change\":\"new\",\"container\":{\"id\":5,"
            "\"fullscreen_mode\":1,\"floating\":\"user_on\"}}");
  CHECK(event_verdict(ev, 5) == SV_FULLSCREEN);
  json_object_put(ev);

  ev = json("{\"change\":\"floating\",\"container\":{\"id\":5,"
            "\"floating\":\"user_on\"}}");
  CHECK(event_verdict(ev, 5) == SV_FLOAT);
  json_object_put(ev);
  ev = json("{\"change\":\"floating\",\"container\":{\"id\":5,"
            "\"type\":\"floating_con\"}}");
  CHECK(event_verdict(ev, 5) == SV_FLOAT);
  json_object_put(ev);
  ev = json("{\"change\":\"floating\",\"container\":{\"id\":5,"
            "\"floating\":\"no\"}}");
  CHECK(event_verdict(ev, 5) == -1);
  json_object_put(ev);

  ev = json("{\"change\":\"close\",\"container\":{\"id\":5}}");
  CHECK(event_verdict(ev, 5) == SV_DEAD);
  json_object_put(ev);
  ev = json("{\"change\":\"focus\",\"container\":{\"id\":5}}");
  CHECK(event_verdict(ev, 5) == SV_TILED);
  json_object_put(ev);
  ev = json("{\"change\":\"move\",\"container\":{\"id\":5}}");
  CHECK(event_verdict(ev, 5) == -1);
  json_object_put(ev);

  /* Очередь подглядывания: события не-окон игнорируются, fullscreen
     побеждает любой более ранний вердикт. */
  pend_clear();
  pend_push(EV_WINDOW, nullptr);
  CHECK(g_pend_n == 0);
  ev = json("{\"change\":\"close\",\"container\":{\"id\":5}}");
  pend_push(EV_WORKSPACE, ev);
  CHECK(pend_verdict(5) == -1);
  ev = json("{\"change\":\"close\",\"container\":{\"id\":5}}");
  pend_push(EV_WINDOW, ev);
  CHECK(pend_verdict(5) == SV_DEAD);
  ev = json("{\"change\":\"focus\",\"container\":{\"id\":5}}");
  pend_push(EV_WINDOW, ev);
  CHECK(pend_verdict(5) == SV_DEAD); /* первый вердикт не перезаписан */
  ev = json("{\"change\":\"focus\",\"container\":{\"id\":5,"
            "\"fullscreen_mode\":2}}");
  pend_push(EV_WINDOW, ev);
  CHECK(pend_verdict(5) == SV_FULLSCREEN);
  CHECK(pend_verdict(6) == -1);
  pend_clear();
}

/* spawn_verdict — точка, где событие new/focus встречается с очередью
   уже прочитанных событий: вердикт из очереди не должен теряться,
   полноэкранный побеждает, а переполнение очереди не растёт. */
static void test_spawn_verdicts(void) {
  CHECK(spawn_verdict(-1, 0) == SV_UNKNOWN);
  CHECK(spawn_verdict(-1, -1) == SV_UNKNOWN);

  pend_clear();
  pend_push(EV_WINDOW,
            json("{\"change\":\"close\",\"container\":{\"id\":5}}"));
  CHECK(spawn_verdict(-1, 5) == SV_DEAD);
  pend_push(EV_WINDOW,
            json("{\"change\":\"focus\",\"container\":{\"id\":6,"
                 "\"fullscreen_mode\":1}}"));
  pend_push(EV_WINDOW,
            json("{\"change\":\"close\",\"container\":{\"id\":6}}"));
  CHECK(spawn_verdict(-1, 6) == SV_FULLSCREEN);
  pend_clear();

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;
  const char *dead = "{\"change\":\"close\",\"container\":{\"id\":7}}";
  CHECK(ipc_send(sv[1], EV_WINDOW, dead, strlen(dead)));
  CHECK(spawn_verdict(sv[0], 7) == SV_DEAD);
  CHECK(g_pend_n == 1 && pend_verdict(7) == SV_DEAD);
  pend_clear();

  const char *fs =
      "{\"change\":\"focus\",\"container\":{\"id\":8,\"fullscreen_mode\":1}}";
  CHECK(ipc_send(sv[1], EV_WINDOW, fs, strlen(fs)));
  CHECK(spawn_verdict(sv[0], 8) == SV_FULLSCREEN);
  CHECK(pend_verdict(8) == SV_FULLSCREEN);
  pend_clear();

  CHECK(spawn_verdict(sv[0], 9) == SV_UNKNOWN); /* пустой сокет */

  /* Переполнение: новое событие отбрасывается, очередь не растёт. */
  for (int i = 0; i < PEND_MAX; i++)
    pend_push(EV_WORKSPACE, json("{\"change\":\"focus\"}"));
  CHECK(g_pend_n == PEND_MAX);
  pend_push(EV_WINDOW,
            json("{\"change\":\"close\",\"container\":{\"id\":10}}"));
  CHECK(g_pend_n == PEND_MAX && pend_verdict(10) == -1);
  pend_clear();
  close(sv[0]);
  close(sv[1]);
}

/* control-сокет: пути и отказные ветки */

static void test_control_paths(void) {
  char *sms_old = env_save("SMS_SOCKET");
  char *xdg_old = env_save("XDG_RUNTIME_DIR");
  char dir[] = "/tmp/sms-ctl-XXXXXX";
  CHECK(mkdtemp(dir) != nullptr);

  struct sockaddr_un sa;
  CHECK(control_fill_addr(&sa, "/tmp/x.sock"));
  CHECK(sa.sun_family == AF_UNIX);
  CHECK_STR(sa.sun_path, "/tmp/x.sock");
  char maxp[sizeof sa.sun_path + 1];
  memset(maxp, 'a', sizeof sa.sun_path);
  maxp[sizeof sa.sun_path] = '\0';
  CHECK(!control_fill_addr(&sa, maxp));
  maxp[sizeof sa.sun_path - 1] = '\0';
  CHECK(control_fill_addr(&sa, maxp));
  CHECK(strlen(sa.sun_path) == sizeof sa.sun_path - 1);

  setenv("SMS_SOCKET", "/tmp/x.sock", 1);
  char ep[64];
  CHECK(control_endpoint(ep, sizeof ep));
  CHECK_STR(ep, "/tmp/x.sock");
  char tiny[8];
  CHECK(!control_endpoint(tiny, sizeof tiny));
  unsetenv("SMS_SOCKET");
  setenv("XDG_RUNTIME_DIR", "/tmp/run", 1);
  CHECK(control_endpoint(ep, sizeof ep));
  CHECK_STR(ep, "/tmp/run/sway-mstack.sock");
  unsetenv("XDG_RUNTIME_DIR");
  CHECK(control_endpoint(ep, sizeof ep));
  CHECK(strncmp(ep, "/tmp/sway-mstack-", 17) == 0);

  char path[256];
  snprintf(path, sizeof path, "%s/missing.sock", dir);
  CHECK(control_prepare_path(path));
  snprintf(path, sizeof path, "%s/regular", dir);
  int fd = open(path, O_CREAT | O_WRONLY, 0600);
  CHECK(fd >= 0);
  if (fd >= 0)
    close(fd);
  CHECK(!control_prepare_path(path)); /* не сокет — не трогаем */
  CHECK(access(path, F_OK) == 0);
  unlink(path);

  /* Мёртвый сокет снимается, живой — нет. */
  snprintf(path, sizeof path, "%s/stale.sock", dir);
  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(s >= 0);
  if (s >= 0) {
    CHECK(control_fill_addr(&sa, path));
    CHECK(bind(s, (struct sockaddr *)&sa, sizeof sa) == 0);
    close(s);
  }
  CHECK(access(path, F_OK) == 0);
  CHECK(control_prepare_path(path));
  CHECK(access(path, F_OK) != 0);

  snprintf(path, sizeof path, "%s/live.sock", dir);
  s = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(s >= 0);
  if (s >= 0) {
    CHECK(control_fill_addr(&sa, path));
    CHECK(bind(s, (struct sockaddr *)&sa, sizeof sa) == 0);
    CHECK(listen(s, 4) == 0);
    CHECK(!control_prepare_path(path));
    CHECK(access(path, F_OK) == 0);
    close(s);
    unlink(path);
  }

  /* listen: относительный и слишком длинный путь отвергаются, валидный
     создаёт сокет 0600 и control_close его убирает. */
  setenv("SMS_SOCKET", "relative.sock", 1);
  CHECK(!control_listen());
  CHECK(!control_ready());
  char longp[sizeof sa.sun_path + 16];
  memset(longp, 'a', sizeof longp - 1);
  longp[0] = '/';
  longp[sizeof longp - 1] = '\0';
  setenv("SMS_SOCKET", longp, 1);
  CHECK(!control_listen());
  snprintf(path, sizeof path, "%s/listen.sock", dir);
  setenv("SMS_SOCKET", path, 1);
  CHECK(control_listen());
  CHECK(control_ready());
  struct stat st;
  CHECK(stat(path, &st) == 0);
  CHECK(S_ISSOCK(st.st_mode));
  CHECK((st.st_mode & 0777) == 0600);
  control_close();
  CHECK(!control_ready());
  CHECK(access(path, F_OK) != 0);
  control_close(); /* повторно — no-op */

  /* control_focus: тайлы собираются из GET_TREE, плавающее окно и
     fullscreen не годятся для прямого шага. */
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  ControlFocus f;
  if (sv[0] >= 0) {
    const char *oktree =
        "{\"type\":\"root\",\"nodes\":["
        "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
        "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
        "{\"id\":5,\"type\":\"con\",\"focused\":true,\"fullscreen_mode\":0,"
        "\"nodes\":[]}]}]}";
    CHECK(ipc_send(sv[1], GET_TREE, oktree, strlen(oktree)));
    CHECK(control_focus(sv[0], &f));
    CHECK(f.ws_id == 4 && f.con_id == 5);
    CHECK(f.tree != nullptr);
    control_focus_free(&f);
    CHECK(f.tree == nullptr);

    const char *floattree =
        "{\"type\":\"root\",\"nodes\":["
        "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
        "\"nodes\":[],\"floating_nodes\":["
        "{\"id\":7,\"type\":\"floating_con\",\"focused\":true,\"nodes\":[]}]}"
        "]}";
    CHECK(ipc_send(sv[1], GET_TREE, floattree, strlen(floattree)));
    CHECK(!control_focus(sv[0], &f));
    CHECK(f.tree != nullptr);
    control_focus_free(&f);

    const char *fstree =
        "{\"type\":\"root\",\"nodes\":["
        "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"focused\":true,"
        "\"nodes\":[{\"id\":5,\"type\":\"con\",\"focused\":true,"
        "\"fullscreen_mode\":1,\"nodes\":[]}]}]}";
    CHECK(ipc_send(sv[1], GET_TREE, fstree, strlen(fstree)));
    CHECK(!control_focus(sv[0], &f));
    CHECK(f.tree != nullptr);
    control_focus_free(&f);

    close(sv[0]);
    close(sv[1]);
  }
  CHECK(!control_focus(-1, &f));
  CHECK(f.tree == nullptr);

  control_close();
  env_restore("SMS_SOCKET", sms_old);
  env_restore("XDG_RUNTIME_DIR", xdg_old);
  (void)rmdir(dir);
}

/* Прямые move-жесты через control-сокет */

static void expect_cmd(int fd, const char *want) {
  char *req = ipc_read_frame(fd, GET_TREE);
  CHECK(req != nullptr);
  free(req);
  char *got = ipc_read_cmd(fd);
  CHECK(got != nullptr);
  if (got != nullptr) {
    CHECK_STR(got, want);
    free(got);
  }
  CHECK(peer_has_no_data(fd));
}

static void expect_no_cmd(int fd) {
  char *req = ipc_read_frame(fd, GET_TREE);
  CHECK(req != nullptr);
  free(req);
  CHECK(peer_has_no_data(fd));
}

static void test_control_moves(void) {
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  /* Канон n=3: мастер 10, стопка 20/30, _p на 30. */
  static const char tree_master[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":0,\"y\":0,\"width\":704,"
      "\"height\":720},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":360},"
      "\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":360,\"width\":576,\"height\":360},"
      "\"marks\":[\"_p4\"],\"nodes\":[]}]}]}";

  /* Тот же стол с фокусом на вершине (20); памяти _p нет. */
  static const char tree_top[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"output\":\"HEADLESS-1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":704,\"height\":720},"
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"a\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":704,\"y\":0,\"width\":576,"
      "\"height\":360},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":360,\"width\":576,\"height\":360},"
      "\"marks\":[],\"nodes\":[]}]}]}";

  /* Фокус на дне стопки (30), _p на нём же. */
  static const char tree_bottom[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":704,\"height\":720},"
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":360},"
      "\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":704,\"y\":360,\"width\":576,"
      "\"height\":360},\"marks\":[\"_p4\"],\"nodes\":[]}]}]}";

  /* n=2: мастер 10 и одно окно стопки 20. */
  static const char tree_pair[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"output\":\"HEADLESS-1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":704,\"height\":720},"
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"a\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":704,\"y\":0,\"width\":576,"
      "\"height\":720},\"marks\":[\"_s4\"],\"nodes\":[]}]}";

  /* n=4: фокус на 20, ниже ещё 30 и 40 — внутренний сдвиг стопки. */
  static const char tree_inner[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"layout\":\"none\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":704,\"height\":720},"
      "\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"a\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":704,\"y\":0,\"width\":576,"
      "\"height\":180},\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":180,\"width\":576,\"height\":180},"
      "\"marks\":[],\"nodes\":[]},"
      "{\"id\":40,\"type\":\"con\",\"app_id\":\"c\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":360,\"width\":576,\"height\":180},"
      "\"marks\":[],\"nodes\":[]}]}]}";

  /* n=1: прямых шагов нет, жест должен уйти в нативный move. */
  static const char tree_one[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":0,\"y\":0,\"width\":1280,"
      "\"height\":720},\"marks\":[\"_m4\"],\"nodes\":[]}]}";

  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;

  /* move up на мастере: swap с вершиной, _p на прежнего мастера. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_master, strlen(tree_master)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_direct_move(sv[0], false));
  expect_cmd(sv[1],
             "[con_id=20] swap container with con_id 10; "
             "[con_id=20] mark --add _m4; "
             "[con_id=10] mark --add _p4; "
             "[con_id=10] mark --add _s4");
  Snap *sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 20 && sn->partner == 10 && sn->n == 2 &&
          sn->stack[0] == 10 && sn->stack[1] == 30);

  /* move down на мастере: swap с дном, _s остаётся на вершине. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_master, strlen(tree_master)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_direct_move(sv[0], true));
  expect_cmd(sv[1],
             "[con_id=30] swap container with con_id 10; "
             "[con_id=30] mark --add _m4; "
             "[con_id=10] mark --add _p4; "
             "[con_id=20] mark --add _s4");
  sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 30 && sn->partner == 10 && sn->n == 2 &&
          sn->stack[0] == 20 && sn->stack[1] == 10);

  /* move up на вершине стопки: край меняется с мастером одним swap. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_top, strlen(tree_top)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_direct_move(sv[0], false));
  expect_cmd(sv[1],
             "[con_id=20] swap container with con_id 10; "
             "[con_id=20] mark --add _m4; "
             "[con_id=20] unmark _p4; "
             "[con_id=10] mark --add _s4");
  sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 20 && sn->partner == -1 && sn->n == 2 &&
          sn->stack[0] == 10 && sn->stack[1] == 30);

  /* move down на дне стопки: _p снимается, партнёр забыт. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_bottom, strlen(tree_bottom)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_direct_move(sv[0], true));
  expect_cmd(sv[1],
             "[con_id=30] swap container with con_id 10; "
             "[con_id=30] mark --add _m4; "
             "[con_id=30] unmark _p4; "
             "[con_id=20] mark --add _s4");
  sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 30 && sn->partner == -1 && sn->n == 2 &&
          sn->stack[0] == 20 && sn->stack[1] == 10);

  /* move down внутри стопки: swap с соседом, _s переезжает на 30. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_inner, strlen(tree_inner)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_direct_move(sv[0], true));
  expect_cmd(sv[1],
             "[con_id=20] swap container with con_id 30; "
             "[con_id=30] mark --add _s4");
  sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 10 && sn->partner == -1 && sn->n == 3 &&
          sn->stack[0] == 30 && sn->stack[1] == 20 && sn->stack[2] == 40);

  /* move right на мастере с пригодной _p: возврат зума к 30. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_master, strlen(tree_master)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_right(sv[0]));
  expect_cmd(sv[1],
             "[con_id=10] swap container with con_id 30; "
             "[con_id=30] mark --add _m4; "
             "[con_id=30] unmark _p4");
  sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 30 && sn->partner == -1 && sn->n == 2 &&
          sn->stack[0] == 20 && sn->stack[1] == 10);

  /* move left с вершины стопки: прямой зум swap'ом, _p на старый мастер. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_top, strlen(tree_top)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(control_left(sv[0]));
  expect_cmd(sv[1],
             "[con_id=20] swap container with con_id 10; "
             "[con_id=20] mark --add _m4; "
             "[con_id=10] mark --add _p4; "
             "[con_id=10] mark --add _s4");
  sn = snap_get(4);
  CHECK(sn != nullptr);
  if (sn != nullptr)
    CHECK(sn->master == 20 && sn->partner == 10 && sn->n == 2 &&
          sn->stack[0] == 10 && sn->stack[1] == 30);

  /* move right с вершины стопки при правом выходе: один переброс на
     соседний выход, _s переезжает на следующее окно стопки. */
  char root_top[2048];
  int root_len = snprintf(
      root_top, sizeof root_top,
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":1,\"type\":\"output\",\"name\":\"HEADLESS-1\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},"
      "\"nodes\":[%s]},"
      "{\"id\":2,\"type\":\"output\",\"name\":\"HEADLESS-2\","
      "\"rect\":{\"x\":1280,\"y\":0,\"width\":1280,\"height\":720},"
      "\"nodes\":[]}]}",
      tree_top);
  CHECK(root_len > 0 && (size_t)root_len < sizeof root_top);
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, root_top, strlen(root_top)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_send(sv[1], GET_TREE, root_top, strlen(root_top)));
  CHECK(control_right(sv[0]));
  char *frame = ipc_read_frame(sv[1], GET_TREE);
  CHECK(frame != nullptr);
  free(frame);
  char *out_cmd = ipc_read_cmd(sv[1]);
  CHECK(out_cmd != nullptr);
  if (out_cmd != nullptr) {
    CHECK_STR(out_cmd,
              "[con_id=20] move container to output right; "
              "[con_id=20] unmark _s4; "
              "[con_id=20] unmark _p4; "
              "[con_id=30] mark --add _s4; "
              "[con_id=20] focus");
    free(out_cmd);
  }
  frame = ipc_read_frame(sv[1], GET_TREE);
  CHECK(frame != nullptr);
  free(frame);
  CHECK(peer_has_no_data(sv[1]));

  /* n=2: после переброса на выходе не остаётся второго окна стопки,
     поэтому _s снимается, но никому не перевешивается. */
  char root_pair[2048];
  root_len = snprintf(
      root_pair, sizeof root_pair,
      "{\"type\":\"root\",\"nodes\":["
      "{\"id\":1,\"type\":\"output\",\"name\":\"HEADLESS-1\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},"
      "\"nodes\":[%s]},"
      "{\"id\":2,\"type\":\"output\",\"name\":\"HEADLESS-2\","
      "\"rect\":{\"x\":1280,\"y\":0,\"width\":1280,\"height\":720},"
      "\"nodes\":[]}]}",
      tree_pair);
  CHECK(root_len > 0 && (size_t)root_len < sizeof root_pair);
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, root_pair, strlen(root_pair)));
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(ipc_send(sv[1], GET_TREE, root_pair, strlen(root_pair)));
  CHECK(control_right(sv[0]));
  frame = ipc_read_frame(sv[1], GET_TREE);
  CHECK(frame != nullptr);
  free(frame);
  out_cmd = ipc_read_cmd(sv[1]);
  CHECK(out_cmd != nullptr);
  if (out_cmd != nullptr) {
    CHECK_STR(out_cmd,
              "[con_id=20] move container to output right; "
              "[con_id=20] unmark _s4; "
              "[con_id=20] unmark _p4; "
              "[con_id=20] focus");
    free(out_cmd);
  }
  frame = ipc_read_frame(sv[1], GET_TREE);
  CHECK(frame != nullptr);
  free(frame);
  CHECK(peer_has_no_data(sv[1]));

  /* n=1: все прямые пути отказываются, команды не уходят. */
  reset_runtime();
  CHECK(ipc_send(sv[1], GET_TREE, tree_one, strlen(tree_one)));
  CHECK(!control_left(sv[0]));
  expect_no_cmd(sv[1]);
  CHECK(ipc_send(sv[1], GET_TREE, tree_one, strlen(tree_one)));
  CHECK(!control_right(sv[0]));
  expect_no_cmd(sv[1]);
  CHECK(ipc_send(sv[1], GET_TREE, tree_one, strlen(tree_one)));
  CHECK(!control_direct_move(sv[0], false));
  expect_no_cmd(sv[1]);

  /* Успешная пачка с pre-swap-токеном: держатель переезжает на мастера. */
  reset_runtime();
  PsRule *r = ps_claim(4);
  CHECK(r != nullptr);
  if (r != nullptr) {
    snprintf(r->name, sizeof r->name, "%s", "1");
    r->installed = true;
    CHECK(ipc_send(sv[1], GET_TREE, tree_master, strlen(tree_master)));
    CHECK(ipc_preload_ok(sv[1]));
    CHECK(control_direct_move(sv[0], false));
    char want[512];
    snprintf(want, sizeof want,
             "[con_id=20] swap container with con_id 10; "
             "[con_id=20] mark --add _m4; "
             "[con_id=10] mark --add _p4; "
             "[con_id=10] mark --add _s4; "
             "[con_id=20 workspace=\"^1$\" tiling] mark --add %s",
             r->token);
    expect_cmd(sv[1], want);
    CHECK(r->holder == 20 && r->token_live);
  }

  close(sv[0]);
  close(sv[1]);
  memset(g_ps, 0, sizeof g_ps);
}

/* Отказ Sway: снимок и держатель токена не должны пережить пачку. */

static void test_control_failure(void) {
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  static const char tree[] =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\",\"layout\":\"splith\","
      "\"rect\":{\"x\":0,\"y\":0,\"width\":1280,\"height\":720},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"app_id\":\"m\",\"focused\":true,"
      "\"layout\":\"none\",\"rect\":{\"x\":0,\"y\":0,\"width\":704,"
      "\"height\":720},\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":11,\"type\":\"con\",\"layout\":\"splitv\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":720},\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"app_id\":\"a\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":0,\"width\":576,\"height\":360},"
      "\"marks\":[\"_s4\"],\"nodes\":[]},"
      "{\"id\":30,\"type\":\"con\",\"app_id\":\"b\",\"layout\":\"none\","
      "\"rect\":{\"x\":704,\"y\":360,\"width\":576,\"height\":360},"
      "\"marks\":[],\"nodes\":[]}]}]}";

  reset_runtime();
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;
  PsRule *r = ps_claim(4);
  CHECK(r != nullptr);
  if (r == nullptr) {
    close(sv[0]);
    close(sv[1]);
    return;
  }
  snprintf(r->name, sizeof r->name, "%s", "1");
  r->installed = true;
  int64_t stack[] = {20, 30};
  snap_store(4, "1", 1, 10, stack, 2);
  CHECK(snap_peek(4) != nullptr);

  CHECK(ipc_send(sv[1], GET_TREE, tree, strlen(tree)));
  const char fail[] = "[{\"success\": false}]";
  CHECK(ipc_send(sv[1], RUN_COMMAND, fail, strlen(fail)));
  CHECK(!control_direct_move(sv[0], false));
  char *req = ipc_read_frame(sv[1], GET_TREE);
  CHECK(req != nullptr);
  free(req);
  char *cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr);
  if (cmd != nullptr) {
    CHECK(strstr(cmd, r->token) != nullptr);
    free(cmd);
  }
  CHECK(snap_peek(4) == nullptr);
  CHECK(r->holder == 0 && r->token_live);

  close(sv[0]);
  close(sv[1]);
  memset(g_ps, 0, sizeof g_ps);
}

/* Бинды: границы разбора и применения */

static void test_bind_edges(void) {
  BindPlan p;
  BindDir dir;
  char out[64];

  CHECK(bind_move_dir("move up", &dir) && dir == BIND_UP);
  CHECK(bind_move_dir(" move   LEFT ", &dir) && dir == BIND_LEFT);
  CHECK(bind_move_dir("move 'right'", &dir) && dir == BIND_RIGHT);
  CHECK(!bind_move_dir("move down extra", &dir));
  CHECK(!bind_move_dir("move", &dir));
  CHECK(!bind_move_dir("jump up", &dir));
  CHECK(!bind_move_dir("move sideways", &dir));

  BindVar vars[BIND_VARS];
  memset(vars, 0, sizeof vars);
  int nv = 0;
  bind_var_put(vars, &nv, "a", 1, "x");
  bind_var_put(vars, &nv, "b", 1, "$a");
  CHECK(nv == 2);
  CHECK(bind_expand_key("$b", vars, nv, out, sizeof out));
  CHECK_STR(out, "x");
  CHECK(bind_expand_key("pre-$a-post", vars, nv, out, sizeof out));
  CHECK_STR(out, "pre-x-post");
  CHECK(!bind_expand_key("$missing", vars, nv, out, sizeof out));
  bind_var_put(vars, &nv, "loop", 4, "$loop");
  CHECK(!bind_expand_key("$loop", vars, nv, out, sizeof out));
  char longin[BIND_KEY_MAX * 3];
  memset(longin, 'k', sizeof longin - 1);
  longin[sizeof longin - 1] = '\0';
  CHECK(!bind_expand_key(longin, vars, nv, out, sizeof out));
  CHECK(!bind_expand_key("abc", vars, nv, out, 3));
  CHECK(bind_expand_key("abc", vars, nv, out, 4));
  CHECK_STR(out, "abc");

  /* Переполнение таблицы переменных и плана не портит соседей. */
  nv = 0;
  for (int i = 0; i < BIND_VARS; i++) {
    char nm[16];
    snprintf(nm, sizeof nm, "v%d", i);
    bind_var_put(vars, &nv, nm, strlen(nm), "x");
  }
  CHECK(nv == BIND_VARS);
  bind_var_put(vars, &nv, "overflow", 8, "x");
  CHECK(nv == BIND_VARS);

  char cfg[BIND_MAX * 32];
  size_t off = 0;
  for (int i = 0; i < BIND_MAX + 5; i++)
    off += (size_t)snprintf(cfg + off, sizeof cfg - off,
                            "bindsym K%d move up\n", i);
  CHECK(off < sizeof cfg);
  bind_plan_parse(cfg, &p);
  CHECK(p.n == BIND_MAX);
  bind_plan_parse(nullptr, &p);
  CHECK(p.n == 0);

  bind_plan_parse("set $mod\nbindsym $mod+X move up\n", &p);
  CHECK(p.n == 0); /* пустое значение set игнорируется */
  bind_plan_parse("set $mod Mod4\nset $mod Alt\nbindsym $mod+X move up\n", &p);
  CHECK(p.n == 1 && strcmp(p.item[0].key, "Alt+X") == 0);
  bind_plan_parse("bindsym --no-warn X move up\nbindsym X move down\n", &p);
  CHECK(p.n == 1 && p.item[0].dir == BIND_DOWN);

  /* Слишком маленький буфер — отказ, а не обрезок. */
  BindEntry e;
  memset(&e, 0, sizeof e);
  snprintf(e.keyword, sizeof e.keyword, "%s", "bindsym");
  snprintf(e.key, sizeof e.key, "%s", "Mod4+X");
  e.dir = BIND_UP;
  char tiny[8];
  CHECK(!bind_build_apply_cmd(&e, "/run/sms.sock", "/usr/bin/sms", tiny,
                              sizeof tiny));
  CHECK(!bind_build_restore_cmd(&e, tiny, sizeof tiny));
  char self[PATH_MAX];
  CHECK(bind_self_path(self, sizeof self));
  CHECK(self[0] == '/');
  char one[1];
  CHECK(!bind_self_path(one, sizeof one));

  char *sms_old = env_save("SMS_SOCKET");
  char tdir[] = "/tmp/sms-bind-XXXXXX";
  CHECK(mkdtemp(tdir) != nullptr);
  char sock[256];
  snprintf(sock, sizeof sock, "%s/bind.sock", tdir);
  setenv("SMS_SOCKET", sock, 1);
  CHECK(control_listen());
  CHECK(control_ready());

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] >= 0) {
    const char *cfg_text = "set $mod Mod4\nbindsym $mod+X move up\n";

    /* Успешное применение: GET_CONFIG → runtime-бинд → возврат. */
    json_object *cfgobj = json_object_new_object();
    json_object_object_add(cfgobj, "config",
                           json_object_new_string(cfg_text));
    const char *cfg_json = json_object_to_json_string(cfgobj);
    CHECK(ipc_send(sv[1], GET_CONFIG, cfg_json, strlen(cfg_json)));
    json_object_put(cfgobj);
    CHECK(ipc_preload_ok(sv[1]));
    CHECK(binds_apply(sv[0]) == 1);
    CHECK(g_binds_n == 1);
    /* На парной стороне сначала лежит сам запрос GET_CONFIG, затем
       отправленный runtime-бинд. */
    char *req = ipc_read_frame(sv[1], GET_CONFIG);
    CHECK(req != nullptr);
    free(req);
    char *cmd = ipc_read_cmd(sv[1]);
    CHECK(cmd != nullptr && strstr(cmd, "bindsym Mod4+X") != nullptr &&
          strstr(cmd, "SMS_SOCKET=") != nullptr &&
          strstr(cmd, "move up") != nullptr);
    free(cmd);

    CHECK(ipc_preload_ok(sv[1]));
    binds_restore(sv[0]);
    CHECK(g_binds_n == 0);
    cmd = ipc_read_cmd(sv[1]);
    CHECK(cmd != nullptr && strcmp(cmd, "bindsym Mod4+X move up") == 0);
    free(cmd);

    /* Sway отверг runtime-бинд — в список возврата он не попадает. */
    cfgobj = json_object_new_object();
    json_object_object_add(cfgobj, "config",
                           json_object_new_string(cfg_text));
    cfg_json = json_object_to_json_string(cfgobj);
    CHECK(ipc_send(sv[1], GET_CONFIG, cfg_json, strlen(cfg_json)));
    json_object_put(cfgobj);
    CHECK(ipc_send(sv[1], RUN_COMMAND, "[{\"success\": false}]", 20));
    CHECK(binds_apply(sv[0]) == 0);
    CHECK(g_binds_n == 0);
    req = ipc_read_frame(sv[1], GET_CONFIG);
    CHECK(req != nullptr);
    free(req);
    cmd = ipc_read_cmd(sv[1]);
    CHECK(cmd != nullptr && strstr(cmd, "bindsym Mod4+X") != nullptr);
    free(cmd);

    /* GET_CONFIG вернул не тот тип — перехват не ставится. */
    CHECK(ipc_send(sv[1], GET_TREE, "{}", 2));
    CHECK(binds_apply(sv[0]) == 0);
    CHECK(g_binds_n == 0);
    req = ipc_read_frame(sv[1], GET_CONFIG);
    CHECK(req != nullptr);
    free(req);
    CHECK(peer_has_no_data(sv[1]));

    close(sv[0]);
    close(sv[1]);
  }

  /* Без control-сокета apply обязан молча отказаться. */
  control_close();
  CHECK(binds_apply(-1) == 0);
  g_binds_n = 0;
  binds_restore(-1);
  CHECK(g_binds_n == 0);

  env_restore("SMS_SOCKET", sms_old);
  (void)rmdir(tdir);
}

/* Сокет Sway, подписка и GET_CONFIG */

static void test_socket_config(void) {
  char *sway_old = env_save("SWAYSOCK");
  char *i3_old = env_save("I3SOCK");
  char dir[] = "/tmp/sms-sway-XXXXXX";
  CHECK(mkdtemp(dir) != nullptr);

  unsetenv("SWAYSOCK");
  unsetenv("I3SOCK");
  CHECK(sway_connect() == -1);
  setenv("SWAYSOCK", "", 1);
  setenv("I3SOCK", "", 1);
  CHECK(sway_connect() == -1);

  char longpath[sizeof(((struct sockaddr_un *)0)->sun_path) + 8];
  memset(longpath, 'a', sizeof longpath - 1);
  longpath[0] = '/';
  longpath[sizeof longpath - 1] = '\0';
  setenv("SWAYSOCK", longpath, 1);
  CHECK(sway_connect() == -1);

  char missing[256], path[256];
  snprintf(missing, sizeof missing, "%s/nope.sock", dir);
  setenv("SWAYSOCK", missing, 1);
  CHECK(sway_connect() == -1);

  /* Живой слушающий сокет: SWAYSOCK, затем fallback на I3SOCK.
     Невалидный SWAYSOCK не подменяется валидным I3SOCK. */
  snprintf(path, sizeof path, "%s/sway.sock", dir);
  int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(lfd >= 0);
  if (lfd >= 0) {
    struct sockaddr_un sa;
    CHECK(control_fill_addr(&sa, path));
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0);
    CHECK(listen(lfd, 4) == 0);
    setenv("SWAYSOCK", path, 1);
    int fd = sway_connect();
    CHECK(fd >= 0);
    if (fd >= 0)
      close(fd);
    unsetenv("SWAYSOCK");
    setenv("I3SOCK", path, 1);
    fd = sway_connect();
    CHECK(fd >= 0);
    if (fd >= 0)
      close(fd);
    setenv("SWAYSOCK", missing, 1);
    CHECK(sway_connect() == -1);
    close(lfd);
    unlink(path);
  }

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] >= 0) {
    /* Sway отвечает на SUBSCRIBE одним объектом (не массивом, как i3). */
    const char *ok = "{\"success\": true}";
    CHECK(ipc_send(sv[1], SUBSCRIBE, ok, strlen(ok)));
    CHECK(subscribe_events(sv[0]));
    char *cmd = ipc_read_frame(sv[1], SUBSCRIBE);
    CHECK(cmd != nullptr);
    if (cmd != nullptr) {
      CHECK_STR(cmd, "[\"window\",\"workspace\"]");
      free(cmd);
    }

    CHECK(ipc_send(sv[1], SUBSCRIBE, "{\"success\": false}", 18));
    CHECK(!subscribe_events(sv[0]));
    free(ipc_read_frame(sv[1], SUBSCRIBE));
    CHECK(ipc_send(sv[1], GET_TREE, ok, strlen(ok)));
    CHECK(!subscribe_events(sv[0]));
    free(ipc_read_frame(sv[1], SUBSCRIBE));
    CHECK(ipc_send(sv[1], SUBSCRIBE, "oops", 4));
    CHECK(!subscribe_events(sv[0]));
    free(ipc_read_frame(sv[1], SUBSCRIBE));
    CHECK(ipc_send(sv[1], SUBSCRIBE, "{}", 2));
    CHECK(!subscribe_events(sv[0]));
    free(ipc_read_frame(sv[1], SUBSCRIBE));
    CHECK(!subscribe_events(-1)); /* отправка не удалась */

    /* GET_CONFIG: текст, не тот тип, битый JSON, нет поля config. */
    json_object *o = json_object_new_object();
    json_object_object_add(o, "config",
                           json_object_new_string("set $mod Mod4\n"));
    const char *cfg_json = json_object_to_json_string(o);
    CHECK(ipc_send(sv[1], GET_CONFIG, cfg_json, strlen(cfg_json)));
    json_object_put(o);
    char *cfg = get_config_text(sv[0]);
    CHECK(cfg != nullptr);
    if (cfg != nullptr) {
      CHECK_STR(cfg, "set $mod Mod4\n");
      free(cfg);
    }
    free(ipc_read_frame(sv[1], GET_CONFIG));
    CHECK(ipc_send(sv[1], GET_TREE, "{}", 2));
    CHECK(get_config_text(sv[0]) == nullptr);
    free(ipc_read_frame(sv[1], GET_CONFIG));
    CHECK(ipc_send(sv[1], GET_CONFIG, "oops", 4));
    CHECK(get_config_text(sv[0]) == nullptr);
    free(ipc_read_frame(sv[1], GET_CONFIG));
    CHECK(ipc_send(sv[1], GET_CONFIG, "{}", 2));
    CHECK(get_config_text(sv[0]) == nullptr);
    free(ipc_read_frame(sv[1], GET_CONFIG));
    CHECK(get_config_text(-1) == nullptr);

    close(sv[0]);
    close(sv[1]);
  }

  env_restore("SWAYSOCK", sway_old);
  env_restore("I3SOCK", i3_old);
  (void)rmdir(dir);
}

/* Ретил: пустой стол, край и правый выход */

static void test_retile_small(void) {
  reset_runtime();
  memset(g_ps, 0, sizeof g_ps);
  g_ps_nonce = 0;

  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] < 0)
    return;

  json_object *ws = json("{\"id\":4,\"type\":\"workspace\",\"name\":\"1\"}");
  PsRule *r = ps_claim(4);
  CHECK(r != nullptr);
  if (r != nullptr) {
    snprintf(r->token, sizeof r->token, "%s", "tok4");
    r->installed = true;
    r->token_live = true;
  }
  snap_store(4, "1", 1, 10, nullptr, 0);
  Act act = {.died_ws = 5, .died_win = 50};

  /* Смерть на другом столе: токен снимается, снимок гасится, фокус
     не трогаем. */
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(!retile_empty_ws(sv[0], ws, 4, &act));
  char *cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr && strstr(cmd, "unmark") != nullptr &&
        strstr(cmd, "tok4") != nullptr);
  free(cmd);
  CHECK(r == nullptr || (!r->token_live && r->holder == 0));
  CHECK(snap_get(4) == nullptr);

  /* Свой стол и тот же фокус: возвращаем фокус на опустевший стол. */
  g_focus_ws = 4;
  g_focus_win = 50;
  act.died_ws = 4;
  CHECK(ipc_preload_ok(sv[1]));
  CHECK(retile_empty_ws(sv[0], ws, 4, &act));
  cmd = ipc_read_cmd(sv[1]);
  CHECK(cmd != nullptr);
  if (cmd != nullptr) {
    CHECK_STR(cmd, "workspace --no-auto-back-and-forth \"1\"");
    free(cmd);
  }

  /* Небезопасное/отсутствующее имя — отказ без команды. */
  json_object *badws = json("{\"id\":4,\"name\":\"a\\\"b\"}");
  CHECK(!retile_empty_ws(sv[0], badws, 4, &act));
  CHECK(peer_has_no_data(sv[1]));
  CHECK(!retile_empty_ws(sv[0], nullptr, 4, &act));
  CHECK(peer_has_no_data(sv[1]));
  json_object_put(badws);

  /* Ядро «крайнего» движения: только при валидной геометрии и не на
     мастере; команда — move left. */
  json_object *ws_splitv =
      json("{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
           "\"layout\":\"splitv\"}");
  Tiled t = empty_tiled();
  t.n = 2;
  t.master_id = 10;
  t.id[0] = 10;
  t.id[1] = 20;
  t.parent[0] = ws_splitv;
  t.parent[1] = ws_splitv;
  char buf[RETILE_BATCH];
  CmdBatch b;
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_edge_break(ws_splitv, &t, 1, 20, "_s4", &b));
  CHECK(b.ok);
  CHECK_STR(b.buf, "[con_id=20] move left");

  batch_init(&b, buf, sizeof buf);
  CHECK(!retile_edge_break(ws_splitv, &t, -1, 20, "_s4", &b));
  CHECK(!retile_edge_break(ws_splitv, &t, 1, 10, "_s4", &b));
  t.n = 1;
  CHECK(!retile_edge_break(ws_splitv, &t, 0, 20, "_s4", &b));
  CHECK(b.off == 0);
  json_object_put(ws_splitv);
  json_object *splith = json("{\"id\":4,\"layout\":\"splith\"}");
  t.n = 2;
  t.parent[0] = splith;
  t.parent[1] = splith;
  CHECK(!retile_edge_break(splith, &t, 1, 20, "_s4", &b));
  json_object_put(splith);

  /* move right из стопки на соседний выход. */
  const char *canon =
      "{\"id\":4,\"type\":\"workspace\",\"name\":\"1\","
      "\"output\":\"HEADLESS-1\",\"layout\":\"splith\","
      "\"rect\":{\"width\":1280},\"nodes\":["
      "{\"id\":10,\"type\":\"con\",\"marks\":[\"_m4\"],\"nodes\":[]},"
      "{\"id\":7,\"type\":\"con\",\"layout\":\"splitv\",\"nodes\":["
      "{\"id\":20,\"type\":\"con\",\"marks\":[\"_s4\"],\"nodes\":[]}]},"
      "{\"id\":30,\"type\":\"con\",\"nodes\":[]}]}";
  json_object *root = make_root_with_ws(canon, true);
  json_object *wall = ws_of_root(root);
  Tiled wt = empty_tiled();
  wt.n = 3;
  wt.master_id = 10;
  wt.id[0] = 10;
  wt.id[1] = 20;
  wt.id[2] = 30;
  wt.parent[0] = wall;
  wt.parent[1] = jget(wall, "nodes") != nullptr
                     ? json_object_array_get_idx(jarr(wall, "nodes"), 1)
                     : wall;
  wt.parent[2] = wall;
  int64_t wstack[] = {20, 30};
  snap_store(4, "1", 1, 10, wstack, 2);
  batch_init(&b, buf, sizeof buf);
  CHECK(retile_output_right(root, wall, 4, &wt, 2, 30, &b));
  CHECK(b.ok);
  CHECK_STR(b.buf, "[con_id=30] move right");
  json_object_put(root);

  /* Без второго выхода или без совпадения со снимком — отказ. */
  root = make_root_with_ws(canon, false);
  wall = ws_of_root(root);
  wt.parent[1] = jarr(wall, "nodes");
  batch_init(&b, buf, sizeof buf);
  CHECK(!retile_output_right(root, wall, 4, &wt, 2, 30, &b));
  json_object_put(root);
  reset_snapshots();
  root = make_root_with_ws(canon, true);
  wall = ws_of_root(root);
  wt.parent[1] = jarr(wall, "nodes");
  batch_init(&b, buf, sizeof buf);
  CHECK(!retile_output_right(root, wall, 4, &wt, 2, 30, &b));
  json_object_put(root);

  json_object_put(ws);
  close(sv[0]);
  close(sv[1]);
  memset(g_ps, 0, sizeof g_ps);
}
