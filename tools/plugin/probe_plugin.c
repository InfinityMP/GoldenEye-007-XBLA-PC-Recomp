/* The probe plugin: proves the plugin API (src/plugin/ge_plugin.h) end to end.
 *
 * It carries System Link between copies of the game on one PC over UDP sockets of its own, instead
 * of the game's LAN path: copy N (--instance N) is 127.0.0.N, and the game's port P travels on UDP
 * 20000+P. A broadcast goes to 127.0.0.1-8. The game sees copy N as 10.88.0.N, an address that is
 * never its LAN one. It also has online matches in the Multiplayer menu ("Probe", online_set): a copy
 * that hosts tells the others on UDP 19999. With "Carry System Link" off (setting active=0) it
 * carries only those. It has a page in Help & Options > Online Settings with
 * its counters and a switch, and logs one line a minute while it carries traffic.
 *
 * Build: the ge_probe_plugin target (tools/plugin/CMakeLists.txt) puts it in
 * <build>/mods/probe/plugin. Run copies with --instance=N --mods=probe. */

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plugin/ge_plugin.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#endif

#define PORT_BASE 20000
#define MAX_PORTS 4
#define MAX_COPIES 8
#define VNET 0x0A580000u /* 10.88.0.0: what the game sees */
#define MATCH_PORT 19999

static const GePluginApi* g_api;
static GePlugin* g_self;
static uint32_t g_address; /* 127.0.0.N, host order */
static atomic_int g_active;
static atomic_int g_room;          /* the copy whose match this one is in; 0 none */
static atomic_ullong g_joined_ms;  /* when it was entered */
static atomic_ullong g_sent, g_received, g_broadcasts, g_dropped;

typedef struct {
  uint16_t port; /* the game's port; 0 = free slot */
  sock_t sock;
} Slot;
static Slot g_slots[MAX_PORTS];

#if defined(_WIN32)
static CRITICAL_SECTION g_lock;
#define LOCK() EnterCriticalSection(&g_lock)
#define UNLOCK() LeaveCriticalSection(&g_lock)
#else
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK() pthread_mutex_lock(&g_lock)
#define UNLOCK() pthread_mutex_unlock(&g_lock)
#endif

static void logf_(int level, const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  g_api->log(g_self, level, buf);
}

static void addr_text(uint32_t a, char* out, size_t n) {
  snprintf(out, n, "%u.%u.%u.%u", (a >> 24) & 255, (a >> 16) & 255, (a >> 8) & 255, a & 255);
}

/* ---- receiving: one thread per game port ---- */
typedef struct {
  uint16_t port;
  sock_t sock;
} RecvArgs;

#if defined(_WIN32)
static DWORD WINAPI recv_loop(LPVOID p)
#else
static void* recv_loop(void* p)
#endif
{
  RecvArgs a = *(RecvArgs*)p;
  free(p);
  uint8_t buf[1500];
  for (;;) {
    struct sockaddr_in from;
#if defined(_WIN32)
    int fromlen = sizeof(from);
#else
    socklen_t fromlen = sizeof(from);
#endif
    const int n = (int)recvfrom(a.sock, (char*)buf, sizeof(buf), 0, (struct sockaddr*)&from, &fromlen);
    if (n < 0) {
#if defined(_WIN32)
      const int err = WSAGetLastError();
      if (err == WSAECONNRESET) continue; /* an ICMP "port unreachable" from a copy not running */
#endif
      break; /* the socket was closed */
    }
    const uint32_t src = ntohl(from.sin_addr.s_addr);
    if (src == g_address) continue;
    atomic_fetch_add(&g_received, 1);
    if (!g_api->syslink_deliver(a.port, VNET | (src & 255u), a.port, buf, (uint32_t)n)) atomic_fetch_add(&g_dropped, 1);
  }
  return 0;
}

/* ---- the transport ---- */
static int t_active(void* user) {
  (void)user;
  return atomic_load(&g_active) || atomic_load(&g_room);
}

static uint32_t t_title_address(void* user) {
  (void)user;
  return VNET | (g_address & 255u);
}

static void t_opened(void* user, uint16_t port) {
  (void)user;
  LOCK();
  int slot = -1;
  for (int i = 0; i < MAX_PORTS; ++i) {
    if (g_slots[i].port == port) {
      UNLOCK();
      return; /* already open */
    }
    if (slot < 0 && g_slots[i].port == 0) slot = i;
  }
  if (slot < 0) {
    UNLOCK();
    logf_(GE_LOG_WARN, "no slot left for port %u", port);
    return;
  }
  sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  struct sockaddr_in local;
  memset(&local, 0, sizeof(local));
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(g_address);
  local.sin_port = htons((uint16_t)(PORT_BASE + port));
  if (s == BAD_SOCK || bind(s, (struct sockaddr*)&local, sizeof(local)) != 0) {
    if (s != BAD_SOCK) close_sock(s);
    UNLOCK();
    char a[16];
    addr_text(g_address, a, sizeof(a));
    logf_(GE_LOG_ERROR, "could not open %s:%u for the game's port %u", a, PORT_BASE + port, port);
    return;
  }
  g_slots[slot].port = port;
  g_slots[slot].sock = s;
  UNLOCK();
  RecvArgs* args = (RecvArgs*)malloc(sizeof(RecvArgs));
  args->port = port;
  args->sock = s;
#if defined(_WIN32)
  CloseHandle(CreateThread(NULL, 0, recv_loop, args, 0, NULL));
#else
  pthread_t th;
  pthread_create(&th, NULL, recv_loop, args);
  pthread_detach(th);
#endif
  char a[16];
  addr_text(g_address, a, sizeof(a));
  logf_(GE_LOG_INFO, "the game's port %u travels on %s:%u", port, a, PORT_BASE + port);
}

static void t_closed(void* user, uint16_t port) {
  (void)user;
  LOCK();
  for (int i = 0; i < MAX_PORTS; ++i) {
    if (g_slots[i].port == port) {
      close_sock(g_slots[i].sock);
      g_slots[i].port = 0;
    }
  }
  UNLOCK();
}

static sock_t sock_for(uint16_t port) {
  sock_t s = BAD_SOCK;
  LOCK();
  for (int i = 0; i < MAX_PORTS; ++i)
    if (g_slots[i].port == port) s = g_slots[i].sock;
  UNLOCK();
  return s;
}

static void send_one(sock_t s, uint32_t to, uint16_t to_port, const uint8_t* data, uint32_t len) {
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_addr.s_addr = htonl(to);
  dst.sin_port = htons((uint16_t)(PORT_BASE + to_port));
  sendto(s, (const char*)data, (int)len, 0, (struct sockaddr*)&dst, sizeof(dst));
}

static void t_send(void* user, uint32_t to, uint16_t to_port, uint16_t port, const uint8_t* data,
                   uint32_t len) {
  (void)user;
  sock_t s = sock_for(port);
  if (s == BAD_SOCK) return;
  if (to == 0xFFFFFFFFu) {
    for (uint32_t n = 1; n <= MAX_COPIES; ++n) {
      const uint32_t peer = 0x7F000000u | n;
      if (peer != g_address) send_one(s, peer, to_port, data, len);
    }
    atomic_fetch_add(&g_broadcasts, 1);
  } else {
    send_one(s, 0x7F000000u | (to & 255u), to_port, data, len);
  }
  atomic_fetch_add(&g_sent, 1);
}

static void t_session_key(void* user, int registered) {
  (void)user;
  logf_(GE_LOG_INFO, "session key %s (sent %llu, received %llu, broadcasts %llu, dropped %llu)",
        registered ? "registered" : "unregistered", (unsigned long long)atomic_load(&g_sent),
        (unsigned long long)atomic_load(&g_received), (unsigned long long)atomic_load(&g_broadcasts),
        (unsigned long long)atomic_load(&g_dropped));
}

/* ---- online matches: copies that host say so twice a second ---- */
static unsigned long long now_ms(void) {
#if defined(_WIN32)
  return GetTickCount64();
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (unsigned long long)t.tv_sec * 1000u + (unsigned long long)t.tv_nsec / 1000000u;
#endif
}
static sock_t g_match_sock = BAD_SOCK;
static atomic_ullong g_seen[MAX_COPIES + 1]; /* when copy N last said it hosts */

#if defined(_WIN32)
static DWORD WINAPI match_send_loop(LPVOID p)
#else
static void* match_send_loop(void* p)
#endif
{
  (void)p;
  const int me = (int)(g_address & 255u);
  for (;;) {
    if (atomic_load(&g_room) == me) {
      for (uint32_t n = 1; n <= MAX_COPIES; ++n) {
        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(0x7F000000u | n);
        dst.sin_port = htons(MATCH_PORT);
        sendto(g_match_sock, "M", 1, 0, (struct sockaddr*)&dst, sizeof(dst));
      }
    }
#if defined(_WIN32)
    Sleep(500);
#else
    usleep(500000);
#endif
  }
  return 0;
}

#if defined(_WIN32)
static DWORD WINAPI match_recv_loop(LPVOID p)
#else
static void* match_recv_loop(void* p)
#endif
{
  (void)p;
  for (;;) {
    char buf[16];
    struct sockaddr_in from;
#if defined(_WIN32)
    int fromlen = sizeof(from);
#else
    socklen_t fromlen = sizeof(from);
#endif
    if (recvfrom(g_match_sock, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fromlen) != 1) continue;
    const uint32_t n = ntohl(from.sin_addr.s_addr) & 255u;
    if (n >= 1 && n <= MAX_COPIES && n != (g_address & 255u)) atomic_store(&g_seen[n], now_ms());
  }
  return 0;
}

static int match_open(uint32_t n) {
  const unsigned long long seen = atomic_load(&g_seen[n]);
  return seen && now_ms() - seen < 2000;
}

static void matches_start(void) {
  g_match_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  struct sockaddr_in local;
  memset(&local, 0, sizeof(local));
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(g_address);
  local.sin_port = htons(MATCH_PORT);
  if (g_match_sock == BAD_SOCK || bind(g_match_sock, (struct sockaddr*)&local, sizeof(local)) != 0) {
    logf_(GE_LOG_ERROR, "could not open UDP %d: no online matches", MATCH_PORT);
    return;
  }
#if defined(_WIN32)
  CloseHandle(CreateThread(NULL, 0, match_recv_loop, NULL, 0, NULL));
  CloseHandle(CreateThread(NULL, 0, match_send_loop, NULL, 0, NULL));
#else
  pthread_t th;
  pthread_create(&th, NULL, match_recv_loop, NULL);
  pthread_detach(th);
  pthread_create(&th, NULL, match_send_loop, NULL);
  pthread_detach(th);
#endif
}

static int o_state(void* user, char* text, uint32_t size) {
  (void)user;
  snprintf(text, size, "%s", "");
  if (!atomic_load(&g_room)) return GE_ONLINE_READY;
  return now_ms() - atomic_load(&g_joined_ms) < 1500 ? GE_ONLINE_BUSY : GE_ONLINE_IN; /* as over the internet */
}
static int o_matches(void* user, GeOnlineMatch* out, int max) {
  (void)user;
  int n = 0;
  for (uint32_t c = 1; c <= MAX_COPIES && n < max; ++c) {
    if (!match_open(c)) continue;
    out[n].id = c;
    snprintf(out[n].host, sizeof(out[n].host), "Copy %u", c);
    out[n].players = 1;
    out[n].max_players = 4;
    ++n;
  }
  return n;
}
static void enter(int copy) {
  atomic_store(&g_joined_ms, now_ms());
  atomic_store(&g_room, copy);
  logf_(GE_LOG_INFO, copy ? "in the match of copy %d" : "out of the match", copy);
}
static void o_host(void* user) { (void)user; enter((int)(g_address & 255u)); }
static void o_join(void* user, uint32_t id) { (void)user; enter((int)id); }
static void o_leave(void* user) { (void)user; enter(0); }

/* ---- the page ---- */
enum { ACT_TOGGLE = 1 };
static char g_row_text[4][64];

static int page_rows(void* user, GePluginRow* out, int max) {
  (void)user;
  if (max < 6) return 0;
  addr_text(g_address, g_row_text[0], sizeof(g_row_text[0]));
  snprintf(g_row_text[1], sizeof(g_row_text[1]), "%llu / %llu",
           (unsigned long long)atomic_load(&g_sent), (unsigned long long)atomic_load(&g_received));
  snprintf(g_row_text[2], sizeof(g_row_text[2]), "%llu", (unsigned long long)atomic_load(&g_dropped));
  int n = 0;
  out[n++] = (GePluginRow){GE_ROW_HEADER, "PROBE TRANSPORT", NULL, 0};
  out[n++] = (GePluginRow){GE_ROW_INFO, "", NULL, 0};
  out[n++] = (GePluginRow){GE_ROW_ACTION, "Carry System Link:", atomic_load(&g_active) ? "On" : "Off",
                           ACT_TOGGLE};
  out[n++] = (GePluginRow){GE_ROW_INFO, "This copy:", g_row_text[0], 0};
  out[n++] = (GePluginRow){GE_ROW_INFO, "Sent / received:", g_row_text[1], 0};
  out[n++] = (GePluginRow){GE_ROW_INFO, "Not delivered:", g_row_text[2], 0};
  return n;
}

static void page_act(void* user, int action) {
  (void)user;
  if (action == ACT_TOGGLE) {
    const int on = !atomic_load(&g_active);
    atomic_store(&g_active, on);
    g_api->setting_set(g_self, "active", on ? "1" : "0");
    logf_(GE_LOG_INFO, "carry System Link: %s (from the next match)", on ? "on" : "off");
  }
}

GE_PLUGIN_EXPORT int ge_plugin_init(const GePluginApi* api, uint32_t api_version, GePlugin* self,
                                    const char** message) {
  (void)api_version;
  if (!api || api->version < 1 || !GE_PLUGIN_HAS(api, on_exit)) {
    *message = "this game is older than the probe's plugin API";
    return 1;
  }
  g_api = api;
  g_self = self;
  if (api->instance > 0) {
    g_address = 0x7F000000u | (uint32_t)api->instance;
  } else if ((api->lan_address() >> 24) == 127) {
    g_address = api->lan_address();
  } else {
    *message = "the probe only joins copies on one PC: start each with --instance=N";
    return 2;
  }
#if defined(_WIN32)
  InitializeCriticalSection(&g_lock);
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    *message = "WSAStartup failed";
    return 3;
  }
#endif
  char v[8] = "1";
  api->setting_get(self, "active", v, sizeof(v));
  atomic_store(&g_active, v[0] == '1');

  static const GeSyslinkTransport transport = {
      sizeof(GeSyslinkTransport), NULL, t_active, t_title_address, t_opened, t_closed, t_send,
      t_session_key};
  if (!api->syslink_set(self, &transport)) {
    *message = "another mod already carries System Link";
    return 4;
  }
  static const GePluginPage page = {sizeof(GePluginPage), NULL, "Probe Transport", page_rows,
                                    page_act};
  api->page_set(self, &page);
  static const GePluginOnline online = {sizeof(GePluginOnline), NULL, "Probe", o_state, o_matches,
                                        o_host, o_join, o_leave};
  if (GE_PLUGIN_HAS(api, online_set) && api->online_set(self, &online)) matches_start();

  char a[16];
  addr_text(g_address, a, sizeof(a));
  logf_(GE_LOG_INFO, "probe %s on %s, game %s build %.16s, carrying System Link: %s",
        api->port_version, a, api->title_id, api->game_build, atomic_load(&g_active) ? "yes" : "no");
  return 0;
}
