/* GoldenEye 007 XBLA PC Recomp - plugin API (C ABI). See docs/PLUGIN-ABI.md.
 *
 * A plugin is a native library (Windows .dll, Linux .so) in
 *   <game folder>/mods/<mod>/plugin/
 * loaded when <mod> is enabled: `mods = "<mod>,..."` in ge.toml, `--mods=<mod>,...` on the command line, or the
 * GE_MODS environment variable (all three add up). It exports one function:
 *
 *   GE_PLUGIN_EXPORT int ge_plugin_init(const GePluginApi* api, uint32_t api_version,
 *                                       GePlugin* self, const char** message);
 *
 * 0 accepts. Anything else declines: the library is unloaded and *message (if set) is logged.
 * The table only grows: a plugin checks GE_PLUGIN_HAS(api, field) before it uses a field added after version 1.
 */
#ifndef GE_PLUGIN_H
#define GE_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GE_PLUGIN_API_VERSION 1

#if defined(_WIN32)
#define GE_PLUGIN_EXPORT __declspec(dllexport)
#else
#define GE_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

/* The plugin as the game knows it: passed back on every call that acts for it. */
typedef struct GePlugin GePlugin;

enum { GE_LOG_DEBUG = 0, GE_LOG_INFO = 1, GE_LOG_WARN = 2, GE_LOG_ERROR = 3 };

/* ---- System Link transport ----------------------------------------------------------------------
 * The game plays System Link over UDP: broadcasts on one port find matches, unicast packets to each
 * peer's IPv4 play them (every player talks to every other one). A transport set with
 * syslink_set() carries that instead of the LAN while active() returns nonzero. Addresses and ports
 * are host byte order. Callbacks run on game threads: return quickly, never block. */
typedef struct GeSyslinkTransport {
  uint32_t size; /* sizeof(GeSyslinkTransport) */
  void* user;
  /* Nonzero while the transport carries System Link. Change it only between matches. */
  int (*active)(void* user);
  /* This copy's address as other players see it. 0: the LAN address. */
  uint32_t (*title_address)(void* user);
  /* The game opened / closed its socket on `port`. May be NULL. */
  void (*opened)(void* user, uint16_t port);
  void (*closed)(void* user, uint16_t port);
  /* The game sends from its socket on `port` to `to:to_port`; to == 0xFFFFFFFF is a broadcast. */
  void (*send)(void* user, uint32_t to, uint16_t to_port, uint16_t port, const uint8_t* data,
               uint32_t len);
  /* The game registered (1) or unregistered (0) a System Link session key: it created or joined a
   * match, or left one. May be NULL. */
  void (*session_key)(void* user, int registered);
} GeSyslinkTransport;

/* ---- A page of the plugin's own in the game's menu (Help & Options > Online Settings) ------------
 * rows() fills up to `max` rows each frame the page is shown; strings must stay valid until the next
 * rows() call. A press on an ACTION row calls act(user, row.action). A FIELD row is a text the player
 * types (keyboard): pressed, it shows `value` with a cursor; Enter ends it and calls
 * field_set(user, row.action, text), Esc ends it unchanged. The game adds the page's Done row. A line
 * holds about 38 characters; ten rows fit at full spacing, more are drawn closer (at most 16). */
enum {
  GE_ROW_HEADER = 0, /* a title line */
  GE_ROW_INFO = 1,   /* label, and value on the right if set */
  GE_ROW_WARN = 2,   /* label, shown as a warning */
  GE_ROW_ACTION = 3, /* label (and value), pressable */
  GE_ROW_FIELD = 4   /* label, and the text in value: pressable, typed (flags, max_len) */
};
/* FIELD rows: what the keyboard lets in. 0: letters, digits, space, . - _ */
enum {
  GE_FIELD_DIGITS = 1,   /* digits only */
  GE_FIELD_PASSWORD = 2, /* shown as dots */
  GE_FIELD_ADDRESS = 4   /* also : and / (a host:port or a URL) */
};
typedef struct GePluginRow {
  int kind;
  const char* label;
  const char* value; /* NULL: none */
  int action;        /* ACTION and FIELD rows: passed to act() / field_set() */
  int flags;         /* FIELD rows: GE_FIELD_* */
  int max_len;       /* FIELD rows: the most characters; 0: 32 */
} GePluginRow;

typedef struct GePluginPage {
  uint32_t size; /* sizeof(GePluginPage) */
  void* user;
  const char* entry; /* the row on Online Settings that opens the page, e.g. "Online Play" */
  int (*rows)(void* user, GePluginRow* out, int max);
  void (*act)(void* user, int action);
  /* A FIELD row's new text (UTF-8). May be NULL when the page has no FIELD rows. */
  void (*field_set)(void* user, int action, const char* text);
} GePluginPage;

/* ---- Online matches in the Multiplayer menu ------------------------------------------------------
 * online_set() adds a row under "LAN or Virtual LAN", named `entry`, that opens the same Create Match /
 * Join Match page. The plugin finds the players; the game still makes and joins the match itself, over
 * the plugin's System Link transport:
 *   Create Match: host(), and once state() is IN the game creates its match;
 *   Join Match:   matches() is listed; the one picked is join()ed, and once state() is IN the game
 *                 looks for the host's match and joins it.
 * The transport must be active while state() is IN. leave() is called when the player goes back.
 * All of it runs on the game's menu thread, every frame while shown: return quickly, never block. */
enum {
  GE_ONLINE_OFF = 0,   /* not possible now: the text says why */
  GE_ONLINE_READY = 1, /* can host or join; a text here is why the last host() or join() failed */
  GE_ONLINE_BUSY = 2,  /* from the host() or join() call until it is IN, or failed */
  GE_ONLINE_IN = 3     /* hosting, or joined and the host can be reached */
};
typedef struct GeOnlineMatch {
  uint32_t id;
  char host[32]; /* the host's name, UTF-8 */
  int players, max_players;
} GeOnlineMatch;
typedef struct GePluginOnline {
  uint32_t size; /* sizeof(GePluginOnline) */
  void* user;
  const char* entry; /* at most 24 characters */
  /* GE_ONLINE_*, and a line for the player in text ("" for none). */
  int (*state)(void* user, char* text, uint32_t text_size);
  /* The open matches; their count, or -1 while they were not read yet. */
  int (*matches)(void* user, GeOnlineMatch* out, int max);
  void (*host)(void* user);
  void (*join)(void* user, uint32_t id);
  void (*leave)(void* user);
} GePluginOnline;

typedef struct GePluginApi {
  uint32_t size;    /* sizeof(GePluginApi) of the running game */
  uint32_t version; /* GE_PLUGIN_API_VERSION of the running game */

  /* Who is running. */
  const char* port_version; /* the game's version, e.g. "0.9.8d" */
  const char* title_id;     /* "584108A9" */
  const char* game_build;   /* SHA-256 (hex) of the game's default.xex: choose address tables by it */
  int instance;             /* --instance N, 0 when not given */

  /* The plugin's own folders (UTF-8, no trailing slash): its mod folder, and a folder of its own
   * for data that belongs to this player (inside the game's saves folder, per instance). */
  const char* (*mod_dir)(GePlugin* self);
  const char* (*data_dir)(GePlugin* self);
  const char* (*mod_name)(GePlugin* self);

  /* The game's log. */
  void (*log)(GePlugin* self, int level, const char* text);

  /* Settings of the plugin's own, in <saves>/mod-settings/<mod>.ini. get returns 1 when the key is
   * set (copied to out, NUL-terminated), 0 when not. */
  int (*setting_get)(GePlugin* self, const char* key, char* out, uint32_t out_size);
  void (*setting_set)(GePlugin* self, const char* key, const char* value);

  /* System Link. One plugin owns the transport: the first that sets it. NULL clears it. Returns 1
   * when set. deliver() hands the game a packet for its socket on `port`, any thread; 0 when the game
   * has no socket there. lan_address() is this copy's LAN address. */
  int (*syslink_set)(GePlugin* self, const GeSyslinkTransport* transport);
  int (*syslink_deliver)(uint16_t port, uint32_t from, uint16_t from_port, const uint8_t* data,
                         uint32_t len);
  uint32_t (*lan_address)(void);

  /* The player name the game shows (ge_username), and a way to change it. */
  const char* (*player_name)(void);
  void (*set_player_name)(const char* name);

  /* A page of the plugin's own; NULL removes it. */
  int (*page_set)(GePlugin* self, const GePluginPage* page);

  /* Called once when the game closes, on any thread, before the process ends. */
  void (*on_exit)(GePlugin* self, void (*fn)(void* user), void* user);

  /* Locks the player name to `name` (the player's online gamertag, say; at most 15 characters are
   * shown): the game plays under it, and its menus show it without letting it be changed. NULL lets
   * go: the player's own name again. One plugin holds the lock: the first. Any thread; the game takes
   * the change at its next input poll. */
  void (*lock_player_name)(GePlugin* self, const char* name);

  /* Online matches in the Multiplayer menu (above); NULL removes them. One plugin has the row: the
   * first. Returns 1 when set. */
  int (*online_set)(GePlugin* self, const GePluginOnline* online);
} GePluginApi;

#define GE_PLUGIN_HAS(api, field) \
  ((api)->size >= offsetof(GePluginApi, field) + sizeof(((GePluginApi*)0)->field))

typedef int (*GePluginInitFn)(const GePluginApi* api, uint32_t api_version, GePlugin* self,
                              const char** message);

#ifdef __cplusplus
}
#endif

#endif /* GE_PLUGIN_H */
