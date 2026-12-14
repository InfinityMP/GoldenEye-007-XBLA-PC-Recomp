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
};
struct PageEntry {
  int id = 0;
  std::string entry;  // the row that opens the page
};
std::vector<PageEntry> Pages();
std::vector<PageRow> PageRows(int id);
void PageAct(int id, int action);

}  // namespace ge::plugins

namespace ge {
// --instance N (also GE_INSTANCE): one of several copies on this PC. 0 when not given. Each
// instance keeps its own saves, settings and mod data, and plays System Link on 127.0.0.N.
int Instance();
}  // namespace ge
