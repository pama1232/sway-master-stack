/* main.c — DWM-style master/stack tiling daemon для Sway (Sway IPC).
 *
 * Инвариант воркспейса — ровно две зоны:
 *     splith { мастер _m<ws> (M%) | splitv-стопка _s<ws> }
 * Доля мастера выбирается ЗАРАНЕЕ, при запуске: `sms [N]`, N = 10..90 —
 * доля мастера, % (например `sms 60` или `sms 50`); дефолт 55/45.
 * Контроль ±3% на каждом ретайле. Ручного ресайза нет.
 *
 * МОДЕЛЬ — как у dwm (сверено с исходниками, git.suckless.org/dwm):
 * раскладка — ЧИСТАЯ ФУНКЦИЯ порядка дерева. Здоровый стол — 0 команд.
 * Демон НЕ слушает команд: никаких биндов, никакого nop — только
 * события окон и успевание расставить их раньше первого кадра.
 *
 * build: cc -std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
 *   -Wformat=2 -Werror=format-security -O2 main.c -ljson-c -o sms
 */

#include "sms.h"

/* Мягкая остановка: SIGTERM/SIGINT — просто выйти (нечего снимать,
   демон ничего не ставил в конфиге юзера). Читается и EINTR-циклами
   I/O — не дожидаться кадра на выходе. */
static volatile sig_atomic_t g_stop = 0;
static void on_stop(int sig) {
  (void)sig;
  g_stop = 1;
}

/* clang-format off */
#include "parts/ipc.inc"
#include "parts/json.inc"
#include "parts/socket.inc"
#include "parts/layout.inc"
#include "parts/echo.inc"
#include "parts/command.inc"
#include "parts/snapshot.inc"
#include "parts/retile.inc"
#include "parts/spawn.inc"
#include "parts/binds.inc"
#include "parts/events.inc"
#include "parts/control.inc"
/* clang-format on */

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);

  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_stop;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);

  g_debug = getenv("SMS_DEBUG") != nullptr;

  if (argc > 1 && strcmp(argv[1], "move") == 0) {
    if (argc != 3 ||
        (strcmp(argv[2], "up") != 0 && strcmp(argv[2], "down") != 0 &&
         strcmp(argv[2], "right") != 0 && strcmp(argv[2], "left") != 0)) {
      fprintf(stderr, "использование: %s move up|down|right|left\n", argv[0]);
      return 2;
    }
    return control_client_move(argv[2]);
  }

  if (argc > 1) {
    errno = 0;
    char *end = nullptr;
    long v = strtol(argv[1], &end, 10);
    if (argc > 2 || end == argv[1] || *end != '\0' || errno != 0 || v < 10 ||
        v > 90) {
      fprintf(stderr,
              "использование: %s [N]   # N = 10..90, доля мастера, %%\n"
              "              %s move up|down|right|left   # внутренняя команда бинда\n",
              argv[0], argv[0]);
      return 1;
    }
    MASTER_PCT = (int)v;
  }

  if (!grab_lock()) {
    fprintf(stderr, "sms: уже запущен другой экземпляр\n");
    return 1;
  }

  int sub_fd = sway_connect();
  if (sub_fd < 0) {
    fprintf(stderr, "sms: нет $SWAYSOCK\n");
    close_lock();
    return 1;
  }
  int cmd_fd = sway_connect();
  if (cmd_fd < 0) {
    close(sub_fd);
    close_lock();
    return 1;
  }
  if (!subscribe_events(sub_fd)) {
    fprintf(stderr, "sms: подписка не удалась\n");
    close(sub_fd);
    close(cmd_fd);
    close_lock();
    return 1;
  }

  if (!control_listen())
    fprintf(stderr,
            "sms: control-сокет не поднят — перехват move up/down/right/left "
            "выключен\n");

  {
    json_object *tree = get_tree(cmd_fd);
    if (tree != nullptr) {
      json_object *fws = nullptr;
      json_object *leaf = find_focused(tree, nullptr, &fws);
      if (fws != nullptr)
        g_focus_ws = jint(fws, "id");
      if (leaf != nullptr)
        g_focus_win = jint(leaf, "id");
      /* Сначала обезвредить правила прошлого запуска и поставить
         pre-swap-правила на все столы, потом канонизировать: пачки
         ретайла уже будут вешать токен на мастера. */
      ps_boot(cmd_fd, tree);
      bool any = retile_all(cmd_fd, tree, tree, &ACT_NONE, 0);
      json_object_put(tree);
      if (any)
        reconcile(cmd_fd);
    }
  }

  (void)binds_apply(cmd_fd);

  printf("sms: запущен (%d/%d)\n", MASTER_PCT, 100 - MASTER_PCT);
  fflush(stdout);

  struct pollfd pf[2];
  memset(pf, 0, sizeof pf);
  pf[0].fd = sub_fd;
  pf[0].events = POLLIN;
  pf[1].fd = g_ctl_fd;
  pf[1].events = POLLIN;
  for (;;) {
    if (g_pend_n > 0) {
      if (g_stop)
        break;
      uint32_t type = g_pend_type[0];
      json_object *ev = g_pend[0];
      g_pend_n--;
      if (g_pend_n > 0) {
        memmove(g_pend, g_pend + 1, (size_t)g_pend_n * sizeof g_pend[0]);
        memmove(g_pend_type, g_pend_type + 1,
                (size_t)g_pend_n * sizeof g_pend_type[0]);
      }
      if (type == EV_WINDOW)
        timed_handle_event(sub_fd, cmd_fd, ev);
      else if (type == EV_WORKSPACE)
        handle_ws_event(cmd_fd, ev);
      json_object_put(ev);
      continue;
    }
    int r = poll(pf, 2, WATCHDOG_MS);
    if (g_stop)
      break;
    if (r < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (r == 0) { /* тишина: watchdog ловит свап центра без событий */
      watchdog_check(cmd_fd);
      continue;
    }
    /* Клавиша важнее фонового события: сначала обслуживаем control. */
    if (g_ctl_fd >= 0 && (pf[1].revents & POLLIN))
      control_accept(cmd_fd);
    if (pf[0].revents & POLLIN) {
      uint32_t type;
      size_t len;
      uint8_t *payload = ipc_recv(sub_fd, &type, &len);
      if (payload == nullptr)
        break;
      json_object *ev = parse_json_exact((const char *)payload, len);
      free(payload);
      if (ev == nullptr)
        continue;
      if (type == EV_WINDOW)
        timed_handle_event(sub_fd, cmd_fd, ev);
      else if (type == EV_WORKSPACE)
        handle_ws_event(cmd_fd, ev);
      json_object_put(ev);
    }
  }

  for (int i = 0; i < g_pend_n; i++)
    json_object_put(g_pend[i]);
  g_pend_n = 0;

  binds_restore(cmd_fd);
  control_close();
  wd_raw_free();
  close(sub_fd);
  close(cmd_fd);
  close_lock();
  return 0;
}
