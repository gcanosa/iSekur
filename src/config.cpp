// INI parsing, colors, themes, mIRC formatting, UTF-8 and small helpers.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iconv.h>
#include <sstream>
#include <sys/time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <climits>
#include <cstring>
#include <set>
#include <glob.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include "core.h"

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// where a line's inline comment starts (the space or tab before its ';'), or npos; '#' can't be one: #chan, #rrggbb
static size_t comment_at(const std::string& s, size_t from = 0) { return std::min(s.find(" ;", from), s.find("\t;", from)); }

// a plugin's text may start or end with spaces (a separator: " :: "), or hold a " ;": [plugin.*] keeps such a value in quotes.
// Quotes around one that doesn't need them are its own, as they always were
static bool ini_quotes(const std::string& sec, const std::string& v) {
    return sec.rfind("plugin.", 0) == 0 && !v.empty() && (trim(v) != v || comment_at(v) != std::string::npos || (v.size() > 1 && v[0] == '"' && v.back() == '"'));
}
// s from `from` on is such a value: where its quotes open and close
static bool ini_quoted(const std::string& sec, const std::string& s, size_t from, size_t& a, size_t& z) {
    a = s.find_first_not_of(" \t", from);
    if (a == std::string::npos || s[a] != '"') return false;
    for (z = s.find('"', a + 1); z != std::string::npos; z = s.find('"', z + 1))
        if (trim(s.substr(z + 1)).empty() || comment_at(s, z + 1) == s.find_first_not_of(" \t", z + 1) - 1) return ini_quotes(sec, s.substr(a + 1, z - a - 1));
    return false;
}

Ini ini_parse(const std::string& text) {
    Ini ini;
    std::string sec, line;
    std::istringstream in(text);
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[' && line.back() == ']') {
            sec = trim(line.substr(1, line.size() - 2));
            ini[sec];
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string val = line.substr(eq + 1);
        size_t a, z;
        bool quoted = ini_quoted(sec, val, 0, a, z);
        if (quoted) val = val.substr(a + 1, z - a - 1);
        else if (size_t sc = comment_at(val); sc != std::string::npos) val.erase(sc);
        std::string k = trim(line.substr(0, eq)), v = quoted ? val : trim(val), &cur = ini[sec][k];
        // perform = one command per line, as many lines as you like: "a && b" here (perform_lines splits it)
        if (k == "perform" && !cur.empty()) { if (!v.empty()) cur += " && " + v; }
        else cur = v;
    }
    return ini;
}

// Passwords iSekur has to send back (nickserv_pass, sasl_pass, password) are kept in the file
// as "enc:" + AES-256-GCM with a random key in secret.key next to it (0600); hashes stay as they are.
// ponytail: whoever can read both files can read the passwords: it keeps them out of a glance,
// a backup of the config alone, or a paste. A master password is the upgrade.
// perform too: in the file one command per line, each line with a password (a login, ident, /oper) sealed on its own
bool cfg_secret(const std::string& k) {  // token: a plugin's, hidden on screen but plain in the file (an older iSekur couldn't read it sealed)
    return k == "perform" || (secret_key(k) && k.find("hash") == std::string::npos && k.find("token") == std::string::npos);
}
std::vector<std::string> perform_parts(const std::string& v) {
    std::vector<std::string> out;
    for (size_t at = 0; at <= v.size();) {
        size_t e = std::min(v.find("&&", at), v.size());
        if (std::string p = trim(v.substr(at, e - at)); !p.empty()) out.push_back(p);
        at = e + 2;
    }
    return out;
}
bool cfg_seal(const std::string& k, const std::string& v) { return cfg_secret(k) && (k != "perform" || perform_secret(v)); }

static std::string cfg_key(const std::string& path, bool create) {
    std::string kp = path.substr(0, path.rfind('/') + 1) + "secret.key", k;
    std::ifstream f(kp, std::ios::binary);
    if (f) k.assign(std::istreambuf_iterator<char>(f), {});
    // O_EXCL: a key that is there but not 32 bytes is never replaced, the "enc:" values in the config need that one
    if (k.size() == 32 || !create) return k.size() == 32 ? k : "";
    unsigned char r[32];
    if (RAND_bytes(r, sizeof r) != 1) return "";
    int fd = open(kp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || write(fd, r, sizeof r) != (ssize_t)sizeof r) { if (fd >= 0) close(fd); return ""; }
    close(fd);
    return std::string((char*)r, sizeof r);
}

bool ini_load(const std::string& path, Ini& out) {
    std::ifstream f(path);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ini_parse(ss.str());
    std::string key, err;
    Ini plain;  // typed into the file by hand: encrypted in place right away
    for (auto& [sec, kv] : out)
        for (auto& [k, v] : kv)
            if ((!cfg_secret(k) && sec != "aliases") || v.empty()) continue;  // [aliases]: sealed when one holds a password
            else if (k == "perform") {  // each line: open the sealed ones; rewrite when one is sealed or plain the wrong way
                std::string all;
                bool reshape = false, lost = false;
                for (auto& p : perform_parts(v)) {
                    std::string d = p;
                    if (p.rfind("enc:", 0) == 0) {
                        if (key.empty()) key = cfg_key(path, false);
                        if (!e2e_open(key, p.substr(4), d)) { lost = true; continue; }  // no secret.key: as if unset
                        reshape |= !perform_secret(d) || d.find("&&") != std::string::npos;  // a whole list sealed in one line (the first perform build)
                    } else reshape |= perform_secret(d);
                    all += (all.empty() ? "" : " && ") + d;
                }
                v = all;
                if (reshape && !lost) plain[sec][k] = v;  // never drop a line that didn't open
            }
            else if (v.rfind("enc:", 0) != 0) { if (cfg_seal(k, v) || (sec == "aliases" && perform_secret(v))) plain[sec][k] = v; }
            else {
                if (key.empty()) key = cfg_key(path, false);
                std::string p;
                v = e2e_open(key, v.substr(4), p) ? p : "";  // no secret.key: as if unset
            }
    if (!plain.empty()) ini_save(path, plain, err);
    return true;
}

bool cfg_secret_opens(const std::string& path, const std::string& enc) {
    std::string key = cfg_key(path, false), p;
    return !key.empty() && enc.rfind("enc:", 0) == 0 && e2e_open(key, enc.substr(4), p);
}

bool is_on(const std::string& v) { return v == "on" || v == "true" || v == "yes" || v == "1"; }

// Rewrite `text` with the values in `changes`, keeping comments and order:
// existing keys are replaced in place, new ones go at the end of their section.
// k = v as written: perform's "a && b" as one perform = line per command
static std::string ini_lines(const std::string& sec, const std::string& k, const std::string& v) {
    if (k != "perform") return k + " = " + (ini_quotes(sec, v) ? '"' + v + '"' : v);
    std::string o;
    for (auto& p : perform_parts(v)) o += (o.empty() ? "" : "\n") + k + " = " + p;
    return o.empty() ? k + " = " : o;
}

std::string ini_update(const std::string& text, const Ini& changes) {
    std::string out, sec, line;
    std::set<std::pair<std::string, std::string>> done;
    auto flush_sec = [&](const std::string& sname) {  // keys of sname not yet written
        auto it = changes.find(sname);
        if (it == changes.end()) return;
        // new keys go above the blank and comment lines that end a section: those comments are the next section's
        size_t cut = out.size();
        while (cut > 0) {
            size_t ls = cut < 2 ? 0 : out.rfind('\n', cut - 2);
            ls = ls == std::string::npos || cut < 2 ? 0 : ls + 1;
            std::string t = trim(out.substr(ls, cut - ls));
            if (!t.empty() && t[0] != '#' && t[0] != ';') break;  // a key, or the section's own header
            cut = ls;
        }
        std::string tail = out.substr(cut);
        out.resize(cut);
        for (auto& [k, v] : it->second)
            if (done.insert({sname, k}).second) out += ini_lines(sname, k, v) + "\n";
        out += tail;
    };
    std::set<std::string> seen;
    std::istringstream in(text);
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (!t.empty() && t[0] == '[' && t.back() == ']') {
            flush_sec(sec);
            sec = trim(t.substr(1, t.size() - 2));
            seen.insert(sec);
        } else if (!t.empty() && t[0] != '#' && t[0] != ';' && t.find('=') != std::string::npos) {
            std::string k = trim(t.substr(0, t.find('=')));
            auto it = changes.find(sec);
            if (it != changes.end() && it->second.count(k)) {
                size_t from = line.find('=') + 1, a, z;
                size_t sc = comment_at(line, ini_quoted(sec, line, from, a, z) ? z + 1 : from - 1);  // keep the line's comment, aligned as it was
                std::string kv = ini_lines(sec, k, it->second.at(k)), note = sc == std::string::npos ? "" : line.substr(sc + 1);
                if (!note.empty() && kv.find('\n') == std::string::npos) kv += std::string(sc + 1 > kv.size() ? sc + 1 - kv.size() : 1, ' ') + note;
                if (done.insert({sec, k}).second) out += kv + "\n";
                continue;  // duplicate keys collapse into the first one
            }
        }
        out += line + "\n";
    }
    flush_sec(sec);
    for (auto& [sname, kv] : changes)
        if (!seen.count(sname) && !sname.empty()) {
            out += "\n[" + sname + "]\n";
            flush_sec(sname);
        }
    return out;
}

// `text` without its [sec]: the header and every line up to the next header, but for the comments right above that
// header (after the section's last blank line): they describe the next section
std::string ini_drop(const std::string& text, const std::string& sec) {
    std::istringstream in(text);
    std::string out, line, held;
    bool drop = false;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (!t.empty() && t[0] == '[' && t.back() == ']') {
            if (drop) out += held;
            held.clear();
            if ((drop = trim(t.substr(1, t.size() - 2)) == sec)) continue;
        } else if (drop) {
            if (!t.empty() && (t[0] == '#' || t[0] == ';')) held += line + "\n";
            else held.clear();
            continue;
        }
        out += line + "\n";
    }
    return out;
}

static bool write_file(const std::string& path, const std::string& text, std::string& err);

// text without the lines setting keys (in any section), commented-out ones too ("; key = x"), and the
// comment lines right above a dropped one: what they described is gone
std::string ini_drop_keys(const std::string& text, const std::set<std::string>& keys) {
    std::istringstream in(text);
    std::string out, line, held;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        bool comment = !t.empty() && (t[0] == '#' || t[0] == ';');
        size_t from = comment ? t.find_first_not_of("#;") : 0;  // a line of only #s and ;s says nothing
        std::string body = !comment ? t : from == std::string::npos ? "" : trim(t.substr(from));
        size_t eq = body.find('=');
        std::string key = eq == std::string::npos ? "" : trim(body.substr(0, eq));
        bool is_key = !key.empty() && key.find(' ') == std::string::npos;
        if (is_key && keys.count(key)) { held.clear(); continue; }
        if (comment && !is_key) { held += line + "\n"; continue; }
        out += held + line + "\n", held.clear();
    }
    return out + held;
}

// text without key's lines in [sec] (only there: /alias del port mustn't touch a network's port)
std::string ini_drop_key(const std::string& text, const std::string& sec, const std::string& key) {
    std::istringstream in(text);
    std::string out, line, cur;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (!t.empty() && t[0] == '[' && t.back() == ']') cur = trim(t.substr(1, t.size() - 2));
        else if (cur == sec && !t.empty() && t[0] != '#' && t[0] != ';' && t.find('=') != std::string::npos && trim(t.substr(0, t.find('='))) == key) continue;
        out += line + "\n";
    }
    return out;
}
bool ini_drop_key_file(const std::string& path, const std::string& sec, const std::string& key, std::string& err) {
    std::ifstream f(path);
    if (!f) return true;
    std::stringstream ss;
    ss << f.rdbuf();
    return write_file(path, ini_drop_key(ss.str(), sec, key), err);
}

bool ini_drop_keys_file(const std::string& path, const std::set<std::string>& keys, std::string& err) {
    std::ifstream f(path);
    if (!f) return true;
    std::stringstream ss;
    ss << f.rdbuf();
    return write_file(path, ini_drop_keys(ss.str(), keys), err);
}

// text into path through a temporary file, so a crash never leaves half a config
static bool write_file(const std::string& link, const std::string& text, std::string& err) {
    char real[PATH_MAX];
    std::string path = realpath(link.c_str(), real) ? real : link;  // a config symlinked into a dotfiles repo stays a symlink
    std::string tmp = path + ".tmp";
    mode_t old = umask(077);  // the config holds passwords
    std::ofstream o(tmp, std::ios::trunc);
    umask(old);
    o << text;
    o.close();
    if (!o || rename(tmp.c_str(), path.c_str())) {
        err = std::string("can't write ") + path + ": " + strerror(errno);
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

// text with [from]'s header renamed [to]: its keys and comments stay where they are
std::string ini_rename(const std::string& text, const std::string& from, const std::string& to) {
    std::istringstream in(text);
    std::string out, line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (!t.empty() && t[0] == '[' && t.back() == ']' && trim(t.substr(1, t.size() - 2)) == from) line = "[" + to + "]";
        out += line + "\n";
    }
    return out;
}

bool ini_rename_section(const std::string& path, const std::string& from, const std::string& to, std::string& err) {
    std::ifstream f(path);
    if (!f) return true;  // no file: nothing to rename
    std::stringstream ss;
    ss << f.rdbuf();
    return write_file(path, ini_rename(ss.str(), from, to), err);
}

bool ini_drop_section(const std::string& path, const std::string& sec, std::string& err) {
    std::ifstream f(path);
    if (!f) return true;  // no file: nothing to drop
    std::stringstream ss;
    ss << f.rdbuf();
    return write_file(path, ini_drop(ss.str(), sec), err);
}

bool ini_save(const std::string& path, const Ini& changes, std::string& err) {
    std::ifstream f(path);
    std::stringstream ss;
    if (f) ss << f.rdbuf();
    std::string dir = path.substr(0, path.rfind('/') + 1);
    if (!dir.empty()) mkdir(dir.c_str(), 0700);
    Ini sealed = changes;
    std::string key;
    for (auto& [sec, kv] : sealed)
        for (auto& [k, v] : kv)
            if (k == "perform") {  // one command per line in the file: only the lines with a password are sealed
                std::string o;
                for (auto& p : perform_parts(v)) {
                    if (perform_secret(p) && p.rfind("enc:", 0) != 0) {
                        if (key.empty() && (key = cfg_key(path, true)).empty()) { err = "can't write secret.key next to " + path; return false; }
                        p = "enc:" + e2e_seal(key, p);
                    }
                    o += (o.empty() ? "" : " && ") + p;
                }
                v = o;
            } else if ((cfg_seal(k, v) || (sec == "aliases" && perform_secret(v))) && !v.empty() && v.rfind("enc:", 0) != 0) {
                if (key.empty() && (key = cfg_key(path, true)).empty()) { err = "can't write secret.key next to " + path; return false; }
                v = "enc:" + e2e_seal(key, v);
            }
    return write_file(path, ini_update(ss.str(), sealed), err);
}

std::string ini_get(const Ini& ini, const std::string& sec, const std::string& key,
                    const std::string& def) {
    auto s = ini.find(sec);
    if (s == ini.end()) return def;
    auto k = s->second.find(key);
    return k == s->second.end() || k->second.empty() ? def : k->second;  // "key =" is a placeholder
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : s) {
        if (c == sep) { if (!cur.empty()) v.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) v.push_back(cur);
    return v;
}

long long parse_span(const std::string& w) {
    static const long long mult[] = {1, 60, 3600, 86400, 604800};
    long long t = 0, n = -1;
    for (char c : w) {
        if (isdigit((unsigned char)c)) n = (n < 0 ? 0 : n) * 10 + (c - '0');
        else if (const char* u = c ? strchr("smhdw", c) : nullptr; u && n >= 0) t += n * mult[u - "smhdw"], n = -1;
        else return 0;
        if (n > 100000000 || t > 100000000LL * 604800) return 0;
    }
    return n < 0 ? t : t + n * 60;  // a bare number (or one after the units) is minutes
}

// ponytail: "=epoch" and ",types" can't be part of a mask (no = or , in nicks or hosts), so they need no escaping
std::string ign_mask(const std::string& e, time_t* until, std::string* types) {
    size_t eq = e.rfind('=');
    bool timed = eq != std::string::npos && eq + 1 < e.size() && e.find_first_not_of("0123456789", eq + 1) == std::string::npos;
    if (until) *until = timed ? (time_t)atoll(e.c_str() + eq + 1) : 0;
    std::string m = timed ? e.substr(0, eq) : e;
    size_t c = m.find(',');
    if (types) *types = c == std::string::npos ? "pcntid" : m.substr(c + 1);
    return m.substr(0, c);
}

// mIRC's mask types: 0 *!user@host 1 *!*user@host 2 *!*@host 3 *!*user@*.host 4 *!*@*.host, 5-9 the same with the nick
std::string ign_addr(const std::string& nick, const std::string& uh, int type) {
    size_t at = uh.find('@');
    std::string user = at == std::string::npos ? "*" : uh.substr(0, at), host = uh.substr(at == std::string::npos ? 0 : at + 1);
    if (!user.empty() && user[0] == '~') user.erase(0, 1);
    int t = type % 5;
    if (t >= 3) {  // *.domain: an IP keeps its first three parts, a name loses its first
        bool ip = host.find_first_not_of("0123456789.") == std::string::npos;
        size_t d = ip ? host.rfind('.') : host.find('.');
        if (d != std::string::npos && (ip || host.find('.', d + 1) != std::string::npos))
            host = ip ? host.substr(0, d) + ".*" : "*" + host.substr(d);
    }
    std::string u = t == 0 ? uh.substr(0, at == std::string::npos ? 0 : at) : t == 2 || t == 4 ? "*" : "*" + user;
    return (type >= 5 ? nick : "*") + "!" + u + "@" + host;
}

long long now_ms() {
    timeval tv;
    gettimeofday(&tv, nullptr);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// memoized: macOS localtime_r and strftime re-read the zone file on every call, and each frame formats every visible
// line's time (an idle terminal spent ~4% CPU on it for the cursor blink alone).
// ponytail: forgotten hourly, so a time zone or DST change shows within the hour
std::string fmt_time(time_t t, const std::string& fmt) {
    if (fmt == "off") return "";  // timestamp = off: no time on the lines
    thread_local std::unordered_map<time_t, std::string> memo;
    thread_local std::string memo_fmt;
    thread_local time_t memo_at = 0;
    time_t now = time(nullptr);
    if (fmt != memo_fmt || memo.size() > 4096 || now - memo_at > 3600) memo.clear(), memo_fmt = fmt, memo_at = now;
    if (auto it = memo.find(t); it != memo.end()) return it->second;
    char buf[64];
    tm lt;
    localtime_r(&t, &lt);
    return memo[t] = strftime(buf, sizeof buf, fmt.c_str(), &lt) ? buf : "";
}

// the last one is kept: a tab's lines are mostly of one day, and localtime_r is slow on macOS (see fmt_time)
Day day_of(time_t t) {
    thread_local Day day{0, ""};
    thread_local time_t start = 0;
    if (t >= start && t < day.end) return day;
    tm lt;
    localtime_r(&t, &lt);
    lt.tm_hour = lt.tm_min = lt.tm_sec = 0, lt.tm_isdst = -1;
    start = mktime(&lt);
    char buf[32];
    day.name = strftime(buf, sizeof buf, "%a %d %b", &lt) ? buf : "";
    lt.tm_mday++, lt.tm_isdst = -1;
    day.end = mktime(&lt);
    return day;
}

// ---- colors ----------------------------------------------------------------
RGB xterm256_rgb(int i) {
    static const RGB base[16] = {0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080,
                                 0x008080, 0xc0c0c0, 0x808080, 0xff0000, 0x00ff00, 0xffff00,
                                 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff};
    if (i < 16) return base[i];
    if (i < 232) {
        i -= 16;
        auto v = [](int x) { return x ? 55 + x * 40 : 0; };
        return v(i / 36) << 16 | v(i / 6 % 6) << 8 | v(i % 6);
    }
    int g = 8 + (i - 232) * 10;
    return g << 16 | g << 8 | g;
}

RGB parse_color(const std::string& s) {
    static const std::map<std::string, RGB> names = {
        {"black", 0x000000},   {"red", 0xcd3131},     {"green", 0x0dbc79},
        {"yellow", 0xe5e510},  {"blue", 0x2472c8},    {"magenta", 0xbc3fbc},
        {"cyan", 0x11a8cd},    {"white", 0xe5e5e5},   {"grey", 0x808080},
        {"gray", 0x808080},    {"orange", 0xff8700},  {"pink", 0xff5fd7},
        {"purple", 0x8700ff},  {"brightwhite", 0xffffff}};
    if (s.empty() || s == "default") return -1;
    if (s[0] == '#' && s.size() == 7) return (RGB)strtol(s.c_str() + 1, nullptr, 16);
    if (isdigit((unsigned char)s[0])) return xterm256_rgb(atoi(s.c_str()) & 255);
    auto it = names.find(s);
    return it == names.end() ? -1 : it->second;
}

std::string rgb_hex(RGB c) {
    if (c < 0) return "";
    char b[8];
    snprintf(b, sizeof b, "#%06x", (unsigned)c & 0xffffff);
    return b;
}

// ---- theme -----------------------------------------------------------------
// the INFO badge: the theme's note, else the hilight color as a block (its text color when its background is the page's,
// as in mirc) with black or white text, whichever reads better on it
static double rel_lum(RGB c) {
    auto ch = [](int v) { double x = v / 255.0; return x <= .03928 ? x / 12.92 : std::pow((x + .055) / 1.055, 2.4); };
    return .2126 * ch(c >> 16 & 255) + .7152 * ch(c >> 8 & 255) + .0722 * ch(c & 255);
}
// a theme that names no color for the badge or the text (nocolor): the badge in reverse, not a color of our own
static bool uncolored(const Style& a, const Style& d) { return a.fg < 0 && a.bg < 0 && d.fg < 0 && d.bg < 0; }
Style note_style(const Theme& t) {
    if (t.el.count("note")) return t.get("note");
    Style h = t.get("hilight"), d = t.get("default");
    if (uncolored(h, d)) return {-1, -1, A_REV | A_BOLD};
    RGB bg = h.bg >= 0 && h.bg != d.bg ? h.bg : h.fg >= 0 ? h.fg : 0xc2185b;
    double l = rel_lum(bg);
    return {(1.05 / (l + .05) >= (l + .05) / .05) ? 0xffffff : 0x000000, bg, A_BOLD};
}

Style plugin_style(const Theme& t) {
    if (t.el.count("plugin")) return t.get("plugin");
    Style a = t.get("tab_active"), d = t.get("default");
    if (uncolored(a, d)) return {-1, -1, A_REV | A_BOLD};
    RGB bg = a.bg >= 0 && a.bg != d.bg ? a.bg : a.fg >= 0 ? a.fg : 0x5f87ff;
    double l = rel_lum(bg);
    return {(1.05 / (l + .05) >= (l + .05) / .05) ? 0xffffff : 0x000000, bg, A_BOLD};
}

Style Theme::get(const std::string& k) const {
    auto it = el.find(k);
    if (it != el.end()) return it->second;
    auto d = el.find("default");
    return d == el.end() ? Style{} : d->second;
}

std::string Theme::lay(const std::string& k, const std::string& def) const {
    auto it = layout.find(k);
    return it == layout.end() ? def : it->second;
}

// ---- nick colors -------------------------------------------------------------
RGB nick_rgb(const Theme& t, const std::string& nick) {
    if (t.nicks.empty()) return -1;
    unsigned h = 5381;
    for (char ch : irc_lower(nick)) h = h * 33 + (unsigned char)ch;
    return t.nicks[h % t.nicks.size()];
}

struct Lab { double L, a, b; };
static double lin(int c8) { double c = c8 / 255.0; return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
static double lum(RGB c) { return 0.2126 * lin(c >> 16 & 255) + 0.7152 * lin(c >> 8 & 255) + 0.0722 * lin(c & 255); }
static double ratio(RGB a, RGB b) { double x = lum(a) + 0.05, y = lum(b) + 0.05; return x > y ? x / y : y / x; }

// ---- the tint (isekur.tint) ---------------------------------------------------------
RGB tint_color(RGB c, const Tint& t) {
    if (c < 0) return c;
    auto ch = [&](int sh, double m) { return std::clamp((int)std::lround((c >> sh & 255) * m * (1 - t.now[3])), 0, 255) << sh; };
    return ch(16, t.now[0]) | ch(8, t.now[1]) | ch(0, t.now[2]);
}
RGB tint_fg(RGB fg, RGB bg, const Tint& t) {
    RGB f = tint_color(fg, t);
    if (fg < 0 || bg < 0) return f;
    RGB b = tint_color(bg, t);
    double need = std::min(ratio(fg, bg), 4.5);  // the contrast the theme gave it, up to one that reads
    if (ratio(f, b) >= need) return f;
    RGB to = ratio(0x000000, b) > ratio(0xffffff, b) ? 0x000000 : 0xffffff, out = f;
    for (double k = 0.05; ratio(out, b) < need && k <= 1.0; k += 0.05) {
        auto mix = [&](int sh) { int a = f >> sh & 255, z = to >> sh & 255; return (int)std::lround(a + (z - a) * k) << sh; };
        out = mix(16) | mix(8) | mix(0);
    }
    return out;
}
static Lab to_lab(RGB c) {
    double r = lin(c >> 16 & 255), g = lin(c >> 8 & 255), b = lin(c & 255);
    double X = (0.4124564 * r + 0.3575761 * g + 0.1804375 * b) / 0.95047, Y = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b,
           Z = (0.0193339 * r + 0.1191920 * g + 0.9503041 * b) / 1.08883;
    auto f = [](double v) { return v > 216.0 / 24389 ? std::cbrt(v) : (24389.0 / 27 * v + 16) / 116; };
    return {116 * f(Y) - 16, 500 * (f(X) - f(Y)), 200 * (f(Y) - f(Z))};
}
// the color of a Lab point, -1 when a screen can't show it
static RGB from_lab(double L, double a, double b) {
    double fy = (L + 16) / 116, fx = fy + a / 500, fz = fy - b / 200;
    auto inv = [](double v) { return v * v * v > 216.0 / 24389 ? v * v * v : (116 * v - 16) / (24389.0 / 27); };
    double X = inv(fx) * 0.95047, Y = inv(fy), Z = inv(fz) * 1.08883;
    double ch[3] = {3.2404542 * X - 1.5371385 * Y - 0.4985314 * Z, -0.9692660 * X + 1.8760108 * Y + 0.0415560 * Z,
                    0.0556434 * X - 0.2040259 * Y + 1.0572252 * Z};
    RGB out = 0;
    for (double v : ch) {
        if (v < -0.002 || v > 1.002) return -1;
        v = std::clamp(v, 0.0, 1.0);
        out = out << 8 | (int)std::lround(255 * (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055));
    }
    return out;
}
static double delta_e(const Lab& x, const Lab& y) { return std::sqrt((x.L - y.L) * (x.L - y.L) + (x.a - y.a) * (x.a - y.a) + (x.b - y.b) * (x.b - y.b)); }

// c, moved toward black or white until it reads on bg (4.5:1)
static RGB reads_on(RGB c, RGB bg) {
    if (c < 0 || bg < 0 || ratio(c, bg) >= 4.5) return c;
    RGB to = ratio(0x000000, bg) > ratio(0xffffff, bg) ? 0x000000 : 0xffffff, out = c;
    for (double k = 0.05; ratio(out, bg) < 4.5 && k <= 1.0; k += 0.05) {
        auto mix = [&](int sh) { int p = c >> sh & 255, q = to >> sh & 255; return (int)std::lround(p + (q - p) * k) << sh; };
        out = mix(16) | mix(8) | mix(0);
    }
    return out;
}

double color_distance(RGB a, RGB b) { return delta_e(to_lab(a), to_lab(b)); }

// eventshidemgr's row: the theme's own `fold`, else the first accent (the tab_active color, the new-line marker's, the hilight's)
// that is clearly apart from the chat's text and the event lines (so it can't pass for either) and reads on the chat's
// background (4.5:1, moved toward black or white until it does), in bold. A theme with only grays (mono) has no such
// color: the first accent, in bold
static RGB apart_accent(const Theme& t, std::initializer_list<RGB> cands) {
    Style d = t.get("default"), ev = t.get(t.el.count("event") ? "event" : "info");
    auto reads = [&](RGB c) { return reads_on(c, d.bg); };
    RGB pick = -1;
    for (RGB c : cands) {
        if (c < 0) continue;
        RGB r = reads(c);
        if (pick < 0) pick = r;
        if ((d.fg < 0 || color_distance(r, d.fg) >= 25) && (ev.fg < 0 || color_distance(r, ev.fg) >= 25)) { pick = r; break; }
    }
    return pick;
}
static RGB accent_of(const Style& x, const Style& d) { return x.bg >= 0 && x.bg != d.bg ? x.bg : x.fg; }

Style fold_style(const Theme& t) {
    if (t.el.count("fold")) return t.get("fold");
    Style d = t.get("default"), a = t.get("tab_active"), m = t.get(t.el.count("marker") ? "marker" : "separator"), h = t.get("hilight");
    d.fg = apart_accent(t, {accent_of(a, d), m.fg, accent_of(h, d)}), d.attr = 0;  // the weight is the chat's: the color sets the row apart
    return d;
}

// a link in the chat and the topic at rest (the one under the pointer is underlined besides): the theme's own `link`, else
// the first of the data tab's color (a blue in most themes), the server tab's and the tab_active accent that is apart from
// the chat's text and reads on the background (as fold_style finds its color). A theme with no such color (the grays: mono)
// has nothing to show a link by, so its links are underlined at rest. Only fg and attr are used: the line's background stays
Style link_style(const Theme& t) {
    if (t.el.count("link")) return t.get("link");
    Style d = t.get("default"), a = t.get("tab_active");
    RGB c = apart_accent(t, {t.get("tab_data").fg, t.get("tab_server").fg, accent_of(a, d)});
    d.attr = c < 0 || (d.fg >= 0 && color_distance(c, d.fg) < 10) ? A_UNDER : 0;
    d.fg = c;
    return d;
}

// The *snotices tab at rest: the theme's notice color, else its info, action or a nick's, moved until it
// reads on the tab bar, the first that no other tab has; none is that far apart: the farthest. A theme of grays has no color to give: italic
Style snotices_style(const Theme& t) {
    Style s = t.get("tabbar");
    RGB bg = s.bg >= 0 ? s.bg : t.get("default").bg, pick = -1;
    std::vector<RGB> cands{t.get("notice").fg, t.get("info").fg, t.get("action").fg};
    cands.insert(cands.end(), t.nicks.begin(), t.nicks.end());
    double far = 0;
    for (RGB c : cands) {
        if (c < 0) continue;
        c = reads_on(c, bg);
        double d = 1e9;
        for (const char* k : {"tabbar", "tab_server", "tab_home", "tab_data", "tab_msg", "tab_hilight"})
            if (RGB o = t.get(t.el.count(k) ? k : "tabbar").fg; o >= 0) d = std::min(d, color_distance(c, o));
        if (d > far) far = d, pick = c;
        if (d >= 25) break;
    }
    if (far >= 10) s.fg = pick;
    else s.attr |= A_ITALIC;
    return s;
}

// A tab with activity (data, messages, a mention) has to look different from a quiet one: a theme whose color for it is
// within a few steps of the quiet tab's (dracula's data is the quiet color itself) gets it moved away from the
// background, lighter on a dark theme and darker on a light one, until it is plainly another color. Its hue stays
static void apart_tabs(Theme& t) {
    Style quiet = t.get("tabbar");
    RGB bg = quiet.bg >= 0 ? quiet.bg : t.get("default").bg;
    if (quiet.fg < 0) return;
    bool light = bg >= 0 ? lum(bg) > 0.18 : false;  // the terminal's own background: dark is the usual one
    for (const char* k : {"tab_data", "tab_msg", "tab_hilight"}) {
        auto it = t.el.find(k);
        if (it == t.el.end() || it->second.fg < 0 || color_distance(it->second.fg, quiet.fg) >= 25) continue;
        Lab l = to_lab(it->second.fg);
        RGB pick = it->second.fg;
        for (int i = 0; i < 40 && l.L > 3 && l.L < 97; i++) {
            l.L += light ? -1.5 : 1.5;
            for (double k = 1; k >= 0.5; k -= 0.1)  // out of what a screen shows at that lightness: a little less colorful
                if (RGB c = from_lab(l.L, l.a * k, l.b * k); c >= 0) { pick = c; break; }
            if (color_distance(pick, quiet.fg) >= 25) break;
        }
        it->second.fg = pick;
    }
}

// Your own nick: the theme's nick colors share a handful of hues, so some other nick always has msg_self's color and
// your lines blend in. This picks one that is none of them yet still looks like one of them: as light and as colorful
// as the palette (a little beyond it when the palette is crowded), as readable on the background as its weakest color,
// and of those the hue farthest from every palette color (within 15%), then the one as light and colorful as msg_self. A palette of one color (mirc,
// mono: nicks aren't colored) has nothing to tell it from: -1
RGB distinct_nick(const Theme& t) {
    if (t.nicks.size() < 2) return -1;
    Style d = t.get("default");
    RGB self = t.get("msg_self").fg, bg = d.bg;
    if (bg < 0) bg = d.fg >= 0 && lum(d.fg) < 0.4 ? 0xffffff : 0x000000;  // the terminal's own: the opposite of the text
    std::vector<Lab> pal;
    double lo = 100, hi = 0, cl = 200, ch = 0, weakest = 21;
    for (RGB c : t.nicks) {
        Lab l = to_lab(c);
        pal.push_back(l);
        double k = std::hypot(l.a, l.b);
        lo = std::min(lo, l.L), hi = std::max(hi, l.L), cl = std::min(cl, k), ch = std::max(ch, k);
        weakest = std::min(weakest, ratio(c, bg));
    }
    double need = std::min(4.5, std::max(3.0, weakest));
    Lab base = to_lab(self >= 0 ? self : t.nicks[0]);
    struct Pick { RGB c; double apart, near; };
    std::vector<Pick> all;
    for (double margin : {0.0, 6.0, 12.0, 20.0}) {
        all.clear();
        double a = std::max(15.0, lo - margin), b = std::min(90.0, hi + margin);
        for (int li = 0; li <= 8; li++)
            for (double k : {std::max(cl, 25.0), (std::max(cl, 25.0) + ch) / 2 + margin, ch + margin})
                for (int h = 0; h < 360; h += 3) {
                    double L = a + (b - a) * li / 8, A = k * std::cos(h * M_PI / 180), B = k * std::sin(h * M_PI / 180);
                    RGB c = from_lab(L, A, B);
                    if (c < 0 || ratio(c, bg) < need) continue;
                    Lab x = to_lab(c);
                    double apart = 1e9;
                    for (auto& p : pal) apart = std::min(apart, delta_e(x, p));
                    all.push_back({c, apart, std::hypot(x.L - base.L, std::hypot(x.a, x.b) - std::hypot(base.a, base.b))});  // near: as light and colorful as msg_self, any hue
                }
        double best = 0;
        for (auto& p : all) best = std::max(best, p.apart);
        if (best >= 25) break;  // plainly another color: no need to leave the palette's lightness
    }
    double best = 0;
    for (auto& p : all) best = std::max(best, p.apart);
    Pick* pick = nullptr;
    for (auto& p : all)
        if (p.apart >= best * 0.85 && (!pick || p.near < pick->near)) pick = &p;
    return pick ? pick->c : -1;
}

// "fg bg attr..." e.g. "#ffffff #5f00af bold"
static Style parse_style(const std::string& v) {
    Style st;
    std::istringstream in(v);
    std::string tok;
    int n = 0;
    while (in >> tok) {
        if (tok == "bold") st.attr |= A_BOLD;
        else if (tok == "italic") st.attr |= A_ITALIC;
        else if (tok == "underline") st.attr |= A_UNDER;
        else if (tok == "reverse") st.attr |= A_REV;
        else if (tok == "dim") st.attr |= A_DIM;
        else if (n == 0) st.fg = parse_color(tok), n++;
        else if (n == 1) st.bg = parse_color(tok), n++;
    }
    return st;
}

std::string theme_dir = "themes";  // [general] theme_dir, set by Core

// where themes are looked for, first match wins: theme_dir, then the usual places (shipped ones stay found)
std::vector<std::string> theme_dirs() {
    std::string d = theme_dir;
    if (d.rfind("~/", 0) == 0)
        if (const char* h = getenv("HOME")) d = h + d.substr(1);
    std::vector<std::string> dirs;
    if (!d.empty() && d != "themes") dirs.push_back(d);
    dirs.push_back("themes");
    if (const char* x = getenv("XDG_CONFIG_HOME")) dirs.push_back(std::string(x) + "/isekur/themes");
    if (const char* h = getenv("HOME")) dirs.push_back(std::string(h) + "/.config/isekur/themes");
    // XDG data dir: where PREFIX=~/.local make install puts them
    if (const char* x = getenv("XDG_DATA_HOME")) dirs.push_back(std::string(x) + "/isekur/themes");
    if (const char* h = getenv("HOME")) dirs.push_back(std::string(h) + "/.local/share/isekur/themes");
#ifdef ISEKUR_DATADIR
    dirs.push_back(ISEKUR_DATADIR "/themes");
#endif
    return dirs;
}

// every installed theme by name, sorted (the settings windows cycle through them)
std::vector<std::string> theme_names() {
    std::set<std::string> names;
    for (auto& d : theme_dirs()) {
        glob_t g;
        if (glob((d + "/*.theme").c_str(), 0, nullptr, &g) == 0)
            for (size_t i = 0; i < g.gl_pathc; i++) {
                std::string p = g.gl_pathv[i];
                p = p.substr(p.rfind('/') + 1);
                names.insert(p.substr(0, p.size() - 6));
            }
        globfree(&g);
    }
    return {names.begin(), names.end()};
}

std::string theme_name(const std::string& v) {
    return v.size() > 6 && v.compare(v.size() - 6, 6, ".theme") == 0 ? v.substr(0, v.size() - 6) : v;
}

bool load_theme(const std::string& given, Theme& out, std::string& err) {
    std::string name = theme_name(given);
    for (auto& d : theme_dirs())
        if (std::ifstream f(d + "/" + name + ".theme"); f) {  // not ini_load: a theme holds no secrets and is never rewritten
            std::stringstream ss;
            ss << f.rdbuf();
            out = theme_from(name, ini_parse(ss.str()));
            return true;
        }
    err = "theme '" + name + "' not found";
    return false;
}

std::string clean_text(const std::string& s) {  // a control character would reach the terminal as an escape
    std::string out;
    for (size_t i = 0; i < s.size();)
        if (uint32_t cp = utf8_next(s, i); cp >= 0x20 && (cp < 0x7f || cp > 0x9f)) utf8_put(out, cp);
    return out;
}

// one pass, left to right: a "$" in a value (a topic, say) stays text; a $word nobody gave stays as written
std::string Theme::format(const char* key, const char* def, const std::map<std::string, std::string>& vars) const {
    auto f = formats.find(key);
    std::string in = f == formats.end() ? def : f->second, out;
    for (size_t i = 0; i < in.size();) {
        size_t e = i + 1;
        while (in[i] == '$' && e < in.size() && isalpha((unsigned char)in[e])) e++;
        auto v = in[i] == '$' ? vars.find(in.substr(i + 1, e - i - 1)) : vars.end();
        if (v == vars.end()) out += in[i++];
        else out += v->second, i = e;
    }
    return out;
}

std::vector<std::pair<std::string, bool>> bar_format(const std::string& in, const std::map<std::string, std::string>& vars) {
    struct Group { std::vector<std::pair<std::string, bool>> runs; bool drop = false; };
    std::vector<Group> open(1);
    auto lit = [&](char ch) {
        auto& r = open.back().runs;
        if (r.empty() || r.back().second) r.push_back({"", false});
        r.back().first += ch;
    };
    auto close = [&](bool keep) {
        Group g = std::move(open.back());
        open.pop_back();
        if (keep) open.back().runs.insert(open.back().runs.end(), g.runs.begin(), g.runs.end());
    };
    for (size_t i = 0; i < in.size();) {
        size_t e = i + 1;
        if (in[i] == '\\' && e < in.size() && (in[e] == '{' || in[e] == '}')) { lit(in[e]), i += 2; continue; }  // \{ : a brace to show
        while (in[i] == '$' && e < in.size() && isalpha((unsigned char)in[e])) e++;
        auto v = in[i] == '$' ? vars.find(in.substr(i + 1, e - i - 1)) : vars.end();
        if (v != vars.end()) {
            if (v->second.empty()) open.back().drop = true;
            else open.back().runs.push_back({v->second, true});
            i = e;
        } else if (in[i] == '{') open.push_back({}), i++;
        else if (in[i] == '}' && open.size() > 1) close(!open.back().drop), i++;
        else lit(in[i++]);
    }
    while (open.size() > 1) close(true);  // never closed: what it holds stays
    return open[0].runs;
}

Theme theme_from(const std::string& name, Ini ini) {
    Theme t;
    t.name = name;
    for (auto& [k, v] : ini["colors"]) t.el[k] = parse_style(v);
    std::istringstream pal(ini_get(ini, "nicks", "palette"));
    for (std::string tok; pal >> tok;) t.nicks.push_back(parse_color(tok));
    if (t.nicks.empty()) t.nicks = {0xff5f5f, 0x5fff5f, 0xffff5f, 0x5f87ff, 0xff5fff, 0x5fffff};
    t.layout = ini["layout"];
    for (auto& [k, v] : t.layout) v = clean_text(v);  // drawn as text
    t.formats = ini["formats"];
    for (auto& [k, v] : t.formats) v = clean_text(v);
    t.self_nick = distinct_nick(t);
    apart_tabs(t);
    mirc_colors = t.lay("mirc_colors", "on") != "off";
    return t;
}

// ---- UTF-8 -----------------------------------------------------------------
uint32_t utf8_next(const std::string& s, size_t& i) {
    unsigned char c = (unsigned char)s[i];
    int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
    if (n > 0 && i + n < s.size()) {
        static const uint32_t minv[4] = {0, 0x80, 0x800, 0x10000};  // reject overlongs
        uint32_t cp = c & (0x3f >> n);
        int k = 1;
        for (; k <= n && ((unsigned char)s[i + k] & 0xc0) == 0x80; k++)
            cp = cp << 6 | ((unsigned char)s[i + k] & 0x3f);
        if (k > n && cp >= minv[n] && cp <= 0x10ffff && !(cp >= 0xd800 && cp <= 0xdfff)) {
            i += n + 1;
            return cp;
        }
    }
    i++;
    return c;  // ASCII, or an invalid byte read as Latin-1
}

void utf8_put(std::string& o, uint32_t cp) {
    if (cp < 0x80) o += (char)cp;
    else if (cp < 0x800) o += (char)(0xc0 | cp >> 6), o += (char)(0x80 | (cp & 0x3f));
    else if (cp < 0x10000)
        o += (char)(0xe0 | cp >> 12), o += (char)(0x80 | (cp >> 6 & 0x3f)),
            o += (char)(0x80 | (cp & 0x3f));
    else
        o += (char)(0xf0 | cp >> 18), o += (char)(0x80 | (cp >> 12 & 0x3f)),
            o += (char)(0x80 | (cp >> 6 & 0x3f)), o += (char)(0x80 | (cp & 0x3f));
}

// ---- legacy charsets: [server.x] encoding = iso-8859-9 etc. Inside iSekur it is always UTF-8; only the wire changes
static iconv_t charset_cd(const char* from, const char* to, const char* tag = "") {
    static struct Cds : std::map<std::string, iconv_t> {  // ponytail: each pair opened once, closed at exit
        ~Cds() { for (auto& kv : *this) if (kv.second != (iconv_t)-1) iconv_close(kv.second); }
    } open;
    std::string k = std::string(from) + ">" + to + tag;
    auto it = open.find(k);
    if (it != open.end()) return it->second;
    return open[k] = iconv_open(to, from);
}

bool legacy_charset_ok(const std::string& name) {
    // it has to be ASCII-compatible: UTF-16 and friends would turn every IRC line into wide characters
    const std::string probe = "\r\n :!#Aa";
    iconv_t cd = charset_cd("UTF-8", name.c_str());
    return cd != (iconv_t)-1 && to_legacy(probe, name) == probe;
}

// the network's bytes, decoded to UTF-8: what doesn't decode becomes '?'
std::string from_legacy(const std::string& in, const std::string& cs) {
    iconv_t cd = charset_cd(cs.c_str(), "UTF-8");
    if (cd == (iconv_t)-1) return in;
    iconv(cd, nullptr, nullptr, nullptr, nullptr);  // a stateful charset (ISO-2022-JP): every line starts in its initial state
    std::string out, src = in;
    char* ip = &src[0];
    size_t il = src.size();
    while (il) {
        char buf[512];
        char* op = buf;
        size_t ol = sizeof buf;
        size_t r = iconv(cd, &ip, &il, &op, &ol);
        out.append(buf, (size_t)(op - buf));
        if (r != (size_t)-1 || errno == E2BIG) continue;
        if (errno != EILSEQ && errno != EINVAL) break;  // not something a retry can fix
        out += '?', ip++, il--;
    }
    return out;
}

// whether cs can write ch (one UTF-8 character) as itself: converted alone from the initial state, it decodes back to ch.
// The return code can't say it: FreeBSD writes the euro sign as "EUR" in ISO-8859-9 and calls that a clean conversion
static bool writes_itself(const std::string& ch, const std::string& cs) {
    iconv_t cd = charset_cd("UTF-8", cs.c_str(), " probe");  // its own handle: the line's handle keeps its shift state
    if (cd == (iconv_t)-1) return false;
    iconv(cd, nullptr, nullptr, nullptr, nullptr);
    std::string c = ch;
    char buf[32];
    char* ip = &c[0];
    char* op = buf;
    size_t il = c.size(), ol = sizeof buf;
    if (iconv(cd, &ip, &il, &op, &ol) != 0 || iconv(cd, nullptr, nullptr, &op, &ol) == (size_t)-1) return false;
    return from_legacy(std::string(buf, (size_t)(op - buf)), cs) == ch;
}

// UTF-8 to the network's bytes, a character at a time: one it can't write becomes '?'
std::string to_legacy(const std::string& in, const std::string& cs) {
    iconv_t cd = charset_cd("UTF-8", cs.c_str());
    if (cd == (iconv_t)-1) return in;
    iconv(cd, nullptr, nullptr, nullptr, nullptr);
    std::string out;
    for (size_t i = 0; i < in.size();) {
        size_t j = i;
        utf8_next(in, j);
        std::string ch = in.substr(i, j - i);
        char buf[16];
        char* ip = &ch[0];
        char* op = buf;
        size_t il = ch.size(), ol = sizeof buf;
        bool ascii = ch.size() == 1 && (unsigned char)ch[0] < 0x80;  // legacy_charset_ok: the charset writes ASCII as is
        if (!ascii && !writes_itself(ch, cs)) out += '?';  // checked first: a converted and dropped character could move the shift state
        else if (iconv(cd, &ip, &il, &op, &ol) != 0) out += '?';
        else out.append(buf, (size_t)(op - buf));
        i = j;
    }
    char end[16];  // a stateful charset goes back to its initial state, or the next line's ASCII is read as Kanji
    char* op = end;
    size_t ol = sizeof end;
    if (iconv(cd, nullptr, nullptr, &op, &ol) != (size_t)-1) out.append(end, (size_t)(op - end));
    return out;
}

// ---- mIRC formatting -------------------------------------------------------
bool mirc_colors = true;
static const RGB mirc_pal[99] = {
    0xffffff, 0x000000, 0x00007f, 0x009300, 0xff0000, 0x7f0000, 0x9c009c, 0xfc7f00, 0xffff00,
    0x00fc00, 0x009393, 0x00ffff, 0x0000fc, 0xff00ff, 0x7f7f7f, 0xd2d2d2, 0x470000, 0x472100,
    0x474700, 0x324700, 0x004700, 0x00472c, 0x004747, 0x002747, 0x000047, 0x2e0047, 0x470047,
    0x47002a, 0x740000, 0x743a00, 0x747400, 0x517400, 0x007400, 0x007449, 0x007474, 0x004074,
    0x000074, 0x4b0074, 0x740074, 0x740045, 0xb50000, 0xb56300, 0xb5b500, 0x7db500, 0x00b500,
    0x00b571, 0x00b5b5, 0x0063b5, 0x0000b5, 0x7500b5, 0xb500b5, 0xb5006b, 0xff0000, 0xff8c00,
    0xffff00, 0xb2ff00, 0x00ff00, 0x00ffa0, 0x00ffff, 0x008cff, 0x0000ff, 0xa500ff, 0xff00ff,
    0xff0098, 0xff5959, 0xffb459, 0xffff71, 0xcfff60, 0x6fff6f, 0x65ffc9, 0x6dffff, 0x59b4ff,
    0x5959ff, 0xc459ff, 0xff66ff, 0xff59bc, 0xff9c9c, 0xffd39c, 0xffff9c, 0xe2ff9c, 0x9cff9c,
    0x9cffdb, 0x9cffff, 0x9cd3ff, 0x9c9cff, 0xdc9cff, 0xff9cff, 0xff94d3, 0x000000, 0x131313,
    0x282828, 0x363636, 0x4d4d4d, 0x656565, 0x818181, 0x9f9f9f, 0xbcbcbc, 0xe2e2e2, 0xffffff};

void mirc_walk(const std::string& s, Style base,
               const std::function<void(uint32_t, const Style&)>& f) {
    Style st = base;
    size_t i = 0;
    auto num = [&](int& out) {  // up to 2 digits
        if (i < s.size() && isdigit((unsigned char)s[i])) {
            out = s[i++] - '0';
            if (i < s.size() && isdigit((unsigned char)s[i])) out = out * 10 + s[i++] - '0';
            return true;
        }
        return false;
    };
    auto hex = [&](RGB& out) {
        if (i + 6 > s.size()) return false;
        for (int k = 0; k < 6; k++)
            if (!isxdigit((unsigned char)s[i + k])) return false;
        out = (RGB)strtol(s.substr(i, 6).c_str(), nullptr, 16);
        i += 6;
        return true;
    };
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case 0x02: st.attr ^= A_BOLD; i++; continue;
        case 0x1d: st.attr ^= A_ITALIC; i++; continue;
        case 0x1f: st.attr ^= A_UNDER; i++; continue;
        case 0x16: st.attr ^= A_REV; i++; continue;
        case 0x1e: case 0x11: i++; continue;  // strikethrough, monospace: ignored
        case 0x0f: st = base; i++; continue;
        case 0x03: {
            i++;
            int fg, bg;
            if (!num(fg)) { st.fg = base.fg, st.bg = base.bg; continue; }
            if (fg < 99) st.fg = mirc_pal[fg];
            else st.fg = base.fg;
            if (i + 1 < s.size() && s[i] == ',' && isdigit((unsigned char)s[i + 1])) {
                i++;
                num(bg);
                st.bg = bg < 99 ? mirc_pal[bg] : base.bg;
            }
            if (!mirc_colors) st.fg = base.fg, st.bg = base.bg;
            continue;
        }
        case 0x04: {
            i++;
            RGB fg, bg;
            if (!hex(fg)) { st.fg = base.fg, st.bg = base.bg; continue; }
            st.fg = fg;
            if (i < s.size() && s[i] == ',') {
                i++;
                if (hex(bg)) st.bg = bg;
            }
            if (!mirc_colors) st.fg = base.fg, st.bg = base.bg;
            continue;
        }
        }
        uint32_t cp = utf8_next(s, i);
        if (cp < 0x20) continue;
        f(cp, st);
    }
}

// s up to its n-th visible character, color and bold codes kept (/about's typing)
std::string mirc_prefix(const std::string& s, size_t n) {
    size_t i = 0, seen = 0;
    auto digits = [&] { size_t k = 0; while (k < 2 && i < s.size() && isdigit((unsigned char)s[i])) i++, k++; return k > 0; };
    auto hex6 = [&] {
        for (int k = 0; k < 6; k++)
            if (i + k >= s.size() || !isxdigit((unsigned char)s[i + k])) return false;
        return i += 6, true;
    };
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x03) {
            i++;
            if (digits() && i + 1 < s.size() && s[i] == ',' && isdigit((unsigned char)s[i + 1])) i++, digits();
            continue;
        }
        if (c == 0x04) {
            i++;
            if (hex6() && i < s.size() && s[i] == ',') i++, hex6();
            continue;
        }
        if (c < 0x20) { i++; continue; }
        if (seen == n) break;
        utf8_next(s, i), seen++;
    }
    return s.substr(0, i);
}

std::string mirc_strip(const std::string& s) {
    std::string out;
    mirc_walk(s, {}, [&](uint32_t cp, const Style&) { utf8_put(out, cp); });
    return out;
}

// ---- base64 ----------------------------------------------------------------
std::string b64(const std::string& s) {
    std::string o(4 * ((s.size() + 2) / 3) + 1, '\0');
    int n = EVP_EncodeBlock((unsigned char*)&o[0], (const unsigned char*)s.data(), (int)s.size());
    o.resize((size_t)n);
    return o;
}

std::string unb64(const std::string& s) {
    if (s.empty() || s.size() % 4) return "";
    std::string o(s.size() / 4 * 3, '\0');
    int n = EVP_DecodeBlock((unsigned char*)&o[0], (const unsigned char*)s.data(), (int)s.size());
    if (n < 0) return "";
    size_t pad = s.size() - s.find_last_not_of('=') - 1;
    o.resize((size_t)n - std::min(pad, (size_t)2));
    return o;
}
