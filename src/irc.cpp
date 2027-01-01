// IRC protocol: parsing, connection lifecycle, CAP/SASL, message handling.
#include <algorithm>
#include <cstring>
#include <fnmatch.h>
#include <sys/stat.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sstream>
#include "core.h"

static const char* WANT_CAPS[] = {
    "multi-prefix", "away-notify", "account-notify", "extended-join", "chghost",
    "echo-message", "batch", "server-time", "message-tags", "userhost-in-names",
    "invite-notify", "setname", "cap-notify", "account-tag", "sasl", "draft/chathistory",
    "draft/event-playback", "labeled-response", "draft/multiline", "extended-monitor", "draft/read-marker", "draft/message-redaction",
    "draft/channel-rename", "draft/account-registration", "standard-replies", "draft/pre-away",
    "draft/metadata-2",  // pictures: only with avatars on; on soju, its blocked nicks: only with bouncer_ignores on
    "causal.agency/passive",  // pounce, our own BNC: only with the network's bouncer_passive on
    "no-implicit-names", "draft/no-implicit-names",  // only with the network's no_implicit_names on: the nick list needs NAMES
    // not asked for: sts (never requested, only read)
    // ZNC: other clients' messages (self-message), backlog on request (playback, see 001),
    // and the pre-IRCv3 names of server-time and batch that ZNC 1.6 still offers
    "znc.in/self-message", "znc.in/playback", "znc.in/server-time-iso", "znc.in/batch"};

// ---- parsing ---------------------------------------------------------------
const std::string& Msg::p(size_t i) const {
    static const std::string empty;
    return i < params.size() ? params[i] : empty;
}

static std::string unescape_tag(const std::string& v) {
    std::string o;
    for (size_t i = 0; i < v.size(); i++) {
        if (v[i] != '\\') { o += v[i]; continue; }
        if (++i >= v.size()) break;
        char c = v[i];
        o += c == ':' ? ';' : c == 's' ? ' ' : c == 'r' ? '\r' : c == 'n' ? '\n' : c;
    }
    return o;
}

bool irc_parse(const std::string& line, Msg& m) {
    m = Msg{};
    size_t i = 0, n = line.size();
    auto word = [&]() {
        size_t sp = line.find(' ', i);
        if (sp == std::string::npos) sp = n;
        std::string w = line.substr(i, sp - i);
        i = sp;
        while (i < n && line[i] == ' ') i++;
        return w;
    };
    if (i < n && line[i] == '@') {
        i++;
        for (auto& t : split(word(), ';')) {
            size_t eq = t.find('=');
            if (eq == std::string::npos) m.tags[t] = "";
            else m.tags[t.substr(0, eq)] = unescape_tag(t.substr(eq + 1));
        }
    }
    if (i < n && line[i] == ':') {
        i++;
        m.prefix = word();
        m.nick = m.prefix.substr(0, m.prefix.find('!'));
    }
    m.cmd = word();
    for (auto& c : m.cmd) c = (char)toupper((unsigned char)c);
    while (i < n) {
        if (line[i] == ':') { m.params.push_back(line.substr(i + 1)); break; }
        m.params.push_back(word());
    }
    return !m.cmd.empty();
}

std::string irc_lower(const std::string& s, int cm) {
    std::string o = s;
    char top = cm == 1 ? 'Z' : ']';  // ascii: A-Z only; rfc1459s: also []\ -> {}|
    for (auto& c : o) {
        if (c >= 'A' && c <= top) c = (char)(c + 32);
        else if (c == '~' && cm == 0) c = '^';  // strict-rfc1459 leaves ~ alone
    }
    return o;
}

std::string escape_tag(const std::string& v) {
    std::string o;
    for (char c : v) o += c == ';' ? "\\:" : c == ' ' ? "\\s" : c == '\\' ? "\\\\" : c == '\r' ? "\\r" : c == '\n' ? "\\n" : std::string(1, c);
    return o;
}

// a short quote of a line for replies and reactions: no colors, no reply arrow of its own, 40 characters
std::string reply_snippet(const std::string& text) {
    std::string t = text;
    if (t.rfind("\x02[only ", 0) == 0 || t.rfind("[only ", 0) == 0)  // the channel-context marker isn't what was said
        if (size_t e = t.find(' ', t.find("[only ") + 6); e != std::string::npos) t.erase(0, e + 1);
    if (t.rfind("\x1d\x03" "14\xe2\x86\xaa", 0) == 0) {  // our "↪ nick: ..." prefix
        size_t e = t.find("\x0f ");
        if (e != std::string::npos) t = t.substr(e + 2);
    }
    t = mirc_strip(t);
    size_t i = 0, n = 0;
    while (i < t.size() && n < 40) utf8_next(t, i), n++;
    return "\u201c" + t.substr(0, i) + (i < t.size() ? "\u2026" : "") + "\u201d";
}

std::string iso_utc(time_t t, const char* frac) {  // 2024-01-02T03:04:05 + frac
    char out[40] = "";
    tm g{};
    if (gmtime_r(&t, &g)) strftime(out, sizeof out, "%Y-%m-%dT%H:%M:%S", &g);
    return out + std::string(frac);
}

time_t parse_server_time(const std::string& iso) {
    tm t{};
    if (!strptime(iso.c_str(), "%Y-%m-%dT%H:%M:%S", &t)) return 0;
    return timegm(&t);
}

// ---- Server helpers --------------------------------------------------------
static std::string wire(const std::string& line, bool utf8only, const std::string& enc) {
    std::string l = line;
    for (auto& c : l)
        if (c == '\r' || c == '\n' || c == '\0') c = ' ';  // no command injection
    if (!enc.empty()) l = to_legacy(l, enc);  // a legacy network: its bytes; UTF8ONLY is its server's business
    else if (utf8only) {  // UTF8ONLY in 005: invalid bytes (a Latin-1 paste or terminal) go out as their Latin-1 letters
        std::string u;  // ponytail: a re-encoded byte grows to two, past 512 only for a line already at the limit
        for (size_t i = 0; i < l.size();) utf8_put(u, utf8_next(l, i));
        l.swap(u);
    }
    return l + "\r\n";
}

void Server::send_now(const std::string& line) {
    if (raw_hook) raw_hook("\xe2\x86\x92", line);  // →
    if (tap) tap(this, true, line);
    conn.out += wire(line, isupport.count("UTF8ONLY"), cfg.encoding);
}

void Server::send(const std::string& line, bool bulk) {
    std::string l = line;
    bool own = bulk;
    for (const char* q : {"MARKREAD ", "CHATHISTORY ", "MONITOR ", "ISON "}) own |= l.rfind(q, 0) == 0;
    wrote += !own;
    // an AWAY of our own (autoaway, /away, /back) replaces the pre-away AWAY *: attaching mustn't clear it
    if (pre_away && l.rfind("AWAY", 0) == 0 && l != "AWAY *") pre_away = false;
    if (std::string w = irc_lower(l.substr(0, 6)); label_buf && (w == "names" || w == "names ")) {
        auto a = split(l, ' ');
        for (auto& c : split(a.size() > 1 ? a[1] : "*", ',')) names_asked.insert(lower(c));
    }
    // labeled-response: what a typed command makes the server say comes back with its label (its tab)
    if (label_buf && caps.count("labeled-response") && !l.empty() && l[0] != '@' && l.rfind("BATCH ", 0) && l.rfind("QUIT", 0)) {
        std::string id = "i" + std::to_string(label_next++);
        labels[id] = label_buf;
        if (labels.size() > 200) labels.erase(labels.begin());  // ponytail: an unanswered one goes eventually, not the oldest first
        l = "@label=" + id + " " + l;
    }
    if (state != SS::CONNECTED || flood_ms <= 0) { send_now(l); return; }
    if (raw_hook) raw_hook("\xe2\x86\x92", l);  // ponytail: logged when queued, not when the flood limit lets it out
    if (tap) tap(this, true, l);
    (bulk ? bulkq : sendq).push_back(wire(l, isupport.count("UTF8ONLY"), cfg.encoding));
    drain(now_ms());
}

int Server::drain(long long now) {
    if (sendq.empty() && bulkq.empty()) return -1;
    tokens = std::min<double>(flood_burst, tokens + (double)(now - tokens_at) / flood_ms);
    tokens_at = now;
    double keep = flood_burst > 1 ? 1 : 0;  // the sync leaves one line of the burst for what's typed next
    while (!sendq.empty() && tokens >= 1) conn.out += sendq.front(), sendq.pop_front(), tokens -= 1;
    while (sendq.empty() && !bulkq.empty() && tokens >= 1 + keep) conn.out += bulkq.front(), bulkq.pop_front(), tokens -= 1;
    if (sendq.empty() && bulkq.empty()) return -1;
    return (int)(((sendq.empty() ? 1 + keep : 1) - tokens) * flood_ms) + 1;
}

int Core::drain() {
    int wait = 1000;
    long long now = now_ms();
    if (!hist_saved) hist_saved = now;
    else if (now - hist_saved > 5 * 60 * 1000) save_history();  // a crash loses 5 minutes, not the session
    for (auto& s : servers) {
        int w = s->drain(now);
        if (w >= 0) wait = std::min(wait, w);
    }
    return wait;
}

std::string Core::ignore_types(const Server* s, const std::string& prefix) const {
    if (prefix.find('!') == std::string::npos) return "";  // servers are never ignored
    std::string who = irc_lower(prefix), out = s->blocked.count(s->lower(prefix.substr(0, prefix.find('!')))) ? "pcntid" : "", types;
    time_t now = time(nullptr), until;
    for (const char* sec : {"server", "general"})  // general: /ignore -w, every network
        for (auto& e : split(ini_get(cfg, *sec == 's' ? "server." + s->cfg.name : "general", "ignore"), ' ')) {
            std::string mask = ign_mask(e, &until, &types);
            if ((!until || until > now) && fnmatch(irc_lower(mask).c_str(), who.c_str(), 0) == 0) {
                if (types.find('x') != std::string::npos) return "";  // an exception wins over any ignore
                out += types;
            }
        }
    return out;
}

bool Core::ignore_drops(const Server* s, const Msg& m, bool* strip) const {
    if ((m.cmd != "PRIVMSG" && m.cmd != "NOTICE" && m.cmd != "INVITE" && m.cmd != "TAGMSG") || s->lower(m.nick) == s->lower(s->nick)) return false;
    std::string it = ignore_types(s, m.prefix);
    if (it.empty()) return false;
    std::string tgt = m.p(0);  // @#chan: still the channel
    while (tgt.size() > 1 && s->prefix_chars.find(tgt[0]) != std::string::npos && s->is_chan(tgt.substr(1))) tgt.erase(0, 1);
    const std::string& text = m.p(1);
    bool ctcp = m.cmd != "INVITE" && m.cmd != "TAGMSG" && text.size() > 1 && text[0] == '\x01' && text.rfind("\x01" "ACTION", 0) != 0;
    char t = m.cmd == "INVITE"          ? 'i'
             : ctcp                     ? (text.rfind("\x01" "DCC ", 0) == 0 ? 'd' : 't')
             : m.cmd == "NOTICE"        ? 'n'
             : s->is_chan(tgt)          ? 'c'
                                        : 'p';
    if (it.find(t) != std::string::npos) return true;  // a CTCP too: ignored users get no replies either
    if (strip) *strip = it.find('k') != std::string::npos && !ctcp && m.params.size() > 1;
    return false;
}

bool Server::tag_ok(const std::string& tag) const {
    if (!caps.count("message-tags")) return false;
    auto it = isupport.find("CLIENTTAGDENY");  // "*,-typing": all but typing; "draft/react": just that
    auto base = [](std::string t) {            // "+draft/react", "react": the same tag
        if (!t.empty() && t[0] == '+') t.erase(0, 1);
        return t.rfind("draft/", 0) == 0 ? t.substr(6) : t;
    };
    bool ok = true;
    if (it != isupport.end())
        for (auto& t : split(it->second, ',')) {
            if (t == "*") ok = false;
            else if (base(t[0] == '-' ? t.substr(1) : t) == base(tag)) ok = t[0] == '-';
        }
    return ok;
}

bool Server::is_chan(const std::string& t) const {
    return !t.empty() && chantypes.find(t[0]) != std::string::npos;
}

int Server::prefix_rank(const std::string& pfx) const {
    if (pfx.empty()) return (int)prefix_chars.size();
    size_t r = prefix_chars.find(pfx[0]);
    return r == std::string::npos ? (int)prefix_chars.size() : (int)r;
}

// ---- base64 / SASL ---------------------------------------------------------
static std::string hmac256(const std::string& key, const std::string& data) {
    unsigned char out[32];
    unsigned int len = sizeof out;
    HMAC(EVP_sha256(), key.data(), (int)key.size(), (const unsigned char*)data.data(),
         data.size(), out, &len);
    return std::string((char*)out, len);
}

static void send_auth(Server* s, const std::string& payload) {
    std::string e = b64(payload);
    for (size_t i = 0; i < e.size(); i += 400) s->send("AUTHENTICATE " + e.substr(i, 400));
    if (e.empty() || e.size() % 400 == 0) s->send("AUTHENTICATE +");
}

// sasl_mech set: that one (a server that lacks it says so with 908). Otherwise PLAIN, or EXTERNAL with only a cert;
// when CAP LS 302 lists the server's mechanisms (sasl=PLAIN,EXTERNAL) and ours isn't there, another one we can do
std::string sasl_mech(Server* s) {
    if (!s->cfg.sasl_mech.empty()) return s->cfg.sasl_mech;
    bool user = !s->cfg.sasl_user.empty(), cert = !s->cfg.cert.empty();
    std::string mech = !user && cert ? "EXTERNAL" : "PLAIN";
    auto v = s->cap_vals.find("sasl");
    if (v == s->cap_vals.end() || v->second.empty()) return mech;
    auto offered = split(v->second, ',');
    auto has = [&](const char* x) { return std::find(offered.begin(), offered.end(), x) != offered.end(); };
    if (has(mech.c_str())) return mech;
    if (user && has("SCRAM-SHA-256")) return "SCRAM-SHA-256";
    if (cert && has("EXTERNAL")) return "EXTERNAL";
    return mech;
}

bool sasl_wanted(Server* s) {
    return s->cfg.auto_identify && (!s->cfg.sasl_user.empty() || !s->cfg.cert.empty());
}

// Starts the SASL login: while connecting, and later too (a CAP NEW sasl after services came back, /auth)
void sasl_begin(Server* s) {
    s->sasl_step = 0;
    s->send("AUTHENTICATE " + sasl_mech(s));
}

static void cap_end(Server* s) {
    if (s->cap_done) return;
    // soju: which of the bouncer's networks this connection is for, after SASL and before registration ends
    if (!s->cfg.netid.empty() && s->caps.count("soju.im/bouncer-networks")) s->send("BOUNCER BIND " + s->cfg.netid);
    s->send("CAP END"), s->cap_done = true;
}

// One AUTHENTICATE step. Server payloads here are short; ponytail: no
// reassembly of >400-byte server chunks.
static void sasl_step(Core& c, Server* s, const std::string& data) {
    std::string mech = sasl_mech(s);
    if (mech == "EXTERNAL") { s->send("AUTHENTICATE +"); return; }
    const std::string& u = s->cfg.sasl_user;
    if (mech == "PLAIN") { send_auth(s, u + '\0' + u + '\0' + s->cfg.sasl_pass); return; }
    // SCRAM-SHA-256 (RFC 5802/7677)
    if (s->sasl_step == 0) {
        unsigned char rnd[18];
        RAND_bytes(rnd, sizeof rnd);
        std::string name;
        for (char ch : u) name += ch == ',' ? "=2C" : ch == '=' ? "=3D" : std::string(1, ch);
        s->scram_bare = "n=" + name + ",r=" + b64(std::string((char*)rnd, sizeof rnd));
        s->sasl_step = 1;
        send_auth(s, "n,," + s->scram_bare);
        return;
    }
    std::string msg = unb64(data);
    if (s->sasl_step == 1) {
        std::string nonce, salt, cnonce = s->scram_bare.substr(s->scram_bare.find(",r=") + 3);
        int iter = 0;
        for (auto& kv : split(msg, ',')) {
            if (kv.rfind("r=", 0) == 0) nonce = kv.substr(2);
            else if (kv.rfind("s=", 0) == 0) salt = unb64(kv.substr(2));
            else if (kv.rfind("i=", 0) == 0) iter = atoi(kv.c_str() + 2);
        }
        if (nonce.rfind(cnonce, 0) != 0 || salt.empty() || iter < 1 || iter > 1000000) {
            c.print(s->status, LK::ERROR, "SASL: bad SCRAM server message");
            s->send("AUTHENTICATE *");
            return;
        }
        unsigned char sp[32];
        PKCS5_PBKDF2_HMAC(s->cfg.sasl_pass.data(), (int)s->cfg.sasl_pass.size(),
                          (const unsigned char*)salt.data(), (int)salt.size(), iter,
                          EVP_sha256(), 32, sp);
        std::string salted((char*)sp, 32);
        std::string ckey = hmac256(salted, "Client Key");
        unsigned char stored[32];
        SHA256((const unsigned char*)ckey.data(), ckey.size(), stored);
        std::string final_wo = "c=biws,r=" + nonce;
        std::string auth = s->scram_bare + "," + msg + "," + final_wo;
        std::string csig = hmac256(std::string((char*)stored, 32), auth);
        std::string proof = ckey;
        for (size_t i = 0; i < proof.size(); i++) proof[i] ^= csig[i];
        s->scram_sig = b64(hmac256(hmac256(salted, "Server Key"), auth));
        s->sasl_step = 2;
        send_auth(s, final_wo + ",p=" + b64(proof));
        return;
    }
    if (msg != "v=" + s->scram_sig) {
        c.print(s->status, LK::ERROR, "SASL: server signature mismatch, aborting");
        s->send("AUTHENTICATE *");
        return;
    }
    s->send("AUTHENTICATE +");
}

// ---- lifecycle -------------------------------------------------------------
void Core::connect(Server* s) {
    s->conn.close();
    s->user_quit = false;
    s->caps.clear(), s->caps_ls.clear();
    s->sasl_step = 0, s->cap_done = false, s->sasl_ok = false, s->nick_tries = 0, s->whois.clear(), s->who.clear(), s->list.clear(), s->listing = false;
    s->away = s->pre_away = false;
    s->account.clear(), s->keep.clear(), s->keep_try = s->keep_at = 0, s->keep_offered = false;
    s->bouncer_seen.clear(), s->bouncer_added.clear();
    if (!s->hist_since) s->hist_since = newest_chat(s);
    s->status->sync_until = time(nullptr) + 5;  // the handshake's own lines (hostname lookup, CAP) aren't activity either
    s->typed_at = 0;  // what was typed on the last connection (a /disconnect) gets none of this one's replies (221)
    s->hist_batches.clear(), s->cap_vals.clear(), s->isupport.clear(), s->casemap = 0;
    s->labels.clear(), s->batch_labels.clear(), s->multi.clear(), s->splits.clear(), s->who_auto.clear(), s->names_asked.clear(), s->names_got.clear();
    s->avatars.clear(), s->av_sent.clear(), s->av_ask.clear(), s->av_sync.clear(), s->blocked.clear(), s->blocks = false;
    s->online.clear(), s->ison_at = 0, s->ison_wait = 0, s->typing_sent.clear(), s->motd_done = false, s->markread_off = false;
    s->inbuf.clear(), s->umodes.clear(), s->sendq.clear(), s->bulkq.clear(), s->kb_wait.clear();
    s->tokens = s->flood_burst, s->tokens_at = now_ms();
    s->nick = s->last_nick.empty() ? s->cfg.nick : s->last_nick;
    s->last_rx = time(nullptr);
    s->reconnect_at = 0;
    int tls = s->cfg.tls ? (s->cfg.tls_verify ? 1 : 2) : 0, port = s->cfg.port;
    std::string why;
    // STS: a server that asked for TLS gets TLS, verified, on its port: now (the upgrade) or until the policy runs out
    auto pol = sts.find(irc_lower(s->cfg.host));
    if (pol != sts.end() && pol->second.second <= time(nullptr)) sts.erase(pol), sts_save(), pol = sts.end();
    if (!s->cfg.tls && !s->twitch() && s->cfg.ws.empty()) {  // STS is for plain IRC ports: a ws:// server has none
        if (s->sts_port) tls = 1, port = s->sts_port, why = ", STS";
        else if (pol != sts.end()) tls = 1, port = pol->second.first, why = ", STS policy";
    }
    s->conn.px = {};
    s->conn.ws = s->cfg.ws;
    s->conn.ws_proto = s->cfg.ws_proto;
    s->conn.vhost = s->cfg.vhost;
    s->conn.family = s->cfg.ipv == 4 ? AF_INET : s->cfg.ipv == 6 ? AF_INET6 : AF_UNSPEC;
    plugin_emit("connect", s, "");  // a proxy plugin calls isekur.proxy(srv, url) here
    if (s->cfg.noproxy) s->conn.px = {};
    std::string how = tls ? "TLS" + why : "";
    if (s->cfg.ipv) how += (how.empty() ? "IPv" : ", IPv") + std::to_string(s->cfg.ipv) + " only";
    if (!s->cfg.cap) how += (how.empty() ? "" : ", ") + std::string("no CAP");
    if (!s->cfg.ws.empty()) how += (how.empty() ? "WebSocket " : ", WebSocket ") + s->cfg.ws +
                                          (s->cfg.ws_proto == 1 ? " text" : s->cfg.ws_proto == 2 ? " binary" : "");
    run_log(s->cfg.name + ": connecting to " + s->cfg.host + ":" + std::to_string(port));
    print(s->status, LK::INFO,
          "Connecting to " + s->cfg.host + ":" + std::to_string(port) + (how.empty() ? "" : " (" + how + ")") +
              (s->conn.px.kind ? " via " + proxy_desc(s->conn.px) : "") + (s->cfg.vhost.empty() ? "" : " from " + s->cfg.vhost));
    if (!s->conn.connect(s->cfg.host, port, tls, s->cfg.cert, s->cfg.key)) {
        s->state = SS::CONNECTING;  // so disconnect() schedules a retry
        disconnect(s, s->conn.err);
        return;
    }
    if (!s->cfg.encoding.empty() && !legacy_charset_ok(s->cfg.encoding)) {
        print(s->status, LK::ERROR, "encoding " + s->cfg.encoding + " isn't one iSekur can convert: UTF-8 instead");
        s->cfg.encoding.clear();
    }
    s->state = SS::CONNECTING;
    if (s->twitch()) twitch_login(s);  // twitch.cpp
    else {
        // bouncers: ZNC "user/network:pass", soju "user/network" in user or SASL
        const std::string& pw = s->cfg.pass;
        if (!pw.empty()) s->send("PASS " + std::string(pw[0] == ':' || pw.find(' ') != std::string::npos ? ":" : "") + pw);
        if (s->cfg.cap) s->send("CAP LS 302");
        else {
            s->cap_done = true;  // nothing to end
            if (sasl_wanted(s)) info_note(s->status, "cap is off, so SASL isn't tried: /server " + s->cfg.name + " -cap turns it back on");
        }
    }
    s->send("NICK " + s->nick);
    // a space in the user makes extra USER parameters: ngIRCd answers 461 and never registers you; a ';' is a
    // comment glued to the value ("Ident; the ident part"), never part of an ident
    std::string ident = s->cfg.user.substr(0, s->cfg.user.find_first_of(" \t;"));
    s->send("USER " + (ident.empty() ? s->nick : ident) + " 0 * :" + s->cfg.realname);
    notify(Ev::BUFFER, s->status);
}

void Core::disconnect(Server* s, const std::string& why) {
    if (s->state == SS::DISCONNECTED) return;
    s->conn.close();
    if (s->state == SS::CONNECTED) s->hist_since = s->last_rx;
    s->state = SS::DISCONNECTED;
    for (auto& b : bufs) {
        if (b->srv != s || (b->type != BT::CHANNEL && b->typing.empty())) continue;
        b->typing.clear();  // tick() only expires it while connected
        if (b->type == BT::CHANNEL) b->joined = false, b->nicks.clear();
        notify(Ev::BUFFER, b.get());
    }
    if (s->user_quit) {
        print(s->status, LK::INFO, "Disconnected" + (why.empty() ? "" : ": " + why));
    } else {
        s->backoff = s->backoff ? std::min(s->backoff * 2, 300) : 5;
        s->reconnect_at = time(nullptr) + s->backoff;
        print(s->status, LK::ERROR,
              "Disconnected: " + why + " (reconnecting in " + std::to_string(s->backoff) + "s)");
    }
    run_log(s->cfg.name + ": disconnected" + (why.empty() ? "" : ": " + why) +
            (s->user_quit ? "" : " (reconnecting in " + std::to_string(s->backoff) + "s)"));
    notify(Ev::BUFFER, s->status);
}

bool Core::rx_backlog(const Server* s) { return s->inbuf.find('\n') != std::string::npos || s->conn.pending(); }

void Core::on_readable(Server* s, short rev, long long until) {
    s->conn.in_cap = 1 << 19;  // a backlog this big: stop reading, the kernel holds the rest (under the 1MB flood cut)
    bool ok = s->conn.pump(rev, s->inbuf);
    if (s->state == SS::CONNECTING && s->conn.st == Conn::OPEN) s->state = SS::REGISTERING;
    // one erase for the whole read, not one per line: a /list or NAMES burst is thousands of lines
    size_t at = 0, nl;
    std::string line;
    while ((nl = s->inbuf.find('\n', at)) != std::string::npos) {
        line.assign(s->inbuf, at, nl - at);
        at = nl + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();  // every CR: UnrealIRCd ends labeled replies with \r\r\n
        if (!s->cfg.encoding.empty()) line = from_legacy(line, s->cfg.encoding);  // UTF-8 from here on
        Msg m;
        s->last_rx = time(nullptr);
        if (s->raw_hook) s->raw_hook("\xe2\x86\x90", line);  // ←
        if (Server::tap) Server::tap(s, false, line);
        try {
            if (irc_parse(line, m)) handle(s, m);
        } catch (const std::exception& e) {  // a line nobody foresaw is dropped, not the client
            print(s->status, LK::ERROR, std::string("Internal error on a line from the server (dropped): ") + e.what());
        }
        if (s->state == SS::DISCONNECTED) return;  // handler closed it (connect() cleared inbuf)
        if (until && ok && now_ms() >= until) break;  // the rest next pass; a closed connection's last lines (ERROR) all go now
    }
    s->inbuf.erase(0, at);
    if (!ok) disconnect(s, s->conn.err);
}

// autojoin_sync: the list follows what we do. A refused join never gets here, so a banned channel stays in it
void Core::autojoin_sync(Server* s, const std::string& ch, bool add) {
    if (!opt_on(s, "autojoin_sync", false) || temp(s->cfg.name)) return;  // a temporary /server isn't saved by it
    auto& aj = s->cfg.autojoin;
    auto it = std::find_if(aj.begin(), aj.end(), [&](const std::string& e) { return s->lower(split(e, ' ')[0]) == s->lower(ch); });
    if (add == (it != aj.end())) return;
    if (add) {
        auto k = s->chan_keys.find(s->lower(ch));
        aj.push_back(ch + (k == s->chan_keys.end() ? "" : " " + k->second));
    } else aj.erase(it);
    std::string v, sec = "server." + s->cfg.name, err;
    for (auto& e : aj) v += (v.empty() ? "" : ",") + e;
    cfg[sec]["autojoin"] = v;
    if (!ini_save(cfg_path, Ini{{sec, {{"autojoin", v}}}}, err)) unsaved[sec]["autojoin"] = v, print(s->status, LK::ERROR, err);
}

// merged, nothing comes out: a list not joined yet stays
void Core::autojoin_open(Server* s) {
    if (!opt_on(s, "autojoin_sync", false)) return;
    for (auto& b : bufs)
        if (b->srv == s && b->type == BT::CHANNEL) autojoin_sync(s, b->name, true);
    e2e_keep(s, true);
}

void Core::autojoin_now(Server* s) {
    s->join_hold = 0;
    s->join_focus.clear();  // a refused /join from before doesn't make its autojoin take focus
    std::vector<std::string> chans;  // autojoin, then the channel tabs still open (reconnects)
    for (auto& e : s->cfg.autojoin) {
        auto w = split(e, ' ');
        if (w.size() > 1) s->chan_keys[s->lower(w[0])] = w[1];
        chans.push_back(w[0]);
    }
    for (auto& b : bufs)
        if (b->srv == s && b->type == BT::CHANNEL &&
            std::find_if(chans.begin(), chans.end(), [&](const std::string& c) { return s->lower(c) == s->lower(b->name); }) == chans.end())
            chans.push_back(b->name);
    // a few comma-joined JOINs, not one per channel: each line costs a flood token. Keyed channels first,
    // since the keys pair up with the channels in order
    std::stable_partition(chans.begin(), chans.end(), [&](const std::string& c) { return s->chan_keys.count(s->lower(c)) > 0; });
    std::string cl, kl;
    for (auto& ch : chans) {
        if (s->twitch()) ch = irc_lower(ch);  // Twitch ignores a JOIN #Name
        auto k = s->chan_keys.find(s->lower(ch));
        if (cl.size() + kl.size() + ch.size() + (k != s->chan_keys.end() ? k->second.size() : 0) > 400)
            s->send("JOIN " + cl + (kl.empty() ? "" : " " + kl)), cl.clear(), kl.clear();
        cl += (cl.empty() ? "" : ",") + ch;
        if (k != s->chan_keys.end()) kl += (kl.empty() ? "" : ",") + k->second;
    }
    if (!cl.empty()) s->send("JOIN " + cl + (kl.empty() ? "" : " " + kl));
    // the private chats still open: what came in while we were away (after the JOINs, behind the flood limit)
    for (auto& b : bufs)
        if (b->srv == s && b->type == BT::QUERY && !b->name.empty() && b->name[0] != '*') catch_up(s, b.get(), b->name);
}

// From a server with draft/chathistory: what was said in b since the last line we have (history_fetch lines at most)
void Core::catch_up(Server* s, Buffer* b, const std::string& target) {
    int fetch = atoi(opt(s, "history_fetch", "100").c_str());
    if (fetch <= 0 || !s->caps.count("draft/chathistory")) return;
    time_t last = 0;
    for (auto& l : b->lines)
        if (l.kind == LK::MSG || l.kind == LK::ACTION || l.kind == LK::NOTICE) last = l.ts;
    std::string when = last ? "timestamp=" + iso_utc(last, ".000Z") : "*";
    s->send("CHATHISTORY " + std::string(last ? "AFTER " : "LATEST ") + target + " " + when + " " + std::to_string(std::min(fetch, 500)), true);
}

void Core::tick(time_t now) {
    bouncer_drop_gone();
    plugins_poll();
    themes_poll();
    plugin_emit("tick", nullptr, "");
    tint_step(now_ms());  // a fade in progress
    dcc_tick(now);
    drops_gc(now);
    check_update(now);
    int lock_idle = atoi(opt(nullptr, "lock_idle", "0").c_str());  // minutes without input, 0 = never
    if (lock_idle > 0 && !locked && now - last_input >= lock_idle * 60 && lock_on()) set_lock(true);
    // /quiet smart: a speaker older than SMART_SECS no longer counts; once a minute, so a busy channel (Twitch) isn't scanned per message
    static time_t spoke_pruned = 0;
    if (now - spoke_pruned >= 60) {
        spoke_pruned = now;
        for (auto& b : bufs)
            for (auto it = b->spoke.begin(); it != b->spoke.end();) it = now - it->second > SMART_SECS ? b->spoke.erase(it) : std::next(it);
    }
    for (auto& sp : servers) {
        Server* s = sp.get();
        if (s->state == SS::DISCONNECTED) {
            if (s->retrying() && now >= s->reconnect_at) connect(s);
        } else if (s->state != SS::CONNECTED) {
            if (now - s->last_rx > 60) disconnect(s, "connection timed out");
        } else if (now - s->last_rx > 240) {
            disconnect(s, "ping timeout");
        } else {
            if (now >= s->ping_at) {
                s->ping_sent_ms = now_ms();
                s->send_now("PING :LAG" + std::to_string(s->ping_sent_ms));
                s->ping_at = now + 30;
            }
            if (s->join_hold && now >= s->join_hold) {
                info_note(s->status, "No hidden host 10s after connecting (did the login work?): joining the channels anyway");
                autojoin_now(s);
            }
            chan_timers(s, now);
            // no_implicit_names: the channel on screen (either pane), however it got there, loads its list once per join
            if (s->names_off())
                for (Buffer* b : {active, split_buf})
                    if (b && b->srv == s && b->type == BT::CHANNEL && b->joined && !b->names_got) b->names_got = true, s->send("NAMES " + b->name);  // ahead of the joins' MODEs: you are looking at it
            mark_read(s, now);
            for (auto& [ch, at] : s->av_sync)
                if (at && now >= at) at = 0, s->send("METADATA " + ch + " SYNC", true);
            if (s->keep_at && now >= s->keep_at) {  // the last try for our nick was refused, and nobody has it
                auto o = s->online.find(s->lower(s->keep));
                s->keep_at = 0;
                if (o != s->online.end() && !o->second) keep_grab(s);
            }
            // /notify without MONITOR: ISON once a minute (30s while our nick is taken), from the end of the MOTD on
            auto watch = s->ison_at && now >= s->ison_at && !s->isupport.count("MONITOR") ? watch_list(s) : std::vector<std::string>();
            if (!watch.empty()) {
                std::string l;
                for (auto& n : watch)
                    if (!n.empty() && l.size() + n.size() < 400) l += " " + n;
                s->send("ISON" + l), s->ison_asked = l;
                s->ison_wait++, s->ison_at = now + (s->keep.empty() ? 60 : 30);
            }
        }
        long long ms = now_ms();  // +typing runs out: 6s after the last "active"
        for (auto& b : bufs) {
            if (b->srv != s) continue;
            for (auto it = b->typing.begin(); it != b->typing.end();) {
                if (it->second <= ms) it = b->typing.erase(it), dirty = true, notify(Ev::BUFFER, b.get());
                else ++it;
            }
        }
    }
}

void Core::set_attached(bool a) {
    if (a == attached) return;
    attached = a;
    if (a) {
        last_input = active_at = time(nullptr);  // coming back counts as activity
        for (auto& sv : servers)  // the AWAY * we sent while nobody was here
            if (sv->pre_away && sv->state != SS::DISCONNECTED) sv->send("AWAY"), sv->pre_away = false;
    } else detached_at = time(nullptr);
    plugin_emit(a ? "attach" : "detach", nullptr, "");
}

// ---- STS policies: "host port until" lines in sts next to the config ----------
static std::string sts_path(const std::string& cfg_path) {
    return cfg_path.empty() ? "" : cfg_path.substr(0, cfg_path.rfind('/') + 1) + "sts";
}

void Core::sts_load() {
    sts.clear();
    std::string p = sts_path(cfg_path);
    FILE* f = p.empty() ? nullptr : fopen(p.c_str(), "r");
    if (!f) return;
    char host[256];
    int port;
    long long until;
    while (fscanf(f, "%255s %d %lld", host, &port, &until) == 3)
        if (port > 0 && port < 65536 && until > time(nullptr)) sts[host] = {port, (time_t)until};
    fclose(f);
}

void Core::sts_save() {
    std::string p = sts_path(cfg_path);
    if (p.empty()) return;
    mode_t old = umask(077);
    FILE* f = fopen(p.c_str(), "w");
    umask(old);
    if (!f) return;
    for (auto& [h, v] : sts) fprintf(f, "%s %d %lld\n", h.c_str(), v.first, (long long)v.second);
    fclose(f);
}

// draft/read-marker: the tabs on screen are read up to their newest message, on every client of the account
void Core::mark_read(Server* s, time_t now) {
    if (!attached) return;
    for (Buffer* b : {active, split_buf})
        if (b && b->srv == s) mark_read(b, now);
}

void Core::mark_read(Buffer* b, time_t now) {
    Server* s = b->srv;
    if (!s || s->state != SS::CONNECTED || !s->caps.count("draft/read-marker") || s->markread_off || b->type == BT::STATUS || b->name[0] == '*') return;
    time_t newest = 0;
    for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
        if (it->kind == LK::MSG || it->kind == LK::ACTION || it->kind == LK::NOTICE) { newest = it->ts; break; }
    if (newest <= b->read_sent || newest > now + 60) return;
    b->read_sent = b->read_ts = newest;
    int was = s->label_buf;  // /markall: these aren't what was typed, so no label each
    s->label_buf = 0, s->send("MARKREAD " + b->name + " timestamp=" + iso_utc(newest, ".999Z"), true), s->label_buf = was;
}

Line* Core::by_msgid(Buffer* b, const std::string& id) {
    if (b && !id.empty())
        for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
            if (it->msgid == id) return &*it;
    return nullptr;
}

Buffer* Core::whisper_buf(Server* s, const std::string& id, const std::string& peer) {
    for (auto& b : bufs)
        if (b->srv == s && b->type == BT::CHANNEL)
            if (Line* l = by_msgid(b.get(), id); l && s->lower(l->whisper) == s->lower(peer)) return b.get();
    return nullptr;
}

// ---- handlers --------------------------------------------------------------
// your nick or one of hilight_words, as a whole word ("isekur" isn't in "isekurs"); a word with
// * is a glob matched against each word of the text
static bool hilights(const std::string& text, const std::string& nick, const std::string& words) {
    std::string t = irc_lower(mirc_strip(text));
    auto word = [](char ch) { return isalnum((unsigned char)ch) || strchr("[]\\`_^{|}-", ch); };
    auto has = [&](const std::string& n) {
        for (size_t p = t.find(n); !n.empty() && p != std::string::npos; p = t.find(n, p + 1)) {
            bool l = p == 0 || !word(t[p - 1]), r = p + n.size() >= t.size() || !word(t[p + n.size()]);
            if (l && r) return true;
        }
        return false;
    };
    auto glob = [&](const std::string& g) {
        for (size_t i = 0; i < t.size();) {
            size_t j = i;
            while (j < t.size() && word(t[j])) j++;
            if (j > i && fnmatch(g.c_str(), t.substr(i, j - i).c_str(), 0) == 0) return true;
            i = j + 1;
        }
        return false;
    };
    if (has(irc_lower(nick))) return true;
    for (auto& w : split(irc_lower(words), ' '))
        if (w.find('*') != std::string::npos ? glob(w) : has(w)) return true;
    return false;
}

// a NAMES again (/names) keeps what WHOX and the tags taught us
static void add_nick(Buffer* b, const std::string& nick, const std::string& prefix, const std::string& host) {
    NickEntry& e = b->nicks[b->srv->lower(nick)];
    e.nick = nick, e.prefix = prefix;
    if (!host.empty()) e.host = host;
}

// user@host for every channel entry of nick (WHO replies, CHGHOST)
static void set_host(Core& c, Server* s, const std::string& nick, const std::string& host) {
    for (auto& b : c.bufs) {
        if (b->srv != s) continue;
        auto it = b->nicks.find(s->lower(nick));
        if (it != b->nicks.end()) it->second.host = host;
    }
}

static std::string host_of(const Msg& m) {
    size_t bang = m.prefix.find('!');
    return bang == std::string::npos ? "" : m.prefix.substr(bang + 1);
}

// ---- /whois ----------------------------------------------------------------
// one reply into the block's fields (label -> value). What has no field of its own keeps the server's words, under Info
static void whois_add(std::map<std::string, std::string>& w, const Msg& m, bool nonick) {
    const std::string& cmd = m.cmd;
    const bool was = w.count("Last seen");  // a whowas: its 312 has the time in place of the server's description
    auto more = [&](const char* k, const std::string& v, const char* sep) { std::string& o = w[k]; o += (o.empty() || v.empty() ? "" : sep) + v; };
    auto tag = [&](const std::string& t) { if (w["Status"].find("✓ " + t) == std::string::npos) more("Status", "✓ " + t, "  "); };
    std::string txt;  // the words, without the nick
    if (nonick) txt = m.p(1).substr(m.p(1).find(' ') + 1);
    else for (size_t i = 2; i < m.params.size(); i++) txt += (i > 2 ? " " : "") + m.params[i];
    std::string low = txt;
    to_lower(low);
    auto cut = [&](const char* pre) { size_t n = strlen(pre); return low.rfind(pre, 0) == 0 && txt.size() > n ? txt.substr(n) : ""; };
    if (cmd == "317") {  // nick idle signon :seconds idle, signon time
        long idle = atol(m.p(2).c_str());
        std::string t;
        if (idle >= 86400) t += std::to_string(idle / 86400) + "d ";
        if (idle >= 3600) t += std::to_string(idle / 3600 % 24) + "h ";
        if (idle >= 60) t += std::to_string(idle / 60 % 60) + "m ";
        w["Idle"] = t + std::to_string(idle % 60) + "s";
        if (m.params.size() > 4) w["Signed on"] = fmt_time(atol(m.p(3).c_str()), "%Y-%m-%d %H:%M");
    } else if (was && cmd == "312") {
        w["Server"] = m.p(2);
        if (m.params.size() > 3 && !m.p(3).empty()) w["Last seen"] = m.p(3);
    } else if (was && cmd == "330" && m.params.size() > 3) w["Account"] = m.p(2);
    else if (cmd == "312") w["Server"] = m.p(2) + (m.params.size() > 3 && !m.p(3).empty() ? "  " + m.p(3) : "");
    else if (cmd == "319") {
        for (auto& c : split(m.p(2), ' ')) if (!c.empty()) more("Channels", c, "  ");
    } else if (cmd == "301") w["Away"] = m.p(2).empty() || m.p(2) == "*" ? "yes" : m.p(2);  // draft/pre-away: * = not present, no reason
    else if (cmd == "330" && m.params.size() > 3) tag(m.p(2) == w["nick"] ? "Logged in" : "Logged in as " + m.p(2));
    else if (cmd == "307") tag("Registered");
    else if (cmd == "335") tag("Bot");
    else if (cmd == "313") {  // "is an IRC operator", "is a Network Administrator": the server's own title
        std::string t = cut("is an ");
        if (t.empty()) t = cut("is a ");
        if (t.empty() || t.size() > 40) tag("IRC operator"), more("Info", txt, "\n");
        else t[0] = (char)toupper((unsigned char)t[0]), tag(t);
    } else if ((cmd == "671" || cmd == "275") && (low.find("secur") != std::string::npos || low.find("ssl") != std::string::npos || low.find("tls") != std::string::npos)) {
        tag("Secure");
        size_t a = txt.find('['), z = txt.rfind(']');  // "is using a secure connection [TLSv1.3, ...]"
        if (a != std::string::npos && z != std::string::npos && z > a + 1) w["TLS"] = txt.substr(a + 1, z - a - 1);
    } else if (cmd == "338" && m.params.size() > 3) {  // nick [user@host] ip :actually using host
        w["Real host"].clear();
        for (size_t i = 2; i + 1 < m.params.size(); i++) more("Real host", m.params[i], "  ");
    } else if (std::string h = cut("is connecting from ") + cut("is actually connecting from "); !h.empty()) w["Real host"] = h;
    else if (std::string o = cmd == "379" ? cut("is using modes ") : ""; !o.empty()) w["Modes"] = o;
    else if (!txt.empty()) more("Info", txt, "\n");
}

// The block: "╭─ nick ───" ("╭─ nick ─ whowas ───"), a "│ Label      value" row each (WHOIS_LABEL columns for the label, a row's own label blank when
// it goes on), "╰───". Plain text, so a log or a copy reads well; the screens color it by its shape (badge_kind 'w': whois_rows
// in tui.cpp, whoisEl in web/index.html)
std::string whois_text(const std::map<std::string, std::string>& w) {
    auto get = [&](const char* k) { auto it = w.find(k); return it == w.end() ? std::string() : it->second; };
    std::string o = "╭─ " + get("nick") + (w.count("Last seen") ? " ─ whowas" : "") + " ─────────";
    for (const char* k : {"Name", "Status", "Away", "Address", "Real host", "Account", "Server", "Last seen", "Channels", "Modes", "Idle", "Signed on", "TLS", "Info"}) {
        std::string label = k, v = get(k);
        if (v.empty()) continue;
        for (auto& r : split(v, '\n')) label.resize(WHOIS_LABEL, ' '), o += "\n│ " + label + r, label.clear();
    }
    return o + "\n╰─────────";
}

const char* whois_key(const std::string& block) { return block.find("\n│ Last seen ") != std::string::npos ? "whowas" : "whois"; }

// The themes that copy a client word a whois as it does. "\n" in the format starts a row, a row with an empty $word is left out,
// one with $status or $info comes once for each of them. %K %G ... are irssi's and BitchX's colors, %n back to the text's,
// %| (irssi's too) where a long row goes on. whoisOwn in web/index.html is the same
std::vector<std::string> whois_own(const std::string& format, const std::string& block) {
    static const std::map<std::string, const char*> WORD = {{"Name", "name"}, {"Away", "away"}, {"Address", "address"}, {"Real host", "real"}, {"Server", "server"},
        {"Channels", "channels"}, {"Modes", "modes"}, {"Idle", "idle"}, {"Signed on", "signon"}, {"TLS", "tls"}, {"Account", "account"}, {"Last seen", "seen"}};
    std::map<std::string, std::string> v = {{"nick", ""}, {"about", ""}, {"status", ""}, {"info", ""}};
    for (auto& [k, w] : WORD) v[w] = "";
    std::vector<std::string> status, info;
    std::string label;
    for (auto& r : split(block, '\n')) {
        r = mirc_strip(r);
        if (r.rfind("╭─ ", 0) == 0) { v["nick"] = r.substr(strlen("╭─ "), r.find(' ', strlen("╭─ ")) - strlen("╭─ ")); continue; }
        if (r.rfind("│ ", 0) != 0) continue;
        r = r.substr(strlen("│ "));
        std::string l = r.substr(0, WHOIS_LABEL), x = r.size() > WHOIS_LABEL ? r.substr(WHOIS_LABEL) : "";
        if (l.find_first_not_of(' ') != std::string::npos) label = l.substr(0, l.find_last_not_of(' ') + 1);
        if (label == "Info") info.push_back(x);
        else if (label == "Status") {
            for (size_t i = 0, e; (i = x.find("✓ ", i)) != std::string::npos; i = e) {
                i += strlen("✓ "), e = std::min(x.size(), x.find("  ✓ ", i));
                std::string t = x.substr(i, e - i);
                status.push_back(t == "Secure" ? "using a secure connection" : t.rfind("Logged in", 0) == 0 ? "l" + t.substr(1) : t == "Registered" ? "a registered nick" : t == "Bot" ? "a bot"
                    : (strchr("AEIOU", t[0]) ? "an " : "a ") + t);
            }
        } else if (auto w = WORD.find(label); w != WORD.end()) v[w->second] = x;
    }
    if (size_t e = v["server"].find("  "); e != std::string::npos) v["about"] = v["server"].substr(e + 2), v["server"].resize(e);
    if (!v["tls"].empty()) for (auto& t : status) if (t == "using a secure connection") t += " [" + v["tls"] + "]";
    for (size_t i; (i = v["channels"].find("  ")) != std::string::npos;) v["channels"].erase(i, 1);
    auto paint = [](const std::string& t) {
        static const char* const LET = "krgybmpcwKRGYBMPCW";
        static const char* const NUM[] = {"01", "05", "03", "07", "02", "06", "06", "10", "15", "14", "04", "09", "08", "12", "13", "13", "11", "00"};
        std::string o;
        for (size_t i = 0; i < t.size(); i++) {
            char c = t[i] == '%' && i + 1 < t.size() ? t[i + 1] : 0;
            const char* p = c ? strchr(LET, c) : nullptr;
            if (p) o += std::string("\x03") + NUM[p - LET], i++;
            else if (c == 'n') o += '\x0f', i++;
            else if (c == '_') o += '\x02', i++;
            else if (c == '|') o += '\v', i++;
            else o += t[i];
        }
        return o;
    };
    std::vector<std::string> out;
    for (size_t i = 0, e; i <= format.size(); i = e + 2) {
        e = std::min(format.size(), format.find("\\n", i));
        std::string row = format.substr(i, e - i);
        const char* many = row.find("$status") != std::string::npos ? "status" : row.find("$info") != std::string::npos ? "info" : nullptr;
        for (auto& x : !many ? std::vector<std::string>{""} : *many == 's' ? status : info) {
            if (many) v[many] = x;
            std::string o;
            for (auto& [t, val] : bar_format("{" + row + "}", v)) o += val ? t : paint(t);
            if (!o.empty()) out.push_back(o);
        }
    }
    return out;
}

void Core::whois_show(Server* s, Buffer* b) {
    plug_print(b, LK::INFO, whois_text(s->who), "", 'w');
    s->whois.clear(), s->who.clear();
}

// /names: a count, then the nicks in equal cells "[@nick   ]", by rank then name. The padding is no-break spaces: the
// screens wrap between cells only, so the rows line up at any width. badge_kind 'n' colors them (tui.cpp, index.html)
static void names_print(Core& c, Buffer* to, Server* s, const std::string& chan, const std::vector<std::string>& names) {
    struct N { int rank; std::string key, mark, nick; };
    auto len = [](const std::string& t) { return (size_t)std::count_if(t.begin(), t.end(), [](char ch) { return (ch & 0xc0) != 0x80; }); };
    const std::string pad = "\u00a0";
    std::vector<N> v;
    size_t w = 0;
    for (auto& n : names) {
        size_t k = 0;
        while (k < n.size() && s->prefix_chars.find(n[k]) != std::string::npos) k++;
        std::string nick = n.substr(k);
        v.push_back({s->prefix_rank(n.substr(0, k)), s->lower(nick), k ? n.substr(0, 1) : pad, nick});
        w = std::max(w, len(nick));
    }
    std::sort(v.begin(), v.end(), [](const N& a, const N& b) { return std::tie(a.rank, a.key) < std::tie(b.rank, b.key); });
    std::string grid;
    for (auto& e : v) {
        grid += (grid.empty() ? "[" : " [") + e.mark + e.nick;
        for (size_t i = len(e.nick); i < w; i++) grid += pad;
        grid += "]";
    }
    c.print(to, LK::INFO, "Users in " + chan + ": " + std::to_string(v.size()));
    Line l{time(nullptr), LK::INFO, "", grid};
    l.badge_kind = 'n';
    c.add(to, l);
}

// /quiet smart: who said something here lately. Core::tick drops the stale ones once a minute
static void spoke_note(Server* s, Buffer* b, const std::string& nick, time_t ts) {
    if (b->type != BT::CHANNEL || nick.empty()) return;
    time_t& t = b->spoke[s->lower(nick)];
    t = std::max(t, ts);
}

// a netsplit / netjoin batch's line in one tab: who left or came back, the first 20 by name
static std::string split_text(const Server::Split& sp, const std::vector<std::string>& nicks) {
    std::string list;
    for (size_t i = 0; i < nicks.size() && i < 20; i++) list += (i ? ", " : "") + nicks[i];
    if (nicks.size() > 20) list += " and " + std::to_string(nicks.size() - 20) + " more";
    return (sp.join ? "Netsplit over " : "Netsplit ") + sp.a + " <-> " + sp.b + ": " + list + (sp.join ? " joined" : " quit");
}

// what a JOIN, PART, KICK, QUIT, NICK, MODE or TOPIC says in channel chan: live and replayed lines read the same,
// which is also how a replay of one already shown is told
static std::string event_text(const Msg& m, const std::string& chan, bool me, const Theme* t = nullptr) {  // t: for a JOIN
    const std::string& n = m.nick;
    if (m.cmd == "JOIN")
        return (t ? *t : Theme{}).format("join", "$nick ($host)$account has joined $chan",
            {{"nick", n}, {"host", host_of(m)}, {"chan", chan}, {"account", m.params.size() > 1 && m.p(1) != "*" && !m.p(1).empty() ? " [" + m.p(1) + "]" : ""}});
    if (m.cmd == "PART" || m.cmd == "KICK") {
        bool kick = m.cmd == "KICK";
        std::string why = m.p(kick ? 2 : 1);
        return (kick ? m.p(1) + " was kicked by " + n : n + " (" + host_of(m) + ") has left " + chan) +
               (why.empty() ? "" : " (" + why + ")");
    }
    if (m.cmd == "QUIT") return n + " (" + host_of(m) + ") has quit (" + m.p(0) + ")";
    if (m.cmd == "NICK") return me ? "You are now known as " + m.p(0) : n + " is now known as " + m.p(0);
    if (m.cmd == "TOPIC") return m.p(1).empty() ? n + " removed the topic" : n + " changed the topic to: " + m.p(1);
    std::string args;
    for (size_t i = 1; i < m.params.size(); i++) args += (i > 1 ? " " : "") + m.params[i];
    return "mode/" + m.p(0) + " [" + args + "] by " + n;
}

void Core::handle(Server* s, const Msg& m) {
    // a join's own replies come late behind the flood limit (many channels: minutes): never activity
    static const std::set<std::string> join_replies = {"324", "328", "329", "331", "332", "333", "353", "366"};
    struct Keep { bool& f; bool was; ~Keep() { f = was; } } keep{quiet_add, quiet_add};
    // and so is a server's own MODE (a new channel's +nt / +Cnst right after our JOIN, netsplit rejoins)
    if (join_replies.count(m.cmd) || (m.cmd == "MODE" && m.prefix.find('!') == std::string::npos)) quiet_add = true;
    // a channel's join burst (ChanServ's +v, a limit bot's +l a while later) ends 30s after the reply to our MODE,
    // however late the flood limit made it
    time_t now = time(nullptr);
    if (m.cmd == "324" || m.cmd == "329")
        if (Buffer* jb = find(s, m.p(1)); jb && jb->sync_until > now) jb->sync_until = std::min(jb->sync_until, now + 30);
    // ChanServ's welcome notices ("[#chan] ..." or not) in the server tab while a channel of this server is joining
    if (m.cmd == "NOTICE" && s->lower(m.nick) == "chanserv")
        for (auto& o : bufs)
            if (o->srv == s && o->type == BT::CHANNEL && o->sync_until > now) { quiet_add = true; break; }
    time_t ts = time(nullptr);
    auto st = m.tags.find("time");
    if (st != m.tags.end())
        if (time_t t = parse_server_time(st->second)) ts = t;
    // /ignore -j: their joins, parts, quits and nick changes aren't shown (the nicklist still follows)
    bool hide_jpq = (m.cmd == "JOIN" || m.cmd == "PART" || m.cmd == "QUIT" || m.cmd == "NICK") &&
                    s->lower(m.nick) != s->lower(s->nick) && ignore_types(s, m.prefix).find('j') != std::string::npos;
    auto line = [&](Buffer* b, LK k, const std::string& nick, const std::string& text,
                    bool self = false, bool hl = false) {
        if (hide_jpq && (k == LK::JOIN || k == LK::PART || k == LK::QUIT || k == LK::NICK)) return;
        Line l{ts, k, nick, text, self, hl};
        if (b->type == BT::CHANNEL && noise(l)) {  // /quiet smart hides it unless they spoke lately
            auto sp = b->spoke.find(s->lower(nick));
            l.idle = sp == b->spoke.end() || ts - sp->second > SMART_SECS;
        }
        add(b, std::move(l));
    };
    auto is_me = [&](const std::string& n) { return s->lower(n) == s->lower(s->nick); };
    const std::string& cmd = m.cmd;
    // draft/event-playback: what happened before, shown in the channel the batch names (a QUIT or NICK names none) and
    // nothing else: no nick list, topic or mode changes, no replies, activity or plugins
    if (auto bt = m.tags.find("batch"); bt != m.tags.end()) {
        auto h = s->hist_batches.find(bt->second);
        LK k = cmd == "JOIN" ? LK::JOIN : cmd == "PART" || cmd == "KICK" ? LK::PART : cmd == "QUIT" ? LK::QUIT
             : cmd == "NICK" ? LK::NICK : cmd == "MODE" ? LK::MODE : cmd == "TOPIC" ? LK::TOPIC : LK::INFO;
        if (h != s->hist_batches.end() && k != LK::INFO) {
            Buffer* b = find(s, h->second);
            if (!b) return;
            std::string who = cmd == "KICK" ? m.p(1) : m.nick, text = event_text(m, b->name, is_me(m.nick), &theme);
            // already here (our own JOIN, what came in the same second as the AFTER timestamp): told by the words, a
            // line restored after a restart has no kind or nick. All lines: replays follow newer ones.
            // ponytail: +-1s, the server stamps its history apart from the live line
            std::string plain = mirc_strip(text);
            auto self_at = b->nicks.find(s->lower(s->nick));
            // ours, under the nick we have, the one we connect with, or our user@host (a /nick since)
            bool ours = cmd == "JOIN" && (is_me(who) || s->lower(who) == s->lower(s->cfg.nick) ||
                        (self_at != b->nicks.end() && !self_at->second.host.empty() && self_at->second.host == host_of(m)));
            for (auto& l : b->lines) {
                if (std::llabs((long long)(l.ts - ts)) > 1) continue;
                std::string was = mirc_strip(l.text);
                if (was == plain || (cmd == "NICK" && was == event_text(m, b->name, true)) ||
                    (cmd == "JOIN" && ((was.rfind(who + " ", 0) == 0 && was.find(" has joined ") != std::string::npos) ||  // with an account
                                       (ours && was.rfind("You have joined ", 0) == 0))))
                    return;
            }
            quiet_add = true, line(b, k, who, text, is_me(who)), quiet_add = false;
            return;
        }
    }
    // labeled-response: the reply (or the batch it opens) names the command it answers, and so its tab
    int label_id = 0;
    if (auto lt = m.tags.find("label"); lt != m.tags.end()) {
        auto f = s->labels.find(lt->second);
        if (f != s->labels.end()) label_id = f->second, s->labels.erase(f);
        if (cmd == "BATCH" && label_id && m.p(0).size() > 1 && m.p(0)[0] == '+') s->batch_labels[m.p(0).substr(1)] = label_id;
    } else if (auto bt = m.tags.find("batch"); bt != m.tags.end()) {
        auto f = s->batch_labels.find(bt->second);
        if (f != s->batch_labels.end()) label_id = f->second;
    }
    if (cmd == "ACK") return;  // a labeled command with nothing to say
    // what we know of a nick from every message: its account (account-tag), a bot (the bot tag)
    auto each_entry = [&](const std::string& nick, const std::function<bool(NickEntry&)>& fn) {
        for (auto& b : bufs) {
            if (b->srv != s) continue;
            auto it = b->nicks.find(s->lower(nick));
            if (it != b->nicks.end() && fn(it->second)) notify(Ev::BUFFER, b.get()), dirty = true;
        }
    };
    if (!m.nick.empty() && m.prefix.find('!') != std::string::npos) {
        auto at = m.tags.find("account");
        if (at != m.tags.end() && s->caps.count("account-tag"))
            each_entry(m.nick, [&](NickEntry& e) { bool ch = e.account != at->second; e.account = at->second; return ch; });
        if (m.tags.count("bot") && (cmd == "PRIVMSG" || cmd == "NOTICE"))
            each_entry(m.nick, [&](NickEntry& e) { bool ch = !e.bot; e.bot = true; return ch; });
    }
    // the tab the user typed a command in, for its replies (whois, errors...): its label's, else within 30s, if still open.
    // Not the /list table (a double click there joins): the next sort or filter would wipe them, so the server tab
    auto typed_buf = [&]() -> Buffer* {
        int id = label_id ? label_id : time(nullptr) - s->typed_at > 30 ? 0 : s->typed_in;
        for (auto& b : bufs)
            if (id && b->id == id && b->srv == s) return b->name == "*channels" ? s->status : b.get();
        return nullptr;
    };
    // where server replies go: the tab you caused them in, else status -- never just the one on screen
    auto reply_buf = [&]() {
        Buffer* b = typed_buf();
        return b ? b : s->status;
    };
    // the one on screen, for what you should see wherever you are (an invite)
    auto seen_buf = [&]() {
        if (Buffer* b = typed_buf()) return b;
        return s->state == SS::CONNECTED ? on_screen(s) : s->status;
    };

    if (cmd == "PING") { s->send_now("PONG :" + m.p(0)); return; }
    // a numeric reply, for plugins: "args" as on the wire, the last one always after a ':' ("nick a b :the rest").
    // true hides it (and what iSekur does with it)
    if (cmd.size() == 3 && isdigit((unsigned char)cmd[0]) && !plugins.empty()) {
        std::string a;
        for (size_t i = 0; i < m.params.size(); i++) a += (i ? i + 1 == m.params.size() ? " :" : " " : "") + m.params[i];
        if (plugin_emit("raw", s, "", {{"cmd", cmd}, {"args", a}})) return;
    }
    if (cmd == "PONG") {
        if (m.p(1).rfind("LAG", 0) == 0) {
            s->lag = (now_ms() - atoll(m.p(1).c_str() + 3)) / 1000.0;
            dirty = true;
            notify(Ev::BUFFER, s->status);
        }
        return;
    }
    if (cmd == "CAP") {
        const std::string& sub = m.p(1);
        {  // shown as well as used: LS, LIST, ACK, NAK, NEW, DEL (a "*" continuation names its list next)
            bool more = m.p(2) == "*";
            print(s->status, sub == "NAK" ? LK::ERROR : LK::INFO, "CAP " + sub + ": " + (more ? m.p(3) : m.p(2)));
        }
        if (sub == "LS" || sub == "NEW") {
            bool more = m.p(2) == "*";
            for (auto& c : split(more ? m.p(3) : m.p(2), ' ')) {
                size_t eq = c.find('=');
                s->caps_ls.insert(c.substr(0, eq));
                s->cap_vals[c.substr(0, eq)] = eq == std::string::npos ? "" : c.substr(eq + 1);
            }
            if (more) return;
            // STS: over plain text, reconnect with TLS on its port now; over verified TLS, remember it for duration
            auto sv = s->cap_vals.find("sts");
            if (sv != s->cap_vals.end() && !s->twitch() && s->cfg.ws.empty()) {
                std::map<std::string, std::string> kv;
                for (auto& p : split(sv->second, ',')) kv[p.substr(0, p.find('='))] = p.find('=') == std::string::npos ? "" : p.substr(p.find('=') + 1);
                int port = atoi(kv["port"].c_str());
                if (!s->conn.tls && port > 0 && port < 65536) {
                    print(s->status, LK::INFO, "STS: " + s->cfg.host + " wants TLS, reconnecting on port " + std::to_string(port));
                    s->sts_port = port;
                    s->conn.close();
                    s->state = SS::DISCONNECTED, s->reconnect_at = time(nullptr);  // tick() connects, with TLS
                    notify(Ev::BUFFER, s->status);
                    return;
                }
                if (s->conn.tls == 1 && kv.count("duration")) {
                    long dur = atol(kv["duration"].c_str());
                    std::string h = irc_lower(s->cfg.host);
                    int tport = s->cfg.tls ? s->cfg.port : s->sts_port ? s->sts_port : sts.count(h) ? sts[h].first : s->cfg.port;
                    if (dur > 0) sts[h] = {tport, time(nullptr) + dur};
                    else sts.erase(h);
                    if (!s->cfg.tls) sts_save();  // a tls = true server needs no policy on disk
                }
            }
            std::string req;
            auto wanted = [&](const std::string& w) {  // some only when a setting says so
                return w == "sasl"                                      ? sasl_wanted(s)
                       : w == "draft/metadata-2"                       ? (s->soju() ? s->cfg.bouncer_ignores : opt_on(s, "avatars", true))
                       : w == "causal.agency/passive"                  ? s->cfg.passive
                       : w.find("no-implicit-names") != std::string::npos ? s->cfg.no_names
                                                                       : true;
            };
            for (const char* w : WANT_CAPS)
                if (s->caps_ls.count(w) && !s->caps.count(w) && wanted(w))
                    req += (req.empty() ? "" : " ") + std::string(w);
            // soju: a network of the bouncer binds to it; a login without one asks for the list
            bool list = s->discovers();
            for (const char* w : {"soju.im/bouncer-networks", "soju.im/bouncer-networks-notify"}) {
                if (s->caps_ls.count(w) && !s->caps.count(w) && (list || (!s->cfg.netid.empty() && !strstr(w, "notify"))))
                    req += (req.empty() ? "" : " ") + std::string(w);
            }
            if (sub == "LS" && !list && s->cfg.netid.empty() && s->cfg.bouncer_networks && !s->cfg.pass.empty() && !sasl_wanted(s) &&
                s->cfg.pass.find('/') == std::string::npos && s->cfg.user.find('/') == std::string::npos &&
                s->caps_ls.count("soju.im/bouncer-networks"))
                info_note(s->status, "This bouncer can list your networks if you log in with SASL: /login sasl");
            if (!req.empty()) s->send("CAP REQ :" + req);
            else if (s->state != SS::CONNECTED) cap_end(s);
        } else if (sub == "ACK") {
            bool sasl = false;
            for (auto& c : split(m.p(2), ' ')) {
                if (c.empty()) continue;
                if (c[0] == '-') {
                    s->caps.erase(c.substr(1));
                    if (c == "-draft/metadata-2") avatar_switch(s);  // on again before this came
                    continue;
                }
                s->caps.insert(c);
                if (c == "draft/metadata-2" && s->state == SS::CONNECTED) blocks_start(s), avatar_start(s), avatar_switch(s);  // or off again
                if (c == "sasl") sasl = true;
                // draft/pre-away: connecting with nobody at the keyboard (a detached daemon): away from the start, not
                // present for the second until autoaway or a plugin notices; cleared when someone attaches
                if (c == "draft/pre-away" && !attached && s->state != SS::CONNECTED && opt_on(s, "pre_away", false))
                    s->send("AWAY *"), s->pre_away = true;
            }
            if (sasl && s->state != SS::CONNECTED) {
                sasl_begin(s);
            } else if (sasl && !s->sasl_ok && sasl_wanted(s)) {  // services came back (CAP NEW sasl) after we connected without
                info_note(s->status, "SASL is available now: logging in");
                sasl_begin(s);
            } else if (s->state != SS::CONNECTED) {
                cap_end(s);
            }
        } else if (sub == "NAK") {
            if (s->state != SS::CONNECTED) cap_end(s);
        } else if (sub == "DEL") {
            for (auto& c : split(m.p(2), ' ')) {
                s->caps.erase(c), s->caps_ls.erase(c);
                if (c == "draft/metadata-2") avatars_drop(s), s->blocked.clear(), s->blocks = false;
            }
        }
        return;
    }
    if (cmd == "AUTHENTICATE") { sasl_step(*this, s, m.p(0)); return; }
    if (cmd == "900") {
        s->markread_off = false, s->account = m.p(2);
        print(s->status, LK::INFO, m.p(3));
        if (auto o = s->online.find(s->lower(s->keep)); o != s->online.end() && o->second) keep_offer(s);
        return;
    }
    if (cmd == "901") s->account.clear();  // logged out; then printed as usual
    if (s->keep_refused(m) && !label_id) { s->keep_try = 0; return; }  // tick tries again
    if (cmd == "903") { print(s->status, LK::INFO, "SASL authentication successful"); s->sasl_ok = true; cap_end(s); return; }
    if (cmd == "902" || cmd == "904" || cmd == "905" || cmd == "906" || cmd == "908") {
        print(s->status, LK::ERROR, "SASL: " + (m.params.empty() ? cmd : m.params.back()));  // a bare "904" must not crash us
        if (cmd != "908" && s->state != SS::CONNECTED && opt_on(s, "sasl_fail_disconnect", false)) {  // 908 only lists mechanisms
            info_note(s->status, "SASL failed: disconnected (sasl_fail_disconnect). /connect tries again");
            s->user_quit = true, s->send_now("QUIT");
            disconnect(s, "");
            return;
        }
        cap_end(s);
        return;
    }
    if (cmd == "305" || cmd == "306") {
        s->away = cmd == "306";
        if (!s->away) s->pre_away = false;
        plugin_emit("away", s, "", {{"away", s->away}});  // then printed as usual
    }
    if (cmd == "001") {
        if (!s->cfg.netid.empty() && !s->caps.count("soju.im/bouncer-networks")) {  // unbound, it would be the bouncer itself
            print(s->status, LK::ERROR, "This server is network " + s->cfg.netid + " of a soju bouncer, which this one doesn't offer: not connected");
            s->user_quit = true, s->send_now("QUIT");
            disconnect(s, "");
            return;
        }
        s->status->sync_until = time(nullptr) + 5;
        s->state = SS::CONNECTED;
        s->nick = m.p(0);
        if (is_me(s->keep)) s->keep.clear();
        run_log(s->cfg.name + ": connected as " + s->nick);
        s->backoff = 0;
        s->ping_at = time(nullptr) + 30;
        if (s->caps_ls.empty()) s->cap_done = true;  // CAP ignored (psyBNC): a CAP END now would go upstream
        else cap_end(s);
        print(s->status, LK::INFO, m.p(1));
        blocks_start(s), avatar_start(s);
        // ponytail: IDENTIFY goes out right before the JOINs, so a +r channel can still beat
        // NickServ; SASL has no such race. Wait for the 900/NOTICE if that bites.
        if (s->cfg.auto_identify && !s->cfg.nickserv_pass.empty() && !s->sasl_ok) s->send("PRIVMSG NickServ :IDENTIFY " + s->cfg.nickserv_pass), s->ident_at = time(nullptr);
        // the network's own: user modes, then its commands (X / Q / bot logins), then autojoin
        if (!s->cfg.umodes.empty()) s->send("MODE " + s->nick + " " + s->cfg.umodes);
        s->perform_to.clear();
        for (auto c : s->cfg.perform) {
            for (size_t at = 0; (at = c.find("$nick", at)) != std::string::npos; at += s->nick.size()) c.replace(at, 5, s->nick);  // past what went in: a server can call us "$nick"
            if (auto w = split(c, ' '); w.size() > 2 && irc_lower(w[0]) == "/msg") s->perform_to.insert(s->lower(w[1].substr(0, w[1].find('@')))), s->ident_at = time(nullptr);
            exec(s->status, c);
            if (s->state != SS::CONNECTED) return;  // a /disconnect, /quit in the list
        }
        // +x with a login: the channels see the hidden host only once X / Q set it (396), or 10s on
        s->join_hold = s->cfg.join_wait && umode_adds(s->cfg.umodes, 'x') && !s->cfg.perform.empty() ? time(nullptr) + 10 : 0;
        // ZNC playback module: with the cap ZNC holds the backlog back until asked; ask for
        // what came after the newest line we have (the same second again: the replay check drops it)
        if (s->caps.count("znc.in/playback")) {
            time_t last = 0;
            for (auto& b : bufs)
                if (b->srv == s)
                    for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
                        if (it->kind == LK::MSG || it->kind == LK::ACTION || it->kind == LK::NOTICE) { last = std::max(last, it->ts); break; }
            s->send("PRIVMSG *playback :PLAY * " + std::to_string(last));
        }
        if (!s->join_hold) autojoin_now(s);
        notify(Ev::BUFFER, s->status);
        return;
    }
    if (cmd == "396" && s->join_hold) s->join_hold = 0, autojoin_now(s);  // the hidden host is on: join now (then printed as usual)
    if (cmd == "005") {
        std::string toks;  // the tokens shown, minus the trailing ":are supported by this server"
        for (size_t i = 1; i + 1 < m.params.size(); i++) toks += (toks.empty() ? "" : " ") + m.params[i];
        if (!toks.empty()) print(s->status, LK::INFO, "ISUPPORT: " + toks);
        for (size_t i = 1; i + 1 < m.params.size(); i++) {
            const std::string& t = m.params[i];
            if (t.empty()) continue;
            if (t[0] == '-') { s->isupport.erase(t.substr(1)); continue; }
            size_t eq = t.find('=');
            s->isupport[t.substr(0, eq)] = eq == std::string::npos ? "" : t.substr(eq + 1);
            if (t.rfind("CASEMAPPING=", 0) == 0) {
                std::string v = t.substr(12);
                s->casemap = v == "ascii" || v == "rfc7613" || v == "precis" ? 1 : v == "strict-rfc1459" ? 2 : 0;
            } else if (t.rfind("PREFIX=(", 0) == 0) {
                size_t close = t.find(')');
                if (close != std::string::npos) {
                    s->prefix_modes = t.substr(8, close - 8);
                    s->prefix_chars = t.substr(close + 1);
                }
            } else if (t.rfind("CHANTYPES=", 0) == 0) {
                s->chantypes = t.substr(10);
            } else if (t.rfind("CHANMODES=", 0) == 0) {
                s->chanmodes = t.substr(10);
            } else if (t == "MODES" || t.rfind("MODES=", 0) == 0) {  // no value: unlimited
                s->max_modes = t.size() <= 6 ? 12 : std::max(1, std::min(atoi(t.c_str() + 6), 12));
            } else if (t.rfind("NETWORK=", 0) == 0) {
                s->network = t.substr(8);
                for (auto& b : bufs)  // the webchat groups tabs by network name
                    if (b->srv == s) notify(Ev::BUFFER, b.get());
            }
        }
        return;
    }
    if ((cmd == "433" || (cmd == "437" && !s->is_chan(m.p(1)))) && s->state != SS::CONNECTED) {  // 437: held for a while after a split or by services
        if (s->keep.empty() && !s->nick_tries) s->keep = s->nick;
        if (s->nick_tries >= 10) {  // a server that cuts nicks short would answer 433 to every "_" we add, for ever
            print(s->status, LK::ERROR, "No free nick after " + std::to_string(s->nick_tries) + " tries: /nick name picks one");
            return;
        }
        std::string next = s->nick_tries++ == 0 && !s->cfg.altnick.empty() ? s->cfg.altnick
                                                                           : s->nick + "_";
        print(s->status, LK::ERROR, "Nick " + m.p(1) + " in use, trying " + next);
        s->nick = next;
        s->send("NICK " + next);
        return;
    }
    if (cmd == "353") {  // NAMES
        Buffer* b = find(s, m.p(2));
        if (s->names_asked.count(s->lower(m.p(2))) || s->names_asked.count("*")) {
            auto& got = s->names_got[s->lower(m.p(2))];
            got.first = m.p(2);
            for (auto& n : split(m.p(3), ' ')) got.second.push_back(n.substr(0, n.find('!')));
        }
        if (!b) return;
        for (auto& n : split(m.p(3), ' ')) {
            size_t k = 0;
            while (k < n.size() && s->prefix_chars.find(n[k]) != std::string::npos) k++;
            std::string nick = n.substr(k);  // userhost-in-names: nick!user@host
            size_t bang = nick.find('!');
            add_nick(b, nick.substr(0, bang), n.substr(0, k), bang == std::string::npos ? "" : nick.substr(bang + 1));
        }
        return;
    }
    if (cmd == "366") {
        Buffer* b = find(s, m.p(1));
        bool asked = s->names_asked.erase(s->lower(m.p(1)));
        if (m.p(1) == "*") {  // a NAMES of everything ends once
            for (auto& [k, got] : s->names_got) names_print(*this, reply_buf(), s, got.first, got.second);
            s->names_got.clear();
        } else if (auto it = s->names_got.find(s->lower(m.p(1))); it != s->names_got.end()) {
            names_print(*this, reply_buf(), s, it->second.first, it->second.second);
            s->names_got.erase(it);
        } else if (asked)
            print(reply_buf(), LK::INFO, "No users to show in " + m.p(1));
        if (b) notify(Ev::BUFFER, b), dirty = true;
        // WHOX after our own join: accounts, real names, away and bots for the nick list (not for huge channels)
        // (no_implicit_names: after any NAMES, the join had none)
        if (b && b->joined && s->names_off()) b->names_got = true, s->who_auto.insert(s->lower(b->name));
        if (b && s->who_auto.count(s->lower(b->name))) {
            if (s->isupport.count("WHOX") && b->nicks.size() <= 500) s->send("WHO " + b->name + " %tcuhnfar,777", true);
            else s->who_auto.erase(s->lower(b->name));
        }
        return;
    }
    if (cmd == "354" && m.p(1) == "777" && m.params.size() >= 9) {  // me 777 #chan user host nick flags account :realname
        Buffer* b = find(s, m.p(2));
        if (!b) return;
        auto it = b->nicks.find(s->lower(m.p(5)));
        if (it == b->nicks.end()) return;
        NickEntry& e = it->second;
        const std::string& fl = m.p(6);
        std::string bot = s->isupport.count("BOT") ? s->isupport["BOT"] : "";
        e.host = m.p(3) + "@" + m.p(4), e.away = !fl.empty() && fl[0] == 'G';
        e.account = m.p(7) == "0" ? "" : m.p(7), e.realname = m.params.back();
        e.bot = !bot.empty() && fl.find(bot[0]) != std::string::npos;
        return;
    }
    if (cmd == "354" && m.p(1) == "778" && m.params.size() >= 8) {  // me 778 user host nick flags account :realname
        const std::string& fl = m.p(5);
        std::string bot = s->isupport.count("BOT") ? s->isupport["BOT"] : "";
        each_entry(m.p(4), [&](NickEntry& e) {
            e.host = m.p(2) + "@" + m.p(3), e.away = !fl.empty() && fl[0] == 'G', e.account = m.p(6) == "0" ? "" : m.p(6), e.realname = m.params.back();
            e.bot = !bot.empty() && fl.find(bot[0]) != std::string::npos;
            return true;
        });
        return;
    }
    if (cmd == "315" && s->who_auto.erase(s->lower(m.p(1)))) {  // the end of our join's WHO: draw the list once
        if (Buffer* b = find(s, m.p(1))) notify(Ev::BUFFER, b), dirty = true;
        return;
    }
    if (cmd == "332" || cmd == "TOPIC") {
        bool num = cmd == "332";
        Buffer* b = find(s, m.p(num ? 1 : 0));
        if (num && (!b || !b->joined)) {  // asked about a channel you're not on: the theme's wording if it names the channel
            auto f = theme.formats.find("topic");
            bool own = f != theme.formats.end() && f->second.find("$chan") != std::string::npos;
            print(reply_buf(), LK::TOPIC, theme.format(own ? "topic" : "", "Topic of $chan: $text", {{"chan", m.p(1)}, {"text", m.p(2)}}));
        }
        if (!b) return;
        b->topic = m.p(num ? 2 : 1);
        if (!num || b->joined)
            line(b, LK::TOPIC, m.nick,  // "TOPIC #c :" (empty): the topic is gone
                 num ? theme.format("topic", "Topic: $text", {{"chan", b->name}, {"text", b->topic}}) : event_text(m, b->name, false), !num && is_me(m.nick));
        notify(Ev::BUFFER, b);
        return;
    }
    if (cmd == "331") {  // RPL_NOTOPIC, to a TOPIC query: none (anymore)
        Buffer* b = find(s, m.p(1));
        if (b) b->topic.clear(), notify(Ev::BUFFER, b);
        bool on = b && b->joined;
        line(on ? b : reply_buf(), LK::TOPIC, "", "No topic is set" + (on ? std::string() : " in " + m.p(1)));
        return;
    }
    if (cmd == "333") {  // RPL_TOPICWHOTIME: who set the topic and when (a nick, or nick!user@host)
        Buffer* b = find(s, m.p(1));
        std::string who = m.p(2), host;
        if (size_t bang = who.find('!'); bang != std::string::npos) host = who.substr(bang + 1), who.erase(bang);
        time_t t = (time_t)atoll(m.p(3).c_str());
        if (who.empty()) return;
        std::string def = std::string("Topic set by $nick") + (t > 0 ? " on $date" : "");  // $host is for a theme's own wording
        print(b && b->joined ? b : reply_buf(), LK::INFO, theme.format("topic_set", def.c_str(),
              {{"nick", who}, {"host", host}, {"chan", m.p(1)}, {"date", fmt_time(t, "%Y-%m-%d %H:%M")}, {"ctime", fmt_time(t, "%a %b %e %H:%M:%S %Y")}}));
        return;
    }
    // 324 prints on join too (like TheLounge), next to the creation time
    if (cmd == "324") {
        Buffer* b = find(s, m.p(1));
        if (b) b->modes = m.p(2).substr(m.p(2).rfind('+', 0) == 0), notify(Ev::BUFFER, b), dirty = true;
        std::string args;
        for (size_t i = 2; i < m.params.size(); i++) args += (i > 2 ? " " : "") + m.params[i];
        print(b && b->joined ? b : reply_buf(), LK::INFO, "Channel " + m.p(1) + " modes: [" + args + "]");
        return;
    }
    if (cmd == "329") {
        Buffer* b = find(s, m.p(1));
        time_t t = (time_t)atoll(m.p(2).c_str());
        if (t > 0) print(b && b->joined ? b : reply_buf(), LK::INFO, theme.format("created", "Channel $chan created $date",
                         {{"chan", m.p(1)}, {"date", fmt_time(t, "%Y-%m-%d %H:%M:%S")}, {"ctime", fmt_time(t, "%a %b %e %H:%M:%S %Y")}}));
        return;
    }
    if (cmd == "221") {  // letters only: a stray byte after them showed in the status bar
        s->umodes.clear();
        for (char ch : m.p(1)) if (isalpha((unsigned char)ch)) s->umodes += ch;
        Buffer* tb = typed_buf();  // a typed /mode nick answers in that tab; the one at connect goes to status
        print(tb ? tb : s->status, LK::INFO, "Your user mode is [+" + s->umodes + "]");
        dirty = true;
        return;
    }

    // in a netsplit / netjoin batch: gathered for its one line per tab
    Server::Split* in_split = nullptr;
    if (auto bt = m.tags.find("batch"); bt != m.tags.end())
        if (auto f = s->splits.find(bt->second); f != s->splits.end() && f->second.join == (cmd == "JOIN")) in_split = &f->second;
    if (cmd == "JOIN") {
        const std::string& ch = m.p(0);
        if (is_me(m.nick)) {
            // only a /join of ours takes focus: autojoin and rejoins open in the background, so typing isn't split across tabs
            bool fresh = s->join_focus.erase(s->lower(ch)) && !find(s, ch);
            Buffer* b = open(s, BT::CHANNEL, ch);
            b->joined = true;
            autojoin_sync(s, b->name, true);
            b->nicks.clear();
            b->sync_until = time(nullptr) + 60;  // until 30s after the MODE reply; 60s if it never comes (Twitch)
            catch_up(s, b, ch);
            quiet_add = true, line(b, LK::JOIN, m.nick, "You have joined " + ch, true), quiet_add = false;
            b->join_line = b->added - 1;
            s->av_sync.erase(s->lower(ch));
            if (!s->twitch()) s->send("MODE " + ch, true);  // Twitch: 421 unknown command
            b->names_got = false;
            if (s->names_off()) add_nick(b, m.nick, "", host_of(m));  // no NAMES comes: us, and who joins from now on, until tick() or /names asks
            else if (!s->twitch()) s->who_auto.insert(s->lower(ch));
            if (fresh) select(b);  // the webchat follows too
            plugin_emit("join", s, ch, {{"nick", m.nick}, {"host", host_of(m)}, {"self", true}});
            return;
        }
        Buffer* b = find(s, ch);
        if (!b) return;
        avatar_forget(s, m.nick);  // a nick that was someone else's; its own comes after this
        add_nick(b, m.nick, "", host_of(m));
        if (s->caps.count("extended-join")) {  // JOIN #chan account :real name
            NickEntry& e = b->nicks[s->lower(m.nick)];
            e.account = m.p(1) == "*" ? "" : m.p(1);
            if (m.params.size() > 2) e.realname = m.p(2);
        } else if (s->caps.count("account-notify") && s->isupport.count("WHOX") && b->nicks.size() <= 500) {
            // account-notify without extended-join: ask for the joiner's account (778 below), low priority; ponytail: one WHO per join, no batching
            s->send("WHO " + m.nick + " %tuhnfar,778", true), s->who_auto.insert(s->lower(m.nick));
        }
        if (in_split) { if (!hide_jpq) in_split->who[b->name].push_back(m.nick); }
        else line(b, LK::JOIN, m.nick, event_text(m, ch, false, &theme));
        notify(Ev::BUFFER, b);
        plugin_emit("join", s, ch, {{"nick", m.nick}, {"host", host_of(m)}, {"account", b->nicks[s->lower(m.nick)].account}, {"self", false}});
        return;
    }
    if (cmd == "PART" || cmd == "KICK") {
        bool kick = cmd == "KICK";
        Buffer* b = find(s, m.p(0));
        if (!b) return;
        std::string who = kick ? m.p(1) : m.nick, why = m.p(kick ? 2 : 1);
        b->nicks.erase(s->lower(who)), b->typing.erase(s->lower(who));
        if (is_me(who)) b->joined = false, b->nicks.clear();
        if (!is_me(who)) avatar_forget(s, who);
        else for (auto it = s->avatars.begin(); it != s->avatars.end();) avatar_forget(s, (it++)->first);
        line(b, LK::PART, who, event_text(m, b->name, false), is_me(who));
        notify(Ev::BUFFER, b);
        plugin_emit("part", s, b->name, {{"nick", who}, {"reason", why}, {"self", is_me(who)}, {"kick", kick}, {"by", kick ? m.nick : ""}});
        if (kick && is_me(who) && opt_on(s, "rejoin_on_kick", false)) {  // a ban makes it fail once (474), no loop
            std::string key;
            for (auto& e : s->cfg.autojoin)
                if (auto w = split(e, ' '); w.size() > 1 && s->lower(w[0]) == s->lower(b->name)) key = " " + w[1];
            print(b, LK::INFO, "Rejoining " + b->name + " (rejoin_on_kick)");
            s->send("JOIN " + b->name + key);
        }
        return;
    }
    if (cmd == "QUIT") {
        s->avatars.erase(s->lower(m.nick));
        for (auto& bp : bufs) {
            Buffer* b = bp.get();
            if (b->srv != s) continue;
            bool in = b->nicks.erase(s->lower(m.nick)) ||
                      (b->type == BT::QUERY && s->lower(b->name) == s->lower(m.nick));
            if (!in) continue;
            b->typing.erase(s->lower(m.nick));
            if (b->type == BT::QUERY && !on_notify(s, m.nick)) s->online[s->lower(m.nick)] = false;  // its "has quit" says it: no "is offline" after
            if (in_split) { if (!hide_jpq) in_split->who[b->name].push_back(m.nick); }
            else line(b, LK::QUIT, m.nick, event_text(m, b->name, false));
            notify(Ev::BUFFER, b);
        }
        plugin_emit("quit", s, "", {{"nick", m.nick}, {"host", host_of(m)}, {"reason", m.p(0)}});
        if (s->lower(m.nick) == s->lower(s->keep)) keep_grab(s);
        return;
    }
    if (cmd == "NICK") {
        const std::string& nn = m.p(0);
        bool me = is_me(m.nick);
        if (me) s->nick = nn, remember_nick(s, nn);
        if (me && !s->keep.empty()) {  // ours again; or another one, typed or given by services: no fight over it
            bool got = is_me(s->keep);
            keep_stop(s);
            // IDENTIFY without an account name was for the nick we had: say it again as the right one
            if (got && s->cfg.auto_identify && !s->cfg.nickserv_pass.empty() && !s->sasl_ok && s->account.empty())
                s->send("PRIVMSG NickServ :IDENTIFY " + s->cfg.nickserv_pass), s->ident_at = time(nullptr);
        }
        auto e = s->e2e.find(irc_lower(m.nick));  // the session follows the nick
        if (e != s->e2e.end() && !me) {
            E2E moved = e->second;
            moved.nick = nn;
            s->e2e.erase(e);
            s->e2e[irc_lower(nn)] = moved;
        }
        if (auto a = s->avatars.extract(s->lower(m.nick)); s->avatars.erase(s->lower(nn)), a) a.key() = s->lower(nn), s->avatars.insert(std::move(a));
        bool shown = false;  // your own change also lands in the tab you're on (a query, *raw...)
        for (auto& bp : bufs) {
            Buffer* b = bp.get();
            if (b->srv != s) continue;
            auto it = b->nicks.find(s->lower(m.nick));
            bool query = b->type == BT::QUERY && s->lower(b->name) == s->lower(m.nick);
            if (it == b->nicks.end() && !query && !(me && b->type == BT::STATUS)) continue;
            b->typing.erase(s->lower(m.nick));  // the next "active" comes under the new nick
            if (it != b->nicks.end()) {
                NickEntry e = it->second;
                e.nick = nn;
                b->nicks.erase(it);
                b->nicks[s->lower(nn)] = e;
            }
            if (query) {
                query_watch(s, m.nick, false), b->name = nn, query_watch(s, nn, true);
                s->online[s->lower(nn)] = true;  // it just spoke
            }
            line(b, LK::NICK, m.nick, event_text(m, b->name, me), me);
            if (auto sp = b->spoke.find(s->lower(m.nick)); sp != b->spoke.end()) {  // they spoke under the old name
                time_t t = sp->second;
                b->spoke.erase(sp), b->spoke[s->lower(nn)] = t;
            }
            shown |= b == active;
            notify(Ev::BUFFER, b);
        }
        if (me && !shown && active && active->srv == s)
            line(on_screen(s), LK::NICK, m.nick, "You are now known as " + nn, true), notify(Ev::BUFFER, active);
        plugin_emit("nick", s, "", {{"nick", m.nick}, {"new", nn}, {"self", me}});
        if (!me && s->lower(m.nick) == s->lower(s->keep)) keep_grab(s);
        return;
    }
    if (cmd == "MODE") {
        const std::string& tgt = m.p(0);
        if (!s->is_chan(tgt)) {
            if (is_me(tgt)) {  // user modes
                bool add = true;
                for (char ch : m.p(1)) {
                    if (ch == '+' || ch == '-') { add = ch == '+'; continue; }
                    if (!isalpha((unsigned char)ch)) continue;
                    size_t at = s->umodes.find(ch);
                    if (add && at == std::string::npos) s->umodes += ch;
                    if (!add && at != std::string::npos) s->umodes.erase(at, 1);
                }
                // in the server tab, whoever set it (a /mode, umodes on connect, the server, services)
                std::string mc = m.p(1);
                mc.erase(std::remove_if(mc.begin(), mc.end(), [](char ch) { return ch != '+' && ch != '-' && !isalpha((unsigned char)ch); }), mc.end());
                print(s->status, LK::INFO, "Mode change [" + mc + "] for user " + s->nick + (s->umodes.empty() ? "" : ", your user mode is now [+" + s->umodes + "]"));
                dirty = true;
            }
            return;
        }
        Buffer* b = find(s, tgt);
        if (!b) return;
        std::string grp[3];  // A, B, C of CHANMODES; not split(): it drops an empty one ("b,,l,imn") and the rest would move up
        std::istringstream cm(s->chanmodes);
        for (auto& g : grp) std::getline(cm, g, ',');
        const auto& [A, B, C] = grp;
        bool add = true;
        size_t arg = 2;
        for (char ch : m.p(1)) {
            if (ch == '+' || ch == '-') { add = ch == '+'; continue; }
            size_t pm = s->prefix_modes.find(ch);
            if (pm != std::string::npos && pm < s->prefix_chars.size()) {  // a malformed PREFIX= has fewer chars
                auto it = b->nicks.find(s->lower(m.p(arg++)));
                if (it == b->nicks.end()) continue;
                std::string& pf = it->second.prefix;
                char pc = s->prefix_chars[pm];
                size_t at = pf.find(pc);
                if (add && at == std::string::npos) pf += pc;
                if (!add && at != std::string::npos) pf.erase(at, 1);
                std::sort(pf.begin(), pf.end(), [&](char x, char y) {
                    return s->prefix_chars.find(x) < s->prefix_chars.find(y);
                });
            } else if (A.find(ch) != std::string::npos) {  // list modes (+b...): not a channel setting
                arg++;
            } else {
                // +k/+l take an argument but are still settings the title shows, as 324 lists them
                if (B.find(ch) != std::string::npos || (add && C.find(ch) != std::string::npos)) arg++;
                size_t at = b->modes.find(ch);
                if (add && at == std::string::npos) b->modes += ch;
                if (!add && at != std::string::npos) b->modes.erase(at, 1);
            }
        }
        line(b, LK::MODE, m.nick, event_text(m, tgt, false), is_me(m.nick));  // yours aren't noise: /quiet and the fold leave them
        notify(Ev::BUFFER, b);
        return;
    }
    if (cmd == "AWAY") {
        for (auto& b : bufs) {
            if (b->srv != s) continue;
            auto it = b->nicks.find(s->lower(m.nick));
            if (it != b->nicks.end()) it->second.away = !m.params.empty(), notify(Ev::BUFFER, b.get());
        }
        dirty = true;
        return;
    }
    if (cmd == "BOUNCER") {  // soju.im/bouncer-networks: only what we asked for
        if (m.p(0) == "NETWORK" && s->cfg.netid.empty() && s->caps.count("soju.im/bouncer-networks-notify")) bouncer_network(s, m);
        return;
    }
    if (cmd == "CHATHISTORY") {  // a TARGETS reply: someone wrote while we were away; an open tab asks for its own
        const std::string& who = m.p(1);
        if (m.p(0) != "TARGETS" || who.empty() || who[0] == '*' || s->is_chan(who) || find(s, who)) return;
        time_t shut = query_closed(s, who), newest = parse_server_time(m.p(2));
        if (shut && newest && newest <= shut) return;  // closed after the last thing said: it stays closed
        s->send("CHATHISTORY AFTER " + who + " timestamp=" + iso_utc(std::max(s->hist_since, shut), ".000Z") + " " +
                std::to_string(std::max(1, std::min(atoi(opt(s, "history_fetch", "100").c_str()), 500))), true);
        return;
    }
    if (cmd == "BATCH") {  // remember chathistory and ZNC buffer batches: their lines are replays
        const std::string& ref = m.p(0);
        if (ref.size() < 2) return;
        std::string id = ref.substr(1);
        if (ref[0] == '+' && (m.p(1).find("chathistory") != std::string::npos || m.p(1) == "znc.in/playback")) {
            s->hist_batches[id] = m.p(2);
            if (Buffer* b = find(s, m.p(2))) b->replay_from = b->added;
        } else if (ref[0] == '+' && m.p(1) == "draft/multiline" && m.params.size() > 2)
            s->multi[id] = Server::Multi{m, "PRIVMSG", {}};
        else if (ref[0] == '+' && (m.p(1) == "netsplit" || m.p(1) == "netjoin"))
            s->splits[id] = Server::Split{m.p(1) == "netjoin", m.p(2), m.p(3), {}};
        else if (ref[0] == '-') {
            if (auto sp = s->splits.find(id); sp != s->splits.end()) {
                for (auto& [name, nicks] : sp->second.who)
                    if (Buffer* b = find(s, name)) line(b, sp->second.join ? LK::JOIN : LK::QUIT, "", split_text(sp->second, nicks));
                s->splits.erase(sp);
            }
            bouncer_report(s);  // the end of soju's network list
            // what a join's replay brought was said before it: above "You have joined", where it happened
            if (auto h = s->hist_batches.find(id); h != s->hist_batches.end())
                if (Buffer* b = find(s, h->second); b && b->join_line >= 0) {
                    long long n = (long long)b->lines.size(), j = b->join_line - (b->added - n), from = b->replay_from - (b->added - n);
                    if (j >= 0 && from > j && from < n) {
                        std::rotate(b->lines.begin() + j, b->lines.begin() + from, b->lines.end());
                        notify(Ev::CLEAR, b), dirty = true;  // the webchat takes the tab's lines again
                    }
                    b->join_line = -1;  // only the replay that follows the join
                }
            s->hist_batches.erase(id), s->batch_labels.erase(id);
            auto mu = s->multi.find(id);
            if (mu == s->multi.end()) return;
            // draft/multiline: one message of many lines, each shown as a line of its own (with the batch's
            // time, msgid and, inside a chathistory batch, that batch: a replay stays a replay)
            Server::Multi done = std::move(mu->second);
            s->multi.erase(mu);
            for (auto& text : done.lines) {
                Msg x;
                x.tags = done.open.tags, x.prefix = done.open.prefix, x.nick = done.open.nick;
                x.cmd = done.cmd, x.params = {done.open.p(2), text};
                handle(s, x);
                if (s->state == SS::DISCONNECTED) return;
            }
        }
        return;
    }
    if (cmd == "CHGHOST") {
        if (m.p(0).empty() || m.p(1).empty()) return;  // no user or host: nothing to show or keep
        // a line in every channel you share. Someone else's is noise (/quiet hides it, eventshidemgr's hosts folds it);
        // yours (+x, a vhost) is self, so never folded or hidden
        bool me = is_me(m.nick);
        for (auto& b : bufs)
            if (b->srv == s && b->type == BT::CHANNEL && b->nicks.count(s->lower(m.nick)))
                line(b.get(), LK::HOST, m.nick, (me ? std::string("You") : m.nick) + " changed host to " + m.p(0) + "@" + m.p(1), me);
        set_host(*this, s, m.nick, m.p(0) + "@" + m.p(1));
        return;
    }
    if (cmd == "ACCOUNT") {  // account-notify: logged in as p(0), "*" = logged out
        std::string a = m.p(0) == "*" ? "" : m.p(0);
        each_entry(m.nick, [&](NickEntry& e) { bool ch = e.account != a; e.account = a; return ch; });
        if (is_me(m.nick) && !a.empty()) s->markread_off = false;  // our own login (NickServ, services): read markers work now, with or without a 900
        return;
    }
    if (cmd == "SETNAME") {
        if (m.p(0).empty()) return;  // no name: nothing to show or keep
        if (!is_me(m.nick))  // someone else's: a line in every channel you share, folded and hidden as a host change is
            for (auto& b : bufs)
                if (b->srv == s && b->type == BT::CHANNEL && b->nicks.count(s->lower(m.nick)))
                    line(b.get(), LK::HOST, m.nick, m.nick + " changed real name to " + m.p(0));
        each_entry(m.nick, [&](NickEntry& e) { bool ch = e.realname != m.p(0); e.realname = m.p(0); return ch; });
        if (is_me(m.nick)) print(reply_buf(), LK::INFO, "Your real name is now: " + m.p(0));
        return;
    }
    // soju's own keys (pinned, muted, blocked), told to every client on the network. blocked is its ignore list: METADATA nick
    // soju.im/blocked * 1, all of them when we subscribe (then the 770) and each change from then on, ours or another client's
    if (const std::string& key = m.p(cmd == "761" ? 2 : 1); (cmd == "METADATA" || cmd == "761" || cmd == "770") && key.rfind("soju.im/", 0) == 0) {
        if (key != "soju.im/blocked" || !s->caps.count("draft/metadata-2")) return;
        if (cmd == "770") s->blocks = true;
        if (cmd != "METADATA") return;
        std::string who = m.p(0), k = s->lower(who);
        bool on = m.p(3) == "1", news = on ? s->blocked.insert(k).second : s->blocked.erase(k) > 0;
        if (news && s->blocks) did(reply_buf(), (on ? "Ignoring " : "No longer ignoring ") + who + " on " + s->cfg.name + " (kept by the bouncer, for all your clients there)");
        return;
    }
    // METADATA nick avatar * :url, or the same after a 761 and our nick (a GET, a SET; Ergo's news). No url, 766: they have none
    if ((cmd == "METADATA" && m.p(1) == "avatar") || ((cmd == "761" || cmd == "766") && m.p(2) == "avatar")) {
        size_t i = cmd != "METADATA";
        std::string who = m.p(i) == "*" ? s->nick : m.p(i), k = s->lower(who), url = cmd == "766" ? "" : m.p(i + 3);
        if (s->is_chan(who) || !opt_on(s, "avatars", true)) return;
        if (!url.empty() && !bad_value("general", "avatar_url", url).empty()) url.clear();  // not an https:// address: no picture
        bool asked = s->av_ask.erase(k), had = s->avatars.count(k), changed = (had ? s->avatars[k] : "") != url;
        if (url.empty()) s->avatars.erase(k);
        else s->avatars[k] = url;
        if (asked) {
            print(reply_buf(), LK::INFO, (is_me(who) ? "Your picture on " + s->cfg.name : who + "'s picture") + ": " + (url.empty() ? "none" : url));
            if (is_me(who) && !url.empty()) avatar_keep(s, url);
            if (!is_me(who)) avatar_forget(s, who);  // asked about a stranger
        } else if (!i && is_me(who) && url.empty() && (had || !s->av_sent.empty())) {  // not our doing: an oper, or another client on this session
            print(s->status, LK::INFO, "Your picture was taken away on " + s->cfg.name + ": /avatar sets another");
            s->av_sent.clear(), avatar_keep(s, "off");
        }
        if (changed) avatar_changed(s, k);
        return;
    }
    if (cmd == "770") return;  // subscribed
    if (cmd == "774") {  // too big a channel to send its avatars with the join: ask in p(2) seconds, once per join
        s->av_sync.insert({s->lower(m.p(1)), time(nullptr) + std::min(std::max(atoi(m.p(2).c_str()), 1), 3600)});
        return;
    }
    if (cmd == "RENAME") {  // draft/channel-rename: RENAME #old #new :reason, the tab, its key and autojoin follow
        Buffer* b = find(s, m.p(0));
        if (!b || m.p(1).empty()) return;
        std::string old = b->name, nn = m.p(1);
        auto k = s->chan_keys.find(s->lower(old));
        if (k != s->chan_keys.end()) s->chan_keys[s->lower(nn)] = k->second, s->chan_keys.erase(s->lower(old));
        for (auto& e : s->cfg.autojoin) {
            auto w = split(e, ' ');
            if (!w.empty() && s->lower(w[0]) == s->lower(old)) e = nn + (w.size() > 1 ? " " + w[1] : "");
        }
        if (auto w = s->who_auto.find(s->lower(old)); w != s->who_auto.end()) s->who_auto.erase(w), s->who_auto.insert(s->lower(nn));
        b->name = nn;
        line(b, LK::INFO, m.nick, "Channel " + old + " is now " + nn + (m.p(2).empty() ? "" : " (" + m.p(2) + ")") +
                                       (s->cfg.autojoin.empty() ? "" : ": /autojoin snap keeps the new name"));
        notify(Ev::BUFFER, b), dirty = true;
        return;
    }
    if (cmd == "MARKREAD") {  // draft/read-marker: read up to this time on some client of ours
        Buffer* b = find(s, m.p(0));
        time_t t = b && m.p(1).rfind("timestamp=", 0) == 0 ? parse_server_time(m.p(1).substr(10)) : 0;
        if (!t || t <= b->read_ts) return;
        b->read_ts = t, b->read_sent = std::max(b->read_sent, t);
        time_t newest = 0;
        for (auto it = b->lines.rbegin(); it != b->lines.rend(); ++it)
            if (it->kind == LK::MSG || it->kind == LK::ACTION || it->kind == LK::NOTICE) { newest = it->ts; break; }
        if (t >= newest && (b->activity || b->unread)) b->activity = 0, b->unread = 0, notify(Ev::BUFFER, b), dirty = true;
        return;
    }
    if (cmd == "REDACT") {  // draft/message-redaction: REDACT target msgid [:reason]
        bool self = is_me(m.nick);
        Buffer* b = s->is_chan(m.p(0)) ? find(s, m.p(0)) : find(s, self ? m.p(0) : m.nick);
        Line* l = by_msgid(b, m.p(1));
        if (!l && !s->is_chan(m.p(0)))  // a private one shown in a channel's tab
            if ((b = whisper_buf(s, m.p(1), self ? m.p(0) : m.nick))) l = by_msgid(b, m.p(1));
        if (!l) return;
        bool own = s->lower(l->nick) == s->lower(m.nick);
        // the log keeps the message as it was said, and now who took it back: a deleted message can't hide abuse from the one who logs it
        log_line(b, Line{time(nullptr), LK::INFO, "", m.nick + " deleted " + (own ? "their" : l->nick + "'s") + " message " + reply_snippet(l->text) + (m.p(2).empty() ? "" : " (" + m.p(2) + ")")});
        l->text = "\x1d\x03" "14[message deleted" + (own ? std::string() : " by " + m.nick) + (m.p(2).empty() ? "" : ": " + m.p(2)) + "]\x0f";
        l->hilight = false;
        dirty = true, notify(Ev::CLEAR, b);  // the webchat draws the tab again
        return;
    }
    if (cmd == "REGISTER" || cmd == "VERIFY") {  // draft/account-registration: SUCCESS|VERIFICATION_REQUIRED account :message
        print(reply_buf(), LK::INFO, m.last());
        if (m.p(0) == "SUCCESS" && !s->reg_pass.empty() && s->cfg.sasl_user.empty()) {  // SASL logs in next time
            std::string sec = "server." + s->cfg.name;
            s->cfg.sasl_user = cfg[sec]["sasl_user"] = unsaved[sec]["sasl_user"] = m.p(1);
            s->cfg.sasl_pass = cfg[sec]["sasl_pass"] = unsaved[sec]["sasl_pass"] = s->reg_pass;
            print(reply_buf(), LK::INFO, "sasl_user and sasl_pass are set for " + s->cfg.name + ": /save to log in with SASL next time");
        }
        if (m.p(0) == "SUCCESS") s->reg_pass.clear();
        return;
    }
    if (cmd == "FAIL" || cmd == "WARN" || cmd == "NOTE") {  // standard replies: CMD CODE [context...] :description
        if (cmd == "FAIL" && m.p(0) == "BOUNCER" && !s->cfg.netid.empty() && s->state != SS::CONNECTED) {  // the BIND failed
            print(s->status, LK::ERROR, "Bouncer: " + m.last() + (m.p(1) == "INVALID_NETID" ? " (deleted there? /server del " + s->cfg.name + ")" : ""));
            s->user_quit = true, s->send_now("QUIT");
            disconnect(s, "");
            return;
        }
        // read markers need an account here: stop sending them (and saying so on every line) until we log in
        if (cmd == "FAIL" && m.p(0) == "MARKREAD" && m.p(1) == "ACCOUNT_REQUIRED") { s->markread_off = true; return; }
        // our own history fetch for a query whose nick is offline (SekurIRCd: INVALID_TARGET): no history, not an error
        if (cmd == "FAIL" && m.p(0) == "CHATHISTORY" && m.p(1) == "INVALID_TARGET" && !s->is_chan(m.p(2)) && !typed_buf()) return;
        std::string ctx;
        for (size_t i = 2; i + 1 < m.params.size(); i++) ctx += " " + m.params[i];
        Buffer* b = typed_buf();  // else the first open tab its context names, else status
        for (size_t i = 2; !b && i + 1 < m.params.size(); i++) b = find(s, m.p(i));
        print(b ? b : s->status, cmd == "NOTE" ? LK::INFO : LK::ERROR,
              (cmd == "WARN" ? "Warning: " : "") + (m.p(0) == "*" || m.p(0).empty() ? "" : m.p(0) + ": ") +
                  (m.params.size() > 2 ? m.params.back() : m.p(1)) + " (" + m.p(1) + ctx + ")");
        if (cmd == "FAIL" && m.p(0) == "REGISTER") s->reg_pass.clear();
        if (cmd == "FAIL" && m.p(0) == "METADATA") s->av_ask.clear(), s->av_sent.clear();
        return;
    }
    if (cmd == "730" || cmd == "731") {  // MONITOR: :nick!u@h,... online / :nick,... offline
        for (auto& who : split(m.last(), ','))
            if (!who.empty()) notify_seen(s, who.substr(0, who.find('!')), cmd == "730", who.find('!') == std::string::npos ? "" : who.substr(who.find('!') + 1));
        return;
    }
    if (cmd == "734") { print(s->status, LK::ERROR, "/notify: " + m.last() + " (" + m.p(1) + " at most)"); return; }
    if (cmd == "303" && s->ison_wait > 0) {  // our ISON: the watched nicks that are on
        s->ison_wait--;
        std::set<std::string> on;
        for (auto& n : split(m.p(1), ' ')) on.insert(s->lower(n));
        // ponytail: the nicks of the last ISON asked; two in flight (a minute apart) would mix them
        for (auto& n : split(s->ison_asked, ' '))
            if (!n.empty()) notify_seen(s, n, on.count(s->lower(n)) > 0);
        return;
    }
    if ((cmd == "376" || cmd == "422") && !s->motd_done) s->motd_done = true, notify_start(s), history_targets(s);  // 005 is in by now; then printed as usual
    if (cmd == "352") set_host(*this, s, m.p(5), m.p(2) + "@" + m.p(3));  // WHO; then printed as usual
    if (cmd == "302" && !s->kb_wait.empty()) {  // USERHOST for a /kickban: "nick*=+user@host"
        KickBan kb = s->kb_wait.front();
        std::string uh;
        bool others = false;
        for (auto& e : split(m.p(1), ' ')) {
            size_t eq = e.find('=');
            if (eq == std::string::npos || e.size() < eq + 3) continue;
            std::string n = e.substr(0, eq);
            if (!n.empty() && n.back() == '*') n.pop_back();
            if (s->lower(n) == s->lower(kb.nick)) uh = e.substr(eq + 2);
            else others = true;
        }
        if (!uh.empty() || !others) {  // else someone else's USERHOST (/quote): printed as usual
            s->kb_wait.pop_front();
            Buffer* b = find(s, kb.chan);
            if (b && uh.empty()) print(b, LK::ERROR, kb.nick + " is no longer on IRC");
            else if (b) kickban(s, b, kb, uh);
            return;
        }
    }
    if (s->twitch() && twitch_handle(s, m, ts)) return;  // twitch.cpp
    if ((cmd == "PRIVMSG" || cmd == "NOTICE" || cmd == "JOIN") && !m.nick.empty() && !is_me(m.nick))  // back: an offline query may send again
        if (auto it = s->online.find(s->lower(m.nick)); it != s->online.end() && !it->second) notify_seen(s, m.nick, true);
    if ((cmd == "PRIVMSG" || cmd == "NOTICE") && m.tags.count("batch")) {  // a draft/multiline line: kept for its batch's end
        auto mu = s->multi.find(m.tags.at("batch"));
        if (mu != s->multi.end()) {
            auto& ls = mu->second.lines;
            if (m.tags.count("draft/multiline-concat") && !ls.empty()) ls.back() += m.p(1);
            else ls.push_back(m.p(1));
            mu->second.cmd = cmd;
            return;
        }
    }
    if (bool strip = false; ignore_drops(s, m, &strip)) return;
    else if (strip) const_cast<Msg&>(m).params[1] = mirc_strip(m.p(1));  // ponytail: m is the read loop's own Msg, so the colors come off in place
    auto tagv = [&](const char* name) {  // a client tag, final or draft: "reply" -> +reply or +draft/reply
        auto t = m.tags.find(std::string("+") + name);
        if (t == m.tags.end()) t = m.tags.find(std::string("+draft/") + name);
        return t == m.tags.end() ? std::string() : t->second;
    };
    // STATUSMSG: "@#chan", only those with that status or higher got it; the tab is #chan's
    auto unprefix = [&](std::string& t) {
        auto sm = s->isupport.find("STATUSMSG");
        const std::string& chars = sm != s->isupport.end() ? sm->second : s->prefix_chars;
        while (t.size() > 1 && chars.find(t[0]) != std::string::npos && s->is_chan(t.substr(1))) t.erase(0, 1);
    };
    if (cmd == "TAGMSG") {  // +typing, +draft/react
        std::string tgt = m.p(0);
        unprefix(tgt);
        bool self = is_me(m.nick);
        Buffer* b = s->is_chan(tgt) ? find(s, tgt) : find(s, self ? tgt : m.nick);
        std::string only;  // a reaction to a private line that is shown in its channel
        if (Buffer* cb = s->is_chan(tgt) ? nullptr : whisper_buf(s, tagv("reply"), self ? tgt : m.nick))
            b = cb, only = "\x02[only " + (self ? tgt : std::string("you")) + "]\x02 ";
        if (!b) return;
        auto ty = m.tags.find("+typing");
        if (ty != m.tags.end() && !self) {
            if (ty->second == "active") b->typing[s->lower(m.nick)] = now_ms() + 6000;
            else b->typing.erase(s->lower(m.nick));
            notify(Ev::BUFFER, b), dirty = true;
        }
        std::string react = tagv("react");
        if (!react.empty()) {
            Line* t = by_msgid(b, tagv("reply"));
            std::string to = !t ? "" : " to " + (t->self ? std::string("your") : t->nick + "'s") + " message " + reply_snippet(t->text);
            std::string did = (self ? std::string("You") : m.nick) + " reacted " + react, text = did + to;
            auto bt = m.tags.find("batch");
            bool replay = bt != m.tags.end() && s->hist_batches.count(bt->second);
            if (replay)  // after a restart the message it answers is unknown: told without the "to ..."
                for (auto& l : b->lines)
                    if (std::llabs((long long)(l.ts - ts)) <= 1 && mirc_strip(l.text).rfind(mirc_strip(did), 0) == 0) return;
            bool was = quiet_add;
            quiet_add = was || replay, line(b, LK::INFO, m.nick, only + text, self), quiet_add = was;
        }
        return;
    }
    if (cmd == "INVITE") {
        print(seen_buf(), LK::INFO, m.nick + " invites " + m.p(0) + " to " + m.p(1));
        if (is_me(m.p(0))) {
            ring(s, true);
            // invite_join: an ignored inviter never got here (/ignore -i); a channel we're in already isn't joined twice
            Buffer* jb = find(s, m.p(1));
            if (opt_on(s, "invite_join", false) && s->is_chan(m.p(1)) && !(jb && jb->joined) && !s->twitch()) {
                info_note(seen_buf(), "Joining " + m.p(1) + ", " + m.nick + " invited you (invite_join)");
                s->send("JOIN " + m.p(1));
            }
            plugin_emit("invite", s, "", {{"nick", m.nick}, {"channel", m.p(1)}});
        }
        return;
    }
    if (cmd == "PRIVMSG" || cmd == "NOTICE") {
        bool notice = cmd == "NOTICE";
        std::string tgt = m.p(0), text = m.p(1);
        unprefix(tgt);
        // said to part of the channel only (@#chan): the line says so, or it reads as said to everyone
        std::string only = tgt == m.p(0) ? "" : "\x02[" + m.p(0) + "]\x02 ";
        bool self = is_me(m.nick);
        if (self && is_me(tgt) && s->caps.count("echo-message")) {  // to ourselves: the echo and the delivery, one message
            auto id = m.tags.find("msgid");
            std::string key = id != m.tags.end() ? id->second : cmd + " " + text;
            time_t now = time(nullptr);
            if (key == s->to_self && now - s->to_self_at < 2) { s->to_self.clear(); return; }
            s->to_self = key, s->to_self_at = now;
        }
        auto bt = m.tags.find("batch");
        bool replay = bt != m.tags.end() && s->hist_batches.count(bt->second);
        bool server_msg = m.prefix.find('!') == std::string::npos && !m.prefix.empty();
        LK kind = notice ? LK::NOTICE : LK::MSG;
        // a NOTICE from a server while you are +o/+s: the *snotices tab, not your server tab. The source says it, not
        // the text ("*** Notice -- ..." is only some ircds' wording; Unreal's has none): like WeeChat, no address and
        // a dot, which a nick can't have. Labeled, it answers a command you typed (/quote CLASS): that command's tab.
        // Said to a channel, it is the channel's, as anyone else's notice there
        bool answer = notice && server_msg && label_id;
        bool snote = !answer && notice && server_msg && !s->is_chan(tgt) && m.prefix.find('@') == std::string::npos &&
                     m.prefix.find('.') != std::string::npos && s->state == SS::CONNECTED &&
                     s->umodes.find_first_of("os") != std::string::npos;
        bool locked = false;  // /e2e: decrypted
        if (!notice && e2e_line(text) && s->is_chan(tgt)) {
            auto e = s->chan_e2e.find(irc_lower(tgt));
            std::string plain;
            if (e != s->chan_e2e.end() && e2e_line_open(e->second, text, plain, e2e_aad_c(tgt, m.nick), irc_lower(tgt))) text = plain, locked = true;
            else text = std::string("[\xf0\x9f\x94\x92 encrypted message: can't decrypt, ") +
                        (e == s->chan_e2e.end() ? "no password (/e2e " + tgt + ")" : "wrong password?") + "]";
        } else if (!notice && e2e_line(text)) {
            auto e = s->e2e.find(irc_lower(self ? tgt : m.nick));
            std::string plain;
            // the sender is the one who invited when it is us and we invited, or it is them and we didn't
            if (e != s->e2e.end() && e2e_line_open(e->second.key, text, plain, e2e_aad_q(self == e->second.mine), "")) text = plain, locked = true;
            else text = std::string("[\xf0\x9f\x94\x92 encrypted message: can't decrypt, ") +
                        (e == s->e2e.end() ? "no /e2e session" : "wrong password?") + "]";
        }
        if (text.size() > 1 && text[0] == '\x01') {
            std::string ctcp = text.substr(1, text.find('\x01', 1) - 1);
            std::string verb = ctcp.substr(0, ctcp.find(' '));
            std::string arg = ctcp.size() > verb.size() ? ctcp.substr(verb.size() + 1) : "";
            if (verb == "ACTION") {
                kind = LK::ACTION;
                text = arg;
            } else if (replay) {
                return;  // old CTCP requests: neither shown nor answered
            } else if (verb == "DCC" && !notice) {
                if (!self) dcc_ctcp(s, m.nick, arg);
                return;
            } else if (verb.rfind("ISEKUR-E2E", 0) == 0) {
                if (!notice && !self && !locked) e2e_ctcp(s, m.nick, verb, arg);
                return;
            } else {
                time_t now = time(nullptr);
                std::string rep, note;
                // self: our own request or reply echoed back (echo-message); /ctcp already said it was sent
                if (self && !is_me(tgt)) return;
                if (!notice && (!self || is_me(tgt))) {
                    if (verb == "VERSION" && opt_on(s, "ctcp_version", true))
                        rep = "VERSION " + ctcp_version();
                    else if (verb == "PING" && opt_on(s, "ctcp_ping", true))
                        rep = "PING " + arg.substr(0, 64);
                    else if (verb == "TIME" && opt_on(s, "ctcp_time", true))
                        rep = "TIME " + fmt_time(now, "%a %b %d %H:%M:%S %Y %z");
                    // one reply per 2s per server: a CTCP flood must not get us
                    // killed for excess flood
                    if (!rep.empty() && now - s->ctcp_at < 2) rep.clear(), note = " (ignored: flood)";
                    else if (rep.empty()) note = " (no reply)";
                    if (!rep.empty()) {
                        s->ctcp_at = now;
                        s->send("NOTICE " + m.nick + " :\x01" + rep + "\x01");
                    }
                }
                if (notice && verb == "PING" && !arg.empty() &&
                    arg.find_first_not_of("0123456789") == std::string::npos) {
                    char rtt[48];
                    snprintf(rtt, sizeof rtt, "%.3fs", (now_ms() - atoll(arg.c_str())) / 1000.0);
                    arg = rtt;
                }
                Buffer* cb = typed_buf();  // a reply to your /ctcp goes where you typed it; the rest, the server tab
                print(cb ? cb : s->status, LK::INFO,
                      "CTCP " + verb + (notice ? " reply" : "") + " from " + m.nick +
                          (arg.empty() ? "" : ": " + arg) + note);
                return;
            }
        }
        // +draft/channel-context: a private message that belongs to a channel (a bot answering a command there) is shown in
        // it, marked, if we and they are in it. History replays and /e2e conversations stay in the query
        std::string whisper;  // the other side
        Buffer* ctx = nullptr;
        if (std::string cc = tagv("channel-context"); s->is_chan(cc) && !s->is_chan(tgt) && (self || is_me(tgt)) && !server_msg && !replay && !m.nick.empty()) {
            std::string peer = self ? tgt : m.nick;
            Buffer* cb = find(s, cc);
            // ponytail: with no_implicit_names, a sender the nick list hasn't got yet stays in the query
            if (cb && cb->joined && (self || cb->nicks.count(s->lower(m.nick))) && !s->e2e.count(irc_lower(peer)) && !e2e_line(m.p(1)))
                ctx = cb, whisper = peer, only = "\x02[only " + (self ? peer : std::string("you")) + "]\x02 ";
        }
        if (replay && !s->is_chan(tgt))  // already shown in its channel: not again in a query
            if (auto id = m.tags.find("msgid"); id != m.tags.end() && whisper_buf(s, id->second, self ? tgt : m.nick)) return;
        Buffer* b;
        bool ident = false;   // an answer to our automatic IDENTIFY
        bool opened = false;  // a query tab this message opens: closed again if a plugin hides the message
        if (ctx) {
            b = ctx;
            if (self) text = mask_services(tgt, text);
        } else if (s->is_chan(tgt)) {
            b = find(s, tgt);
            if (!b) b = s->status;
        } else if (notice && (server_msg || s->state != SS::CONNECTED || m.nick.empty())) {
            b = snote ? open(s, BT::QUERY, "*snotices") : answer ? reply_buf() : s->status;
        } else {
            std::string peer = self ? tgt : m.nick;
            if (self) text = mask_services(tgt, text);
            b = find(s, peer);
            // our automatic IDENTIFY and what NickServ says to it: the server tab, not a new NickServ tab
            std::string pl = s->lower(peer.substr(0, peer.find('@')));  // x@channels.undernet.org answers as X
            ident = s->ident_at && time(nullptr) - s->ident_at < 30 && (pl == "nickserv" || s->perform_to.count(pl));
            // a notice without a query: the server tab (like WeeChat), or the tab of the /command it answers
            if (!b && notice && !ident) b = typed_buf();
            if (!b) b = ident || notice ? s->status : (opened = true, open(s, BT::QUERY, peer));
        }
        bool hl = !self && !snote && !answer && !muted(b) && ((b->type == BT::QUERY || ctx) && !notice ? true : hilights(text, s->nick, ini_get(cfg, "server." + s->cfg.name, "hilight_words")));
        std::string who = m.nick.empty() ? s->cfg.host : m.nick;
        if (replay) {
            // the AFTER timestamp has 1s precision: skip what the log already showed
            std::string plain = mirc_strip(only + text);
            for (auto it = b->lines.rbegin(); it != b->lines.rend() && it->ts >= ts; ++it)  // newest first
                if (it->ts == ts && it->nick == who && mirc_strip(it->text) == plain) return;
            hl = false;  // old news: no alerts, no copies to window 1
        }
        if (b->typing.erase(s->lower(who))) notify(Ev::BUFFER, b);  // a message ends their typing; the webchat only knows if told
        // a handler that returns true hides the line (ponytail: own lines only reach plugins with echo-message)
        unsigned long long lid = replay ? 0 : ++line_seq;  // e.id: what isekur.embed points at
        if (lid) embed_pend = {lid, ""};
        // a plugin sees a private message as one, wherever it is shown: what it answers must not go to the channel
        std::string mark, acct;  // mark: "highlight", from a handler: this one is a highlight too
        if (auto a = m.tags.find("account"); a != m.tags.end()) acct = a->second;
        else if (auto ne = b->nicks.find(s->lower(who)); !s->caps.count("account-tag") && ne != b->nicks.end()) acct = ne->second.account;
        if (!replay && plugin_emit("message", s, ctx ? whisper : b->name, {{"nick", who}, {"host", host_of(m)}, {"account", acct}, {"text", text}, {"self", self}, {"hilight", hl},
                                                           {"notice", notice}, {"action", kind == LK::ACTION},
                                                           {"id", std::to_string(lid)}, {"opened", opened}, {"saved", on_disk(s)}}, &mark)) {
            if (opened) close(b);
            return;
        }
        hl = hl || (mark == "highlight" && !self && !muted(b));
        std::string rid = tagv("reply");
        if (!rid.empty()) {  // +draft/reply: "↪ alice: “what they said”" before the text
            Line* t = by_msgid(b, rid);
            if (t && t->self && !self && !muted(b) && !replay && !snote) hl = true;  // a reply to you is a mention
            text = "\x1d\x03" "14\xe2\x86\xaa " + (t ? t->nick + ": " + reply_snippet(t->text) : std::string("an earlier message")) + "\x0f " + text;
        }
        if (kind != LK::NOTICE && !self && !ctx) spoke_note(s, b, who, ts);
        Line l{ts, kind, who, only + text, self, hl};
        l.e2e = locked;
        if (snote || (kind == LK::NOTICE && b->name == "*snotices" && who.find('.') != std::string::npos))  // or the server's answer to a command typed there
            l.badge_kind = 's', l.hilight = !muted(b) && snote_parse(l).alert;  // colors the tab: no bell, no copy to window 1
        l.whisper = whisper;
        // a person's (or service's) notice to you is unread wherever it lands: the server tab, your last /command's.
        // Not what the connect, a join or our own IDENTIFY draw from services and bots
        if (notice && !self && !server_msg && !m.nick.empty() && is_me(tgt) && !ident && s->status->sync_until <= time(nullptr))
            l.to_me = std::none_of(bufs.begin(), bufs.end(), [&](auto& o) { return o->srv == s && o->type == BT::CHANNEL && o->sync_until > time(nullptr); });
        if (auto id = m.tags.find("msgid"); id != m.tags.end()) l.msgid = id->second;
        l.id = lid;
        if (lid && embed_pend.first == lid) l.embeds = std::move(embed_pend.second), embed_pend = {};
        if (s->twitch() && !self && !server_msg && twitch_user(b, m, l)) notify(Ev::BUFFER, b);
        bool was = quiet_add;
        quiet_add = was || replay, add(b, l), quiet_add = was;
        if (hl) ring(s);
        if (hl) hilight_out(b, s->is_chan(tgt) ? b->name : who, !s->is_chan(tgt));  // private: who it is, as a notice may be in any tab
        return;
    }
    // after our own QUIT the server's "Closing Link: host (Quit: bye)" is the goodbye, not a failure
    if (cmd == "ERROR") { print(s->status, s->user_quit ? LK::INFO : LK::ERROR, m.p(0)); return; }
    if (cmd == "464")  // then printed as usual
        print(s->status, LK::INFO, "Server password: password = ... in [server." + s->cfg.name + "] (ZNC: user/network:pass)");
    if (cmd == "WALLOPS") {  // with the server notices: oper chatter in one place
        Line wl{ts, LK::INFO, "", "\x02!" + (m.nick.empty() ? m.prefix : m.nick) + "!\x02 " + m.p(0)};
        wl.badge_kind = 's';
        add(open(s, BT::QUERY, "*snotices"), wl);
        return;
    }

    // /list: a table in the server's *channels tab, busiest first, drawn when the 323 ends it
    if (cmd == "321" || (cmd == "322" && !s->listing)) {
        s->list.clear(), s->listing = true, s->list_sort = 'u', s->list_rev = false, s->list_filter.clear();
        Buffer* lb = open(s, BT::QUERY, "*channels");
        lb->lines.clear(), lb->scroll = lb->unread = 0;
        notify(Ev::CLEAR, lb);
        add(lb, Line{ts, LK::INFO, "", "Listing channels...", false, false, true});
        select(lb);
        if (cmd == "321") return;
    }
    if (cmd == "322" && m.params.size() > 2) {  // me #chan users :topic
        s->list.push_back({m.p(1), atoi(m.p(2).c_str()), m.params.size() > 3 ? m.params.back() : ""});
        return;
    }
    if (cmd == "323") {
        s->listing = false;
        list_table(s);
        return;
    }

    // whois: collected until its 318, then one block in the tab you asked from (whois_text), since what matters most (oper, a
    // secure connection, the account) comes last on most servers
    // "me nick user host * :real name"; some servers (SekurIRCd) leave out the "*"
    if (cmd == "311" && m.params.size() > 4) {
        if (!s->whois.empty()) whois_show(s, reply_buf());  // the one before never got its 318
        s->whois = s->lower(m.p(1));
        s->who = {{"nick", m.p(1)}, {"Address", m.p(2) + "@" + m.p(3)}, {"Name", m.params.back()}};
        return;
    }
    // whowas: the same block, one for each time they were here (a 314 each, the newest first), until its 369
    if (cmd == "314" && m.params.size() > 4) {
        if (!s->whois.empty()) whois_show(s, reply_buf());
        s->whois = s->lower(m.p(1));
        s->who = {{"nick", m.p(1)}, {"Address", m.p(2) + "@" + m.p(3)}, {"Name", m.params.back()}, {"Last seen", "earlier (the server doesn't say when)"}};
        return;
    }
    // Unreal's 275 has no nick parameter: "me :Nick is connected via SSL (secure link)"
    bool nonick = cmd == "275" && m.params.size() == 2 && m.p(1).find(' ') != std::string::npos &&
                  s->lower(m.p(1).substr(0, m.p(1).find(' '))) == s->whois;
    if (!s->whois.empty() && ((m.params.size() > 2 && s->lower(m.p(1)) == s->whois) || nonick)) {
        if (cmd == "318" || cmd == "369") { whois_show(s, reply_buf()); return; }
        // every reply about this nick belongs in the block, whichever numeric the ircd picked (275 SSL, 308, 310, 616...); errors don't
        if (cmd.size() == 3 && isdigit((unsigned char)cmd[0]) && cmd[0] != '4' && cmd[0] != '5') {
            whois_add(s->who, m, nonick);
            return;
        }
    }

    if (ban_reply(s, m)) return;  // a /bans list coming in
    // autojoin met the server's own JOINs (SekurIRCd: an always-on session resumed, NickServ AJOIN): we're in, nothing to
    // say. Not the answer to a typed /join (labeled), nor the 443 of an /invite (it names the nick: 4 parameters)
    if (cmd == "443" && m.params.size() == 3 && !label_id)
        if (Buffer* jb = find(s, m.p(1)); jb && jb->joined && jb->sync_until > time(nullptr)) return;
    // generic numerics: route to a channel buffer if the reply names one
    if (cmd.size() == 3 && isdigit((unsigned char)cmd[0])) {
        Buffer* b = nullptr;
        // or a nick with its query open (401 no such nick: they're gone; 301 away), whichever tab was active
        if (m.params.size() > 2) b = find(s, m.p(1));
        if (cmd == "401" && b && b->type == BT::QUERY && !on_notify(s, b->name)) s->online[s->lower(b->name)] = false;  // not sent again until it's back
        bool motd = cmd == "372" || cmd == "375" || cmd == "376" || cmd == "422";
        bool host = cmd == "396";  // your displayed host: the server tab, even answering a /sethost typed in a channel (that says "You changed host" itself)
        // status too: the connect burst (even after a /connect typed elsewhere), and away / back unless the
        // label says /away was typed (autoaway sends it, and its /me lines would count as typing)
        bool away = cmd == "305" || cmd == "306";
        bool burst = !s->motd_done && cmd < "300";
        if (!b) b = motd || host || ((away || burst) && !label_id) ? s->status : reply_buf();
        std::string txt;
        size_t from = b->type == BT::CHANNEL && b->name == m.p(1) ? 2 : 1;  // channel is implied
        if ((cmd == "265" || cmd == "266") && m.params.size() > 1) from = m.params.size() - 1;  // the text says the numbers again
        for (size_t i = from; i < m.params.size(); i++) txt += (i > from ? " " : "") + m.params[i];
        // MOTD, rules, oper MOTD: the webchat shows them in a monospaced font whatever the theme's, for their ASCII art
        static const std::set<std::string> art = {"372", "375", "232", "308", "720", "721"};
        if (art.count(cmd)) plug_print(b, LK::INFO, txt, "", 'm');
        else print(b, cmd[0] == '4' || cmd[0] == '5' ? LK::ERROR : LK::INFO, txt);
        return;
    }
    // anything else: as it came, every parameter (the last one used to be cut off past the second)
    std::string txt = (m.nick.empty() ? m.prefix : m.nick);
    txt += (txt.empty() ? "" : " ") + cmd;
    for (auto& p : m.params) txt += " " + p;
    print(s->status, LK::INFO, txt);
}
