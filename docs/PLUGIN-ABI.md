# Plugin API

Mods can add native code to the game: a plugin is a library the game loads at start. The API is a plain C
header, [`src/plugin/ge_plugin.h`](../src/plugin/ge_plugin.h), so a plugin can be written in C, C++, Rust or
anything else that exports a C function. The game itself never goes online. A mod that wants to carry System
Link somewhere else does so with the System Link transport below, on sockets of its own.

## Installing and enabling a mod

    <game folder>/mods/<mod>/plugin/<anything>.dll     (Windows)
    <game folder>/mods/<mod>/plugin/<anything>.so      (Linux)

`<game folder>` is the folder with `assets` (`resources` in a release). A mod name is 1-32 of `a-z 0-9 - _`.
A mod is loaded when it is enabled in any of these, which add up:

- `mods = "<mod>,<mod>"` in `ge.toml`
- `--mods=<mod>,<mod>` on the command line
- the `GE_MODS` environment variable

When none of them names a mod, every installed mod is loaded (each folder under `mods/` with a `plugin`
folder, in name order), so a mod extracted into `mods/` plays as it is. `mods = "none"` (or `GE_MODS=none`)
loads no mod at all.

Every plugin of an enabled mod is loaded once, after `ge.toml` and before the game's first instruction. The
log says what happened: `[mods] <mod>: <file> loaded`, `declined (<code>): <why>`, or why it failed, then one
summary line.

## The entry point

```c
#include "plugin/ge_plugin.h"

GE_PLUGIN_EXPORT int ge_plugin_init(const GePluginApi* api, uint32_t api_version,
                                    GePlugin* self, const char** message) {
  if (!GE_PLUGIN_HAS(api, on_exit)) { *message = "this game is too old"; return 1; }
  /* keep api and self; set up */
  return 0;   /* nonzero declines: the library is unloaded and *message is logged */
}
```

`GePlugin* self` names the plugin in every call that acts for it. The table only grows: fields are never
reordered or removed, and a plugin checks `GE_PLUGIN_HAS(api, field)` before it uses one added after version 1.

| Field | What it is |
| --- | --- |
| `port_version`, `title_id`, `game_build` | the game's version (`0.9.8d`), `584108A9`, and the SHA-256 of `default.xex`. Choose address tables by `game_build`; decline a build you don't know |
| `instance` | `--instance N`, else 0 |
| `mod_dir`, `data_dir`, `mod_name` | the mod's folder; a folder for this player's data (`<saves>/mod-data/<mod>`, per instance) |
| `log` | a line in the game's log, tagged `[mod <name>]` |
| `setting_get`, `setting_set` | the mod's settings, `<saves>/mod-settings/<mod>.ini` |
| `syslink_set`, `syslink_deliver`, `lan_address` | the System Link transport (below) |
| `player_name`, `set_player_name` | the name other players see (Online Settings > Player Name) |
| `lock_player_name` | the name locked to the mod's (an online gamertag): the menus show it and don't let it change; NULL lets go |
| `online_set` | online matches of the mod's own in the Multiplayer menu (below) |
| `page_set` | a page of the mod's own in the game's menu (below) |
| `on_exit` | called once when the game closes, whatever closes it |

## System Link transport

The game plays System Link over UDP. A search is a broadcast on port 1001, and the host answers with a
broadcast. A match is unicast packets on port 1000 to each peer's IPv4, 60 a second, from every player to every
other player (a full mesh). On LAN the runtime carries this on host sockets. A mod sets a `GeSyslinkTransport`
with `syslink_set` to carry it instead. One mod owns the transport: the first that sets it.

While `active()` returns nonzero:

- each of the game's sends calls `send(to, to_port, port, data, len)`. `to == 0xFFFFFFFF` is a broadcast, and
  `port` is the game's own port the packet leaves from;
- the game reads only what the mod hands it with `syslink_deliver(port, from, from_port, data, len)`, from any
  thread. `from` is the address the game will answer to;
- the address the game advertises to others is `title_address()`;
- `opened`/`closed` tell the mod when the game opens and closes its sockets, and `session_key` when it
  creates or joins a match (1) or leaves one (0).

Addresses and ports are in host byte order. Callbacks run on game threads: return quickly and never block.
Switch `active()` only between matches. The game reads its own address again when the transport turns on or off,
or gives another one. With no transport, or an inactive one, System Link is the LAN path,
unchanged.

## Online matches in the Multiplayer menu

`online_set` adds a row (`entry`) under "LAN or Virtual LAN" that opens the same Create Match / Join Match page.
The mod brings the players together, and the game makes and joins the match itself over the mod's System Link
transport. One mod has the row: the first that sets it.

- Create Match calls `host()`. Once `state()` is `GE_ONLINE_IN` the game creates its match.
- Join Match lists `matches()`. The one picked goes to `join(id)`, and once `state()` is `GE_ONLINE_IN` the game
  searches over the transport and joins the host's match.
- `state()` is `GE_ONLINE_BUSY` from the `host()` or `join()` call until it worked or failed. Its text is shown to
  the player: why nothing can be played (`GE_ONLINE_OFF`), or why the last call failed (`GE_ONLINE_READY`).
- `leave()` comes when the player goes back to the page or to Multiplayer Modes.

## A page in the menu

`page_set` adds a row (`entry`) to Help & Options > Online Settings that opens the mod's page. Each frame the
page is shown, `rows()` fills up to 16 rows: `GE_ROW_HEADER`, `GE_ROW_INFO` (label and an optional value),
`GE_ROW_WARN`, `GE_ROW_ACTION` (pressable: `act(user, action)`), and `GE_ROW_FIELD` (a text the player types:
`value` is the text, `flags` say what the keyboard lets in, `GE_FIELD_DIGITS`, `GE_FIELD_PASSWORD`,
`GE_FIELD_ADDRESS`; Enter calls `field_set(user, action, text)`, Esc leaves it). The game adds Done. A line holds
about 38 characters, and ten rows fit at full spacing; more are drawn closer.

## Several copies on one PC

`--instance=N` (1-8, or `GE_INSTANCE`) gives a copy its own saves, settings and mod data
(`<saves>/instance-N`), and puts its System Link on `127.0.0.N` unless `ge.toml` names a LAN address. Copies
with different N play each other over LAN with no network at all, and a mod can tell them apart by
`instance`.

## The probe plugin

[`tools/plugin/probe_plugin.c`](../tools/plugin/probe_plugin.c) is a complete small mod. It carries System Link
between copies on one PC over UDP sockets of its own (port P on 20000+P), with a page that shows its counters
and switches it on and off, and a "Probe" row of online matches (copies that host tell the others on UDP 19999). The build puts it in `<build>/mods/probe/plugin`:

    "GoldenEye 007.exe" --instance=1 --mods=probe
    "GoldenEye 007.exe" --instance=2 --mods=probe
