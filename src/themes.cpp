// The community theme catalog (github.com/gcanosa/isekur-themes): index.json and themes/<name>.theme, fetched once per
// session, checked against sha256 and the repo's own rules, installed into ~/.config/isekur/themes (or your theme_dir), updated and removed again.
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>

#include "core.h"
#include "shipped_themes.h"  // SHIPPED_THEMES: from themes/*.theme at build time

bool theme_shipped(const std::string& name) {
    for (const char* n : SHIPPED_THEMES)
        if (name == n) return true;
    return false;
}

bool theme_name_ok(const std::string& n) {
    if (n.size() < 2 || n.size() > 40 || n[0] == '-') return false;
    return n.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos;
}

static std::string theme_config_dir() {
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) return std::string(x) + "/isekur/themes";
    return h && *h ? std::string(h) + "/.config/isekur/themes" : "";
}

// where installs go: a theme_dir of your own, else beside the config. Never the shipped themes' place by itself:
// make uninstall deletes it
std::string theme_user_dir() {
    return theme_dir.empty() || theme_dir == "themes" ? theme_config_dir() : theme_dirs().front();
}

// ---- the rules of isekur-themes/check.py: keep the lists in step with it and with docs/template.theme there ----
static const std::set<std::string> ELEMENTS = {
    "default", "topic", "tabbar", "tab_active", "tab_server", "tab_home", "tab_msg", "tab_hilight", "tab_data", "tab_quiet", "tab_quiet_act",
    "status", "status_hi", "status_info", "status_ok", "status_warn", "status_high", "status_crit", "status_bat", "input", "input_prompt", "set_key", "set_value",
    "timestamp", "separator", "nicklist", "nicklist_title", "nicklist_border", "nicklist_op", "nicklist_voice", "msg_self", "event_marker", "event_marker_mid", "nick_bracket", "nick_bracket_self", "marker", "day", "hilight", "note",
    "hilight_text", "hilight_line", "hilight_bar", "join", "join_text", "part", "part_text", "self_text", "quit", "notice", "action", "info", "event", "error", "menu", "menu_border", "menu_sel", "link", "plugin"};
static const std::set<std::string> ATTRS = {"bold", "italic", "underline", "reverse", "dim"};
static const std::set<std::string> COLOR_NAMES = {"black", "red", "green", "yellow", "blue", "magenta", "cyan", "white", "grey", "gray",
                                                  "orange", "pink", "purple", "brightwhite"};

static bool digits(const std::string& s) { return !s.empty() && s.size() <= 3 && s.find_first_not_of("0123456789") == std::string::npos; }

// false: not a color; hex is the RGB of a #rrggbb one, else -1 (no contrast check for it)
static bool color_ok(const std::string& s, RGB& hex) {
    hex = -1;
    if (s.size() == 7 && s[0] == '#' && s.find_first_not_of("0123456789abcdefABCDEF", 1) == std::string::npos) { hex = parse_color(s); return true; }
    return s == "default" || (digits(s) && atoi(s.c_str()) <= 255) || COLOR_NAMES.count(s);
}

static double contrast(RGB a, RGB b) {
    auto lum = [](RGB c) {
        auto ch = [&](int sh) { double v = (c >> sh & 255) / 255.0; return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
        return 0.2126 * ch(16) + 0.7152 * ch(8) + 0.0722 * ch(0);
    };
    double x = lum(a), y = lum(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

static bool valid_utf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        size_t at = i;
        uint32_t cp = utf8_next(s, i);  // a bad byte comes back as Latin-1: it doesn't encode back to itself
        std::string back;
        utf8_put(back, cp);
        if ((cp >= 0xd800 && cp <= 0xdfff) || s.compare(at, i - at, back) != 0) return false;
    }
    return true;
}

static std::vector<std::string> words(const std::string& s) {
    std::istringstream in(s);
    std::vector<std::string> out;
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

std::string theme_check(const std::string& text) {
    if (text.size() > THEME_MAX) return "larger than 16 KB";
    if (!valid_utf8(text)) return "not UTF-8 text";
    // stricter than ini_parse: a line iSekur would skip is an error here
    std::map<std::string, std::map<std::string, std::string>> ini;
    std::string sec, line;
    bool in_sec = false;
    std::istringstream in(text);
    for (int n = 1; std::getline(in, line); n++) {
        std::string at = "line " + std::to_string(n) + ": ";
        auto trimmed = [](const std::string& s) {
            size_t a = s.find_first_not_of(" \t\r\f\v"), z = s.find_last_not_of(" \t\r\f\v");
            return a == std::string::npos ? std::string() : s.substr(a, z - a + 1);
        };
        line = trimmed(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            if (line.back() != ']') return at + "section name needs a closing ]";
            sec = trimmed(line.substr(1, line.size() - 2)), in_sec = true, ini[sec];
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) return at + "expected key = value";
        if (!in_sec) return at + "key outside a [section]";
        std::string v = line.substr(eq + 1);
        v.erase(std::min({v.find(" ;"), v.find("\t;"), v.size()}));
        ini[sec][trimmed(line.substr(0, eq))] = trimmed(v);
    }
    for (auto& [s, kv] : ini)
        if (s != "colors" && s != "nicks" && s != "layout" && s != "formats") return "unknown section [" + s + "] (use colors, nicks, layout, formats)";
    auto& colors = ini["colors"];
    if (colors.empty()) return "no [colors] section";
    if (!colors.count("default")) return "[colors] default is required";
    for (auto& [k, v] : colors) {
        if (!ELEMENTS.count(k)) return "[colors] " + k + " is not a key iSekur reads";
        std::vector<RGB> cols;
        for (auto& tok : words(v)) {
            if (ATTRS.count(tok)) continue;
            RGB hex;
            if (!color_ok(tok, hex)) return "[colors] " + k + ": '" + tok + "' is not a color";
            cols.push_back(hex);
        }
        if (cols.size() > 2) return "[colors] " + k + ": at most two colors";
        if (k == "default" && cols.size() == 2 && cols[0] >= 0 && cols[1] >= 0 && contrast(cols[0], cols[1]) < 4.5)
            return "[colors] default text doesn't read on its background (needs 4.5:1)";
    }
    auto pal = words(ini["nicks"]["palette"]);
    if (pal.size() > 16) return "[nicks] palette: at most 16 colors";
    for (auto& tok : pal)
        if (RGB hex; !color_ok(tok, hex)) return "[nicks] palette: '" + tok + "' is not a color";
    // the openings and "has joined" stay: replays, logs and the webchat's folding tell these lines by them
    for (auto& [k, v] : ini["formats"]) {
        if (k == "join" && (v.rfind("$nick ", 0) || v.find(" has joined ") == std::string::npos)) return "[formats] join must be \"$nick ... has joined ...\"";
        if (k == "topic" && v.rfind("Topic: ", 0) && v.rfind("Topic (", 0)) return "[formats] topic must start with \"Topic: \" or \"Topic (\"";
        if (k != "join" && k != "topic" && k != "topic_set" && k != "created" && k != "status" && k != "prompt" && k != "whois") return "[formats] " + k + " is not a key iSekur reads";
    }
    for (auto& [k, v] : ini["layout"]) {
        if (k == "nicklist_width" || k == "tab_bar_width" || k == "nick_width") {
            if (!digits(v)) return "[layout] " + k + " must be a whole number";
        } else if (k == "font_size") {
            if (!digits(v) || v.size() > 2 || std::stoi(v) < 8 || std::stoi(v) > 40) return "[layout] font_size must be a whole number from 8 to 40";
        } else if (k == "frame_radius" || k == "frame_gap") {
            if (!digits(v) || v.size() > 2 || std::stoi(v) > 24) return "[layout] " + k + " must be a whole number from 0 to 24";
        } else if (k == "nicklist" || k == "nicklist_groups" || k == "tabbar" || k == "topicbar" || k == "mirc_colors" || k == "frame_shadow" || k == "crt") {
            if (v != "on" && v != "off") return "[layout] " + k + " must be on or off";
        } else if (k == "tab_bar_position") {
            if (v != "top" && v != "left" && v != "right") return "[layout] tab_bar_position must be top, left or right";
        } else if (k == "window") {
            if (v != "mac" && v != "win95") return "[layout] window must be mac or win95";
        } else if (k != "nick_brackets" && k != "event_marker" && k != "separator" && k != "timestamp" && k != "font")
            return "[layout] " + k + " is not a key iSekur reads";
    }
    return "";
}

// ---- the catalog ---------------------------------------------------------------------------------
struct ThemeJob {
    std::string name, base, body, err;  // name "": the index
    std::atomic<bool> done{false};
};

static std::string themes_base() { return catalog_base("ISEKUR_THEME_URL", "https://raw.githubusercontent.com/gcanosa/isekur-themes/main/"); }

static void theme_fetch(Core& c, const std::string& name) {
    for (auto& j : c.tcat.jobs)
        if (j->name == name) return;  // on its way
    auto j = std::make_shared<ThemeJob>();
    j->name = name, j->base = themes_base();
    c.tcat.jobs.push_back(j);
    // ponytail: a thread per file; holding Down over a long catalog starts one for each, a queue if it ever lists hundreds
    std::thread([j] {
        std::string rel = j->name.empty() ? "index.json" : "themes/" + j->name + ".theme";
        if (!catalog_fetch(j->base, rel, j->name.empty() ? 1 << 20 : THEME_MAX, j->body, "ISEKUR_THEME_URL")) j->err = j->body.empty() ? "not fetched" : j->body;
        j->done.store(true, std::memory_order_release);
    }).detach();
}

static std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    if (f) ss << f.rdbuf();
    return ss.str();
}

static bool installed(const std::string& name) {
    auto n = theme_names();
    return std::find(n.begin(), n.end(), name) != n.end();
}

// the configured theme: what a preview goes back to
static std::string kept(const Core& c) {
    std::string n = theme_name(ini_get(c.cfg, "general", "theme", "default"));
    return n.empty() ? "default" : n;
}

// /set theme, like /theme name. A password asked for in that tab meanwhile must not take the line as its answer
static void keep(Core& c, Buffer* b, const std::string& name) {
    Buffer* asking = c.pass_buf;
    c.pass_buf = nullptr;
    c.exec(b, "/set theme " + name);
    c.pass_buf = asking;
}

// a dialog in the UI that asked, and an error line in its tab
static void theme_fail(Core& c, int buf, bool web, const std::string& title, const std::string& text) {
    Buffer* b = c.bufs.front().get();
    for (auto& x : c.bufs)
        if (x->id == buf) b = x.get();
    c.print(b, LK::ERROR, title + ": " + text);
    if (web) {
        Line l;
        l.kind = LK::ERROR, l.nick = title, l.text = text;
        c.notify(Ev::THEMES, nullptr, &l);
    } else c.theme_alert = {title, text};
    c.dirty = true;
}

void Core::theme_catalog() {
    // fetched again when a picker opens and the copy is 5 minutes old (raw.githubusercontent.com caches about that
    // long), so a theme merged today shows without a restart. The old list stays on screen until the new one comes
    if (tcat.state == ThemeCatalog::HAVE && time(nullptr) - tcat.at < 300) return;
    if (tcat.state != ThemeCatalog::HAVE) tcat.state = ThemeCatalog::LOADING;
    theme_fetch(*this, "");  // not twice: one on its way is left to come
}

std::vector<std::string> Core::theme_available() const {
    std::vector<std::string> out;
    auto have = theme_names();
    for (auto& [n, e] : tcat.index)
        if (!theme_shipped(n) && std::find(have.begin(), have.end(), n) == have.end()) out.push_back(n);
    return out;
}

std::string Core::theme_removable(const std::string& name) const {
    struct stat st;
    if (name.empty() || name[0] == '.' || name.find('/') != std::string::npos || theme_shipped(name)) return "";
    for (const std::string& dir : {theme_user_dir(), theme_config_dir()}) {  // the second: installed before theme_dir was set
        std::string path = dir + "/" + name + ".theme";
        if (!dir.empty() && lstat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) return path;
    }
    return "";
}

static bool old_copy(const std::map<std::string, std::string>& e, const std::string& sha) {  // an earlier version of the catalog's
    auto o = e.find("old_sha256");
    return o != e.end() && sha.size() == 64 && (" " + o->second + " ").find(" " + sha + " ") != std::string::npos;
}

bool Core::theme_outdated(const std::string& name) const {
    auto e = tcat.index.find(name);
    std::string path = e == tcat.index.end() ? "" : theme_removable(name);
    if (path.empty()) return false;
    std::string sha = sha256_of(read_file(path));
    return sha != e->second.at("sha256") && old_copy(e->second, sha);
}

std::map<std::string, std::string> Core::theme_info(const std::string& name) const {
    auto e = tcat.index.find(name);
    if (e == tcat.index.end() || theme_shipped(name)) return {};
    auto info = e->second;
    if (installed(name) && !theme_outdated(name) && (theme_removable(name).empty() || sha256_of(read_file(theme_removable(name))) != info["sha256"])) return {};
    return info;
}

// the file arrived (or was here): the install that waits for it
static void finish_install(Core& c, const std::string& name) {
    auto w = c.tcat.want_install;
    c.tcat.want_install = {};
    const std::string title = "Can't install " + name, &body = c.tcat.files[name];
    std::string dir = theme_user_dir(), path = dir + "/" + name + ".theme", tmp = path + ".tmp";
    struct stat st;
    bool there = lstat(path.c_str(), &st) == 0;
    if (dir.empty()) { theme_fail(c, w.buf, w.web, title, "no home folder to install it in"); return; }
    if (there || installed(name)) {
        if (!there || read_file(path) != body) {  // never overwritten
            theme_fail(c, w.buf, w.web, title, "You already have a theme named " + name + ": rename or remove your file first.");
            c.theme_preview(kept(c));
            return;
        }
    } else {
        mkdir_p(dir);
        FILE* f = fopen(tmp.c_str(), "wb");
        bool ok = f && fwrite(body.data(), 1, body.size(), f) == body.size();
        ok = f && fclose(f) == 0 && ok && rename(tmp.c_str(), path.c_str()) == 0;
        if (!ok) {
            unlink(tmp.c_str()), theme_fail(c, w.buf, w.web, title, "can't write " + path);
            c.theme_preview(kept(c));
            return;
        }
    }
    Buffer* b = c.bufs.front().get();
    for (auto& x : c.bufs)
        if (x->id == w.buf) b = x.get();
    c.print(b, LK::INFO, "Theme " + name + " installed");
    keep(c, b, name);
    c.notify(Ev::THEMES, nullptr);
}

// tcat.files[name] over the installed copy
static void finish_update(Core& c, const std::string& name) {
    auto& w = c.tcat.want_update;
    c.tcat.updating.erase(name);
    if (!c.theme_outdated(name)) return;  // changed or uninstalled while it was on its way
    const std::string& body = c.tcat.files[name];
    std::error_code ec;
    std::string path = std::filesystem::canonical(c.theme_removable(name), ec).string(), tmp = path + ".tmp";  // a link stays one: its file is written
    FILE* f = ec ? nullptr : fopen(tmp.c_str(), "wb");
    bool ok = f && fwrite(body.data(), 1, body.size(), f) == body.size();
    ok = f && fclose(f) == 0 && ok && rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) {
        if (f) unlink(tmp.c_str());
        theme_fail(c, w.buf, w.web, "Can't update " + name, "can't write " + c.theme_removable(name));
        return;
    }
    Buffer* b = c.bufs.front().get();
    for (auto& x : c.bufs)
        if (x->id == w.buf) b = x.get();
    c.print(b, LK::INFO, "Theme " + name + " updated");
    std::string err;
    if (c.theme.name == name && c.use_theme(name, err)) c.plugins_reshow();
    c.notify(Ev::THEMES, nullptr);
    c.dirty = true;
}

void Core::theme_update(Buffer* b, const std::string& name, bool web) {
    tcat.want_update = {true, name, b->id, web};
    theme_fetch(*this, "");
}

// the index came (ok) or didn't: the updates that wait for it
static void start_update(Core& c, bool ok) {
    auto& w = c.tcat.want_update;
    w.on = false;
    const std::string what = w.name.empty() ? "themes" : w.name;
    if (!ok) { theme_fail(c, w.buf, w.web, "Can't update " + what, "The catalog can't be reached."); return; }
    std::vector<std::string> names;
    for (auto& [n, e] : c.tcat.index)
        if ((w.name.empty() || n == w.name) && c.theme_outdated(n)) names.push_back(n);
    if (names.empty()) {
        Buffer* b = c.bufs.front().get();
        for (auto& x : c.bufs)
            if (x->id == w.buf) b = x.get();
        const std::string& n = w.name;
        c.print(b, LK::INFO, n.empty() ? "Your themes are up to date with the catalog" : theme_shipped(n) ? n + " comes with iSekur: it is updated with it" :
                             !installed(n) ? "No theme named " + n + " is installed" : c.theme_info(n).empty() ? n + " is your own or you changed it: left as it is" : n + " is up to date");
        return;
    }
    for (auto& n : names) {
        c.tcat.updating.insert(n);
        if (c.tcat.files.count(n)) finish_update(c, n);
        else theme_fetch(c, n);
    }
}

void Core::theme_updates_check() {
    if (cfg_path.empty()) return;
    for (auto& n : theme_names())
        if (!theme_removable(n).empty()) { tcat.note = true, theme_fetch(*this, ""); return; }
}

void Core::theme_updates_note() {
    std::vector<std::pair<std::string, std::string>> ups;
    for (auto& [n, e] : tcat.index)
        if (theme_outdated(n)) ups.push_back({n + " " + e.at("sha256"), n});
    updates_note(theme_user_dir() + "/.catalog.told", "Theme", ups, "/theme update");
}

void Core::theme_preview(const std::string& name) {
    tcat.want.clear();
    std::string err;
    if (name == theme.name || (installed(name) && use_theme(name, err))) return;
    if (!tcat.index.count(name)) {
        if (!installed(theme.name)) use_theme(kept(*this), err) || use_theme("default", err);
        return;
    }
    tcat.want = name;
    if (tcat.files.count(name)) themes_ready(name);
    else theme_fetch(*this, name);
}

void Core::themes_ready(const std::string& name) {
    if (tcat.want == name) {
        tcat.want.clear();
        theme = theme_from(name, ini_parse(tcat.files[name]));
        dirty = true;
        notify(Ev::THEME, nullptr);
    }
    if (tcat.want_install.name == name) finish_install(*this, name);
}

void Core::theme_install(Buffer* b, const std::string& name, bool web) {
    const std::string title = "Can't install " + name;
    if (theme_shipped(name)) { theme_fail(*this, b->id, web, title, "You already have a theme named " + name + " (it came with iSekur)."); return; }
    if (!theme_name_ok(name) || !tcat.index.count(name)) { theme_fail(*this, b->id, web, title, "The catalog has no theme of that name."); return; }
    tcat.want_install = {name, b->id, web};
    if (tcat.files.count(name)) themes_ready(name);
    else theme_fetch(*this, name);
}

void Core::theme_remove(Buffer* b, const std::string& name, bool web) {
    std::string path = theme_removable(name), err;
    if (path.empty()) { theme_fail(*this, b->id, web, "Can't uninstall " + name, "Only themes in " + theme_user_dir() + " can be uninstalled."); return; }
    bool active = kept(*this) == name;
    if (unlink(path.c_str()) != 0) { theme_fail(*this, b->id, web, "Can't uninstall " + name, "can't delete " + path); return; }
    std::string said = "Theme " + name + " removed";
    if (active) {
        said += ": switched to default";
        keep(*this, b, "default");
    } else if (theme.name == name) use_theme(kept(*this), err);  // it was only being previewed
    print(b, LK::INFO, said);
    flash = said, flash_until = now_ms() + 3000;
    if (web) {
        Line l;
        l.kind = LK::INFO, l.text = said;
        notify(Ev::THEMES, nullptr, &l);
    }
    notify(Ev::THEMES, nullptr);
    dirty = true;
}

void Core::themes_poll() {
    for (size_t i = 0; i < tcat.jobs.size();) {
        auto j = tcat.jobs[i];
        if (!j->done.load(std::memory_order_acquire)) { i++; continue; }
        tcat.jobs.erase(tcat.jobs.begin() + (long)i);
        dirty = true;
        if (j->name.empty()) {
            bool ok = false;
            auto idx = j->err.empty() ? plugin_index(j->body, &ok) : std::vector<std::map<std::string, std::string>>{};
            bool note = std::exchange(tcat.note, false) && ok;
            if (!ok && tcat.want_update.on) start_update(*this, false);
            if (!ok && tcat.state == ThemeCatalog::HAVE) continue;  // a refresh that failed: the list we have stays
            tcat.index.clear();
            for (auto& e : idx)
                if (theme_name_ok(e["name"])) {
                    for (auto& [k, v] : e) v = clean_text(v);
                    e["sha256"];  // there, if only empty
                    tcat.index[e["name"]] = e;
                }
            for (auto f = tcat.files.begin(); f != tcat.files.end();) {  // a theme changed since: its file is fetched again
                auto e = tcat.index.find(f->first);
                if (e == tcat.index.end() || sha256_of(f->second) != e->second["sha256"]) f = tcat.files.erase(f);
                else ++f;
            }
            tcat.state = ok ? ThemeCatalog::HAVE : ThemeCatalog::OFFLINE;
            if (ok) tcat.at = time(nullptr);
            tcat.base = j->base;
            if (note) theme_updates_note();
            if (tcat.want_update.on) start_update(*this, true);
            notify(Ev::THEMES, nullptr);
            continue;
        }
        std::string why = j->err;
        auto e = tcat.index.find(j->name);
        if (why.empty() && (e == tcat.index.end() || sha256_of(j->body) != e->second["sha256"])) why = "refused: its checksum doesn't match the catalog's";
        if (why.empty()) {
            if (std::string bad = theme_check(j->body); !bad.empty()) {
                why = "It needs a newer iSekur than this one. Update iSekur (git pull && make, or your package manager), /restart, then try again. (" + bad + ")";
                if (tcat.newer.insert(j->name).second) notify(Ev::THEMES, nullptr);  // the pickers say so before Enter
            } else tcat.newer.erase(j->name);
        }
        if (why.empty()) {
            tcat.files[j->name] = j->body;  // only checked ones are kept: a bad one is asked for again
            themes_ready(j->name);
            if (tcat.updating.count(j->name)) finish_update(*this, j->name);
            continue;
        }
        if (tcat.updating.erase(j->name)) theme_fail(*this, tcat.want_update.buf, tcat.want_update.web, "Can't update " + j->name, why);
        if (tcat.want == j->name) tcat.want.clear();
        if (auto w = tcat.want_install; w.name == j->name) {
            tcat.want_install = {};
            theme_fail(*this, w.buf, w.web, "Can't install " + j->name, why);
            theme_preview(kept(*this));
        }
    }
}
