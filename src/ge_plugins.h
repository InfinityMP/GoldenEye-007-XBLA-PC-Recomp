// Mods: native plugins loaded from <game folder>/mods/<mod>/plugin (src/plugin/ge_plugin.h,
// docs/PLUGIN-ABI.md).
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace ge::plugins {

// Loads every enabled mod's plugins (ge.toml `mods`, --mods, GE_MODS). Once, after ge.toml is
// loaded and before the game runs.
void LoadEnabled();

// Runs the plugins' on_exit callbacks, once. Every path that ends the process calls it.
void RunExitHooks();

// A plugin's page in Help & Options > Online Settings.
struct PageRow {
  int kind = 0;  // GE_ROW_*
  std::string label, value;
  int action = 0;
  int flags = 0, max_len = 0;  // FIELD rows
};
struct PageEntry {
  int id = 0;
  std::string entry;  // the row that opens the page
};
std::vector<PageEntry> Pages();
std::vector<PageRow> PageRows(int id);
void PageAct(int id, int action);
void PageFieldSet(int id, int action, const std::string& text);

// The player name a mod locked (its online gamertag), "" when none: the menus show it and do not
// let the name be changed. Any thread.
std::string LockedPlayerName();
// The game's thread, each input poll: a lock taken or let go since applies to the game's name.
void ApplyNameLock();

}  // namespace ge::plugins

namespace ge {
// --instance N (also GE_INSTANCE): one of several copies on this PC. 0 when not given. Each
// instance keeps its own saves, settings and mod data, and plays System Link on 127.0.0.N.
int Instance();
}  // namespace ge
