/* socket.inc — Сокет, подписка и блокировка.
 *
 * Фрагмент единого translation unit: включается из main.c после sms.h.
 * Порядок включения повторяет прежний порядок объявлений в main.c.
 * Подключение к Sway, subscribe_events и flock sms.lock. */

#include "../sms.h"

/* ── Сокет, подписка и блокировка ── */

[[nodiscard]] static int sway_connect(void) {
  const char *path = getenv("SWAYSOCK");
  if (path == nullptr || path[0] == '\0')
    path = getenv("I3SOCK");
  if (path == nullptr || path[0] == '\0')
    return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof sa.sun_path) {
    close(fd);
    return -1;
  }
  strcpy(sa.sun_path, path);
  if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

[[nodiscard]] static bool subscribe_events(int fd) {
  const char payload[] = "[\"window\",\"workspace\"]";
  if (!ipc_send(fd, SUBSCRIBE, payload, sizeof payload - 1))
    return false;
  uint32_t type;
  size_t len;
  uint8_t *reply = ipc_recv(fd, &type, &len);
  if (reply == nullptr)
    return false;
  if (type != SUBSCRIBE) {
    free(reply);
    return false;
  }
  json_object *obj = parse_json_exact((const char *)reply, len);
  free(reply);
  if (obj == nullptr)
    return false;
  json_object *v = jget(obj, "success");
  bool ok = v != nullptr && json_object_get_boolean(v);
  json_object_put(obj);
  return ok;
}

static int g_lock_fd = -1;

/* Перезапуск из exec_always: killall -9 и запуск нового экземпляра идут
   почти одновременно. Старый процесс ещё не успевает закрыть flock,
   поэтому новый не должен сразу сдаваться — иначе после reload в сессии
   не остаётся демона. Ждём освобождения до секунды. */
constexpr int LOCK_WAIT_MS = 1000;
constexpr int LOCK_POLL_MS = 5;

[[nodiscard]] static bool lock_wait(int fd, const char *path) {
  const struct timespec step = {.tv_sec = 0,
                                .tv_nsec = LOCK_POLL_MS * 1000000L};
  for (int waited = 0;;) {
    if (flock(fd, LOCK_EX | LOCK_NB) == 0)
      return true;
    if (errno == EINTR) {
      if (g_stop)
        return false;
      continue;
    }
    if (errno != EWOULDBLOCK && errno != EAGAIN) {
      fprintf(stderr, "sms: flock %s: %s\n", path, strerror(errno));
      return false;
    }
    if (waited >= LOCK_WAIT_MS)
      return false;
    struct timespec req = step;
    while (nanosleep(&req, &req) != 0 && errno == EINTR)
      ;
    waited += LOCK_POLL_MS;
  }
}

[[nodiscard]] static bool grab_lock(void) {
  char path[384];
  const char *dir = getenv("XDG_RUNTIME_DIR");
  if (dir != nullptr && dir[0] != '\0' && strlen(dir) < sizeof path - 32)
    snprintf(path, sizeof path, "%s/sms.lock", dir);
  else
    snprintf(path, sizeof path, "/tmp/sms-%d.lock", (int)getuid());
  int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    if (errno == ELOOP) {
      fprintf(stderr, "sms: lock-файл является симлинком (%s) — отказ\n",
              path);
      return false;
    }
    fprintf(stderr, "sms: предупреждение: не удалось открыть lock %s: %s\n",
            path, strerror(errno));
    return true;
  }
  if (!lock_wait(fd, path)) {
    close(fd);
    return false;
  }
  g_lock_fd = fd;
  return true;
}

static void close_lock(void) {
  if (g_lock_fd >= 0) {
    close(g_lock_fd);
    g_lock_fd = -1;
  }
}
