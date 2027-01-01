// Core state shared by every frontend: servers, buffers, theme, commands.
#pragma once
#include <cctype>
#define ISEKUR_VERSION "0.6.4"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <variant>
#include <vector>
#include <poll.h>
#include <sys/types.h>
#include "net.h"

// ---- INI (config + themes) -------------------------------------------------
using Ini = std::map<std::string, std::map<std::string, std::string>>;
bool secret_key(const std::string& k);  // passwords, hashes and tokens: never shown
bool cfg_secret(const std::string& k);  // passwords sent back as typed: "enc:" in the file (config.cpp)
bool cfg_seal(const std::string& k, const std::string& v);
std::vector<std::string> perform_parts(const std::string& v);  // "a && b" -> a, b as they are (perform_lines also adds the /)  // ...this value of it: perform only when a line has a password
// "IDENTIFY pass" (and REGISTER, GHOST...) to NickServ/ChanServ as it is shown and logged: "IDENTIFY ********"
std::string mask_services(const std::string& tgt, const std::string& text);
// where that password starts, or npos; *end: where it ends (npos: the end of the text)
size_t services_secret(const std::string& tgt, const std::string& text, size_t* end = nullptr);
size_t input_secret(const std::string& buf, const std::string& line, size_t* end = nullptr);  // the same in a typed line ("/msg NickServ ...")
std::string trim(const std::string& s);  // without the spaces, tabs and line ends at both ends
Ini ini_parse(const std::string& text);
bool ini_load(const std::string& path, Ini& out);
std::string ini_update(const std::string& text, const Ini& changes);
bool ini_save(const std::string& path, const Ini& changes, std::string& err);
std::string ini_drop(const std::string& text, const std::string& sec);  // text without [sec]
bool ini_drop_section(const std::string& path, const std::string& sec, std::string& err);
std::string ini_rename(const std::string& text, const std::string& from, const std::string& to);  // [from] is [to] now
bool ini_rename_section(const std::string& path, const std::string& from, const std::string& to, std::string& err);
std::string ini_get(const Ini& ini, const std::string& sec, const std::string& key,
                    const std::string& def = "");
std::string ini_drop_keys(const std::string& text, const std::set<std::string>& keys);  // those keys gone, in every section
bool ini_drop_keys_file(const std::string& path, const std::set<std::string>& keys, std::string& err);
std::string ini_drop_key(const std::string& text, const std::string& sec, const std::string& key);  // one key, one section
bool ini_drop_key_file(const std::string& path, const std::string& sec, const std::string& key, std::string& err);

// ---- colors / theme --------------------------------------------------------
using RGB = int32_t;  // 0xRRGGBB, -1 = terminal default
enum { A_BOLD = 1, A_ITALIC = 2, A_UNDER = 4, A_REV = 8, A_DIM = 16 };
struct Style { RGB fg = -1, bg = -1; int attr = 0; };

RGB parse_color(const std::string& s);  // "#rrggbb", "0-255", name, "default"
RGB xterm256_rgb(int idx);
std::string rgb_hex(RGB c);             // "#rrggbb" or "" for default

struct Theme {
    std::string name;
    std::map<std::string, Style> el;
    std::vector<RGB> nicks;
    RGB self_nick = -1;  // your own nick's color: like the nick colors, but none of them (own_nick_color); -1: no palette to tell it from
    std::map<std::string, std::string> layout;
    std::map<std::string, std::string> formats;  // [formats]: this theme's own wording of some lines (bitchx)
    // the theme's wording of key, else def, with its $words filled in
    std::string format(const char* key, const char* def, const std::map<std::string, std::string>& vars) const;
    Style get(const std::string& k) const;
    std::string lay(const std::string& k, const std::string& def) const;
};
// [formats] status and prompt: $words filled in, a {...} left out when a $word in it is empty. Runs of (text, is a value)
std::vector<std::pair<std::string, bool>> bar_format(const std::string& in, const std::map<std::string, std::string>& vars);
RGB nick_rgb(const Theme& t, const std::string& nick);  // a nick's color: its hash picks one of the theme's (-1: the theme has none)
double color_distance(RGB a, RGB b);  // how far apart two colors look (CIE76 ΔE: 25 is plainly another color)
// a plugin's color tint (API 15, isekur.tint: the twilight plugin): every color the terminal and the webchat draw is multiplied by r, g, b and
// darkened by dim. It never jumps: a change, and the plugin going, glide over `secs` (the screen may be the only light in a dark room)
struct Tint {
    std::string by;                 // the plugin holding it, "" = none (a fade-out may still be running)
    bool term = true, web = true;   // which screens it covers
    bool media = true;              // the webchat's pictures and videos (a plugin's previews) too
    double to[4] = {1, 1, 1, 0}, from[4] = {1, 1, 1, 0}, now[4] = {1, 1, 1, 0};  // r, g, b, dim: where it is going, where the fade started, what is shown
    long long t0 = 0;               // when the fade started (ms)
    double secs = 0, out = 0;       // the fade's length; how long the plugin going takes
    unsigned ver = 0;               // changes with what is shown
    bool on() const { return now[0] < 0.999 || now[1] < 0.999 || now[2] < 0.999 || now[3] > 0.001; }
};
RGB tint_color(RGB c, const Tint& t);            // c under the tint (-1: the terminal's own, stays)
RGB tint_fg(RGB fg, RGB bg, const Tint& t);      // fg under the tint, moved toward black or white if the tint took its contrast against bg below what the theme gave it (4.5:1 at most)
RGB distinct_nick(const Theme& t);  // the color for your own nick: the palette's lightness and chroma, a hue none of them has, near msg_self
extern std::string theme_dir;  // [general] theme_dir: searched first for <name>.theme
bool load_theme(const std::string& name, Theme& out, std::string& err);
Theme theme_from(const std::string& name, Ini ini);  // a theme file's parsed text as a Theme
std::string clean_text(const std::string& s);        // downloaded text without control characters (C0, DEL, C1): safe to draw
constexpr size_t THEME_MAX = 16 * 1024;
bool theme_shipped(const std::string& name);         // came with iSekur: can't be installed over or uninstalled
bool theme_name_ok(const std::string& name);         // a catalog theme's name: [a-z0-9][a-z0-9-]{1,39}
std::string theme_check(const std::string& text);    // "": a valid theme (isekur-themes/check.py's rules), else why not
std::string theme_user_dir();                        // where catalog themes are installed: theme_dir if set, else ~/.config/isekur/themes
// the community theme catalog (themes.cpp), asked for when a theme picker first opens
struct ThemeCatalog {
    enum { NONE, LOADING, HAVE, OFFLINE } state = NONE;
    std::string base;                          // where the index came from
    time_t at = 0;                             // when it came
    std::map<std::string, std::map<std::string, std::string>> index;  // name -> its entry: sha256, author, description, github, contact, added
    std::map<std::string, std::string> files;  // fetched theme files that passed the checks
    std::set<std::string> newer;               // right checksum, yet our check fails: made for a newer iSekur (the catalog's CI checked it)
    std::vector<std::shared_ptr<struct ThemeJob>> jobs;
    std::string want;                          // a theme to preview once its file is here
    struct { std::string name; int buf = 0; bool web = false; } want_install;
    struct { bool on = false; std::string name; int buf = 0; bool web = false; } want_update;  // /theme update [name]: waits for the index
    std::set<std::string> updating;            // the updates whose file is on its way
    bool note = false;                         // the daily check asked for the index: theme_updates_note() once it's here
};
Style note_style(const Theme& t);  // the INFO badge on iSekur's own notices: [colors] note, else made from hilight
Style plugin_style(const Theme& t);  // a plugin's badge: [colors] plugin, else made from tab_active
Style link_style(const Theme& t);   // a link in the chat and topic at rest: [colors] link, else an accent apart from the text that reads on the background (underlined too when there is none: mono)
struct Snote; struct Buffer;
Style snote_style(const Theme& t, const Snote& n);  // the color of its label
std::string snote_host(const Buffer* b, const std::string& nick);
bool snote_nick(const Buffer* b, const std::string& w);  // w is a nick one of the tab's notices is about
Style snotices_style(const Theme& t);  // *snotices, *channels and *raw in the tab list: one of the theme's own colors that no other tab has
Style fold_style(const Theme& t);   // eventshidemgr's row: [colors] fold, else an accent apart from the chat and event lines that reads on the background
std::vector<std::string> theme_names();  // installed themes, sorted
std::string theme_name(const std::string& v);  // "dracula.theme" -> "dracula": theme = takes either
std::vector<std::string> theme_dirs();   // where themes are looked for, in order
extern bool mirc_colors;  // the theme's [layout] mirc_colors (off: mono, colour codes in text show as plain text)

// mIRC formatting: walk text, emitting codepoints with their style.
void mirc_walk(const std::string& s, Style base,
               const std::function<void(uint32_t, const Style&)>& f);
std::string mirc_strip(const std::string& s);
std::string mirc_prefix(const std::string& s, size_t n);  // up to the n-th visible character, codes kept
uint32_t utf8_next(const std::string& s, size_t& i);  // invalid bytes -> Latin-1
void utf8_put(std::string& out, uint32_t cp);
bool legacy_charset_ok(const std::string& name);  // an iconv name iSekur can convert (ASCII-compatible)
std::string from_legacy(const std::string& in, const std::string& cs);  // the network's bytes to UTF-8
std::string to_legacy(const std::string& in, const std::string& cs);    // UTF-8 to the network's bytes

// What iSekur was doing, for isekur.crash (main.cpp): the last 32 things that happened (a command's name, a webchat
// message's type, a tab closed, a lock...: never arguments or text), the main loop's stage, and what the last frame
// drew. Fixed buffers a signal handler can write out; main thread only
void crumb(const char* what, const char* arg = "");
void crumb_stage(const char* literal);   // the main loop's stage: a string literal
void crumb_state(const char* s);         // the last frame's state
void crumbs_write(int fd);               // async-signal-safe

// ---- IRC message -----------------------------------------------------------
struct Msg {
    std::map<std::string, std::string> tags;
    std::string prefix, nick, cmd;
    std::vector<std::string> params;
    const std::string& p(size_t i) const;  // "" if missing
    const std::string& last() const { return p(params.empty() ? 0 : params.size() - 1); }  // the trailing parameter, "" if none
};
bool irc_parse(const std::string& line, Msg& m);
inline std::string& to_lower(std::string& s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }  // ASCII, in place
inline std::string& to_upper(std::string& s) { for (auto& ch : s) ch = (char)toupper((unsigned char)ch); return s; }
std::string irc_lower(const std::string& s, int casemap = 0);  // 0 rfc1459, 1 ascii, 2 strict-rfc1459 (005 CASEMAPPING)
std::string escape_tag(const std::string& v);  // an IRCv3 tag value as it goes on the wire
std::string reply_snippet(const std::string& text);  // “the first 40 characters…” of a line, for replies and reactions
time_t parse_server_time(const std::string& iso);
std::string iso_utc(time_t t, const char* frac);  // "2024-01-02T03:04:05" + frac (".000Z")

// ---- buffers ---------------------------------------------------------------
enum class LK { MSG, ACTION, NOTICE, JOIN, PART, QUIT, NICK, MODE, TOPIC, INFO, ERROR, HOST };  // HOST (last, the numbers are kept in files): someone's host (CHGHOST) or real name (SETNAME) changed
struct Line {
    time_t ts;
    LK kind;
    std::string nick, text;
    bool self = false, hilight = false;
    bool nolog = false;  // /grep results: shown, never written to the log
    long long typed_at = 0;  // /typing: when it started typing itself out (ms), 0 = shown at once
    RGB color = -1;          // the nick's own color (Twitch "color" tag), -1 = theme's
    std::string msgid = {};  // IRCv3 msgid tag: what /reply, /react and REDACT point at
    // a badge before the text, in its own theme colors: "INFO" on iSekur's notices (kind 'i'), a plugin's name on what it
    // prints and "plugin" on /plugin's messages (kind 'p'); "" = none
    std::string badge = {};
    char badge_kind = 0;        // without a badge: 'n' /names' grid, 'm' a server's MOTD or rules, 'f' a fold, 'w' a whois (one line of several rows, see whois_text), 'h' /help (the same, see help.cpp), 't' 'l' the /list table's header and rows, 's' a server's notice to its opers (snote_parse)
    unsigned long long id = 0;  // messages: what a plugin's isekur.embed points at (e.id of its message event); 0 = none
    std::string embeds = {};    // isekur.embed's JSON objects, comma separated: the webchat's previews under the line
    bool to_me = false;         // a nick's notice to you: counts as a message, in whatever tab it landed
    std::string whisper = {};   // a private message shown in a channel's tab (+draft/channel-context): the other side's nick
    std::string said = {};      // what was said, when a plugin's show event changed text (lolcat); "" = text is it
    bool e2e = false;           // /e2e: sent or opened with a key; the screens draw the 🔒, nobody can type it in
    long long fx_at = 0;        // e2e_effect: when it started (de)crypting itself on screen (ms), 0 = shown at once
    bool idle = false;          // a join, part, quit or nick change of someone who hadn't spoken lately: /quiet smart hides it
};
// a line of *snotices (badge_kind 's') told apart, see snotice.cpp
struct Snote {
    std::string label, nick, host;  // CONNECT, OPER...; who it is about (none: ""), and where they are from
    char cls = 0;                   // its color: c connect, q exit, k bans, kills and refusals, o opers, l links, s spam, v the rest
    bool alert = false;             // to act on: a highlight
    std::vector<std::pair<char, std::string>> parts;  // the text: 'n' the nick, 'd' dim (hosts, addresses), 'r' a reason, 't' plain
};
Snote snote_parse(const Line& l);
constexpr size_t WHOIS_LABEL = 11;  // a whois row's label column (whois_text)
std::string whois_text(const std::map<std::string, std::string>& w);
const char* whois_key(const std::string& block);  // "whowas" for a whowas' block (it says when), else "whois": the [formats] key that words it
// a theme's [formats] whois or whowas: that block in the theme's own rows, colored with mIRC codes. "\v" in one: where the rows it wraps onto start
std::vector<std::string> whois_own(const std::string& format, const std::string& block);
// e2e_effect: a line (de)crypts in E2E_FX_MS. Incoming: noise settles into the text, left to right with a little scatter;
// your own: a band of noise sweeps over it. Text char i of n at now: the glyph to draw instead, or 0 to draw it as is.
// The webchat's cryptFx does the same
constexpr long long E2E_FX_MS = 450;
inline uint32_t e2e_glyph(const Line& l, size_t i, size_t n, long long now) {
    double p = (double)(now - l.fx_at) / E2E_FX_MS;
    if (p >= 1 || n == 0) return 0;
    uint32_t h = (uint32_t)(i * 2654435761u) ^ (uint32_t)l.fx_at;
    h ^= h >> 13, h *= 0x5bd1e995u, h ^= h >> 15;
    if (l.self) {
        double w = std::max(3.0, n / 4.0), pos = p * (n + w) - w;
        if (i < pos || i >= pos + w) return 0;
    } else if (p >= (i + (h % 100) / 25.0) / (n + 4.0)) return 0;
    static const char CH[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    return (uint32_t)CH[(h + (uint32_t)(now / 45) * 40503u) % 64];  // a new glyph ~22 times a second
}
// /typing: how many of a line's len visible characters show at now; ~30 a second, never over 2s a line
inline size_t typed_chars(const Line& l, size_t len, long long now) {
    long long per = len ? std::min<long long>(33, 2000 / (long long)len) : 33;
    return now <= l.typed_at ? 0 : (size_t)((now - l.typed_at) / std::max<long long>(per, 1));
}
// how long the "Topic: " or "Topic of #chan: " before a channel's topic is, 0 on other lines: the screens draw it bold and the topic in the
// chat's color, apart from the lines around it (the webchat's TOPIC_RE). A theme's own wording (bitchx: "Topic (#chan): ") is all in the event's
inline size_t topic_label(const Line& l) {
    if (l.kind != LK::TOPIC || (l.text.rfind("Topic: ", 0) && l.text.rfind("Topic of ", 0))) return 0;
    size_t at = l.text.find(": ");  // a channel's name has no spaces
    return at == std::string::npos ? 0 : at + 2;
}
// which kind of event a line is, for eventshidemgr's folded rows: 0 joined, 1 left (part or quit), 2 renamed, 3 host or real name changed, 4 mode set,
// 5 kicked, 6 topic changed; -1: not one (yours, a message, a topic shown on joining, Twitch's moderation notices). The webchat's foldKind says the same
inline int fold_kind(const Line& l) {
    if (l.self) return -1;
    switch (l.kind) {
        case LK::JOIN: return 0;
        case LK::QUIT: return 1;
        case LK::PART: return l.text.find(" was kicked by ") != std::string::npos ? 5 : 1;
        case LK::NICK: return 2;
        case LK::HOST: return 3;
        case LK::MODE: return l.text.rfind("mode/", 0) == 0 ? 4 : -1;
        case LK::TOPIC: return !topic_label(l) && (l.text.find(" changed the topic to: ") != std::string::npos || l.text.find(" removed the topic") != std::string::npos) ? 6 : -1;
        default: return -1;
    }
}
// what /quiet hides: other people coming, going and renaming, their host and real name changes and the channel's mode changes. A kick and a topic change
// are folded by the plugin when it is asked to, but they aren't noise: /quiet leaves them (the webchat's lineEl says the same)
inline bool noise(const Line& l) { int k = fold_kind(l); return k >= 0 && k <= 4; }

// /logs: one log file; day YYYY-MM-DD (the current <name>.log: the day it was last written)
struct LogFile { std::string net, name, day, path; long long size = 0; bool current = false; };
struct LogQuery { std::vector<std::string> words; std::string nick; bool events = true; };  // events: joins, parts, quits, nicks
struct LogHit { size_t file, line; Line l; };
enum class BT { STATUS, CHANNEL, QUERY };
struct Server;
void sasl_begin(Server* s);  // irc.cpp: AUTHENTICATE <mech>
std::string sasl_mech(Server* s);  // irc.cpp: the mechanism to log in with
bool sasl_wanted(Server* s);  // a SASL login (account or certificate) is set and auto_identify is on

struct Core;
// host: user@host, "" = unknown; account: logged in as (account-notify, account-tag, WHOX), "" = no or unknown;
// realname: WHOX, SETNAME; bot: the 005 BOT mode (WHOX flags, the bot tag)
struct NickEntry { std::string nick, prefix; bool away = false; std::string host, account, realname; bool bot = false; };
struct Buffer {
    int id;
    BT type;
    std::string name;
    Server* srv;
    std::deque<Line> lines;
    std::vector<std::string> sent;           // the lines typed here, in the terminal or a browser, for Up: memory only (Core::keep_sent)
    long long added = 0;                     // lines ever put in: lines[i] is line number added - lines.size() + i (the webchat asks for older ones by it)
    std::string topic, modes;
    std::map<std::string, NickEntry> nicks;  // key: irc_lower(nick)
    int activity = 0;                        // 0 none, 1 data, 2 msg, 3 hilight
    time_t sync_until = 0;                   // the connect's (server tab) or a join's own lines until then aren't activity
    int unread = 0;                          // lines below the "new" marker
    int scroll = 0;                          // rows scrolled back (tui)
    int scroll_new = 0;                      // lines added while scrolled back: the tui adds their rows to scroll
    bool joined = false;
    bool names_got = false;  // no_implicit_names: this join's member list was asked for or came (tick)
    long long join_line = -1, replay_from = 0;  // line numbers (see added): "You have joined", and where the replay after it starts
    bool quiet = false;                      // /quiet: hide joins, parts, quits, nick changes
    bool smart = false;                      // /quiet smart: hide those of people who haven't spoken in SMART_SECS (Line::idle); quiet wins
    std::map<std::string, time_t> spoke;     // smart: irc_lower(nick) -> when they last said something here
    bool quiet_typing = false;               // quiet only because /typing turned it on: /typing off undoes it
    bool collapsed = false;                  // a server tab hiding its channels in the tab bar (right click), or the console its tabs
    bool placed = false;                     // /move (or a drag) put it here: isekur.sort_tabs leaves it where it is
    FILE* log = nullptr;                     // opened lazily when logging is on
    std::string log_day;                     // YYYY-MM-DD the open log belongs to
    time_t log_end = 0;                      // the midnight that ends log_day
    std::string log_file;                    // its path: log_dir or the network's name may change under it
    // /topicrotate: topics set in turn every rot_min minutes
    std::vector<std::string> rot;
    int rot_min = 0;
    size_t rot_i = 0;
    time_t rot_at = 0;
    std::map<std::string, long long> typing;  // +typing: irc_lower(nick) -> until when (ms) they're typing
    time_t read_ts = 0;                       // draft/read-marker: read up to here (MARKREAD), on any client
    time_t read_sent = 0;                     // the newest MARKREAD we sent
    ~Buffer() { if (log) fclose(log); }
};
// iSekur's own tabs of a network, nobody behind them; *status (ZNC) is a real query
inline bool star_tab(const Buffer* b) { return b->srv && b->type == BT::QUERY && (b->name == "*channels" || b->name == "*snotices" || b->name == "*raw"); }
constexpr time_t SMART_SECS = 300;  // /quiet smart: someone who spoke in the last 5 minutes still shows their joins, parts, quits and nick changes
// hidden in this tab by /quiet or /quiet smart?
inline bool quieted(const Buffer& b, const Line& l) { return noise(l) && (b.quiet || (b.smart && l.idle)); }
// nick completion's order, from the tab's lines: lower(nick) -> rank, smaller first. Those you named in your messages, newest first,
// then those who highlighted you, then the others who spoke; a nick not in it goes after them, by name. The webchat's nickRank is the same
std::map<std::string, long long> nick_rank(const Buffer& b);

// ---- servers ---------------------------------------------------------------
struct ServerCfg {
    std::string name, host;
    std::string ws;  // IRC over WebSocket at this path ("/", "/irc"), from a ws:// or wss:// host; "" = plain IRC
    int port = 6667;
    bool tls = false, tls_verify = true, autoconnect = true, auto_identify = true;  // auto_identify: SASL / NickServ on connect
    std::string nick, altnick, user, realname, pass;
    std::string encoding;  // legacy charset of this network (iconv name), "" = UTF-8
    std::string vhost;     // connect from this local name or address (/server -host), "" = the OS picks
    bool cap = true;       // IRCv3 capability negotiation (CAP LS) on connect; off (/server -nocap): for a server that chokes on it, no SASL either
    bool noproxy = false;  // connect direct whatever a proxy plugin says (/server -noproxy)
    int ipv = 0;           // 4 or 6: connect over that IP version only (/server -4, -6), 0 = whichever the lookup gives
    int ws_proto = 0;      // WebSocket only, Conn::ws_proto (/server -wsproto): 1 text, 2 binary, 0 = the server picks
    std::string sasl_user, sasl_pass, sasl_mech, cert, key, nickserv_pass;
    bool no_names = false;         // no_implicit_names: joins don't bring the member list, /names does
    bool bouncer_networks = true;  // soju: a login without a network name adds the bouncer's networks
    bool passive = false;          // bouncer_passive: this connection isn't you being there, for the bouncer's auto-away (causal.agency/passive)
    bool bouncer_ignores = false;  // soju: a plain /ignore nick is kept there (soju.im/blocked), for every client of yours on it
    std::string bouncer, netid;    // such a network: the [server.x] it came from (its login and address) and its id there
    std::vector<std::string> autojoin;  // "#chan" or "#chan key"
    std::string umodes;                 // sent as MODE <nick> umodes after 001 ("+ix")
    std::vector<std::string> perform;   // commands run after 001, before autojoin ("/msg x@... login u p")
    bool join_wait = true;              // umodes adds x and perform is set: autojoin waits for 396 (hidden host), 10s at most
};
enum class SS { DISCONNECTED, CONNECTING, REGISTERING, CONNECTED };
// /kickban and /tempban; waits in kb_wait while USERHOST looks the host up
struct KickBan { std::string chan, nick, reason; int minutes = 0; };
struct TempBan { std::string chan, mask; time_t until; };
// /bans: a channel's ban (b), exception (e), invite exception (I) or quiet (q) list, fetched for a window
struct BanEntry { std::string mask, setter; time_t ts = 0; };
struct BanList {
    std::string chan, err;
    char mode = 'b';
    std::vector<BanEntry> v;
    bool loading = false, win = false;  // win: a window shows it (else the lines are printed when it is in)
    time_t at = 0;                      // when it was asked for
};

// /e2e session with one nick (e2e.cpp); keys live in memory only
struct E2E {
    std::string nick, salt, key;  // key = scrypt(password, salt), "" until the password is typed
    bool mine = false;            // we sent the invite (salt)
    bool ok = false;              // both sides proved the same key: messages are encrypted
    std::string pend = {};        // a new invitation's salt, offered while this chat is on: /e2e nick takes it up
};

// /exec: a running shell command (exec.cpp)
struct Job {
    pid_t pid = -1;
    int fd = -1;                   // its stdout+stderr, -1 once at EOF
    std::string cmd, partial, note;  // partial: an unfinished line; note: why it was stopped
    bool say = false, yes = false;   // -o: say the output in `to`; -y: even if it's long
    Buffer* to = nullptr;
    std::vector<std::string> out;    // -o: the lines, said when it ends
    size_t nlines = 0;
    time_t started = 0;
};

// /dcc: a file offered to us (DCC SEND) or by us (/dcc send), and its transfer (dcc.cpp)
struct Dcc {
    int id = 0;
    Server* srv = nullptr;
    std::string nick, file, host, path, err;  // file: the name offered (cleaned when it came to us); path: on this machine
    int port = 0;
    bool send = false;                        // we offer it
    // got: bytes from the start of the file (a resume starts at pos); queued: read from the file so far (send)
    unsigned long long size = 0, got = 0, pos = 0, queued = 0;  // size 0 = not said
    // RESUME: we asked to resume, waiting for their ACCEPT; WAIT: our offer, listening on lfd
    enum St { OFFER, RESUME, WAIT, RUN, DONE, FAILED } st = OFFER;
    Conn conn;
    int lfd = -1;
    FILE* f = nullptr;
    std::string acks;                         // send: a half-read ack
    time_t at = 0, last_rx = 0, ended = 0;    // offered, then started; the last progress; done or failed (the status bar shows it a while)
    unsigned long long rate = 0, rate_got = 0;  // bytes/s over the last second
    ~Dcc();
};

struct Core;
struct Plugin;  // src/plugin/internal.h
struct CatalogJob;
std::string sha256_of(const std::string& s);  // hex
std::string catalog_base(const char* env, const char* def);  // a catalog's address: $env (https:// or file://), else def; ends in "/"
bool catalog_fetch(const std::string& base, const std::string& rel, size_t cap, std::string& out, const char* env);  // false: out says why
// a plugin catalog's index.json: [{"name": ..., "version": ..., "api": 1, "description": ..., "sha256": ...}]
std::vector<std::map<std::string, std::string>> plugin_index(const std::string& json, bool* ok = nullptr);
bool old_away_keys(const Core& c);
// what the plugin windows (terminal and webchat) show
struct PluginSet { std::string key, def; char scope; bool flag; std::string help = {}; std::vector<std::string> choices = {}; };  // a declared setting; flag: on/off; help: its unit, what it does; choices: the only values it takes (none: any)
struct PluginInfo {
    std::string name, state, local, version, desc;  // state: on, off, failed; local: its "-- version:" line; version, desc: the catalog's
    std::string author, contact;             // the catalog's, else the file's "-- author:" / "-- contact:" lines
    bool official = false, in_catalog = false;  // official: made for iSekur by its author (the catalog says so)
    bool update = false, edited = false;     // the catalog has a newer version; the same version, other contents (edited here)
    std::vector<std::string> on_in, cmds;    // the scopes where enabled = on ("" everywhere, "net", "net/#chan"); its /commands
    std::vector<PluginSet> sets;             // what it declared (while loaded), in order
    // isekur.panel: up to 3 status lines, a sun and moon (0 day .. 1 night, -1 none) and buttons (label, one of the plugin's own /commands), above its settings
    std::vector<std::string> panel_lines;
    double panel_sky = -1;
    std::vector<std::pair<std::string, std::string>> panel_actions;
    bool has_panel() const { return !panel_lines.empty() || panel_sky >= 0 || !panel_actions.empty(); }
};
struct CatalogRow { std::string name, version, local, desc; bool installed, update, edited, too_new; std::string author = {}, contact = {}; bool official = false; };  // local: the installed version
// a desktop notification as the escape sequence this terminal knows, "" when it isn't one known to have them; any: send the
// common one anyway (over SSH, where nothing else reaches the user's desktop). title and text: no control characters
std::string popup_seq(const std::string& term, const std::string& prog, const std::string& lc_term, std::string title, const std::string& text, bool any);
std::string popup_body(const std::string& text);  // for notify-send, which reads markup and backslash escapes in it
std::string plugin_version(const std::string& lua);  // its "-- version: 1.2" line near the top, "" if none
std::string plugin_header(const std::string& lua, const std::string& key);  // "-- key: value" near the top, "" if none
std::string plugin_sec(const std::string& name, const std::string& scope);  // [plugin.name], [plugin.name@scope]  // auto_away & co. still in [general] or a [server.X]: auto-away is a plugin now
inline constexpr unsigned long long UPLOAD_MAX = 1ULL << 30;  // a file given to iSekur (webchat upload, /upload): 1 GB
#define PLUGIN_API 22  // isekur.api: the catalog hides plugins that need a newer one
bool plugin_name_ok(const std::string& n);  // letters, digits, _ -
// what a terminal types when files are dropped on it ("a b" 'a b' a\ b file:///a%20b), as paths; empty unless every word is a regular file
std::vector<std::string> dropped_paths(const std::string& text);
// a plugin event's fields besides srv and target: strings, booleans and whole numbers
using PArgs = std::vector<std::pair<const char*, std::variant<std::string, bool, int>>>;
// twitch.cpp; with make notwitch twitch_host() is always false, so none of it runs
bool twitch_host(const std::string& host);  // irc.chat.twitch.tv and the like
struct Server {
    ServerCfg cfg;
    Conn conn;
    SS state = SS::DISCONNECTED;
    std::string nick, umodes, network;
    std::string last_nick;  // set by a /nick of ours, used on reconnect and restart ([server.x] last_nick) over cfg.nick
    // avatars (IRCv3 metadata, the "avatar" key): lower(nick) -> its picture's https:// address; ours too
    std::map<std::string, std::string> avatars;
    std::string av_sent;                   // ours as last sent, maybe still in the queue; "" = none
    std::set<std::string> av_ask;          // lower(nick)s a /avatar asks about: their 761 / 766 is shown
    std::map<std::string, time_t> av_sync; // lower(chan) -> when to ask for its avatars again (774); 0: asked
    bool soju() const { return caps_ls.count("soju.im/bouncer-networks") > 0; }
    // ponytail: soju takes only its own metadata keys (max-keys=0); ask it for avatars too once it has them
    bool has_avatars() const { return caps.count("draft/metadata-2") > 0 && !soju(); }
    std::set<std::string> blocked;         // bouncer_ignores: lower(nick)s soju has blocked; told again on every connect, never in the config
    bool blocks = false;                   // soju took our subscription to them: /ignore nick goes there
    std::string account;    // logged in to services as (900), "" = not, or the network doesn't say
    std::string keep;       // keep_nick: the nick that was in use when we connected, wanted back; "" = we have ours
    time_t keep_try = 0, keep_at = 0;  // our NICK for it, unanswered; when to try again
    bool keep_offered = false;         // /ghost was suggested on this connection
    bool retrying() const { return state == SS::DISCONNECTED && !user_quit && reconnect_at; }  // down, tick() connects again at reconnect_at
    std::string label() const;         // what the screens call it: the name you gave it, or the network's own (005 NETWORK) when that's only its address
    bool keep_refused(const Msg& m) const;  // the server's no to that NICK (nobody typed it: not shown)
    std::string prefix_modes = "ov", prefix_chars = "@+", chantypes = "#&";
    std::set<std::string> caps, caps_ls;  // enabled / advertised
    std::map<std::string, std::string> cap_vals;  // CAP LS values: "sts" -> "port=6697,duration=..."
    std::map<std::string, std::string> isupport;  // 005 tokens: "MONITOR" -> "100", "WHOX" -> ""
    int casemap = 0;                       // 005 CASEMAPPING: irc_lower's mode
    std::string lower(const std::string& x) const { return irc_lower(x, casemap); }
    int sts_port = 0;                      // STS: TLS on this port, whatever cfg says (a policy or an upgrade)
    std::map<std::string, std::string> hist_batches;  // open chathistory BATCH ids -> their target
    time_t hist_since = 0;                 // CHATHISTORY TARGETS asks from here: the last we heard (0: nothing yet)
    std::set<std::string> bouncer_seen;    // soju netids listed on this connection
    std::vector<std::string> bouncer_added;  // networks just added, reported when the list ends
    bool discovers() const;                // may list a bouncer's networks (soju.cpp)
    // labeled-response: label -> the tab the command was typed in; batch -> the label's tab
    std::map<std::string, int> labels, batch_labels;
    int label_buf = 0, label_next = 1;     // label_buf: Core::exec is running for that tab: its lines get labels
    struct Multi { Msg open; std::string cmd; std::vector<std::string> lines; };
    std::map<std::string, Multi> multi;    // draft/multiline batches being received
    // netsplit / netjoin batches: their QUITs / JOINs, gathered per tab, shown as one line each when the batch ends
    struct Split { bool join; std::string a, b; std::map<std::string, std::vector<std::string>> who; };
    std::map<std::string, Split> splits;
    std::function<void(const char*, const std::string&)> raw_hook;  // /rawlog: every line in or out, set while its *raw tab is open
    std::set<std::string> join_focus;      // lower(chan) of our /join: its JOIN takes focus; autojoin's don't
    std::set<std::string> who_auto;        // channels whose WHO we asked for on join: the replies aren't shown
    std::set<std::string> names_asked;     // a command's NAMES ("*": no channel): these replies are shown, a join's aren't
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> names_got;  // theirs so far: channel -> (as sent, "@nick"...)
    std::map<std::string, bool> online;    // /notify (MONITOR or ISON): irc_lower(nick) -> online
    std::map<std::string, std::string> bnc_watch;  // the BNC clients' MONITOR lists, merged (bnc.cpp): lowered -> nick
    time_t ison_at = 0;
    std::string ison_asked;                // the nicks the last ISON asked about
    time_t join_hold = 0;                  // join_wait: autojoin waits for 396 until then (0: not waiting)
    bool motd_done = false;                // the first 376/422 of this connection: /notify starts
    bool markread_off = false;             // draft/read-marker refused (not logged in): quiet until 900
    int ison_wait = 0;                     // our ISONs not yet answered: their 303s aren't shown
    std::map<std::string, std::pair<long long, bool>> typing_sent;  // our +typing per target: when, active
    std::string reg_pass;                  // /register: the password, for sasl_pass once it worked
    std::string inbuf;
    std::string chanmodes = "beI,k,l,imnpst";
    int max_modes = 3;                      // 005 MODES: mode changes per MODE line
    std::deque<KickBan> kb_wait;            // one per USERHOST sent, answered in order
    std::vector<TempBan> tempbans;          // lifted by Core::chan_timers
    BanList bl;                             // the list /bans fetched last
    std::string whois;  // irc_lower(nick) between its 311 and 318 (a whowas: 314 and 369)
    std::map<std::string, std::string> who;  // what that whois said so far, by label ("nick": the nick itself)
    struct ListEntry { std::string chan; int users; std::string topic; };
    std::vector<ListEntry> list;  // /list: the 322s, kept after the 323 so /list sort redraws them
    bool listing = false;
    char list_sort = 'u';        // 'u' users, 'n' name
    bool list_rev = false;       // users ascending / names Z-A
    std::string list_filter;     // text typed in *channels: rows whose name or topic has it
    std::string scram_bare, scram_sig;  // SCRAM client-first-bare, expected server sig
    int sasl_step = 0, nick_tries = 0, backoff = 0;
    bool cap_done = false, sasl_ok = false;
    std::map<std::string, E2E> e2e;  // irc_lower(nick) -> session
    std::map<std::string, std::string> chan_e2e;  // irc_lower(chan) -> key from /e2e #chan, memory only
    std::map<std::string, std::string> chan_keys;  // irc_lower(chan) -> key from /join or autojoin, for rejoins
    time_t last_rx = 0, reconnect_at = 0, ping_at = 0, ctcp_at = 0;
    std::string to_self;  // echo-message: a message to our own nick comes twice (echo + delivery); the first one's msgid or text
    time_t to_self_at = 0;
    time_t ident_at = 0;   // our automatic NickServ IDENTIFY: its echo and NickServ's answers go to the server tab for a while
    std::set<std::string> perform_to;  // ...and so do perform's /msg logins: lower(nick) of who they went to (x, q, a bot)
    bool tag_ok(const std::string& tag) const;  // a client tag (no +) isn't in 005 CLIENTTAGDENY, and message-tags is on
    int typed_in = 0;      // the buffer id a /command for this server was last typed in: its replies go there
    time_t typed_at = 0;
    long long ping_sent_ms = 0;
    double lag = 0;
    bool user_quit = false;
    bool closing = false;                  // its tab is being closed, with all of its tabs
    bool away = false;  // 305/306 state
    bool pre_away = false;  // our AWAY * sent before registration (draft/pre-away, nobody attached): cleared when someone attaches
    Buffer* status = nullptr;

    // Flood control: once registered, lines go through a token bucket
    // (flood_burst lines at once, then one per flood_interval_ms).
    std::deque<std::string> sendq;
    std::deque<std::string> bulkq;  // automatic sync (WHO, MODE, CHATHISTORY, MARKREAD): goes when sendq is empty
    double tokens = 0;
    long long tokens_at = 0;
    int flood_burst = 5, flood_ms = 2000;
    unsigned long wrote = 0;  // lines sent that say or do something, not what iSekur asks by itself
    void send(const std::string& line, bool bulk = false);  // queued when registered; bulk waits behind typed lines
    void send_now(const std::string& line);  // PING/PONG/QUIT: never wait
    int drain(long long now);                // ms until the next line may go, -1 = idle
    bool is_chan(const std::string& t) const;
    // Twitch chat is IRC with its own CAPs, tags and commands: irc.chat.twitch.tv
    bool twitch() const { return twitch_host(cfg.host); }
    bool names_off() const { return caps.count("no-implicit-names") || caps.count("draft/no-implicit-names"); }  // no NAMES after a JOIN
    int prefix_rank(const std::string& pfx) const;  // lower = higher rank
    // the BNC's view of every connection (bnc.cpp): a line from the server before it's handled (out false),
    // and one to it as it's sent or queued (out true); empty while the BNC is stopped
    static inline std::function<void(Server*, bool out, const std::string&)> tap;
};

// ---- /backup, /restore (backup.cpp) ---------------------------------------------
struct BackupFile { std::string path, data; };  // path: relative to the config folder ("isekur.conf", "plugins/radio.lua"), or MANIFEST
bool backup_path_ok(const std::string& rel);   // a file a backup may hold and /restore may write
std::string backup_pack(const std::vector<BackupFile>& files, const std::string& pass);  // the .isebak's bytes; "" if it failed
bool backup_unpack(const std::string& bytes, const std::string& pass, std::vector<BackupFile>& out, std::string& err);

// ---- command help (/help, Tab completion, webchat completion) ---------------
struct CmdInfo {
    const char *name, *group, *usage, *summary, *details;
    std::vector<const char*> examples;
    const char* aliases = "";  // space separated, e.g. "j"
};
const std::vector<CmdInfo>& commands();
// ":smi" completion: shortcode -> emoji, sorted by name (emoji.cpp); the matches for the word typed so far (":smi", or ":smile:" for that one)
const std::vector<std::pair<const char*, const char*>>& emoji_table();
std::vector<std::pair<std::string, std::string>> emoji_match(const std::string& word);
const CmdInfo* find_command(const std::string& name);  // name or alias, no "/"
bool nick_arg(std::string usage, size_t i, const std::string& first);  // a command's usage: word i takes a nick (first: the 1st word typed)
// where in a command's usage you are: at: the fields the word being typed can be (from, to in usage; none: past the last), opts: the
// fixed words that fit there ("on", "del", "-tls"), bad: it can be none of them. args: what is typed after "/cmd ", up to the cursor
struct UsageAt { std::vector<std::pair<size_t, size_t>> at; std::vector<std::string> opts; bool bad = false; };
UsageAt usage_at(const std::string& usage, const std::string& args);

// ---- core ------------------------------------------------------------------
struct UpdateJob;  // src/update.cpp
enum class Ev { LINE, BUFFER, CLOSE, THEME, CLEAR, FOCUS, NOTE, BELL, SPLIT, LOCK, UPDATE, EMBED, SCREEN, SPEAK, BANS, RADIO, PWIN, TINT, COPY, CHOICE, THEMES, SENT, POPUP, FLASH };  // FLASH: a word for the status bar (b is null, l->text); TINT: the theme goes to the webchat again and its lines stay: the shown tint or web_font_step (b is null); CLEAR: b->lines was emptied (the webchat reloads them); FOCUS: the webchat shows b too; NOTE: a popup in the webchat (l: nick = title, text); BELL: ring() (b is null; l non-null: the soft one); SPLIT: the terminal's /split changed (b is null); LOCK: locked or lock_msg changed (b is null); EMBED: l got a plugin's embed; SCREEN: a screensaver came or went (b is null); SPEAK: a plugin's text for the webchat to say aloud (b is null, l->text); BANS: the ban list window's list changed (b is its channel's tab); RADIO: the radio started, changed state or stopped (b is null); THEMES: the theme catalog or the installed themes changed (b is null; l non-null: a result to say, l->nick its title when it failed); PWIN: a plugin's window opened, changed or closed (b is null); COPY: a plugin's text for the webchat's clipboard (b is null, l->text); CHOICE: a plugin's question came, was answered or went (b is null); SENT: a line was added to b->sent (l->text)

struct Core {
    Ini cfg, unsaved;  // unsaved: /set changes not yet written by /save
    Ini set_was;       // /set: a key's value before its first unsaved change; set back to it, it's no longer unsaved
    std::set<std::string> temp_servers;  // /server without -save: not in /servers, skipped by /save; /autojoin snap, /server -save or any command that saves its whole section keeps it
    bool temp(const std::string& name) const { auto u = unsaved.find("server." + name); return temp_servers.count(name) && u != unsaved.end() && (u->second.count("host") || u->second.count("bouncer")); }
    Ini defaults;      // iSekur.conf.example (compiled in) minus its example servers
    // what /set lists: every key in the config or the template, the config's value winning
    struct Setting { std::string key, val, head; };  // key: "nick", "web.port", "server.x.host"; head: its topic ("Look", "⇢ libera · Login", "[web]"), listed by topic
    // /set lists them by topic: [general] in the settings window's order, then each network, then the other sections
    std::vector<Setting> settings() const;
    // every key, for the settings windows (terminal and webchat): val is "" when not set
    // choices: what Space / the webchat's switch or list steps through: on/off (true/false, yes/no), the themes
    // cat: the settings window's category: "general/Look", "server.libera/Login", "web";
    // head: the header over its rows ("Look", "⇢ libera · Login", "[web]")
    // shared: a [general] key under a network: not set there (val ""), def is [general]'s; over: under [general],
    // the networks that override it ("libera: off")
    struct SetRow { std::string sec, key, val, def; bool unsaved, secret; std::vector<std::string> choices; std::string grp, cat, head; bool shared; std::string over, unit; };
    std::vector<SetRow> setting_rows() const;
    std::vector<std::string> setting_choices(const std::string& sec, const std::string& key) const;  // what the key takes, when it is one of a few words (on/off, a list, the themes); else empty
    std::string setting_hint(const std::string& sec, const std::string& key) const;  // the template's comment on it: what it is and what it takes
    std::string set_refused;  // the webchat's /set values refused since its settings dialog last asked (its Apply)
    std::string set_denied;   // the terminal's settings window: a guarded /set the lock password didn't let through, until it shows it
    bool settings_win = false;  // /set alone in the terminal: the TUI opens its settings window
    bool settings_servers = false;  // /servers: that window, at the first server
    std::string settings_srv;       // /servers name: that window, at this network
    bool keys_win = false;      // /keys in the terminal: the TUI opens its key list
    void keys_cmd(Buffer* b, const std::vector<std::string>& argv);  // /keys set|add|default: [keys], written at once
    int web_font_step(int d);  // the webchat's Alt+[ and Alt+]: web_font_size d px bigger, saved; the new size
    bool logs_win = false;      // /logs in the terminal: the TUI opens its log browser
    std::string logs_at, logs_q;  // ...at this tab's logs ("net" or "net\tname" as on disk), searching logs_q
    std::vector<LogFile> log_files() const;  // every log on disk (logs.cpp), by network, name, newest day first
    // /logs: deletes the logs of a network (name ""), a channel or query (day ""), one day, or all (net ""); a buffer
    // still writing one closes it first. How many files went
    int log_remove(const std::string& net, const std::string& name, const std::string& day, bool current);
    bool theme_win = false;     // /theme alone in the terminal: the TUI opens its theme picker
    ThemeCatalog tcat;
    std::pair<std::string, std::string> theme_alert;  // title, text: why a theme wasn't installed, for the terminal's dialog
    void theme_catalog();                             // a picker opened: fetch index.json (again when 5 minutes old)
    std::vector<std::string> theme_available() const;  // the catalog's themes that aren't installed
    std::string theme_removable(const std::string& name) const;  // the file uninstalling it would delete, "": it can't be
    void theme_preview(const std::string& name);       // show it, installed or from the catalog, without keeping it
    void theme_install(Buffer* b, const std::string& name, bool web = false);  // fetch, check, write, /set theme
    void theme_remove(Buffer* b, const std::string& name, bool web = false);
    bool theme_outdated(const std::string& name) const;  // installed from the catalog, which has a newer version. A file you edited isn't
    void theme_update(Buffer* b, const std::string& name, bool web = false);  // "": all of them. The index first, then their files
    void theme_updates_check();                        // check_updates, once a day: only with catalog themes installed, only tells
    void theme_updates_note();
    // one console line about updates, (key, text) each, unless every key was said before: the keys are kept in path
    void updates_note(const std::string& path, const std::string& what, const std::vector<std::pair<std::string, std::string>>& ups, const std::string& cmd);
    // what the catalog says about it (author, description...); empty: nothing, or your file under that name isn't the catalog's
    std::map<std::string, std::string> theme_info(const std::string& name) const;
    void themes_poll();                                // tick(): finished fetches
    void themes_ready(const std::string& name);        // its file is in tcat.files: the preview or install waiting for it
    bool use_theme(const std::string& name, std::string& err);  // switch the theme, terminal and webchat, silently
    std::string cfg_path;
    Theme theme;
    std::vector<std::unique_ptr<Server>> servers;
    std::vector<std::unique_ptr<Buffer>> bufs;  // tab order
    Buffer* active = nullptr;
    // /split: the terminal's second pane shows this tab; focus (F6, Alt+O, a click) swaps it with active,
    // so input, the nicklist and the topic always follow the focused pane. split_first: it's the left/top one
    Buffer* split_buf = nullptr;
    bool split_first = false;
    int split_mode = 0;  // 0 by the window's width, 1 side by side, 2 one over the other
    int split_pm = 500;  // the first pane's share, per mille (the divider drag); a browser that connects starts like the terminal
    void split_cmd(Buffer* b, const std::string& args);
    int next_id = 1;
    unsigned long long line_seq = 0;  // Line::id
    std::pair<unsigned long long, std::string> embed_pend;  // isekur.embed in the message event itself: for the line about to be added
    size_t max_lines = 2000;  // [general] scrollback: lines kept per tab
    bool quit = false, dirty = true, cfg_changed = false;  // cfg_changed: the TUI re-reads keys, mouse, colors
    // auto-away: nobody attached (daemon, no web client) or no input for a while
    bool attached = true;
    time_t detached_at = time(nullptr), last_input = time(nullptr);  // last line sent, or key/click/wheel (Core::wake), or attach
    unsigned long sent = 0;  // messages and commands you sent, not what plugins run: isekur.sent()
    const time_t started = time(nullptr);  // uptime in the nick list
    void set_attached(bool a);
    std::string quit_msg;  // from /quit text; else quit_message
    bool restart = false;  // /restart: the quit it makes ends with main() running `self` again
    std::string self;      // the path iSekur was started from (main sets it): what /restart runs
    std::string bye(const Server* s, const std::string& key) const;  // quit_message / part_message
    std::string complete_suffix() const;  // after a nick completed at the start of a line (": " less the space); "" for off
    std::function<void(Ev, Buffer*, const Line*)> listener;  // web frontend
    // /web start|stop|restart: done by main() after the event pass, since a stop asked
    // from the browser must not tear down the connection it is still reading
    enum class WebReq { NONE, START, STOP, RESTART } web_req = WebReq::NONE;
    Buffer* web_req_buf = nullptr;  // where /web was typed: gets the answer
    std::string web_url;  // "" = webchat stopped
    // /bnc start|stop|restart|status: done by main(), which owns the BNC, like /web
    enum class BncReq { NONE, START, STOP, RESTART, STATUS } bnc_req = BncReq::NONE;
    Buffer* bnc_req_buf = nullptr;
    bool daemon = false;      // the webchat is the only way in: /web stop is refused
    // --safe: the nocolor theme and no plugins, for this run; the config isn't changed. --noautoconnect: no server connects at start
    bool safe = false, no_autoconnect = false;
    std::string start_theme() const;  // [general] theme, "nocolor" in safe mode
    bool tty = false;         // a terminal is attached (the TUI is drawing)
    bool detach_req = false;  // /detach or Alt+D: main() lets go of the terminal
    bool bell = false;  // the TUI rings the terminal bell on its next draw
    void ring(Server* s, bool soft = false);  // private message or mention (soft: invite, /notify online, DCC), if bell_notifications
    // /e2e, /oper: the next line typed in pass_buf is a password, handed to pass_done
    Buffer* pass_buf = nullptr;
    std::string pass_label;  // the TUI's prompt, e.g. "Password for bob"
    std::function<void(const std::string&)> pass_done;
    bool pass_hidden = true;  // false: a login name, shown as typed
    bool pass_web = false;    // asked by the webchat: its answer comes from there, the TUI shows no dialog
    // the TUI asks in a dialog box: pass_title on its border, pass_info above the field ("!..." = an error)
    std::string pass_title;
    std::vector<std::string> pass_info;
    // lock = on with lock_password_hash: the terminal and the webchat show only a password box at
    // startup, on every attach, after /lock and after lock_idle minutes without input (exec.cpp)
    bool locked = false;
    void set_lock(bool on, bool saver = true);  // saver: the screensaver plugin may start one under it (not for the start or an attach)
    // a plugin's screensaver (API 5): isekur.screen(fn, fps) covers the terminal and the webchat, fn draws each
    // frame with isekur.put into a grid; any key, click or mouse move on either side ends it (wake)
    std::string screen_by;  // the plugin drawing, "" = none
    bool ui_on = false;     // a terminal or a webchat is attached (a BNC client isn't one): no screensaver without
    int screen_fps = 15;
    long long screen_t0 = 0;
    time_t active_at = time(nullptr);  // the last key, click or mouse move, terminal or webchat (isekur.inactive)
    // ox, oy: where in the cell, in eighths (isekur.put at x = 3.5: 3, ox 4); the webchat draws there, the terminal can't
    struct SCell { uint32_t ch = 0; int fg = 0; uint8_t ox = 0, oy = 0;
                   bool operator!=(const SCell& o) const { return ch != o.ch || fg != o.fg || ox != o.ox || oy != o.oy; } };
    bool screen_frame(int w, int h, const char* ui, std::vector<SCell>& g);  // src/plugin/api_ui.cpp; false: none (or it failed and ended)
    void screen_end();
    // a plugin's focus view (isekur.view, the zen plugin): only the chat, in a centered column, the lines before the last
    // `lines` dimmed, in the view's own theme, on the terminal and/or the webchat. Nothing is saved: ending it, or the
    // plugin going (disabled, removed, reloaded, unloaded), brings back the configured theme and layout
    struct View { std::string by; bool term = false, web = false, events = true, own = false; int width = 80, lines = 5; Theme theme; };
    View view;
    bool view_on(bool web) const { return !view.by.empty() && (web ? view.web : view.term); }
    // NO_COLOR (no-color.org): the terminal draws `plain`, the nocolor theme, in place of the default one. A theme you chose
    // and the webchat keep their colors. Read when the terminal applies the config (an attach brings its own NO_COLOR)
    Theme plain;
    bool no_color = false;
    void no_color_check();
    const Theme& look(bool web) const {  // what that side draws with
        return view_on(web) && view.own ? view.theme : !web && no_color && theme.name == "default" ? plain : theme;
    }
    void view_end();
    // a plugin's color tint (API 15, isekur.tint, api_ui.cpp): tint_set starts a fade to the target over secs, tint_end the one back to
    // none over tint.out (the plugin went), tint_step (every second) moves it along and tells the screens when what is shown changed
    Tint tint;
    long long tint_instant_ms = 10000;  // iSekur just started: a tint set in this time (from none) shows at once, a fade in from bright would flash
    void tint_set(const std::string& by, const double to[4], bool term, bool web, bool media, double secs, double out);
    void tint_end();
    void tint_step(long long ms);
    void tint_at(long long ms, double v[4]) const;  // where the fade is at ms: a new fade starts from here, not from the last step drawn
    // the nicks' colors (the nick column and a plugin's): your own is its own color when own_nick_color is on. -1: the theme's text color
    bool own_nick_on() const;
    RGB self_nick(const Theme& t) const { return own_nick_on() && t.self_nick >= 0 ? t.self_nick : t.get("msg_self").fg; }
    RGB nick_color(const Server* s, const std::string& nick, const Theme& t) const;
    // a plugin's colored user list (isekur.nicklist_colors, nickcolors): each nick in the color its lines have, in the tabs where the plugin is on
    std::string nicklist_by;
    bool nicklist_colored(const Buffer* b) const;
    // a plugin's folded runs of joins, parts, quits and nick changes (isekur.fold, eventshidemgr): one row per run ("› 3 joined,
    // 2 left") that a click opens, in the tabs where the plugin is on. Display only. The plugin's settings `names`, `nicks`
    // and `quiet` (hide | fold) say how: quiet = fold keeps the summary rows in a /quiet tab (the lines themselves stay hidden)
    std::string fold_by;
    struct FoldCfg {
        bool on = false, names = false, quiet = false;
        bool joins = true, leaves = true, nicks = true, hosts = false, modes = false, kicks = false, topics = false;  // the kinds that fold (fold_kind's order)
        bool has(int k) const { const bool v[7] = {joins, leaves, nicks, hosts, modes, kicks, topics}; return k >= 0 && k < 7 && v[k]; }
    };
    FoldCfg fold_cfg(const Buffer* b) const;
    // a plugin's radio (API 12, src/plugin/radio.cpp): one stream at a time, decoded by ffmpeg to MP3 and fanned out to the webchat's
    // <audio> (GET /radio/stream) and, when asked, a player on this machine. A YouTube link (a 24/7 live) goes through yt-dlp
    // first: the audio-only URL it finds works only from this machine's address, so the audio can't go to a phone directly
    struct Radio {
        enum St { OFF, RESOLVING, PLAYING } st = OFF;  // RESOLVING: yt-dlp or ffmpeg hasn't given sound yet (or is starting again)
        std::string by, name, url, err, player;        // err: why the last one stopped
        bool host = false, want = false;               // host: on this machine's speakers too; want: a dropped stream starts again
        int volume = 100;                              // percent, 0-150 (100: as it comes): ffmpeg's volume filter, changed live over its stdin; a direct stream's volume is the browser's
        bool direct = false;                           // no ffmpeg: the webchat's browsers connect to url themselves (plain https streams)
        bool muted = false;                            // the browsers mute their <audio>, the player gets nothing; a new station keeps it, Stop clears it
        pid_t res = -1, ff = -1, pl = -1;              // yt-dlp, ffmpeg, the player
        int res_fd = -1, ff_fd = -1, ff_err = -1, ff_in = -1, pl_fd = -1;  // yt-dlp's output, ffmpeg's MP3, its stderr and its stdin (live commands), the player's stdin
        std::string res_out, ff_msg, pl_buf;
        time_t try_at = 0, data_at = 0, play_at = 0, retry = 0;
        int fails = 0;
        std::vector<std::pair<pid_t, time_t>> dying;   // told to stop, not reaped yet (killed for good after a few seconds)
    } radio;
    std::vector<int> radio_pf;  // the fds radio_fds pushed, in order
    std::function<void(const char*, size_t)> radio_sink;  // ffmpeg's MP3 for the webchat's listeners; (nullptr, 0): the stream ended
    bool web_up = false;  // a webchat is attached (main loop)
    std::string radio_start(const std::string& by, const std::string& url, const std::string& name, bool host, bool direct = false);  // "" or why not
    void radio_stop();
    void radio_mute(bool on);
    void radio_volume(int percent);
    bool radio_on() const { return radio.st != Radio::OFF; }
    void radio_fds(std::vector<pollfd>& fds);
    void radio_poll(const std::vector<pollfd>& fds, size_t from);
    void radio_drop();
    void radio_fail(const std::string& why);
    bool radio_client_fail(const std::string& url, const std::string& why);  // a webchat's browser couldn't play the direct stream url: true when that is what plays (it stops, with why)
    // a plugin's window (API 12, isekur.window): a title, a lcd-like display, a list, buttons; in the terminal and the webchat.
    // sel and mark are 1-based (0: none); mark is the row that plays
    struct PWin {
        std::string by, title;
        std::vector<std::string> display, items, buttons, icons;  // icons: a short symbol before each button's label
        int sel = 0, mark = 0, star = 0;  // star: a row drawn with a ★ in its own column (the radio's favorite)
        int reels = -1;  // a cassette in the display: -1 none, 0 its reels still, 1 turning
        double sky = -1;  // a sun and a moon in the display (twilight): -1 none, 0 day .. 1 night, in steps of 1/20
        int slider = -1, slider_max = 100, slider_step = 5;  // a slider (the radio's volume): its value, -1 none; the icon before it
        std::string slider_icon;
        // API 17: a strip of tabs under the display (tab: the active one, 1-based), a second line under each row (subs, parallel to items), and a text
        // field whose Enter goes to the plugin (search: its placeholder, "" none; query: what it holds, the plugin's to set: the terminal and the webchat show it)
        std::vector<std::string> tabs, subs;
        int tab = 0;
        std::string search, query;
        std::vector<std::string> links;  // API 22: each row's address, "" none. Enter, a double click and the first button open it where you are: only you can, never the plugin
        std::string list;  // names what the rows are (a tab, a folder): when it changes the cursor goes to `sel` and the list scrolls to the top
        bool open = false;
        bool same(const PWin& o) const { return by == o.by && title == o.title && display == o.display && items == o.items && buttons == o.buttons && icons == o.icons && sel == o.sel && mark == o.mark && star == o.star && reels == o.reels && slider == o.slider && slider_max == o.slider_max && slider_step == o.slider_step && slider_icon == o.slider_icon && sky == o.sky && tabs == o.tabs && subs == o.subs && links == o.links && tab == o.tab && search == o.search && query == o.query && list == o.list && open == o.open; }
    } pwin;
    // files the user gave iSekur (API 16, src/plugin/drop.cpp): dragged or pasted into the webchat, /upload <file>, a path dropped on the terminal.
    // A plugin's `drop` event gets an id and isekur.upload(id, ...) sends the file: it never sees where it is. A webchat's land in
    // <config dir>/uploads/ (own: deleted when sent or forgotten), a path the user named is left where it is
    struct Drop { std::string id, path, name, kind, mime; unsigned long long size = 0; bool own = false; time_t at = 0; };
    std::vector<Drop> drops;
    std::string file_drop(Buffer* b, const std::string& path, const std::string& name, bool own);  // "" when a plugin has it, else why not
    Drop* drop_find(const std::string& id);
    void drop_forget(const std::string& id);  // sent or discarded: out of the list, a webchat's copy deleted
    void drops_gc(time_t now);
    std::string upload_dir() const;
    void upload_cmd(Buffer* b, const std::string& args);  // /upload <file>
    // API 18, isekur.share: a dropped file iSekur serves itself, from the webchat at /f/<token>/<name>, to anyone with the link, until `until`.
    // Kept in shared/ next to the config (shared/list says what each file is), so a restart doesn't break the links
    struct Share { std::string token, name, mime; time_t until = 0; unsigned long long size = 0; };
    std::vector<Share> shares;
    bool swept = false;  // drops_gc has cleaned uploads/ and read shared/list (once)
    std::string web_origin;  // the webchat's address as the browser last opened it (https://host[:port]): a share link's default base
    std::string share(const std::string& id, time_t life, const std::string& base, std::string& url);  // "" and url, else why not
    const Share* share_find(const std::string& token) const;
    std::string share_dir() const;
    void shares_save();
    // a plugin's question (API 16, isekur.choose): items to pick from in a box, in the terminal and the webchat; one at a time, the rest wait.
    // The answer is its `choice` event (index: 1-based, 0: cancelled; text: the field's)
    // input: the label of a one-line text field under the items ("" none), value: what it starts with; its text comes back with the answer
    struct Choice { std::string by, id, title; std::vector<std::string> text, items; int sel = 1; std::string input, value; };
    std::deque<Choice> choices;
    void choice_act(int index, const std::string& text = "");
    // isekur.popup (API 21): desktop: a system notification, sent on the terminal's next frame; box: drawn over the terminal's
    // top right corner until `until` (0: none), and a toast in the webchat. buf: the tab a click on the box goes to, 0 none
    struct Popup { std::string title, text; int buf = 0; long long until = 0; };
    std::vector<Popup> popup_out;  // the desktop ones waiting for that frame
    Popup popup;                   // the box: one at a time, a new one takes its place
    std::string copy_out;  // isekur.copy: put in the terminal's clipboard (OSC 52) on its next frame
    void copy_text_out(const std::string& text);
    void pwin_act(const std::string& action, int index, int button = 0, const std::string& text = "");  // a click or a key in it: "pick", "button" (button: 1-based; index: its list row), "slider" (index: its value), "tab" (index: the tab), "search" (text), "back" (Backspace), "close"
    std::string emit_only;  // plugin_emit: only this plugin gets the event (a window's)
    void lock_saver();  // locked, Esc on the bare password box: the screensaver plugin starts one under it (as Alt+S does)
    bool wake(bool moved = false);  // someone's here (moved: only the mouse moved); true: it ended a screensaver (the key that woke it goes no further)
    // the lock screen's animation, in the terminal (the webchat plays its own off the same events):
    // 'l' it locks, 'f' a wrong password, 'u' it unlocks; 0 when none is running
    char lock_anim = 0;
    long long lock_anim_at = 0;  // both sides at once: the webchat gets nothing of the session while locked
    std::string lock_msg;  // the box's error line ("!...")
    bool lock_on() const;
    // Face ID / Touch ID / fingerprint for the webchat's lock box (WebAuthn passkeys, one per device). Kept in
    // web.passkeys beside the config; lock_biometric = on lets the enabled ones unlock. Only unlocks: /lock off,
    // a new password and removing a device still take the password
    struct Passkey { std::string id, key, name; bool on = true; uint32_t count = 0; time_t added = 0; };  // id, key: base64 (key: SPKI DER)
    std::vector<Passkey>& passkeys();  // read from the file on first use
    bool passkeys_save(Buffer* b);     // false: couldn't write it (said in b)
    bool bio_on();                     // locking on, lock_biometric on, a device enabled
    void unlock_by(const std::string& err);  // "" unlocks, else the box shows it (unlock() and the webchat's Face ID)
    // one try at the lock: ok() checks it; 3 wrong in a row wait 60s, a password or a Face ID alike
    std::string lock_count(const std::function<bool()>& ok, const std::string& wrong, const std::string& then);
    void lock_cmd(Buffer* b, const std::string& args);
    void lock_now(Buffer* b);  // the lock key (Alt+S): locks if a password is set, else says how
    void unlock(const std::string& pass);
    // every check of the lock password (the box, /lock, a guarded /set, /exit): "" when right, else the line to show
    // ("Wrong password: <then>" or the wait). 3 wrong in a row: 60s with no tries, so a webchat can't guess it
    std::string lock_try(const std::string& pass, const std::string& then);
    int lock_fails = 0;
    time_t lock_wait = 0;
    time_t lock_grace_until[2] = {0, 0};  // [terminal, webchat]: until when a guarded /set doesn't ask again (lock_grace minutes after the password was right)
    std::vector<Passkey> passkeys_;
    bool passkeys_read = false;
    bool asking(const Buffer* b) const { return b && pass_buf == b && !pass_web; }  // the TUI's dialog is up on b
    bool twitch_handle(Server* s, const Msg& m, time_t ts);  // Twitch-only commands; true: handled
    void twitch_cmd(Buffer* b, const std::string& arg);  // /twitch [token]
    void ask_pass(Buffer* b, const std::string& label, std::function<void(const std::string&)> done, bool hidden = true,
                  const std::string& title = "", std::vector<std::string> info = {});
    // /login, /server -login: asks for a network's login (sasl, cert, nickserv, password; none clears it) and writes it; save: to the config now
    void login_ask(Buffer* b, const std::string& net, const std::string& method, bool save, std::function<void(bool)> done);

    void load_config();
    void reload(Buffer* b);  // /reload
    // the names iSekur knows for a command's next word (networks, backups, plugins...), with a note each; before: the words already
    // typed after the command. Both screens list them under the input line
    std::vector<std::pair<std::string, std::string>> arg_names(const Buffer* b, const std::string& cmd, const std::vector<std::string>& before) const;
    // /backup [name], /restore [name|path] (backup.cpp): <config dir>/backups/<name>.isebak
    std::string backups_dir() const;
    std::vector<std::pair<std::string, std::string>> backup_list() const;  // the backups there, newest first: name, "12 KB  2026-12-23 13:27"
    std::vector<BackupFile> backup_files() const;  // the config, secret.key, bnc.crt/key, plugins/ and themes/ as they are on disk
    void backup_cmd(Buffer* b, const std::string& args);
    void restore_cmd(Buffer* b, const std::string& args);
    void restore_apply(Buffer* b, const std::string& path, const std::string& bytes, const std::string& snap, const std::string& pass);
    // [server.<name>] key, falling back to [general], then `def`
    std::string opt(const Server* s, const std::string& key, const std::string& def) const;
    bool muted(const Buffer* b) const;  // in [server.X] mute: no hilights, alerts or copies to window 1 from it
    bool opt_on(const Server* s, const std::string& key, bool def) const;
    void log_line(Buffer* b, const Line& l);
    void log_close(Buffer* b);  // "--- Log closed ...", and yesterday's file gets its date
    std::string log_path(Buffer* b) const;
    std::string log_folder(const Server* s) const;  // <log_dir>/<network>
    bool rename_server(Buffer* b, const std::string& from, const std::string& to);  // /server rename
    void load_history(Buffer* b);
    // keep_history (log off): each tab's last log_history lines in <config>.history, saved on quit and
    // every 5 minutes, put back when the tab opens again. Keyed "server\tname"; tabs not reopened stay
    std::map<std::string, std::vector<Line>> hist_cache;
    bool hist_loaded = false;
    long long hist_saved = 0;
    bool hist_warned = false;  // the "can't save" error was shown (until a save works again)
    void save_history();
    void hist_read();  // <config>.history into hist_cache, once
    ServerCfg server_cfg(const std::string& name) const;
    // soju.cpp
    std::vector<std::string> bouncer_children(const std::string& name) const;
    bool drop_server(const std::string& name, std::string& err);
    void bouncer_network(Server* s, const Msg& m);
    void bouncer_report(Server* s);
    void bouncer_drop_gone();
    std::vector<std::string> bouncer_gone;  // deleted in the bouncer, dropped at the next tick
    void history_targets(Server* s);
    time_t newest_chat(Server* s);
    time_t query_closed(Server* s, const std::string& name);  // when its private tab was last closed (0: never)
    Server* add_server(const ServerCfg& sc);
    void load_flood(Server* s);  // flood_burst / flood_interval_ms
    void connect(Server* s);
    void disconnect(Server* s, const std::string& why);
    // until (now_ms): stop handling lines then, the rest stay in inbuf for the next pass (0: all of them).
    // The keyboard never waits behind a burst (NAMES, chathistory, a netsplit) longer than that
    void on_readable(Server* s, short revents, long long until = 0);
    static bool rx_backlog(const Server* s);  // lines left in inbuf, or bytes in TLS: handle them without waiting for poll
    void tick(time_t now);  // pings, timeouts, reconnects, plugins' tick
    void sts_load();                    // the STS policies file next to the config
    std::map<std::string, std::pair<int, time_t>> sts;  // host -> TLS port, until
    void sts_save();
    void notify_cmd(Buffer* b, const std::string& args);  // /notify [add|del] nick: MONITOR (or ISON) watch list
    void notify_start(Server* s);       // after 001: MONITOR + the list
    void keep_grab(Server* s);          // keep_nick: s->keep looks free, take it
    void keep_offer(Server* s);         // it's in use and we have a login: suggest /ghost, once
    void keep_stop(Server* s);          // we have it back, or chose another: stop watching it
    std::vector<std::string> watch_list(Server* s);  // /notify's nicks and the open queries'
    bool on_notify(Server* s, const std::string& nick);
    void query_watch(Server* s, const std::string& nick, bool add);  // a query opens / closes: watch its nick (or stop)
    bool query_offline(Buffer* b);      // a query whose nick is offline: says so, true = don't send
    void autojoin_sync(Server* s, const std::string& ch, bool add);  // autojoin_sync on: ch in or out of the list, written now
    void autojoin_open(Server* s);  // autojoin_sync just switched on: the open channels go in
    void autojoin_now(Server* s);
    void catch_up(Server* s, Buffer* b, const std::string& target);  // CHATHISTORY since b's last line
    int alias_depth = 0;                // an alias running an alias...: 10 deep at most       // after 001 (or the hidden host, join_wait): the autojoin channels and open tabs
    void notify_seen(Server* s, const std::string& nick, bool on, const std::string& host = "");
    void typed(Buffer* b, const std::string& input);  // the input line changed: +typing=active / done (send_typing)
    void mark_read(Server* s, time_t now);  // draft/read-marker: MARKREAD for the tabs on screen
    void mark_read(Buffer* b, time_t now);  // for this one
    Line* by_msgid(Buffer* b, const std::string& id);
    Buffer* whisper_buf(Server* s, const std::string& id, const std::string& peer);  // the channel tab showing that private message
    void say_multi(Buffer* b, const std::vector<std::string>& lines);  // draft/multiline: a paste as one message
    int drain();            // flush send queues; ms until the next one is due
    std::string ignore_types(const Server* s, const std::string& prefix) const;  // [server.X] and -w's [general] ignore, soju's blocked nicks: the types that match
    bool ignore_drops(const Server* s, const Msg& m, bool* strip = nullptr) const;  // this message is one /ignore drops; strip: it only loses its colors
    void blocks_start(Server* s);   // bouncer_ignores: subscribe to soju's blocked nicks
    void avatar_start(Server* s);   // connected and the capability is on: subscribe, and send ours
    void avatar_send(Server* s);    // avatar_url to the server: set, or taken away
    void avatar_put(Server* s, const std::string& url);  // "": none
    void avatar_switch(Server* s);  // avatars on / off while connected
    void avatar_forget(Server* s, const std::string& nick);  // unless we still see them: a channel, a query, /notify
    void avatars_drop(Server* s);   // all of them
    void avatar_changed(Server* s, const std::string& key);  // key: lower(nick); the webchat's tabs with them go out again
    void avatar_keep(Server* s, const std::string& url);     // this network's avatar_url, saved
    bool ignored(const Server* s, const std::string& prefix) const { return ignore_types(s, prefix).find_first_of("pcntidj") != std::string::npos; }

    Buffer* find(Server* s, const std::string& name);
    Buffer* open(Server* s, BT t, const std::string& name);
    Buffer* on_screen(Server* s) const;  // the tab on screen if it's this network's and takes lines (not the /list table), else its server tab
    void close(Buffer* b, const std::string& part_msg = "");  // a channel: PART (part_msg, else part_message) and the tab goes
    void select(Buffer* b);
    void mark_all_read();  // /markall, Ctrl+R / Cmd+R: no tab has activity or unread lines, here or (draft/read-marker) on your other clients
    int index_of(Buffer* b) const;
    void add(Buffer* b, Line l);
    bool on_disk(const Server* s) const { return opt_on(s, "log", false) || opt_on(s, "keep_history", true); }  // its lines may be written; false: plugins don't write them either
    void hilight_out(Buffer* b, const std::string& target, bool priv);  // the highlight just added to b: to the plugins, else a copy in the first window
    void print(Buffer* b, LK k, const std::string& text);
    void did(Buffer* b, const std::string& text);  // a command's "it's done": the console and the status bar, not the chat
    void info_note(Buffer* b, const std::string& text, const char* badge = "INFO");
    // the run log (<config>.log, or stdout/stderr with --foreground): one timestamped line, colors stripped. Off with the
    // terminal driven here, where stderr is the screen. Gets start/stop, connects, attaches and the console's errors
    bool run_log_on = false;
    int exec_depth = 0;  // inside a command: its errors answer whoever ran it, not the run log
    void run_log(const std::string& s);  // print with the INFO badge: things to act on, apart from the chatter
    // print with a plugin's badge (its name, or "plugin" for /plugin itself); kind 'i': in the INFO colors (note = true)
    void whois_show(Server* s, Buffer* b);
    void plug_print(Buffer* b, LK k, const std::string& text, const std::string& badge = "plugin", char kind = 'p');
    void rawlog(Buffer* b, const std::string& arg);  // /rawlog [on|off]: the server's *raw tab
    void notify(Ev e, Buffer* b, const Line* l = nullptr);

    void exec(Buffer* b, const std::string& input);  // "/cmd" or text
    void keep_sent(Buffer* b, const std::string& line);  // a line typed in b into b->sent, unless it has a password
    void user_exec(Buffer* b, const std::string& line);  // exec() of what you did: counts in `sent` if it sent something
    void say(Buffer* b, const std::string& text, bool action = false);
    void help(Buffer* b, const std::string& topic);  // help.cpp
    void guide(Buffer* from, const std::string& arg);  // help.cpp: the *guide tab; "", N, next, prev, on, off, close
    int guide_page = 0;
    bool chanop(Buffer* b, const std::string& cmd, const std::string& args);  // false: not one
    bool ban_rank(const Buffer* b) const;  // halfop or more in b, or an IRC operator: may change its lists
    void ban_list(Buffer* b, char mode, int ui);  // ask for b's list; ui: 0 print it, 1 open the terminal's window, 2 the webchat's, 3 the open terminal window reloads
    void ban_edit(Buffer* b, char mode, bool add, const std::string& mask);  // +/- mode mask, then the list again
    bool ban_reply(Server* s, const Msg& m);  // 367/368, 348/349, 346/347, 728/729 of a list we asked for (false: nobody did)
    bool bans_win = false;  // /bans in the terminal: the TUI opens its window at bans_buf
    int bans_buf = 0;
    void kickban(Server* s, Buffer* b, const KickBan& kb, const std::string& userhost);
    void chan_timers(Server* s, time_t now);  // /tempban expiry, /topicrotate
    std::vector<std::pair<std::string, std::string>> nick_menu(Buffer* b, const std::string& nick) const;  // label, command
    std::vector<std::pair<std::string, std::string>> tab_menu(Buffer* b) const;  // a channel tab's
    void about(Buffer* from);
    Buffer* about_tab() const;  // the *about tab while the terminal shows it whole, for its animation: ask again after anything that can close a tab
    // src/update.cpp: check_updates, update_channel and /update
    std::string update_ver;  // a newer release or nightly ("0.6.3-34": 34 commits after 0.6.3) than this one, once a check found it (UPDATE: it changed)
    std::string upd_got;     // the one /update installed: it runs after a /restart
    std::shared_ptr<UpdateJob> upd;  // while a check or an /update runs
    bool upd_nightly = false;  // the channel the last check looked in
    time_t upd_at = 0;  // the next check
    void check_update(time_t now);  // tick(): starts one a day, takes in a finished one
    void update_start(Buffer* b, bool yes = false);  // b: /update's tab, it also installs (yes: an older release too); null: the daily check, only tells
    void update_done(const UpdateJob& j);
    bool nightly_offer() const;     // a release, and there is a nightly for this system: /about and /update mention it
    void bug(Buffer* b);            // /bug
    void remember_nick(Server* s, const std::string& nick);  // last_nick, kept in the config for the next start
    int typing_quiet(bool on);  // /typing on|off: quiet mode with it in the channel tabs; returns how many changed  // /about: the *about tab; main.cpp sweeps its banner while it's shown
    long long about_t0 = 0;
    std::string flash;  // a word on the status bar for a moment ("Copied 42 characters"), gone at flash_until
    long long flash_until = 0;
    long long typing_until = 0;  // /typing: the last line still typing ends then (main.cpp redraws until)
    std::vector<std::string> about_full;  // its lines in full; about_typed get typed out in turn
    std::vector<int> about_typed;
    void list_table(Server* s);  // chanops.cpp: the collected /list as a table in *channels
    void list_sort(Buffer* b, const std::string& by);
    void list_filter(Buffer* b, const std::string& text);  // "" shows them all again  // "name", "users" or "" (flip the current one)
    void fold(Buffer* status);  // a server tab: hide or show its channels in the tab bar and the webchat list; the console: its tabs
    Buffer* head(const Buffer* b) const { return b->srv ? b->srv->status : bufs.front().get(); }  // the tab b is listed under: its server's, or the console
    int num(const Buffer* b) const;               // the number a tab shows and /win takes: the console 0, the first network 1 and so on; -1: a tab under the console has none
    std::string num_tag(const Buffer* b) const { int n = num(b); return n < 0 ? "" : std::to_string(n) + ":"; }  // "3:", before its name
    Buffer* by_num(const std::string& n) const;   // null: not a number, or no such tab
    void go_console();                            // Alt+0: to the console, and there, back to the tab it was opened from
    int console_from = 0;                         // that tab's id
    bool console_tabs() const { return bufs.size() > 1 && !bufs[1]->srv; }                       // a plugin's, *guide...: open() puts them right after it

    void handle(Server* s, const Msg& m);  // irc.cpp
    std::vector<std::unique_ptr<Dcc>> dccs;  // dcc.cpp
    int dcc_next = 1;
    void dcc_ctcp(Server* s, const std::string& nick, const std::string& arg);  // CTCP DCC SEND/RESUME/ACCEPT
    std::string dcc_dir(const Server* s = nullptr) const;  // dcc_dir, ~ expanded
    void dcc_cmd(Buffer* b, const std::string& args);
    void dccs_poll(const std::vector<pollfd>& fds, size_t from);  // their sockets from fds[from] on
    void dcc_tick(time_t now);  // rates, stalled downloads
    std::vector<Job> jobs;  // /exec, exec.cpp
    bool from_web = false;  // exec() called for the webchat: /exec needs exec_web
    void exec_cmd(Buffer* b, const std::string& args);
    void jobs_poll(const std::vector<pollfd>& fds, size_t from);  // their pipes from fds[from] on
    // [general] fifo: a named pipe whose lines run as if typed (fifo.cpp)
    int fifo_fd = -1;
    std::string fifo_path, fifo_buf;
    bool fifo_made = false;  // iSekur created the pipe: it removes it at exit
    bool fifo_skip = false;  // in a line too long to run: the rest of it, up to its newline, goes too
    void fifo_open();   // at start, from [general] fifo
    void fifo_close();  // at exit, or before a reopen
    void fifo_poll(const std::vector<pollfd>& fds, size_t k);  // its fd at fds[k]
    void fifo_line(const std::string& l);
    void job_read(Job& j);
    void job_line(Job& j, const std::string& raw);
    void e2e_cmd(Buffer* b, const std::string& args);  // e2e.cpp
    void e2e_pass(Buffer* q, const std::string& pass);
    void e2e_ctcp(Server* s, const std::string& nick, const std::string& verb, const std::string& arg);
    void e2e_note(Server* s, const std::string& nick, LK k, const std::string& text);
    void e2e_chan(Buffer* b, const std::string& pass);
    void e2e_keep(Server* s, bool now);

    // Lua plugins (src/plugin/): <config dir>/plugins/<name>.lua, loaded while [plugin.<name>] (or an
    // @net, @net/#chan override) says enabled = on. Last member: unloaded first, with the rest still there
    std::string plugin_dir() const;
    void plugins_sync();  // load the enabled ones, unload the rest
    bool show(Buffer* b, Line& l);  // the plugins' show event on a message: text is what they make of it (said keeps the original)
    void plugins_reshow();  // show again over every tab's scrollback: a plugin came, went or changed a setting
    void plugin_cmd(Buffer* b, const std::string& args);  // /plugin
    bool plugin_run(Buffer* b, const std::string& cmd, const std::string& args);  // a plugin's /command; false: none has it
    std::vector<std::array<std::string, 3>> plugin_commands() const;  // {command, usage, plugin} of the plugins that are on, for the suggestions
    // ev to every plugin on in s/target (s null: every loaded one); true: a handler returned true (hide the line)
    // what plugins ask for while an event is on (isekur.say, send, exec) waits until it is over: a /close there would take the tab
    // from under the message being shown, and an answer would come before its line. Not in "tick" and "command": nothing is halfway
    int emitting = 0;
    std::vector<std::function<void()>> later;
    void plugins_later();  // the main loop, after the servers' lines
    bool plugin_emit(const char* ev, const Server* s, const std::string& target, const PArgs& args = {}, std::string* text = nullptr,
                     std::vector<std::pair<std::string, std::string>>* menu = nullptr);  // text: a handler returning a string replaces it (show); menu: the {label, command} pairs handlers return (nickmenu)
    bool plugin_hooks(const char* ev, const Server* s, const std::string& target);  // a plugin on there handles ev
    // [plugin.name@net/#chan], then @net, then [plugin.name], then def; scope 'g' global only, 'n' up to the network
    std::string plugin_opt(const std::string& name, const std::string& key, const Server* s, const std::string& target,
                           const std::string& def, char scope = 'c') const;
    void plugins_poll();  // tick(): a finished catalog fetch (/plugin available|install|update)
    bool plugin_win = false;  // /plugin alone in the terminal: the TUI opens its plugin window
    std::vector<PluginInfo> plugin_info() const;  // the installed ones
    std::vector<CatalogRow> catalog_rows() const;  // the last fetched catalog
    std::vector<std::map<std::string, std::string>> catalog_cache;  // its index
    bool catalog_have = false;  // fetched at least once
    std::string catalog_err;    // the last fetch's error, "" if it worked
    // the windows' catalog: from <plugins>/.catalog.json while it's under 12h old; force (r, /plugin refresh): fetch now,
    // at most once a minute. Not forced: quiet, and after a failed fetch not again for 10 minutes
    void plugin_refresh(Buffer* b, bool force = false);
    time_t catalog_at = 0, catalog_tried = 0;  // when the cached index was fetched; the last fetch started (index only)
    bool plug_check = false;      // the daily check asked for the catalog: plugin_updates_note() once it's here
    void plugin_updates_check();  // check_updates, once a day: only with plugins installed, only tells
    void plugin_updates_note();   // the console line naming newer versions, each said once (kept in <plugins>/.catalog.told)
    void catalog_load();  // .catalog.json into catalog_cache, once
    std::vector<std::string> plugin_scopes() const;  // "", every network, every joined channel ("net/#chan"), every scope in the config
    // a plugin's key in that scope: as set exactly there ("" = not), or with what it falls back to (channel, network, global, def)
    std::string plugin_at(const std::string& name, const std::string& key, const std::string& scope) const;
    std::string plugin_eff(const std::string& name, const std::string& key, const std::string& scope, const std::string& def, char sc = 'c') const;
    std::shared_ptr<CatalogJob> catalog;  // while one runs
    bool quiet_add = false;  // a chathistory replay or a join's own replies (topic, names, modes): no activity or unread
    int plugin_depth = 0;  // plugin code running: /plugin is refused, nothing is unloaded
    std::vector<std::shared_ptr<Plugin>> plugins;
};

long long now_ms();
std::string b64(const std::string& s);
bool rank_ok(const Server* s, const std::string& pfx, char need);  // chanops.cpp
std::string unb64(const std::string& s);  // "" on bad input
std::string e2e_key(const std::string& pass, const std::string& salt);  // e2e.cpp
bool scrypt_rfc7914(const std::string& pass, const std::string& salt, uint32_t N, uint32_t r, uint32_t p, unsigned char* out, size_t outlen);  // e2e.cpp: LibreSSL has no EVP_PBE_scrypt
std::string e2e_seal(const std::string& key, const std::string& plain, const std::string& aad = "");  // b64(nonce|ct|tag)
bool e2e_open(const std::string& key, const std::string& sealed, std::string& plain, const std::string& aad = "");
// +iSE2 lines (e2e.cpp): the AAD names the sender. A query's is the sender's role, a channel's the channel and the nick;
// e2e_line_open reads an old "+iSE " line with old_aad (the channel name, or none)
std::string e2e_aad_q(bool from_initiator);
std::string e2e_aad_c(const std::string& chan, const std::string& sender);
bool e2e_line(const std::string& text);  // starts with +iSE or +iSE2
std::string e2e_line_seal(const std::string& key, const std::string& plain, const std::string& aad);
bool e2e_line_open(const std::string& key, const std::string& text, std::string& plain, const std::string& aad, const std::string& old_aad);
bool e2e_on(const Buffer* b);  // a 🔒 tab: an encrypted query, or a channel with a key
std::string fmt_time(time_t t, const std::string& fmt);
struct Day { time_t end; std::string name; };  // the local day a time is in: the midnight that ends it, "Thu 10 Dec"
Day day_of(time_t t);
std::string human_bytes(unsigned long long n);  // 512M, 3.2G
std::string fmt_dur(long secs);
std::string ban_kinds(const Server* s);  // chanops.cpp: the list modes this server has of "beIq" (bans, exceptions, invite exceptions, quiets)
long long parse_span(const std::string& w);  // config.cpp: 90 (minutes), 30m, 2h, 1d12h, 1w -> seconds; 0 when it isn't one
// config.cpp: an ignore entry "mask[,types][=epoch]" -> mask; until: 0 = for good; types: its letters, "pcntid" when none
// (p private, c channel, n notice, t CTCP, i invite, d DCC, j joins/parts/quits/nicks, k strip colors, x never ignore)
std::string ign_mask(const std::string& entry, time_t* until = nullptr, std::string* types = nullptr);
std::string ign_addr(const std::string& nick, const std::string& userhost, int type);  // mIRC's address types 0-9
std::string typing_text(const std::vector<std::string>& nicks);  // tui.cpp: the status bar's +typing segment  // tui.cpp: 3d4h22m, 47m12s, 9s
std::string status_info_json(const Core& c);  // tui.cpp: the status_info items for the webchat, [[[text, fg, bg], ...], ...]
std::string version_string();  // "iSekur 0.2 (v0.2-4-g686b410)"
std::string ctcp_version();    // the full CTCP VERSION reply, with the OS
std::vector<std::string> split(const std::string& s, char sep);
std::string after_words(const std::string& s, size_t n);
// an alias's body as the commands to run: $1..$9, $1-, $*, $nick, $channel, $server filled in (core.cpp)
std::vector<std::string> alias_expand(const std::string& body, const std::string& args, const std::string& nick,
                                      const std::string& chan, const std::string& net);  // the text after the first n words
std::vector<std::string> banner_lines(const Theme& t, bool mono = false, double shine = -99, int light = -1);  // the startup banner, theme colors or gray; light: 1 on a light background whatever the theme says
// typed: the lines /about types out (the tagline, the support channel)
std::vector<std::string> twitch_banner();  // twitch.cpp: a Twitch server tab's banner
void twitch_login(Server* s);  // PASS + Twitch CAPs on connect
bool twitch_user(Buffer* b, const Msg& m, Line& l);  // a message's Twitch tags; true: nick list changed
bool version_newer(const std::string& a, const std::string& b);  // a > b, dotted numbers, then commits: 0.6.3-34 > 0.6.3-9 > 0.6.3
std::string build_version(const std::string& build);  // git describe's "v0.6.3-34-g705cbbb" -> "0.6.3-34"; "" if it isn't one
std::string own_version();  // this one's
std::string build_label(const std::string& build, bool nightly);  // "NIGHTLY" or "DEV" for a build newer than its release, "" for a release
std::string build_label();  // this one's
std::string update_system();  // what the package for this system is called ("linux-x86_64": isekur-0.6.4-linux-x86_64.tar.gz), "" when there is none
std::vector<std::string> about_lines(const Theme& t, double shine = -99, bool web = false, std::vector<int>* typed = nullptr, const std::string& update = "", bool offer = false);  // /about: the banner + version, author, links; offer: to test the nightly
std::string login_name();  // the default nick: $USER, the account's name, or "isekur"
std::string fresh_config();  // the compiled-in template as a first config file
std::string default_config_path();  // $XDG_CONFIG_HOME or ~/.config, /isekur/isekur.conf
std::vector<std::string> fifo_lines(const std::string& s);  // a FIFO line with \n \xHH etc. decoded, split at each \n (fifo.cpp)
void mkdir_p(const std::string& path);  // 0700
// the settings' keys (core.cpp): scope 'g' [general] only, 'n' a network only, 'b' both (a network overrides [general])
struct KeyInfo { const char* key; const char* grp; char scope; };
const std::vector<KeyInfo>& setting_keys();
const KeyInfo* key_info(const std::string& key);                 // nullptr: not one iSekur knows
void log_prune(const std::string& dir, int keep);                // log_keep: delete rotated logs older than keep days
std::string log_export(const LogFile& f, const std::string& dir);  // a copy in dir, never over a file: its path, "" = failed (logs.cpp)
std::vector<LogFile> log_days(const std::string& dir);          // a folder's rotated <name>.YYYY-MM-DD.log (logs.cpp)
// [keys]: a spec is one key ("M-Right") or two in a row, as tmux's prefix ("C-b>d")
std::pair<std::string, std::string> chord_split(const std::string& spec);  // {"C-b", "d"}; a single key: {spec, ""}
std::string key_problem(const std::string& spec);  // why it can't be bound, "" = it can
std::string bad_value(const std::string& sec, const std::string& key, const std::string& v);  // why key can't take v, "" if it can
int keep_days(const std::string& v);                            // log_keep: "30", "30d", "2w", "6m", "1y" in days (0 = keep all); -1: not one
const char* key_unit(const std::string& key);                    // what a number key counts ("lines", "seconds"), "" if none
std::vector<std::pair<std::string, std::string>> conf_keys();   // iSekur.conf.example's [section] keys, commented or not
bool server_name_ok(const std::string& n);  // letters, digits, . _ -
// what the command line connects to: irc://host[:port][/#chan,...], ircs:// (TLS), or just host[:port]
struct IrcTarget { std::string host, port; bool tls = false; std::vector<std::string> chans; };
bool parse_irc_target(const std::string& arg, IrcTarget& t);  // false: not an address iSekur can use
std::string new_server_name(const std::string& line);  // the name /server <line> gives a new network ("" with no address)
std::vector<std::string> conf_check(const std::string& path);  // the config's problems, "line N: ..." (none: fine); only reads
bool cfg_secret_opens(const std::string& path, const std::string& enc);  // an "enc:" value secret.key next to path decrypts
bool is_on(const std::string& v);  // on, true, yes, 1
std::string safe_name(const std::string& n);  // network name -> safe log file name
bool parse_log_line(const std::string& s, Line& l);
// /logs (logs.cpp): a file back into Lines (joins, parts... their own kinds again); cut: only its last 32 MB
std::vector<Line> log_read(const std::string& path, bool* cut = nullptr);
LogQuery log_query(const std::string& q, bool events = true);  // words, "a phrase", nick:alice
bool log_match(const Line& l, const LogQuery& q);
std::vector<LogHit> log_search(const std::vector<LogFile>& files, const std::vector<size_t>& which, const LogQuery& q,
                               size_t max, bool* more = nullptr);
std::string log_fmt(const Line& l);  // a Line as one log row
// perform: "/cmd a && /cmd b" in memory and /set, one perform = line per command in the file (config.cpp)
std::vector<std::string> perform_lines(const std::string& v);
std::string perform_join(const std::vector<std::string>& v);
bool perform_secret(const std::string& v);  // a line with a password in it (a login, ident, /oper)
bool umode_adds(const std::string& modes, char m);  // "+i-w+x" adds x
std::string perform_show(const std::string& v);  // the same with the passwords in it as ********
bool has_spoiler(const std::string& text);  // some text in a mIRC color on the same color (what /spoiler sends)
std::string raw_redact(const std::string& line);  // /rawlog: a line with its password or SASL payload blanked
