// Built-in webchat: tiny HTTP/1.1 + WebSocket server mirroring the session.
#include "web.h"
#include "session.h"
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include "web_assets.h"
#include "icons.h"  // web/icons/*: one ICON_<name> array each

// the favicon and the app icons, served at the root: what the page's <link>s and the manifest name
struct IconFile { const char* path; const char* type; const unsigned char* data; size_t len; };
#define ICON(path, type, name) {path, type, name, sizeof name}
static const IconFile ICONS[] = {
    ICON("/favicon.ico", "image/x-icon", ICON_favicon_ico),
    ICON("/favicon-32.png", "image/png", ICON_favicon_32_png),
    ICON("/icon-192.png", "image/png", ICON_icon_192_png),
    ICON("/icon-512.png", "image/png", ICON_icon_512_png),
    ICON("/icon-maskable-512.png", "image/png", ICON_icon_maskable_512_png),
    ICON("/apple-touch-icon.png", "image/png", ICON_apple_touch_icon_png),
    ICON("/icon.png", "image/png", ICON_icon_512_png),  // what the first manifest named: an app installed back then still asks for it
};
static const IconFile* find_icon(const std::string& path) {
    for (auto& i : ICONS)
        if (path == i.path) return &i;
    return nullptr;
}
#include <fstream>
#include <iterator>

static const int PBKDF2_ITER = 200000;
static const time_t SESSION_TTL = 7 * 24 * 3600;
static const size_t MAX_CLIENTS = 64, MAX_OUT = 8 << 20, BACKLOG = 500;

static std::string random_hex(size_t n) {
    std::vector<unsigned char> r(n);
    RAND_bytes(r.data(), (int)n);
    std::string o;
    char b[3];
    for (auto c : r) snprintf(b, sizeof b, "%02x", c), o += b;
    return o;
}

static std::string sha256_hex(const std::string& s) {
    unsigned char h[32];
    SHA256((const unsigned char*)s.data(), s.size(), h);
    std::string o;
    char b[3];
    for (auto c : h) snprintf(b, sizeof b, "%02x", c), o += b;
    return o;
}

// Sessions survive restarts. Only token hashes are stored, so the file can't
// be replayed as a cookie. The line that expires at 0 is the user and password they logged in with: with another one
// (/set, a /restore, the file edited while iSekur was off) everybody has to log in again. A file from 0.6.2 has no such
// line and is taken as it is; 0.6.2 skips the line as an expired session.
void Web::load_sessions() {
    sessions.clear();
    std::string login = sha256_hex(user + "\n" + pass_hash), was;
    FILE* f = fopen(sessions_path.c_str(), "r");
    if (!f) return;
    char hash[80];
    long long exp;
    time_t now = time(nullptr);
    while (fscanf(f, "%64s %lld", hash, &exp) == 2)
        if (!exp) was = hash;
        else if (exp > now && strlen(hash) == 64) sessions[hash] = (time_t)exp;
    fclose(f);
    if (was == login) return;
    if (!was.empty() && !sessions.empty()) {
        sessions.clear();
        c.info_note(c.bufs.front().get(), "The webchat's user or password changed: every browser has to log in again");
    }
    save_sessions();
}

void Web::save_sessions() {
    time_t now = time(nullptr);
    std::string tmp = sessions_path + ".tmp";
    mode_t old = umask(077);
    FILE* f = fopen(tmp.c_str(), "w");
    umask(old);
    if (!f) return;
    fprintf(f, "%s 0\n", sha256_hex(user + "\n" + pass_hash).c_str());
    for (auto it = sessions.begin(); it != sessions.end();) {
        if (it->second <= now) { it = sessions.erase(it); continue; }
        fprintf(f, "%s %lld\n", it->first.c_str(), (long long)it->second);
        ++it;
    }
    if (fclose(f) == 0) rename(tmp.c_str(), sessions_path.c_str());
}

// ---- passwords -------------------------------------------------------------
std::string hash_password(const std::string& pw) {
    unsigned char salt[16], out[32];
    RAND_bytes(salt, sizeof salt);
    PKCS5_PBKDF2_HMAC(pw.data(), (int)pw.size(), salt, sizeof salt, PBKDF2_ITER, EVP_sha256(),
                      sizeof out, out);
    return "pbkdf2$sha256$" + std::to_string(PBKDF2_ITER) + "$" +
           b64(std::string((char*)salt, sizeof salt)) + "$" + b64(std::string((char*)out, sizeof out));
}

bool check_password(const std::string& pw, const std::string& stored) {
    auto p = split(stored, '$');
    if (p.size() != 5 || p[0] != "pbkdf2" || p[1] != "sha256") return false;
    int iter = atoi(p[2].c_str());
    std::string salt = unb64(p[3]), want = unb64(p[4]);
    if (iter < 1000 || salt.empty() || want.size() < 16 || want.size() > 64) return false;
    unsigned char out[64];
    PKCS5_PBKDF2_HMAC(pw.data(), (int)pw.size(), (const unsigned char*)salt.data(), (int)salt.size(),
                      iter, EVP_sha256(), (int)want.size(), out);
    return CRYPTO_memcmp(out, want.data(), want.size()) == 0;
}

// ---- Face ID (WebAuthn) ----------------------------------------------------
std::string b64url(const std::string& s) {
    std::string o = b64(s);
    for (auto& ch : o) ch = ch == '+' ? '-' : ch == '/' ? '_' : ch;
    while (!o.empty() && o.back() == '=') o.pop_back();
    return o;
}

// ponytail: ES256 only (what iOS, Android and macOS make); RS256 (Windows Hello) when someone needs it
std::string webauthn_check(const std::string& type, const std::string& cdj, const std::string& ad, const std::string& chal,
                           const std::string& origin, const std::string& spki, const std::string& sig, uint32_t* count) {
    auto c = json_flat(cdj);
    if (c["type"] != type) return "not a " + type;
    if (chal.empty() || c["challenge"] != b64url(chal)) return "an old or unknown challenge";
    if (origin.empty() || c["origin"] != origin) return "from another page (" + c["origin"] + ")";
    // the passkey belongs to the page's host name (its "relying party")
    std::string host = origin.substr(origin.find("://") + 3);
    host = host.substr(0, host.find(':'));
    unsigned char rp[32];
    SHA256((const unsigned char*)host.data(), host.size(), rp);
    if (ad.size() < 37 || memcmp(ad.data(), rp, 32) != 0) return "for another host name";
    unsigned char flags = (unsigned char)ad[32];
    if (!(flags & 0x01) || !(flags & 0x04)) return "without Face ID (no user verification)";
    if (count) *count = (uint32_t)(unsigned char)ad[33] << 24 | (uint32_t)(unsigned char)ad[34] << 16 | (uint32_t)(unsigned char)ad[35] << 8 | (unsigned char)ad[36];
    const unsigned char* p = (const unsigned char*)spki.data();
    EVP_PKEY* k = spki.empty() ? nullptr : d2i_PUBKEY(nullptr, &p, (long)spki.size());
    if (!k || EVP_PKEY_base_id(k) != EVP_PKEY_EC) { EVP_PKEY_free(k), ERR_clear_error(); return "not an ES256 key"; }
    bool ok = type != "webauthn.get";  // setting up: the key is only read; unlocking: the signature
    if (!ok) {
        unsigned char h[32];
        SHA256((const unsigned char*)cdj.data(), cdj.size(), h);
        std::string msg = ad + std::string((char*)h, 32);
        EVP_MD_CTX* md = EVP_MD_CTX_new();
        ok = md && EVP_DigestVerifyInit(md, nullptr, EVP_sha256(), nullptr, k) == 1 &&
             EVP_DigestVerify(md, (const unsigned char*)sig.data(), sig.size(), (const unsigned char*)msg.data(), msg.size()) == 1;
        EVP_MD_CTX_free(md);
    }
    EVP_PKEY_free(k), ERR_clear_error();  // a failed check leaves errors queued: not for the next SSL_get_error
    return ok ? "" : "a bad signature";
}

// ---- JSON (just enough) ----------------------------------------------------
std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = utf8_next(s, i);  // invalid bytes become Latin-1: always valid UTF-8 out
        if (cp == '"') o += "\\\"";
        else if (cp == '\\') o += "\\\\";
        else if (cp < 0x20) {
            char b[8];
            snprintf(b, sizeof b, "\\u%04x", cp);
            o += b;
        } else utf8_put(o, cp);
    }
    return o + "\"";
}
static std::string json_strs(const std::vector<std::string>& v) {  // ["a","b"]
    std::string o = "[";
    for (auto& s : v) o += (o.size() > 1 ? "," : "") + json_str(s);
    return o + "]";
}

// Flat object of string/number/bool values -> map. Enough for client messages.
std::map<std::string, std::string> json_flat(const std::string& s) {
    std::map<std::string, std::string> m;
    size_t i = 0;
    auto ws = [&]() { while (i < s.size() && isspace((unsigned char)s[i])) i++; };
    auto str = [&](std::string& out) {
        if (i >= s.size() || s[i] != '"') return false;
        i++;
        while (i < s.size() && s[i] != '"') {
            char ch = s[i++];
            if (ch != '\\') { out += ch; continue; }
            if (i >= s.size()) return false;
            char e = s[i++];
            if (e == 'n') out += '\n';
            else if (e == 't') out += '\t';
            else if (e == 'r') out += '\r';
            else if (e == 'b' || e == 'f') {}
            else if (e == 'u') {
                if (i + 4 > s.size()) return false;
                uint32_t cp = (uint32_t)strtoul(s.substr(i, 4).c_str(), nullptr, 16);
                i += 4;
                if (cp >= 0xd800 && cp < 0xdc00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                    uint32_t lo = (uint32_t)strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16);
                    if (lo >= 0xdc00 && lo < 0xe000) cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00), i += 6;
                }
                utf8_put(out, cp);
            } else out += e;
        }
        return i++ < s.size();
    };
    ws();
    if (i >= s.size() || s[i++] != '{') return m;
    for (;;) {
        ws();
        std::string k, v;
        if (!str(k)) return m;
        ws();
        if (i >= s.size() || s[i++] != ':') return m;
        ws();
        if (i < s.size() && s[i] == '"') { if (!str(v)) return m; }
        else while (i < s.size() && s[i] != ',' && s[i] != '}' && !isspace((unsigned char)s[i])) v += s[i++];
        m[k] = v;
        ws();
        if (i >= s.size() || s[i] != ',') break;
        i++;
    }
    return m;
}

// ---- self-signed certificate -----------------------------------------------
bool gen_selfsigned(const std::string& crt, const std::string& key, std::string& err) {
    EVP_PKEY* pk = nullptr;
    EVP_PKEY_CTX* kc = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    bool ok = kc && EVP_PKEY_keygen_init(kc) > 0 &&
              EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kc, NID_X9_62_prime256v1) > 0 &&
              EVP_PKEY_keygen(kc, &pk) > 0;
    EVP_PKEY_CTX_free(kc);
    X509* x = ok ? X509_new() : nullptr;
    if (x) {
        X509_set_version(x, 2);
        unsigned char serial[8];
        RAND_bytes(serial, sizeof serial);
        serial[0] &= 0x7f;
        BIGNUM* bn = BN_bin2bn(serial, sizeof serial, nullptr);
        BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(x));
        BN_free(bn);
        X509_gmtime_adj(X509_getm_notBefore(x), 0);
        X509_gmtime_adj(X509_getm_notAfter(x), 3650L * 24 * 3600);
        X509_set_pubkey(x, pk);
        X509_NAME* name = X509_NAME_new();  // own copy: OpenSSL 4 made the getter const
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"isekur", -1, -1, 0);
        X509_set_subject_name(x, name);
        X509_set_issuer_name(x, name);
        X509_NAME_free(name);
        ok = X509_sign(x, pk, EVP_sha256()) > 0;
    }
    if (ok) {
        mode_t old = umask(077);  // private key must not be world-readable
        FILE* kf = fopen(key.c_str(), "w");
        umask(old);
        FILE* cf = fopen(crt.c_str(), "w");
        ok = kf && cf && PEM_write_PrivateKey(kf, pk, nullptr, nullptr, 0, nullptr, nullptr) &&
             PEM_write_X509(cf, x);
        if (kf) fclose(kf);
        if (cf) fclose(cf);
    }
    if (!ok) err = "could not create self-signed certificate: " + ssl_errstr();
    X509_free(x);
    EVP_PKEY_free(pk);
    return ok;
}

// ---- server ----------------------------------------------------------------
Web::~Web() { stop(); }

// Drops every browser and the listener; logins stay valid (web.sessions) while the password is the same.
void Web::stop() {
    clients.clear();
    if (ctx) SSL_CTX_free(ctx), ctx = nullptr;
    for (int fd : lfds) close(fd);
    lfds.clear();
    secure = false;
    pending.clear(), known.clear(), last_order.clear(), sent_nicks.clear(), ws_ips.clear();
    url.clear();
}

std::string client_ip(const std::string& peer, const std::string& xff) {
    if (xff.empty() || (peer != "127.0.0.1" && peer != "::1" && peer != "::ffff:127.0.0.1")) return peer;
    std::string ip = xff.substr(xff.rfind(',') == std::string::npos ? 0 : xff.rfind(',') + 1);
    ip.erase(0, ip.find_first_not_of(' '));
    while (!ip.empty() && ip.back() == ' ') ip.pop_back();
    bool ok = !ip.empty() && ip.size() <= 45 && ip.find_first_not_of("0123456789abcdefABCDEF.:") == std::string::npos;
    return ok ? ip : peer;
}

// ponytail: a few substrings, not a UA parser; order matters (Edge and Opera say Chrome, Chrome says Safari)
std::string ua_short(const std::string& ua) {
    auto has = [&](const char* k) { return ua.find(k) != std::string::npos; };
    std::string b = has("Edg/") ? "Edge" : has("OPR/") ? "Opera" : has("Firefox/") || has("FxiOS/") ? "Firefox"
                  : has("Chrome/") || has("CriOS/") ? "Chrome" : has("Safari/") ? "Safari" : "";
    std::string o = has("iPhone") ? "iPhone" : has("iPad") ? "iPad" : has("Android") ? "Android" : has("Mac OS X") ? "macOS"
                  : has("Windows") ? "Windows" : has("CrOS") ? "ChromeOS" : has("Linux") ? "Linux" : "";
    return b.empty() ? o : o.empty() ? b : b + " on " + o;
}

// [web] autostart (or the older "enabled") decides whether main() calls this at launch.
bool Web::autostart(const Ini& cfg) {
    std::string v = ini_get(cfg, "web", "autostart", ini_get(cfg, "web", "enabled", "off"));
    return v == "on" || v == "true" || v == "yes" || v == "1";
}

bool Web::start(std::string& err) {
    if (running()) return true;
    if (!start_(err)) { stop(); return false; }
    // a tab left open reconnects after a restart (every 3s, a background one maybe a minute later): not a new attach.
    // Starting locked covers it; else unlocking at the terminal first had the tab lock it all again, a second password
    ws_seen = time(nullptr) + 90;
    return true;
}

bool Web::start_(std::string& err) {
    const Ini& cfg = c.cfg;
    std::vector<std::string> binds;  // "127.0.0.1, ::1": one listener each
    for (auto& a : split(ini_get(cfg, "web", "bind", "127.0.0.1"), ',')) {
        size_t f = a.find_first_not_of(' '), l = a.find_last_not_of(' ');
        if (f != std::string::npos) binds.push_back(a.substr(f, l - f + 1));
    }
    if (binds.empty()) binds.push_back("127.0.0.1");
    int port = atoi(ini_get(cfg, "web", "port").c_str());
    if (port <= 0 || port > 65535) port = 8443;  // port 0 or junk: the default
    user = ini_get(cfg, "web", "user");
    pass_hash = ini_get(cfg, "web", "password_hash");
    if (user.empty() || pass_hash.rfind("pbkdf2$", 0) != 0) {
        err = "[web] needs user and password_hash (generate one with: isekur --hash-password)";
        return false;
    }
    bool loopback = std::all_of(binds.begin(), binds.end(), [](const std::string& a) { return a == "127.0.0.1" || a == "::1" || a == "localhost"; });
    std::string crt = ini_get(cfg, "web", "cert"), key = ini_get(cfg, "web", "key");
    if (crt.empty() && (!loopback || ini_get(cfg, "web", "tls", "auto") == "true")) {
        std::string dir = c.cfg_path.substr(0, c.cfg_path.rfind('/') + 1);
        crt = dir + "web.crt", key = dir + "web.key";
        if (access(crt.c_str(), R_OK) || access(key.c_str(), R_OK)) {
            if (!gen_selfsigned(crt, key, err)) return false;
            c.print(c.bufs.front().get(), LK::INFO, "Generated self-signed web certificate " + crt);
        }
    }
    if (!crt.empty()) {
        ctx = SSL_CTX_new(TLS_server_method());
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_mode(ctx, SSL_MODE_RELEASE_BUFFERS);  // idle browsers hold no record buffers
        if (!load_server_cert(ctx, crt, key, "web", err)) {
            SSL_CTX_free(ctx), ctx = nullptr;
            return false;
        }
        secure = true;
    }
    // isekur.conf: web.sessions as always; work.conf: work.web.sessions, its own logins
    std::string base = c.cfg_path.substr(c.cfg_path.rfind('/') + 1);
    sessions_path = base == "isekur.conf" ? c.cfg_path.substr(0, c.cfg_path.rfind('/') + 1) + "web.sessions" : cfg_side(c.cfg_path, "web.sessions");
    load_sessions();
    url.clear();
    lfds = listen_all(binds, port, err);
    if (lfds.empty()) { err = "web listen " + err; return false; }
    for (int fd : lfds) url += (url.empty() ? "" : " and ") + std::string(secure ? "https://" : "http://") + sock_name(fd) + "/";
    return true;
}

void Web::add_fds(std::vector<pollfd>& v) {
    fd_start = v.size();
    fd_count = 0;
    if (lfds.empty()) return;
    for (int fd : lfds) v.push_back({fd, POLLIN, 0});
    for (auto& cl : clients) v.push_back({cl->conn.fd, cl->conn.events(), 0});
    fd_count = lfds.size() + clients.size();
}

void Web::process(const std::vector<pollfd>& v) {
    if (lfds.empty()) return;
    time_t now = time(nullptr);
    std::vector<Client*> dead;
    const size_t nl = lfds.size();
    for (size_t k = nl; k < fd_count; k++) {
        const pollfd& p = v[fd_start + k];
        Client& cl = *clients[k - nl];
        if (!p.revents) continue;
        bool ok = cl.conn.pump(p.revents, cl.in);
        if (ok && cl.file) feed(cl), cl.since = now;
        if (ok && cl.up) upload_feed(cl), cl.since = now;
        if (cl.ws && (p.revents & POLLIN)) cl.since = now;
        if (ok && cl.conn.st == Conn::OPEN && !cl.conn.closing && !cl.file && !cl.up) {
            try {
                if (cl.ws) ws_frames(cl);
                else http(cl);
            } catch (const std::exception& e) {  // one bad request must not take iSekur (and its IRC connections) down: drop that connection
                c.print(c.bufs.front().get(), LK::ERROR, std::string("Webchat: dropped a connection after an internal error: ") + e.what());
                ok = false;
            }
        }
        if (!ok) dead.push_back(&cl);
    }
    for (size_t i = 0; i < nl; i++) {
        if (!(v[fd_start + i].revents & POLLIN)) continue;
        for (;;) {
            auto cl = std::make_unique<Client>();
            if (!cl->conn.accept_from(lfds[i], ctx)) break;
            cl->since = now;
            if (clients.size() >= MAX_CLIENTS) continue;  // dropped: destructor closes it
            clients.push_back(std::move(cl));
        }
    }
    for (auto& cl : clients) {
        if (cl->ws && !cl->conn.closing) ws_seen = now, ws_ips[cl->ip].second = now;
        if (cl->ws && !cl->conn.closing && !cl->phone.empty() && !c.locked) phone_seen[cl->phone] = now;
        if (!cl->ws) {  // idle HTTP connections; a download only once it stops moving
            if (now - cl->since > 30) dead.push_back(cl.get());
            continue;
        }
        // a browser that went away without closing (a phone asleep, Wi-Fi gone) answers no pings: drop it,
        // or it holds up to MAX_OUT of queued events and keeps auto-away from ever starting
        if (now - cl->since > 75) dead.push_back(cl.get()), c.run_log("Webchat: " + cl->who + " dropped: silent for 75 s");
        else if (now - cl->since >= 30 && now - cl->pinged >= 30) cl->conn.out += ws_frame("", 9), cl->pinged = now;
    }
    clients.erase(std::remove_if(clients.begin(), clients.end(),
                                 [&](auto& cl) {
                                     return std::find(dead.begin(), dead.end(), cl.get()) != dead.end();
                                 }),
                  clients.end());
    for (auto it = ws_ips.begin(); it != ws_ips.end();)
        if (now - it->second.second >= 30) {
            c.print(c.bufs.front().get(), LK::INFO, "\u25c0 Webchat gone: " + it->first + ", attached " + fmt_dur((long)(it->second.second - it->second.first)));
            it = ws_ips.erase(it);
        } else ++it;
}

static void respond(Conn& conn, int code, const std::string& status, const std::string& ctype,
                    const std::string& body, const std::string& extra = "") {
    conn.out += "HTTP/1.1 " + std::to_string(code) + " " + status + "\r\n" +
                "Content-Type: " + ctype + "\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                "Referrer-Policy: no-referrer\r\nX-Frame-Options: DENY\r\n"
                "Content-Security-Policy: default-src 'self'; script-src 'self' 'unsafe-inline'; "
                "style-src 'self' 'unsafe-inline'; img-src 'self' data: https:; media-src 'self' https:; frame-ancestors 'none'\r\n" +  // https: plugins' previews (isekur.embed)
                extra + "Connection: close\r\n\r\n" + body;
    conn.closing = true;
}

static std::string pct_decode(const std::string& s);
static std::string pct_encode(const std::string& s);
static Buffer* by_id(Core& c, int id);

void Web::http(Client& cl) {
    size_t he = cl.in.find("\r\n\r\n");
    if (he == std::string::npos) {
        if (cl.in.size() > 16384) cl.conn.closing = true, cl.conn.out.clear();
        return;
    }
    std::map<std::string, std::string> h;
    auto lines = split(cl.in.substr(0, he), '\n');
    if (lines.empty()) return;
    auto rl = split(lines[0], ' ');
    for (size_t i = 1; i < lines.size(); i++) {
        size_t col = lines[i].find(':');
        if (col == std::string::npos) continue;
        std::string k = lines[i].substr(0, col), val = lines[i].substr(col + 1);
        to_lower(k);
        val.erase(0, val.find_first_not_of(' '));
        while (!val.empty() && (val.back() == '\r' || val.back() == ' ')) val.pop_back();
        h[k] = val;
    }
    unsigned long long clen = strtoull(h["content-length"].c_str(), nullptr, 10);
    if (rl.size() < 2) { respond(cl.conn, 400, "Bad Request", "text/plain", "bad request"); return; }
    std::string method = rl[0], path = rl[1].substr(0, rl[1].find('?'));
    bool upload = method == "POST" && path == "/upload";  // a file: its body goes to the disk as it comes, never whole into memory
    if (!upload && clen > 4096) { respond(cl.conn, 400, "Bad Request", "text/plain", "bad request"); return; }
    if (!upload && cl.in.size() < he + 4 + clen) return;
    std::string body = upload ? "" : cl.in.substr(he + 4, (size_t)clen);
    cl.in.erase(0, he + 4 + (upload ? 0 : (size_t)clen));

    time_t now = time(nullptr);
    std::string token;
    for (auto& ck : split(h["cookie"], ';')) {
        size_t at = ck.find_first_not_of(' ');  // "a=b; ;c=d": a segment of spaces has no name
        if (at != std::string::npos && ck.compare(at, 11, "isekur_sid=") == 0) token = ck.substr(at + 11);
    }
    auto sit = sessions.find(sha256_hex(token));
    bool authed = !token.empty() && sit != sessions.end() && sit->second > now;
    // browsers send Origin on WebSocket and POST: it must be us (blocks CSRF / CSWSH)
    std::string origin = h["origin"];
    // plain HTTP behind a TLS proxy (Caddy, nginx): the browser's page is https://host, still us
    bool same_origin = origin.empty() || origin == (secure ? "https://" : "http://") + h["host"] ||
                       (!secure && origin == "https://" + h["host"]);
    // behind a proxy every peer is 127.0.0.1: the lockout and the audit lines go by the real browser
    std::string ip = client_ip(cl.conn.host, h["x-forwarded-for"]), ua = ua_short(h["user-agent"]);
    std::string from = ip + (ip != cl.conn.host ? " (via proxy " + cl.conn.host + ")" : "") + (ua.empty() ? "" : ", " + ua);

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        // [web] html: serve that file instead, re-read on every load (edit it, reload the browser, no rebuild)
        std::string page(index_html, sizeof index_html - 1), f = ini_get(c.cfg, "web", "html");
        if (f.rfind("~/", 0) == 0) if (const char* hm = getenv("HOME")) f = hm + f.substr(1);
        if (!f.empty()) {
            std::ifstream in(f, std::ios::binary);
            std::string disk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (in && !disk.empty()) page = std::move(disk);  // unreadable: the built-in page
        }
        std::string k = "@ISEKUR_VERSION@";
        size_t i = page.find(k);
        if (i != std::string::npos) page.replace(i, k.size(), ISEKUR_VERSION);
        respond(cl.conn, 200, "OK", "text/html; charset=utf-8", page);
    } else if (method == "GET" && path == "/manifest.json") {  // PWA: install to the home screen or dock
        // any: Chrome, Edge and the Mac dock show it as it is (a squircle with transparent corners); maskable: Android cuts its own shape
        respond(cl.conn, 200, "OK", "application/manifest+json",
                "{\"name\":\"iSekur Webchat\",\"short_name\":\"iSekur\",\"description\":\"iSekur, the IRC client, in the browser\","
                "\"id\":\"/\",\"start_url\":\"/\",\"scope\":\"/\",\"display\":\"standalone\","
                "\"background_color\":\"#000000\",\"theme_color\":\"#0e0f17\",\"icons\":["
                "{\"src\":\"/icon-192.png\",\"sizes\":\"192x192\",\"type\":\"image/png\",\"purpose\":\"any\"},"
                "{\"src\":\"/icon-512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\",\"purpose\":\"any\"},"
                "{\"src\":\"/icon-maskable-512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\",\"purpose\":\"maskable\"}]}");
    } else if (const IconFile* ic = method == "GET" ? find_icon(path) : nullptr) {  // the favicon and the app icons
        respond(cl.conn, 200, "OK", ic->type, std::string((const char*)ic->data, ic->len));
    } else if (method == "GET" && path == "/sw.js") {
        // notifications only, no offline cache: a chat is useless offline and a cached page goes stale.
        // A click focuses the page and tells it which window to show.
        respond(cl.conn, 200, "OK", "text/javascript",
                "self.oninstall = () => self.skipWaiting();\n"
                "self.onactivate = e => e.waitUntil(clients.claim());\n"
                "self.onnotificationclick = e => {\n"
                "  e.notification.close();\n"
                "  e.waitUntil(clients.matchAll({type: \"window\", includeUncontrolled: true}).then(cs => {\n"
                "    if (!cs.length) return clients.openWindow(\"/\");\n"
                "    cs[0].postMessage(e.notification.data);\n"
                "    return cs[0].focus();\n"
                "  }));\n"
                "};\n");
    } else if (method == "GET" && path == "/session") {
        // X-Build: the page asks again whenever it reconnects, and reloads itself when this isn't the build it started with
        // (ponytail: the git describe, so two dev builds with the same "-dirty" id look alike)
        std::string build = "X-Build: " + version_string() + "\r\n";
        if (authed) respond(cl.conn, 200, "OK", "application/json", "{\"user\":" + json_str(user) + "}", build);
        else respond(cl.conn, 401, "Unauthorized", "application/json", "{}", build);
    } else if (method == "POST" && path == "/login") {
        if (!same_origin) { respond(cl.conn, 403, "Forbidden", "text/plain", "bad origin"); return; }
        // through a proxy or an ssh tunnel (a 127.0.0.1 peer) the address is X-Forwarded-For, which an ssh tunnel takes
        // from the browser as is: a new one each try would never lock. So that peer counts every try too, more loosely
        std::string via = ip != cl.conn.host ? "via " + cl.conn.host : "", key = lock_key(ip);
        auto until = [&](const std::string& k) { auto it = fails.find(k); return it == fails.end() ? 0 : it->second.second; };
        time_t locked = std::max(until(key), via.empty() ? 0 : until(via));
        if (locked > now) {
            respond(cl.conn, 429, "Too Many Requests", "application/json",
                    "{\"wait\":" + std::to_string(locked - now) + "}");
            return;
        }
        auto form = json_flat(body);
        std::string u = form["user"];
        // compare both fields every time so timing doesn't reveal which was wrong
        bool user_ok = u.size() == user.size() && CRYPTO_memcmp(u.data(), user.data(), u.size()) == 0;
        bool pass_ok = check_password(form["pass"], pass_hash);
        if (user_ok && pass_ok) {
            fails.erase(key), fails.erase(via);
            token = random_hex(32);
            sessions[sha256_hex(token)] = now + SESSION_TTL;
            save_sessions();
            ws_seen = 0;  // a login is an attach: its page asks for the lock password
            c.print(c.bufs.front().get(), LK::INFO, "Webchat login: " + from);
            respond(cl.conn, 200, "OK", "application/json", "{}",
                    "Set-Cookie: isekur_sid=" + token + "; Path=/; HttpOnly; SameSite=Strict" +
                        (secure ? "; Secure" : "") + "; Max-Age=" + std::to_string(SESSION_TTL) + "\r\n");
        } else {
            auto fail = [&](const std::string& k, int free) {
                auto& f = fails[k];
                if (++f.first >= free) f.second = now + std::min<time_t>(3600, 60L << std::min(f.first - free, 6));
            };
            fail(key, 5);
            if (!via.empty()) fail(via, 20);
            locked = std::max(until(key), via.empty() ? 0 : until(via));
            c.print(c.bufs.front().get(), LK::ERROR, "\u2715 Webchat login failed: " + from + (locked > now ? ", locked out " + fmt_dur((long)(locked - now)) : ""));
            respond(cl.conn, 401, "Unauthorized", "application/json", "{}");
        }
        if (fails.size() > 1000)  // forget old unlocked offenders
            for (auto it = fails.begin(); it != fails.end();)
                it = it->second.second < now ? fails.erase(it) : std::next(it);
    } else if (method == "POST" && path == "/logout") {
        if (same_origin && sessions.erase(sha256_hex(token))) save_sessions();
        respond(cl.conn, 200, "OK", "application/json", "{}",
                "Set-Cookie: isekur_sid=; Path=/; Max-Age=0\r\n");
    } else if (method == "GET" && path == "/ws") {
        if (!authed || !same_origin) { respond(cl.conn, 403, "Forbidden", "text/plain", "forbidden"); return; }
        std::string key = h["sec-websocket-key"];
        if (key.empty()) { respond(cl.conn, 400, "Bad Request", "text/plain", "not a websocket"); return; }
        unsigned char sha[20];
        std::string k2 = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        SHA1((const unsigned char*)k2.data(), k2.size(), sha);
        cl.conn.out += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " + b64(std::string((char*)sha, 20)) + "\r\n\r\n";
        // a browser coming back (not a reload or a dropped connection) is an attach: lock, like the terminal
        // a phone drops the connection whenever the page is put away: the one that was unlocked has lock_web_grace minutes.
        // Only that login: any other browser still locks
        std::string phone = rl[1] == "/ws?touch=1" ? sit->first : "";
        auto seen = phone_seen.find(phone);
        bool grace = seen != phone_seen.end() && now - seen->second < atoi(c.opt(nullptr, "lock_web_grace", "180").c_str()) * 60L;
        if (!attached() && now - ws_seen > 30 && !grace && c.lock_on() && !c.locked) c.set_lock(true, false);
        cl.phone = phone;
        cl.ws = true, cl.ip = ip, cl.who = from, cl.origin = origin, cl.ua = ua;
        if (!origin.empty()) c.web_origin = origin;  // where the link to a shared file points, unless the plugin is told
        if (!ws_ips.count(ip)) c.print(c.bufs.front().get(), LK::INFO, "\u25b6 Webchat attached: " + from);
        ws_ips[ip] = {ws_ips.count(ip) ? ws_ips[ip].first : now, now};
        snapshot(cl);
        ws_frames(cl);
    } else if (upload) {
        upload_begin(cl, clen, rl[1], authed && same_origin && !c.locked);  // locked: no files either
    } else if (method == "GET" && path == "/radio/stream") {  // the plugin radio's MP3, endless: the page's <audio>
        if (!authed || c.locked || c.radio.st != Core::Radio::PLAYING || c.radio.direct) { respond(cl.conn, authed && !c.locked ? 404 : 403, "Not Found", "text/plain", "no radio"); return; }
        cl.radio = true, cl.since = now;
        cl.conn.out += "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
    } else if (method == "GET" && path == "/logfile") {  // /logs: one day's file, to keep. Named as the browser lists it, never by a path
        if (!authed || c.locked) { respond(cl.conn, 403, "Forbidden", "text/plain", "forbidden"); return; }
        auto q = [&](const std::string& k) {
            for (auto& kv : split(rl[1].substr(rl[1].find('?') == std::string::npos ? rl[1].size() : rl[1].find('?') + 1), '&'))
                if (kv.compare(0, k.size() + 1, k + "=") == 0) return pct_decode(kv.substr(k.size() + 1));
            return std::string();
        };
        for (auto& f : c.log_files()) {
            struct stat st;
            if (f.net != q("net") || f.name != q("name") || f.day != q("day") || f.current != (q("cur") == "1") || stat(f.path.c_str(), &st)) continue;
            if (!(cl.file = fopen(f.path.c_str(), "rb"))) break;
            cl.left = (unsigned long long)st.st_size;
            cl.conn.out += "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: " + std::to_string(cl.left) +
                           "\r\nContent-Disposition: attachment; filename*=UTF-8''" + pct_encode(f.net + "-" + f.name + "." + f.day + ".log") +
                           "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
            feed(cl);
            return;
        }
        respond(cl.conn, 404, "Not Found", "text/plain", "not found");
    } else if (method == "GET" && path.rfind("/f/", 0) == 0) {
        shared(cl, path, h);
    } else if (method == "GET" && (path == "/files" || path.rfind("/files/", 0) == 0)) {
        if (!authed || c.locked) { respond(cl.conn, 403, "Forbidden", "text/plain", "forbidden"); return; }  // locked: not the files either
        files(cl, path, h);
    } else {
        respond(cl.conn, 404, "Not Found", "text/plain", "not found");
    }
}

static std::string pct_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2]))
            o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16), i += 2;
        else o += s[i];
    }
    return o;
}

static std::string pct_encode(const std::string& s) {
    std::string o;
    char buf[4];
    for (unsigned char ch : s) {
        if (isalnum(ch) || strchr("-._~", ch)) o += (char)ch;
        else snprintf(buf, sizeof buf, "%%%02X", ch), o += buf;
    }
    return o;
}

// dcc_web: dcc_dir in the browser, seedbox style. GET /files lists it, GET /files/name
// downloads one (Range: a broken download goes on). Plain files right in it only, no dot files.
void Web::files(Client& cl, const std::string& path, const std::map<std::string, std::string>& h) {
    if (!c.opt_on(nullptr, "dcc_web", false)) {
        respond(cl.conn, 403, "Forbidden", "application/json", "{\"off\":true}");
        return;
    }
    std::string dir = c.dcc_dir();
    if (path == "/files") {
        std::set<std::string> partial;  // downloads still coming in
        for (auto& d : c.dccs)
            if (!d->send && (d->st == Dcc::RUN || d->st == Dcc::RESUME)) partial.insert(d->path);
        std::vector<std::pair<time_t, std::string>> list;
        if (DIR* dp = opendir(dir.c_str())) {
            while (dirent* e = readdir(dp)) {
                std::string n = e->d_name, fp = dir + "/" + n;
                struct stat st;
                if (n[0] == '.' || lstat(fp.c_str(), &st) || !S_ISREG(st.st_mode)) continue;
                list.push_back({st.st_mtime, "{\"n\":" + json_str(n) + ",\"s\":" + std::to_string(st.st_size) + ",\"m\":" +
                                                 std::to_string(st.st_mtime) + (partial.count(fp) ? ",\"part\":true" : "") + "}"});
            }
            closedir(dp);
        }
        std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first > b.first; });  // newest first
        std::string j = "{\"dir\":" + json_str(dir) + ",\"files\":[";
        for (size_t i = 0; i < list.size(); i++) j += (i ? "," : "") + list[i].second;
        respond(cl.conn, 200, "OK", "application/json", j + "]}");
        return;
    }
    std::string name = pct_decode(path.substr(7)), fp = dir + "/" + name;
    struct stat st;
    if (name.empty() || name[0] == '.' || name.find('/') != std::string::npos || name.find('\0') != std::string::npos ||
        lstat(fp.c_str(), &st) || !S_ISREG(st.st_mode)) {
        respond(cl.conn, 404, "Not Found", "text/plain", "not found");
        return;
    }
    send_file(cl, fp, h, "Content-Type: application/octet-stream\r\nContent-Disposition: attachment; filename*=UTF-8''" + pct_encode(name) +
                             "\r\nCache-Control: no-store\r\n");
}

// a file streamed to the browser, from where its Range says (a broken download or a video's seek goes on), with these headers
void Web::send_file(Client& cl, const std::string& fp, const std::map<std::string, std::string>& h, const std::string& head) {
    struct stat st;
    if (stat(fp.c_str(), &st)) { respond(cl.conn, 404, "Not Found", "text/plain", "not found"); return; }
    unsigned long long size = (unsigned long long)st.st_size, from = 0;
    auto r = h.find("range");  // "bytes=N-" (and N-M: taken as N-, the rest comes anyway)
    bool ranged = r != h.end() && r->second.rfind("bytes=", 0) == 0 && isdigit((unsigned char)r->second[6]);
    if (ranged) from = strtoull(r->second.c_str() + 6, nullptr, 10);
    if (ranged && from >= size) {
        respond(cl.conn, 416, "Range Not Satisfiable", "text/plain", "", "Content-Range: bytes */" + std::to_string(size) + "\r\n");
        return;
    }
    cl.file = fopen(fp.c_str(), "rb");
    if (!cl.file || fseeko(cl.file, (off_t)from, SEEK_SET)) {
        respond(cl.conn, 500, "Error", "text/plain", strerror(errno));
        return;
    }
    cl.left = size - from;
    cl.conn.out += std::string("HTTP/1.1 ") + (ranged ? "206 Partial Content" : "200 OK") + "\r\n" + head + "Content-Length: " + std::to_string(cl.left) +
                   (ranged ? "\r\nContent-Range: bytes " + std::to_string(from) + "-" + std::to_string(size - 1) + "/" + std::to_string(size) : "") +
                   "\r\nAccept-Ranges: bytes\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
    feed(cl);
}

// GET /f/<token>/<name>: a file shared with isekur.share, to anyone with the link (no login, locked or not: the link is the key), until it
// expires. Never as a page of this site: pictures, video, sound and plain text show in the browser, the rest downloads, and the sandbox
// keeps whatever it is away from the webchat's cookie and its scripts
void Web::shared(Client& cl, const std::string& path, const std::map<std::string, std::string>& h) {
    std::string token = path.substr(3, path.find('/', 3) == std::string::npos ? std::string::npos : path.find('/', 3) - 3);
    const Core::Share* sh = c.share_find(token);
    if (!sh) { respond(cl.conn, 404, "Not Found", "text/plain", "this link has expired, or never was"); return; }
    const std::string& m = sh->mime;
    bool show = (m.rfind("image/", 0) == 0 && m != "image/svg+xml") || m.rfind("video/", 0) == 0 || m.rfind("audio/", 0) == 0 || m == "text/plain";
    send_file(cl, c.share_dir() + "/" + sh->token, h,
              "Content-Type: " + (show ? m + (m == "text/plain" ? "; charset=utf-8" : "") : std::string("application/octet-stream")) +
                  "\r\nContent-Disposition: " + (show ? "inline" : "attachment") + "; filename*=UTF-8''" + pct_encode(sh->name) +
                  "\r\nContent-Security-Policy: sandbox; default-src 'none'; img-src 'self'; media-src 'self'; style-src 'unsafe-inline'"
                  "\r\nCache-Control: private, max-age=" + std::to_string(std::max<long>(0, (long)(sh->until - time(nullptr)))) +
                  "\r\nReferrer-Policy: no-referrer\r\nX-Robots-Tag: noindex\r\n");
}

// keep ~256K of the file in the connection's buffer; done: close once it's out
void Web::feed(Client& cl) {
    char buf[65536];
    while (cl.file && cl.conn.out.size() < (1 << 18)) {
        size_t n = fread(buf, 1, (size_t)std::min<unsigned long long>(sizeof buf, cl.left), cl.file);
        cl.conn.out.append(buf, n), cl.left -= n;
        if (!n || !cl.left) fclose(cl.file), cl.file = nullptr, cl.conn.closing = true;
    }
}

// POST /upload?buf=ID&name=NAME with the file as the body (a browser's drop, paste or file picker): into uploads/ as it comes, then the
// plugin that takes dropped files is told. The answer: {"ok":true}, or {"error":"why"} (a 4xx: the page says it in the tab)
void Web::upload_begin(Client& cl, unsigned long long clen, const std::string& target, bool allowed) {
    auto fail = [&](int code, const char* st, const std::string& why) {
        respond(cl.conn, code, st, "application/json", "{\"error\":" + json_str(why) + "}");
    };
    if (!allowed) return fail(403, "Forbidden", "not allowed");
    auto q = [&](const std::string& k) {  // a query parameter, percent-decoded
        size_t at = target.find('?');
        if (at != std::string::npos)
            for (auto& kv : split(target.substr(at + 1), '&'))
                if (kv.compare(0, k.size() + 1, k + "=") == 0) return pct_decode(kv.substr(k.size() + 1));
        return std::string();
    };
    Buffer* b = by_id(c, atoi(q("buf").c_str()));
    if (!b) return fail(400, "Bad Request", "no such tab");
    if (!clen) return fail(400, "Bad Request", "the file is empty");
    if (clen > UPLOAD_MAX) return fail(413, "Payload Too Large", "too big: " + std::to_string(UPLOAD_MAX >> 20) + " MB at most");
    if (!c.plugin_hooks("drop", b->srv, b->type == BT::CHANNEL || b->type == BT::QUERY ? b->name : ""))  // before the megabytes come
        return fail(422, "Unprocessable Entity", "no plugin takes files: /plugin install dropzone");
    std::string name = q("name");
    for (char& ch : name) if ((unsigned char)ch < 0x20 || ch == 0x7f || ch == '/' || ch == '\\') ch = '_';  // a name, not a path
    name = name.substr(0, 120);
    if (name.empty() || name[0] == '.') name = "file" + name;
    mkdir_p(c.upload_dir());
    std::string path = c.upload_dir() + "/" + random_hex(16);  // never the user's name on the disk
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0 || !(cl.up = fdopen(fd, "wb"))) return fail(500, "Error", std::string("can't write: ") + strerror(errno));
    cl.up_left = clen, cl.up_path = path, cl.up_name = name, cl.up_buf = b->id;
    upload_feed(cl);  // what came with the headers
}

void Web::upload_feed(Client& cl) {
    size_t n = (size_t)std::min<unsigned long long>(cl.in.size(), cl.up_left);
    if (n && fwrite(cl.in.data(), 1, n, cl.up) != n) {
        fclose(cl.up), cl.up = nullptr, unlink(cl.up_path.c_str());
        respond(cl.conn, 500, "Error", "application/json", "{\"error\":\"the disk is full\"}");
        return;
    }
    cl.in.erase(0, n), cl.up_left -= n;
    if (cl.up_left) return;
    bool wrote = fclose(cl.up) == 0;
    cl.up = nullptr;
    Buffer* b = by_id(c, cl.up_buf);
    std::string why = !wrote ? "the disk is full" : !b ? "that tab is gone" : c.file_drop(b, cl.up_path, cl.up_name, true);
    if (!wrote || !b) unlink(cl.up_path.c_str());
    if (why.empty()) respond(cl.conn, 200, "OK", "application/json", "{\"ok\":true}");
    else respond(cl.conn, 422, "Unprocessable Entity", "application/json", "{\"error\":" + json_str(why) + "}");
}

std::string Web::choice_json() {
    auto arr = [](const std::vector<std::string>& v) {
        std::string o = "[";
        for (auto& x : v) o += (o.size() > 1 ? "," : "") + json_str(x);
        return o + "]";
    };
    if (c.choices.empty()) return "{\"t\":\"choice\",\"open\":false}";
    const Core::Choice& q = c.choices.front();
    return "{\"t\":\"choice\",\"open\":true,\"title\":" + json_str(q.title) + ",\"text\":" + arr(q.text) + ",\"items\":" + arr(q.items) + ",\"sel\":" + std::to_string(q.sel) + ",\"input\":" + json_str(q.input) + ",\"value\":" + json_str(q.value) + "}";
}

std::string Web::dcc_json(std::string* sig) {
    static const char* sts[] = {"offer", "resume", "wait", "run", "done", "failed"};
    std::string j = "{\"t\":\"dcc\",\"web\":" + std::string(c.opt_on(nullptr, "dcc_web", false) ? "true" : "false") + ",\"list\":[";
    bool first = true;
    for (auto& d : c.dccs) {
        if (d->st == Dcc::DONE || d->st == Dcc::FAILED) continue;
        if (sig) *sig += std::to_string(d->id) + sts[d->st] + " ";
        j += std::string(first ? "" : ",") + "{\"id\":" + std::to_string(d->id) + ",\"send\":" + (d->send ? "true" : "false") +
             ",\"nick\":" + json_str(d->nick) + ",\"file\":" + json_str(d->file) + ",\"st\":\"" + sts[d->st] +
             "\",\"got\":" + std::to_string(d->got) + ",\"size\":" + std::to_string(d->size) + ",\"rate\":" + std::to_string(d->rate) + "}";
        first = false;
    }
    return j + "]}";
}

static Buffer* by_id(Core& c, int id) {
    for (auto& b : c.bufs)
        if (b->id == id) return b.get();
    return nullptr;
}

static std::string line_json(const Line& l, const std::string& fmt);

// /bans: the list the window shows. v: [mask, set by, when it was set, when our /tempban lifts it (0: never)]
static std::string bans_json(Core& c, Buffer* b) {
    Server* s = b->srv;
    const BanList& bl = s->bl;
    std::string kinds = ban_kinds(s);
    std::string o = "{\"t\":\"bans\",\"buf\":" + std::to_string(b->id) + ",\"chan\":" + json_str(bl.chan) + ",\"mode\":\"" + bl.mode +
                    "\",\"kinds\":" + json_str(kinds) + ",\"loading\":" + (bl.loading ? "1" : "0") + ",\"err\":" + json_str(bl.err) +
                    ",\"can\":" + (c.ban_rank(b) ? "1" : "0") + ",\"now\":" + std::to_string((long long)time(nullptr)) + ",\"v\":[";
    for (size_t i = 0; i < bl.v.size(); i++) {
        long long until = 0;
        if (bl.mode == 'b')
            for (auto& t : s->tempbans)
                if (t.mask == bl.v[i].mask && s->lower(t.chan) == s->lower(bl.chan)) until = t.until;
        o += (i ? ",[" : "[") + json_str(bl.v[i].mask) + "," + json_str(bl.v[i].setter) + "," + std::to_string((long long)bl.v[i].ts) + "," + std::to_string(until) + "]";
    }
    return o + "]}";
}

void Web::ws_frames(Client& cl) {
    for (;;) {
        int op;
        bool fin;
        std::string p;
        long n = ws_parse(cl.in, op, p, &fin);
        auto bye = [&] { cl.conn.out += ws_frame("", 8); cl.conn.closing = true; };
        auto bad = [&] { c.run_log("Webchat: " + cl.who + " dropped: a broken message"); bye(); };
        if (n == 0) return;
        if (n < 0) return bad();
        cl.in.erase(0, (size_t)n);
        if (op == 8) return bye();
        if (op == 9) { cl.conn.out += ws_frame(p, 10); continue; }
        if (op < 8) {  // data: a message may arrive as a frame plus continuations (op 0)
            if ((op == 0) != (cl.frag_op != 0)) return bad();
            if (op) cl.frag_op = op;
            if ((cl.frag += p).size() > (1 << 20)) return bad();
            if (!fin) continue;
            op = cl.frag_op, cl.frag_op = 0, p.swap(cl.frag), cl.frag.clear();
        }
        if (op != 1) continue;
        auto m = json_flat(p);
        if (m["t"] == "ping") { cl.conn.out += ws_frame("{\"t\":\"pong\"}"); continue; }  // locked too: the page can't see the protocol's own pings
        if (m["t"] == "back") { c.run_log("Webchat: " + cl.who + " " + m["x"].substr(0, 200)); continue; }  // why the page (re)connected: a "refresh" someone saw is looked up here
        if (m["t"] != "wake" && m["t"] != "ssize" && m["t"] != "typing" && m["t"] != "read" && m["t"] != "seen") crumb("web", m["t"].c_str());
        if (m["t"] == "wake") { c.wake(!m["move"].empty()); continue; }  // a key, click or mouse move: someone's here (nothing of the session)
        if (m["t"] == "ssize") {
            ss_w = std::clamp(atoi(m["w"].c_str()), 0, 500), ss_h = std::clamp(atoi(m["h"].c_str()), 0, 250), ss_last.clear();
            continue;
        }
        if (c.locked) {  // only the password (or Face ID): nothing else of the session goes in or out
            if (m["t"] == "unlock") c.unlock(m["pass"]);
            else if (m["t"] == "bio_chal" || m["t"] == "bio_unlock") bio(cl, m, nullptr);
            else if (m["t"] == "saver") c.lock_saver();  // Esc on the bare box
            continue;
        }
        Buffer* b = by_id(c, atoi(m["buf"].c_str()));
        if (!b) continue;
        if (m["t"].rfind("bio_", 0) == 0) { bio(cl, m, b); continue; }
        if (m["t"] == "sent") typist = &cl, c.keep_sent(b, m["text"]), typist = nullptr;  // typed on the input line, for every Up
        else if (m["t"] == "input") c.from_web = true, c.user_exec(b, m["text"]), c.from_web = false;
        else if (m["t"] == "lock") c.lock_now(b);  // Alt+S in the webchat
        else if (m["t"] == "bans") {  // the ban list window: the list (mode b, e, I or q), or an add or a lift in it
            char mode = m["mode"].empty() ? 'b' : m["mode"][0];
            if (m["op"] == "add" || m["op"] == "del") c.ban_edit(b, mode, m["op"] == "add", m["mask"]);
            else c.ban_list(b, mode, 2);
        }
        else if (m["t"] == "readall") c.mark_all_read();  // Cmd+R / Alt+R in the webchat
        else if (m["t"] == "font") c.web_font_step(m["d"] == "-1" ? -1 : 1);  // Alt+[ / Alt+] in the webchat
        else if (m["t"] == "typing") c.typed(b, m["text"]);  // +typing from the browser's input line
        else if (m["t"] == "read" && b->activity) { b->activity = 0; c.dirty = true; c.notify(Ev::BUFFER, b); }
        else if (m["t"] == "seen" && b->unread && b != c.active) { b->unread = 0; c.notify(Ev::BUFFER, b); }
        // a tab picked here: the terminal and other browsers follow, and activity goes to the others. Only "pick": a page
        // from before it echoed every switch back, and two quick ones (autojoin) bounced between the tabs for ever
        else if (m["t"] == "focus" && m["pick"] == "1" && b != c.active) c.select(b);
        else if (m["t"] == "fold") c.fold(b);
        else if (m["t"] == "theme") c.theme_preview(m["name"]);  // the theme picker's live preview
        else if (m["t"] == "theme_cat") c.theme_catalog(), cl.conn.out += ws_frame(themecat_json());  // the picker opened
        else if (m["t"] == "theme_install") c.from_web = true, c.theme_install(b, m["name"], true), c.from_web = false;
        else if (m["t"] == "theme_update" && !m["name"].empty()) c.theme_update(b, m["name"], true);
        else if (m["t"] == "theme_remove") c.from_web = true, c.theme_remove(b, m["name"], true), c.from_web = false;
        else if (m["t"] == "view_end" && c.view_on(true)) c.view_end();  // Esc in the zen plugin's focus view
        else if (m["t"] == "choice") c.choice_act(atoi(m["i"].c_str()), m["text"]);  // a plugin's question: the row picked, 0 cancelled
        else if (m["t"] == "radfail") c.radio_client_fail(m["url"], m["why"]);  // the browser couldn't play the direct stream it was given
        else if (m["t"] == "pwin") c.pwin_act(m["a"], atoi(m["i"].c_str()), atoi(m["b"].c_str()), m["text"]);  // a plugin's window: a row picked, a button, a tab, a search, closed
        else if (m["t"] == "more") {  // scrolled to the top: the BACKLOG lines before line number "before", for this browser
            long long base = b->added - (long long)b->lines.size(), end = atoll(m["before"].c_str()) - base;
            size_t to = (size_t)std::max(0LL, std::min(end, (long long)b->lines.size()));
            cl.conn.out += ws_frame(lines_json(b, "older", to > BACKLOG ? to - BACKLOG : 0, to));
        }
        else if (m["t"] == "about") {  // the /about dialog
            std::vector<int> typed;
            std::string o = "{\"t\":\"about\",\"lines\":[";
            for (auto& l : about_lines(c.theme, -99, true, &typed, c.update_ver, c.nightly_offer())) o += std::string(o.back() == '[' ? "" : ",") + json_str(l);
            o += "],\"typed\":[";
            for (int i : typed) o += std::string(o.back() == '[' ? "" : ",") + std::to_string(i);
            cl.conn.out += ws_frame(o + "]}");
        } else if (m["t"] == "emoji") {  // ":smi" completion: [name, emoji] rows, asked for the first time one is typed
            std::string o = "{\"t\":\"emoji\",\"list\":[";
            for (auto& [k, e] : emoji_table()) o += std::string(o.back() == '[' ? "" : ",") + "[" + json_str(k) + "," + json_str(e) + "]";
            cl.conn.out += ws_frame(o + "]}");
        } else if (m["t"] == "args") {  // completion: the names for a command's next word (networks, backups...), asked once per word
            std::string o = "{\"t\":\"args\",\"key\":" + json_str(m["key"]) + ",\"list\":[";
            for (auto& [n, note] : c.arg_names(b, m["cmd"], split(m["before"], ' '))) o += std::string(o.back() == '[' ? "" : ",") + "[" + json_str(n) + "," + json_str(note) + "]";
            cl.conn.out += ws_frame(o + "]}");
        } else if (m["t"] == "settings") {  // the settings dialog: [section, key, value, default, unsaved, secret, choices, category, header, shared, over, unit, hint]
            std::string o = "{\"t\":\"settings\",\"list\":[";
            for (auto& r : c.setting_rows()) {  // secrets: only whether they're set; choices: a switch or a list
                o += std::string(o.back() == '[' ? "" : ",") + "[" + json_str(r.sec) + "," + json_str(r.key) + "," +
                     json_str(r.secret ? (r.val.empty() ? "" : "\x01") : r.val) + "," + json_str(r.secret ? "" : r.def) + "," +
                     (r.unsaved ? "1" : "0") + "," + (r.secret ? "1" : "0") + ",[";
                for (size_t i = 0; i < r.choices.size(); i++) o += (i ? "," : "") + json_str(r.choices[i]);
                o += "]," + json_str(r.cat) + "," + json_str(r.head) + "," + (r.shared ? "1" : "0") + "," + json_str(r.over) + "," + json_str(r.unit) + "," + json_str(c.setting_hint(r.sec, r.key)) + "]";
            }
            bool poll = m.count("poll");  // the window asking again to follow changes made elsewhere: it doesn't take the refusal a /set left for the next answer
            cl.conn.out += ws_frame(o + "],\"poll\":" + (poll ? "1" : "0") + ",\"err\":" + json_str(poll ? "" : c.set_refused + (c.set_refused.empty() ? "" : " (unchanged)")) + "}");
            if (!poll) c.set_refused.clear();
        } else if (m["t"] == "plugref") {  // the plugin window's Available tab: fetch the catalog
            c.plugin_refresh(b);
        } else if (m["t"] == "plugins") {  // the plugin window: installed, the catalog, the scopes, and the console's newest line (the last action's answer)
            Buffer* con = c.bufs.front().get();
            auto arr = [](const std::vector<std::string>& v) {
                std::string o = "[";
                for (auto& x : v) o += (o.size() > 1 ? "," : "") + json_str(x);
                return o + "]";
            };
            std::string o = "{\"t\":\"plugins\",\"fetching\":" + std::string(c.catalog ? "1" : "0") + ",\"have\":" + (c.catalog_have ? "1" : "0") +
                            ",\"err\":" + json_str(c.catalog_err) + ",\"age\":" + std::to_string(c.catalog_have ? (long long)(time(nullptr) - c.catalog_at) : -1) + ",\"scopes\":" + arr(c.plugin_scopes()) + ",\"added\":" + std::to_string(con->added) +
                            ",\"last\":" + json_str(con->lines.empty() ? "" : mirc_strip(con->lines.back().text)) +
                            ",\"lasterr\":" + (!con->lines.empty() && con->lines.back().kind == LK::ERROR ? "1" : "0") + ",\"installed\":[";
            bool first = true;
            for (auto& pi : c.plugin_info()) {
                o += std::string(first ? "" : ",") + "{\"name\":" + json_str(pi.name) + ",\"state\":" + json_str(pi.state) + ",\"version\":" + json_str(pi.version) +
                     ",\"local\":" + json_str(pi.local) + ",\"desc\":" + json_str(pi.desc) + ",\"author\":" + json_str(pi.author) + ",\"contact\":" + json_str(pi.contact) +
                     ",\"official\":" + (pi.official ? "1" : "0") + ",\"cat\":" + (pi.in_catalog ? "1" : "0") + ",\"update\":" + (pi.update ? "1" : "0") + ",\"edited\":" + (pi.edited ? "1" : "0") + ",\"on\":" + arr(pi.on_in) + ",\"cmds\":" + arr(pi.cmds) + ",\"sets\":[";
                first = false;
                for (size_t i = 0; i < pi.sets.size(); i++)
                    o += std::string(i ? "," : "") + "{\"key\":" + json_str(pi.sets[i].key) + ",\"def\":" + json_str(pi.sets[i].def) +
                         ",\"scope\":\"" + pi.sets[i].scope + "\",\"flag\":" + (pi.sets[i].flag ? "1" : "0") + ",\"help\":" + json_str(pi.sets[i].help) + ",\"choices\":" + arr(pi.sets[i].choices) + ",\"secret\":" + (secret_key(pi.sets[i].key) ? "1" : "0") + "}";
                o += "],\"panel\":";  // isekur.panel: status lines, a sun and moon, buttons
                if (pi.has_panel()) {
                    o += "{\"lines\":" + arr(pi.panel_lines) + ",\"sky\":" + std::to_string(pi.panel_sky) + ",\"actions\":[";
                    for (size_t i = 0; i < pi.panel_actions.size(); i++)
                        o += std::string(i ? "," : "") + "[" + json_str(pi.panel_actions[i].first) + "," + json_str(pi.panel_actions[i].second) + "]";
                    o += "]}";
                } else o += "null";
                o += ",\"cfg\":{";  // what each of its sections sets: {"": {...}, "sekurnet": {...}}
                bool f2 = true;
                for (auto& [sec, kv] : c.cfg) {
                    std::string base = "plugin." + pi.name;
                    if (sec != base && sec.rfind(base + "@", 0) != 0) continue;
                    o += std::string(f2 ? "" : ",") + json_str(sec == base ? "" : sec.substr(base.size() + 1)) + ":{";
                    f2 = false;
                    bool f3 = true;
                    for (auto& [k, v] : kv) o += std::string(f3 ? "" : ",") + json_str(k) + ":" + json_str(secret_key(k) && !v.empty() ? "********" : v), f3 = false;  // a token never leaves
                    o += "}";
                }
                o += "}}";
            }
            o += "],\"catalog\":[";
            first = true;
            for (auto& r : c.catalog_rows())
                o += std::string(first ? "" : ",") + "{\"name\":" + json_str(r.name) + ",\"version\":" + json_str(r.version) + ",\"desc\":" + json_str(r.desc) +
                     ",\"local\":" + json_str(r.local) + ",\"installed\":" + (r.installed ? "1" : "0") + ",\"update\":" + (r.update ? "1" : "0") + ",\"edited\":" + (r.edited ? "1" : "0") + ",\"new\":" + (r.too_new ? "1" : "0") +
                     ",\"author\":" + json_str(r.author) + ",\"contact\":" + json_str(r.contact) + ",\"official\":" + (r.official ? "1" : "0") + "}",
                first = false;
            cl.conn.out += ws_frame(o + "]}");
        } else if (m["t"] == "logrm") {  // /logs: delete one day, a channel's, a network's or (net "") every log
            // with a lock password: that password first, sent along (the page asks for it)
            if (c.lock_on())
                if (auto e = c.lock_try(m["pass"], "nothing was deleted"); !e.empty()) {
                    cl.conn.out += ws_frame("{\"t\":\"logrm\",\"err\":" + json_str(e) + "}");
                    continue;
                }
            int n = c.log_remove(m["net"], m["name"], m["day"], m["cur"] == "1");
            cl.conn.out += ws_frame("{\"t\":\"logrm\",\"n\":" + std::to_string(n) + "}");
        } else if (m["t"] == "logs" || m["t"] == "logread" || m["t"] == "logfind") {  // /logs: the log browser
            // only what log_files() lists is read: the browser names a file by network, name and day, never by a path
            auto files = c.log_files();
            bool rot = c.opt_on(nullptr, "log_rotate", true);  // off: one file for every day, so its lines say which, as in the terminal
            auto tfmt = [&](const LogFile& f) { return f.current && !rot ? "%Y-%m-%d %H:%M:%S" : "%H:%M:%S"; };
            auto arr = [&](const std::vector<Line>& v, size_t from, const char* fmt) {
                std::string o = "[";
                for (size_t i = from; i < v.size(); i++) o += (i > from ? "," : "") + line_json(v[i], fmt);
                return o + "]";
            };
            if (m["t"] == "logs") {
                bool on = false;
                for (auto& s : c.servers) on |= c.opt_on(s.get(), "log", false);
                // at: the tab it was opened from, as the files name it ("net" or "net\tname")
                std::string at = b->srv ? b->srv->cfg.name + (b->type == BT::STATUS ? "" : "\t" + safe_name(b->name)) : "";
                std::string o = "{\"t\":\"logs\",\"on\":" + std::string(on ? "1" : "0") + ",\"lock\":" + (c.lock_on() ? "1" : "0") + ",\"at\":" + json_str(at) + ",\"files\":[";
                for (size_t i = 0; i < files.size(); i++)
                    o += (i ? ",[" : "[") + json_str(files[i].net) + "," + json_str(files[i].name) + "," + json_str(files[i].day) + "," +
                         std::to_string(files[i].size) + "," + (files[i].current ? "1" : "0") + "]";
                cl.conn.out += ws_frame(o + "]}");
            } else if (m["t"] == "logread") {
                for (auto& f : files) {
                    if (f.net != m["net"] || f.name != m["name"] || f.day != m["day"] || f.current != (m["cur"] == "1")) continue;
                    bool cut = false;
                    auto v = log_read(f.path, &cut);
                    const size_t MAX = 20000;  // ponytail: a year-long unrotated log in one message is too much; page it if wanted
                    size_t from = v.size() > MAX ? v.size() - MAX : 0;
                    cl.conn.out += ws_frame("{\"t\":\"logread\",\"net\":" + json_str(f.net) + ",\"name\":" + json_str(f.name) + ",\"day\":" + json_str(f.day) +
                                            ",\"cur\":" + (f.current ? "1" : "0") + ",\"cut\":" + (cut || from ? "1" : "0") + ",\"base\":" + std::to_string(from) + ",\"lines\":" + arr(v, from, tfmt(f)) + "}");
                    break;
                }
            } else {  // a network's or a channel's every day
                std::vector<size_t> which;
                for (size_t i = 0; i < files.size(); i++)
                    if (files[i].net == m["net"] && (m["name"].empty() || files[i].name == m["name"])) which.push_back(i);
                bool more = false;
                auto hits = log_search(files, which, log_query(m["q"], m["ev"] != "0"), 2000, &more);
                std::string o = "{\"t\":\"logfind\",\"q\":" + json_str(m["q"]) + ",\"more\":" + (more ? "1" : "0") + ",\"hits\":[";
                for (size_t i = 0; i < hits.size(); i++) {
                    auto& f = files[hits[i].file];
                    o += (i ? ",[" : "[") + json_str(f.name) + "," + json_str(f.day) + "," + (f.current ? "1" : "0") + "," + std::to_string(hits[i].line) + "," + line_json(hits[i].l, tfmt(f)) + "]";
                }
                cl.conn.out += ws_frame(o + "]}");
            }
        } else if (m["t"] == "menu") {  // the right-click nick (or, without one, channel tab) menu, for this browser only
            bool tab = m["nick"].empty();
            std::string o = "{\"t\":\"menu\",\"nick\":" + json_str(!tab ? m["nick"] : b->type == BT::STATUS && b->srv ? b->srv->cfg.name : b->name) + ",\"items\":[";
            for (auto& [l, cmd] : tab ? c.tab_menu(b) : c.nick_menu(b, m["nick"])) o += std::string(o.back() == '[' ? "" : ",") + "[" + json_str(l) + "," + json_str(cmd) + "]";
            cl.conn.out += ws_frame(o + "]}");
        }
        if (cl.conn.closing) return;
    }
}

// ---- events -> JSON ----------------------------------------------------------
static const char* KIND[] = {"msg", "action", "notice", "join", "part", "quit",
                             "nick", "mode", "topic", "info", "error", "host"};

// the terminal's time stamp: [general] timestamp, else the theme's
static std::string ts_fmt(const Core& c) { return ini_get(c.cfg, "general", "timestamp", c.theme.lay("timestamp", "%H:%M")); }

static std::string line_json(const Line& l, const std::string& fmt) {
    std::string sn;  // a server's notice to its opers: its kind and its parts
    if (l.badge_kind == 's') {
        Snote n = snote_parse(l);
        sn = ",\"sn\":{\"l\":" + json_str(n.label) + ",\"c\":\"" + std::string(1, n.cls) + "\",\"p\":[";
        for (auto& [role, s] : n.parts) sn += std::string(sn.back() == '[' ? "" : ",") + "[\"" + role + "\"," + json_str(s) + "]";
        sn += "]}";
    }
    Day d = day_of(l.ts);  // dy, de: the day separator's name and midnight, by iSekur's clock like tf
    return "{\"ts\":" + std::to_string((long long)l.ts) + ",\"tf\":" + json_str(fmt_time(l.ts, fmt)) + ",\"dy\":" + json_str(d.name) + ",\"de\":" + std::to_string((long long)d.end) + ",\"k\":\"" + KIND[(int)l.kind] +
           "\",\"n\":" + json_str(l.nick) + ",\"x\":" + json_str(l.text) +
           ",\"s\":" + (l.self ? "1" : "0") + ",\"h\":" + (l.hilight ? "1" : "0") + (l.typed_at ? ",\"ty\":1" : "") + (l.to_me ? ",\"pm\":1" : "") + (l.e2e ? ",\"e\":1" : "") + (l.fx_at ? ",\"fx\":1" : "") + (l.idle ? ",\"i\":1" : "") + (l.badge.empty() ? "" : ",\"bd\":" + json_str(l.badge)) + (l.badge_kind ? ",\"bk\":\"" + std::string(1, l.badge_kind) + "\"" : "") +
           (l.color >= 0 ? ",\"c\":\"" + rgb_hex(l.color) + "\"" : "") + (l.id ? ",\"id\":" + std::to_string(l.id) : "") +
           (l.embeds.empty() ? "" : ",\"em\":[" + l.embeds + "]") + sn + "}";
}

std::string Web::buf_json(Buffer* b, bool full) {
    static const char* TYPE[] = {"status", "channel", "query"};
    static const char* STATE[] = {"disconnected", "connecting", "registering", "connected"};
    Server* s = b->srv;
    std::string srv = !s ? "cmd" : s->label();  // same label as the console tabs
    // ponytail: whole nicklist per update (coalesced in flush()); diff it if huge channels lag
    auto avatar = [&](const std::string& key, const std::string& host) {  // key: lower(nick). Nobody ignored has one
        auto a = s ? s->avatars.find(key) : std::map<std::string, std::string>::iterator();
        return !s || a == s->avatars.end() || c.ignored(s, key + "!" + host) ? "" : a->second;
    };
    std::string nicks = "[";
    for (auto& kv : b->nicks) {
        if (nicks.size() > 1) nicks += ",";
        const NickEntry& e = kv.second;  // [prefix, nick, away, bot, account, real name, avatar]: the last three only when known
        std::string av = avatar(kv.first, e.host);
        nicks += "[" + json_str(e.prefix) + "," + json_str(e.nick) + "," + (e.away ? "1" : "0") + "," + (e.bot ? "1" : "0") +
                 (e.account.empty() && e.realname.empty() && av.empty() ? "" : "," + json_str(e.account) + "," + json_str(e.realname)) + (av.empty() ? "" : "," + json_str(av)) + "]";
    }
    nicks += "]";
    std::string av;  // a query has no nick list: [theirs, ours]
    if (s && b->type == BT::QUERY) {
        std::string them = avatar(s->lower(b->name), ""), me = avatar(s->lower(s->nick), "");
        if (!them.empty() || !me.empty()) av = ",\"av\":[" + json_str(them) + "," + json_str(me) + "]";
    }
    std::string typing;  // +typing: who's typing here
    for (auto& kv : b->typing) {
        auto it = b->nicks.find(kv.first);
        typing += (typing.empty() ? "" : ",") + json_str(it != b->nicks.end() ? it->second.nick : b->type == BT::QUERY ? b->name : kv.first);
    }
    // most updates are activity, unread counts, lag: the browsers keep the list they have
    // (a 2000 user channel is ~60K of JSON, and a re-sort and redraw there)
    if (!full) {
        std::string& last = sent_nicks[b->id];
        if (last == nicks) nicks.clear();
        else last = nicks;
    }
    auto fc = c.fold_cfg(b);  // eventshidemgr: how the page folds runs of events (1 on, 2 names, 4 nicks, 8 keep in /quiet, 16 << kind: the kinds that fold)
    auto fold_flags = [](const Core::FoldCfg& f) { int e = 1 | (f.names ? 2 : 0) | (f.nicks ? 4 : 0) | (f.quiet ? 8 : 0); for (int k = 0; k < 7; k++) if (f.has(k)) e |= 16 << k; return e; };
    return "{\"t\":\"buf\",\"id\":" + std::to_string(b->id) + ",\"name\":" + json_str(b->name) +
           ",\"type\":\"" + TYPE[(int)b->type] + "\",\"srv\":" + json_str(srv) + ",\"net\":" + json_str(s ? s->cfg.name : "") +
           ",\"topic\":" + json_str(b->topic) + ",\"modes\":" + json_str(b->modes) +
           ",\"home\":" + (s ? "0" : "1") + ",\"fold\":" + (b->collapsed ? "1" : "0") + ",\"q\":" + (b->quiet ? "1" : b->smart ? "2" : "0") + ",\"mute\":" + (c.muted(b) ? "1" : "0") + ",\"e2e\":" + (e2e_on(b) ? "1" : "0") +
           ",\"act\":" + std::to_string(b->activity) + ",\"unread\":" + std::to_string(b->unread) + ",\"joined\":" + (b->joined ? "1" : "0") +
           ",\"me\":" + json_str(s ? s->nick : "") + ",\"pc\":" + std::to_string(s && c.plugin_hooks("paste", s, b->name) ? 0 : atoi(c.opt(s, "paste_confirm", "5").c_str())) +
           (c.plugin_hooks("drop", s, b->type == BT::CHANNEL || b->type == BT::QUERY ? b->name : "") ? ",\"drop\":1" : "") +  // a plugin takes files here: the drop zone, the 📎 button
           (c.pass_buf == b && c.pass_web ? ",\"ask\":{\"title\":" + json_str(c.pass_title) + ",\"label\":" + json_str(c.pass_label) +
                                                ",\"hidden\":" + (c.pass_hidden ? "true" : "false") + ",\"info\":" + json_strs(c.pass_info) + "}" : "") +
           ",\"state\":\"" + (s ? STATE[(int)s->state] : "connected") + "\"" +
           ",\"typing\":[" + typing + "]" + av + (c.nicklist_colored(b) ? ",\"nc\":1" : "") +
           (fc.on ? ",\"ef\":" + std::to_string(fold_flags(fc)) : "") +
           ",\"prefixes\":" + json_str(s ? s->prefix_chars : "") + (nicks.empty() ? "" : ",\"nicks\":" + nicks) + "}";
}

std::string Web::order_json() {
    std::string o = "{\"t\":\"order\",\"ids\":[";
    for (size_t i = 0; i < c.bufs.size(); i++) o += (i ? "," : "") + std::to_string(c.bufs[i]->id);
    return o + "]}";
}

std::string Web::theme_json() {
    bool logs = c.opt_on(nullptr, "log", false);  // on anywhere: the Logs button
    for (auto& sv : c.servers) logs |= c.opt_on(sv.get(), "log", false);
    const Theme& T = c.look(true);  // the focus view's theme while it's on here; "name" stays the configured one (the picker's)
    // isekur.tint (twilight): the page gets the colors the terminal draws, worked out by the same code; the tint itself goes along for mIRC colors
    const Tint& tn = c.tint;
    bool tw = tn.web && tn.on();
    RGB dbg = T.get("default").bg;
    auto shade = [&](Style s) { if (tw) s.fg = tint_fg(s.fg, s.bg >= 0 ? s.bg : dbg, tn), s.bg = tint_color(s.bg, tn); return s; };
    char tj[112] = "null";  // r, g, b, dim, and 1 when the pictures and videos are tinted too
    if (tw) snprintf(tj, sizeof tj, "[%.4f,%.4f,%.4f,%.4f,%d]", tn.now[0], tn.now[1], tn.now[2], tn.now[3], tn.media ? 1 : 0);
    std::string o = "{\"t\":\"theme\",\"name\":" + json_str(c.theme.name) + ",\"sb\":" + std::to_string(c.max_lines) +
                    ",\"font\":" + json_str(ini_get(c.cfg, "general", "web_font")) + ",\"fsize\":" + json_str(ini_get(c.cfg, "general", "web_font_size", T.lay("font_size", ""))) +
                    ",\"tsa\":" + json_str(ini_get(c.cfg, "general", "timestamp_align")) + ",\"tsh\":" + json_str(ini_get(c.cfg, "general", "timestamp_hover")) + ",\"tree\":" + json_str(ini_get(c.cfg, "general", "web_tree_lines")) + ",\"treew\":" + json_str(ini_get(c.cfg, "general", "web_tree_width")) + ",\"ah\":" + json_str(ini_get(c.cfg, "general", "web_tree_autohide")) + ",\"ub\":" + json_str(ini_get(c.cfg, "general", "web_unread_badge")) + ",\"compact\":" + json_str(ini_get(c.cfg, "general", "web_compact")) + ",\"group\":" + json_str(ini_get(c.cfg, "general", "web_nick_grouping")) + ",\"snf\":" + (c.opt_on(nullptr, "snotice_format", true) ? "1" : "0") + ",\"ip\":" + (c.opt_on(nullptr, "input_prompt", true) ? "1" : "0") + ",\"tn\":" + (c.opt_on(nullptr, "tab_numbers", true) ? "1" : "0") + ",\"ico\":" + (c.opt_on(nullptr, "web_tab_icons", true) ? "1" : "0") + ",\"swipe\":" + (c.opt_on(nullptr, "mobile_gestures", true) ? "1" : "0") + ",\"logs\":" + (logs ? "1" : "0") +
                    ",\"zen\":" + (c.view_on(true) ? "{\"w\":" + std::to_string(c.view.width) + ",\"n\":" + std::to_string(c.view.lines) + ",\"ev\":" + (c.view.events ? "1" : "0") + "}" : "null") + ",\"tint\":" + tj + ",\"el\":{";
    bool first = true;
    RGB tbg = T.get("tabbar").bg >= 0 ? T.get("tabbar").bg : dbg;
    for (auto& [k, st0] : T.el) {
        Style st = shade(st0);
        // the page draws a tab's activity color on the tab list and the status line, never on the badge background the theme gives it:
        // tinted against that badge, lounge's white on red turned black, unreadable on the slate tab list
        if (tw && (k == "tab_data" || k == "tab_msg" || k == "tab_hilight")) st.fg = tint_fg(st0.fg, tbg, tn);
        o += (first ? "" : ",") + json_str(k) + ":{\"fg\":" + json_str(rgb_hex(st.fg)) +
             ",\"bg\":" + json_str(rgb_hex(st.bg)) + ",\"a\":" + std::to_string(st.attr) + "}";
        first = false;
    }
    for (auto [k, n0] : {std::pair<const char*, Style>{"note", note_style(T)}, {"plugin", plugin_style(T)}, {"fold", fold_style(T)}, {"link", link_style(T)}, {"tab_snotices", snotices_style(T)}})  // the badges, eventshidemgr's row and the links, made like the terminal's
        if (!T.el.count(k)) {
            Style n = shade(n0);
            o += std::string(first ? "" : ",") + json_str(k) + ":{\"fg\":" + json_str(rgb_hex(n.fg)) + ",\"bg\":" + json_str(rgb_hex(n.bg)) + ",\"a\":1}", first = false;
        }
    o += "},\"lay\":{";
    first = true;
    auto lay = T.layout;
    if (auto nw = ini_get(c.cfg, "general", "nick_width"); !nw.empty()) lay["nick_width"] = nw;  // /set nick_width beats the theme's
    lay["complete_suffix"] = c.complete_suffix();  // nick completion at a line's start, like the terminal's
    for (auto& [k, v] : lay) o += (first ? "" : ",") + json_str(k) + ":" + json_str(v), first = false;
    o += "},\"fm\":{";  // [formats] the page lays out itself: its status line and prompt, a whois
    first = true;
    for (const char* k : {"status", "prompt", "whois", "whowas"})
        if (auto f = T.formats.find(k); f != T.formats.end()) o += (first ? "" : ",") + json_str(k) + ":" + json_str(f->second), first = false;
    o += "},\"nicks\":[";
    auto nk = [&](RGB n) { return tw ? tint_fg(n, dbg, tn) : n; };
    for (size_t i = 0; i < T.nicks.size(); i++) o += (i ? "," : "") + json_str(rgb_hex(nk(T.nicks[i])));
    o += "],\"self\":" + json_str(rgb_hex(c.own_nick_on() ? nk(T.self_nick) : -1)) + ",\"themes\":[";  // self: your nick's own color (own_nick_color); the installed themes, for the /theme picker
    first = true;
    for (auto& n : theme_names()) o += (first ? "" : ",") + json_str(n), first = false;
    return o + "]}";
}

// the /theme picker: installed themes, the ones that can be uninstalled (name: file), the catalog's and what it says about them
std::string Web::themecat_json() {
    auto arr = [](const std::vector<std::string>& v) {
        std::string o = "[";
        for (auto& x : v) o += (o.size() > 1 ? "," : "") + json_str(x);
        return o + "]";
    };
    auto have = theme_names();
    std::vector<std::string> mine;
    std::vector<std::string> upd;  // older than the catalog's
    std::string rm;
    for (auto& n : have) {
        if (c.theme_outdated(n)) upd.push_back(n);
        if (!theme_shipped(n)) mine.push_back(n);
        if (std::string p = c.theme_removable(n); !p.empty()) rm += (rm.empty() ? "" : ",") + json_str(n) + ":" + json_str(p);
    }
    std::string info;  // name -> author, description, github, contact, added
    for (auto& [n, e] : c.tcat.index) {
        auto i = c.theme_info(n);
        if (i.empty()) continue;
        std::string o;
        for (const char* k : {"author", "description", "github", "contact", "added"})
            if (!i[k].empty()) o += (o.empty() ? "" : ",") + json_str(k) + ":" + json_str(i[k]);
        info += (info.empty() ? "" : ",") + json_str(n) + ":{" + o + "}";
    }
    std::string cat;  // every theme the catalog lists, installed copy changed or not: its screenshot shows for all of them
    for (auto& kv : c.tcat.index) cat += (cat.empty() ? "" : ",") + json_str(kv.first);
    std::string newer;  // themes this iSekur is too old for
    for (auto& n : c.tcat.newer) newer += (newer.empty() ? "" : ",") + json_str(n);
    // screenshots come to the browser straight from the catalog's address: https only
    std::string shots = c.tcat.base.rfind("https://", 0) == 0 ? c.tcat.base + "screenshots/" : "";
    return "{\"t\":\"themecat\",\"themes\":" + arr(have) + ",\"mine\":" + arr(mine) + ",\"rm\":{" + rm + "},\"avail\":" + arr(c.theme_available()) +
           ",\"info\":{" + info + "},\"cat\":[" + cat + "],\"upd\":" + arr(upd) + ",\"newer\":[" + newer + "],\"shots\":" + json_str(shots) +
           ",\"st\":" + (c.tcat.state == ThemeCatalog::HAVE ? "\"ok\"" : c.tcat.state == ThemeCatalog::OFFLINE ? "\"off\"" : "\"loading\"") + "}";
}

// lines [from, to) of b; "first": the line number of the first (Buffer::added), "older": one before it
std::string Web::lines_json(Buffer* b, const char* t, size_t from, size_t to) {
    std::string fmt = ts_fmt(c);
    long long first = b->added - (long long)b->lines.size() + (long long)from;
    std::string ls = std::string("{\"t\":\"") + t + "\",\"buf\":" + std::to_string(b->id) + ",\"first\":" + std::to_string(first) + ",\"lines\":[";
    for (size_t i = from; i < to; i++) ls += (i > from ? "," : "") + line_json(b->lines[i], fmt);
    return ls + "]}";
}

std::string Web::lines_json(Buffer* b) {
    return lines_json(b, "lines", b->lines.size() > BACKLOG ? b->lines.size() - BACKLOG : 0, b->lines.size());
}

void Web::snapshot(Client& cl) {
    auto send = [&](const std::string& j) { cl.conn.out += ws_frame(j); };
    send(theme_json());
    send(std::string("{\"t\":\"ss\",\"on\":") + (c.screen_by.empty() ? "false" : "true") + "}");  // off too: a page back from a dropped connection may still show one
    send(radio_json());  // off too, locked or not: a page that was playing a direct stream while iSekur restarted must stop
    if (c.locked) { send(lock_json()); return; }  // the rest once it's unlocked
    sent_nicks.clear();  // the next update of each goes out whole to everyone, whatever this one got
    for (auto& b : c.bufs) {
        send(buf_json(b.get(), true));
        known.insert(b->id);
    }
    send(order_json());
    send(cmds_json());
    send(keys_json());
    send(stat_json());
    if (c.active) send("{\"t\":\"active\",\"buf\":" + std::to_string(c.active->id) + "}");
    send(split_json());
    send(dcc_json());
    // the lines last, the tab on screen first: the page is usable while a slow link still brings the rest. The other tabs
    // get their newest ones and all the unread (the page counts those); it asks for older ones when it shows them
    auto lines = [&](Buffer* b) {
        size_t have = b->lines.size(), n = b == c.active || b->name[0] == '*' ? BACKLOG : std::min(BACKLOG, std::max<size_t>(100, b->unread + 20));
        send(lines_json(b, "lines", have > n ? have - n : 0, have));
    };
    if (c.active) lines(c.active);
    for (auto& b : c.bufs) if (b.get() != c.active) lines(b.get());
    std::string hist;  // each tab's last typed lines, for Up: the whole set, so none is left from before a restart
    for (auto& b : c.bufs) {
        std::string ls;
        for (size_t n = b->sent.size(), i = n > 50 ? n - 50 : 0; i < n; i++)
            if (b->sent[i].size() <= 4096) ls += (ls.empty() ? "" : ",") + json_str(b->sent[i]);  // a huge paste stays behind
        if (!ls.empty()) hist += (hist.empty() ? "" : ",") + ("\"" + std::to_string(b->id) + "\":[" + ls + "]");
    }
    send("{\"t\":\"hist\",\"tabs\":{" + hist + "}}");
    send(update_json());  // the page takes it as the end of all this
    if (c.pwin.open) send(pwin_json());
    if (!c.choices.empty()) send(choice_json());
}

std::string Web::update_json() { return "{\"t\":\"update\",\"ver\":" + json_str(c.update_ver) + "}"; }

std::string Web::lock_json() {
    return std::string("{\"t\":\"lock\",\"on\":") + (c.locked ? "true" : "false") + ",\"bio\":" + (c.locked && c.bio_on() ? "true" : "false") + ",\"msg\":" +
           json_str(c.lock_msg.empty() ? "" : c.lock_msg.substr(c.lock_msg[0] == '!')) +
           ",\"peek\":" + std::to_string(std::max(0, atoi(c.opt(nullptr, "lock_prompt_timeout", "30").c_str()))) + "}";
}

// ---- Face ID: the devices (settings, Security) and the lock box's answer -----
// the browser makes the passkey and answers the challenges; only its public key comes here (Core::passkeys)
std::string Web::bio_list_json() {
    std::string o = std::string("{\"t\":\"bio_list\",\"on\":") + (c.opt_on(nullptr, "lock_biometric", false) ? "true" : "false") +
                    ",\"lock\":" + (c.lock_on() ? "true" : "false") + ",\"list\":[";
    for (auto& k : c.passkeys())
        o += std::string(o.back() == '[' ? "" : ",") + "{\"id\":" + json_str(k.id) + ",\"name\":" + json_str(k.name) +
             ",\"on\":" + (k.on ? "true" : "false") + ",\"added\":" + std::to_string((long long)k.added) + "}";
    return o + "]}";
}

void Web::bio(Client& cl, std::map<std::string, std::string>& m, Buffer* b) {
    auto send = [&](const std::string& j) { cl.conn.out += ws_frame(j); };
    auto err = [&](const std::string& e) { send("{\"t\":\"bio_err\",\"msg\":" + json_str(e) + "}"); };
    auto& ks = c.passkeys();
    auto find = [&](const std::string& id) {
        auto it = std::find_if(ks.begin(), ks.end(), [&](const Core::Passkey& k) { return k.id == id; });
        return it == ks.end() ? nullptr : &*it;
    };
    auto challenge = [&](bool is_new) {
        unsigned char r[32];
        RAND_bytes(r, sizeof r);
        cl.bio_chal.assign((char*)r, sizeof r), cl.bio_until = time(nullptr) + 300, cl.bio_new = is_new;
        return b64(cl.bio_chal);
    };
    auto take = [&](bool is_new) {  // the challenge, once: a second answer to it is refused
        std::string ch = cl.bio_chal;
        bool ok = !ch.empty() && cl.bio_new == is_new && time(nullptr) <= cl.bio_until;
        cl.bio_chal.clear();
        return ok ? ch : "";
    };
    const std::string& t = m["t"];
    if (t == "bio_chal") {  // the lock box: a challenge, and which devices may answer it
        if (!c.bio_on()) return send("{\"t\":\"bio_chal\",\"ids\":[]}");
        std::string ids = "[";
        for (auto& k : ks) if (k.on) ids += (ids.size() > 1 ? "," : "") + json_str(k.id);
        send("{\"t\":\"bio_chal\",\"chal\":\"" + challenge(false) + "\",\"ids\":" + ids + "]}");
    } else if (t == "bio_unlock") {
        Core::Passkey* k = find(m["id"]);
        std::string ch = take(false), why;
        if (ch.empty()) return c.unlock_by("Took too long: try again");  // not a wrong try: the page asks for a new challenge
        uint32_t count = 0;
        std::string e = c.lock_count([&] {
            if (!c.bio_on() || !k || !k->on) return why = "not a device that's on", false;
            why = webauthn_check("webauthn.get", unb64(m["cdj"]), unb64(m["ad"]), ch, cl.origin, unb64(k->key), unb64(m["sig"]), &count);
            // a counter that went back means a copied key; 0 and 0: one that doesn't count (iOS passkeys)
            if (why.empty() && (count || k->count) && count <= k->count) why = "an old signature count";
            return why.empty();
        }, "That didn't unlock it", "type the password");
        if (!why.empty()) c.print(c.bufs.front().get(), LK::ERROR, "✕ Face ID unlock refused: " + why + " (" + cl.ip + ")");
        if (e.empty()) {
            k->count = count, c.passkeys_save(c.bufs.front().get());
            c.print(c.bufs.front().get(), LK::INFO, "Unlocked with Face ID: " + k->name + " (" + cl.ip + ")");
        }
        c.unlock_by(e);
    } else if (t == "bio_list") {
        send(bio_list_json());
    } else if (t == "bio_new") {  // set up this device: the lock password, then a challenge to make the passkey with
        if (!c.lock_on()) return err("No lock password yet: /lock sets one");
        if (auto e = c.lock_try(m["pass"], "nothing was set up"); !e.empty()) return err(e);
        std::string ex = "[";
        for (auto& k : ks) ex += (ex.size() > 1 ? "," : "") + json_str(k.id);
        unsigned char uid[32];
        SHA256((const unsigned char*)c.cfg_path.data(), c.cfg_path.size(), uid);  // the same user for every device of this iSekur
        send("{\"t\":\"bio_new\",\"chal\":\"" + challenge(true) + "\",\"user\":\"" + b64(std::string((char*)uid, 16)) +
             "\",\"name\":" + json_str(cl.ua.find(" on ") != std::string::npos ? cl.ua.substr(cl.ua.find(" on ") + 4) : cl.ua.empty() ? "device" : cl.ua) + ",\"ids\":" + ex + "]}");
    } else if (t == "bio_add") {
        std::string id = m["id"], key = m["key"], ch = take(true);
        if (id.empty() || unb64(id).empty() || find(id)) return err("That device is already set up");
        if (m["alg"] != "-7") return err("This device's key isn't ES256: iSekur can't check it");
        if (auto e = webauthn_check("webauthn.create", unb64(m["cdj"]), unb64(m["ad"]), ch, cl.origin, unb64(key), "", nullptr); !e.empty())
            return err("Not set up: " + e);
        std::string name = trim(m["name"]).substr(0, 60);
        bool first = ks.empty();
        ks.push_back({id, key, name.empty() ? "device" : name, true, 0, time(nullptr)});
        if (!c.passkeys_save(b)) { ks.pop_back(); return err("Couldn't save it: see the server tab"); }
        if (first && !c.opt_on(nullptr, "lock_biometric", false)) {  // the first device: Face ID on, saved like /lock's keys
            Ini part;
            c.cfg["general"]["lock_biometric"] = part["general"]["lock_biometric"] = "on", c.unsaved["general"].erase("lock_biometric");
            std::string se;
            if (!ini_save(c.cfg_path, part, se)) c.print(b, LK::ERROR, se);
        }
        c.print(b, LK::INFO, "Face ID set up: " + ks.back().name + " can unlock the webchat (" + cl.ip + ")");
        send("{\"t\":\"bio_ok\",\"id\":" + json_str(id) + "}");
        send(bio_list_json());
    } else if (t == "bio_set" || t == "bio_name") {  // a device on or off, renamed: no password, it only unlocks
        Core::Passkey* k = find(m["id"]);
        if (!k) return err("No such device");
        std::string name = trim(m["name"]).substr(0, 60);
        if (t == "bio_set") k->on = m["on"] == "true" || m["on"] == "1";
        else if (!name.empty()) k->name = name;
        c.passkeys_save(b);
        send(bio_list_json());
    } else if (t == "bio_del") {
        Core::Passkey* k = find(m["id"]);
        if (!k) return err("No such device");
        if (auto e = c.lock_try(m["pass"], "the device stays"); !e.empty()) return err(e);
        std::string was = k->name;
        ks.erase(ks.begin() + (k - ks.data()));
        if (c.passkeys_save(b)) c.print(b, LK::INFO, "Face ID device removed: " + was);
        send(bio_list_json());
    }
}

std::string Web::split_json() {
    return "{\"t\":\"split\",\"buf\":" + std::to_string(c.split_buf ? c.split_buf->id : -1) + ",\"first\":" + (c.split_first ? "true" : "false") +
           ",\"mode\":" + std::to_string(c.split_mode) + ",\"pm\":" + std::to_string(c.split_pm) + "}";
}

bool Web::attached() const {
    for (auto& cl : clients)
        if (cl->ws && !cl->conn.closing) return true;
    return false;
}

void Web::radio_data(const char* d, size_t n) {
    time_t now = time(nullptr);
    for (auto& cl : clients) {
        if (!cl->radio || cl->conn.closing) continue;
        if (!d) { cl->conn.closing = true; continue; }  // the stream ended
        if (cl->conn.out.size() > (1 << 19)) { cl->conn.closing = true; continue; }  // a browser that can't keep up: live audio isn't kept for it
        cl->conn.out.append(d, n), cl->since = now;
    }
}

std::string Web::radio_json() {
    return std::string("{\"t\":\"radio\",\"state\":\"") + (c.radio.st == Core::Radio::PLAYING ? "playing" : c.radio.st == Core::Radio::RESOLVING ? "resolving" : "off") +
           "\",\"name\":" + json_str(c.radio.name) + ",\"host\":" + (c.radio.host ? "true" : "false") + ",\"muted\":" + (c.radio.muted ? "true" : "false") + ",\"volume\":" + std::to_string(c.radio.volume) + ",\"direct\":" + json_str(c.radio.direct ? c.radio.url : "") + "}";
}

std::string Web::pwin_json() {
    auto arr = [](const std::vector<std::string>& v) {
        std::string o = "[";
        for (auto& x : v) o += (o.size() > 1 ? "," : "") + json_str(x);
        return o + "]";
    };
    const Core::PWin& w = c.pwin;
    return std::string("{\"t\":\"pwin\",\"open\":") + (w.open ? "true" : "false") + ",\"title\":" + json_str(w.title) + ",\"display\":" + arr(w.display) +
           ",\"items\":" + arr(w.items) + ",\"buttons\":" + arr(w.buttons) + ",\"icons\":" + arr(w.icons) + ",\"sel\":" + std::to_string(w.sel) + ",\"mark\":" + std::to_string(w.mark) + ",\"star\":" + std::to_string(w.star) + ",\"reels\":" + std::to_string(w.reels) + ",\"sky\":" + std::to_string(w.sky) + ",\"slider\":" + std::to_string(w.slider) + ",\"smax\":" + std::to_string(w.slider_max) + ",\"sstep\":" + std::to_string(w.slider_step) + ",\"sicon\":" + json_str(w.slider_icon) + ",\"tabs\":" + arr(w.tabs) + ",\"tab\":" + std::to_string(w.tab) + ",\"subs\":" + arr(w.subs) + ",\"links\":" + arr(w.links) + ",\"search\":" + json_str(w.search) + ",\"query\":" + json_str(w.query) + ",\"list\":" + json_str(w.list) + "}";
}

void Web::broadcast(const std::string& json) {
    std::string f = ws_frame(json);
    for (auto& cl : clients) {
        if (!cl->ws || cl->conn.closing) continue;
        if (cl->conn.out.size() > MAX_OUT) { cl->conn.closing = true, c.run_log("Webchat: " + cl->who + " dropped: too slow, 8 MB waiting"); continue; }
        cl->conn.out += f;
    }
}

std::string Web::cmds_json() {  // [name, usage, summary, aliases]
    std::string cm = "{\"t\":\"cmds\",\"list\":[";
    for (auto& k : commands()) cm += std::string(cm.back() == '[' ? "" : ",") + "[" + json_str(k.name) + "," + json_str(k.usage) + "," + json_str(k.summary) + "," + json_str(k.aliases) + "]";
    for (auto& [k, u, pl] : c.plugin_commands()) cm += ",[" + json_str(k) + "," + json_str(u) + "," + json_str("plugin: " + pl) + ",\"\"]";
    if (c.cfg.count("aliases"))
        for (auto& [k, v] : c.cfg.at("aliases"))
            if (!v.empty() && !find_command(k)) cm += ",[" + json_str(k) + ",\"\"," + json_str("alias: " + perform_show(v)) + ",\"\"]";
    return cm + "]}";
}

std::string Web::keys_json() {
    std::string o = "{\"t\":\"keys\",\"map\":{", off;  // off: the actions whose own keys replace the page's defaults
    auto ks = c.cfg.find("keys");
    if (ks != c.cfg.end())
        for (auto& [act, specs] : ks->second) {
            auto l = split(specs, ' ');
            if (!l.empty() && std::find(l.begin(), l.end(), "default") == l.end()) off += (off.empty() ? "" : ",") + json_str(act);
            for (auto& sp : l)
                if (sp != "default") o += std::string(o.back() == '{' ? "" : ",") + json_str(sp) + ":" + json_str(act);
        }
    return o + "},\"off\":[" + off + "]}";
}

std::string Web::stat_json() {
    std::string o = "{\"t\":\"stat\",\"srv\":{";
    for (auto& s : c.servers) {
        char lag[16];
        snprintf(lag, sizeof lag, "%.1f", s->state == SS::CONNECTED ? s->lag : 0.0);
        o += std::string(o.back() == '{' ? "" : ",") + json_str(s->label()) + ":[" + json_str(s->umodes) + "," + lag + "," +
             (s->away && s->state == SS::CONNECTED ? "1" : "0") + "]";  // away: the status bar's [away: ...]
    }
    bool lag = (" " + c.opt(nullptr, "status_info", "up") + " ").find(" lag ") != std::string::npos;  // show it under 1s too
    return o + "},\"lag\":" + (lag ? "1" : "0") + ",\"info\":" + status_info_json(c) + "}";
}

void Web::flush_buf(Buffer* b) {
    pending.erase(b->id);
    broadcast(buf_json(b));
    if (known.insert(b->id).second) broadcast(lines_json(b));  // new tab: send its history
}

// Buffer updates (nicklists!) are coalesced to one per buffer per loop pass,
// so a netsplit is one message per channel instead of one per quit.
// a screensaver frame, at the plugin's rate: runs of changed cells per row, [y, x, "text", color (-1: blank)], and
// a cell between cells alone as [y, x, "c", color, ox, oy] (eighths of a cell)
void Web::screen_poll() {
    if (c.screen_by.empty() || ss_w <= 0 || ss_h <= 0) return;
    long long now = now_ms();
    if (now - ss_at < 1000 / c.screen_fps) return;
    ss_at = now;
    std::vector<Core::SCell> g;
    if (!c.screen_frame(ss_w, ss_h, "web", g)) return;
    if (c.tint.web && c.tint.on())  // isekur.tint (twilight): a bright saver would undo it
        for (auto& sc : g) if (sc.ch) sc.fg = tint_color(sc.fg, c.tint);
    bool full = ss_last.size() != g.size();
    std::string o = "{\"t\":\"ssf\",\"w\":" + std::to_string(ss_w) + ",\"h\":" + std::to_string(ss_h) + ",\"full\":" + (full ? "true" : "false") + ",\"c\":[";
    bool first = true;
    auto changed = [&](size_t i) { return full || g[i] != ss_last[i]; };
    for (int y = 0; y < ss_h; y++)
        for (int x = 0; x < ss_w;) {
            size_t i = (size_t)y * ss_w + x;
            if (!changed(i) || (full && !g[i].ch)) { x++; continue; }  // a full frame starts blank
            const auto& a = g[i];
            int fg = a.ch ? a.fg : -1, x0 = x;
            std::string run;
            for (; x < ss_w; x++) {
                size_t j = (size_t)y * ss_w + x;
                if (!changed(j) || (g[j].ch ? g[j].fg : -1) != fg || g[j].ox != a.ox || g[j].oy != a.oy || (x > x0 && (a.ox || a.oy))) break;
                utf8_put(run, g[j].ch ? g[j].ch : ' ');
            }
            o += std::string(first ? "" : ",") + "[" + std::to_string(y) + "," + std::to_string(x0) + "," + json_str(run) + "," + std::to_string(fg) +
                 (a.ox || a.oy ? "," + std::to_string(a.ox) + "," + std::to_string(a.oy) : "") + "]";
            first = false;
        }
    ss_last.swap(g);
    if (full || !first) broadcast(o + "]}");
}

void Web::flush() {
    if (!lfds.empty() && !clients.empty()) screen_poll();  // locked too: a frame has nothing of the session
    if (lfds.empty() || clients.empty() || c.locked) { pending.clear(); return; }
    for (auto& b : c.bufs)
        if (pending.count(b->id)) flush_buf(b.get());
    pending.clear();
    std::string o = order_json();
    if (o != last_order) broadcast(o), last_order = o;
    std::string k = keys_json();
    if (k != last_keys) broadcast(k), last_keys = k;
    if (std::string cm = cmds_json(); cm != last_cmds) broadcast(cm), last_cmds = cm;  // an /alias made, changed or removed
    time_t t = time(nullptr);
    if (t != last_stat_at) {  // the clock, lag, cpu...: at most once a second
        last_stat_at = t;
        std::string st = stat_json();
        if (st != last_stat) broadcast(st), last_stat = st;
    }
    // transfers: a new one or a new state at once, the bytes once a second
    std::string sig, dj = dcc_json(&sig);
    time_t now = time(nullptr);
    if (dj != last_dcc && (sig != last_dcc_sig || now != last_dcc_at)) broadcast(dj), last_dcc = dj, last_dcc_sig = sig, last_dcc_at = now;
}

void Web::on_event(Ev e, Buffer* b, const Line* l) {
    if (e == Ev::LOCK && c.locked) phone_seen.clear();  // before the return: it may lock with no browser attached
    if (lfds.empty() || clients.empty()) return;
    if (e == Ev::SCREEN) {
        broadcast(std::string("{\"t\":\"ss\",\"on\":") + (c.screen_by.empty() ? "false" : "true") + "}");
        ss_last.clear();
        return;
    }
    if (e == Ev::LOCK) {
        broadcast(lock_json());
        if (!c.locked)  // unlocked: every page gets the session again, under its unlock animation
            for (auto& cl : clients)
                if (cl->ws && !cl->conn.closing) snapshot(*cl);
        return;
    }
    if (e == Ev::RADIO) { broadcast(radio_json()); return; }
    if (e == Ev::CHOICE) { if (!c.locked || c.choices.empty()) broadcast(choice_json()); return; }  // an answer must close it on a locked browser too
    if (e == Ev::COPY) { if (!c.locked) broadcast("{\"t\":\"copy\",\"text\":" + json_str(l->text) + "}"); return; }  // the state only: a Stop must reach a locked browser too
    if (c.locked) return;  // nothing of the session while locked
    switch (e) {
    case Ev::LINE: {
        bool fresh = !known.count(b->id);  // its history (incl. this line) goes out now
        if (fresh || pending.count(b->id)) flush_buf(b);
        if (!fresh) broadcast("{\"t\":\"line\",\"buf\":" + std::to_string(b->id) + ",\"u\":" +
                             std::to_string(b->unread) + ",\"line\":" + line_json(*l, ts_fmt(c)) + "}");
        else if (l->hilight)  // someone's first private message, which opened its tab: history to the page, so it wouldn't notify
            broadcast("{\"t\":\"alert\",\"buf\":" + std::to_string(b->id) + ",\"line\":" + line_json(*l, ts_fmt(c)) + "}");
        break;
    }
    case Ev::BUFFER: pending.insert(b->id); break;
    case Ev::CLOSE: {
        pending.erase(b->id), known.erase(b->id), sent_nicks.erase(b->id);
        broadcast("{\"t\":\"close\",\"buf\":" + std::to_string(b->id) + "}");
        std::string o = "{\"t\":\"order\",\"ids\":[";
        bool first = true;
        for (auto& x : c.bufs)
            if (x.get() != b) o += (first ? "" : ",") + std::to_string(x->id), first = false;
        broadcast(last_order = o + "]}");
        break;
    }
    case Ev::SENT: {  // to the other browsers: the one it was typed in has it
        std::string j = ws_frame("{\"t\":\"sent\",\"buf\":" + std::to_string(b->id) + ",\"x\":" + json_str(l->text) + "}");
        for (auto& cl : clients)
            if (cl->ws && !cl->conn.closing && cl.get() != typist && l->text.size() <= 4096) cl->conn.out += j;
        break;
    }
    case Ev::TINT: broadcast(theme_json()), broadcast(stat_json()); break;  // the theme and the status bar's items again in the tint's colors; the page keeps its lines
    case Ev::THEME:  // also /set timestamp or scrollback: every tab's lines again, in the new format
        broadcast(theme_json());
        for (auto& x : c.bufs) known.erase(x->id), pending.insert(x->id);
        break;
    case Ev::CLEAR: known.erase(b->id), sent_nicks.erase(b->id), pending.insert(b->id); break;  // its lines go out again, from scratch
    case Ev::FOCUS: flush_buf(b), broadcast("{\"t\":\"active\",\"buf\":" + std::to_string(b->id) + "}"); break;
    case Ev::FLASH: broadcast("{\"t\":\"flash\",\"x\":" + json_str(l->text) + "}"); break;
    case Ev::BELL: broadcast(l ? "{\"t\":\"bell\",\"soft\":1}" : "{\"t\":\"bell\"}"); break;
    case Ev::SPLIT: if (c.split_buf) flush_buf(c.split_buf); broadcast(split_json()); break;
    case Ev::LOCK: case Ev::SCREEN: case Ev::COPY: case Ev::CHOICE: break;  // above
    case Ev::RADIO: break;  // above
    case Ev::PWIN: broadcast(pwin_json()); break;
    case Ev::THEMES:
        if (!l) broadcast(themecat_json());
        else broadcast("{\"t\":\"themesay\",\"err\":" + std::string(l->kind == LK::ERROR ? "true" : "false") + ",\"title\":" + json_str(l->nick) + ",\"x\":" + json_str(l->text) + "}");
        break;
    case Ev::UPDATE: broadcast(update_json()); break;
    case Ev::BANS: broadcast(bans_json(c, b)); break;
    case Ev::EMBED:  // a plugin's preview under a line already sent: the line's whole list again
        if (known.count(b->id)) broadcast("{\"t\":\"embed\",\"buf\":" + std::to_string(b->id) + ",\"id\":" + std::to_string(l->id) +
                                          ",\"em\":[" + l->embeds + "]}");
        break;
    case Ev::SPEAK:  // a plugin's text (nick: its language): the browser says it
        broadcast("{\"t\":\"speak\",\"lang\":" + json_str(l->nick) + ",\"text\":" + json_str(l->text) + "}");
        break;
    case Ev::POPUP:
        broadcast("{\"t\":\"popup\",\"buf\":" + std::to_string(b ? b->id : 0) + ",\"secs\":" + std::to_string((long long)l->ts) +
                  ",\"title\":" + json_str(l->nick) + ",\"x\":" + json_str(l->text) + "}");
        break;
    case Ev::NOTE:
        broadcast("{\"t\":\"note\",\"buf\":" + std::to_string(b->id) + ",\"err\":" + (l->kind == LK::ERROR ? "true" : "false") +
                  ",\"title\":" + json_str(l->nick) + ",\"x\":" + json_str(l->text) + "}");
        break;
    }
}
