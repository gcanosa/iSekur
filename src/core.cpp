// Buffers, config loading and user commands.
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <pwd.h>
#include <glob.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <openssl/crypto.h>
#include <sys/utsname.h>
#include "core.h"
#include "net.h"
#include "session.h"
#include "web.h"  // check_password
#include "version.h"
#include "conf_template.h"

std::string default_config_path() {
    if (const char* x = getenv("XDG_CONFIG_HOME")) return std::string(x) + "/isekur/isekur.conf";
    const char* h = getenv("HOME");
    return std::string(h ? h : ".") + "/.config/isekur/isekur.conf";
}

// the nick when none is set: $USER, else the account's name ($USER is often unset under rc.d, systemd, Docker, cron)
std::string login_name() {
    if (const char* u = getenv("USER"); u && *u) return u;
    if (const passwd* pw = getpwuid(getuid()); pw && pw->pw_name && *pw->pw_name) return pw->pw_name;
    return "isekur";
}

void Core::load_config() {
    if (cfg_path.empty()) cfg_path = default_config_path();
    bool found = ini_load(cfg_path, cfg), created = false;
    if (!found) {  // first start: every setting in a file to edit or /set
        mkdir_p(cfg_path.substr(0, cfg_path.rfind('/')));
        mode_t old = umask(077);
        FILE* f = fopen(cfg_path.c_str(), "wx");
        umask(old);
        if (f) {
            std::string t = fresh_config();
            created = fwrite(t.data(), 1, t.size(), f) == t.size();
            created = (fclose(f) == 0) && created;
            found = created && ini_load(cfg_path, cfg);
        }
    }
    max_lines = (size_t)std::max(100, atoi(opt(nullptr, "scrollback", "2000").c_str()));
    defaults = ini_parse(conf_template);
    for (auto it = defaults.begin(); it != defaults.end();)
        it = it->first.rfind("server.", 0) == 0 ? defaults.erase(it) : std::next(it);
    std::string err;
    theme_dir = ini_get(cfg, "general", "theme_dir", "themes");
    bool no_themes = false;
    if (!load_theme(start_theme(), theme, err)) {
        if (!load_theme("default", theme, err)) theme = Theme{}, no_themes = true;
    }
    Buffer* home = open(nullptr, BT::STATUS, "cmd");
    for (auto& l : banner_lines(theme, opt_on(nullptr, "banner_mono", false))) print(home, LK::INFO, l);
    if (created)
        print(home, LK::INFO, "Wrote " + cfg_path + " with every setting: edit it, or /set key value and /save. "
                              "Add a server with /server irc.sekurnet.org 6697 -tls -name sekurnet -save");
    else if (!found)
        print(home, LK::INFO, "No config at " + cfg_path +
                                  " - see iSekur.conf.example. Try /server irc.sekurnet.org 6697 -tls -name sekurnet -save");
    print(home, LK::INFO, "Welcome to " + version_string() + ". /help lists commands.");
    if (std::string l = build_label(); !l.empty())
        info_note(home, std::string(l == "DEV" ? "Your own build of the source, newer than" : "A test build with what's coming after") +
                            " iSekur " ISEKUR_VERSION ": it may have bugs. Found one? \x02/bug\x02 says how to report it", l.c_str());
    print(home, LK::INFO, "\x03" "01,09" "\x02" " NEW HERE? " "\x0f" " Type " "\x03" "11" "\x02" "/guide" "\x0f"
                          " for a quick tour of the first steps and features");
    if (no_themes) {  // else it just looks plain and nobody says why
        std::string ds;
        for (auto& d : theme_dirs()) ds += (ds.empty() ? "" : ", ") + d;
        print(home, LK::ERROR, "No themes found (running uncoloured). Looked in: " + ds +
                                   ". Put the .theme files in one of these, or set [general] theme_dir");
    }
    if (found)
        if (auto p = conf_check(cfg_path); !p.empty())
            info_note(home, std::to_string(p.size()) + (p.size() == 1 ? " problem" : " problems") + " in " + cfg_path + ": /checkconf lists them");
    print(home, LK::INFO, "");  // room before what comes next (webchat, connecting...)
    if (!found || opt_on(nullptr, "show_guide", false)) guide(home, "");  // a new config has show_guide = on

    // [general] server_order (a server tab dragged, /move) first, then the rest A-Z
    std::vector<std::string> names, order = split(ini_get(cfg, "general", "server_order"), ',');
    for (auto& [sec, kv] : cfg)
        if (sec.rfind("server.", 0) == 0) names.push_back(sec.substr(7));
    auto rank = [&](const std::string& n) { return std::find(order.begin(), order.end(), n) - order.begin(); };
    std::stable_sort(names.begin(), names.end(), [&](auto& x, auto& y) { return rank(x) < rank(y); });
    sts_load();
    for (auto& n : names) add_server(server_cfg(n));
    plugins_sync();  // before connecting: a proxy plugin must see the first connection too
    if (safe)
        info_note(home, "Safe mode: the nocolor theme and no plugins, the config isn't changed. /exit and start without --safe to leave it");
    if (no_autoconnect && !servers.empty())
        info_note(home, "Not connecting (--noautoconnect): /connect network");
    for (auto& s : servers)
        if (s->cfg.autoconnect && !no_autoconnect) connect(s.get());
    if (old_away_keys(*this) && access((plugin_dir() + "/autoaway.lua").c_str(), F_OK) != 0)
        info_note(home, "Auto-away is a plugin now, and your config still has its settings: /plugin install autoaway "
                              "moves them into it (until then nobody sets you away)");
}

std::string Core::start_theme() const { return safe ? "nocolor" : ini_get(cfg, "general", "theme", "default"); }

// The startup banner: each letter in a color of the theme's nick palette, the
// shadow in its (dim) timestamp color; mono: the text color and gray.
// mIRC \x04 colors, so the webchat shows it too. shine: the column a diagonal
// band of light crosses at the top row (banner_anim), far off = no light.
// the letters' colors: the theme's nick colors, or for a theme with one (mirc: mIRC doesn't color nicks) mIRC's own,
// its dark ones on a light background and its bright ones on a dark one
static std::vector<RGB> banner_palette(const Theme& t, int light) {
    if (t.nicks.size() > 1) return t.nicks;
    if (light < 0) {
        RGB bg = t.get("default").bg;
        light = bg >= 0 && ((bg >> 16 & 255) * 299 + (bg >> 8 & 255) * 587 + (bg & 255) * 114) / 1000 > 140;
    }
    if (light) return {0xff0000, 0xfc7f00, 0x009300, 0x009393, 0x00007f, 0x9c009c};
    return {0xff5555, 0xfc7f00, 0x00fc00, 0x00fcfc, 0x5f87ff, 0xff55ff};
}

std::vector<std::string> banner_lines(const Theme& t, bool mono, double shine, int light) {
    static const char* art[] = {
        u8"██╗███████╗███████╗██╗  ██╗██╗   ██╗██████╗ ",
        u8"██║██╔════╝██╔════╝██║ ██╔╝██║   ██║██╔══██╗",
        u8"██║███████╗█████╗  █████╔╝ ██║   ██║██████╔╝",
        u8"██║╚════██║██╔══╝  ██╔═██╗ ██║   ██║██╔══██╗",
        u8"██║███████║███████╗██║  ██╗╚██████╔╝██║  ██║",
        u8"╚═╝╚══════╝╚══════╝╚═╝  ╚═╝ ╚═════╝ ╚═╝  ╚═╝"};
    static const int ends[] = {3, 11, 19, 27, 36, 44};  // column after each letter: I S E K U R
    auto code = [](RGB c) { return c < 0 ? std::string("\x0f") : "\x04" + rgb_hex(c).substr(1); };
    RGB shade = mono || light == 1 ? 0x808080 : t.get("timestamp").fg;  // light: a gray dialog, whatever the theme's own shade
    auto pal = banner_palette(t, light);
    auto lit = [](RGB c, double k) {  // c moved toward white by k (0..1)
        if (c < 0) c = 0xc0c0c0;
        int r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
        auto up = [k](int v) { return v + (int)((255 - v) * k); };
        return up(r) << 16 | up(g) << 8 | up(b);
    };
    std::vector<std::string> out;
    int y = 0;
    for (const char* row : art) {
        std::string s = row, line, cur;
        size_t i = 0;
        for (int col = 0, letter = 0; i < s.size(); col++) {
            while (col >= ends[letter] && letter < 5) letter++;
            uint32_t cp = utf8_next(s, i);
            RGB c = cp != 0x2588 ? shade : mono ? t.get("default").fg : pal[(size_t)letter * pal.size() / 6];
            double k = 1 - std::abs(col + y - shine) / 4;  // the band leans: lower rows lag a column each
            if (k > 0 && cp != ' ') c = lit(c, k * (cp == 0x2588 ? 0.85 : 0.5));
            std::string want = cp == ' ' ? cur : code(c);
            if (want != cur) line += want, cur = want;
            utf8_put(line, cp);
        }
        out.push_back(line);
        y++;
    }
    return out;
}

bool version_newer(const std::string& a, const std::string& b) {
    auto pa = split(a, '.'), pb = split(b, '.');
    for (size_t i = 0; i < std::max(pa.size(), pb.size()); i++) {
        int x = i < pa.size() ? atoi(pa[i].c_str()) : 0, y = i < pb.size() ? atoi(pb[i].c_str()) : 0;
        if (x != y) return x > y;
    }
    auto n = [](const std::string& v) { size_t d = v.find('-'); return d == std::string::npos ? 0 : atoi(v.c_str() + d + 1); };
    return n(a) > n(b);
}

void Core::updates_note(const std::string& path, const std::string& what, const std::vector<std::pair<std::string, std::string>>& ups, const std::string& cmd) {
    std::stringstream told;
    told << "\n" << std::ifstream(path, std::ios::binary).rdbuf();
    std::string all, list;
    bool fresh = false;
    for (auto& [key, text] : ups) {
        fresh |= told.str().find("\n" + key + "\n") == std::string::npos;
        all += key + "\n", list += (list.empty() ? "" : ", ") + text;
    }
    if (!fresh) return;
    info_note(nullptr, "\x02\u2191 " + what + " update" + (ups.size() > 1 ? "s" : "") + ":\x02 " + list + " \u00b7 " + cmd);
    std::ofstream(path, std::ios::binary) << all;
}

// /about: the banner, then who and where. mIRC codes, so the webchat's dialog shows the same
std::vector<std::string> about_lines(const Theme& t, double shine, bool web, std::vector<int>* typed, const std::string& update, bool offer) {
    auto out = banner_lines(t, false, shine, web && t.lay("window", "") == "win95" ? 1 : -1);  // the webchat's win95 About: gray
    const char* k = "\x03" "14";  // labels gray, values in the text color
    const std::string label = build_label(), none = "\x01";  // none: no such line
    for (std::string l : {std::string(""),
                          "\x02iSekur " + (label.empty() ? ISEKUR_VERSION "\x02" : own_version() + "\x02  \x16 " + label + " \x16") + "  a colorful terminal IRC client with a built-in webchat",
                          std::string(k) + "multi-server · IRCv3 · TLS + SASL · E2E channels and queries · detach and attach",
                          std::string(""),
                          std::string(k) + "Author     \x0f" "Gerardo Canosa",
                          std::string(k) + "Thanks     \x0f" "Koragg, PeGaSuS and Geronimo, for help, testing and feedback",
                          std::string(k) + "Website    \x0f" "https://gcanosa.github.io/isekur-site/",
                          std::string(k) + "Source     \x0f" "https://github.com/gcanosa/iSekur",
                          std::string(k) + "Download   \x0f" "https://github.com/gcanosa/iSekur/releases/latest",
                          update.empty() ? none : std::string(k) + "Update     \x0f\x02iSekur " + update + " is out\x02  /update",
                          label == "NIGHTLY" ? std::string(k) + "Nightly    \x0f" "a test build of " ISEKUR_DATE ": thanks for testing!"
                          : label == "DEV"   ? std::string(k) + "Dev        \x0f" "your own build, of the source of " ISEKUR_DATE
                          : offer            ? std::string(k) + "Testing    \x0f" "try what's next and help find bugs: /set update_channel nightly" : none,
                          std::string(k) + "Bugs       \x0f" "/bug says how to report one",
                          std::string(k) + "License    \x0f" "GPL-3.0-or-later: use it, change it, share it",
                          std::string(""),
                          std::string(k) + "Sponsored  \x0f\x02" "irc.sekurnet.org\x02  the network iSekur calls home",
                          std::string(k) + "Support    \x0f\x02" "#iSekur\x02 there: questions, bugs, ideas",
                          std::string(k) + "           \x0f" "/server irc.sekurnet.org 6697 -tls -name sekurnet, then /join #iSekur",
                          std::string(""),
                          std::string(k) + (web ? "/help lists the commands · Esc closes this" : "/help lists the commands · Ctrl+W closes this tab")})
        if (l != none) out.push_back(l);
    if (typed) {
        typed->clear();
        for (size_t i = 0; i < out.size(); i++)
            if (out[i].find("a colorful terminal") != std::string::npos || out[i].find("#iSekur\x02 there") != std::string::npos) typed->push_back((int)i);
    }
    return out;
}

int Core::typing_quiet(bool on) {
    int n = 0;
    for (auto& t : bufs) {
        Buffer* x = t.get();
        if (x->type != BT::CHANNEL) continue;
        if (on && !x->quiet) x->quiet = x->quiet_typing = true, n++;
        else if (!on && x->quiet_typing) x->quiet = x->quiet_typing = false, n++;
        else continue;
        notify(Ev::BUFFER, x);
    }
    dirty = true;
    return n;
}

// Written to the file at once, like e2e_keys: a restart connects with the nick you last chose
// there. A server not saved yet (/server without /save) keeps it with its other unsaved keys.
static void remember(Core& c, Server* s, const std::string& key, const std::string& v) {
    std::string sec = "server." + s->cfg.name;
    if (!c.cfg.count(sec) || ini_get(c.cfg, sec, key) == v) return;  // not in the config (any more: /restore, a /reload): writing this would bring it back as a network with no host
    c.cfg[sec][key] = v;
    bool saved = !c.cfg_path.empty() && !(c.unsaved.count(sec) && c.unsaved[sec].count("host"));
    std::string err;
    if (!saved || !ini_save(c.cfg_path, Ini{{sec, {{key, v}}}}, err)) c.unsaved[sec][key] = v;
}
// [server.x] open_queries: the private chats a restart reopens
static void save_open_queries(Core& c, Server* s, const Buffer* but = nullptr) {
    std::string q;
    for (auto& b : c.bufs)
        if (b.get() != but && b->srv == s && b->type == BT::QUERY && b->name[0] != '*') q += (q.empty() ? "" : " ") + b->name;
    remember(c, s, "open_queries", q);
}
// [server.x] tab_order: the network's tabs in order, "!" before one put there by hand (/move, a drag): a restart
// opens them as they come (queries at once, channels at their JOIN), Core::open puts each back in its place
static void save_tab_order(Core& c, Server* s) {
    std::string o;
    for (auto& b : c.bufs)
        if (b->srv == s && b->type != BT::STATUS) o += (o.empty() ? "" : " ") + std::string(b->placed ? "!" : "") + s->lower(b->name);
    remember(c, s, "tab_order", o);
}
// [server.x] closed_queries "nick=time ...": when each was closed, so history from before doesn't reopen it
// ponytail: the last 100 closed
static void query_shut(Core& c, Server* s, const Buffer* b) {
    time_t at = time(nullptr);
    for (auto& l : b->lines) at = std::max(at, l.ts);  // the server's clock may be ahead of ours
    std::string n = s->lower(b->name);
    auto v = split(ini_get(c.cfg, "server." + s->cfg.name, "closed_queries"), ' ');
    v.erase(std::remove_if(v.begin(), v.end(), [&](auto& e) { return e.substr(0, e.rfind('=')) == n; }), v.end());
    v.push_back(n + "=" + std::to_string((long long)at));
    std::string o;
    for (size_t i = v.size() > 100 ? v.size() - 100 : 0; i < v.size(); i++) o += (o.empty() ? "" : " ") + v[i];
    remember(c, s, "closed_queries", o);
    save_open_queries(c, s, b);
}
time_t Core::query_closed(Server* s, const std::string& name) {
    std::string n = s->lower(name);
    for (auto& e : split(ini_get(cfg, "server." + s->cfg.name, "closed_queries"), ' '))
        if (size_t q = e.rfind('='); q != std::string::npos && e.substr(0, q) == n) return (time_t)atoll(e.c_str() + q + 1);
    return 0;
}
// ---- avatars: IRCv3 metadata's "avatar" key, a picture's address. The webchat draws them (web/index.html)
void Core::avatar_keep(Server* s, const std::string& url) { remember(*this, s, "avatar_url", url); }
void Core::avatar_changed(Server* s, const std::string& k) {
    for (auto& b : bufs)
        if (b->srv == s && (b->nicks.count(k) || (b->type == BT::QUERY && (k == s->lower(s->nick) || s->lower(b->name) == k)))) notify(Ev::BUFFER, b.get());
}
void Core::blocks_start(Server* s) {
    if (!s->cfg.bouncer_ignores || !s->soju() || !s->caps.count("draft/metadata-2")) return;
    if (s->cfg.netid.empty() && s->caps.count("soju.im/bouncer-networks")) return;  // the bouncer itself: nobody to block
    s->send("METADATA * SUB soju.im/blocked");  // before the joins: once subscribed soju sends their messages too, so its list comes first
}
void Core::avatar_start(Server* s) {
    if (!s->has_avatars()) return;
    s->send("METADATA * SUB avatar", true);  // all of these low priority, in one queue: behind the joins
    avatar_send(s);
}
void Core::avatar_send(Server* s) {
    if (s->state != SS::CONNECTED || !s->has_avatars()) return;
    std::string url = opt(s, "avatar_url", "");
    avatar_put(s, url.rfind("https://", 0) == 0 ? url : "");
}
void Core::avatar_put(Server* s, const std::string& url) {
    auto have = s->avatars.find(s->lower(s->nick));
    bool got = have != s->avatars.end();
    if (url.empty() ? !got && s->av_sent.empty() : got && have->second == url && s->av_sent == url) return;
    s->av_sent = url;
    if (!url.empty()) { s->send("METADATA * SET avatar :" + url, true); return; }
    s->send("METADATA * CLEAR", true);
    if (got) avatar_changed(s, s->avatars.extract(have).key());
}
void Core::avatar_switch(Server* s) {
    bool on = opt_on(s, "avatars", true), have = s->caps.count("draft/metadata-2");
    if (s->state != SS::CONNECTED || on == have || !s->caps_ls.count("draft/metadata-2") || s->soju()) return;
    if (!on) avatar_put(s, "");  // off: nobody sees ours either
    s->send(std::string("CAP REQ :") + (on ? "" : "-") + "draft/metadata-2", true);
    if (!on) avatars_drop(s);
}
void Core::avatar_forget(Server* s, const std::string& nick) {
    std::string k = s->lower(nick);
    if (!s->avatars.count(k) || k == s->lower(s->nick) || on_notify(s, k)) return;
    for (auto& b : bufs)
        if (b->srv == s && (b->nicks.count(k) || (b->type == BT::QUERY && s->lower(b->name) == k))) return;
    s->avatars.erase(k);
}
void Core::avatars_drop(Server* s) {
    s->avatars.clear(), s->av_sent.clear(), s->av_ask.clear(), s->av_sync.clear();
    for (auto& b : bufs)
        if (b->srv == s) notify(Ev::BUFFER, b.get());
}
void Core::remember_nick(Server* s, const std::string& nick) {
    s->last_nick = nick;
    remember(*this, s, "last_nick", nick);
}

void Core::about(Buffer* from) {
    Buffer* b = open(nullptr, BT::QUERY, "*about");
    b->lines.clear(), b->scroll = b->unread = 0;
    notify(Ev::CLEAR, b);
    about_full = about_lines(theme, -99, false, &about_typed, update_ver, nightly_offer());
    for (size_t i = 0; i < about_full.size(); i++) {
        bool typing = tty && std::find(about_typed.begin(), about_typed.end(), (int)i) != about_typed.end();
        add(b, Line{time(nullptr), LK::INFO, "", typing ? "" : about_full[i], false, false, true});  // main.cpp types them out
    }
    if (!tty) about_typed.clear();
    about_t0 = now_ms();
    select(b);
}

Buffer* Core::about_tab() const {
    return tty && active && !active->srv && active->name == "*about" && active->lines.size() >= 6 ? active : nullptr;
}

// the template as a first config: its example servers commented out (nick and the logins are empty there already)
std::string fresh_config() {
    std::istringstream in(conf_template);
    std::string out, line, sec;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') sec = line.substr(1, line.find(']') - 1);
        if (sec.rfind("server.", 0) == 0 && !line.empty() && line[0] != '#' && line[0] != ';') line = "; " + line;
        out += line + "\n";
    }
    return out;
}

bool secret_key(const std::string& k) {
    return k.find("pass") != std::string::npos || k.find("hash") != std::string::npos || k.find("token") != std::string::npos;
}

// where the password starts in text to NickServ or ChanServ, or npos; *end: where it ends (npos: the end of
// the text). Only the password: nicks, channels, emails and descriptions stay readable.
//   NickServ IDENTIFY|ID [account] <pw>      REGISTER <pw> <email>      GHOST|RECOVER|RELEASE|REGAIN <nick> <pw>
//            SET PASSWORD <pw>
//   ChanServ IDENTIFY <#chan> <pw>           REGISTER <#chan> <pw> ...  SET <#chan> PASSWORD <pw>  (Anope 1.x)
size_t services_secret(const std::string& tgt, const std::string& text, size_t* end) {
    const size_t npos = std::string::npos;
    if (end) *end = npos;
    std::string t = irc_lower(tgt);  // also NickServ@services.libera.chat
    bool ns = t.rfind("nickserv", 0) == 0, cs = t.rfind("chanserv", 0) == 0;
    if (!t.empty() && strchr("#&!+", t[0])) return npos;  // a channel: "login" there is just a word
    std::vector<std::pair<size_t, size_t>> w;  // the words; a trailing space starts an empty one (the next, being typed)
    for (size_t i = 0; i < text.size();) {
        if (text[i] == ' ') { i++; continue; }
        size_t j = std::min(text.find(' ', i), text.size());
        w.push_back({i, j}), i = j;
    }
    if (w.empty()) return npos;
    if (text.back() == ' ') w.push_back({text.size(), text.size()});
    auto up = [&](size_t k) {
        std::string v = k < w.size() ? text.substr(w[k].first, w[k].second - w[k].first) : "";
        to_upper(v);
        return v;
    };
    auto word = [&](size_t k, bool one) {  // word k on (one: only it)
        if (k >= w.size()) return npos;
        if (one && end && k + 1 < w.size()) *end = w[k].second;
        return w[k].first;
    };
    std::string verb = up(0);
    if (!ns && !cs) {  // X, Q, eggdrops, IdleRPG (perform's presets): LOGIN|AUTH <user> <pw>, IDENT <pw> [nick]
        // ponytail: any nick, so "auth me in" to a friend shows "auth me ********" in our own echo
        if (verb == "LOGIN" || verb == "AUTH") return w.size() > 2 ? word(2, false) : npos;
        if (verb == "IDENT") return word(1, true);
        return npos;
    }
    if (ns) {
        if (verb == "IDENTIFY" || verb == "ID") return w.size() > 1 ? word(w.size() - 1, false) : npos;
        if (verb == "REGISTER") return word(1, true);
        if (verb == "GHOST" || verb == "RECOVER" || verb == "RELEASE" || verb == "REGAIN") return word(2, false);
        if (verb == "SET" && up(1) == "PASSWORD") return word(2, false);
        return npos;
    }
    if (verb == "IDENTIFY") return word(2, false);
    if (verb == "REGISTER") return word(2, true);
    if (verb == "SET" && up(2) == "PASSWORD") return word(3, false);
    return npos;
}

std::string mask_services(const std::string& tgt, const std::string& text) {
    size_t e, p = services_secret(tgt, text, &e);
    return p == std::string::npos || p >= text.size() || e == p ? text : text.substr(0, p) + "********" + (e == std::string::npos ? "" : text.substr(e));
}

// the input line as typed in the tab named buf: where a password starts, or npos
// ("/msg NickServ IDENTIFY x", "/query nickserv id x", or "identify x" in the NickServ tab)
size_t input_secret(const std::string& buf, const std::string& line, size_t* end) {
    if (line.empty() || line[0] != '/') return services_secret(buf, line, end);
    std::string l = irc_lower(line);
    if (l.rfind("/oper ", 0) == 0) {  // /oper <name> <pw>
        size_t at = line.find_first_not_of(' ', 5);
        at = at == std::string::npos ? at : line.find_first_not_of(' ', std::min(line.size(), line.find(' ', at)));
        if (end) *end = at == std::string::npos ? at : line.find(' ', at);
        return at;
    }
    // /set [section.]key <value> and /plugin set name key <value>: a password or token's value, or the one in a perform command
    bool pset = l.rfind("/plugin set ", 0) == 0;
    if (pset || l.rfind("/set ", 0) == 0) {
        auto next = [&](size_t at) { at = line.find(' ', at); return at == std::string::npos ? at : line.find_first_not_of(' ', at); };
        size_t k = pset ? next(next(next(0))) : next(0), v = next(k);
        if (v == std::string::npos) return v;
        std::string key = l.substr(k, line.find(' ', k) - k);
        key = key.substr(key.rfind('.') + 1);
        if (end) *end = std::string::npos;
        if (key != "perform") return secret_key(key) ? v : std::string::npos;
        size_t p = input_secret(buf, line.substr(v), end);
        if (end && *end != std::string::npos) *end += v;
        return p == std::string::npos ? p : p + v;
    }
    if (l.rfind("/perform ", 0) == 0) {  // /perform add|set N <command>: that command's password
        auto w = split(l, ' ');
        size_t skip = w.size() > 1 && w[1] == "add" ? 2 : w.size() > 2 && w[1] == "set" ? 3 : 0, at = 0;
        for (size_t i = 0; skip && i < skip; i++) at = line.find_first_not_of(' ', line.find(' ', line.find_first_not_of(' ', at)));
        if (!skip || at == std::string::npos) return std::string::npos;
        size_t p = input_secret(buf, line.substr(at), end);
        if (end && *end != std::string::npos) *end += at;
        return p == std::string::npos ? p : p + at;
    }
    size_t n = l.rfind("/msg ", 0) == 0 ? 5 : l.rfind("/query ", 0) == 0 ? 7 : 0;
    if (!n) return std::string::npos;
    size_t t = line.find_first_not_of(' ', n), e = t == std::string::npos ? t : line.find(' ', t);
    if (end) *end = std::string::npos;
    if (e == std::string::npos) return e;
    size_t p = services_secret(line.substr(t, e - t), line.substr(e + 1), end);
    if (end && *end != std::string::npos) *end += e + 1;
    return p == std::string::npos ? p : e + 1 + p;
}

std::string Core::complete_suffix() const {
    std::string v = ini_get(cfg, "general", "complete_suffix", ":");
    return v == "off" || v == "none" ? "" : v;
}

// ponytail: a nick renamed since is ranked under its old name only, so it goes by name until it speaks again
std::map<std::string, long long> nick_rank(const Buffer& b) {
    std::map<std::string, long long> r;
    auto low = [&](const std::string& n) { return b.srv ? b.srv->lower(n) : irc_lower(n); };
    long long age = 0;
    auto put = [&](const std::string& n, long long tier) {  // a nick keeps its best: the lowest tier, then the newest line
        long long v = tier * 1000000000LL + age;
        auto [it, fresh] = r.try_emplace(low(n), v);
        if (!fresh) it->second = std::min(it->second, v);
    };
    for (auto it = b.lines.rbegin(); it != b.lines.rend(); ++it, age++) {
        const Line& l = *it;
        if (l.kind != LK::MSG && l.kind != LK::ACTION) continue;
        if (!l.self) { put(l.nick, l.hilight ? 1 : 2); continue; }
        std::string w;  // "alice: hi", "thanks bob": every word of yours that could be a nick
        for (char ch : l.text + " ")
            if (isalnum((unsigned char)ch) || (ch && strchr("[]\\`_^{|}-", ch))) w += ch;
            else if (!w.empty()) put(w, 0), w.clear();
    }
    return r;
}

// [general] keys whose empty value means the theme's [layout] one: that, else this default ("": not one of them)
static std::string theme_def(const Theme& t, const std::string& k) {
    static const std::map<std::string, std::string> D = {{"timestamp", "%H:%M"}, {"nick_width", "12"}, {"nicklist_width", "18"}, {"tab_bar_width", "20"}, {"tab_bar_position", "top"}};
    auto it = D.find(k);
    return it == D.end() ? "" : t.lay(k, it->second);
}

std::string default_fifo(const std::string& cfg);  // fifo.cpp

// keys the template leaves empty but the code fills in: what unset means, so the settings say it instead of "(not set)"
// ("": nothing to say, it really is just unset: a password, a mask list...)
static std::string code_def(const std::string& cfg_path, const std::string& sec, const std::string& k) {
    if (sec == "general") {
        if (k == "log_dir") return cfg_path.substr(0, cfg_path.rfind('/') + 1) + "logs";
        if (k == "quit_message" || k == "part_message") return "iSekur IRC: v" ISEKUR_VERSION;
        if (k == "fifo_path") return default_fifo(cfg_path);
        if (k == "dcc_ip") return "the address the IRC connection uses";
        if (k == "dcc_ports") return "any free port";
        if (k == "ignore") return "nobody";
    } else if (sec == "web" || sec == "bnc") {
        if (k == "cert") return "self-signed";
        if (k == "key") return "the self-signed one's";
        if (sec == "web" && k == "html") return "the built-in page";
        if (sec == "bnc" && k == "certfp") return "none (password login)";
    }
    return "";
}

std::vector<Core::Setting> Core::settings() const {
    Ini all = defaults;
    for (const char* k : {"timestamp", "nick_width", "nicklist_width", "tab_bar_width", "tab_bar_position"}) all["general"][k] = theme_def(theme, k);  // empty: the theme's, so that's its default
    for (auto& [sec, kv] : all)
        for (auto& [k, v] : kv)
            if (v.empty()) v = code_def(cfg_path, sec, k);
    for (auto& [sec, kv] : cfg)
        for (auto& [k, v] : kv)
            if (sec.rfind("plugin.", 0) != 0 && (!v.empty() || !all[sec].count(k))) all[sec][k] = v;  // "key =" keeps the default; plugins: /plugin
    std::vector<Setting> out;
    // [general], then the networks, then the other sections; in each, the settings window's order (keys it doesn't know last)
    std::vector<std::string> secs;
    for (auto& [sec, kv] : all) if (sec == "general") secs.push_back(sec);
    for (auto& [sec, kv] : all) if (sec.rfind("server.", 0) == 0) secs.push_back(sec);
    for (auto& [sec, kv] : all) if (sec != "general" && sec.rfind("server.", 0) != 0) secs.push_back(sec);
    for (auto& sec : secs) {
        auto& kv = all[sec];
        bool known = sec == "general" || sec.rfind("server.", 0) == 0;
        std::vector<std::pair<std::string, std::string>> rows(kv.begin(), kv.end());
        auto at = [&](const std::string& k) { const KeyInfo* ki = known ? key_info(k) : nullptr; return ki ? (size_t)(ki - setting_keys().data()) : setting_keys().size(); };
        std::stable_sort(rows.begin(), rows.end(), [&](auto& x, auto& y) { return at(x.first) < at(y.first); });
        for (auto& [k, v] : rows) {
            const KeyInfo* ki = known ? key_info(k) : nullptr;
            std::string grp = !known ? "[" + sec + "]" : ki ? ki->grp : "Other";
            if (sec.rfind("server.", 0) == 0) grp = "⇢ " + sec.substr(7) + " · " + grp;
            bool set = !ini_get(cfg, sec, k).empty();
            std::string val = !set && v.empty() ? "(not set)"
                              : secret_key(k) && !v.empty() ? "********"
                              : k == "perform" || sec == "aliases" ? perform_show(v)
                                                            : v;
            if (!set && !v.empty()) val += "  (default)";
            if (unsaved.count(sec) && unsaved.at(sec).count(k)) val += "  (unsaved)";
            out.push_back({(sec == "general" ? "" : sec + ".") + k, val, grp});
        }
    }
    return out;
}

// Every key iSekur reads from [general] and [server.<name>], in the settings window's order, with its topic
// and where it can be set: 'g' [general] only, 'n' a network only, 'b' [general] and a network can override
// it (opt() reads it that way). A key added here belongs in iSekur.conf.example too (the tests check both ways)
static const std::vector<KeyInfo> KEYS = {
    {"name", "Connection", 'n'}, {"host", "Connection", 'n'}, {"port", "Connection", 'n'}, {"tls", "Connection", 'n'}, {"tls_verify", "Connection", 'n'}, {"autoconnect", "Connection", 'n'}, {"vhost", "Connection", 'n'},
    {"ip_version", "Connection", 'n'}, {"noproxy", "Connection", 'n'}, {"ws_protocol", "Connection", 'n'}, {"encoding", "Connection", 'n'}, {"cap", "Connection", 'n'},
    {"password", "Login", 'n'}, {"auto_identify", "Login", 'n'}, {"sasl_user", "Login", 'n'}, {"sasl_pass", "Login", 'n'}, {"sasl_mech", "Login", 'n'}, {"cert", "Login", 'n'}, {"key", "Login", 'n'}, {"nickserv_pass", "Login", 'n'}, {"sasl_fail_disconnect", "Login", 'b'},
    {"umodes", "On connect", 'n'}, {"perform", "On connect", 'n'}, {"join_wait", "On connect", 'n'}, {"bouncer_networks", "On connect", 'n'}, {"bouncer_passive", "On connect", 'n'}, {"bouncer_ignores", "On connect", 'n'},
    {"nick", "Identity", 'b'}, {"altnick", "Identity", 'b'}, {"keep_nick", "Identity", 'b'}, {"user", "Identity", 'b'}, {"realname", "Identity", 'b'},
    {"theme", "Look", 'g'}, {"theme_dir", "Look", 'g'}, {"colors", "Look", 'g'}, {"own_nick_color", "Look", 'g'}, {"timestamp", "Look", 'g'}, {"timestamp_align", "Look", 'g'}, {"timestamp_hover", "Look", 'g'},
    {"nick_width", "Look", 'g'}, {"typing_effect", "Look", 'b'}, {"avatars", "Look", 'b'}, {"avatar_url", "Look", 'b'}, {"scrollback", "Look", 'g'}, {"tab_bar_position", "Look", 'g'}, {"tab_bar_width", "Look", 'g'}, {"tab_numbers", "Look", 'g'}, {"nicklist_side", "Look", 'g'}, {"nicklist_width", "Look", 'g'},
    {"status_info", "Look", 'g'}, {"cpu_levels", "Look", 'g'}, {"mem_levels", "Look", 'g'}, {"input_prompt", "Look", 'g'}, {"mouse", "Look", 'g'}, {"cursor", "Look", 'g'}, {"web_font", "Look", 'g'}, {"web_font_size", "Look", 'g'}, {"web_tree_lines", "Look", 'g'}, {"web_tab_icons", "Look", 'g'},
    {"web_tree_autohide", "Look", 'g'}, {"web_tree_width", "Look", 'g'}, {"web_unread_badge", "Look", 'g'}, {"web_compact", "Look", 'g'}, {"web_nick_grouping", "Look", 'g'}, {"mobile_gestures", "Look", 'g'}, {"banner_mono", "Look", 'g'}, {"banner_anim", "Look", 'g'}, {"show_guide", "Look", 'g'},
    {"hilight_words", "Messages", 'n'}, {"hilight_window", "Messages", 'b'}, {"bell_notifications", "Messages", 'b'}, {"ignore", "Messages", 'b'}, {"mute", "Messages", 'n'}, {"notify", "Messages", 'n'}, {"activity", "Messages", 'b'}, {"snotice_format", "Messages", 'g'},
    {"paste_confirm", "Messages", 'b'}, {"complete_suffix", "Messages", 'g'}, {"send_typing", "Messages", 'b'}, {"quit_message", "Messages", 'b'}, {"part_message", "Messages", 'b'}, {"ctcp_version", "Messages", 'b'},
    {"ctcp_time", "Messages", 'b'}, {"ctcp_ping", "Messages", 'b'},
    {"autojoin", "Channels", 'n'}, {"autojoin_sync", "Channels", 'b'}, {"rejoin_on_kick", "Channels", 'b'}, {"invite_join", "Channels", 'b'}, {"join_filter", "Channels", 'b'}, {"history_fetch", "Channels", 'b'}, {"no_implicit_names", "Channels", 'n'},
    {"e2e_keys", "Channels", 'n'}, {"e2e_effect", "Channels", 'b'},
    {"log", "Logs", 'b'}, {"log_dir", "Logs", 'b'}, {"log_history", "Logs", 'b'}, {"log_rotate", "Logs", 'b'}, {"log_keep", "Logs", 'b'}, {"keep_history", "Logs", 'b'},
    {"flood_burst", "Network", 'b'}, {"flood_interval_ms", "Network", 'b'}, {"pre_away", "Network", 'b'},
    {"dcc", "Files", 'g'}, {"dcc_dir", "Files", 'b'}, {"dcc_ip", "Files", 'b'}, {"dcc_ports", "Files", 'b'}, {"dcc_web", "Files", 'g'},
    {"lock", "Security", 'g'}, {"lock_password_hash", "Security", 'g'}, {"lock_idle", "Security", 'g'}, {"lock_grace", "Security", 'g'}, {"lock_web_grace", "Security", 'g'}, {"lock_prompt_timeout", "Security", 'g'}, {"lock_biometric", "Security", 'g'},
    {"exec_timeout", "Security", 'g'}, {"exec_web", "Security", 'g'},
    {"fifo", "Session", 'g'}, {"fifo_path", "Session", 'g'},
    {"check_updates", "Updates", 'g'}, {"update_channel", "Updates", 'g'},
};
const std::vector<KeyInfo>& setting_keys() { return KEYS; }
int keep_days(const std::string& v) {
    if (v.empty()) return 0;
    size_t e = v.find_first_not_of("0123456789");
    if (e == std::string::npos) e = v.size();
    if (e == 0 || e > 6 || v.size() - e > 1) return -1;
    int n = atoi(v.c_str());
    switch (e == v.size() ? 'd' : tolower((unsigned char)v[e])) {
    case 'd': return n;
    case 'w': return n * 7;
    case 'm': return n * 30;  // ponytail: a month is 30 days, a year 365
    case 'y': return n * 365;
    }
    return -1;
}

const char* key_unit(const std::string& key) {
    static const std::map<std::string, const char*> U = {
        {"log_history", "lines"}, {"log_keep", "days, or 2w 6m 1y"}, {"scrollback", "lines"}, {"paste_confirm", "lines"}, {"history_fetch", "lines"},
        {"flood_burst", "lines"}, {"flood_interval_ms", "ms"}, {"exec_timeout", "seconds"}, {"lock_prompt_timeout", "seconds"},
        {"lock_idle", "minutes"}, {"lock_grace", "minutes"}, {"lock_web_grace", "minutes"}, {"nick_width", "chars"}, {"tab_bar_width", "columns"}, {"nicklist_width", "columns"},
        {"web_font_size", "px"}, {"web_tree_width", "px"}, {"cpu_levels", "%"}, {"mem_levels", "%"}};
    auto it = U.find(key);
    return it == U.end() ? "" : it->second;
}

const KeyInfo* key_info(const std::string& key) {
    static const std::map<std::string, const KeyInfo*> by = [] {
        std::map<std::string, const KeyInfo*> m;
        for (auto& k : KEYS) m[k.key] = &k;
        return m;
    }();
    auto it = by.find(key);
    return it == by.end() ? nullptr : it->second;
}
// state iSekur keeps in the config itself: never listed
static bool state_key(const std::string& sec, const std::string& k) {
    return (sec == "general" && k == "server_order") || k == "last_nick" || k == "open_queries" || k == "tab_order" || k == "closed_queries" || k == "bouncer" || k == "bouncer_netid";
}

// the template's keys, commented or not ("; key =", "#key ="; "# prose = ..." isn't one), by section
std::vector<std::pair<std::string, std::string>> conf_keys() {
    static std::vector<std::pair<std::string, std::string>> out;
    if (!out.empty()) return out;
    std::istringstream in(conf_template);
    std::string line, cur;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') { cur = line.substr(1, line.find(']') - 1); continue; }
        size_t a = line[0] == '#' ? 1 : line.find_first_not_of("; "), e = line.find('=');
        if (a == std::string::npos || e == std::string::npos || e < a || (line[0] == '#' && line.size() > 1 && line[1] == ' ')) continue;
        std::string k = line.substr(a, e - a);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        if (!k.empty() && k.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos) out.push_back({cur, k});
    }
    return out;
}

// a key iSekur reads in [sec] (KEYS by scope, the template's [web]/[bnc]/[keys]); [plugin.*] are the plugins' own
static bool key_known(const std::string& sec, const std::string& key) {
    if (sec.rfind("plugin.", 0) == 0 || sec == "aliases" || state_key(sec, key)) return true;  // [aliases]: any name
    if (sec == "general" || sec.rfind("server.", 0) == 0) {
        const KeyInfo* ki = key_info(key);
        return ki && ki->scope != (sec == "general" ? 'n' : 'g');
    }
    for (auto& [s2, k] : conf_keys())
        if (s2 == sec && k == key) return true;
    return false;
}

static size_t edit_dist(const std::string& a, const std::string& b) {
    std::vector<size_t> d(b.size() + 1);
    for (size_t j = 0; j <= b.size(); j++) d[j] = j;
    for (size_t i = 1; i <= a.size(); i++) {
        size_t diag = d[0];
        d[0] = i;
        for (size_t j = 1; j <= b.size(); j++) {
            size_t up = d[j];
            d[j] = std::min({d[j] + 1, d[j - 1] + 1, diag + (a[i - 1] != b[j - 1])});
            diag = up;
        }
    }
    return d[b.size()];
}

static std::string unknown_key(const std::string& sec, const std::string& key) {
    bool g = sec == "general", srv = sec.rfind("server.", 0) == 0;
    if ((g || srv) && key_info(key))
        return key + (g ? " goes in a [server.<name>] section, not [general]: ignored here" : " goes in [general], not a network's section: ignored here");
    if (g && key == "tab_bar") return "tab_bar is tab_bar_position now: ignored here";  // ponytail: just this one renamed key; a table if more come
    std::string best;
    size_t bd = 3;  // ponytail: 2 edits at most, closer than that it's a different word
    auto near = [&](const std::string& k) { if (size_t d = edit_dist(key, k); d < bd) bd = d, best = k; };
    if (g || srv) {
        for (auto& k : KEYS) near(k.key);  // one of the other section's too: that one says where it goes next
    } else
        for (auto& [s2, k] : conf_keys())
            if (s2 == sec) near(k);
    return "unknown key " + key + " in [" + sec + "], ignored" + (best.empty() ? "" : " (did you mean " + best + "?)");
}

// web_font's values; the stacks they stand for are in web/index.html (applyTheme)
static const std::vector<std::string> WEB_FONTS = {"theme", "mono", "sans", "serif", "classic", "terminal", "humanist"};

// the [general] / network keys that take one of a few words: what /set checks, and what the settings windows,
// /set <key> and Tab offer (one list, so they can't disagree)
static const std::map<std::string, std::vector<std::string>> CHOICES = {
    {"cursor", {"blink", "block", "off"}}, {"timestamp_align", {"left", "right"}}, {"timestamp_hover", {"off", "web", "term", "both"}},
    {"web_font", WEB_FONTS}, {"tab_bar_position", {"top", "left", "right"}}, {"nicklist_side", {"right", "left"}}, {"colors", {"auto", "truecolor", "256"}},
    {"join_filter", {"off", "smart", "all"}}, {"activity", {"all", "messages", "highlights"}}, {"ip_version", {"auto", "4", "6"}},
    {"ws_protocol", {"auto", "text", "binary"}}, {"bouncer_networks", {"on", "off"}}, {"bouncer_passive", {"on", "off"}}, {"bouncer_ignores", {"on", "off"}}, {"no_implicit_names", {"on", "off"}}, {"update_channel", {"stable", "nightly"}}};

// what key in [sec] takes when that is a few words: v is its value (or default), lowercased. Empty: a number or free text
static std::vector<std::string> choices_of(const std::string& sec, const std::string& k, const std::string& v) {
    bool gen = sec == "general" || sec.rfind("server.", 0) == 0;
    if (sec == "general" && k == "theme") return theme_names();
    if (gen)
        if (auto c = CHOICES.find(k); c != CHOICES.end()) return c->second;
    if (sec == "general" && k == "web_font_size") return {"12", "13", "14", "15", "16", "18", "20", "22"};
    if (sec == "web" && k == "tls") return {"auto", "true"};  // false never did anything: plain HTTP is only on localhost, which is auto
    if (v == "on" || v == "off") return {"on", "off"};
    if (v == "true" || v == "false") return {"true", "false"};
    if (v == "yes" || v == "no") return {"yes", "no"};
    return {};
}

std::vector<std::string> Core::setting_choices(const std::string& sec, const std::string& key) const {
    std::string v = ini_get(cfg, sec, key);
    if (v.empty()) v = ini_get(defaults, sec, key);
    if (v.empty() && sec.rfind("server.", 0) == 0) v = ini_get(defaults, "general", key);
    to_lower(v);
    return choices_of(sec, key, v);
}

// the comment after a key in the template ("key = value   ; what it is"), commented-out keys too; a network's key is
// found in the example network's section
std::string Core::setting_hint(const std::string& sec, const std::string& key) const {
    static const std::map<std::string, std::string> HINTS = [] {
        std::map<std::string, std::string> m;
        std::istringstream in(conf_template);
        std::string line, cur, block;  // block: the # comment lines right above (a key with no ; comment of its own says that)
        bool after_key = false;
        while (std::getline(in, line)) {
            if (!line.empty() && line[0] == '[') { cur = line.substr(1, line.find(']') - 1); if (cur.rfind("server.", 0) == 0) cur = "server."; block.clear(); continue; }
            size_t a = line.find_first_not_of("#; "), e = line.find('='), c = line.find(" ;", e == std::string::npos ? 0 : e);
            if (a == std::string::npos || line.rfind("; [", 0) == 0) { block.clear(), after_key = false; continue; }  // blank, or a commented section
            std::string k = e == std::string::npos || e < a ? "" : line.substr(a, e - a);
            while (!k.empty() && k.back() == ' ') k.pop_back();
            if (k.empty() || k.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos) {  // not a key: a comment line
                if (line[0] == '#') {
                    if (after_key) block.clear();  // a new paragraph, under keys
                    after_key = false;
                    block += (block.empty() ? "" : " ") + line.substr(line.find_first_not_of("# "));
                }
                continue;
            }
            after_key = true;
            std::string h = c == std::string::npos ? "" : line.substr(c + 2);
            size_t b = h.find_first_not_of(' ');
            h = b == std::string::npos ? block : h.substr(b);
            if (!h.empty() && !m.count(cur + "." + k)) m[cur + "." + k] = h;
        }
        return m;
    }();
    auto it = HINTS.find((sec.rfind("server.", 0) == 0 ? "server." : sec) + "." + key);
    if (it == HINTS.end() && sec.rfind("server.", 0) == 0) it = HINTS.find("general." + key);  // a [general] key a network overrides
    return it == HINTS.end() ? "" : it->second;
}

// what's wrong with key = v in [sec]: a value from a list, a theme, or the kind of value the template's default is
// (on/off, a number). Empty: nothing
std::string bad_value(const std::string& sec, const std::string& key, const std::string& v) {
    static const Ini tmpl = ini_parse(conf_template);
    bool srv = sec.rfind("server.", 0) == 0;
    if (sec == "web" && key == "tls") return v == "auto" || v == "true" ? "" : key + " = " + v + ": takes auto (HTTPS unless bound to localhost) or true (HTTPS on localhost too)";
    if (sec == "general" || srv) {
        if (key == "avatar_url")
            return v.empty() || v == "off" || (v.rfind("https://", 0) == 0 && v.size() > 8 && v.size() <= 1024 && std::none_of(v.begin(), v.end(), [](unsigned char c) { return c <= ' ' || c == 127; }))
                       ? "" : key + " = " + v + ": takes an https:// address, or off";
        if (auto c = CHOICES.find(key); c != CHOICES.end()) {
            if (std::find(c->second.begin(), c->second.end(), v) != c->second.end()) return "";
            std::string l;
            for (auto& o : c->second) l += (l.empty() ? "" : ", ") + o;
            return key + " = " + v + ": takes " + l;
        }
        if (key == "theme") {
            auto t = theme_names();
            return std::find(t.begin(), t.end(), theme_name(v)) != t.end() ? "" : "theme " + v + " not found (/theme lists them)";
        }
    }
    std::string d;  // the template's value: a network's key from its example networks, else [general]'s
    for (auto& [s, kv] : tmpl)
        if ((s == sec || (srv && (s == "general" || s.rfind("server.", 0) == 0))) && kv.count(key) && !kv.at(key).empty()) d = kv.at(key);
    static const std::set<std::string> BOOL = {"on", "off", "true", "false", "yes", "no"};
    if (BOOL.count(d)) return BOOL.count(v) || v == "1" || v == "0" ? "" : key + " = " + v + ": takes on or off";
    if (key == "log_keep") return keep_days(v) >= 0 ? "" : key + " = " + v + ": takes days (30), or 2w, 6m, 1y; 0 keeps all";
    // numbers with a range (what the code would clamp to anyway), and the ones whose default is empty (the theme's)
    static const std::map<std::string, std::pair<long, long>> RANGE = {
        {"tab_bar_width", {10, 60}}, {"nicklist_width", {8, 40}}, {"web_tree_width", {120, 600}}, {"history_fetch", {0, 500}},
        {"scrollback", {100, 0}}, {"nick_width", {0, 0}}, {"lock_grace", {0, 60}}, {"lock_web_grace", {0, 1440}}};
    auto rg = RANGE.find(key);
    bool num = rg != RANGE.end() || (!d.empty() && d.find_first_not_of("0123456789") == std::string::npos);
    if (!num) return "";
    if (v.find_first_not_of("0123456789") != std::string::npos || v.size() > 9) return key + " = " + v + ": takes a number";
    if (rg == RANGE.end()) return "";
    long n = atol(v.c_str()), lo = rg->second.first, hi = rg->second.second;
    if (hi && (n < lo || n > hi)) return key + " = " + v + ": takes " + std::to_string(lo) + "-" + std::to_string(hi);
    if (!hi && n < lo) return key + " = " + v + ": takes " + std::to_string(lo) + " or more";
    return "";
}

// '>' joins two keys; a '>' that is the key itself ("M->") comes after a '-', or ends the spec
std::pair<std::string, std::string> chord_split(const std::string& spec) {
    for (size_t i = 1; i + 1 < spec.size(); i++)
        if (spec[i] == '>' && spec[i - 1] != '-') return {spec.substr(0, i), spec.substr(i + 1)};
    return {spec, ""};
}

// a lone letter, Enter, Tab, arrows... typed on their own would stop typing: only as the second of two keys
std::string key_problem(const std::string& spec) {
    if (spec.empty() || spec.find(' ') != std::string::npos) return "that key can't be bound";
    auto [a, b] = chord_split(spec);
    bool mod = a.size() > 2 && a[1] == '-' && (a[0] == 'M' || a[0] == 'C' || a[0] == 'D');
    bool fkey = a.size() > 1 && a[0] == 'F' && a.find_first_not_of("0123456789", 1) == std::string::npos;
    if (!mod && !fkey && a != "PgUp" && a != "PgDn" && a != "Insert")
        return a + " can't be bound on its own: use it with Ctrl or Alt, or an F key";
    if (b == "Enter" || b == "Tab" || b == "Esc" || b == "Backspace") return b + " can't be the second key";
    if (!b.empty() && !chord_split(b).second.empty()) return "two keys at most";
    return "";
}

// /keys set <action> <key> replaces the action's keys, add keeps them too ("default" in the list stands for the
// built-in ones, which the terminal and the webchat each know), default goes back to them. The key is taken from the
// other actions that name it, and a key and a two-key combo starting with it can't both stay
void Core::keys_cmd(Buffer* b, const std::vector<std::string>& argv) {
    const std::string usage = "Usage: /keys set|add <action> <key> · /keys default <action>  (/help keys)";
    std::string verb = argv[0], act = argv.size() > 1 ? argv[1] : "", spec = argv.size() > 2 ? argv[2] : "";
    bool def = verb == "default";
    if ((!def && verb != "set" && verb != "add") || argv.size() != (def ? 2u : 3u)) { print(b, LK::ERROR, usage); return; }
    if (plugin_depth) { plug_print(b, LK::ERROR, "/keys " + verb + " can't be run by a plugin"); return; }
    if (!key_known("keys", act)) { print(b, LK::ERROR, "No action " + act + ": /set lists them under keys."); return; }
    if (!def)
        if (std::string m = key_problem(spec); !m.empty()) { print(b, LK::ERROR, m); return; }
    auto clash = [&](const std::string& o) {  // the same key, or one that is the other's first half
        auto x = chord_split(o), y = chord_split(spec);
        return o == spec || (x.first == y.first && x.second.empty() != y.second.empty());
    };
    auto without = [&](const std::string& list, bool& changed) {
        std::string out;
        for (auto& o : split(list, ' '))
            if (!def && clash(o)) changed = true;
            else out += (out.empty() ? "" : " ") + o;
        return out;
    };
    Ini part;
    auto& keys = cfg["keys"];
    for (auto& [other, list] : keys) {
        bool changed = false;
        std::string v = other == act ? "" : without(list, changed);
        if (changed) part["keys"][other] = v;
    }
    std::string v;
    if (verb == "set") v = spec;
    else if (verb == "add") {
        bool changed = false;
        v = keys.count(act) ? without(keys[act], changed) : "";
        if (v.empty()) v = "default";
        v += " " + spec;
    }
    part["keys"][act] = v;
    std::string err;
    for (auto& [k, val] : part["keys"]) keys[k] = val;
    cfg_changed = dirty = true;
    if (!cfg_path.empty() && !ini_save(cfg_path, part, err)) {
        for (auto& [k, val] : part["keys"]) unsaved["keys"][k] = val;
        print(b, LK::ERROR, err + " (in use until restart; /save tries again)");
        return;
    }
    for (auto& [k, val] : part["keys"]) unsaved["keys"].erase(k), set_was["keys"].erase(k);
    if (unsaved["keys"].empty()) unsaved.erase("keys");
    if (set_was["keys"].empty()) set_was.erase("keys");
    did(b, "keys." + act + " = " + (v.empty() ? "(default)" : v) + "  (saved)");
}

// from the size the webchat shows now (yours, else the theme's, else 16); 8-40 is what the page takes
int Core::web_font_step(int d) {
    int was = atoi(ini_get(cfg, "general", "web_font_size", look(true).lay("font_size", "")).c_str());
    if (was < 8 || was > 40) was = 16;
    int n = std::clamp(was + d, 8, 40);
    if (n == was) return n;
    std::string v = cfg["general"]["web_font_size"] = std::to_string(n), err;
    unsaved["general"].erase("web_font_size"), set_was["general"].erase("web_font_size");
    if (cfg_path.empty() || !ini_save(cfg_path, Ini{{"general", {{"web_font_size", v}}}}, err)) unsaved["general"]["web_font_size"] = v;
    if (unsaved["general"].empty()) unsaved.erase("general");
    if (set_was["general"].empty()) set_was.erase("general");
    notify(Ev::TINT, nullptr);  // not THEME: that resends every tab's lines, and the page only needs the new size
    return n;
}

std::vector<std::string> conf_check(const std::string& path) {
    std::ifstream f(path);
    if (!f) return {"can't read " + path};
    std::stringstream ss;
    ss << f.rdbuf();
    std::string was = theme_dir;  // its themes, as this file would load them
    theme_dir = ini_get(ini_parse(ss.str()), "general", "theme_dir", "themes");
    std::vector<std::string> out;
    auto say = [&](int n, const std::string& m) { out.push_back("line " + std::to_string(n) + ": " + m); };
    std::map<std::string, std::map<std::string, int>> seen;  // [sec] key -> the line setting it
    std::string line, sec;
    bool sec_ok = true;
    for (int n = 1; std::getline(ss, line); n++) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        if (t[0] == '[') {
            if (t.back() != ']') {
                say(n, t + " has no closing ]: " + (sec.empty() ? "the keys below it are ignored" : "the keys below it go to [" + sec + "]"));
                continue;
            }
            sec = trim(t.substr(1, t.size() - 2));
            bool srv = sec.rfind("server.", 0) == 0;
            sec_ok = sec == "general" || sec.rfind("plugin.", 0) == 0 || (srv && server_name_ok(sec.substr(7)));
            for (auto& [s2, k] : conf_keys()) sec_ok |= !srv && s2 == sec;
            if (!sec_ok) say(n, "unknown section [" + sec + "], its keys are ignored" + (srv ? " (a network's name takes letters, digits, . _ -)" : ""));
            continue;
        }
        size_t eq = t.find('=');
        if (eq == std::string::npos) { say(n, "not a key = value line, ignored: " + t); continue; }
        std::string key = trim(t.substr(0, eq)), v = t.substr(eq + 1);
        if (size_t sc = v.find(" ;"); sc != std::string::npos) v.erase(sc);  // as ini_parse reads it
        v = trim(v);
        if (sec.empty()) { say(n, key + " is outside any [section], ignored"); continue; }
        if (!sec_ok) continue;  // its section said so already
        if (auto it = seen[sec].find(key); it != seen[sec].end() && key != "perform")  // perform: one line per command
            say(n, key + " is set again in [" + sec + "] (line " + std::to_string(it->second) + "): this one counts");
        seen[sec][key] = n;
        if (!key_known(sec, key)) { say(n, unknown_key(sec, key)); continue; }
        if (v.empty()) continue;  // "key =": the default
        if (cfg_secret(key) && v.rfind("enc:", 0) == 0) {
            if (!cfg_secret_opens(path, v)) say(n, key + " can't be decrypted (secret.key next to the config is missing or another one): set it again");
        } else if (std::string m = bad_value(sec, key, v); !m.empty())
            say(n, m);
    }
    theme_dir = was;
    return out;
}

// a [section]'s unsaved keys, written to the config now: the whole section's, since a /server one isn't in the file yet
static bool save_section(Core& c, const std::string& sec, Buffer* b) {
    Ini part;
    part[sec] = c.unsaved[sec];
    c.unsaved.erase(sec);
    std::string err;
    if (ini_save(c.cfg_path, part, err)) return true;
    c.unsaved[sec].insert(part[sec].begin(), part[sec].end());
    c.print(b, LK::ERROR, err);
    return false;
}

// A network logs in one way: SASL (an account), a certificate, NickServ or a server password. What each one sets, in the
// order /login asks it, and the keys it clears with them; the first key says a network uses it. The webchat's Servers
// window has the same four in its Login picker. Choosing another one, or none, clears the old one's keys
struct LoginStep { const char *key, *label; bool hidden; };
struct LoginKind { const char *name, *title, *note; std::vector<LoginStep> steps; std::vector<const char*> also; };
static const std::vector<LoginKind> LOGINS = {
    {"sasl", "SASL login", "your services account", {{"sasl_user", "account name", false}, {"sasl_pass", "password", true}}, {"sasl_mech"}},
    {"cert", "Certificate login", "a .pem with its key in it (CertFP)\nKey apart: /set server.<name>.key", {{"cert", "certificate file", false}}, {"key"}},
    {"nickserv", "NickServ login", "for networks without SASL", {{"nickserv_pass", "NickServ password", true}}, {}},
    {"password", "Server password", "for bouncers: user/network:pass", {{"password", "server password", true}}, {}},
};
static const LoginKind* login_kind(const std::string& n) {
    for (auto& k : LOGINS)
        if (n == k.name) return &k;
    return nullptr;
}

// the next question of a login, its answers so far in vals; fin gets them all. (An empty line cancels a question, and that ends it)
static void login_step(Core& c, Buffer* b, const LoginKind* k, const std::string& net, size_t i, std::vector<std::string> vals,
                       std::function<void(const std::vector<std::string>&)> fin) {
    if (i == k->steps.size()) { fin(vals); return; }
    const LoginStep& st = k->steps[i];
    std::vector<std::string> info = {"For " + net};
    for (auto& l : split(k->note, '\n')) info.push_back(l);
    if (std::any_of(k->steps.begin(), k->steps.end(), [](const LoginStep& x) { return x.hidden; })) info.push_back("Saved encrypted in the config.");
    c.ask_pass(b, st.label, [&c, b, k, net, i, vals, fin](const std::string& v) mutable {
        vals.push_back(v);
        login_step(c, b, k, net, i + 1, vals, fin);
    }, st.hidden, k->title, info);
}

// /login and /server -login: asks for what the method needs (method "none": nothing, it only clears), clears the keys of the
// login the network had, writes the new ones and tells the servers (save: to the config now, else /save keeps them).
// done(true) after that, done(false) when it couldn't be saved
void Core::login_ask(Buffer* b, const std::string& net, const std::string& method, bool save, std::function<void(bool)> done) {
    const LoginKind* want = login_kind(method);
    std::string sec = "server." + net;
    auto fin = [this, b, net, sec, want, save, done](const std::vector<std::string>& vals) {
        auto put = [&](const char* k, const std::string& v) { cfg[sec][k] = unsaved[sec][k] = v; };
        const LoginKind* had = nullptr;
        for (auto& k : LOGINS)
            if (!had && !ini_get(cfg, sec, k.steps[0].key).empty()) had = &k;
        if (had && had != want) {
            for (auto& st : had->steps) if (!ini_get(cfg, sec, st.key).empty()) put(st.key, "");
            for (auto k : had->also) if (!ini_get(cfg, sec, k).empty()) put(k, "");
        }
        for (size_t i = 0; want && i < vals.size(); i++) put(want->steps[i].key, vals[i]);
        for (auto& sv : servers)
            if (sv->cfg.name == net) sv->cfg = server_cfg(net);
        if (save && !save_section(*this, sec, b)) { if (done) done(false); return; }
        did(b, want ? net + ": " + want->title + (save ? " saved" : " set") + (want->steps[0].hidden ? "" : ", " + vals[0])
                                : "No login for " + net + (had ? ": the " + std::string(had->title) + " is gone" : ""));
        for (auto& sv : servers)
            if (save && sv->cfg.name == net && sv->state != SS::DISCONNECTED) info_note(b, "Connected already: /reconnect logs in with it");
        if (done) done(true);
    };
    if (want) login_step(*this, b, want, net, 0, {}, fin);
    else fin({});
}

std::vector<Core::SetRow> Core::setting_rows() const {
    std::vector<SetRow> out;
    auto add = [&](const std::string& sec, const std::string& k, const std::string& def, const std::string& grp) -> SetRow& {
        SetRow r{sec, k, ini_get(cfg, sec, k), def, unsaved.count(sec) && unsaved.at(sec).count(k), secret_key(k), {}, grp, {}, {}, false, {}, key_unit(k)};
        bool srv = sec.rfind("server.", 0) == 0;
        r.cat = sec == "general" ? "general/" + grp : srv ? sec + "/" + grp : sec;
        r.head = sec == "general" ? grp : srv ? "⇢ " + sec.substr(7) + " · " + grp : "[" + sec + "]";
        std::string v = r.val.empty() ? def : r.val;
        to_lower(v);
        r.choices = choices_of(sec, k, v);
        out.push_back(r);
        return out.back();
    };
    // what [general] uses when a key isn't set: the template's value (the theme's timestamp and nick column)
    auto gdef = [&](const std::string& k) {
        std::string t = theme_def(theme, k);
        if (t.empty()) t = code_def(cfg_path, "general", k);
        return t.empty() ? ini_get(defaults, "general", k) : t;
    };
    std::vector<std::string> nets;
    for (auto& [sec, kv] : cfg)
        if (sec.rfind("server.", 0) == 0 && !temp(sec.substr(7))) nets.push_back(sec);  // a temporary /server isn't one to manage
    // [general], by topic; a key a network overrides says where
    for (auto& k : KEYS) {
        if (k.scope == 'n') continue;
        SetRow& r = add("general", k.key, gdef(k.key), k.grp);
        if (k.scope == 'b')
            for (auto& sec : nets)
                if (std::string v = ini_get(cfg, sec, k.key); !v.empty())
                    r.over += (r.over.empty() ? "" : ", ") + sec.substr(7) + ": " + (secret_key(k.key) ? "********" : v);
    }
    auto unknown = [&](const std::string& sec) {  // keys in the config iSekur doesn't know (typos, old ones): Other
        if (cfg.count(sec))
            for (auto& [k, v] : cfg.at(sec))
                if (!key_info(k) && !state_key(sec, k)) add(sec, k, "", "Other");
    };
    unknown("general");
    // each network: its own keys, with what it uses when they aren't set (server_cfg's fallbacks), and
    // every [general] key it can override: not set here, it inherits [general]'s
    for (auto& sec : nets) {
        ServerCfg d = server_cfg(sec.substr(7));
        std::map<std::string, std::string> uses = {
            {"name", d.name}, {"host", d.host}, {"port", std::to_string(d.port)}, {"tls", d.tls ? "true" : "false"},
            {"tls_verify", d.tls_verify ? "true" : "false"}, {"autoconnect", d.autoconnect ? "true" : "false"}, {"cap", d.cap ? "true" : "false"}, {"noproxy", d.noproxy ? "true" : "false"}, {"ip_version", d.ipv ? std::to_string(d.ipv) : "auto"},
            {"ws_protocol", d.ws_proto == 1 ? "text" : d.ws_proto == 2 ? "binary" : "auto"},
            {"auto_identify", d.auto_identify ? "true" : "false"}, {"encoding", d.encoding.empty() ? "utf-8" : d.encoding}, {"nick", d.nick}, {"altnick", d.altnick}, {"user", d.user}, {"realname", d.realname}, {"join_wait", d.join_wait ? "on" : "off"}, {"bouncer_networks", d.bouncer_networks ? "on" : "off"}, {"bouncer_passive", d.passive ? "on" : "off"}, {"bouncer_ignores", d.bouncer_ignores ? "on" : "off"}, {"no_implicit_names", d.no_names ? "on" : "off"}};
        for (auto& k : KEYS) {
            if (k.scope == 'g') continue;
            auto u = uses.find(k.key);
            SetRow& r = add(sec, k.key, u != uses.end() ? u->second : k.scope == 'b' ? ini_get(cfg, "general", k.key, gdef(k.key)) : "", k.grp);
            if (k.key == std::string("name")) r.val = d.name;  // not a key: the section's name, renamed by /server rename
            r.shared = k.scope == 'b';
        }
        unknown(sec);
    }
    // the other sections ([web], [keys]...): the template's keys in its order, then the config's
    std::vector<std::string> secs;
    for (auto& [sec, k] : conf_keys())
        if (sec != "general" && sec.rfind("server.", 0) != 0 && std::find(secs.begin(), secs.end(), sec) == secs.end()) secs.push_back(sec);
    for (auto& [sec, kv] : cfg)  // [plugin.*]: /plugin's
        if (sec != "general" && sec.rfind("server.", 0) != 0 && sec.rfind("plugin.", 0) != 0 && std::find(secs.begin(), secs.end(), sec) == secs.end()) secs.push_back(sec);
    for (auto& sec : secs) {
        std::vector<std::string> ks;
        for (auto& [s2, k] : conf_keys())
            if (s2 == sec && defaults.count(sec) && defaults.at(sec).count(k) && std::find(ks.begin(), ks.end(), k) == ks.end()) ks.push_back(k);
        if (cfg.count(sec))
            for (auto& [k, v] : cfg.at(sec))
                if (std::find(ks.begin(), ks.end(), k) == ks.end()) ks.push_back(k);
        for (auto& k : ks) {
            std::string d = ini_get(defaults, sec, k);
            add(sec, k, d.empty() ? code_def(cfg_path, sec, k) : d, "");
        }
    }
    return out;
}

// what a [server.<name>] can be called
bool server_name_ok(const std::string& n) {
    return !n.empty() && n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos;
}

bool parse_irc_target(const std::string& arg, IrcTarget& t) {
    t = IrcTarget{};
    std::string rest = arg, scheme = "irc";
    if (size_t p = arg.find("://"); p != std::string::npos) scheme = arg.substr(0, p), rest = arg.substr(p + 3), to_lower(scheme);
    if (scheme != "irc" && scheme != "ircs") return false;
    t.tls = scheme == "ircs";
    size_t sl = rest.find('/');
    std::string hp = rest.substr(0, sl), path = sl == std::string::npos ? "" : rest.substr(sl + 1);
    if (size_t at = hp.rfind('@'); at != std::string::npos) hp.erase(0, at + 1);
    if (!hp.empty() && hp[0] == '[') {  // [2001:db8::1]:6697
        size_t e = hp.find(']');
        if (e == std::string::npos) return false;
        t.host = hp.substr(1, e - 1);
        if (e + 1 < hp.size()) {
            if (hp[e + 1] != ':') return false;
            t.port = hp.substr(e + 2);
        }
    } else if (size_t c = hp.find(':'); c != std::string::npos && c == hp.rfind(':')) t.host = hp.substr(0, c), t.port = hp.substr(c + 1);
    else t.host = hp;  // a bare IPv6 address has several colons: no port
    if (t.host.empty() || t.host[0] == '-' || t.host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-:") != std::string::npos) return false;
    if (!t.port.empty() && (t.port.size() > 5 || t.port.find_first_not_of("0123456789") != std::string::npos || atoi(t.port.c_str()) < 1 || atoi(t.port.c_str()) > 65535)) return false;
    path.resize(std::min(path.size(), path.find_first_of("?;")));  // ?key=... and ;options: not used
    for (auto& c : split(path, ',')) {
        std::string ch;
        for (size_t i = 0; i < c.size(); i++)  // %23 is how a URL spells #
            if (c[i] == '%' && i + 2 < c.size() && isxdigit((unsigned char)c[i + 1]) && isxdigit((unsigned char)c[i + 2]))
                ch += (char)strtol(c.substr(i + 1, 2).c_str(), nullptr, 16), i += 2;
            else ch += c[i];
        if (ch.empty()) continue;
        if (!strchr("#&+!", ch[0])) ch.insert(0, "#");
        if (ch.size() < 2 || ch.size() > 50 || std::any_of(ch.begin(), ch.end(), [](char x) { return (unsigned char)x <= ' ' || x == 0x7f || x == ','; })) return false;
        t.chans.push_back(ch);
    }
    return true;
}

// the name /server gives a new network, from the arguments typed: its -name, else the address (no brackets or port, a ws URL's
// host) with what a [server.x] can't have turned to -
std::string new_server_name(const std::string& line) {
    std::string addr;
    auto w = split(line, ' ');
    for (size_t i = 0; i < w.size(); i++) {
        const std::string& a = w[i];
        if (a == "-name" && i + 1 < w.size()) return w[i + 1];
        if (a.empty() || a[0] != '-') { if (addr.empty() && !a.empty()) addr = a; }
        else if (a == "-nick" || a == "-login" || a == "-host" || a == "-cmdspeed" || a == "-cmdmax") i++;  // its value, not the address
    }
    if (addr.empty()) return "";
    if (addr[0] == '[') addr = addr.substr(1, addr.find(']') == std::string::npos ? std::string::npos : addr.find(']') - 1);
    std::string wh, wpath;
    int wport;
    bool wtls;
    if (ws_url(addr, wh, wport, wpath, wtls)) addr = wh;
    for (char& ch : addr) if (!server_name_ok(std::string(1, ch))) ch = '-';
    return addr;
}

std::string Server::label() const { return network.empty() || cfg.name != new_server_name(cfg.host) ? cfg.name : network; }

// a network's new name: its [server.x] (in the file at once, comments kept), unsaved changes, place in server_order,
// tab, logs folder (when the new one isn't there yet: logs are never merged) and its tabs' kept history.
// Only a local label: no reconnect
bool Core::rename_server(Buffer* b, const std::string& from, const std::string& to) {
    std::string os = "server." + from, ns = "server." + to, err;
    Server* t = nullptr;
    for (auto& sv : servers)
        if (sv->cfg.name == from) t = sv.get();
    if (!t && !cfg.count(os)) { print(b, LK::ERROR, "No server named " + from); return false; }
    if (from == to) return true;
    if (!server_name_ok(to)) { print(b, LK::ERROR, "A server name can have letters, digits, . _ and - only"); return false; }
    bool taken = cfg.count(ns);
    for (auto& sv : servers) taken = taken || sv->cfg.name == to;
    if (taken) { print(b, LK::ERROR, "There's a server named " + to + " already"); return false; }
    if (!cfg_path.empty() && !ini_rename_section(cfg_path, os, ns, err)) { print(b, LK::ERROR, err); return false; }
    std::string old_logs = t ? log_folder(t) : "";
    for (auto& p : bufs)
        if (t && p->srv == t) log_close(p.get());  // reopened in the new folder
    for (Ini* m : {&cfg, &unsaved, &set_was})
        if (m->count(os)) (*m)[ns] = std::move((*m)[os]), m->erase(os);
    if (temp_servers.erase(from)) temp_servers.insert(to);
    for (auto& [sec, kv] : cfg)  // a bouncer's networks follow it
        if (sec.rfind("server.", 0) == 0 && ini_get(cfg, sec, "bouncer") == from) {
            kv["bouncer"] = to;
            if (unsaved.count(sec) && unsaved[sec].count("bouncer")) unsaved[sec]["bouncer"] = to;
            else if (!cfg_path.empty() && !ini_save(cfg_path, Ini{{sec, {{"bouncer", to}}}}, err)) unsaved[sec]["bouncer"] = to;
        }
    for (auto& sv : servers)
        if (sv->cfg.bouncer == from) sv->cfg.bouncer = to;
    auto ord = split(ini_get(cfg, "general", "server_order"), ',');
    if (std::find(ord.begin(), ord.end(), from) != ord.end()) {
        std::string v;
        for (auto& n : ord) v += (v.empty() ? "" : ",") + (n == from ? to : n);
        cfg["general"]["server_order"] = v;
        if (!ini_save(cfg_path, Ini{{"general", {{"server_order", v}}}}, err)) unsaved["general"]["server_order"] = v;
    }
    hist_read();
    for (auto it = hist_cache.begin(); it != hist_cache.end();)
        if (it->first.rfind(from + "\t", 0) == 0) hist_cache[to + it->first.substr(from.size())] = std::move(it->second), it = hist_cache.erase(it);
        else ++it;
    std::string note;
    if (t) {
        t->cfg.name = to;
        for (auto& p : bufs)
            if (p->srv == t) {
                if (p->type == BT::STATUS) p->name = to;
                notify(Ev::BUFFER, p.get());
            }
        std::string new_logs = log_folder(t);
        struct stat st;
        if (old_logs != new_logs && stat(old_logs.c_str(), &st) == 0) {
            if (stat(new_logs.c_str(), &st) == 0) note = " (its logs stay in " + old_logs + ": " + new_logs + " exists)";
            else if (rename(old_logs.c_str(), new_logs.c_str()) != 0) note = " (its logs stay in " + old_logs + ": " + strerror(errno) + ")";
        }
    }
    save_history();
    dirty = true;
    did(b, "Renamed " + from + " to " + to + note);
    return true;
}

// [server.<name>] with [general] fallbacks; also re-read by /set
ServerCfg Core::server_cfg(const std::string& name) const {
    std::string gnick = ini_get(cfg, "general", "nick", login_name());
    std::string sec = "server." + name;
    ServerCfg sc;
    sc.name = name;
    sc.bouncer = ini_get(cfg, sec, "bouncer"), sc.netid = ini_get(cfg, sec, "bouncer_netid");
    std::string up = sc.bouncer.empty() || sc.bouncer == name ? "" : "server." + sc.bouncer;
    // a bouncer's network (soju.cpp): its address, login and identity are the bouncer's unless set here
    auto get = [&](const char* k, const std::string& def = "") {
        return ini_get(cfg, !up.empty() && ini_get(cfg, sec, k).empty() && !ini_get(cfg, up, k).empty() ? up : sec, k, def);
    };
    sc.bouncer_networks = is_on(ini_get(cfg, sec, "bouncer_networks", "on"));
    sc.host = get("host", sc.name);
    sc.tls = is_on(get("tls", "false"));
    sc.port = atoi(get("port").c_str());
    if (sc.port <= 0 || sc.port > 65535) sc.port = sc.tls ? 6697 : 6667;  // port 0 or junk: the usual one
    {  // host = wss://host[:port]/path: IRC over WebSocket. The scheme says TLS, the URL the port; tls_verify still applies
        std::string wh;
        int wp;
        bool wtls;
        if (ws_url(sc.host, wh, wp, sc.ws, wtls)) sc.host = wh, sc.port = wp, sc.tls = wtls;
    }
    sc.tls_verify = is_on(get("tls_verify", "true"));
    sc.autoconnect = is_on(get("autoconnect", "true"));
    sc.auto_identify = is_on(get("auto_identify", "true"));
    sc.encoding = ini_get(cfg, sec, "encoding");
    sc.vhost = get("vhost");
    if (sc.vhost.size() > 2 && sc.vhost.front() == '[' && sc.vhost.back() == ']') sc.vhost = sc.vhost.substr(1, sc.vhost.size() - 2);  // [2001:db8::1] as in /server
    sc.cap = is_on(get("cap", "true"));
    sc.no_names = is_on(get("no_implicit_names", "off"));
    sc.passive = is_on(get("bouncer_passive", "off"));
    sc.bouncer_ignores = is_on(get("bouncer_ignores", "off"));
    sc.noproxy = is_on(get("noproxy", "false"));
    sc.ipv = get("ip_version") == "4" ? 4 : get("ip_version") == "6" ? 6 : 0;
    std::string wsp = get("ws_protocol");
    to_lower(wsp);
    sc.ws_proto = wsp == "text" ? 1 : wsp == "binary" ? 2 : 0;
    std::string enc = sc.encoding;
    if (to_lower(enc) == "utf-8" || enc == "utf8") sc.encoding.clear();  // the default, spelled out
    sc.nick = get("nick", gnick);
    sc.altnick = get("altnick", ini_get(cfg, "general", "altnick", sc.nick + "_"));
    sc.user = get("user", ini_get(cfg, "general", "user", sc.nick));
    sc.realname = get("realname", ini_get(cfg, "general", "realname", "iSekur user"));
    sc.pass = get("password");
    sc.sasl_user = get("sasl_user");
    sc.sasl_pass = get("sasl_pass");
    sc.sasl_mech = get("sasl_mech");
    sc.cert = get("cert");
    sc.key = get("key");
    sc.nickserv_pass = ini_get(cfg, sec, "nickserv_pass");
    for (auto& e : split(ini_get(cfg, sec, "autojoin"), ','))
        if (auto w = split(e, ' '); !w.empty()) sc.autojoin.push_back(w[0] + (w.size() > 1 ? " " + w[1] : ""));
    sc.umodes = ini_get(cfg, sec, "umodes");
    sc.perform = perform_lines(ini_get(cfg, sec, "perform"));
    sc.join_wait = is_on(ini_get(cfg, sec, "join_wait", "on"));
    return sc;
}

Server* Core::add_server(const ServerCfg& sc) {
    auto s = std::make_unique<Server>();
    s->cfg = sc;
    s->last_nick = ini_get(cfg, "server." + sc.name, "last_nick");  // the nick it had when iSekur stopped
    s->nick = s->last_nick.empty() ? sc.nick : s->last_nick;
    Server* sp = s.get();
    servers.push_back(std::move(s));
    sp->status = open(sp, BT::STATUS, sc.name);
    if (sp->twitch())  // a new tab, not each reconnect
        for (auto& l : twitch_banner()) add(sp->status, Line{time(nullptr), LK::INFO, "", l, false, false, true});
    load_flood(sp);
    for (auto& q : split(ini_get(cfg, "server." + sc.name, "open_queries"), ' '))  // open when iSekur stopped
        if (!q.empty()) open(sp, BT::QUERY, q);
    for (auto& e : split(ini_get(cfg, "server." + sc.name, "e2e_keys"), ','))  // "#chan:b64key", see e2e_keep
        if (size_t c = e.rfind(':'); c != std::string::npos && unb64(e.substr(c + 1)).size() == 32)
            sp->chan_e2e[irc_lower(e.substr(0, c))] = unb64(e.substr(c + 1));
    return sp;
}

void Core::load_flood(Server* s) {
    s->flood_burst = std::max(1, atoi(opt(s, "flood_burst", "5").c_str()));
    s->flood_ms = atoi(opt(s, "flood_interval_ms", "2000").c_str());
}

// The build id only shows when it says more than the version (untagged or
// modified builds); release tarballs without git just say "iSekur 0.6.3".
std::string version_string() {
    std::string build = ISEKUR_BUILD, v = "iSekur " ISEKUR_VERSION;
    return build.empty() || build == "v" ISEKUR_VERSION ? v : v + " (" + build + ")";
}

static std::string os_string() {
    utsname u{};
    return uname(&u) == 0 ? std::string(u.sysname) + " " + u.release + "/" + u.machine : "unknown OS";
}

// /bug only says where and what to paste: nothing is sent
void Core::bug(Buffer* b) {
    std::string l = build_label();
    print(b, LK::INFO, "\x02Report a bug:\x02 https://github.com/gcanosa/iSekur/issues/new?template=bug.yml or ask in #iSekur on irc.sekurnet.org");
    print(b, LK::INFO, "  Copy this into it: " + version_string() + (l.empty() ? "" : " " + irc_lower(l)) + " \u00b7 " + os_string() + " \u00b7 " + OpenSSL_version(OPENSSL_VERSION));
    if (l == "NIGHTLY") print(b, LK::INFO, "  Back to the releases: /set update_channel stable, then /update");
}

// irssi/BitchX style: client, version, where it runs, a tagline and a link
std::string ctcp_version() {
    return version_string() + " :: " + os_string() +
           " :: modern, secure, lightweight & powerful IRCv3 client :: https://gcanosa.github.io/isekur-site/";
}

// ---- buffers ---------------------------------------------------------------
Buffer* Core::find(Server* s, const std::string& name) {
    std::string n = s ? s->lower(name) : irc_lower(name);
    for (auto& b : bufs)
        if (b->srv == s && b->type != BT::STATUS && (s ? s->lower(b->name) : irc_lower(b->name)) == n) return b.get();
    return nullptr;
}

int Core::index_of(Buffer* b) const {
    for (size_t i = 0; i < bufs.size(); i++)
        if (bufs[i].get() == b) return (int)i;
    return -1;
}

int Core::num(const Buffer* b) const {
    int n = 0;
    for (auto& p : bufs) {
        n += p->srv != nullptr;
        if (p.get() == b) return b->srv ? n : p == bufs.front() ? 0 : -1;
    }
    return -1;
}

Buffer* Core::by_num(const std::string& s) const {
    if (s.empty() || s.size() > 6 || s.find_first_not_of("0123456789") != std::string::npos || bufs.empty()) return nullptr;
    int n = atoi(s.c_str());
    if (!n) return bufs.front().get();
    for (auto& p : bufs)
        if (p->srv && !--n) return p.get();
    return nullptr;
}

void Core::go_console() {
    Buffer* home = bufs.front().get();
    if (active != home) return select(home);
    for (auto& p : bufs)
        if (p->id == console_from) return select(p.get());
}

void Core::hist_read() {
    if (hist_loaded) return;
    hist_loaded = true;
    FILE* f = fopen(cfg_side(cfg_path, "history").c_str(), "r");
    if (!f) return;
    std::vector<Line>* cur = nullptr;
    char row[4096];
    while (fgets(row, sizeof row, f)) {
        std::string r = row;
        if (!r.empty() && r.back() == '\n') r.pop_back();
        Line l;
        if (r.rfind("=== ", 0) == 0) cur = &hist_cache[r.substr(4)];
        else if (cur && parse_log_line(r, l)) cur->push_back(l);
    }
    fclose(f);
}

// <config>.history: "=== server\tname" then that tab's rows in the log format. Private, written whole
// ponytail: tabs never reopened stay in it forever; prune by age if it ever grows
void Core::save_history() {
    if (cfg_path.empty()) return;
    hist_saved = now_ms();
    for (auto& sv : servers) save_open_queries(*this, sv.get()), save_tab_order(*this, sv.get());
    hist_read();  // first: the tabs not open now keep their lines
    auto rows = hist_cache;
    for (auto& b : bufs) {
        Server* s = b->srv;
        if (!s || (b->type != BT::CHANNEL && b->type != BT::QUERY) || b->name[0] == '*') continue;
        int n = atoi(opt(s, "log_history", "200").c_str());
        if (n <= 0 || opt_on(s, "log", false) || !opt_on(s, "keep_history", true)) continue;
        auto& v = rows[s->cfg.name + "\t" + irc_lower(b->name)];
        v.clear();
        for (auto& l : b->lines)
            if (!l.nolog) v.push_back(l);
        if (v.size() > (size_t)n) v.erase(v.begin(), v.end() - n);
    }
    std::string path = cfg_side(cfg_path, "history"), tmp = path + ".tmp";
    bool any = false;
    for (auto& kv : rows) any |= !kv.second.empty();
    if (!any) { unlink(path.c_str()); return; }  // nothing kept: no file, not an empty one
    mode_t old = umask(077);  // chat lines are private, like the logs
    FILE* f = fopen(tmp.c_str(), "w");
    int err = errno;
    umask(old);
    if (f) {
        for (auto& [key, v] : rows) {
            if (v.empty()) continue;
            fprintf(f, "=== %s\n", key.c_str());
            for (auto& l : v) fprintf(f, "%s\n", log_fmt(l).c_str());
        }
        if (fclose(f) == 0 && rename(tmp.c_str(), path.c_str()) == 0) { hist_warned = false; return; }
        err = errno;
        unlink(tmp.c_str());
    }
    // a service whose config folder isn't writable (the .conf itself can be) lost every chat silently: say so, once
    if (!hist_warned)
        hist_warned = true, print(nullptr, LK::ERROR, "Can't save the chat history to " + path + ": " + strerror(err) +
                                  ". Tabs won't show their last lines after a restart: make that folder writable, or keep_history = off");
}

Buffer* Core::open(Server* s, BT t, const std::string& name) {
    if (t != BT::STATUS)
        if (Buffer* b = find(s, name)) return b;
    auto b = std::make_unique<Buffer>();
    b->id = next_id++, b->type = t, b->name = name, b->srv = s;
    if (t == BT::CHANNEL) {
        std::string jf = opt(s, "join_filter", "off");  // the default of /quiet, per server too
        b->quiet = jf == "all", b->smart = jf == "smart";
        if (!b->quiet && opt_on(s, "typing_effect", false)) b->quiet = b->quiet_typing = true;  // joins and parts would be noise among typed lines
    }
    Buffer* bp = b.get();
    // keep each server's buffers together, status first; those without one (a plugin's, *guide, *about) under the console
    size_t pos = bufs.size();
    for (size_t i = 0; i < bufs.size(); i++)
        if (bufs[i]->srv == s) pos = i + 1;
    if (s && t != BT::STATUS) {  // tab_order knows it: before the first tab that was after it (one it doesn't know counts as after)
        auto ord = split(ini_get(cfg, "server." + s->cfg.name, "tab_order"), ' ');
        auto rank = [&](const std::string& n) {
            for (size_t i = 0; i < ord.size(); i++)
                if (ord[i] == s->lower(n) || ord[i] == "!" + s->lower(n)) return i;
            return ord.size();
        };
        if (size_t me = rank(name); me < ord.size()) {
            bp->placed = ord[me][0] == '!';
            for (size_t i = 0; i < pos; i++)
                if (bufs[i]->srv == s && bufs[i]->type != BT::STATUS && rank(bufs[i]->name) > me && (bufs[i]->name != "*snotices" || bufs[i]->placed)) { pos = i; break; }
        }
    }
    if (s && t == BT::QUERY && name == "*snotices" && !bp->placed)  // the first of its network, unless /move put it elsewhere
        pos = (size_t)index_of(s->status) + 1;
    bufs.insert(bufs.begin() + (long)pos, std::move(b));
    if (s && t != BT::STATUS) load_history(bp);
    if (t == BT::QUERY) query_watch(s, name, true);
    if (!active) active = bp;
    dirty = true;
    notify(Ev::BUFFER, bp);
    return bp;
}

void Core::close(Buffer* b, const std::string& part_msg) {
    Server* s = b->srv;
    if (b->type == BT::STATUS) {
        if (!s) { print(b, LK::ERROR, "Can't close the main window; use /exit"); return; }
        if (s->state != SS::DISCONNECTED) {
            s->user_quit = true;
            s->send_now("QUIT :" + bye(s, "quit_message"));
            if (s->conn.st == Conn::OPEN) s->conn.pump(0, s->inbuf);  // best-effort flush
            disconnect(s, "");
        }
        for (auto& n : bouncer_children(s->cfg.name))  // a temporary bouncer takes its networks along
            if (std::string err; temp(n) && temp(s->cfg.name)) drop_server(n, err);
        s->closing = true;  // its private chats go with it, not closed one by one: they're back when it is
        for (size_t i = bufs.size(); i-- > 0;)
            if (bufs[i]->srv == s && bufs[i].get() != b) close(bufs[i].get());
        // a /server one not saved yet goes too, or a later /save would bring it back on the next start
        std::string sec = "server." + s->cfg.name;
        if (unsaved.count(sec) && (unsaved[sec].count("host") || unsaved[sec].count("bouncer"))) cfg.erase(sec), unsaved.erase(sec);
        temp_servers.erase(s->cfg.name);
    } else if (b->type == BT::CHANNEL && b->joined && s) {  // /part, /close and Ctrl+W all end here
        std::string msg = part_msg.empty() ? bye(s, "part_message") : part_msg;
        s->send("PART " + b->name + (s->twitch() || msg.empty() ? "" : " :" + msg));  // Twitch has no part messages
        print(s->status, LK::INFO, "You left " + b->name);
    }
    if (s && b->type == BT::CHANNEL && !s->closing) autojoin_sync(s, b->name, false);  // a server tab closing takes its channels along: they stay
    if (s && b->type == BT::QUERY) query_watch(s, b->name, false);
    if (s && b->type == BT::QUERY && b->name[0] != '*' && !s->closing) query_shut(*this, s, b);
    if (pass_buf == b) pass_buf = nullptr, pass_done = nullptr;
    if (s && b->name == "*raw" && b->type == BT::QUERY) s->raw_hook = nullptr;  // /rawlog stops with its tab
    log_close(b);
    bool drop_server = s && b->type == BT::STATUS;
    crumb("close", b->type == BT::STATUS ? "status" : b->type == BT::CHANNEL ? "channel" : "query");
    int i = index_of(b);
    notify(Ev::CLOSE, b);
    if (active == b) active = bufs[(size_t)(i > 0 ? i - 1 : 1 % bufs.size())].get();
    bufs.erase(bufs.begin() + i);
    if (active == b) active = bufs.empty() ? nullptr : bufs[0].get();
    if (split_buf == b || split_buf == active) split_buf = nullptr;  // its pane closes with it
    if (drop_server)  // its transfers go with it
        dccs.erase(std::remove_if(dccs.begin(), dccs.end(), [&](auto& d) { return d->srv == s; }), dccs.end());
    if (drop_server)  // after the buffer: listeners may still read b->srv
        servers.erase(std::remove_if(servers.begin(), servers.end(),
                                     [&](auto& p) { return p.get() == s; }),
                      servers.end());
    dirty = true;
}

// /split [N|name|off]: a second pane with another tab, next to the current one
void Core::split_cmd(Buffer* b, const std::string& args) {
    auto label = [&](Buffer* t) { return num_tag(t) + (t->srv && t->type == BT::STATUS ? t->srv->cfg.name : t->name); };
    // "side", "stack" or "auto" anywhere: the layout; what's left: which tab
    std::string a;
    int mode = -1;
    for (auto& w : split(args, ' ')) {
        std::string lw = irc_lower(w);
        if (lw == "side") mode = 1;
        else if (lw == "stack") mode = 2;
        else if (lw == "auto") mode = 0;
        else if (!w.empty()) a += (a.empty() ? "" : " ") + w;
    }
    static const char* how[] = {"", " side by side", " one over the other"};
    if (mode >= 0) split_mode = mode, dirty = true;
    if (mode >= 0 && a.empty() && split_buf) {  // just the layout
        did(b, std::string("Split") + (mode ? how[mode] : " by the window's width") + " now");
        notify(Ev::SPLIT, nullptr);
        return;
    }
    if (a == "off") {
        split_buf ? did(b, "Split closed") : print(b, LK::INFO, "Not split");
        split_buf = nullptr, dirty = true;
        notify(Ev::SPLIT, nullptr);
        return;
    }
    Buffer* t = nullptr;
    if (a.empty()) {
        if (split_buf) { print(b, LK::INFO, "Split with " + label(split_buf) + ": F6 or Alt+O switches panes, /unsplit closes it"); return; }
        if (bufs.size() > 1) t = bufs[(size_t)(index_of(active) + 1) % bufs.size()].get();  // the next tab
    } else if (a.find_first_not_of("0123456789") == std::string::npos) {
        t = by_num(a);
    } else {  // a name: this server's first, then any
        for (int pass = 0; pass < 2 && !t; pass++)
            for (auto& o : bufs)
                if ((pass || o->srv == b->srv) && irc_lower(o->name) == irc_lower(a)) { t = o.get(); break; }
    }
    if (!t) { print(b, LK::ERROR, a.empty() ? "Only one tab: nothing to split with" : "No tab " + a + " (/win shows numbers in the tab bar; join or open it first)"); return; }
    if (t == active) { print(b, LK::ERROR, "That tab is already the one on screen: pick another"); return; }
    split_buf = t, split_first = false, t->activity = 0, dirty = true;
    notify(Ev::BUFFER, t);
    notify(Ev::SPLIT, nullptr);
    did(b, "Split" + std::string(how[split_mode]) + " with " + label(t) + ": F6 or Alt+O switches panes (or click one), /unsplit closes it");
}

void Core::mark_all_read() {
    for (auto& b : bufs)
        if (b->activity || b->unread) b->activity = b->unread = 0, mark_read(b.get(), time(nullptr)), notify(Ev::BUFFER, b.get());
    dirty = true;
}

void Core::select(Buffer* b) {
    if (!b) return;
    if (active && active != b && active->unread) active->unread = 0, notify(Ev::BUFFER, active);
    if (active && active != b && b == bufs.front().get()) console_from = active->id;
    if (b == split_buf) split_buf = active, split_first = !split_first;  // the other pane's tab: focus moves there
    active = b;
    b->activity = 0;
    dirty = true;
    notify(Ev::BUFFER, b);
    notify(Ev::FOCUS, b);  // the webchat follows the terminal (and a tab picked in the webchat moves the terminal)
}

void Core::add(Buffer* b, Line l) {
    if (!b) return;
    // e2e_effect: an encrypted line (de)crypts itself, in place of /typing; /typing: other people's messages type themselves out
    if (l.e2e && (l.kind == LK::MSG || l.kind == LK::ACTION) && opt_on(b->srv, "e2e_effect", true))
        l.fx_at = l.fx_at ? l.fx_at : now_ms(), typing_until = std::max(typing_until, l.fx_at + E2E_FX_MS + 50);
    else if (!l.self && (l.kind == LK::MSG || l.kind == LK::ACTION || l.kind == LK::NOTICE) && !quiet_add && opt_on(b->srv, "typing_effect", false))
        l.typed_at = now_ms(), typing_until = std::max(typing_until, l.typed_at + 2100);
    if (!plugin_depth) show(b, l);  // a plugin's string is what the screens show (lolcat); the log keeps what was said
    b->lines.push_back(std::move(l));
    b->added++;
    while (b->lines.size() > max_lines) b->lines.pop_front();
    if (b->scroll) b->scroll_new++;  // keep the scrolled view still: the tui knows how many rows it wraps to
    const Line& ln = b->lines.back();
    // a notice in a private tab is someone answering you (ChanServ, MemoServ, any service): it counts like a message.
    // Not iSekur's own * tabs (*snotices): their lines are counted below, without a message's color
    bool pm = b->srv && b->type == BT::QUERY && b->name[0] != '*';
    int lvl = ln.hilight ? 3 : (ln.kind == LK::MSG || ln.kind == LK::ACTION || (ln.kind == LK::NOTICE && pm) || ln.to_me) && !ln.self ? 2 : quieted(*b, ln) ? 0 : 1;
    if (quiet_add || (lvl == 1 && time(nullptr) < b->sync_until)) lvl = 0;  // server tab: a fixed 5s window (end it at 376/422 if a slow MOTD outlasts it); a channel: 30s past its MODE reply
    if (!b->srv && b->type == BT::QUERY) lvl = 0;  // iSekur's own pages (*guide, *about), redrawn by a theme change too: never news
    // the "new" marker goes above the first message you missed, then counts everything after it
    // *snotices, *raw: any line is news there. Not *channels, one table drawn at once
    bool star = b->srv && b->type == BT::QUERY && b->name[0] == '*' && b->name != "*channels";
    if (b->unread || (b != active && b != split_buf && lvl >= (star ? 1 : 2))) b->unread++;
    int act = lvl;  // /set activity: which lines mark a tab (the "new" marker counts as before); a kick of you always does
    if (act && act < 3 && !(ln.self && ln.kind == LK::PART))
        if (std::string a = opt(b->srv, "activity", "all"); a == "highlights" || (a == "messages" && act < 2 && ln.kind != LK::NOTICE)) act = 0;
    if (b != active && b != split_buf && act > b->activity) { b->activity = act; notify(Ev::BUFFER, b); }  // split: on screen too
    dirty = true;
    if (ln.said.empty()) log_line(b, ln);
    else { Line o = ln; o.text = ln.said; log_line(b, o); }
    notify(Ev::LINE, b, &ln);
}

// after add() of a highlight, last: a handler may close the tab. Highlights and private messages are copied to the first
// window, so whatever happened while you were away is in one place, unless a plugin took this one (highmon's own tab)
void Core::hilight_out(Buffer* b, const std::string& target, bool priv) {
    Line l = b->lines.back();
    const Server* s = b->srv;
    std::string where = "\x02[" + s->cfg.name + "/" + (priv && l.whisper.empty() ? target : b->name) + "]\x02 ";  // a whisper: the channel it is in
    // unlike "message", a reply to you counts and what a plugin hid isn't here
    if (plugin_emit("highlight", s, target, {{"nick", l.nick}, {"text", l.said.empty() ? l.text : l.said}, {"notice", l.kind == LK::NOTICE},
                                             {"action", l.kind == LK::ACTION}, {"private", priv},
                                             {"saved", !l.nolog && on_disk(s)}})) return;
    if (!opt_on(s, "hilight_window", true)) return;
    l.text = where + l.text;
    add(bufs.front().get(), std::move(l));
}

bool Core::show(Buffer* b, Line& l) {
    if (!b->srv || (l.kind != LK::MSG && l.kind != LK::ACTION && l.kind != LK::NOTICE)) return false;
    std::string orig = l.said.empty() ? l.text : l.said, t = orig;
    plugin_emit("show", b->srv, b->name, {{"nick", l.nick}, {"text", orig}, {"self", l.self},
                                          {"hilight", l.hilight}, {"action", l.kind == LK::ACTION}, {"notice", l.kind == LK::NOTICE}}, &t);
    if (t == l.text) return false;
    l.said = t == orig ? "" : std::move(orig), l.text = std::move(t);
    return true;
}

// lolcat turned on paints the backlog too, turned off gives it back. ponytail: every tab at once (2000 lines each by
// default: a blink); the hidden tabs on their first look if a huge scrollback ever makes it slow
void Core::plugins_reshow() {
    if (plugin_depth) return;
    for (auto& bp : bufs) {
        bool changed = false;
        for (auto& l : bp->lines) changed |= show(bp.get(), l);
        if (changed) dirty = true, notify(Ev::CLEAR, bp.get());  // the webchat gets the tab's lines again
    }
    if (!fold_by.empty())  // eventshidemgr's settings (names, nicks, quiet, enabled) may have changed: the screens draw the rows again
        for (auto& bp : bufs)
            if (bp->type == BT::CHANNEL) dirty = true, notify(Ev::BUFFER, bp.get());
}

void Core::fold(Buffer* st) {
    if (st->type != BT::STATUS) return;
    st->collapsed = !st->collapsed, dirty = true;
    notify(Ev::BUFFER, st);
}

// what you leave with: the config's quit_message / part_message, else what iSekur is
std::string Core::bye(const Server* s, const std::string& key) const {
    return opt(s, key, "iSekur IRC: v" ISEKUR_VERSION);
}

bool Core::own_nick_on() const { return opt_on(nullptr, "own_nick_color", true); }

// a nick as the chat colors it: you in your own color, the others by their hash. -1: the theme has none for it
RGB Core::nick_color(const Server* s, const std::string& nick, const Theme& t) const {
    if (s && !s->nick.empty() && s->lower(nick) == s->lower(s->nick)) return self_nick(t);
    return nick_rgb(t, nick);
}

bool Core::muted(const Buffer* b) const {
    if (!b->srv || b->type == BT::STATUS) return false;
    for (auto& ch : split(ini_get(cfg, "server." + b->srv->cfg.name, "mute"), ' '))
        if (b->srv->lower(ch) == b->srv->lower(b->name)) return true;
    return false;
}

std::string Core::opt(const Server* s, const std::string& key, const std::string& def) const {
    std::string g = ini_get(cfg, "general", key, def);
    const KeyInfo* k = s ? key_info(key) : nullptr;
    return k && k->scope == 'g' ? g : s ? ini_get(cfg, "server." + s->cfg.name, key, g) : g;  // a [general]-only key: the network's is ignored
}

void Core::no_color_check() {
    const char* v = getenv("NO_COLOR");
    std::string err;
    no_color = v && *v && load_theme("nocolor", plain, err);
}

bool Core::use_theme(const std::string& name, std::string& err) {
    if (!load_theme(name, theme, err)) return false;
    dirty = true;
    notify(Ev::THEME, nullptr);
    return true;
}

// /reload: the config file again, without restarting. Unsaved /set changes stay
// on top; servers pick up their settings like /set does (on the next connect),
// new [server.*] sections are added and connected when autoconnect is on.
void Core::reload(Buffer* b) {
    Ini fresh;
    if (!ini_load(cfg_path, fresh)) { print(b, LK::ERROR, "Can't read " + cfg_path); return; }
    for (auto& [sec, kv] : unsaved)
        for (auto& [k, v] : kv) fresh[sec][k] = v;
    cfg = fresh;
    max_lines = (size_t)std::max(100, atoi(opt(nullptr, "scrollback", "2000").c_str()));
    std::string err;
    if (!load_theme(start_theme(), theme, err)) print(b, LK::ERROR, err);
    notify(Ev::THEME, nullptr);
    for (auto& sv : servers)
        if (cfg.count("server." + sv->cfg.name)) sv->cfg = server_cfg(sv->cfg.name), load_flood(sv.get());  // one that's gone from the file keeps its settings until it's closed
    std::vector<Server*> added;
    for (auto& [sec, kv] : cfg) {
        if (sec.rfind("server.", 0) != 0) continue;
        std::string name = sec.substr(7);
        bool known = false;
        for (auto& sv : servers) known = known || sv->cfg.name == name;
        if (known) continue;
        Server* s = add_server(server_cfg(name));
        did(b, "New server " + name + (s->cfg.autoconnect ? ": connecting" : " (autoconnect off: /connect " + name + ")"));
        if (s->cfg.autoconnect) added.push_back(s);
    }
    cfg_changed = dirty = true;
    plugins_sync();  // enabled or disabled in the file; before the new servers connect (a proxy plugin)
    for (auto* s : added) connect(s);
    size_t n = 0;
    for (auto& [sec, kv] : unsaved) n += kv.size();
    did(b, "Reloaded " + cfg_path + (n ? " (" + std::to_string(n) + " unsaved /set changes kept on top)" : "") +
                           ". Server settings apply on the next /connect, [web] after /web restart");
    if (auto p = conf_check(cfg_path); !p.empty())
        info_note(b, std::to_string(p.size()) + (p.size() == 1 ? " problem" : " problems") + " in the config: /checkconf lists them");
}

// The lock password asked for a guarded /set (lock_gate): the lines waiting for it, their keys, and a /save typed meanwhile (the
// webchat's Apply & save sends both at once). What it refuses is said where the settings window shows it: set_refused (the
// webchat's) or set_denied (the terminal's), besides the error line in the tab
static std::vector<std::string> gate_q;
static std::string gate_what;
static bool gate_save = false;
static void gate_fail(Core& c, const std::string& m) {
    std::string& to = c.from_web ? c.set_refused : c.set_denied;
    to += (to.empty() ? "" : " \u00b7 ") + m;
}
static void gate_end(Core& c, Buffer* b) {
    gate_q.clear(), gate_what.clear();
    if (gate_save) gate_save = false, c.exec(b, "/save");  // the changes that did go through, and the rest of the Apply
}

void Core::ask_pass(Buffer* b, const std::string& label, std::function<void(const std::string&)> done, bool hidden,
                    const std::string& title, std::vector<std::string> info) {
    gate_q.clear(), gate_what.clear(), gate_save = false;  // another question: lock_gate sets its own again
    pass_buf = b, pass_label = label, pass_done = std::move(done), pass_hidden = hidden;
    pass_title = title, pass_info = std::move(info), pass_web = from_web;
    if (!tty || from_web) print(b, LK::INFO, "Type the " + label + (hidden ? " (hidden; an empty line cancels)" : " (an empty line cancels)"));  // the TUI asks in a dialog
    notify(Ev::BUFFER, b);  // the webchat's input line turns into a password field
}

void Core::ring(Server* s, bool soft) {
    static const Line SOFT{};  // ponytail: only its presence matters, the webchat plays the lower chime
    if (opt_on(s, "bell_notifications", true)) bell = dirty = true, notify(Ev::BELL, nullptr, soft ? &SOFT : nullptr);
}

bool Core::opt_on(const Server* s, const std::string& key, bool def) const {
    return is_on(opt(s, key, def ? "on" : "off"));
}

void mkdir_p(const std::string& path) {
    for (size_t i = 1; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0700);
}

// Names come from the network (query nicks): keep them inside the log dir.
std::string safe_name(const std::string& n) {
    std::string o = irc_lower(n);
    for (auto& ch : o)
        if (ch == '/' || ch == '\\' || (unsigned char)ch < 0x20) ch = '_';
    if (o.empty() || o[0] == '.') o.insert(0, "_");
    return o;
}

// <log_dir>/<network>: a network's logs
std::string Core::log_folder(const Server* s) const {
    std::string dir = opt(s, "log_dir", cfg_path.substr(0, cfg_path.rfind('/') + 1) + "logs");
    if (dir.rfind("~/", 0) == 0)
        if (const char* h = getenv("HOME")) dir = h + dir.substr(1);
    return dir + "/" + safe_name(s->cfg.name);
}

std::string Core::log_path(Buffer* b) const { return log_folder(b->srv) + "/" + safe_name(b->name) + ".log"; }

// yesterday's lines go to <name>.YYYY-MM-DD.log; one already there (another iSekur, a clock set back) gets them added
// to its end, never overwritten by a rename
static void rotate_log(const std::string& from, const std::string& to) {
    if (access(to.c_str(), F_OK) != 0) { rename(from.c_str(), to.c_str()); return; }
    std::stringstream ss;
    { std::ifstream in(from, std::ios::binary); ss << in.rdbuf(); }
    mode_t old = umask(077);
    std::ofstream out(to, std::ios::binary | std::ios::app);
    umask(old);
    out << ss.str();
    out.close();
    if (out) unlink(from.c_str());
}

// log_keep: the rotated <name>.YYYY-MM-DD.log in dir older than keep days go; the current <name>.log never
void log_prune(const std::string& dir, int keep) {
    if (keep <= 0) return;
    std::string cut = fmt_time(time(nullptr) - (time_t)keep * 86400, "%Y-%m-%d");
    for (auto& f : log_days(dir))
        if (f.day < cut) unlink(f.path.c_str());
}

// [general] log = on writes channels and queries to <log_dir>/<server>/<name>.log
// its "---" lines are for whoever reads the file (log_read skips them): opened and closed with the UTC offset the times
// between them are in, so one opened and never closed is a crash. The date changing in a file says so too (log_rotate = off)
void Core::log_line(Buffer* b, const Line& l) {
    if (l.nolog || !b->srv || b->type == BT::STATUS) return;
    if (!opt_on(b->srv, "log", false)) { log_close(b); return; }
    // log_rotate (default on): yesterday's lines move to <name>.YYYY-MM-DD.log
    bool rotate = opt_on(b->srv, "log_rotate", true);
    std::string today = fmt_time(time(nullptr), "%Y-%m-%d");
    if (b->log && b->log_day != today) {
        if (rotate) log_close(b);
        else fprintf(b->log, "--- Day changed %s\n", today.c_str()), b->log_day = today, b->log_end = day_of(time(nullptr)).end;
    }
    if (!b->log) {
        std::string path = log_path(b);
        mkdir_p(path.substr(0, path.rfind('/')));
        struct stat st;
        if (rotate && stat(path.c_str(), &st) == 0) {  // left over from an earlier day
            std::string day = fmt_time(st.st_mtime, "%Y-%m-%d");
            if (day != today) rotate_log(path, path.substr(0, path.size() - 4) + "." + day + ".log");
        }
        b->log_day = today, b->log_end = day_of(time(nullptr)).end, b->log_file = path;
        if (rotate) log_prune(path.substr(0, path.rfind('/')), keep_days(opt(b->srv, "log_keep", "0")));
        mode_t old = umask(077);  // chat logs are private
        b->log = fopen(path.c_str(), "a");
        umask(old);
        if (!b->log) return;
        fprintf(b->log, "--- Log opened %s\n", fmt_time(time(nullptr), "%Y-%m-%d %H:%M:%S %z").c_str());
    }
    fprintf(b->log, "%s\n", log_fmt(l).c_str());
    fflush(b->log);
}

void Core::log_close(Buffer* b) {
    if (!b->log) return;
    time_t now = time(nullptr);
    // a day that's over: closed at its midnight, not at the first line after it. It's moved here too, or what this writes
    // would date the file today and the next start would go on in it
    bool over = now >= b->log_end && b->srv && opt_on(b->srv, "log_rotate", true);
    fprintf(b->log, "--- Log closed %s\n", fmt_time(over ? b->log_end : now, "%Y-%m-%d %H:%M:%S %z").c_str());
    fclose(b->log), b->log = nullptr;
    if (over) rotate_log(b->log_file, b->log_file.substr(0, b->log_file.size() - 4) + "." + b->log_day + ".log");
}

// A Line as one log row (what parse_log_line reads back): "2026-10-27 19:09:42 <nick> text"
std::string log_fmt(const Line& l) {
    if (l.badge_kind == 'w') {  // a whois: a log row for each of its own, add_restored puts them together again
        std::string o;
        for (auto& r : split(l.text, '\n')) o += (o.empty() ? "" : "\n") + log_fmt(Line{l.ts, l.kind, "", r});
        return o;
    }
    std::string who;
    switch (l.kind) {
    case LK::MSG: who = "<" + l.nick + "> "; break;
    case LK::ACTION: who = "* " + l.nick + " "; break;
    case LK::NOTICE: who = "-" + l.nick + "- "; break;
    default: who = "-!- "; break;
    }
    return fmt_time(l.ts, "%Y-%m-%d %H:%M:%S") + " " + who + (l.e2e ? "\xf0\x9f\x94\x92 " : "") + mirc_strip(l.text);
}

// One line written by log_line() back into a Line; false for headers/garbage.
bool parse_log_line(const std::string& s, Line& l) {
    tm t{};
    if (s.size() < 21 || !strptime(s.substr(0, 19).c_str(), "%Y-%m-%d %H:%M:%S", &t)) return false;
    t.tm_isdst = -1;
    l = Line{mktime(&t), LK::INFO, "", ""};
    std::string r = s.substr(20);
    size_t e;
    if (r.rfind("-!- ", 0) == 0) l.text = r.substr(4);
    else if (r[0] == '<' && (e = r.find("> ")) != std::string::npos)
        l.kind = LK::MSG, l.nick = r.substr(1, e - 1), l.text = r.substr(e + 2);
    else if (r.rfind("* ", 0) == 0 && (e = r.find(' ', 2)) != std::string::npos)
        l.kind = LK::ACTION, l.nick = r.substr(2, e - 2), l.text = r.substr(e + 1);
    else if (r[0] == '-' && (e = r.find("- ", 1)) != std::string::npos)
        l.kind = LK::NOTICE, l.nick = r.substr(1, e - 1), l.text = r.substr(e + 2);
    else return false;
    return true;
}

// the screens say which day each is from (day_of)
static void add_restored(Buffer* b, const std::vector<Line>& hist, size_t from = 0) {
    auto info = [&](size_t i, const char* pre) { return i < hist.size() && hist[i].kind == LK::INFO && hist[i].text.rfind(pre, 0) == 0; };
    for (size_t i = from; i < hist.size(); i++) {
        Line l = hist[i];
        if (info(i, "╭─ ")) {  // a whois, if all of it is there (log_fmt wrote it row by row)
            size_t e = i + 1;
            while (info(e, "│ ")) e++;
            if (info(e, "╰─")) {
                while (i < e) l.text += "\n" + hist[++i].text;
                l.badge_kind = 'w';
            }
        }
        l.self = b->srv->lower(l.nick) == b->srv->lower(b->srv->nick);
        // "[only you] ..." in a channel: still private to /reply. A typed one only makes an answer private too
        if (size_t e = l.text.find("] "); b->type == BT::CHANNEL && l.text.rfind("[only ", 0) == 0 && e != std::string::npos) {
            std::string other = l.text.substr(6, e - 6);
            l.whisper = other == "you" ? l.nick : other;
        }
        if (b->name == "*snotices" && b->type == BT::QUERY && (l.kind == LK::NOTICE || (l.kind == LK::INFO && l.text.rfind("!", 0) == 0))) l.badge_kind = 's', l.hilight = snote_parse(l).alert;
        b->lines.push_back(l), b->added++;  // not add(): history must not be logged again
    }
}

// Fill a newly opened tab with the tail of its log (log_history lines, default 200).
void Core::load_history(Buffer* b) {
    int n = atoi(opt(b->srv, "log_history", "200").c_str());
    if (n <= 0) return;
    if (!opt_on(b->srv, "log", false)) {  // no log: the last session's lines from <config>.history
        if (!opt_on(b->srv, "keep_history", true) || cfg_path.empty()) return;
        hist_read();
        auto it = hist_cache.find(b->srv->cfg.name + "\t" + irc_lower(b->name));
        if (it == hist_cache.end()) return;
        auto& h = it->second;
        add_restored(b, h, h.size() > (size_t)n ? h.size() - n : 0);
        hist_cache.erase(it);  // the tab has them now; save_history writes them back from it
        if (b->lines.empty()) return;
        Line sep{b->lines.back().ts, LK::INFO, "", "--- end of last session ---"};  // of that day, not today's
        sep.nolog = true;  // not saved again: one separator, not one per restart
        b->lines.push_back(sep), b->added++;
        return;
    }
    // the current log, preceded by the newest rotated one when it is short
    std::string path = log_path(b);
    auto tail = [&](const std::string& p) {
        std::vector<std::string> rows;
        FILE* f = fopen(p.c_str(), "r");
        if (!f) return rows;
        fseek(f, 0, SEEK_END);
        long size = ftell(f), from = std::max(0L, size - 512L * n);  // generous bytes/line guess
        fseek(f, from, SEEK_SET);
        std::string data((size_t)(size - from), '\0');
        data.resize(fread(&data[0], 1, data.size(), f));
        fclose(f);
        rows = split(data, '\n');
        if (from > 0 && !rows.empty()) rows.erase(rows.begin());  // partial first line
        return rows;
    };
    auto rows = tail(path);
    glob_t g;
    if (rows.size() < (size_t)n &&
        glob((path.substr(0, path.size() - 4) + ".\?\?\?\?-\?\?-\?\?.log").c_str(), 0, nullptr, &g) == 0) {
        auto old = tail(g.gl_pathv[g.gl_pathc - 1]);  // glob sorts: newest date last
        rows.insert(rows.begin(), old.begin(), old.end());
        globfree(&g);
    }
    std::vector<Line> hist;
    for (auto& r : rows) {
        Line l;
        if (parse_log_line(r, l)) hist.push_back(l);
    }
    if (hist.size() > (size_t)n) hist.erase(hist.begin(), hist.end() - n);
    if (hist.empty()) return;
    add_restored(b, hist);
    b->lines.push_back(Line{hist.back().ts, LK::INFO, "", "--- end of log history ---"}), b->added++;
}

void Core::print(Buffer* b, LK k, const std::string& text) {
    if (k == LK::ERROR && !exec_depth && (!b || b == bufs.front().get())) run_log(text);  // the console's errors: what went wrong with nobody watching
    add(b ? b : bufs.front().get(), Line{time(nullptr), k, "", text});
}

void Core::run_log(const std::string& s) {
    if (run_log_on && !s.empty()) fprintf(stderr, "%s %s\n", fmt_time(time(nullptr), "%Y-%m-%d %H:%M:%S").c_str(), mirc_strip(s).c_str());
}

// "it's done" (a setting changed, a theme installed): a line in the console and a word on the status bar, not in the chat you typed
// it in. Errors and answers stay there (print). The focus view has no status bar: in the tab, as print
void Core::did(Buffer* b, const std::string& text) {
    if (view_on(from_web)) { print(b, LK::INFO, text); return; }
    bool was = quiet_add;  // no activity on the console's tab: you just saw it
    quiet_add = true, print(nullptr, LK::INFO, text), quiet_add = was;
    Line l;
    l.text = flash = mirc_strip(text), flash_until = now_ms() + 4000, dirty = true;
    notify(Ev::FLASH, nullptr, &l);
}

void Core::info_note(Buffer* b, const std::string& text, const char* badge) {
    Line l{time(nullptr), LK::INFO, "", text};
    l.badge = badge, l.badge_kind = 'i';
    add(b ? b : bufs.front().get(), l);
}

void Core::plug_print(Buffer* b, LK k, const std::string& text, const std::string& badge, char kind) {
    if (badge == "plugin" && kind == 'p') b = nullptr;  // /plugin's own messages (install, settings): the console tab, not the chat
    Line l{time(nullptr), k, "", text};
    l.badge = badge, l.badge_kind = kind;
    add(b ? b : bufs.front().get(), l);
}

std::vector<std::string> perform_lines(const std::string& v) {
    std::vector<std::string> out = perform_parts(v);
    for (auto& c : out) if (c[0] != '/') c = "/" + c;
    return out;
}
std::string perform_join(const std::vector<std::string>& v) {
    std::string o;
    for (auto& c : v) o += (o.empty() ? "" : " && ") + c;
    return o;
}
std::string perform_show(const std::string& v) {
    std::vector<std::string> l = perform_lines(v);
    for (auto& c : l)
        if (size_t e, p = input_secret("", c, &e); p != std::string::npos && p < c.size())
            c = c.substr(0, p) + "********" + (e == std::string::npos ? "" : c.substr(e));
    return perform_join(l);
}
bool perform_secret(const std::string& v) {
    for (auto& c : perform_lines(v))
        if (size_t p = input_secret("", c); p != std::string::npos && p < c.size() && c[p] != '$') return true;  // $1: an alias's argument, not one
    return false;
}

// an alias's commands with its variables: $1..$9, $1- (that word on), $* (all), $nick, $channel, $server; any
// other $ stays as written. No argument variable: what was typed goes after the last command (irssi's way)
std::vector<std::string> alias_expand(const std::string& body, const std::string& args, const std::string& nick,
                                      const std::string& chan, const std::string& net) {
    auto words = split(args, ' ');
    bool used = false;
    auto one = [&](const std::string& c) {
        std::string o;
        for (size_t i = 0; i < c.size(); i++) {
            if (c[i] != '$' || i + 1 >= c.size()) { o += c[i]; continue; }
            char d = c[i + 1];
            if (d == '*') { o += args, i++, used = true; continue; }
            if (d >= '1' && d <= '9') {
                size_t n = (size_t)(d - '1');
                if (i + 2 < c.size() && c[i + 2] == '-') o += after_words(args, n), i += 2;
                else o += n < words.size() ? words[n] : "", i++;
                used = true;
                continue;
            }
            bool hit = false;
            for (auto& [name, val] : {std::pair<std::string, std::string>{"nick", nick}, {"channel", chan}, {"server", net}})
                if (c.compare(i + 1, name.size(), name) == 0 && (i + 1 + name.size() >= c.size() || !isalnum((unsigned char)c[i + 1 + name.size()]))) {
                    o += val, i += name.size(), hit = true;
                    break;
                }
            if (!hit) o += '$';
        }
        return o;
    };
    std::vector<std::string> out;
    for (auto& c : perform_lines(body)) out.push_back(one(c));
    if (!used && !args.empty() && !out.empty()) out.back() += " " + args;
    return out;
}
bool umode_adds(const std::string& modes, char m) {
    char sign = '+';
    for (char ch : modes)
        if (ch == '+' || ch == '-') sign = ch;
        else if (ch == m && sign == '+') return true;
    return false;
}

// /rawlog: what a line shows with its secret blanked: PASS, OPER's password, SASL payloads,
// REGISTER, and what follows the first word to NickServ/ChanServ (IDENTIFY pw, also echoed back)
std::string raw_redact(const std::string& line) {
    size_t at = 0;
    auto word = [&]() {
        while (at < line.size() && line[at] == ' ') at++;
        size_t st = at;
        while (at < line.size() && line[at] != ' ') at++;
        return line.substr(st, at - st);
    };
    std::string w = word();
    if (!w.empty() && w[0] == '@') w = word();  // tags
    if (!w.empty() && w[0] == ':') w = word();  // prefix
    to_upper(w);
    size_t verb_end = at;
    std::string a = word();
    if (w == "PASS" || w == "REGISTER") return line.substr(0, verb_end) + " ***";
    if (w == "AUTHENTICATE") {
        static const std::set<std::string> plain{"PLAIN", "EXTERNAL", "SCRAM-SHA-256", "SCRAM-SHA-1", "+", "*"};
        return plain.count(a) ? line : line.substr(0, verb_end) + " ***";
    }
    if (w == "OPER" || w == "NS" || w == "CS" || w == "NICKSERV" || w == "CHANSERV")
        return a.empty() ? line : line.substr(0, at) + " ***";
    if (w == "PRIVMSG" || w == "NOTICE") {
        std::string t = irc_lower(a.substr(0, a.find('@')));
        size_t colon = line.find(" :", at);
        if (colon == std::string::npos) return line;
        if (t != "nickserv" && t != "chanserv") {  // X, Q, a bot: only the password (services_secret)
            std::string tx = line.substr(colon + 2);
            size_t e, p = services_secret(a, tx, &e);
            return p == std::string::npos ? line : line.substr(0, colon + 2) + tx.substr(0, p) + "***" + (e == std::string::npos ? "" : tx.substr(e));
        }
        size_t sp = line.find(' ', colon + 2);
        return sp == std::string::npos ? line : line.substr(0, sp) + " ***";
    }
    return line;
}

void Core::rawlog(Buffer* b, const std::string& arg) {
    Server* s = b->srv;
    if (!s) { print(b, LK::ERROR, "/rawlog is per server: use it in that server's tabs"); return; }
    Buffer* r = find(s, "*raw");
    if (arg == "off" || (arg != "on" && r)) { if (r) close(r); else print(b, LK::INFO, "Raw log is off"); return; }
    if (!r) {
        r = open(s, BT::QUERY, "*raw");
        s->raw_hook = [this, s](const char* dir, const std::string& l) {
            if (Buffer* rb = find(s, "*raw")) {
                Line ln{time(nullptr), LK::INFO, "", std::string(dir) + " " + raw_redact(l)};
                ln.nolog = true;  // never on disk: neither the log nor the history file
                add(rb, ln);
            }
        };
        print(r, LK::INFO, "Raw log of " + s->cfg.name + ": every line from the server (\xe2\x86\x90) and to it (\xe2\x86\x92), passwords blanked. "
                           "/rawlog off or closing this tab stops it");
    }
    select(r);
}

void Core::notify(Ev e, Buffer* b, const Line* l) {
    if (listener) listener(e, b, l);
    if (e == Ev::THEME)  // the guide's colors are the theme's
        if (Buffer* g = find(nullptr, "*guide")) guide(g, "page");
}

// ---- commands --------------------------------------------------------------
// Split text into <=max-byte chunks on UTF-8 boundaries, preferring spaces.
static std::vector<std::string> chunk(const std::string& t, size_t max) {
    std::vector<std::string> out;
    size_t i = 0;
    while (t.size() - i > max) {
        size_t end = i + max;
        while (end > i && ((unsigned char)t[end] & 0xc0) == 0x80) end--;
        if (end == i) end = i + max;  // not UTF-8 (a BNC client's Latin-1, /exec -o output): cut anyway, or it never moves on
        size_t sp = t.rfind(' ', end);
        if (sp != std::string::npos && sp > i + max / 2) end = sp;
        out.push_back(t.substr(i, end - i));
        i = end + (t[end] == ' ');
    }
    out.push_back(t.substr(i));
    return out;
}

bool has_spoiler(const std::string& t) {
    auto num = [&](size_t& j, int& v) {  // up to 2 digits
        v = 0;
        size_t n = 0;
        while (j < t.size() && n < 2 && isdigit((unsigned char)t[j])) v = v * 10 + t[j++] - '0', n++;
        return n > 0;
    };
    for (size_t i = t.find('\x03'); i != std::string::npos; i = t.find('\x03', i + 1)) {
        size_t j = i + 1;
        int a, b;
        if (num(j, a) && j < t.size() && t[j++] == ',' && num(j, b) && a == b) return true;
    }
    return false;
}

void Core::say(Buffer* b, const std::string& text, bool action) {
    Server* s = b->srv;
    if (!s || b->type == BT::STATUS || star_tab(b)) {
        print(b, LK::ERROR, "Not a channel or query window"); return; }
    if (s->state != SS::CONNECTED) { print(b, LK::ERROR, "Not connected"); return; }
    if (query_offline(b)) return;
    // /e2e: "+iSE2 " + b64(12 nonce + text + 16 tag) must fit the same 400 bytes (the AAD isn't sent)
    bool enc = e2e_on(b), chan = b->type == BT::CHANNEL;
    std::string key, aad;
    if (enc && chan) key = s->chan_e2e[irc_lower(b->name)], aad = e2e_aad_c(b->name, s->nick);
    else if (enc) { E2E& e = s->e2e[irc_lower(b->name)]; key = e.key, aad = e2e_aad_q(e.mine); }
    for (auto& part : chunk(text, enc ? 250 : 400)) {
        std::string body = action ? "\x01" "ACTION " + part + "\x01" : part;
        s->send("PRIVMSG " + b->name + " :" + (enc ? e2e_line_seal(key, body, aad) : body));
        if (!s->caps.count("echo-message")) {
            Line l{time(nullptr), action ? LK::ACTION : LK::MSG, s->nick, enc ? part : mask_services(b->name, part), true};
            l.e2e = enc;
            add(b, l);
        }
    }
    s->typing_sent[s->lower(b->name)] = {now_ms(), false};  // a message ends typing, no "done" needed
}

// draft/multiline: the lines go as one message in a BATCH; a line over 400 bytes goes on in
// draft/multiline-concat parts (cut on UTF-8 boundaries, nothing dropped)
void Core::say_multi(Buffer* b, const std::vector<std::string>& lines) {
    Server* s = b->srv;
    if (query_offline(b)) return;
    std::string ref = "m" + std::to_string(now_ms());
    s->send("BATCH +" + ref + " draft/multiline " + b->name);
    for (auto& l : lines) {
        for (size_t i = 0; i < l.size();) {
            size_t e = std::min(l.size(), i + 400);
            while (e < l.size() && e > i + 1 && ((unsigned char)l[e] & 0xc0) == 0x80) e--;
            s->send("@batch=" + ref + (i ? ";draft/multiline-concat" : "") + " PRIVMSG " + b->name + " :" + l.substr(i, e - i));
            i = e;
        }
        if (!s->caps.count("echo-message")) add(b, Line{time(nullptr), LK::MSG, s->nick, mask_services(b->name, l), true});
    }
    s->send("BATCH -" + ref);
    s->typing_sent[s->lower(b->name)] = {now_ms(), false};
}

// +typing: "active" at most every 3s while there's text to send, "done" when it's gone (sent or erased);
// best effort: never queued behind real lines, so it costs no flood budget
void Core::typed(Buffer* b, const std::string& input) {
    Server* s = b ? b->srv : nullptr;
    if (!s || s->state != SS::CONNECTED || (b->type != BT::CHANNEL && b->type != BT::QUERY) || b->name[0] == '*' ||
        b == pass_buf || !opt_on(s, "send_typing", true) || !s->tag_ok("typing"))
        return;
    bool text = !input.empty() && (input[0] != '/' || input.rfind("//", 0) == 0);
    auto& st = s->typing_sent[s->lower(b->name)];
    long long now = now_ms();
    if (text == st.second && (!text || now - st.first < 3000)) return;
    if (!s->sendq.empty()) return;
    st = {now, text};
    s->send_now(std::string("@+typing=") + (text ? "active" : "done") + " TAGMSG " + b->name);
}

// /notify: [server.X] notify = nicks, watched with MONITOR (or ISON once a minute where there's none)
void Core::notify_start(Server* s) {
    s->online.clear();
    std::vector<std::string> watch = watch_list(s);
    if (watch.empty()) return;
    if (!s->isupport.count("MONITOR")) { s->ison_at = time(nullptr); return; }
    int lim = atoi(s->isupport["MONITOR"].c_str());
    if (lim > 0 && (int)watch.size() > lim) {
        print(s->status, LK::ERROR, "/notify: " + s->cfg.name + " watches " + std::to_string(lim) + " nicks at most, the rest are left out");
        watch.resize((size_t)lim);
    }
    std::string l;
    for (auto& n : watch) {
        if (!l.empty() && l.size() + n.size() > 400) s->send("MONITOR + " + l), l.clear();
        l += (l.empty() ? "" : ",") + n;
    }
    s->send("MONITOR + " + l);
}

std::vector<std::string> Core::watch_list(Server* s) {
    std::vector<std::string> w;
    std::set<std::string> seen;
    auto add = [&](const std::string& n) { if (!n.empty() && seen.insert(s->lower(n)).second) w.push_back(n); };
    if (opt_on(s, "keep_nick", true)) add(s->keep);  // first: a short MONITOR list cuts the end
    for (auto& n : split(ini_get(cfg, "server." + s->cfg.name, "notify"), ' ')) add(n);
    for (auto& b : bufs)
        if (b->srv == s && b->type == BT::QUERY && !b->name.empty() && b->name[0] != '*') add(b->name);
    for (auto& [k, n] : s->bnc_watch) add(n);
    return w;
}

bool Core::on_notify(Server* s, const std::string& nick) {
    for (auto& n : split(ini_get(cfg, "server." + s->cfg.name, "notify"), ' '))
        if (s->lower(n) == s->lower(nick)) return true;
    return false;
}

void Core::query_watch(Server* s, const std::string& nick, bool add) {
    if (!s || nick.empty() || nick[0] == '*' || s->twitch() || on_notify(s, nick)) return;
    if (!add && s->bnc_watch.count(s->lower(nick))) return;  // a BNC client still watches it
    if (!add) s->online.erase(s->lower(nick));
    if (s->state != SS::CONNECTED || !s->motd_done) return;
    if (auto it = s->online.find(s->lower(nick)); add && it != s->online.end() && !it->second)  // known already (a BNC client watches it): no news will come
        if (Buffer* q = find(s, nick)) print(q, LK::INFO, nick + " is offline");  // notify_start watches it once connected
    if (s->isupport.count("MONITOR")) s->send(std::string("MONITOR ") + (add ? "+ " : "- ") + nick);
    else if (add) s->ison_at = time(nullptr);  // the next tick asks
}

bool Core::query_offline(Buffer* b) {
    Server* s = b->srv;
    if (!s || b->type != BT::QUERY) return false;
    auto it = s->online.find(s->lower(b->name));
    if (it == s->online.end() || it->second) return false;
    print(b, LK::ERROR, b->name + " is offline: not sent");
    return true;
}

// keep_nick: ours was in use when we connected (our old connection, mostly). Watched like /notify's nicks, taken when it goes
bool Server::keep_refused(const Msg& m) const {
    return keep_try && time(nullptr) - keep_try < 30 && (m.cmd == "433" || m.cmd == "437" || m.cmd == "438" || m.cmd == "447") && !is_chan(m.p(1));
}

void Core::keep_grab(Server* s) {
    time_t now = time(nullptr);
    if (s->keep.empty() || s->state != SS::CONNECTED || now - s->keep_try < 5 || !opt_on(s, "keep_nick", true)) return;
    s->keep_try = now, s->keep_at = now + 60;
    unsigned long w = s->wrote;
    s->send("NICK " + s->keep);
    s->wrote = w;  // not something you did
}

Buffer* Core::on_screen(Server* s) const {
    return active && active->srv == s && active->name != "*channels" ? active : s->status;
}

void Core::keep_offer(Server* s) {
    if (s->keep.empty() || s->keep_offered || !opt_on(s, "keep_nick", true) || (s->account.empty() && s->cfg.nickserv_pass.empty())) return;
    s->keep_offered = true;
    info_note(on_screen(s),
              s->keep + " is still in use, maybe by your old connection. /ghost asks NickServ to disconnect it; otherwise you get " + s->keep + " back once it's free");
}

void Core::keep_stop(Server* s) {
    std::string n = s->keep;
    s->keep.clear(), s->keep_try = s->keep_at = 0;
    auto w = watch_list(s);
    if (std::none_of(w.begin(), w.end(), [&](const std::string& x) { return s->lower(x) == s->lower(n); })) query_watch(s, n, false);
}

void Core::notify_seen(Server* s, const std::string& nick, bool on, const std::string& host) {
    std::string k = s->lower(nick);
    if (k == s->lower(s->keep)) on ? keep_offer(s) : keep_grab(s);
    if (!on && s->avatars.erase(k)) avatar_changed(s, k);  // whoever comes with that nick next brings their own
    auto it = s->online.find(k);
    bool known = it != s->online.end();
    if (known && it->second == on) return;
    s->online[k] = on;
    if (!on_notify(s, nick)) {  // only an open query's: told there, quietly (offline when it opens too)
        Buffer* q = find(s, nick);
        bool quit_shows = false;  // in a channel with us: its QUIT says it, which may come after this (SekurIRCd)
        for (auto& b : bufs)
            if (!on && known && b->srv == s && b->nicks.count(k)) quit_shows = true;
        if (q && q->type == BT::QUERY && (known || !on) && !quit_shows) print(q, LK::INFO, on ? nick + " is online" : nick + " is offline");
        if (q) notify(Ev::BUFFER, q);
        return;
    }
    if (!known && !on) return;  // offline when we started watching: nothing happened
    std::string t = on ? "\x02" + nick + "\x02 is online" + (host.empty() ? "" : " (" + host + ")") : nick + " went offline";
    add(s->status, Line{time(nullptr), LK::INFO, "", t, false, on});
    if (on) hilight_out(s->status, "", false);  // online: a hilight, copied to window 1
    if (Buffer* q = find(s, nick); q && q->type == BT::QUERY) print(q, LK::INFO, t);
    if (on) ring(s, true);
}

void Core::notify_cmd(Buffer* b, const std::string& args) {
    Server* s = b->srv;
    if (!s) { print(b, LK::ERROR, "/notify works in a server's tabs"); return; }
    auto argv = split(args, ' ');
    std::string sec = "server." + s->cfg.name;
    std::vector<std::string> list = split(ini_get(cfg, sec, "notify"), ' ');
    if (argv.empty()) {
        if (list.empty()) { print(b, LK::INFO, "Nobody on /notify for " + s->cfg.name + ": /notify add nick"); return; }
        std::string on, off;
        for (auto& n : list) {
            auto it = s->online.find(s->lower(n));
            (it != s->online.end() && it->second ? on : off) += " " + n;
        }
        print(b, LK::INFO, "/notify on " + s->cfg.name + (s->state != SS::CONNECTED ? " (not connected):" + on + off
                                                           : ": online" + (on.empty() ? " none" : on) + " \xc2\xb7 offline" + (off.empty() ? " none" : off)));
        return;
    }
    if ((argv[0] != "add" && argv[0] != "del") || argv.size() < 2) { print(b, LK::ERROR, "Usage: /notify [add|del] nick [nick...]"); return; }
    bool add = argv[0] == "add";
    std::vector<std::string> changed;
    for (size_t i = 1; i < argv.size(); i++) {
        auto it = std::find_if(list.begin(), list.end(), [&](const std::string& n) { return s->lower(n) == s->lower(argv[i]); });
        if (add && it == list.end()) list.push_back(argv[i]), changed.push_back(argv[i]);
        if (!add && it != list.end()) list.erase(it), changed.push_back(argv[i]), s->online.erase(s->lower(argv[i]));
    }
    if (changed.empty()) { print(b, LK::INFO, add ? "Already on /notify" : "Not on /notify"); return; }
    std::string v, c;
    for (auto& n : list) v += (v.empty() ? "" : " ") + n;
    for (auto& n : changed) c += (c.empty() ? "" : ",") + n;
    cfg[sec]["notify"] = unsaved[sec]["notify"] = v;
    std::string drop;  // off MONITOR: the removed ones nothing else watches (an open query, a BNC client)
    if (!add) {
        auto w = watch_list(s);
        for (auto& n : changed)
            if (std::none_of(w.begin(), w.end(), [&](const std::string& x) { return s->lower(x) == s->lower(n); })) drop += (drop.empty() ? "" : ",") + n;
    }
    if (s->state == SS::CONNECTED && s->motd_done) {
        if (s->isupport.count("MONITOR") && (add || !drop.empty())) s->send(std::string("MONITOR ") + (add ? "+ " + c : "- " + drop));
        else if (add) s->ison_at = time(nullptr);
    }
    if (save_section(*this, sec, b))
        did(b, (add ? "Watching " : "No longer watching ") + c + " on " + s->cfg.name + " (saved)");
}

// the text after the first n words
std::string after_words(const std::string& args, size_t n) {
    size_t pos = 0;
    for (size_t k = 0; k < n && pos != std::string::npos; k++) {
        pos = args.find_first_not_of(' ', pos);
        pos = pos == std::string::npos ? pos : args.find(' ', pos);
    }
    if (pos == std::string::npos) return std::string();
    pos = args.find_first_not_of(' ', pos);
    return pos == std::string::npos ? std::string() : args.substr(pos);
}

// What lets a grabbed session reach further than the chat is changed only with the lock password (when one is set): /exec from
// the webchat, the lock itself, the folder the webchat serves files from, the webchat's and the bouncer's logins and pages.
// ---- breadcrumbs for isekur.crash (core.h) ---------------------------------------------
static char g_crumbs[32][96], g_state[240];
static unsigned g_crumb_n;
static const char* volatile g_stage = "start";
void crumb(const char* what, const char* arg) {
    snprintf(g_crumbs[g_crumb_n++ % 32], sizeof g_crumbs[0], "%lld %.20s %.50s", (long long)time(nullptr), what, arg);
}
void crumb_stage(const char* literal) { g_stage = literal; }
void crumb_state(const char* s) { snprintf(g_state, sizeof g_state, "%s", s); }
void crumbs_write(int fd) {
    auto put = [&](const char* s) { (void)!write(fd, s, strlen(s)); };
    put("main loop stage: "), put(g_stage), put("\nlast frame: "), put(g_state), put("\nrecent, oldest first:\n");
    for (unsigned i = g_crumb_n > 32 ? g_crumb_n - 32 : 0; i < g_crumb_n; i++) put("  "), put(g_crumbs[i % 32]), put("\n");
}

// true: the password is being asked, and `line` runs again once it's right
static bool lock_ok = false;
static bool lock_gate(Core& c, Buffer* b, const std::string& line, const std::string& what, bool grace = true) {
    if (!c.lock_on() || lock_ok) return false;
    if (grace && time(nullptr) < c.lock_grace_until[c.from_web]) return false;  // the password was right a moment ago, on this side
    if (!gate_what.empty() && c.pass_buf == b) { gate_q.push_back(line), gate_what += ", " + what; return true; }  // asked already (the webchat's Apply sends every row at once): one password for all
    c.ask_pass(b, "lock password", [&c, b](const std::string& p) {
        auto lines = std::move(gate_q);
        std::string keys = gate_what;
        if (auto e = c.lock_try(p, ""); !e.empty()) {
            c.print(b, LK::ERROR, e + (e == "Wrong password" ? ": it stays as it was" : ""));
            gate_fail(c, keys + ": " + e);
        } else {
            lock_ok = true;
            for (auto& l : lines) c.exec(b, l);
            lock_ok = false;
            if (int m = std::max(0, std::min(60, atoi(c.opt(nullptr, "lock_grace", "2").c_str()))); m > 0) {
                c.lock_grace_until[c.from_web] = time(nullptr) + m * 60;
                c.info_note(b, "The settings that ask for the lock password won't ask again for " + std::to_string(m) + (m == 1 ? " minute" : " minutes") + " here (lock_grace)");
            }
        }
        gate_end(c, b);
    }, true, "Lock password", {"Changing " + what + ": the lock password first"});
    gate_q = {line}, gate_what = what;
    return true;
}
static bool lock_guarded(const std::string& sec, const std::string& key) {
    return (sec == "general" && (key == "exec_web" || key == "lock" || key == "lock_password_hash" || key == "lock_biometric" || key == "dcc_web" || key == "fifo" || key == "fifo_path")) || key == "dcc_dir" ||
           sec == "web" || sec == "bnc";
}

void Core::keep_sent(Buffer* b, const std::string& line) {
    if (line.empty() || (!b->sent.empty() && b->sent.back() == line)) return;
    for (auto& l : split(line, '\n'))  // a paste: any of its lines. perform's often have a password
        if (input_secret(b->name, l) != std::string::npos || l.rfind("/perform ", 0) == 0 ||
            (l.rfind("/set ", 0) == 0 && l.find(".perform ") != std::string::npos)) return;
    b->sent.push_back(line);
    if (b->sent.size() > 500) b->sent.erase(b->sent.begin());
    Line said{0, LK::INFO, "", line};
    notify(Ev::SENT, b, &said);
}

void Core::user_exec(Buffer* b, const std::string& line) {
    auto wrote = [&] { unsigned long n = 0; for (auto& s : servers) n += s->wrote; return n; };
    unsigned long was = wrote();
    bool closing = line.rfind("/close", 0) == 0 || line.rfind("/wc", 0) == 0;  // closing a tab isn't, though it parts
    bool paste = line.find('\n') != std::string::npos;  // pasteguard sends its link later
    exec(b, line);
    if (paste || (!closing && wrote() != was)) sent++;
}

void Core::exec(Buffer* b, const std::string& input) {
    if (!b) return;
    if (input.find('\n') != std::string::npos) {
        crumb("exec", "multi-line");
        std::vector<std::string> ls;
        bool chat = true;
        size_t bytes = 0;
        for (auto l : split(input, '\n')) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l.empty()) continue;
            if (l[0] == '/' && l.rfind("//", 0) != 0) chat = false;
            ls.push_back(l[0] == '/' ? l.substr(1) : l), bytes += l.size() + 1;
        }
        Server* s = b->srv;
        // a paste of plain lines in a chat: a plugin's first (pasteguard: a pastebin link); true: it took it
        if (chat && ls.size() > 1 && s && b != pass_buf && (b->type == BT::CHANNEL || b->type == BT::QUERY) && !plugin_depth) {
            std::string all;
            for (auto& l : ls) all += (all.empty() ? "" : "\n") + l;
            if (plugin_emit("paste", s, b->name, {{"text", all}})) { last_input = time(nullptr); return; }
        }
        // a paste of plain lines: one draft/multiline message when the server takes it (and its limits allow)
        if (chat && ls.size() > 1 && s && s->state == SS::CONNECTED && s->caps.count("draft/multiline") && b != pass_buf &&
            (b->type == BT::CHANNEL || b->type == BT::QUERY) && b->name[0] != '*' && !e2e_on(b)) {
            size_t max_bytes = 0, max_lines = 0;
            for (auto& kv : split(s->cap_vals["draft/multiline"], ',')) {
                if (kv.rfind("max-bytes=", 0) == 0) max_bytes = (size_t)atol(kv.c_str() + 10);
                if (kv.rfind("max-lines=", 0) == 0) max_lines = (size_t)atol(kv.c_str() + 10);
            }
            if ((!max_bytes || bytes <= max_bytes) && (!max_lines || ls.size() <= max_lines)) {
                last_input = time(nullptr);
                s->label_buf = b->id;
                say_multi(b, ls);
                s->label_buf = 0;
                return;
            }
        }
        for (auto& l : split(input, '\n')) {
            if (index_of(b) < 0) break;  // a line (/close, /part, /disconnect) closed this tab: the rest has nowhere to go (b was freed)
            exec(b, l);
        }
        return;
    }
    std::string in = input;
    if (!in.empty() && in.back() == '\r') in.pop_back();
    struct Depth { int& d; ~Depth() { d--; } } depth{++exec_depth};
    // the webchat's Apply sends every row (/set) and Apply & save a /save at once: while a guarded /set waits for the lock password those are
    // not attempts at it (they'd be "Wrong password" and use up its tries), lock_gate queues them
    bool gate_cmd = !gate_what.empty() && (in.rfind("/set ", 0) == 0 || in == "/save");
    if (b == pass_buf && from_web == pass_web && !gate_cmd) {  // a password prompt: this line is it, never sent or shown (only from the side that asked)
        auto done = std::move(pass_done);
        pass_buf = nullptr, pass_done = nullptr;
        notify(Ev::BUFFER, b);  // back to a normal input line (unless done asks again)
        if (in.empty()) {
            print(b, LK::INFO, "Cancelled");
            if (!gate_what.empty()) gate_fail(*this, gate_what + ": cancelled"), gate_end(*this, b);
        } else done(in);
        return;
    }
    if (in.empty()) return;
    if (!plugin_depth) last_input = time(nullptr);  // a plugin's isn't you: you can still go away
    if (in[0] != '/' || in.rfind("//", 0) == 0) {
        if (b->srv && b->name == "*channels") { list_filter(b, in); return; }  // typed in the /list table: it filters it
        say(b, in[0] == '/' ? in.substr(1) : in);
        return;
    }
    size_t sp = in.find(' ');
    std::string cmd = in.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    std::string args = sp == std::string::npos ? "" : in.substr(sp + 1);
    to_lower(cmd);
    if (cmd == "n") cmd = "names";
    crumb("exec", ("/" + cmd).c_str());  // the name only, never what follows
    auto argv = split(args, ' ');
    auto rest = [&](size_t n) { return after_words(args, n); };
    Server* s = b->srv;
    if (s) s->typed_in = b->id, s->typed_at = time(nullptr);
    // labeled-response: every line this command sends is labeled with this tab
    struct LabelScope {  // /server del may have deleted s by the end
        Core& c; Server* s; int was;
        ~LabelScope() { for (auto& sv : c.servers) if (sv.get() == s) s->label_buf = was; }
    } label_scope{*this, s, s ? s->label_buf : 0};
    if (s) s->label_buf = b->id;
    // asking about a channel you're not on: the answers go to the server tab
    if (s && !argv.empty() && (cmd == "mode" || cmd == "topic" || cmd == "names") && s->is_chan(argv[0]))
        if (Buffer* c = find(s, argv[0]); !c || !c->joined) s->typed_in = s->label_buf = s->status->id;
    auto need = [&]() {
        if (s && s->state == SS::CONNECTED) return true;
        print(b, LK::ERROR, "Not connected to a server");
        return false;
    };

    // what you type (not what plugins run): a handler returning true takes the command over
    if (!plugin_depth && plugin_emit("command", s, b->name, {{"name", cmd}, {"args", args}})) return;
    if (index_of(b) < 0) return;  // and may have closed the tab
    if (cmd == "plugin" || cmd == "plugins") { plugin_cmd(b, cmd == "plugins" ? "" : args); return; }
    if (!find_command(cmd) && plugin_run(b, cmd, args)) return;  // a plugin's command; iSekur's own always win
    if (std::string body = find_command(cmd) ? "" : ini_get(cfg, "aliases", cmd); !body.empty()) {  // /alias: its commands, here
        if (alias_depth >= 10) { print(b, LK::ERROR, "/" + cmd + ": aliases calling aliases, 10 deep: stopped"); return; }
        alias_depth++;
        for (auto& c : alias_expand(body, args, s ? s->nick : "", b->type == BT::CHANNEL ? b->name : "", s ? s->cfg.name : "")) {
            if (index_of(b) < 0) break;  // a /close in it: the rest has nowhere to go
            exec(b, c);
        }
        alias_depth--;
        return;
    }
    // the sandbox: a plugin can't leave commands to run later as you (an alias you type, perform on connect)
    if (plugin_depth && (cmd == "alias" || cmd == "perform")) { plug_print(b, LK::ERROR, "/" + cmd + " can't be run by a plugin"); return; }
    if (cmd == "alias") {  // /alias [name [/command && /command]] | del name: [aliases], written at once
        std::string name = argv.empty() ? "" : argv[0];
        to_lower(name);
        if (!name.empty() && name[0] == '/') name.erase(0, 1);
        auto& al = cfg["aliases"];
        if (name.empty()) {
            int n = 0;
            for (auto& [k, v] : al) if (!v.empty()) n++;
            print(b, LK::INFO, n ? "Aliases (/alias del name removes one):" : "No aliases: /alias ns /msg NickServ $* makes /ns, see /help alias");
            for (auto& [k, v] : al) if (!v.empty()) print(b, LK::INFO, "  /" + k + " = " + perform_show(v));
            return;
        }
        std::string err;
        if (name == "del") {
            std::string d = argv.size() > 1 ? argv[1] : "";
            to_lower(d);
            if (!d.empty() && d[0] == '/') d.erase(0, 1);
            if (d.empty() || ini_get(cfg, "aliases", d).empty()) { print(b, LK::ERROR, d.empty() ? "Usage: /alias del name" : "No alias /" + d); return; }
            al.erase(d);
            if (unsaved.count("aliases")) unsaved["aliases"].erase(d);
            if (cfg_path.empty() || ini_drop_key_file(cfg_path, "aliases", d, err)) did(b, "Removed the alias /" + d + " (saved)");
            else print(b, LK::ERROR, err);
            return;
        }
        if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos) { print(b, LK::ERROR, "An alias's name takes letters, digits, _ and -"); return; }
        if (find_command(name)) { print(b, LK::ERROR, "/" + name + " is iSekur's own command: pick another name"); return; }
        std::string body = rest(1);
        if (body.empty()) {
            std::string v = ini_get(cfg, "aliases", name);
            print(b, v.empty() ? LK::ERROR : LK::INFO, v.empty() ? "No alias /" + name + ": /alias " + name + " /command makes it" : "/" + name + " = " + perform_show(v));
            return;
        }
        std::string body_n = perform_join(perform_lines(body));  // each command with its /
        bool had = !ini_get(cfg, "aliases", name).empty();
        al[name] = unsaved["aliases"][name] = body_n;
        if (save_section(*this, "aliases", b)) did(b, (had ? "Changed /" : "Made /") + name + " = " + perform_show(body_n) + " (saved)");
        return;
    }
    if (cmd == "help") { help(b, args); return; }
    if (cmd == "about") { about(b); return; }
    if (cmd == "logs") {  // the log browser, at this tab's logs; text: searched there right away (the webchat opens its own)
        if (!tty || from_web) { print(b, LK::INFO, "The log browser is a window: /logs in the terminal or the webchat"); return; }
        logs_win = dirty = true, logs_q = args;
        logs_at = b->srv ? b->srv->cfg.name + (b->type == BT::STATUS ? "" : "\t" + safe_name(b->name)) : "";
        return;
    }
    if (cmd == "keys") {  // the terminal's window (the webchat opens its own dialog)
        if (!argv.empty()) keys_cmd(b, argv);
        else if (tty && !from_web) keys_win = dirty = true;
        else print(b, LK::INFO, "The key list is a window: F1 or Alt+K in the terminal or the webchat");
        return;
    }
    if (cmd == "guide") { guide(b, args); return; }
    if (cmd == "typing") {  // /typing [on|off]: like /statusbar, kept until restart unless /save
        if (!args.empty() && args != "on" && args != "off") { print(b, LK::ERROR, "Usage: /typing [on|off]"); return; }
        bool on = args.empty() ? !opt_on(nullptr, "typing_effect", false) : args == "on";
        cfg["general"]["typing_effect"] = unsaved["general"]["typing_effect"] = on ? "on" : "off";
        int n = typing_quiet(on);
        did(b, std::string("Typing effect ") + (on ? "on: messages type themselves out" : "off") + " (/save to keep it)");
        did(b, on ? "Quiet mode is on as well" + std::string(n ? " in " + std::to_string(n) + " channel" + (n > 1 ? "s" : "") : "") +
                                    ": joins, parts, quits, nick changes and mode changes are hidden while typing is on"
                              : n ? "Quiet mode is off again in " + std::to_string(n) + " channel" + (n > 1 ? "s" : "") +
                                        " (the ones you made quiet yourself stay quiet)"
                                  : "Quiet mode unchanged: the quiet channels were made quiet by you");
        return;
    }
    if (cmd == "e2e" || cmd == "sq") { e2e_cmd(b, args); return; }
    if (plugin_depth && (cmd == "exec" || cmd == "sh")) { plug_print(b, LK::ERROR, "/" + cmd + " can't be run by a plugin"); return; }  // the sandbox: no programs
    if (plugin_depth && cmd == "upload") { plug_print(b, LK::ERROR, "/upload can't be run by a plugin"); return; }  // the sandbox: a plugin never names a file of yours
    if (cmd == "upload") { upload_cmd(b, args); return; }
    if (plugin_depth && (cmd == "backup" || cmd == "restore" || cmd == "update")) { plug_print(b, LK::ERROR, "/" + cmd + " can't be run by a plugin"); return; }  // the sandbox: a plugin never reads or replaces the config, nor the program
    if (cmd == "update") { update_start(b, args == "-y"); return; }
    if (cmd == "bug") { bug(b); return; }
    if (cmd == "backup" || cmd == "restore") {  // about iSekur itself, not a network or a channel: its boxes and every line it says are in the CMD tab, wherever it was typed (and you are taken there: select moves the webchat too)
        Buffer* home = bufs.front().get();
        select(home);
        if (cmd == "backup") { backup_cmd(home, args); return; }
        // replaces everything, the lock password and web.* included: with a lock password, that password first (the bare /restore only lists and asks which one)
        if (!trim(args).empty() && lock_gate(*this, home, in, "the whole configuration", false)) return;
        restore_cmd(home, args);
        return;
    }
    if (cmd == "exec" || cmd == "sh") { exec_cmd(b, args); return; }
    if (cmd == "dcc") { dcc_cmd(b, args); return; }
    if (cmd == "lock") { lock_cmd(b, args); return; }
    if (cmd == "servers") {  // the terminal: the settings window at the first server, or at /servers name (the webchat opens its Servers window)
        if (!argv.empty() && !std::any_of(servers.begin(), servers.end(), [&](auto& sv) { return sv->cfg.name == argv[0]; })) {
            print(b, LK::ERROR, "No network " + argv[0]); return;
        }
        if (tty && !from_web) { settings_win = settings_servers = dirty = true; settings_srv = argv.empty() ? "" : argv[0]; return; }
        if (servers.empty()) { print(b, LK::INFO, "No servers: /server host [port] [-tls] adds one"); return; }
        for (auto& sv : servers)
            print(b, LK::INFO, sv->cfg.name + "  " + sv->cfg.host + ":" + std::to_string(sv->cfg.port) + (sv->cfg.tls ? " (TLS)" : "") +
                                   (sv->state == SS::CONNECTED ? "  connected" : sv->state == SS::DISCONNECTED ? "  not connected" : "  connecting") +
                                   (sv->cfg.autoconnect ? "" : "  (not at startup)"));
        return;
    }
    if (cmd == "checkconf") {  // the file as it is on disk; unsaved /set changes aren't in it yet
        auto p = conf_check(cfg_path);
        for (auto& l : p) print(b, LK::ERROR, l);
        print(b, LK::INFO, cfg_path + (p.empty() ? ": no problems found" : ": " + std::to_string(p.size()) + (p.size() == 1 ? " problem" : " problems") +
                                                                        ". Fix them in the file and /reload, or with /set and /save"));
        if (!unsaved.empty()) print(b, LK::INFO, "Unsaved changes aren't in the file yet: /save, then /checkconf checks them too");
        return;
    }
    if (cmd == "set") {  // /set [section.]key [value]; section defaults to general
        auto secret = secret_key;
        if (argv.empty()) {
            if (tty && !from_web) { settings_win = dirty = true; return; }  // the terminal's settings window
            std::string last;
            for (auto& st : settings()) {
                if (st.head != last) print(b, LK::INFO, std::string(last.empty() ? "" : "\n") + "\x02" + (last = st.head) + "\x02");  // a topic's header
                print(b, LK::INFO, st.key + " = " + st.val);
            }
            return;
        }
        size_t dot = argv[0].rfind('.');
        std::string sec = dot == std::string::npos ? "general" : argv[0].substr(0, dot);
        std::string key = dot == std::string::npos ? argv[0] : argv[0].substr(dot + 1);
        std::string val = rest(1);
        if (val == "\"\"") val.clear();  // /set key "": empty, i.e. the default again
        if (!val.empty() && val.back() == ' ' && !setting_choices(sec, key).empty()) val.erase(val.find_last_not_of(' ') + 1);  // "block ": a word from a list has no spaces to keep
        if (key.empty() || sec.empty()) { print(b, LK::ERROR, "Usage: /set [section.]key value"); return; }
        if (key == "name" && sec.rfind("server.", 0) == 0) {  // not a key: the settings window's name row
            if (argv.size() == 1) print(b, LK::INFO, argv[0] + " = " + sec.substr(7));
            else if (val.empty()) print(b, LK::ERROR, "A server needs a name: /server del " + sec.substr(7) + " removes it");
            else rename_server(b, sec.substr(7), val);
            return;
        }
        // one already in the config (a typo, an old key) can still be shown or cleared
        if (!key_known(sec, key) && !(cfg.count(sec) && cfg.at(sec).count(key))) { print(b, LK::ERROR, "No setting " + argv[0] + ": /set lists them"); return; }
        if (argv.size() == 1) {
            std::string def = ini_get(defaults, sec, key);
            if (std::string t = sec == "general" ? theme_def(theme, key) : ""; !t.empty()) def = t + ", the theme's";
            else if (def.empty()) def = code_def(cfg_path, sec, key);
            print(b, LK::INFO, argv[0] + " = " + (secret(key) && !ini_get(cfg, sec, key).empty() ? "********" : (key == "perform" || sec == "aliases") && !ini_get(cfg, sec, key).empty() ? perform_show(ini_get(cfg, sec, key)) : ini_get(cfg, sec, key, def.empty() ? "(not set: default)" : def + "  (default)")));
            if (!secret(key)) {  // and what it can be set to
                auto ch = setting_choices(sec, key);
                std::string l, h = setting_hint(sec, key);
                for (auto& o : ch) l += (l.empty() ? "" : " | ") + o;
                if (!l.empty() && key != "theme") print(b, LK::INFO, "  takes: " + l);  // the themes: /theme lists them
                if (!h.empty()) print(b, LK::INFO, "  " + h);
            }
            return;
        }
        // the sandbox: a plugin can't switch /exec on, open the webchat or the BNC or move dcc_dir either
        if (plugin_depth && (lock_guarded(sec, key) || key == "perform" || sec == "aliases")) { plug_print(b, LK::ERROR, "/set " + argv[0] + " can't be run by a plugin"); return; }
        // a value the key can't take is refused here, before it's in the config (the same check /checkconf does)
        if (!val.empty())
            if (std::string m = bad_value(sec, key, val); !m.empty()) {
                print(b, LK::ERROR, m + " (unchanged)");
                if (from_web) set_refused += (set_refused.empty() ? "" : " · ") + m;
                return;
            }
        // a grabbed session can't switch /exec on, or point the webchat at other folders or logins, without the lock password
        if (lock_guarded(sec, key) && val != ini_get(cfg, sec, key) && lock_gate(*this, b, in, argv[0], !(sec == "general" && (key == "lock" || key == "lock_password_hash" || key == "lock_biometric")))) return;
        // a password typed into a *password_hash key is kept as its hash
        if (key.size() >= 13 && key.compare(key.size() - 13, 13, "password_hash") == 0 && !val.empty() && val.rfind("pbkdf2$", 0) != 0)
            val = hash_password(val);
        if (sec == "general" && key == "theme") val = theme_name(val);  // "dracula.theme" is saved as "dracula"
        if (!unsaved[sec].count(key)) set_was[sec][key] = cfg[sec][key];
        // back to what it was (the webchat's Close undoing a switch): nothing to save. Keys made unsaved by
        // /ignore, /hilight... have no set_was: they stay unsaved
        if (set_was.count(sec) && set_was[sec].count(key) && set_was[sec][key] == val) {
            unsaved[sec].erase(key), set_was[sec].erase(key);
            if (unsaved[sec].empty()) unsaved.erase(sec);
        } else unsaved[sec][key] = val;
        cfg[sec][key] = val;
        std::string err;
        bool saved_now = false;
        // written now, like /autojoin auto: it must still be on after a restart. A server not saved yet keeps it unsaved
        if ((key == "autojoin_sync" || key == "snotice_format" || key == "update_channel") && !cfg_path.empty() && !unsaved[sec].count("host")) {
            if (ini_save(cfg_path, Ini{{sec, {{key, val}}}}, err)) {
                saved_now = true, unsaved[sec].erase(key), set_was[sec].erase(key);
                if (unsaved[sec].empty()) unsaved.erase(sec);
            } else print(b, LK::ERROR, err);
        }
        if (sec == "general" && key == "theme") {
            if (load_theme(val.empty() ? "default" : val, theme, err)) {  // "": the default theme, as at start
                Ini part;
                part["general"]["theme"] = val;
                // a theme with its own font (mirc: Fixedsys) brings it; a /set web_font after this wins again
                if (!theme.lay("font", "").empty() && !ini_get(cfg, "general", "web_font").empty())
                    cfg["general"]["web_font"] = part["general"]["web_font"] = "";
                if (!theme.lay("font_size", "").empty() && !ini_get(cfg, "general", "web_font_size").empty())  // same for the size
                    cfg["general"]["web_font_size"] = part["general"]["web_font_size"] = "";
                // a theme you keep sticks: written now, so the next start opens with it, no /save needed
                for (auto& [k, v] : part["general"]) unsaved["general"].erase(k), set_was["general"].erase(k);
                if (unsaved["general"].empty()) unsaved.erase("general");
                if (!cfg_path.empty()) {
                    if (ini_save(cfg_path, part, err)) saved_now = true;
                    else print(b, LK::ERROR, err), unsaved["general"].insert(part["general"].begin(), part["general"].end());
                }
                notify(Ev::THEME, nullptr);
            } else print(b, LK::ERROR, err);
        }
        // servers pick up host/port/sasl/... on their next connect; flood limits now
        for (auto& sv : servers) {
            sv->cfg = server_cfg(sv->cfg.name);
            if (key == "nick" && (sec == "general" || sec == "server." + sv->cfg.name) && !sv->last_nick.empty())
                remember_nick(sv.get(), "");  // /set nick wins over the last /nick
            load_flood(sv.get());
            if (key == "autojoin_sync" && (sec == "general" || sec == "server." + sv->cfg.name)) autojoin_open(sv.get());
            if (sec == "general" || sec == "server." + sv->cfg.name) {
                if (key == "avatars") avatar_switch(sv.get());
                if (key == "avatar_url") avatar_send(sv.get());
            }
            if (key == "keep_nick" && !sv->keep.empty() && opt_on(sv.get(), key, true)) query_watch(sv.get(), sv->keep, true);
        }
        if (sec == "general" && key == "theme_dir") {  // the current theme from there, if it has it
            theme_dir = val;
            Theme t;
            if (load_theme(start_theme(), t, err)) theme = t, notify(Ev::THEME, nullptr);
        }
        if (sec == "keys" || (sec == "general" && (key == "timestamp_hover" || key == "mouse" || key == "cursor"))) cfg_changed = true;  // the terminal applies them (tui apply_cfg)
        if (sec == "general" && key == "scrollback") max_lines = (size_t)std::max(100, atoi(opt(nullptr, "scrollback", "2000").c_str()));
        if (sec == "general" && (key.rfind("timestamp", 0) == 0 || key == "scrollback" || key == "nick_width" || key == "own_nick_color" || key == "complete_suffix" || key.rfind("web_", 0) == 0 || key == "mobile_gestures" || key == "input_prompt" || key == "tab_numbers" || key == "snotice_format")) notify(Ev::THEME, nullptr);  // the webchat redraws its lines with them
        if (sec == "general" && (key == "own_nick_color" || key == "theme")) plugins_reshow();  // what nickcolors painted follows the new colors
        if (key == "log" || key == "log_dir")  // off, or another folder: the next line opens the one there
            for (auto& t : bufs)
                if (t->log && (!opt_on(t->srv, "log", false) || log_path(t.get()) != t->log_file)) log_close(t.get());
        if (key == "log") notify(Ev::THEME, nullptr);  // the webchat shows its Logs button only while logging
        if (sec == "general" && key == "typing_effect") typing_quiet(opt_on(nullptr, "typing_effect", false));  // like /typing
        if (sec == "general" && (key == "fifo" || key == "fifo_path")) fifo_open();  // the pipe opens, moves or closes at once
        // autostart on/off starts / stops the service now too (main loop answers); a daemon keeps its webchat, the only way back in
        bool svc_now = key == "autostart" && (sec == "bnc" || (sec == "web" && (Web::autostart(cfg) || !daemon)));
        if (svc_now) {
            std::string v = ini_get(cfg, sec, "autostart", "off");
            bool on = sec == "web" ? Web::autostart(cfg) : v == "on" || v == "true" || v == "yes" || v == "1";
            if (sec == "web") web_req_buf = b, web_req = on ? WebReq::START : WebReq::STOP;
            else bnc_req_buf = b, bnc_req = on ? BncReq::START : BncReq::STOP;
        }
        dirty = true;
        std::string shown = val.empty() ? "(default)" : secret(key) ? "********" : key == "perform" || sec == "aliases" ? perform_show(val) : val;  // "": back to the default
        // the two tab list widths look alike: say which one this was
        std::string twin = key == "tab_bar_width" ? "  (the terminal's; the webchat's is web_tree_width)" : key == "web_tree_width" ? "  (the webchat's; the terminal's is tab_bar_width)" : "";
        if (saved_now) { did(b, argv[0] + " = " + shown + twin + "  (saved)"); return; }
        did(b, argv[0] + " = " + shown +
                               (sec.rfind("server.", 0) == 0 ? "  (used on the next /connect)"
                                : svc_now                   ? ""
                                : sec == "web"              ? "  (applies after /web restart)"
                                : sec == "bnc"              ? "  (applies after /bnc restart)"
                                                            : "") +
                               twin + "  - /save writes it to the config");
        return;
    }
    if (cmd == "ignore" || cmd == "unignore") {  // mIRC's: /ignore [-pcntidjkx] [-w] [-r] [-uN] nick|mask [type]
        // types: p private, c channel, n notice, t CTCP, i invite, d DCC, j joins/parts/quits/nicks, k strip colors, x exception
        std::string types, usage = "Usage: /ignore [-pcntidjkx] [-w] [-r] [-u time] [nick|mask [0-9]]  (/help ignore)";
        bool all = false, rm = cmd == "unignore";
        time_t now = time(nullptr), span = 0;
        std::vector<std::string> rest;
        for (size_t i = 0; i < argv.size(); i++) {
            const std::string& a = argv[i];
            if (a.size() < 2 || a[0] != '-') { rest.push_back(a); continue; }
            // ponytail: the old "-t 2h mask" stays a time when a span and a mask follow; -t alone is CTCPs, as in mIRC
            if (a == "-t" && i + 2 < argv.size() && parse_span(argv[i + 1])) { span = parse_span(argv[++i]); continue; }
            for (size_t j = 1; j < a.size(); j++) {
                char c = a[j];
                if (c == 'w') all = true;
                else if (c == 'r') rm = true;
                else if (c == 'l') {}  // list: what no mask does anyway
                else if (c == 'u') {  // -u60 or -u 2h; a bare number is seconds, as in mIRC
                    std::string v = j + 1 < a.size() ? a.substr(j + 1) : i + 1 < argv.size() ? argv[++i] : "";
                    span = v.find_first_not_of("0123456789") == std::string::npos ? atol(v.c_str()) : parse_span(v);
                    if (v.empty() || span <= 0 || span > 100000000LL * 604800) { print(b, LK::ERROR, usage + "  (time: 60, 30m, 2h, 1d12h)"); return; }
                    break;
                } else if (strchr("pcntidjkx", c)) { if (types.find(c) == std::string::npos) types += c; }
                else { print(b, LK::ERROR, usage); return; }
            }
        }
        if (!all && !s) { print(b, LK::ERROR, "Ignores are per network: use it in one of its tabs, or -w for every network"); return; }
        std::string sec = all ? "general" : "server." + s->cfg.name, where = all ? "every network" : s->cfg.name;
        std::vector<std::string> masks;  // the live entries: one that ran out is dropped here
        for (auto& e : split(ini_get(cfg, sec, "ignore"), ' ')) {
            time_t until;
            ign_mask(e, &until);
            if (!until || until > now) masks.push_back(e);
        }
        if (rest.empty()) {
            std::string shown;
            for (auto& e : masks) {
                time_t until;
                std::string ty, m = ign_mask(e, &until, &ty);
                shown += (shown.empty() ? "" : " ") + m + (ty != "pcntid" ? " [" + ty + "]" : "") +
                         (until ? " (" + fmt_dur((long)(until - now)) + " left)" : "");
            }
            std::string there;  // soju's own list (bouncer_ignores)
            if (!all) for (auto& n : s->blocked) there += (there.empty() ? "" : " ") + n;
            if (!masks.empty() || there.empty()) print(b, LK::INFO, masks.empty() ? "Ignore list on " + where + " is empty" : "Ignoring on " + where + ": " + shown);
            if (!there.empty()) print(b, LK::INFO, "Ignoring on " + where + ", kept by the bouncer: " + there);
            if (!all && !ini_get(cfg, "general", "ignore").empty()) print(b, LK::INFO, "On every network too: /ignore -lw");
            return;
        }
        std::string mask = rest[0], who = mask;
        if (who.size() > 4 && who.compare(who.size() - 4, 4, "!*@*") == 0) who.resize(who.size() - 4);
        // bouncer_ignores: a nick and nothing else goes on soju's list, not the config's, and off it too: the other clients
        // there follow. Masks, types and times stay here, soju has none
        bool plain = s && !all && s->blocks && s->state == SS::CONNECTED && rest.size() == 1 && who.find_first_of("*?!@:,") == std::string::npos && !s->is_chan(who);
        bool there = plain && s->blocked.count(s->lower(who));
        auto block = [&](const char* v) { s->send("METADATA " + who + " SET soju.im/blocked " + v); };  // its METADATA back says it's done
        if (!rm && plain && types.empty() && !span) {
            if (there) print(b, LK::INFO, who + " is ignored on " + where + " already, by the bouncer");
            else block("1");
            return;
        }
        if (rest.size() > 1) {  // nick N: their address, as the nicklists know it
            const std::string& n = rest[1];
            if (n.size() != 1 || !isdigit((unsigned char)n[0])) { print(b, LK::ERROR, usage); return; }
            std::string uh;
            for (auto& o : bufs)
                if (s && o->srv == s)
                    if (auto f = o->nicks.find(s->lower(mask)); f != o->nicks.end() && !f->second.host.empty()) { uh = f->second.host; break; }
            if (uh.empty()) { print(b, LK::ERROR, "No address known for " + mask + " (/whois it, or join a channel with it)"); return; }
            mask = ign_addr(mask, uh, n[0] - '0');
        } else if (mask.find('!') == std::string::npos && mask.find('@') == std::string::npos) mask += "!*@*";
        auto it = std::find_if(masks.begin(), masks.end(), [&](const std::string& e) { return irc_lower(ign_mask(e)) == irc_lower(mask); });
        if (rm) {
            if (there) block("0");
            if (it == masks.end()) { if (!there) print(b, LK::ERROR, mask + " is not ignored on " + where); return; }  // in the config as well: off both
            masks.erase(it);
        } else {  // again: the new types and time (or for good) replace the old
            std::string e = mask + (types.empty() || types == "pcntid" ? "" : "," + types) + (span ? "=" + std::to_string((long long)(now + span)) : "");
            if (it == masks.end()) masks.push_back(e);
            else *it = e;
        }
        std::string joined;
        for (auto& m : masks) joined += (joined.empty() ? "" : " ") + m;
        cfg[sec]["ignore"] = unsaved[sec]["ignore"] = joined;
        std::string what = types.empty() || rm ? "" : types == "x" ? " (an exception: never ignored)" : " (" + types + ")";
        did(b, (rm ? "No longer ignoring " : types == "x" ? "Never ignoring " : "Ignoring ") + mask + what + " on " + where +
                               (span && !rm ? " for " + fmt_dur((long)span) : "") + " (/save to keep)");
        return;
    }
    if (cmd == "hilight") {  // /hilight [add|del] word: words highlighted besides your nick, * matches anything, per network
        if (!s) { print(b, LK::ERROR, "Highlights are per network: use it in one of its tabs"); return; }
        std::string sec = "server." + s->cfg.name;
        auto words = split(ini_get(cfg, sec, "hilight_words"), ' ');
        if (argv.size() < 2 || (argv[0] != "add" && argv[0] != "del")) {
            if (!argv.empty()) { print(b, LK::ERROR, "Usage: /hilight [add|del] word"); return; }
            print(b, LK::INFO, words.empty() ? "Highlighting only your nick on " + s->cfg.name + " (/hilight add word)" : "Highlighting on " + s->cfg.name + " your nick and: " + ini_get(cfg, sec, "hilight_words"));
            return;
        }
        std::string w = irc_lower(argv[1]);
        auto it = std::find(words.begin(), words.end(), w);
        if (argv[0] == "add" && it == words.end()) words.push_back(w);
        if (argv[0] == "del") {
            if (it == words.end()) { print(b, LK::ERROR, w + " is not highlighted"); return; }
            words.erase(it);
        }
        std::string joined;
        for (auto& x : words) joined += (joined.empty() ? "" : " ") + x;
        cfg[sec]["hilight_words"] = unsaved[sec]["hilight_words"] = joined;
        did(b, (argv[0] == "add" ? "Highlighting " : "No longer highlighting ") + w + " on " + s->cfg.name + " (/save to keep)");
        return;
    }
    if (cmd == "save") {
        if (!gate_what.empty() && pass_buf) { gate_save = true, print(b, LK::INFO, "Saving once the lock password is answered"); return; }  // a guarded /set waits for it: it goes in the file too
        std::string err, held;  // held: temporary /server ones, kept out of the file
        Ini part;
        for (auto& [sec, kv] : unsaved)
            if (sec.rfind("server.", 0) == 0 && temp(sec.substr(7))) held += (held.empty() ? "" : ", ") + sec.substr(7);
            else part[sec] = kv;
        std::string note = held.empty() ? "" : " (not " + held + ": a /server without -save; /autojoin snap or /server -save keeps it)";
        if (part.empty()) { print(b, LK::INFO, "Nothing to save" + note); return; }
        if (!ini_save(cfg_path, part, err)) { print(b, LK::ERROR, err); return; }
        for (auto& [sec, kv] : part) unsaved.erase(sec), set_was.erase(sec);
        did(b, "Saved " + cfg_path + note);
        return;
    }
    if (cmd == "quit") {  // this tab's server only (mIRC's way); /exit closes iSekur
        if (!s) { print(b, LK::ERROR, "Not a server's tab: /quit leaves the server of the tab you're on; /exit closes iSekur"); return; }
        if (s->state == SS::DISCONNECTED && !s->retrying()) { print(b, LK::ERROR, "Not connected to " + s->cfg.name); return; }
        exec(b, "/disconnect " + args);
        return;
    }
    if (cmd == "exit" || cmd == "restart") {  // the frontends ask first while connected (-y skips that); here it just goes
        // with a lock password, that password too: an unlocked terminal or a webchat left open can't close iSekur
        // (Alt+D still detaches freely: everything stays connected)
        static bool exit_ok = false;
        if (lock_on() && !exit_ok) {
            std::string line = in;
            ask_pass(b, "lock password", [this, b, line](const std::string& p) {
                if (auto e = lock_try(p, "iSekur keeps running"); !e.empty()) { print(b, LK::ERROR, e); return; }
                exit_ok = true, exec(b, line), exit_ok = false;
            }, true, "Exit", {"Locking is on: the lock password closes iSekur", "Alt+D detaches instead"});
            return;
        }
        if (args == "-y" || args.rfind("-y ", 0) == 0) args = args.size() > 3 ? args.substr(3) : "";
        if (cmd == "restart" && access(self.c_str(), X_OK) != 0) {  // before anything quits: a restart that can't start again is an /exit
            print(b, LK::ERROR, "Can't restart: " + (self.empty() ? "iSekur doesn't know where it was started from" : self + " is gone or not runnable") + ". /exit closes iSekur");
            return;
        }
        restart = cmd == "restart";
        quit_msg = args;
        for (auto& sv : servers)
            if (sv->state != SS::DISCONNECTED)
                sv->user_quit = true, sv->send_now("QUIT :" + (args.empty() ? bye(sv.get(), "quit_message") : args));
        quit = true;
        return;
    }
    if (cmd == "login") {  // /login sasl|cert|nickserv|password|none: this network's login, asked in dialogs and saved
        std::string m = argv.empty() ? "" : to_lower(argv[0]);
        if (!s) { print(b, LK::ERROR, "Not a server's tab: /login sets the login of the network you're in"); return; }
        if (m != "none" && !login_kind(m)) { print(b, LK::ERROR, "Usage: /login sasl|cert|nickserv|password|none  (/help login)"); return; }
        login_ask(b, s->cfg.name, m, true, nullptr);
        return;
    }
    if (cmd == "server" && !argv.empty() && argv[0] == "rename") {  // /server rename [old] [new]: asks for what's missing
        std::string from = argv.size() > 1 ? argv[1] : s ? s->cfg.name : "";
        if (from.empty()) { print(b, LK::ERROR, "Usage: /server rename old new"); return; }
        if (argv.size() < 3) {
            ask_pass(b, "new name", [this, from](const std::string& v) { if (!v.empty()) rename_server(active, from, v); }, false,
                     "Rename " + from, {"Its config section, tab and logs follow", "Letters, digits, . _ and -"});
            return;
        }
        rename_server(b, from, argv[2]);
        return;
    }
    if (cmd == "server" && !argv.empty() && argv[0] == "del") {  // /server del name: out of iSekur and the config
        if (argv.size() < 2) { print(b, LK::ERROR, "Usage: /server del name"); return; }
        std::string name = argv[1], sec = "server." + name, err;
        Server* t = nullptr;
        for (auto& sv : servers)
            if (sv->cfg.name == name) t = sv.get();
        if (!t && !cfg.count(sec)) { print(b, LK::ERROR, "No server named " + name); return; }
        std::string nets, from = ini_get(cfg, sec, "bouncer");
        for (auto& n : bouncer_children(name)) {  // they have no address or login without it
            if (!drop_server(n, err)) print(bufs.front().get(), LK::ERROR, err);
            nets += (nets.empty() ? "" : ", ") + n;
        }
        bool ok = drop_server(name, err);  // b may be one of its tabs
        Buffer* home = bufs.front().get();
        if (!ok) { print(home, LK::ERROR, err); return; }
        print(home, LK::INFO, "Deleted server " + name + " (and its [" + sec + "] in the config)" + (nets.empty() ? "" : ", with its networks " + nets));
        if (!from.empty() && cfg.count("server." + from))
            info_note(home, name + " is a network of " + from + ": it comes back when that reconnects, unless you delete it in the bouncer");
        return;
    }
    if (cmd == "server") {
        if (argv.empty()) { print(b, LK::ERROR, "Usage: /server host [port] [-tls] [-noverify] [-name name] [-nick nick] [-host vhost] [-cap|-nocap] [-cmdspeed ms] [-cmdmax n] [-noproxy] [-4|-6] [-wsproto auto|text|binary] [-rawlog] [-login method] [-save] [-noconnect] | del name"); return; }
        std::string nick, port, login, name;
        std::vector<std::string> pos;  // the address, then the port
        std::vector<std::pair<std::string, std::string>> sets;  // config keys the options write: -host, -cap, -nocap, -cmdspeed, -cmdmax, -noproxy, -4, -6, -wsproto
        bool tls = false, verify = true, rawlog_on = false, keep = false, nocon = false;
        // the options come before or after the address, like irssi's: /server -host vhost irc.sekurnet.org 6697 -tls
        for (size_t i = 0; i < argv.size(); i++) {
            const std::string& a = argv[i];
            if (a.empty() || a[0] != '-') { pos.push_back(a); continue; }
            if (a == "-tls") tls = true;
            else if (a == "-noverify") verify = false;
            else if (a == "-cap" || a == "-nocap") sets.push_back({"cap", a == "-cap" ? "true" : "false"});
            else if (a == "-noproxy") sets.push_back({"noproxy", "true"});
            else if (a == "-4" || a == "-6") sets.push_back({"ip_version", a.substr(1)});
            else if (a == "-rawlog") rawlog_on = true;
            else if (a == "-save") keep = true;
            else if (a == "-noconnect") nocon = true;  // add it (and -save it) without connecting: /connect name later
            else if (a == "-name" || a == "-nick" || a == "-login" || a == "-host" || a == "-wsproto" || a == "-cmdspeed" || a == "-cmdmax") {
                if (i + 1 >= argv.size()) { print(b, LK::ERROR, a + " takes a value (/help server)"); return; }
                const std::string& v = argv[++i];
                if (a == "-name") name = v;
                else if (a == "-nick") nick = v;
                else if (a == "-login") login = v, to_lower(login);
                else if (a == "-host") sets.push_back({"vhost", v});
                else if (a == "-wsproto") {
                    std::string w = v;
                    to_lower(w);
                    if (w != "auto" && w != "text" && w != "binary") { print(b, LK::ERROR, "-wsproto takes auto, text or binary"); return; }
                    sets.push_back({"ws_protocol", w});
                }
                else {
                    bool speed = a == "-cmdspeed";
                    if (v.size() > 6 || v.find_first_not_of("0123456789") != std::string::npos || (!speed && atoi(v.c_str()) < 1)) {
                        print(b, LK::ERROR, speed ? "-cmdspeed takes milliseconds (0: no flood protection)" : "-cmdmax takes a number of commands, 1 or more");
                        return;
                    }
                    sets.push_back({speed ? "flood_interval_ms" : "flood_burst", v});
                }
            }
            else { print(b, LK::ERROR, "No option " + a + " (/help server)"); return; }
        }
        if (pos.empty()) { print(b, LK::ERROR, "Usage: /server host [port] [options]  (/help server)"); return; }
        // an IPv6 address: bare (2001:db8::1) or in brackets with a port ([2001:db8::1]:6697); the lookup takes it bare
        std::string host = pos[0];
        if (host[0] == '[') {
            size_t e = host.find(']');
            if (e != std::string::npos && e + 1 < host.size() && host[e + 1] == ':') port = host.substr(e + 2);
            host = host.substr(1, e == std::string::npos ? std::string::npos : e - 1);
        }
        if (pos.size() > 1) port = pos.back();
        // no -name: the host is the name, and what a [server.x] can't have (an address's :) turns to -
        std::string wh, wpath, dname = host;
        int wport;
        bool wtls;
        if (ws_url(host, wh, wport, wpath, wtls)) dname = wh;  // wss://irc.sekurnet.org/ws: named irc.sekurnet.org
        for (char& ch : dname) if (!server_name_ok(std::string(1, ch))) ch = '-';
        if (name.empty()) name = dname;
        // the name is a config section: [server.<name>]
        if (!server_name_ok(name)) {
            print(b, LK::ERROR, "A server name can have letters, digits, . _ and - only");
            return;
        }
        if (!login.empty() && !login_kind(login)) { print(b, LK::ERROR, "-login takes sasl, cert, nickserv or password"); return; }
        std::string sec = "server." + name;
        for (auto& sv : servers)
            if (sv->cfg.name == name) {  // the options of a known one that set something: kept, then the reconnect
                for (auto& [k, v] : sets) cfg[sec][k] = unsaved[sec][k] = v;
                sv->cfg = server_cfg(name), load_flood(sv.get());
                if (keep && save_section(*this, sec, b)) print(b, LK::INFO, name + " saved");
                if (rawlog_on) rawlog(sv->status, "on");
                if (nocon) { print(b, LK::INFO, name + " updated, not connected: /connect " + name); return; }
                connect(sv.get());
                select(sv->status);
                return;
            }
        if (port.empty() || (tls && port == "6667")) port = tls ? "6697" : "6667";
        // in the config for this run (unsaved: /autojoin snap writes the whole section), a /save leaves it out; -save writes it now
        for (auto& [k, v] : std::map<std::string, std::string>{
                 {"host", host}, {"port", port},
                 {"tls", tls ? "true" : "false"}, {"tls_verify", verify ? "true" : "false"}})
            cfg[sec][k] = unsaved[sec][k] = v;
        if (!nick.empty()) cfg[sec]["nick"] = unsaved[sec]["nick"] = nick;
        for (auto& [k, v] : sets) cfg[sec][k] = unsaved[sec][k] = v;
        ServerCfg sc = server_cfg(name);
        Server* ns = add_server(sc);
        if (!nocon) select(ns->status);
        if (!keep) {
            temp_servers.insert(name);
            info_note(ns->status, "Not kept: gone at the next start. /autojoin snap saves it with its channels, or /server " + name + " -save");
        } else if (save_section(*this, sec, ns->status)) print(ns->status, LK::INFO, name + " saved");
        if (rawlog_on) rawlog(ns->status, "on");  // before it connects: the handshake is in it
        // -login: its questions first, since the password and the certificate go out with the connection
        if (nocon) {
            print(b, LK::INFO, name + (keep ? " added and saved" : " added") + ", not connected: /connect " + name);
            if (!login.empty()) select(ns->status), login_ask(ns->status, name, login, keep, nullptr);  // the questions are asked in its tab
        } else if (login.empty()) connect(ns);
        else {
            print(ns->status, LK::INFO, "It connects once the login is answered. Cancelled: /connect " + name + " goes ahead without one");
            login_ask(ns->status, name, login, keep, [this, name](bool ok) {
                for (auto& sv : servers)
                    if (ok && sv->cfg.name == name) connect(sv.get());
            });
        }
        return;
    }
    if (cmd == "connect") {
        Server* t = s;
        for (auto& sv : servers)
            if (!argv.empty() && sv->cfg.name == argv[0]) t = sv.get();
        if (!t) { print(b, LK::ERROR, "Usage: /connect name"); return; }
        connect(t);
        return;
    }
    if (cmd == "twitch") { twitch_cmd(b, args); return; }  // twitch.cpp
    if (cmd == "disconnect") {
        if (!s) return;
        if (s->retrying()) {  // nothing to quit, only the next try to call off
            s->user_quit = true;
            print(s->status, LK::INFO, "Stopped reconnecting to " + s->cfg.name + ": /connect tries again");
            return;
        }
        s->user_quit = true;
        s->send_now("QUIT :" + (args.empty() ? bye(s, "quit_message") : args));
        if (s->conn.st == Conn::OPEN) s->conn.pump(0, s->inbuf);
        disconnect(s, "");
        return;
    }
    if (cmd == "reconnect") {  // a QUIT (message as given), then straight back in
        if (!s) { print(b, LK::ERROR, "Not a server's tab: /connect name"); return; }
        if (s->state != SS::DISCONNECTED) exec(b, "/disconnect " + args);
        connect(s);
        return;
    }
    if (cmd == "fold") {  // the server's channels, or the console's tabs, out of the tab bar and back (right click a server tab or the console)
        if (!s && !console_tabs()) { print(b, LK::ERROR, "The console has no tabs to hide"); return; }
        fold(head(b));
        return;
    }
    if (cmd == "win" || cmd == "window") {
        select(by_num(args.substr(0, args.find(' '))));
        return;
    }
    if (cmd == "move") {  // /move N: this tab to place N among its server's tabs, a server tab (with its tabs) among the servers
        int n = atoi(args.c_str());
        Server* sv = b->srv;
        if (n < 1 || !sv) { print(b, LK::ERROR, "Usage: /move N, in a server, channel or query tab"); return; }
        std::string err;
        if (b->type == BT::STATUS) {  // before the n'th other server, or after the last; saved as [general] server_order
            std::vector<std::unique_ptr<Buffer>> mine, rest;
            for (auto& p : bufs) (p->srv == sv ? mine : rest).push_back(std::move(p));
            size_t pos = 0;
            int seen = 0;
            for (size_t i = 0; i < rest.size(); i++) {
                if (rest[i]->srv && rest[i]->type == BT::STATUS && ++seen == n) { pos = i; break; }
                if (rest[i]->srv || pos == i) pos = i + 1;  // after the last server's tabs (the console and the tabs under it stay first)
            }
            rest.insert(rest.begin() + (long)pos, std::make_move_iterator(mine.begin()), std::make_move_iterator(mine.end()));
            bufs = std::move(rest);
            std::string v;
            std::vector<Server*> ord;
            for (auto& p : bufs)
                if (p->srv && p->type == BT::STATUS) v += (v.empty() ? "" : ",") + p->srv->cfg.name, ord.push_back(p->srv);
            auto rank = [&](auto& x) { return std::find(ord.begin(), ord.end(), x.get()) - ord.begin(); };
            std::stable_sort(servers.begin(), servers.end(), [&](auto& x, auto& y) { return rank(x) < rank(y); });
            if (ini_get(cfg, "general", "server_order") != v) {  // like last_nick: state, written at once
                cfg["general"]["server_order"] = v;
                if (!ini_save(cfg_path, Ini{{"general", {{"server_order", v}}}}, err)) unsaved["general"]["server_order"] = v;
            }
        } else {
            auto it = std::find_if(bufs.begin(), bufs.end(), [&](auto& p) { return p.get() == b; });
            auto mine = std::move(*it);
            bufs.erase(it);
            size_t pos = 0;  // after the n-1'th of its server's other tabs, or its last
            int seen = 0;
            for (size_t i = 0; i < bufs.size(); i++)
                if (bufs[i]->srv == sv && (bufs[i]->type == BT::STATUS || seen++ < n - 1)) pos = i + 1;
            mine->placed = true;
            bufs.insert(bufs.begin() + (long)pos, std::move(mine));
            save_tab_order(*this, sv);
            // the autojoin list follows the tabs: channels join (and their tabs open) in its order at the next start
            auto& aj = sv->cfg.autojoin;
            auto at = [&](const std::string& e) {
                std::string ch = sv->lower(split(e, ' ')[0]);
                for (size_t i = 0; i < bufs.size(); i++)
                    if (bufs[i]->srv == sv && bufs[i]->type == BT::CHANNEL && sv->lower(bufs[i]->name) == ch) return i;
                return bufs.size();
            };
            auto was = aj;
            std::stable_sort(aj.begin(), aj.end(), [&](auto& x, auto& y) { return at(x) < at(y); });
            if (aj != was) {
                std::string v, sec = "server." + sv->cfg.name;
                for (auto& e : aj) v += (v.empty() ? "" : ",") + e;
                cfg[sec]["autojoin"] = unsaved[sec]["autojoin"] = v;
                save_section(*this, sec, b);
            }
        }
        dirty = true;
        notify(Ev::BUFFER, b);
        return;
    }
    if (cmd == "close" || cmd == "wc") { close(b); return; }
    if (cmd == "split") { split_cmd(b, args); return; }
    if (cmd == "rawlog") { rawlog(b, args); return; }
    if (cmd == "unsplit" || cmd == "merge") { split_cmd(b, "off"); return; }
    if (cmd == "quiet") {  // per tab, until restart: on|all, smart or off; alone it toggles off <-> all
        if (!args.empty() && args != "on" && args != "all" && args != "smart" && args != "off") { print(b, LK::ERROR, "Usage: /quiet [off|smart|all]"); return; }
        bool on = args == "on" || args == "all" || (args.empty() && !b->quiet && !b->smart);
        b->quiet = on, b->smart = args == "smart";
        b->quiet_typing = false;  // your choice now: /typing off leaves it
        notify(Ev::BUFFER, b);
        auto fc = fold_cfg(b);  // a folding plugin (eventshidemgr) may keep its summary rows in a quiet tab: say so, the lines aren't all hidden then
        print(b, LK::INFO, b->quiet   ? "Quiet mode on: joins, parts, quits, nick changes and mode changes are hidden here" + (fc.on && fc.quiet ? ", except what " + fold_by + " folds into its summary rows (click one to see its lines)" : std::string())
                           : b->smart ? "Quiet mode smart: joins, parts, quits, nick changes and mode changes show only for people who spoke in the last 5 minutes"
                                      : "Quiet mode off: showing joins, parts, quits, nick changes and mode changes");
        return;
    }
    if (cmd == "mute") {  // [server.X] mute: channels (or queries) that never hilight; saved now
        if (!s || b->type == BT::STATUS) { print(b, LK::ERROR, "Mute is for channels and queries: use it in that tab"); return; }
        bool on = args == "on" || (args != "off" && !muted(b));
        std::string sec = "server." + s->cfg.name, v;
        for (auto& ch : split(ini_get(cfg, sec, "mute"), ' '))
            if (!ch.empty() && s->lower(ch) != s->lower(b->name)) v += (v.empty() ? "" : " ") + ch;
        if (on) v += (v.empty() ? "" : " ") + b->name;
        cfg[sec]["mute"] = unsaved[sec]["mute"] = v;
        notify(Ev::BUFFER, b);
        // written now, like /autojoin: the tab menu's choice must hold at the next start without a /save
        if (save_section(*this, sec, b))
            did(b, b->name + (on ? " muted: no hilights or alerts from it (saved)" : " unmuted: hilights and alerts are back (saved)"));
        return;
    }
    if (cmd == "statusbar") {  // /statusbar [on|off] | item... [on|off]: what status_info shows on the status bar
        static const std::vector<std::string> items = {"up", "cpu", "mem", "load", "bat", "lag"};
        auto has = [](const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); };
        auto on = split(opt(nullptr, "status_info", "up"), ' ');
        const char* usage = "Usage: /statusbar on|off (all items), /statusbar up mem (show just these), /statusbar cpu on|off (add or remove). Items: up cpu mem load bat lag";
        if (argv.empty()) {
            std::string l;
            for (auto& it : items) l += " " + it + (has(on, it) ? ":on" : ":off");
            print(b, LK::INFO, "Status bar:" + l);
            print(b, LK::INFO, usage + 7);
            return;
        }
        std::vector<std::string> args_(argv.begin(), argv.end());
        std::string sw;  // a trailing on|off
        if (args_.back() == "on" || args_.back() == "off") sw = args_.back(), args_.pop_back();
        for (auto& x : args_)
            if (!has(items, x)) { print(b, LK::ERROR, "No status bar item \"" + x + "\". " + usage); return; }
        if (args_.empty()) on = sw == "on" ? items : std::vector<std::string>{};  // /statusbar on|off: every item
        else if (sw.empty()) on = args_;                                          // /statusbar up mem: just these
        else for (auto& x : args_) {                                             // /statusbar cpu mem on|off
            if (sw == "on" && !has(on, x)) on.push_back(x);
            if (sw == "off") on.erase(std::remove(on.begin(), on.end(), x), on.end());
        }
        std::string joined;
        for (auto& x : items)  // kept in the order they're drawn
            if (has(on, x)) joined += (joined.empty() ? "" : " ") + x;
        // "none", not empty: an empty key reads as unset, which brought the default (up) back
        cfg["general"]["status_info"] = unsaved["general"]["status_info"] = joined.empty() ? "none" : joined;
        dirty = true;
        did(b, "Status bar: " + (joined.empty() ? std::string("nothing") : joined) + " (/save to keep)");
        return;
    }
    if (cmd == "detach") {
        if (tty) detach_req = true;
        else print(b, LK::ERROR, "No terminal is attached; isekur --attach brings one");
        return;
    }
    if (cmd == "web") {  // /web [start|stop|restart|status]
        std::string a = argv.empty() ? "status" : argv[0];
        web_req_buf = b;
        if (a == "start") web_req = WebReq::START;
        else if ((a == "stop" || a == "restart") && daemon) print(b, LK::ERROR, "The webchat is the only way into this iSekur; not stopping it (/restart restarts iSekur)");
        else if (a == "stop") web_req = WebReq::STOP;
        else if (a == "restart") web_req = WebReq::RESTART;
        else if (a == "status") print(b, LK::INFO, web_url.empty() ? "Webchat is stopped (/web start)" : "Webchat on " + web_url);
        else print(b, LK::ERROR, "Usage: /web [start|stop|restart|status]");
        return;
    }
    if (cmd == "bnc") {  // /bnc [start|stop|restart|status|password]
        std::string a = argv.empty() ? "status" : argv[0];
        bnc_req_buf = b;
        if (a == "start") bnc_req = BncReq::START;
        else if (a == "stop") bnc_req = BncReq::STOP;
        else if (a == "restart") bnc_req = BncReq::RESTART;
        else if (a == "status") bnc_req = BncReq::STATUS;
        else if (a == "password") {
            if (lock_gate(*this, b, in, "the BNC password")) return;
            ask_pass(b, "BNC password", [this, b](const std::string& p1) {
                if (p1.empty()) { print(b, LK::ERROR, "No password: it stays as it was"); return; }
                ask_pass(b, "password again", [this, b, p1](const std::string& p2) {
                    if (p1 != p2) { print(b, LK::ERROR, "The passwords don't match: it stays as it was, /bnc password to try again"); return; }
                    cfg["bnc"]["password_hash"] = unsaved["bnc"]["password_hash"] = hash_password(p1);  // not /set: it says "/save writes it", saved just below
                    if (save_section(*this, "bnc", b)) did(b, "BNC password saved: other clients log in with it now");
                }, true, "BNC password", {"Type it again"});
            }, true, "BNC password", {"The password your other IRC clients log in with"});
        } else print(b, LK::ERROR, "Usage: /bnc [start|stop|restart|status|password]");
        return;
    }
    if (cmd == "back") { exec(b, "/away"); return; }  // /away with no message
    if (cmd == "grep") {  // /grep [-all] text: matching lines from scrollback, newest last
        bool all = !argv.empty() && argv[0] == "-all";
        std::string q = irc_lower(all ? rest(1) : args);
        if (q.empty()) { print(b, LK::ERROR, "Usage: /grep [-all] text"); return; }
        std::vector<Line> hits;
        for (auto& bp : bufs) {
            if (!all && bp.get() != b) continue;
            for (auto& l : bp->lines) {
                for (auto& row : l.badge_kind == 'w' ? split(l.text, '\n') : std::vector<std::string>{l.text}) {  // a whois: the row that has it
                    if (l.nolog || irc_lower(l.nick + " " + mirc_strip(row)).find(q) == std::string::npos) continue;
                    Line h{l.ts, LK::INFO, "", fmt_time(l.ts, "%Y-%m-%d %H:%M ") +
                                                  (all ? "[" + bp->name + "] " : "") +
                                                  (l.nick.empty() ? "" : "<" + l.nick + "> ") + mirc_strip(row)};
                    h.nolog = true;
                    hits.push_back(h);
                }
            }
        }
        size_t n = hits.size(), from = n > 50 ? n - 50 : 0;  // ponytail: last 50, in-memory scrollback only
        Line head{time(nullptr), LK::INFO, "", "--- " + std::to_string(n) + " match" + (n == 1 ? "" : "es") +
                                                  " for \"" + q + "\"" + (from ? ", last 50 shown" : "") + " ---"};
        head.nolog = true;
        add(b, head);
        for (size_t i = from; i < n; i++) add(b, hits[i]);
        return;
    }
    if (cmd == "markall") { mark_all_read(); did(b, "Every tab is marked read"); return; }
    if (cmd == "clear") { b->lines.clear(); b->scroll = 0; dirty = true; notify(Ev::CLEAR, b); return; }
    if (cmd == "reload") { reload(b); return; }
    if (cmd == "theme") {
        std::string err;
        while (!args.empty() && isspace((unsigned char)args.back())) args.pop_back();  // a picked suggestion leaves "ayu "
        if (argv.size() && argv[0] == "update") { theme_update(b, argv.size() > 1 ? theme_name(argv[1]) : "", from_web); return; }
        if (args.empty() && tty && !from_web) { theme_win = dirty = true; return; }  // the terminal's theme picker
        if (args.empty()) {
            std::string l;
            for (auto& n : theme_names()) l += (l.empty() ? "" : ", ") + n;
            print(b, LK::INFO, "Current theme: " + theme.name + "  (installed: " + l + ")");
        }
        else {  // like keeping it in a picker: /set theme, so it's written and the next start opens with it
            Theme t;
            if (load_theme(args, t, err)) exec(b, "/set theme " + args);
            else print(b, LK::ERROR, err);
        }
        return;
    }
    if (cmd == "nick") {
        if (argv.empty()) {
            if (s) print(b, LK::INFO, "Your nickname is " + (s->state != SS::DISCONNECTED ? s->nick : s->cfg.nick));
            else print(b, LK::ERROR, "Not a server's tab");
            return;
        }
        if (s && s->isupport.count("NICKLEN") && atoi(s->isupport["NICKLEN"].c_str()) > 0 &&
            argv[0].size() > (size_t)atoi(s->isupport["NICKLEN"].c_str())) {
            print(b, LK::ERROR, "Nicks on " + s->cfg.name + " have " + s->isupport["NICKLEN"] + " characters at most");
            return;
        }
        if (s && s->state != SS::DISCONNECTED) {
            s->keep_try = 0;  // the answer is to this one: shown
            if (s->lower(argv[0]) != s->lower(s->keep)) keep_stop(s);
            s->send("NICK " + argv[0]);
        }
        else if (s) s->cfg.nick = argv[0], print(b, LK::INFO, "Not connected: you'll be " + argv[0] + " on the next connect");
        return;
    }
    if (cmd == "me") { if (!args.empty()) say(b, args, true); return; }
    if (cmd == "spoiler") {  // black on black: iSekur's webchat shows it on a click, /reveal here; other clients mostly do the same
        if (args.empty()) { print(b, LK::ERROR, "Usage: /spoiler text"); return; }
        say(b, "\x03" "01,01" + args + "\x03");
        return;
    }
    if (cmd == "reveal") {  // the newest spoiler in this tab (from nick), as a line only you see, not logged
        for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
            if ((it->kind == LK::MSG || it->kind == LK::ACTION || it->kind == LK::NOTICE) && has_spoiler(it->text) &&
                (argv.empty() || (s && s->lower(it->nick) == s->lower(argv[0])))) {
                Line l{time(nullptr), LK::INFO, "", "Spoiler from " + it->nick + ": " + mirc_strip(it->text)};
                l.nolog = true;
                add(b, l);
                return;
            }
        print(b, LK::ERROR, argv.empty() ? "No spoiler in this tab" : "No spoiler from " + argv[0] + " in this tab");
        return;
    }
    if (cmd == "sv") {  // the CTCP VERSION text: a line for you, -yes says it to the tab
        if (!argv.empty() && argv[0] == "-yes") say(b, "is using " + ctcp_version(), true);
        else info_note(b, ctcp_version());
        return;
    }
    if (cmd == "tabstats") {  // not /stats: that is IRC's, and goes to the server
        int chans = 0, srvs = 0, queries = 0, own = 0, main = 0;
        for (auto& t : bufs) {
            if (t->type == BT::CHANNEL) chans++;
            else if (t->type == BT::STATUS) (t->srv ? srvs : main)++;
            else (t->name[0] == '*' ? own : queries)++;  // *raw, *channels, *about...
        }
        auto count = [](size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); };
        std::string text = "iSekur Stats: " + count(bufs.size(), "tab", "tabs");
        const char* sep = ": ";
        auto part = [&](int n, const char* one, const char* many) { if (n) text += sep + count(n, one, many), sep = ", "; };
        part(chans, "channel", "channels");
        part(srvs, "server", "servers");
        part(queries, "query", "queries");
        part(own, "special", "special");
        part(main, "main", "main");
        text += "; " + count(plugins.size(), "plugin", "plugins");
        if (!argv.empty() && argv[0] == "-yes") say(b, text);
        else info_note(b, text);
        return;
    }
    if (cmd == "autojoin" && !argv.empty() && argv[0] == "snap") {
        // autojoin = the open channel tabs (with their keys), every server or "here"; written now
        bool here = argv.size() > 1 && argv[1] == "here";
        if (here && !s) { print(b, LK::ERROR, "No server in this tab: /autojoin snap (all servers) or run it in a server's tab"); return; }
        Ini part;
        std::string done;
        for (auto& sv : servers) {
            if (here && sv.get() != s) continue;
            std::vector<std::string> aj;
            std::string v;
            for (auto& bp : bufs) {
                if (bp->srv != sv.get() || bp->type != BT::CHANNEL) continue;
                auto k = sv->chan_keys.find(sv->lower(bp->name));
                aj.push_back(bp->name + (k == sv->chan_keys.end() ? "" : " " + k->second));
                v += (v.empty() ? "" : ",") + aj.back();
            }
            std::string sec = "server." + sv->cfg.name;
            sv->cfg.autojoin = aj;
            cfg[sec]["autojoin"] = unsaved[sec]["autojoin"] = v;
            e2e_keep(sv.get(), false);
            part[sec] = unsaved[sec];  // the whole section: a /server one isn't in the file yet
            unsaved.erase(sec);
            done += (done.empty() ? "" : "; ") + sv->cfg.name + ": " + std::to_string(aj.size()) + " channel" + (aj.size() == 1 ? "" : "s");
        }
        if (part.empty()) { print(b, LK::INFO, "No servers"); return; }
        std::string err;
        if (!ini_save(cfg_path, part, err)) {
            for (auto& [sec, kv] : part) unsaved[sec].insert(kv.begin(), kv.end());
            print(b, LK::ERROR, err);
            return;
        }
        did(b, "Autojoin saved (" + done + ")");
        return;
    }
    if (cmd == "autoconnect" && s) {  // /autoconnect [on|off]: connect this server when iSekur starts; written now
        std::string sec = "server." + s->cfg.name;
        if (argv.empty()) { print(b, LK::INFO, s->cfg.name + (s->cfg.autoconnect ? " connects" : " doesn't connect") + " when iSekur starts (/autoconnect on|off)"); return; }
        if (argv[0] != "on" && argv[0] != "off") { print(b, LK::ERROR, "Usage: /autoconnect [on|off]"); return; }
        s->cfg.autoconnect = argv[0] == "on";
        cfg[sec]["autoconnect"] = unsaved[sec]["autoconnect"] = s->cfg.autoconnect ? "true" : "false";
        if (save_section(*this, sec, b)) did(b, s->cfg.name + (s->cfg.autoconnect ? " connects" : " no longer connects") + " when iSekur starts (saved)");
        return;
    }
    if (cmd == "notify") { notify_cmd(b, args); return; }
    if (!need()) return;
    // /reply nick text, /react emoji [nick]: their newest message here (msgid); /redact: your newest
    auto last_from = [&](const std::string& nick, bool mine) -> Line* {
        for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
            if ((it->kind == LK::MSG || it->kind == LK::ACTION || it->kind == LK::NOTICE) && it->self == mine &&
                (nick.empty() || s->lower(it->nick) == s->lower(nick)) && (mine || !nick.empty() || !it->msgid.empty()))
                return &*it;
        return nullptr;
    };
    bool chat = (b->type == BT::CHANNEL || b->type == BT::QUERY) && b->name[0] != '*';
    if (cmd == "reply") {
        if (argv.size() < 2 || !chat) { print(b, LK::ERROR, "Usage: /reply nick text (in a channel or query tab)"); return; }
        Line* t = last_from(argv[0], false);
        if (!t) { print(b, LK::ERROR, "No message from " + argv[0] + " in this tab"); return; }
        std::string text = rest(1), peer = t->whisper;  // peer: a private line, answered privately, never in the channel
        bool tagged = !t->msgid.empty() && s->tag_ok("reply");
        if (peer.empty() && (!tagged || e2e_on(b))) { say(b, t->nick + ": " + text); return; }  // no tags: the old way
        if (!peer.empty() && s->e2e.count(irc_lower(peer))) { print(b, LK::ERROR, "You have an /e2e session with " + peer + ": answer in its query (/query " + peer + ")"); return; }
        std::string to = peer.empty() ? b->name : peer, q = tagged ? "\x1d\x03" "14\xe2\x86\xaa " + t->nick + ": " + reply_snippet(t->text) + "\x0f " : "";
        std::string ctx = !peer.empty() && s->tag_ok("channel-context") ? "+draft/channel-context=" + escape_tag(b->name) : "";
        std::string tags = tagged ? "+draft/reply=" + escape_tag(t->msgid) + (ctx.empty() ? "" : ";" + ctx) : ctx;
        auto parts = chunk(text, 400);
        for (size_t i = 0; i < parts.size(); i++) {
            const std::string& tg = i ? ctx : tags;
            s->send((tg.empty() ? "" : "@" + tg + " ") + "PRIVMSG " + to + " :" + parts[i]);
        }
        if (!s->caps.count("echo-message"))
            for (size_t i = 0; i < parts.size(); i++) {
                Line l{time(nullptr), LK::MSG, s->nick, (peer.empty() ? "" : "\x02[only " + peer + "]\x02 ") + (i ? "" : q) + parts[i], true};
                l.whisper = peer;
                add(b, l);
            }
        s->typing_sent[s->lower(to)] = {now_ms(), false};
        return;
    }
    if (cmd == "react") {
        if (argv.empty() || !chat) { print(b, LK::ERROR, "Usage: /react emoji [nick] (in a channel or query tab)"); return; }
        if (!s->tag_ok("react")) { print(b, LK::ERROR, s->cfg.name + " doesn't pass reactions (no message-tags, or CLIENTTAGDENY)"); return; }
        Line* t = last_from(argv.size() > 1 ? argv[1] : "", false);
        if (!t || t->msgid.empty()) { print(b, LK::ERROR, "No message to react to here" + std::string(argv.size() > 1 ? " from " + argv[1] : "")); return; }
        std::string peer = t->whisper, ctx = !peer.empty() && s->tag_ok("channel-context") ? ";+draft/channel-context=" + escape_tag(b->name) : "";
        s->send("@+draft/react=" + escape_tag(argv[0]) + ";+draft/reply=" + escape_tag(t->msgid) + ctx + " TAGMSG " + (peer.empty() ? b->name : peer));
        if (!s->caps.count("echo-message"))
            add(b, Line{time(nullptr), LK::INFO, s->nick, (peer.empty() ? "" : "\x02[only " + peer + "]\x02 ") + "You reacted " + argv[0] + " to " + t->nick + "'s message " + reply_snippet(t->text), true});
        return;
    }
    if (cmd == "redact") {
        if (!chat) { print(b, LK::ERROR, "/redact works in a channel or query tab"); return; }
        if (!s->caps.count("draft/message-redaction")) { print(b, LK::ERROR, s->cfg.name + " can't delete messages (no draft/message-redaction)"); return; }
        Line* t = last_from("", true);
        while (t && t->msgid.empty()) t = nullptr;
        if (!t) { print(b, LK::ERROR, "No message of yours to delete here (it needs a msgid: echo-message)"); return; }
        s->send("REDACT " + (t->whisper.empty() ? b->name : t->whisper) + " " + t->msgid + (args.empty() ? "" : " :" + args));
        return;
    }
    if (cmd == "ghost") {  // NickServ disconnects who has our nick; keep_nick takes it when it's gone
        if (s->keep.empty()) { print(b, LK::INFO, "Nothing to take back: your nick wasn't in use when you connected, or you chose another since"); return; }
        std::string pw = s->account.empty() ? s->cfg.nickserv_pass : "";  // IDENTIFY's "[account] password": GHOST takes the password
        s->send("PRIVMSG NickServ :GHOST " + s->keep + (pw.empty() ? "" : " " + pw.substr(pw.rfind(' ') + 1)));
        s->ident_at = time(nullptr);
        if (s->ison_at) s->ison_at = time(nullptr) + 3;
        print(b, LK::INFO, "Asked NickServ to disconnect " + s->keep + (b == s->status ? "" : " (its answer is in the server tab)") +
                               (opt_on(s, "keep_nick", true) ? "" : ", then /nick " + s->keep + " (keep_nick is off)"));
        return;
    }
    if (cmd == "auth") {  // log in with SASL now: what a late CAP NEW sasl does by itself
        if (!need()) return;
        if (!sasl_wanted(s)) { print(b, LK::ERROR, s->cfg.name + " has no SASL login: /login sasl (or a certificate)"); return; }
        if (s->caps.count("sasl")) s->sasl_ok = false, sasl_begin(s);
        else if (s->caps_ls.count("sasl")) s->sasl_ok = false, s->send("CAP REQ :sasl");  // its ACK starts the login
        else print(b, LK::ERROR, s->cfg.name + " doesn't offer SASL (yet): iSekur logs in by itself when it does");
        return;
    }
    if (cmd == "setname") {
        if (args.empty()) { print(b, LK::ERROR, "Usage: /setname new real name"); return; }
        if (!s->caps.count("setname")) { print(b, LK::ERROR, s->cfg.name + " can't change your real name while connected (no setname): /set realname and reconnect"); return; }
        s->send("SETNAME :" + args);
        return;
    }
    if (cmd == "avatar") {
        if (!opt_on(s, "avatars", true)) { print(b, LK::ERROR, "Avatars are off here: /set avatars on"); return; }
        if (!s->has_avatars()) { print(b, LK::ERROR, s->cfg.name + " has no avatars"); return; }
        std::string a = argv.empty() ? s->nick : argv[0], low = irc_lower(a);
        if (low == "off") {
            bool had = s->avatars.count(s->lower(s->nick)) || !s->av_sent.empty();
            avatar_keep(s, "off"), avatar_send(s);
            did(b, had ? "Your picture on " + s->cfg.name + " is gone" : "You have no picture on " + s->cfg.name);
        } else if (a.find("://") != std::string::npos) {  // kept once the server takes it (761)
            if (std::string e = bad_value("general", "avatar_url", a); !e.empty()) { print(b, LK::ERROR, "A picture is an https:// address"); return; }
            s->av_sent.clear(), s->av_ask.insert(s->lower(s->nick)), avatar_put(s, a);  // cleared: sent even if it's the same, for the answer
        } else s->av_ask.insert(s->lower(a)), s->send("METADATA " + a + " GET avatar");
        return;
    }
    if (cmd == "register" || cmd == "verify") {  // draft/account-registration
        if (!s->caps.count("draft/account-registration")) {
            print(b, LK::ERROR, s->cfg.name + " has no account registration command: try /msg NickServ REGISTER password email");
            return;
        }
        if (cmd == "verify") {
            if (argv.size() != 2) { print(b, LK::ERROR, "Usage: /verify account code"); return; }
            s->send("VERIFY " + argv[0] + " " + argv[1]);
            return;
        }
        bool need_mail = s->cap_vals["draft/account-registration"].find("email-required") != std::string::npos;
        std::string mail = argv.empty() ? "*" : argv[0];
        if (mail == "*" && need_mail) { print(b, LK::ERROR, s->cfg.name + " needs an email: /register you@example.org"); return; }
        int bid = b->id;
        ask_pass(b, "password for the account " + s->nick, [this, s, bid, mail](const std::string& p) {
            if (std::none_of(servers.begin(), servers.end(), [&](auto& sv) { return sv.get() == s; })) return;  // /server del meanwhile
            s->reg_pass = p;
            s->label_buf = s->typed_in = bid, s->typed_at = time(nullptr);  // typing the password may take a while
            s->send("REGISTER * " + mail + " :" + p);
            s->label_buf = 0;
        }, true, "Register " + s->nick, {"An account for your nick on " + s->cfg.name});
        return;
    }
    if (cmd == "join" || cmd == "j") {
        if (argv.empty()) return;
        std::string ch = s->is_chan(argv[0]) ? argv[0] : "#" + argv[0];
        if (s->twitch()) ch = irc_lower(ch);  // Twitch ignores a JOIN #Name
        s->send("JOIN " + ch + (argv.size() > 1 ? " " + argv[1] : ""));
        for (auto& c1 : split(ch, ',')) s->join_focus.insert(s->lower(c1));
        if (argv.size() > 1) s->chan_keys[s->lower(ch)] = argv[1];
        return;
    }
    if (cmd == "perform") {  // /perform [add <command> | set N <command> | del N | move N M | preset <name>]: run on connect
        std::string sec = "server." + s->cfg.name, net = s->cfg.name, sub = argv.empty() ? "" : argv[0];
        to_lower(sub);
        auto pl = s->cfg.perform;
        int n = argv.size() > 1 ? atoi(argv[1].c_str()) : 0;
        bool has_n = n >= 1 && n <= (int)pl.size();
        auto keep = [&](const std::string& said) {  // written now, like /autojoin
            cfg[sec]["perform"] = unsaved[sec]["perform"] = perform_join(pl);
            s->cfg.perform = pl;
            if (save_section(*this, sec, b)) did(b, said + " (saved)");
        };
        if (sub.empty()) {
            if (pl.empty()) print(b, LK::INFO, "Nothing runs when " + net + " connects: /perform add /msg Bot ident pass, or /perform preset undernet|quakenet|eggdrop|idlerpg");
            else print(b, LK::INFO, "On connect to " + net + (s->cfg.umodes.empty() ? "" : " (user modes " + s->cfg.umodes + ")") + ", before autojoin:");
            for (size_t i = 0; i < pl.size(); i++) print(b, LK::INFO, "  " + std::to_string(i + 1) + ". " + perform_show(pl[i]));
            return;
        }
        std::string c = sub == "add" ? rest(1) : sub == "set" ? rest(2) : "";
        if (!c.empty() && c[0] != '/') c = "/" + c;
        if (c.find("&&") != std::string::npos) { print(b, LK::ERROR, "One command at a time, without && in it (it separates them in /set)"); return; }
        if (sub == "add" && !c.empty()) { pl.push_back(c); keep("Added to " + net + "'s on-connect commands: " + perform_show(c)); return; }
        if (sub == "set" && has_n && !c.empty()) { pl[(size_t)n - 1] = c; keep(net + "'s on-connect command " + argv[1] + ": " + perform_show(c)); return; }
        if (sub == "del" && has_n) { pl.erase(pl.begin() + n - 1); keep("Removed " + net + "'s on-connect command " + argv[1]); return; }
        if (sub == "move" && has_n && argv.size() > 2) {
            int to = std::max(1, std::min((int)pl.size(), atoi(argv[2].c_str())));
            std::string m = pl[(size_t)n - 1];
            pl.erase(pl.begin() + n - 1), pl.insert(pl.begin() + to - 1, m);
            keep(net + "'s on-connect command " + argv[1] + " is now " + std::to_string(to));
            return;
        }
        if (sub == "preset" && argv.size() > 1) {  // asks for what the line needs, adds it; X and Q also set +x
            struct P { const char *name, *title, *tgt, *verb; bool user; };
            static const P presets[] = {
                {"undernet", "Undernet X login", "x@channels.undernet.org", "login", true},
                {"quakenet", "QuakeNet Q login", "Q@CServe.quakenet.org", "AUTH", true},
                {"eggdrop", "Eggdrop ident", "", "ident", false},
                {"idlerpg", "IdleRPG login", "", "LOGIN", true},
            };
            std::string want = argv[1];
            to_lower(want);
            const P* p = nullptr;
            for (auto& x : presets) if (want == x.name) p = &x;
            if (!p) { print(b, LK::ERROR, "No preset " + argv[1] + ": undernet, quakenet, eggdrop or idlerpg"); return; }
            std::vector<std::string> info = {std::string("Sent to ") + (*p->tgt ? p->tgt : "the bot"), "each time " + net + " connects, before autojoin.",
                                             *p->tgt ? "+x hides your host before the joins." : "", "Saved encrypted in the config."};
            if (info[2].empty()) info.erase(info.begin() + 2);
            auto finish = [this, b, net, p](const std::string& bot, const std::string& user, const std::string& pw) {
                if (pw.empty()) return;
                exec(b, "/perform add /msg " + bot + " " + p->verb + (p->user ? " " + user : "") + " " + pw);
                Server* sv = nullptr;
                for (auto& x : servers) if (x->cfg.name == net) sv = x.get();
                if (!sv || !*p->tgt || umode_adds(sv->cfg.umodes, 'x')) return;
                std::string u = sv->cfg.umodes;
                size_t sg = u.find_last_of("+-");
                u += u.empty() ? "+x" : sg != std::string::npos && u[sg] == '-' ? "+x" : "x";
                std::string sc = "server." + net;
                cfg[sc]["umodes"] = unsaved[sc]["umodes"] = sv->cfg.umodes = u;
                if (save_section(*this, sc, b)) did(b, net + "'s user modes on connect: " + u + " (saved)");
            };
            auto ask_pw = [this, b, p, info, finish](const std::string& bot, const std::string& user) {
                ask_pass(b, "password", [finish, bot, user](const std::string& pw) { finish(bot, user, pw); }, true, p->title, info);
            };
            auto ask_user = [this, b, p, info, ask_pw](const std::string& bot) {
                if (!p->user) { ask_pw(bot, ""); return; }
                ask_pass(b, "username", [ask_pw, bot](const std::string& u) { if (!u.empty()) ask_pw(bot, u); }, false, p->title, info);
            };
            if (*p->tgt) ask_user(p->tgt);
            else ask_pass(b, "bot's nick", [ask_user](const std::string& bot) { if (!bot.empty()) ask_user(bot); }, false, p->title, info);
            return;
        }
        print(b, LK::ERROR, "Usage: /perform [add <command> | set N <command> | del N | move N M | preset undernet|quakenet|eggdrop|idlerpg]");
        return;
    }
    if (cmd == "autojoin") {  // /autojoin [add|del] [#chan [key]]: the server's autojoin list
        std::string sec = "server." + s->cfg.name;
        auto& aj = s->cfg.autojoin;
        if (!argv.empty() && argv[0] == "auto") {  // /autojoin auto [on|off]: this server's autojoin_sync; written now
            if (argv.size() > 1) {
                if (argv[1] != "on" && argv[1] != "off") { print(b, LK::ERROR, "Usage: /autojoin auto [on|off]"); return; }
                cfg[sec]["autojoin_sync"] = unsaved[sec]["autojoin_sync"] = argv[1];
                if (!save_section(*this, sec, b)) return;
                autojoin_open(s);
            }
            std::string is = std::string("Autojoin auto is ") + (opt_on(s, "autojoin_sync", false) ? "on" : "off") + " on " + s->cfg.name;
            argv.size() > 1 ? did(b, is + " (saved)") : print(b, LK::INFO, is + " (/autojoin auto on|off)");
            return;
        }
        if (argv.empty()) {
            std::string l;
            for (auto& e : aj) l += (l.empty() ? "" : ", ") + split(e, ' ')[0] + (e.find(' ') != std::string::npos ? " (key)" : "");
            print(b, LK::INFO, aj.empty() ? "No autojoin channels on " + s->cfg.name : "Autojoin on " + s->cfg.name + ": " + l);
            return;
        }
        if (argv[0] != "add" && argv[0] != "del") { print(b, LK::ERROR, "Usage: /autojoin [add|del] [#channel [key]], /autojoin snap [here] or /autojoin auto [on|off]"); return; }
        std::string ch = argv.size() > 1 ? (s->is_chan(argv[1]) ? argv[1] : "#" + argv[1]) : b->name;
        if (!s->is_chan(ch)) { print(b, LK::ERROR, "Not a channel: name one, or run it in the channel's tab"); return; }
        auto it = std::find_if(aj.begin(), aj.end(), [&](const std::string& e) { return s->lower(split(e, ' ')[0]) == s->lower(ch); });
        if (argv[0] == "del") {
            if (it == aj.end()) { print(b, LK::ERROR, ch + " is not in autojoin"); return; }
            aj.erase(it);
        } else {
            std::string key = argv.size() > 2 ? argv[2] : s->chan_keys.count(s->lower(ch)) ? s->chan_keys[s->lower(ch)] : "";
            std::string e = ch + (key.empty() ? "" : " " + key);
            if (it != aj.end()) *it = e;
            else aj.push_back(e);
        }
        std::string v;
        for (auto& e : aj) v += (v.empty() ? "" : ",") + e;
        cfg[sec]["autojoin"] = unsaved[sec]["autojoin"] = v;
        e2e_keep(s, false);
        // written now, like snap: the tab menu's "Remove from autojoin" must hold at the next start without a /save
        if (save_section(*this, sec, b))
            did(b, (argv[0] == "add" ? "Added " + ch + " to" : "Removed " + ch + " from") + " autojoin on " + s->cfg.name + " (saved)");
        return;
    }
    if (cmd == "part") {
        std::string ch = !argv.empty() && s->is_chan(argv[0]) ? argv[0] : b->name;
        std::string msg = !argv.empty() && s->is_chan(argv[0]) ? rest(1) : args;
        if (!s->is_chan(ch)) { print(b, LK::ERROR, "Not a channel"); return; }
        if (Buffer* cb = find(s, ch)) { close(cb, msg); return; }  // like /close and Ctrl+W: the tab goes too
        if (s->twitch()) s->send("PART " + irc_lower(ch));
        else s->send("PART " + ch + " :" + (msg.empty() ? bye(s, "part_message") : msg));
        return;
    }
    if (cmd == "cycle") {  // leave and join again, the tab stays; the key is the one /join or autojoin gave
        std::string ch = !argv.empty() && s->is_chan(argv[0]) ? argv[0] : b->name;
        std::string msg = !argv.empty() && s->is_chan(argv[0]) ? rest(1) : args;
        if (!s->is_chan(ch)) { print(b, LK::ERROR, "Not a channel"); return; }
        auto k = s->chan_keys.find(s->lower(ch));
        if (s->twitch()) s->send("PART " + irc_lower(ch));
        else s->send("PART " + ch + " :" + (msg.empty() ? bye(s, "part_message") : msg));
        s->send("JOIN " + ch + (k == s->chan_keys.end() || k->second.empty() ? "" : " " + k->second));
        return;
    }
    if (cmd == "msg" || cmd == "query" || cmd == "notice") {
        if (argv.empty()) return;
        std::string text = rest(1);
        if (cmd == "query") {
            Buffer* q = open(s, BT::QUERY, argv[0]);
            select(q);
            if (!text.empty()) say(q, text);
            return;
        }
        if (text.empty()) return;
        Buffer* t = find(s, argv[0]);
        if (cmd == "msg" && t) { say(t, text); return; }
        for (auto& part : chunk(text, 400)) {
            s->send((cmd == "msg" ? "PRIVMSG " : "NOTICE ") + argv[0] + " :" + part);
            if (!s->caps.count("echo-message"))
                add(t ? t : b, Line{time(nullptr), cmd == "msg" ? LK::MSG : LK::NOTICE,
                                    s->nick, "-> " + argv[0] + ": " + mask_services(argv[0], part), true});
        }
        return;
    }
    if (cmd == "topic") {
        std::string chan = b->name;  // /topic #chan [text]: that channel, from any tab
        if (!argv.empty() && s->is_chan(argv[0])) chan = argv[0], args = args.size() > chan.size() ? args.substr(chan.size() + 1) : "";
        else if (b->type != BT::CHANNEL) { print(b, LK::ERROR, "Not a channel"); return; }
        if (args == "-delete") s->send("TOPIC " + chan + " :");  // like irssi and WeeChat: "TOPIC #c :" clears it
        else if (args.empty() && s->twitch()) print(b, LK::TOPIC, "No topic is set");  // it has no TOPIC command (421)
        else if (args.empty()) s->send("TOPIC " + chan);  // the server's 332 and 333 (or 331) answer: the topic, who set it and when, as on joining
        else {
            int max = s->isupport.count("TOPICLEN") ? atoi(s->isupport["TOPICLEN"].c_str()) : 0;
            if (max > 0 && args.size() > (size_t)max) print(b, LK::ERROR, "That topic is " + std::to_string(args.size()) + " bytes: " + s->cfg.name + " keeps " + std::to_string(max));
            s->send("TOPIC " + chan + " :" + args);
        }
        return;
    }
    if (chanop(b, cmd, args)) return;
    if (cmd == "bans") {  // /bans [b|e|I|q]: the channel's list in a window
        std::string k = argv.empty() ? "b" : argv[0];
        if (k.size() != 1 || !strchr("beIq", k[0])) { print(b, LK::ERROR, "Usage: /bans [b|e|I|q]  (bans, exceptions, invite exceptions, quiets)"); return; }
        if (!need()) return;
        ban_list(b, k[0], tty && !from_web ? 1 : 0);
        return;
    }
    // one-user mode shortcuts in a channel tab: /op bob alice, /ban spammer, /unban *!*@evil.host
    static const std::map<std::string, std::string> quick = {
        {"op", "+o"}, {"deop", "-o"}, {"voice", "+v"}, {"devoice", "-v"},
        {"halfop", "+h"}, {"dehalfop", "-h"}, {"ban", "+b"}, {"unban", "-b"}};
    auto qm = quick.find(cmd);
    if (qm != quick.end()) {
        if (b->type != BT::CHANNEL) { print(b, LK::ERROR, "/" + cmd + " works in a channel's tab"); return; }
        if (!need()) return;
        std::vector<std::string> who;
        for (auto& w : argv)
            if (!w.empty()) who.push_back(qm->second[1] == 'b' && w.find_first_of("!@*") == std::string::npos ? w + "!*@*" : w);  // a bare nick bans nick!*@*
        if (!who.empty() && qm->second[1] == 'b' && !ban_rank(b)) {
            print(b, LK::ERROR, "You need to be a channel operator or halfop to change the ban list");
            return;
        }
        if (who.empty()) {
            if (cmd == "ban") ban_list(b, 'b', tty && !from_web ? 1 : 0);  // the ban list: a window in the terminal
            else print(b, LK::ERROR, "Usage: /" + cmd + (qm->second[1] == 'b' ? " nick|mask ..." : " nick ..."));
            return;
        }
        size_t per = (size_t)std::max(1, s->max_modes);
        for (size_t i = 0; i < who.size(); i += per) {
            std::string modes(1, qm->second[0]), list;
            for (size_t k = i; k < who.size() && k < i + per; k++) modes += qm->second[1], list += " " + who[k];
            s->send("MODE " + b->name + " " + modes + list);
        }
        return;
    }
    // in a channel's tab, /kick nick, /mode +m and /invite nick mean this channel
    if (s && b->type == BT::CHANNEL) {
        if (cmd == "kick" && !argv.empty() && !s->is_chan(argv[0])) args = b->name + " " + args, argv = split(args, ' ');
        else if (cmd == "mode" && (args.empty() || args[0] == '+' || args[0] == '-')) args = b->name + (args.empty() ? "" : " " + args), argv = split(args, ' ');
        else if (cmd == "invite" && argv.size() == 1) args += " " + b->name, argv = split(args, ' ');
    }
    // your own modes: /umode +x anywhere, /mode +x outside a channel's tab (the server tab's name isn't a target)
    if (s && (cmd == "umode" || (cmd == "mode" && b->type != BT::CHANNEL && (args.empty() || args[0] == '+' || args[0] == '-'))))
        cmd = "mode", args = s->nick + (args.empty() ? "" : " " + args), argv = split(args, ' ');
    if (cmd == "raw" || cmd == "quote") { s->send(args); return; }
    if (cmd == "ctcp") {  // /ctcp nick VERSION|TIME|PING|...
        if (argv.size() < 2) { print(b, LK::ERROR, "Usage: /ctcp target VERSION|TIME|PING [args]"); return; }
        std::string verb = argv[1];
        to_upper(verb);
        std::string arg = rest(2);
        if (verb == "PING" && arg.empty()) arg = std::to_string(now_ms());
        s->send("PRIVMSG " + argv[0] + " :\x01" + verb + (arg.empty() ? "" : " " + arg) + "\x01");
        print(b, LK::INFO, "CTCP " + verb + " sent to " + argv[0]);
        return;
    }
    if (cmd == "list" && !argv.empty() && argv[0] == "sort") { list_sort(b, argv.size() > 1 ? argv[1] : ""); return; }
    if (cmd == "list" && !argv.empty() && argv[0] == "filter") { list_filter(b, rest(1)); return; }
    if (cmd == "oper" && argv.size() == 1) {  // no password typed: ask for it, hidden
        if (!need()) return;
        std::string user = argv[0];
        ask_pass(b, "oper password for " + user, [s, user](const std::string& p) { s->send("OPER " + user + " :" + p); });
        return;
    }
    // anything else goes to the server verbatim: /whois, /mode, /away, /kick...
    to_upper(cmd);
    // a host change with the host left out: nothing sent, the server could take it as an empty host
    size_t words = 0;
    for (auto& w : argv) words += !w.empty();
    if ((cmd == "SETHOST" && !words) || ((cmd == "CHGHOST" || cmd == "CHGIDENT") && words < 2)) {
        print(b, LK::ERROR, cmd == "SETHOST" ? "Usage: /sethost host" : cmd == "CHGHOST" ? "Usage: /chghost nick host" : "Usage: /chgident nick ident");
        return;
    }
    // ...but the free text at the end needs a ':', or the server keeps only its first word
    static const std::map<std::string, int> trail = {
        {"AWAY", 0}, {"WALLOPS", 0}, {"GLOBOPS", 0}, {"LOCOPS", 0}, {"OPERWALL", 0},
        {"KILL", 1}, {"SQUIT", 1}, {"KICK", 2},
        {"KLINE", -1}, {"GLINE", -1}, {"ZLINE", -1}, {"DLINE", -1}, {"SHUN", -1}, {"ELINE", -1}};  // -1: mask [duration]
    auto t = trail.find(cmd);
    if (t != trail.end()) {
        auto dur = [](const std::string& w) {  // 0, 3600, 1d, 1h30m
            return !w.empty() && isdigit((unsigned char)w[0]) && w.find_first_not_of("0123456789smhdwy") == std::string::npos;
        };
        // a duration may come after the mask (Unreal, InspIRCd, sekurircd) or before it (charybdis)
        size_t n = t->second >= 0 ? (size_t)t->second : 1 + ((argv.size() > 2 && dur(argv[1])) || (argv.size() > 1 && dur(argv[0])));
        std::string tail = rest(n);
        if (!tail.empty() && tail[0] != ':')
            args = args.substr(0, args.size() - tail.size()) + ":" + tail;
    }
    if (cmd == "NAMES" && args.empty() && s->is_chan(b->name)) args = b->name;
    s->send(cmd + (args.empty() ? "" : " " + args));
}
