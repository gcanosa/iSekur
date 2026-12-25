// The *snotices tab: an IRC server's notices to its operators ("*** Notice -- Client connecting: bob (b@h) [ip] {users}") told
// apart, so the screens can draw each as a kind (CONNECT, OPER, LINK...) in the theme's colors, its nick to right click, and
// the ones to act on as highlights. Worked out when a line is drawn: the tab, the log and plugins keep the server's own text.
// SekurIRCd's wording, and the lines UnrealIRCd and others word alike; anything else is shown whole, as NOTICE
#include <algorithm>
#include <cstring>
#include "core.h"

static bool starts(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
static bool nick_like(const std::string& s) { return !s.empty() && s.find_first_of(" .,:!@[(\"'") == std::string::npos; }

// " (user@host) [reason] [ip]" after the nick at `at`: false when it isn't worded so
static bool client(Snote& n, const std::string& t, size_t at, bool exits, const std::string& where) {
    size_t a = t.find(" (", at), z = a == std::string::npos ? a : t.find(')', a);
    if (z == std::string::npos || t.substr(at, a - at).find(' ') != std::string::npos) return false;
    std::string uh = t.substr(a + 2, z - a - 2), tail = z + 2 < t.size() ? t.substr(z + 2) : "", ip, why;
    size_t m = uh.find('@');
    if (m == std::string::npos || a == at) return false;
    n.nick = t.substr(at, a - at), n.host = uh.substr(m + 1);
    if (size_t b = tail.rfind("] ["); exits && !tail.empty() && tail[0] == '[' && tail.back() == ']' && b != std::string::npos)
        why = tail.substr(1, b - 1), ip = tail.substr(b + 3, tail.size() - b - 4), tail.clear();  // a reason may have brackets of its own
    else if (size_t e = tail.find(']'); !tail.empty() && tail[0] == '[' && e != std::string::npos) {
        ip = tail.substr(1, e - 1), tail = e + 2 < tail.size() ? tail.substr(e + 2) : "";
        if (exits && tail.size() > 1 && tail[0] == '(' && tail.back() == ')') why = tail.substr(1, tail.size() - 2), tail.clear();
    }
    if (tail == "{users}") tail.clear();  // everyone's class
    n.parts = {{'n', n.nick}};
    auto add = [&](char role, const std::string& s) { if (!s.empty()) n.parts.push_back({'t', "  "}), n.parts.push_back({role, s}); };
    add('r', why), add('d', uh);
    if (ip != n.host) add('d', ip);
    if (!where.empty()) add('d', "at " + where);
    add('t', tail);
    return true;
}

Snote snote_parse(const Line& l) {
    Snote n;
    std::string t = mirc_strip(l.said.empty() ? l.text : l.said), from, more;
    if (l.kind == LK::INFO) {
        size_t e = t.size() > 1 && t[0] == '!' ? t.find("! ", 1) : std::string::npos;
        if (e == std::string::npos) return n.label = "--", n.cls = 'v', n.parts = {{'t', t}}, n;  // iSekur's own: "--- end of log history ---"
        n.label = "WALLOPS", n.cls = 'o';
        std::string who = t.substr(1, e - 1);
        if (nick_like(who)) n.nick = who;
        n.parts = {{n.nick.empty() ? 'd' : 'n', who}, {'t', "  " + t.substr(e + 2)}};
        return n;
    }
    for (const char* p : {"*** Notice -- ", "*** "})
        if (starts(t, p)) { t.erase(0, strlen(p)); break; }
    if (size_t e = t.find("] "); t[0] == '[' && e != std::string::npos && t.find('.') < e && t.find(' ') > e)  // "[leaf.example] ...": another server's
        from = t.substr(0, e + 1), t.erase(0, e + 2);

    if (size_t e = t.rfind(" (+"); e != std::string::npos && t.find("suppressed)", e) != std::string::npos) more = t.substr(e), t.erase(e);  // the server's flood guard

    auto is = [&](const char* label, char cls, bool alert = false) { n.label = label, n.cls = cls, n.alert = alert; };
    auto person = [&](size_t at, size_t len) {  // the nick in the sentence: drawn as one, with its menu
        std::string who = t.substr(at, len);
        if (!nick_like(who)) return;
        n.nick = who;
        n.parts = {{'t', t.substr(0, at)}, {'n', who}, {'t', t.substr(at + len)}};
    };
    bool in = starts(t, "Client connecting") || starts(t, "Client reattached"), out = starts(t, "Client exiting") || starts(t, "Client detached");
    if (in || out) {
        is(starts(t, "Client re") ? "ATTACH" : starts(t, "Client de") ? "DETACH" : in ? "CONNECT" : "EXIT", in ? 'c' : 'q');
        size_t c = t.find(": "), at = t.find(" at ");
        std::string where = at < c && c != std::string::npos ? t.substr(at + 4, c - at - 4) : "";
        if (c != std::string::npos) client(n, t, c + 2, out, where);
    } else if (starts(t, "Rejected connection")) is("REJECT", 'k');
    else if (starts(t, "Received KILL message for ")) {
        is("KILL", 'k');
        size_t a = 26;
        person(a, t.find_first_of(".! ", a) - a);
    } else if (starts(t, "Failed OPER attempt by ")) {
        is("OPER", 'o', true);
        size_t a = 23, e = t.find_first_of(" !", a), h = t.find('@', a);
        person(a, (e == std::string::npos ? t.size() : e) - a);
        if (h != std::string::npos) n.host = t.substr(h + 1, t.find_first_of(") ]", h) - h - 1);
    } else if (starts(t, "Netsplit")) is("LINK", 'l', true);
    else if (starts(t, "Link with ") || starts(t, "Closed link") || starts(t, "Services link") || starts(t, "Refused ") || starts(t, "Nick collision on service") || starts(t, "Server ")) {
        if (starts(t, "Server restarting") || starts(t, "Server terminating")) is("SERVER", 'v', true);
        else is("LINK", 'l', !starts(t, "Server ") && t.find(" established") == std::string::npos && t.find(" -- compatible") == std::string::npos && !starts(t, "Closed link"));
    } else if (starts(t, "DEFCON")) is("DEFCON", 'k', true);
    else if (starts(t, "New-user limit")) is("LIMIT", 'k', t.find("more than ") != std::string::npos);
    else if (starts(t, "Spam: ")) {
        is("SPAM", 's');
        size_t e = t.find_first_of("! ", 6);
        if (e != std::string::npos && t[e] == '!') person(6, e - 6);
        if (size_t h = t.find('@', 6), z = t.find(' ', 6); !n.nick.empty() && h < z && z != std::string::npos) n.host = t.substr(h + 1, z - h - 1);
    } else if (starts(t, "Expiring ")) is("BAN", 'k');
    else if (starts(t, "Rehash")) is("SERVER", 'v', t.substr(0, t.find(':')).find(" failed") != std::string::npos);
    else if (size_t e = t.find(' '); e != std::string::npos) {  // "<who> did this": by the words right after the name, never what follows (it may be a user's)
        std::string did = t.substr(e + 1), what = did.substr(0, did.find('\''));
        bool adds = starts(did, "added ") || starts(did, "removed ");
        if (starts(did, "is rehashing")) is("SERVER", 'v'), person(0, e);
        else if (starts(did, "set DEFCON") || (starts(did, "on ") && did.find(" set DEFCON to ") != std::string::npos)) is("DEFCON", 'k', true), person(0, e);
        else if (starts(did, "is now an IRC operator") || starts(did, "is now an operator") || starts(did, "used ") || starts(did, "sent a global notice") || starts(did, "cleared their ") ||
                 starts(did, "set own ") || starts(did, "activated ")) is("OPER", 'o'), person(0, e);
        else if (adds && did.substr(0, did.find(':')).find("spam filter") != std::string::npos) is("SPAM", 's'), person(0, e);
        else if (adds && (what.find("-Line") != std::string::npos || what.find("-line") != std::string::npos || what.find("LINE") != std::string::npos || what.find("RESV") != std::string::npos))
            is("BAN", 'k');  // the setter may be the server's own protection: not a nick
        else if (adds) is("OPER", 'o'), person(0, e);
    }
    if (n.label.empty()) is("NOTICE", 'v');
    if (n.parts.empty()) n.parts = {{'t', t}};
    if (!more.empty()) n.parts.push_back({'d', more});
    if (!from.empty()) n.parts.insert(n.parts.begin(), {'d', from + " "});
    return n;
}

// a kind's color, one the theme already uses for the like in the chat (web/index.html has the same list, .snl)
Style snote_style(const Theme& t, const Snote& n) {
    if (n.alert) return t.get("hilight");
    const char* k = n.cls == 'c' ? "join" : n.cls == 'q' ? (t.el.count("quit") ? "quit" : "part") : n.cls == 'k' ? "error" : n.cls == 'l' ? "info" : n.cls == 's' ? "action" : n.cls == 'o' ? "notice" : "event";
    return t.get(t.el.count(k) ? k : "info");
}

// the newest notice about this nick says where it is from: what the menu's G-line bans
std::string snote_host(const Buffer* b, const std::string& nick) {
    for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
        if (it->badge_kind == 's')
            if (Snote n = snote_parse(*it); !n.host.empty() && irc_lower(n.nick) == irc_lower(nick)) return n.host;
    return "";
}
bool snote_nick(const Buffer* b, const std::string& w) {
    return b->name == "*snotices" && !w.empty() && std::any_of(b->lines.begin(), b->lines.end(), [&](auto& l) { return l.badge_kind == 's' && snote_parse(l).nick == w; });
}
