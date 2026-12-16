// Mods: native plugins (src/plugin/ge_plugin.h, docs/PLUGIN-ABI.md).
//
// A mod is a folder <game folder>/mods/<mod>; its plugins are the .dll (Windows) or .so (Linux)
// files in <mod>/plugin. Enabled mods (ge.toml `mods`, --mods, GE_MODS; they add up; none chosen:
// every installed one; "none": no mod) are loaded
// once, from OnPreSetup: after ge.toml, before the game's first instruction, so a mod's System Link
// transport is set before the game opens a socket. The game itself never goes online: a mod that
// wants to, does it on its own sockets through the System Link transport (ge_syslink.h).

#include "ge_plugins.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/kernel/xam/ge_online_control.h>
#include <rex/kernel/xam/ge_syslink.h>
#include <rex/logging.h>

#include "ge_paths.h"
#include "ge_version_rc.h"
#include "plugin/ge_plugin.h"

#if defined(_WIN32)
#include "ge_win32_compat.h"
#include <shellapi.h>  // CommandLineToArgvW
#else
#include <dlfcn.h>
#endif

REXCVAR_DEFINE_STRING(mods, "", "Mods",
                      "Mods to load, comma-separated folder names under <game folder>/mods. Empty: every installed "
                      "mod. none: no mod");
REXCVAR_DEFINE_INT32(instance, 0, "Mods",
                     "One of several copies of the game on this PC (1-8): its own saves, settings "
                     "and mod data, System Link on 127.0.0.N. Command line only");

namespace ge {
void ApplyPlayerName(const std::string& requested);  // ge_hooks.cpp

// Read before ge.toml (the saves folder depends on it), so from the command line itself.
int Instance() {
  static const int n = [] {
    std::vector<std::string> args;
#if defined(_WIN32)
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
      for (int i = 1; i < argc; ++i) {
        std::string a;
        for (const wchar_t* p = argv[i]; *p; ++p) a.push_back(*p < 128 ? char(*p) : '?');
        args.push_back(a);
      }
      LocalFree(argv);
    }
#else
    std::ifstream f("/proc/self/cmdline", std::ios::binary);
    std::string a;
    bool first = true;
    for (char c; f.get(c);) {
      if (c) {
        a.push_back(c);
      } else {
        if (!first) args.push_back(a);
        first = false;
        a.clear();
      }
    }
#endif
    int v = 0;
    for (size_t i = 0; i < args.size(); ++i) {
      const std::string& a = args[i];
      if (a.rfind("--instance=", 0) == 0) v = std::atoi(a.c_str() + 11);
    }
    if (v == 0) {
      if (const char* e = std::getenv("GE_INSTANCE")) v = std::atoi(e);
    }
    return std::clamp(v, 0, 8);
  }();
  return n;
}
}  // namespace ge

struct GePlugin {
  std::string mod;            // folder name
  std::filesystem::path dir;  // <game>/mods/<mod>
  std::filesystem::path file;
  std::string dir_utf8, data_dir_utf8;
  void* lib = nullptr;
  std::mutex settings_mutex;
  std::map<std::string, std::string> settings;
  std::optional<GePluginPage> page;
  std::vector<std::pair<void (*)(void*), void*>> exit_hooks;
  int page_id = 0;
};

namespace ge::plugins {
namespace {

std::mutex g_mutex;  // the list, pages and transport owner
std::vector<std::unique_ptr<GePlugin>> g_plugins;
GePlugin* g_syslink_owner = nullptr;
GeSyslinkTransport g_transport{};
GePlugin* g_online_owner = nullptr;
GePluginOnline g_online{};
std::string g_game_build;
int g_next_page_id = 1;
GePluginApi g_api{};

std::string Utf8(const std::filesystem::path& p) {
  const auto u = p.u8string();
  return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

bool ValidModName(const std::string& s) {
  if (s.empty() || s.size() > 32) return false;
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  }
  return true;
}

// ---- SHA-256 (FIPS 180-4), for game_build ----
struct Sha256 {
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  uint8_t buf[64];
  size_t used = 0;
  uint64_t bits = 0;
  static uint32_t R(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void Block(const uint8_t* p) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = uint32_t(p[i * 4]) << 24 | uint32_t(p[i * 4 + 1]) << 16 | uint32_t(p[i * 4 + 2]) << 8 |
             p[i * 4 + 3];
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = R(w[i - 15], 7) ^ R(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = R(w[i - 2], 17) ^ R(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t t1 = hh + (R(e, 6) ^ R(e, 11) ^ R(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      const uint32_t t2 = (R(a, 2) ^ R(a, 13) ^ R(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  void Update(const uint8_t* p, size_t n) {
    bits += uint64_t(n) * 8;
    while (n) {
      const size_t take = std::min(n, 64 - used);
      std::memcpy(buf + used, p, take);
      used += take; p += take; n -= take;
      if (used == 64) { Block(buf); used = 0; }
    }
  }
  std::string Hex() {
    const uint64_t total = bits;
    const uint8_t pad = 0x80;
    Update(&pad, 1);
    const uint8_t zero = 0;
    while (used != 56) Update(&zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = uint8_t(total >> (56 - 8 * i));
    std::memcpy(buf + 56, len, 8);
    Block(buf);
    char out[65];
    for (int i = 0; i < 8; ++i) std::snprintf(out + i * 8, 9, "%08x", h[i]);
    return out;
  }
};

std::string HashFile(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return {};
  Sha256 s;
  std::vector<char> chunk(1 << 20);
  while (f) {
    f.read(chunk.data(), std::streamsize(chunk.size()));
    s.Update(reinterpret_cast<const uint8_t*>(chunk.data()), size_t(f.gcount()));
  }
  return s.Hex();
}

// ---- settings: <saves>/mod-settings/<mod>.ini, key=value lines ----
std::filesystem::path SettingsPath(const GePlugin* p) {
  return ge::UserDataRoot() / "mod-settings" / (p->mod + ".ini");
}
void LoadSettings(GePlugin* p) {
  std::ifstream f(SettingsPath(p));
  for (std::string line; std::getline(f, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto eq = line.find('=');
    if (line.empty() || line[0] == '#' || line[0] == ';' || eq == std::string::npos) continue;
    p->settings[line.substr(0, eq)] = line.substr(eq + 1);
  }
}
void SaveSettings(GePlugin* p) {
  std::error_code ec;
  std::filesystem::create_directories(SettingsPath(p).parent_path(), ec);
  std::ofstream f(SettingsPath(p), std::ios::binary | std::ios::trunc);
  for (const auto& [k, v] : p->settings) f << k << '=' << v << '\n';
}

// ---- the API table ----
const char* ApiModDir(GePlugin* self) { return self ? self->dir_utf8.c_str() : ""; }
const char* ApiDataDir(GePlugin* self) { return self ? self->data_dir_utf8.c_str() : ""; }
const char* ApiModName(GePlugin* self) { return self ? self->mod.c_str() : ""; }

void ApiLog(GePlugin* self, int level, const char* text) {
  const char* mod = self ? self->mod.c_str() : "?";
  if (!text) text = "";
  switch (level) {
    case GE_LOG_DEBUG: REXLOG_DEBUG("[mod {}] {}", mod, text); break;
    case GE_LOG_WARN: REXLOG_WARN("[mod {}] {}", mod, text); break;
    case GE_LOG_ERROR: REXLOG_ERROR("[mod {}] {}", mod, text); break;
    default: REXLOG_INFO("[mod {}] {}", mod, text); break;
  }
}

int ApiSettingGet(GePlugin* self, const char* key, char* out, uint32_t out_size) {
  if (!self || !key) return 0;
  std::lock_guard<std::mutex> lock(self->settings_mutex);
  auto it = self->settings.find(key);
  if (it == self->settings.end()) return 0;
  if (out && out_size) {
    const size_t n = std::min<size_t>(it->second.size(), out_size - 1);
    std::memcpy(out, it->second.data(), n);
    out[n] = '\0';
  }
  return 1;
}

void ApiSettingSet(GePlugin* self, const char* key, const char* value) {
  if (!self || !key || !*key || std::strchr(key, '=') || std::strchr(key, '\n')) return;
  std::lock_guard<std::mutex> lock(self->settings_mutex);
  std::string v = value ? value : "";
  v.erase(std::remove(v.begin(), v.end(), '\n'), v.end());
  self->settings[key] = v;
  SaveSettings(self);
}

// The transport's C callbacks behind the runtime's SyslinkTransport.
// Each copies the transport under the lock and calls it outside, so a plugin's callback may use
// the API itself.
bool TActive(void*) {
  GeSyslinkTransport t;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_syslink_owner) return false;
    t = g_transport;
  }
  return t.active && t.active(t.user) != 0;
}
uint32_t TAddress(void*) {
  GeSyslinkTransport t;
  { std::lock_guard<std::mutex> lock(g_mutex); t = g_transport; }
  return t.title_address ? t.title_address(t.user) : 0;
}
void TOpened(void*, uint16_t port) {
  GeSyslinkTransport t;
  { std::lock_guard<std::mutex> lock(g_mutex); t = g_transport; }
  if (t.opened) t.opened(t.user, port);
}
void TClosed(void*, uint16_t port) {
  GeSyslinkTransport t;
  { std::lock_guard<std::mutex> lock(g_mutex); t = g_transport; }
  if (t.closed) t.closed(t.user, port);
}
void TSend(void*, uint32_t to, uint16_t to_port, uint16_t port, const uint8_t* data, uint32_t len) {
  GeSyslinkTransport t;
  { std::lock_guard<std::mutex> lock(g_mutex); t = g_transport; }
  if (t.send) t.send(t.user, to, to_port, port, data, len);
}
void TKey(void*, bool registered) {
  GeSyslinkTransport t;
  { std::lock_guard<std::mutex> lock(g_mutex); t = g_transport; }
  if (t.session_key) t.session_key(t.user, registered ? 1 : 0);
}

int ApiSyslinkSet(GePlugin* self, const GeSyslinkTransport* transport) {
  if (!self) return 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_syslink_owner && g_syslink_owner != self) {
      REXLOG_WARN("[mods] {} asked for System Link, but {} already carries it", self->mod,
                  g_syslink_owner->mod);
      return 0;
    }
    if (!transport) {
      g_syslink_owner = nullptr;
      g_transport = {};
    } else {
      if (transport->size < offsetof(GeSyslinkTransport, session_key) || !transport->active ||
          !transport->send)
        return 0;
      g_transport = {};
      std::memcpy(&g_transport, transport, std::min<size_t>(transport->size, sizeof(g_transport)));
      g_transport.size = sizeof(g_transport);
      g_syslink_owner = self;
    }
  }
  if (!transport) {
    rex::kernel::xam::SetSyslinkTransport(nullptr);
    return 1;
  }
  rex::kernel::xam::SyslinkTransport rt{};
  rt.active = TActive;
  rt.title_address = TAddress;
  rt.opened = TOpened;
  rt.closed = TClosed;
  rt.send = TSend;
  rt.session_key = TKey;
  rex::kernel::xam::SetSyslinkTransport(&rt);
  REXLOG_INFO("[mods] {} carries System Link while it is active", self->mod);
  return 1;
}

int ApiSyslinkDeliver(uint16_t port, uint32_t from, uint16_t from_port, const uint8_t* data,
                      uint32_t len) {
  return rex::kernel::xam::SyslinkDeliver(port, from, from_port, data, len) ? 1 : 0;
}

uint32_t ApiLanAddress() { return rex::kernel::xam::GeLanAddressInUse(); }

// The locked player name (lock_player_name): its owner and the name, "" when none. Applied to the
// game on its own thread (ApplyNameLock), as the menus apply a new name.
GePlugin* g_name_owner = nullptr;
std::string g_locked_name;
std::atomic<bool> g_name_lock_changed{false};

const char* ApiPlayerName() {
  static thread_local std::string name;
  name = LockedPlayerName();
  if (name.empty()) name = rex::cvar::GetFlagByName("ge_username");
  return name.c_str();
}
void ApiSetPlayerName(const char* name) {
  if (!name || !LockedPlayerName().empty()) return;
  ge::ApplyPlayerName(name);
}

void ApiLockPlayerName(GePlugin* self, const char* name) {
  if (!self) return;
  std::string want = name ? std::string(name).substr(0, 15) : std::string();
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_name_owner && g_name_owner != self) {
      REXLOG_WARN("[mods] {} asked to lock the player name, but {} holds it", self->mod, g_name_owner->mod);
      return;
    }
    if (want == g_locked_name) return;
    g_name_owner = want.empty() ? nullptr : self;
    g_locked_name = want;
  }
  if (want.empty()) REXLOG_INFO("[mods] {} let go of the player name", self->mod);
  else REXLOG_INFO("[mods] {} locked the player name to '{}'", self->mod, want);
  g_name_lock_changed.store(true);
}

int ApiPageSet(GePlugin* self, const GePluginPage* page) {
  if (!self) return 0;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!page) {
    self->page.reset();
    return 1;
  }
  if (page->size < offsetof(GePluginPage, act) + sizeof(page->act) || !page->rows || !page->entry)
    return 0;
  GePluginPage copy{};
  std::memcpy(&copy, page, std::min<size_t>(page->size, sizeof(copy)));
  self->page = copy;
  if (!self->page_id) self->page_id = g_next_page_id++;
  return 1;
}

int ApiOnlineSet(GePlugin* self, const GePluginOnline* online) {
  if (!self) return 0;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_online_owner && g_online_owner != self) {
    REXLOG_WARN("[mods] {} asked for the online matches, but {} has them", self->mod,
                g_online_owner->mod);
    return 0;
  }
  if (!online) {
    g_online_owner = nullptr;
    g_online = {};
    return 1;
  }
  if (online->size < offsetof(GePluginOnline, leave) + sizeof(online->leave) || !online->entry ||
      !*online->entry || !online->state || !online->matches || !online->host || !online->join ||
      !online->leave)
    return 0;
  g_online = {};
  std::memcpy(&g_online, online, std::min<size_t>(online->size, sizeof(g_online)));
  g_online_owner = self;
  REXLOG_INFO("[mods] {} adds '{}' to the Multiplayer menu", self->mod, online->entry);
  return 1;
}

std::optional<GePluginOnline> Online() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_online_owner) return std::nullopt;
  return g_online;
}

void ApiOnExit(GePlugin* self, void (*fn)(void*), void* user) {
  if (!self || !fn) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  self->exit_hooks.emplace_back(fn, user);
}

void BuildApi() {
  g_api = {};
  g_api.size = sizeof(GePluginApi);
  g_api.version = GE_PLUGIN_API_VERSION;
  g_api.port_version = GE_VERSION_STR;
  g_api.title_id = "584108A9";
  g_api.game_build = g_game_build.c_str();
  g_api.instance = ge::Instance();
  g_api.mod_dir = ApiModDir;
  g_api.data_dir = ApiDataDir;
  g_api.mod_name = ApiModName;
  g_api.log = ApiLog;
  g_api.setting_get = ApiSettingGet;
  g_api.setting_set = ApiSettingSet;
  g_api.syslink_set = ApiSyslinkSet;
  g_api.syslink_deliver = ApiSyslinkDeliver;
  g_api.lan_address = ApiLanAddress;
  g_api.player_name = ApiPlayerName;
  g_api.set_player_name = ApiSetPlayerName;
  g_api.page_set = ApiPageSet;
  g_api.on_exit = ApiOnExit;
  g_api.lock_player_name = ApiLockPlayerName;
  g_api.online_set = ApiOnlineSet;
}

// ---- loading ----
void* OpenLibrary(const std::filesystem::path& p, std::string& error) {
#if defined(_WIN32)
  HMODULE h = LoadLibraryExW(p.wstring().c_str(), nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (!h) error = "Windows error " + std::to_string(GetLastError());
  return h;
#else
  void* h = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h) error = dlerror() ? dlerror() : "dlopen failed";
  return h;
#endif
}
void* Symbol(void* lib, const char* name) {
#if defined(_WIN32)
  return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
  return dlsym(lib, name);
#endif
}
void CloseLibrary(void* lib) {
#if defined(_WIN32)
  FreeLibrary(static_cast<HMODULE>(lib));
#else
  dlclose(lib);
#endif
}

std::vector<std::string> EnabledMods() {
  std::vector<std::string> out;
  auto add_list = [&](const std::string& list) {
    std::stringstream ss(list);
    for (std::string m; std::getline(ss, m, ',');) {
      m.erase(0, m.find_first_not_of(" \t"));
      m.erase(m.find_last_not_of(" \t") + 1);
      if (m.empty()) continue;
      if (!ValidModName(m)) {
        REXLOG_WARN("[mods] '{}' is not a mod name (a-z 0-9 - _, up to 32): skipped", m);
        continue;
      }
      if (std::find(out.begin(), out.end(), m) == out.end()) out.push_back(m);
    }
  };
  const std::string chosen = REXCVAR_GET(mods);
  const char* env = std::getenv("GE_MODS");
  // "none": no mod at all, whatever is installed.
  if (chosen == "none" || (env && std::string(env) == "none")) return {};
  add_list(chosen);
  if (env) add_list(env);
  // Nothing chosen: every installed mod (a folder under mods/ with a plugin folder), in name order,
  // so a mod extracted into mods/ plays without editing ge.toml.
  if (out.empty() && chosen.empty() && !env) {
    std::error_code ec;
    std::vector<std::string> found;
    for (const auto& e : std::filesystem::directory_iterator(ge::DataRoot() / "mods", ec)) {
      const std::string name = Utf8(e.path().filename());
      if (e.is_directory() && ValidModName(name) && std::filesystem::is_directory(e.path() / "plugin", ec))
        found.push_back(name);
    }
    std::sort(found.begin(), found.end());
    for (const auto& m : found) out.push_back(m);
    if (!out.empty()) REXLOG_INFO("[mods] none chosen in ge.toml: loading the {} installed", out.size());
  }
  return out;
}

}  // namespace

void LoadEnabled() {
  static bool done = false;
  if (done) return;
  done = true;
  // One of several copies on this PC: System Link on its own loopback address unless ge.toml
  // names one.
  if (ge::Instance() > 0 && rex::cvar::GetFlagByName("net_address").empty()) {
    rex::cvar::SetFlagByName("net_address", "127.0.0." + std::to_string(ge::Instance()));
    REXLOG_INFO("[mods] instance {}: System Link on 127.0.0.{}", ge::Instance(), ge::Instance());
  }
  const auto mods = EnabledMods();
  if (mods.empty()) return;
  g_game_build = HashFile(ge::DataRoot() / "assets" / "default.xex");
  BuildApi();
  const auto root = ge::DataRoot() / "mods";
#if defined(_WIN32)
  const char* ext = ".dll";
#else
  const char* ext = ".so";
#endif
  int loaded = 0, declined = 0, failed = 0;
  for (const auto& mod : mods) {
    const auto plugin_dir = root / mod / "plugin";
    std::error_code ec;
    if (!std::filesystem::is_directory(plugin_dir, ec)) {
      REXLOG_WARN("[mods] {}: no folder {}", mod, Utf8(plugin_dir));
      ++failed;
      continue;
    }
    std::vector<std::filesystem::path> files;
    for (const auto& e : std::filesystem::directory_iterator(plugin_dir, ec)) {
      if (e.is_regular_file() && e.path().extension() == ext) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
      if (g_plugins.size() >= 16) {
        REXLOG_WARN("[mods] more than 16 plugins: {} not loaded", Utf8(file));
        break;
      }
      auto p = std::make_unique<GePlugin>();
      p->mod = mod;
      p->dir = root / mod;
      p->file = file;
      p->dir_utf8 = Utf8(p->dir);
      const auto data_dir = ge::UserDataRoot() / "mod-data" / mod;
      std::filesystem::create_directories(data_dir, ec);
      p->data_dir_utf8 = Utf8(data_dir);
      LoadSettings(p.get());
      std::string error;
      p->lib = OpenLibrary(file, error);
      if (!p->lib) {
        REXLOG_ERROR("[mods] {}: {} could not be loaded ({})", mod, Utf8(file.filename()), error);
        ++failed;
        continue;
      }
      auto init = reinterpret_cast<GePluginInitFn>(Symbol(p->lib, "ge_plugin_init"));
      if (!init) {
        REXLOG_ERROR("[mods] {}: {} has no ge_plugin_init", mod, Utf8(file.filename()));
        CloseLibrary(p->lib);
        ++failed;
        continue;
      }
      GePlugin* raw = p.get();
      {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_plugins.push_back(std::move(p));
      }
      const char* message = nullptr;
      const int rc = init(&g_api, GE_PLUGIN_API_VERSION, raw, &message);
      if (rc != 0) {
        REXLOG_WARN("[mods] {}: {} declined ({}): {}", mod, Utf8(file.filename()), rc,
                    message ? message : "no reason given");
        // Undo what it set up before declining.
        ApiSyslinkSet(raw, nullptr);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_online_owner == raw) g_online_owner = nullptr;
        CloseLibrary(raw->lib);
        g_plugins.erase(std::find_if(g_plugins.begin(), g_plugins.end(),
                                     [raw](const auto& q) { return q.get() == raw; }));
        ++declined;
        continue;
      }
      REXLOG_INFO("[mods] {}: {} loaded", mod, Utf8(file.filename()));
      ++loaded;
    }
  }
  REXLOG_INFO("[mods] {} plugin(s) loaded, {} declined, {} failed (game build {})", loaded,
              declined, failed, g_game_build.empty() ? "unknown" : g_game_build.substr(0, 16));
}

void RunExitHooks() {
  static std::atomic<bool> ran{false};
  if (ran.exchange(true)) return;
  std::vector<std::pair<void (*)(void*), void*>> hooks;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto& p : g_plugins)
      hooks.insert(hooks.end(), p->exit_hooks.begin(), p->exit_hooks.end());
  }
  for (const auto& [fn, user] : hooks) fn(user);
}

std::string OnlineEntry() {
  const auto o = Online();
  return o ? std::string(o->entry).substr(0, 24) : std::string();
}
int OnlineState(std::string& text) {
  text.clear();
  const auto o = Online();
  if (!o) return GE_ONLINE_OFF;
  char buf[256] = "";
  const int state = o->state(o->user, buf, sizeof(buf));
  buf[sizeof(buf) - 1] = 0;
  text = buf;
  return state;
}
bool OnlineMatches(std::vector<OnlineMatch>& out) {
  out.clear();
  const auto o = Online();
  if (!o) return false;
  std::array<GeOnlineMatch, 16> m{};
  const int n = o->matches(o->user, m.data(), int(m.size()));
  for (int i = 0; i < std::min(n, int(m.size())); ++i) {
    m[i].host[sizeof(m[i].host) - 1] = 0;
    out.push_back({m[i].id, m[i].host, m[i].players, m[i].max_players});
  }
  return n >= 0;
}
void OnlineHost() { if (const auto o = Online()) o->host(o->user); }
void OnlineJoin(uint32_t id) { if (const auto o = Online()) o->join(o->user, id); }
void OnlineLeave() { if (const auto o = Online()) o->leave(o->user); }
uint32_t TransportAddress() { return TActive(nullptr) ? TAddress(nullptr) : 0; }

std::vector<PageEntry> Pages() {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<PageEntry> out;
  for (const auto& p : g_plugins) {
    if (p->page) out.push_back({p->page_id, p->page->entry ? p->page->entry : p->mod});
  }
  return out;
}

std::vector<PageRow> PageRows(int id) {
  std::optional<GePluginPage> page;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto& p : g_plugins)
      if (p->page && p->page_id == id) page = p->page;
  }
  std::vector<PageRow> out;
  if (!page) return out;
  std::array<GePluginRow, 16> rows{};
  const int n = std::clamp(page->rows(page->user, rows.data(), int(rows.size())), 0,
                           int(rows.size()));
  for (int i = 0; i < n; ++i) {
    PageRow r;
    r.kind = rows[i].kind;
    r.label = rows[i].label ? rows[i].label : "";
    r.value = rows[i].value ? rows[i].value : "";
    r.action = rows[i].action;
    r.flags = rows[i].flags;
    r.max_len = rows[i].max_len > 0 ? std::min(rows[i].max_len, 64) : 32;
    if (r.kind == GE_ROW_FIELD && !page->field_set) r.kind = GE_ROW_INFO;
    out.push_back(std::move(r));
  }
  return out;
}

namespace {
std::optional<GePluginPage> FindPage(int id) {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (const auto& p : g_plugins)
    if (p->page && p->page_id == id) return p->page;
  return std::nullopt;
}
}  // namespace

void PageAct(int id, int action) {
  const auto page = FindPage(id);
  if (page && page->act) page->act(page->user, action);
}

void PageFieldSet(int id, int action, const std::string& text) {
  const auto page = FindPage(id);
  if (page && page->field_set) page->field_set(page->user, action, text.c_str());
}

std::string LockedPlayerName() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_locked_name;
}

void ApplyNameLock() {
  if (!g_name_lock_changed.exchange(false)) return;
  const std::string locked = LockedPlayerName();
  ge::ApplyPlayerName(locked.empty() ? rex::cvar::GetFlagByName("ge_username") : locked);
}

}  // namespace ge::plugins
