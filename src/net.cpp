#include "net.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <strings.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <csignal>
#include <sys/wait.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

std::string ssl_errstr() {
    unsigned long e = ERR_get_error();
    if (!e) return errno ? strerror(errno) : "connection closed";
    char buf[256];
    ERR_error_string_n(e, buf, sizeof buf);
    ERR_clear_error();
    return buf;
}

bool load_server_cert(SSL_CTX* ctx, std::string crt, std::string key, const std::string& what, std::string& err) {
    if (key.empty()) key = crt;  // one file with both
    for (std::string* f : {&crt, &key}) {
        if ((*f)[0] == '~' && f->size() > 1 && (*f)[1] == '/')
            if (const char* h = getenv("HOME")) *f = h + f->substr(1);
        if (access(f->c_str(), R_OK)) { err = what + " TLS: " + *f + ": " + strerror(errno); return false; }
    }
    if (SSL_CTX_use_certificate_chain_file(ctx, crt.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
        err = what + " TLS: " + crt + (key == crt ? "" : " and " + key) + ": " + ssl_errstr();
        return false;
    }
    return true;
}

static void nonblock(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

bool Conn::connect(const std::string& h, int port, int t, const std::string& c,
                   const std::string& k) {
    close();
    host = h, tls = t, cert = c, key = k, err.clear(), out.clear();
    addrs.clear(), from.clear(), vfail.clear(), vbind_failed = false, ai = 0;
    thost = h, tport = port, pin.clear(), pstep = 0;
    if (px.kind == Proxy::BAD) { err = px.host; return false; }
    if (px.kind == Proxy::SSH) return spawn_ssh();
    if (px.kind) port = px.port;  // resolve and connect to the proxy, it reaches h for us
    const std::string& rh = px.kind ? px.host : h;
    int p[2];
    if (pipe(p)) { err = strerror(errno); return false; }
    nonblock(p[0]);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    auto r = std::make_shared<Resolve>();
    std::string port_s = std::to_string(port);
    // Detached: if we give up first (close()), the thread just finishes into
    // its own copy of `r` and a pipe nobody reads.
    std::thread([r, h = rh, port_s, vh = vhost, fam = family, wfd = p[1]] {
        addrinfo hints{}, *ai = nullptr;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_family = fam;  // AF_UNSPEC unless /server -4 or -6
        // unmapped: no ::ffff:a.b.c.d (macOS answers an AF_INET6 lookup of a v4-only name with those): it is IPv4 to the network
        // takes the list by reference and nulls it: a failed getaddrinfo leaves its result untouched on glibc, so the
        // second lookup's copy() would free the vhost's list again
        auto copy = [](addrinfo*& from, std::vector<sockaddr_storage>& to, bool& v4, bool& v6, bool unmapped = false) {
            for (addrinfo* a = from; a; a = a->ai_next) {
                if (unmapped && a->ai_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&((sockaddr_in6*)a->ai_addr)->sin6_addr)) continue;
                sockaddr_storage ss{};
                memcpy(&ss, a->ai_addr, a->ai_addrlen);
                to.push_back(ss);
                v4 |= a->ai_family == AF_INET, v6 |= a->ai_family == AF_INET6;
            }
            if (from) freeaddrinfo(from), from = nullptr;
        };
        bool v4 = false, v6 = false, sv4 = false, sv6 = false;
        int e = 0;
        bool by_vhost = false;
        if (!vh.empty()) {  // the vhost first: its family says which of the server's addresses can be used at all
            if ((e = getaddrinfo(vh.c_str(), nullptr, &hints, &ai))) r->err = "vhost " + vh + ": " + gai_strerror(e);
            copy(ai, r->local, v4, v6);
            hints.ai_flags = 0;
            // an IPv6 vhost asks for the server's IPv6 addresses (and v4 for v4), so a resolver that leaves
            // AAAA out when it sees no IPv6 route, or lists v4 first, can't give a family the vhost can't use
            if (!e && v4 != v6) hints.ai_family = v6 ? AF_INET6 : AF_INET, by_vhost = true;
        }
        if (!e) {
            e = getaddrinfo(h.c_str(), port_s.c_str(), &hints, &ai);
            copy(ai, r->addrs, sv4, sv6, hints.ai_family == AF_INET6);
            if (e || r->addrs.empty()) {
                std::string why = e ? std::string(" (") + gai_strerror(e) + ")" : "";
                r->err = by_vhost ? "vhost " + vh + " is " + (v6 ? "IPv6" : "IPv4") + " only, but " + h + " has no " + (v6 ? "IPv6" : "IPv4") + " address" + why
                         : hints.ai_family == AF_UNSPEC ? gai_strerror(e)
                                                        : h + " has no " + (hints.ai_family == AF_INET6 ? "IPv6" : "IPv4") + " address" + why;
            }
        }
        r->done.store(true, std::memory_order_release);
        char one = 1;
        if (write(wfd, &one, 1) < 0) {}  // reader may be gone; SIGPIPE is ignored
        ::close(wfd);
    }).detach();
    res = r;
    fd = p[0];
    st = RESOLVING;
    return true;
}

static std::string ip_str(const sockaddr_storage& ss) {
    char h[NI_MAXHOST] = "";
    getnameinfo((const sockaddr*)&ss, ss.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in), h, sizeof h, nullptr, 0, NI_NUMERICHOST);
    return h;
}

// the vhost as bind() wants it, built fresh like irssi does: the family and the address, nothing a resolver filled in
static socklen_t bind_sockaddr(const sockaddr_storage& l, sockaddr_storage& b) {
    memset(&b, 0, sizeof b);
    b.ss_family = l.ss_family;
    if (l.ss_family == AF_INET6) {
        auto* d = (sockaddr_in6*)&b;
        d->sin6_addr = ((const sockaddr_in6*)&l)->sin6_addr;
        d->sin6_scope_id = ((const sockaddr_in6*)&l)->sin6_scope_id;  // fe80:: needs it, a global address has 0
        return sizeof(sockaddr_in6);
    }
    ((sockaddr_in*)&b)->sin_addr = ((const sockaddr_in*)&l)->sin_addr;
    return sizeof(sockaddr_in);
}

bool Conn::next_addr() {
    while (ai < addrs.size()) {
        sockaddr_storage& ss = addrs[ai++];
        socklen_t len = ss.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
        if (fd >= 0) ::close(fd);
        fd = socket(ss.ss_family, SOCK_STREAM, 0);
        if (fd < 0) { err = strerror(errno); continue; }
        nonblock(fd);
        if (!vhost.empty()) {  // from this address of the vhost (same family as the server's: pump() paired them up)
            const sockaddr_storage& l = from[ai - 1];
            sockaddr_storage b;
            int one = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);  // as irssi sets it before its bind
            if (::bind(fd, (const sockaddr*)&b, bind_sockaddr(l, b))) {
                vbind_failed = true;
                vhost_failed(ip_str(l) + " (" + strerror(errno) + ")");
                continue;
            }
        }
        if (::connect(fd, (sockaddr*)&ss, len) == 0 || errno == EINPROGRESS) {
            st = CONNECTING;
            return true;
        }
        err = strerror(errno);
        if (!vhost.empty()) vhost_failed(ip_str(from[ai - 1]) + " to " + ip_str(ss) + " (" + err + ")");
    }
    if (fd >= 0) ::close(fd), fd = -1;
    st = NONE;
    if (!vhost.empty() && !vfail.empty()) {  // every try is in it, not just the last
        err = "vhost " + vhost + ": ";
        for (size_t i = 0; i < vfail.size(); i++) err += (i ? ", " : "") + vfail[i];
        if (vbind_failed) err += ": it has to be an address of this machine";
    }
    return false;
}

void Conn::vhost_failed(const std::string& why) {
    if (std::find(vfail.begin(), vfail.end(), why) == vfail.end()) vfail.push_back(why);
}

static SSL_CTX* new_client_ctx() {
    SSL_CTX* c = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
    SSL_CTX_set_mode(c, SSL_MODE_RELEASE_BUFFERS);  // an idle connection gives back its ~34K of record buffers
    SSL_CTX_set_default_verify_paths(c);
#ifdef __APPLE__
    // release builds link OpenSSL statically: its own cert dir may not exist, macOS ships this bundle
    SSL_CTX_load_verify_locations(c, "/etc/ssl/cert.pem", nullptr);
#endif
    return c;
}

// the name (or the IP address) the server's certificate must carry. Not SSL_set1_host: OpenSSL 4 deprecates it, and what it has instead isn't
// in OpenSSL 3 or LibreSSL. OpenSSL 4 refuses a name it finds malformed ("irc.example.org."): with no name set, any valid certificate passes
bool tls_name(SSL* ssl, const std::string& host) {
    in6_addr ip;
    X509_VERIFY_PARAM* p = SSL_get0_param(ssl);
    if (inet_pton(AF_INET, host.c_str(), &ip) == 1 || inet_pton(AF_INET6, host.c_str(), &ip) == 1) return X509_VERIFY_PARAM_set1_ip_asc(p, host.c_str()) == 1;
    return !host.empty() && X509_VERIFY_PARAM_set1_host(p, host.c_str(), host.size()) == 1;
}
static std::string bad_name(const std::string& host) { return "can't check the TLS certificate: \"" + host + "\" isn't a valid host name"; }

// not loopback, private, CGNAT, link-local, multicast or unspecified: somewhere on the internet
bool public_addr(const sockaddr* sa) {
    if (sa->sa_family == AF_INET) {
        uint32_t a = ntohl(((const sockaddr_in*)sa)->sin_addr.s_addr);
        return !((a >> 24) == 0 || (a >> 24) == 10 || (a >> 24) == 127 || (a >> 16) == 0xa9fe || (a >> 20) == 0xac1 ||
                 (a >> 16) == 0xc0a8 || (a >> 22) == (100u << 2 | 1) || a >= 0xe0000000u);
    }
    if (sa->sa_family != AF_INET6) return false;
    const unsigned char* b = ((const sockaddr_in6*)sa)->sin6_addr.s6_addr;
    static const unsigned char mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (!memcmp(b, mapped, 12)) {  // ::ffff:a.b.c.d: the IPv4 one's rules
        sockaddr_in v4{};
        v4.sin_family = AF_INET, memcpy(&v4.sin_addr, b + 12, 4);
        return public_addr((sockaddr*)&v4);
    }
    bool zero = true;
    for (int i = 0; i < 15; i++) zero &= !b[i];
    return !(zero || (b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) || b[0] == 0xff);  // ::, ::1, fc00::/7, fe80::/10, ff00::/8
}

std::string b64(const std::string& s);  // config.cpp

// https://host[:port]/path (or http://, tls false) -> host, port, path; false: not that. ps / ts: the plain and TLS schemes (ws:// wss://)
static bool split_https(const std::string& url, std::string& host, std::string& port, std::string& path, bool* tls = nullptr,
                        const char* ps = "http://", const char* ts = "https://") {
    size_t pl = strlen(ps), tl = strlen(ts);
    bool plain = url.size() > pl + 1 && !strncasecmp(url.c_str(), ps, pl);
    if (plain ? !tls : url.size() < tl + 1 || strncasecmp(url.c_str(), ts, tl)) return false;
    if (tls) *tls = !plain;
    size_t at = plain ? pl : tl, e = url.find_first_of("/?#", at);
    std::string hp = url.substr(at, e == std::string::npos ? std::string::npos : e - at);
    path = e == std::string::npos ? "/" : url.substr(e);
    path = path.substr(0, path.find('#'));
    if (path.empty() || path[0] != '/') path = "/" + path;
    if (hp.find('@') != std::string::npos) return false;  // user:pass@: not for links people post
    port = plain ? "80" : "443";
    if (!hp.empty() && hp[0] == '[') {  // [::1]:443
        size_t c = hp.find(']');
        if (c == std::string::npos) return false;
        host = hp.substr(1, c - 1);
        if (c + 1 < hp.size()) { if (hp[c + 1] != ':') return false; port = hp.substr(c + 2); }
    } else {
        size_t c = hp.rfind(':');
        host = hp.substr(0, c);
        if (c != std::string::npos) port = hp.substr(c + 1);
    }
    if (port.empty() || port.find_first_not_of("0123456789") != std::string::npos) return false;
    for (char ch : path) if ((unsigned char)ch <= ' ') return false;  // no request smuggling through the path
    return !host.empty() && host.find_first_of(" \r\n/\\") == std::string::npos;
}

bool ws_url(const std::string& url, std::string& host, int& port, std::string& path, bool& tls) {
    std::string p;
    if (!split_https(url, host, p, path, &tls, "ws://", "wss://")) return false;
    port = atoi(p.c_str());
    return port > 0 && port < 65536;
}

// ---- WebSocket framing -----------------------------------------------------
std::string ws_frame(const std::string& p, int op, bool mask) {
    std::string f(1, (char)(0x80 | op));
    size_t n = p.size();
    int m = mask ? 0x80 : 0;
    if (n < 126) f += (char)(m | n);
    else if (n < 65536) f += (char)(m | 126), f += (char)(n >> 8), f += (char)(n & 255);
    else {
        f += (char)(m | 127);
        for (int k = 7; k >= 0; k--) f += (char)((uint64_t)n >> (k * 8) & 255);
    }
    if (!mask) return f + p;
    unsigned char key[4];
    RAND_bytes(key, sizeof key);
    f.append((char*)key, 4);
    for (size_t k = 0; k < n; k++) f += (char)(p[k] ^ key[k % 4]);
    return f;
}

long ws_parse(const std::string& b, int& op, std::string& payload, bool* fin, bool from_client) {
    if (b.size() < 2) return 0;
    unsigned char b0 = (unsigned char)b[0], b1 = (unsigned char)b[1];
    if (!!(b1 & 0x80) != from_client) return -1;     // clients must mask, servers must not
    if (!(b0 & 0x80) && (!fin || (b0 & 0x08))) return -1;  // control frames are never split
    if (fin) *fin = b0 & 0x80;
    op = b0 & 0x0f;
    uint64_t len = b1 & 0x7f;
    // no extension is ever agreed (RSV bits), no reserved opcodes, control frames carry 125 bytes at most
    if ((b0 & 0x70) || (op > 2 && op < 8) || op > 10 || (op >= 8 && len > 125)) return -1;
    size_t pos = 2;
    if (len == 126) {
        if (b.size() < 4) return 0;
        len = (uint64_t)(unsigned char)b[2] << 8 | (unsigned char)b[3];
        pos = 4;
    } else if (len == 127) {
        if (b.size() < 10) return 0;
        len = 0;
        for (int k = 0; k < 8; k++) len = len << 8 | (unsigned char)b[2 + k];
        pos = 10;
    }
    if (len > (1 << 20)) return -1;
    size_t ml = from_client ? 4 : 0;
    if (b.size() < pos + ml + len) return 0;
    payload.assign(b, pos + ml, (size_t)len);
    if (from_client) {
        const char* mask = &b[pos];
        for (size_t k = 0; k < payload.size(); k++) payload[k] ^= mask[k % 4];
    }
    return (long)(pos + ml + len);
}

std::string https_fetch_err(const std::string& url) {
    std::string h, p, path;
    bool tls;
    return split_https(url, h, p, path, &tls) ? "" : "not an http(s):// URL: " + url.substr(0, 200);
}

// one GET: false with err on a failure; true with the status line's code, headers and up to cap bytes of body
static std::string header(const std::string& hdrs, const char* name);
// up: a multipart/form-data POST of a file instead (https_upload): streamed from the disk, so a video never sits in memory
static bool fetch_once(const std::string& url, size_t cap, int& status, std::string& hdrs, std::string& body, std::string& err,
                       const std::string& post = "", bool guard = true, Upload* up = nullptr,
                       const std::vector<std::pair<std::string, std::string>>* extra = nullptr) {
    static SSL_CTX* ctx = new_client_ctx();
    std::string host, port, path;
    bool tls = true;
    if (!split_https(url, host, port, path, &tls)) { err = https_fetch_err(url); return false; }
    addrinfo hints{}, *ai = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (int e = getaddrinfo(host.c_str(), port.c_str(), &hints, &ai)) { err = host + ": " + gai_strerror(e); return false; }
    int fd = -1;
    for (addrinfo* a = ai; a && guard; a = a->ai_next)  // every address must be public: a name that's half LAN is refused
        if (!public_addr(a->ai_addr)) { freeaddrinfo(ai); err = host + " is on a private network: not fetched"; return false; }
    for (addrinfo* a = ai; a && fd < 0; a = a->ai_next) {  // connect to the address checked, not a second lookup
        fd = socket(a->ai_family, SOCK_STREAM, 0);
        if (fd < 0) continue;
        nonblock(fd);
        pollfd pf{fd, POLLOUT, 0};
        int so = 0;
        socklen_t sl = sizeof so;
        if ((::connect(fd, a->ai_addr, a->ai_addrlen) == 0 || errno == EINPROGRESS) && poll(&pf, 1, 10000) == 1 &&
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl) == 0 && so == 0) break;
        ::close(fd), fd = -1;
    }
    freeaddrinfo(ai);
    if (fd < 0) { err = "can't connect to " + host; return false; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    timeval tv{15, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv), setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    SSL* ssl = tls ? SSL_new(ctx) : nullptr;  // plain http: the same request, read straight off the socket
    if (ssl) {
        SSL_set_fd(ssl, fd);
        in6_addr ip;
        bool literal = inet_pton(AF_INET, host.c_str(), &ip) == 1 || inet_pton(AF_INET6, host.c_str(), &ip) == 1;
        if (!literal) SSL_set_tlsext_host_name(ssl, host.c_str());
        if (!tls_name(ssl, host)) { err = bad_name(host); SSL_free(ssl); ::close(fd); return false; }
        SSL_set_verify(ssl, SSL_VERIFY_PEER, nullptr);
    }
    // the file part of an upload: what comes before the file's bytes, after them, and the file's size
    std::string pre, tail, bnd;
    unsigned long long fsize = 0;
    struct Closer { FILE* f = nullptr; ~Closer() { if (f) fclose(f); } } uf;
    if (up) {
        uf.f = fopen(up->path.c_str(), "rb");
        struct stat st;
        if (!uf.f || fstat(fileno(uf.f), &st) || !S_ISREG(st.st_mode)) { err = "can't read the file"; if (ssl) SSL_free(ssl); ::close(fd); return false; }
        fsize = (unsigned long long)st.st_size;
        unsigned char r[12];
        RAND_bytes(r, sizeof r);
        char hx[3];
        bnd = "----iSekur";
        for (unsigned char ch : r) snprintf(hx, sizeof hx, "%02x", ch), bnd += hx;
        auto clean = [](std::string v) { for (char& ch : v) if ((unsigned char)ch < 0x20 || ch == '"' || ch == '\\' || ch == 0x7f) ch = '_'; return v; };  // a name in a header: no quote, no line break
        for (auto& [k, v] : up->fields) pre += "--" + bnd + "\r\nContent-Disposition: form-data; name=\"" + clean(k) + "\"\r\n\r\n" + v + "\r\n";
        pre += "--" + bnd + "\r\nContent-Disposition: form-data; name=\"" + clean(up->field) + "\"; filename=\"" + clean(up->filename) +
               "\"\r\nContent-Type: " + clean(up->ctype) + "\r\n\r\n";
        tail = "\r\n--" + bnd + "--\r\n";
    }
    const auto* xh = up ? &up->headers : extra;  // the plugin's headers (an upload's, or isekur.http's)
    auto hdr_is = [&](const char* name) {  // does the plugin give this one? then ours isn't sent
        if (xh) for (auto& kv : *xh) if (!strcasecmp(kv.first.c_str(), name)) return true;
        return false;
    };
    std::string got, req = (up || !post.empty() ? "POST " : "GET ") + path + " HTTP/1.0\r\nHost: " + host + (port == (tls ? "443" : "80") ? "" : ":" + port) +
                             (hdr_is("user-agent") ? "" : std::string("\r\nUser-Agent: ") + (up ? "iSekur" : "Mozilla/5.0 (compatible; iSekur link preview)")) +
                             (hdr_is("accept") ? "" : std::string("\r\nAccept: ") + (up ? "*/*" : "text/html,*/*;q=0.8")) + "\r\n" +
                             (up ? "Content-Type: multipart/form-data; boundary=" + bnd + "\r\nContent-Length: " + std::to_string(pre.size() + fsize + tail.size()) + "\r\n"
                              : post.empty() ? "" : "Content-Type: text/plain; charset=utf-8\r\nContent-Length: " + std::to_string(post.size()) + "\r\n");
    if (xh)
        for (auto& [k, v] : *xh) {  // the plugin's (Authorization...): one line each, and not the ones that frame the request
            std::string lk = k;
            for (char& ch : lk) ch = (char)tolower((unsigned char)ch);
            if (k.find_first_of("\r\n:") == std::string::npos && v.find_first_of("\r\n") == std::string::npos && !k.empty() &&
                lk != "host" && lk != "content-length" && lk != "content-type" && lk != "transfer-encoding" && lk != "connection")
                req += k + ": " + v + "\r\n";
        }
    req += "\r\n" + (up ? pre : post);
    auto put = [&](const char* d, size_t n) {
        while (n) {
            int w = ssl ? SSL_write(ssl, d, (int)std::min<size_t>(n, 1 << 20)) : (int)::send(fd, d, n, 0);
            if (w <= 0) return false;
            d += w, n -= (size_t)w;
            if (up) up->sent += (unsigned long long)w;
        }
        return true;
    };
    // the host may answer before it has the whole file (a 413 at the headers, "Invalid uploader"): then the rest isn't sent, the answer is read.
    // Readable isn't enough with TLS 1.3, which sends its session tickets first: only application data, or the host closing, is an answer
    auto answered = [&]() {
        pollfd pf{fd, POLLIN, 0};
        if (!ssl) return poll(&pf, 1, 0) > 0;
        if (poll(&pf, 1, 0) <= 0 && SSL_pending(ssl) <= 0) return false;
        int fl = fcntl(fd, F_GETFL);  // as it was (put_up keeps it non-blocking)
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        char c;
        int r = SSL_peek(ssl, &c, 1), e = r > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl, r);
        fcntl(fd, F_SETFL, fl);
        return r > 0 || (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE);
    };
    // a piece of the file. It never waits for room in a full buffer without listening: a host that answered at the headers and reads no more would
    // hold a blocking send() until it closed the connection, and the reset that comes with the close costs the answer (found on a slow VM, where the
    // buffers filled before the host's thread ran). So the socket is non-blocking for the piece, and a wait for room also watches for the answer
    // (early: the rest isn't sent). false: a failure, or nothing moving for the 15 s a stalled host gets
    auto put_up = [&](const char* d, size_t n, bool& early) {
        int fl = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        bool good = true;
        int stalled = 0;  // 100 ms rounds with no room and no word
        while (n && good && !early) {
            int w = ssl ? SSL_write(ssl, d, (int)std::min<size_t>(n, 1 << 20)) : (int)::send(fd, d, n, 0);
            if (w > 0) { d += w, n -= (size_t)w, up->sent += (unsigned long long)w, stalled = 0; continue; }
            int e = ssl ? SSL_get_error(ssl, w) : (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? SSL_ERROR_WANT_WRITE : SSL_ERROR_SYSCALL);
            if (e != SSL_ERROR_WANT_WRITE && e != SSL_ERROR_WANT_READ) { good = false; break; }
            pollfd pf{fd, POLLIN | POLLOUT, 0};
            int pr = poll(&pf, 1, 100);
            if (pr > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR)) && answered()) { early = true; break; }
            if (pr <= 0 && ++stalled > 150) good = false;
        }
        fcntl(fd, F_SETFL, fl);
        return good;
    };
    bool ok = (!ssl || SSL_connect(ssl) == 1) && put(req.data(), req.size());
    if (ok && up) {
        char fb[65536];
        unsigned long long left = fsize;
        bool early = false;
        while (ok && left && !early) {
            if (answered()) { early = true; break; }
            size_t n = fread(fb, 1, (size_t)std::min<unsigned long long>(sizeof fb, left), uf.f);
            if (!n) { err = "the file changed while it was sent"; if (ssl) SSL_free(ssl); ::close(fd); return false; }
            ok = put_up(fb, n, early), left -= n;
        }
        if (ok && !early) ok = put(tail.data(), tail.size());
        timeval wait{(time_t)up->wait, 0};  // the host may take a while to look at a big file: more than the 15 s a page gets
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    }
    if (!ok && err.empty()) err = ssl ? "TLS with " + host + ": " + ssl_errstr() : "can't send to " + host;
    char buf[16384];
    int n = 0;
    size_t hdr = std::string::npos, cl = 0;  // cl: the answer's Content-Length, when it says (uploads)
    while (ok && (n = ssl ? SSL_read(ssl, buf, sizeof buf) : (int)::recv(fd, buf, sizeof buf, 0)) > 0) {
        got.append(buf, (size_t)n);
        if (hdr == std::string::npos && (hdr = got.find("\r\n\r\n")) != std::string::npos && up) {
            // an answer is short: the headers are in, so a host that keeps the connection open (it is still taking the rest of an
            // early-rejected file, or waits for us to close) gets a few seconds more, not the whole wait; a Content-Length ends it at once
            timeval idle{3, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &idle, sizeof idle);
            cl = (size_t)atol(header(got.substr(0, hdr + 2), "content-length:").c_str());
        }
        if (hdr == std::string::npos ? got.size() > 65536 : got.size() - hdr - 4 >= std::min(cap, cl ? cl : cap)) break;  // enough: the rest isn't read
    }
    bool timed_out = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    if (ssl) SSL_free(ssl);
    ::close(fd);
    if (!ok) return false;
    if (hdr == std::string::npos || got.compare(0, 5, "HTTP/")) {
        err = !up ? "no answer from " + host
            : !got.empty() ? host + " answered with something that isn't HTTP"
            : timed_out ? host + " didn't answer within " + std::to_string(up->wait) + " seconds"
                        : host + " closed the connection without answering";  // what it did with the file: nothing more is known
        return false;
    }
    status = atoi(got.c_str() + got.find(' ') + 1);
    hdrs = got.substr(0, hdr + 2);
    body = got.substr(hdr + 4, cap);
    return true;
}

static std::string header(const std::string& hdrs, const char* name) {  // name lowercase, with its ':'
    size_t at = 0, len = strlen(name);
    while ((at = hdrs.find("\r\n", at)) != std::string::npos) {
        at += 2;
        if (!strncasecmp(hdrs.c_str() + at, name, len)) {
            size_t e = hdrs.find("\r\n", at);
            std::string v = hdrs.substr(at + len, e - at - len);
            v.erase(0, v.find_first_not_of(" \t"));
            return v;
        }
    }
    return "";
}

// where a Location: header points, from the page at url
std::string redirect_url(const std::string& url, const std::string& loc) {
    // a scheme comes before any / ? #: "/login?next=https://x" is a path of this host
    if (size_t sep = loc.find("://"); sep != std::string::npos && loc.find_first_of("/?#") == sep + 1) return loc;
    if (loc.rfind("//", 0) == 0) return url.substr(0, url.find(':') + 1) + loc;
    size_t root = url.find_first_of("/?#", url.find("://") + 3);
    std::string base = url.substr(0, root);
    if (loc[0] == '/') return base + loc;
    std::string dir = root == std::string::npos ? "/" : url.substr(root, url.find_first_of("?#", root) - root);
    return base + dir.substr(0, dir.rfind('/') + 1) + loc;
}

bool https_fetch(std::string& url, size_t cap, int& status, std::string& ctype, std::string& body, std::string& err, const std::string& post,
                 const std::vector<std::pair<std::string, std::string>>* headers) {
    for (int hop = 0; hop < 5; hop++) {
        std::string hdrs;
        if (!fetch_once(url, cap, status, hdrs, body, err, hop ? "" : post, true, nullptr, headers)) return false;  // a redirect after a POST: a GET (303)
        std::string loc = header(hdrs, "location:");
        if (status / 100 != 3 || loc.empty()) {
            ctype = header(hdrs, "content-type:");
            return true;
        }
        loc = redirect_url(url, loc);
        if (!strncasecmp(url.c_str(), "https://", 8) && !strncasecmp(loc.c_str(), "http://", 7)) {  // never down from TLS to plain text
            err = "redirected from https to plain http: not followed";
            return false;
        }
        url = loc;
    }
    err = "too many redirects";
    return false;
}

bool https_upload(Upload& u, int& status, std::string& body, std::string& err) {
    if (u.guard && (u.url.size() < 9 || strncasecmp(u.url.c_str(), "https://", 8))) { err = "uploads go over https:// only"; return false; }  // a file never goes out in plain text (guard off: the tests' own server)
    std::string hdrs;
    if (!fetch_once(u.url, 65536, status, hdrs, body, err, "", u.guard, &u)) return false;
    return true;
}

// iSekur's own fetches (the release check, the plugin catalog): fixed GitHub hosts, so no private-address guard (a split-horizon
// DNS may well answer a LAN address for them), but the same timeouts as any other fetch
std::string https_head(const std::string& host, const std::string& path) {
    int status = 0;
    std::string hdrs, body, err;
    return fetch_once("https://" + host + path, 0, status, hdrs, body, err, "", false) ? hdrs : "";  // cap 0: stops at the headers
}

bool https_get(const std::string& host, const std::string& path, size_t cap, std::string& out) {
    int status = 0;
    std::string hdrs, err;
    out.clear();
    if (!fetch_once("https://" + host + path, cap + 1, status, hdrs, out, err, "", false)) { out = err; return false; }
    if (status != 200) { out = host + ": HTTP " + std::to_string(status); return false; }
    if (out.size() > cap) { out = "too big (over " + std::to_string(cap / 1024) + " KB)"; return false; }
    return true;
}

bool Conn::start_tls() {
    // one context for every server without a client cert: the CA bundle (hundreds of KB) is
    // parsed once, not per server and again on every reconnect
    static SSL_CTX* shared = nullptr;
    SSL_CTX* use = ctx;
    if (!use && cert.empty()) use = shared ? shared : (shared = new_client_ctx());
    if (!use) {
        use = ctx = new_client_ctx();
        if (SSL_CTX_use_certificate_chain_file(ctx, cert.c_str()) != 1 ||
            SSL_CTX_use_PrivateKey_file(ctx, (key.empty() ? cert : key).c_str(), SSL_FILETYPE_PEM) != 1) {
            err = "client cert: " + ssl_errstr();
            return false;
        }
    }
    ssl = SSL_new(use);
    SSL_set_verify(ssl, tls == 1 ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
    SSL_set_fd(ssl, fd);
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_set_tlsext_host_name(ssl, host.c_str());
    if (tls == 1 && !tls_name(ssl, host)) { err = bad_name(host); return false; }
    st = HANDSHAKE;
    return true;
}

// the upgrade request, once the connection is open; `out` waits (the PASS / CAP / NICK / USER) until the 101
bool Conn::ws_begin() {
    unsigned char k[16];
    if (RAND_bytes(k, sizeof k) != 1) { err = "WebSocket: " + ssl_errstr(); return false; }
    ws_key = b64(std::string((char*)k, sizeof k));
    std::string h = thost.find(':') == std::string::npos ? thost : "[" + thost + "]";
    if (tport != (tls ? 443 : 80)) h += ":" + std::to_string(tport);
    // ponytail: no Origin header; a server that checks it (Ergo allowed-origins) refuses us
    const char* proto = ws_proto == 1 ? "text.ircv3.net" : ws_proto == 2 ? "binary.ircv3.net" : "text.ircv3.net, binary.ircv3.net";
    wsout = "GET " + ws + " HTTP/1.1\r\nHost: " + h + "\r\nUser-Agent: iSekur\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: " + ws_key + "\r\nSec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Protocol: " + proto + "\r\n\r\n";
    ws_st = 1;
    return true;
}

// raw bytes in wsin: the server's answer to the upgrade, then frames. Each message's lines go to `in`, with the \n IRC has and
// WebSocket leaves out. false: why in err
bool Conn::ws_pull(std::string& in) {
    if (ws_st == 1) {
        if (wsin.size() >= 5 && strncasecmp(wsin.c_str(), "HTTP/", 5)) {  // an IRC port answers our GET with its own lines and waits for more
            err = "WebSocket: not a WebSocket port (it answered " + wsin.substr(0, std::min(wsin.find_first_of("\r\n"), (size_t)40)) + ")";
            return false;
        }
        size_t e = wsin.find("\r\n\r\n");
        if (e == std::string::npos) {
            if (wsin.size() <= 16384) return true;
            err = "WebSocket: no answer to the upgrade";
            return false;
        }
        std::string head = wsin.substr(0, e + 2), low = head;  // ends at the last header's \r\n
        wsin.erase(0, e + 4);
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        auto hdr = [&](const char* name) {
            size_t i = low.find(std::string("\r\n") + name + ":");
            if (i == std::string::npos) return std::string();
            i += strlen(name) + 3;
            std::string v = head.substr(i, head.find("\r\n", i) - i);
            v.erase(0, v.find_first_not_of(" \t"));
            return v.substr(0, v.find_last_not_of(" \t") + 1);
        };
        if (low.compare(0, 12, "http/1.1 101")) {
            err = "WebSocket: " + head.substr(0, std::min(head.find("\r\n"), (size_t)80));  // "HTTP/1.1 403 Forbidden"
            return false;
        }
        unsigned char sha[20];
        std::string k2 = ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        SHA1((const unsigned char*)k2.data(), k2.size(), sha);
        if (hdr("sec-websocket-accept") != b64(std::string((char*)sha, 20))) {
            err = "WebSocket: the server's answer isn't for our request (a proxy in the way?)";
            return false;
        }
        // forced: that one, even from a server that names no subprotocol. Else none or text.ircv3.net: text
        ws_bin = ws_proto ? ws_proto == 2 : hdr("sec-websocket-protocol") == "binary.ircv3.net";
        ws_st = 2;
    }
    for (;;) {
        int op;
        bool fin;
        std::string p;
        long n = ws_parse(wsin, op, p, &fin, false);
        if (n == 0) return true;
        if (n < 0) { err = "WebSocket: bad frame"; return false; }
        wsin.erase(0, (size_t)n);
        if (op == 8) { err = "WebSocket closed by the server"; return false; }
        if (op == 9) { wsout += ws_frame(p, 10, true); continue; }
        if (op == 10) continue;
        if (op < 8) {  // data: a message may arrive as a frame plus continuations (op 0)
            if ((op == 0) != (wsfrag_op != 0)) { err = "WebSocket: bad fragment"; return false; }
            if (op) wsfrag_op = op;
            if ((wsfrag += p).size() > (1 << 20)) { err = "input flood"; return false; }
            if (!fin) continue;
            wsfrag_op = 0, p.swap(wsfrag), wsfrag.clear();
        }
        if (p.empty()) continue;
        in += p;
        if (p.back() != '\n') in += '\n';
    }
}

// our lines, whole, into wsout: one masked frame each, without the \r\n
void Conn::ws_wrap() {
    size_t at = 0, nl;
    while ((nl = out.find('\n', at)) != std::string::npos) {
        size_t e = nl;
        while (e > at && out[e - 1] == '\r') e--;
        if (e > at) wsout += ws_frame(out.substr(at, e - at), ws_bin ? 2 : 1, true);
        at = nl + 1;
    }
    out.erase(0, at);
}

std::string lock_key(const std::string& ip) {
    in6_addr a;
    if (inet_pton(AF_INET6, ip.substr(0, ip.find('%')).c_str(), &a) != 1) return ip;
    char b[INET6_ADDRSTRLEN] = "";
    if (IN6_IS_ADDR_V4MAPPED(&a)) return inet_ntop(AF_INET, a.s6_addr + 12, b, sizeof b) ? b : ip;  // ::ffff:1.2.3.4
    memset(a.s6_addr + 8, 0, 8);
    return inet_ntop(AF_INET6, &a, b, sizeof b) ? std::string(b) + "/64" : ip;
}

bool Conn::accept_from(int lfd, SSL_CTX* sctx) {
    sockaddr_storage ss;
    socklen_t len = sizeof ss;
    fd = accept(lfd, (sockaddr*)&ss, &len);
    if (fd < 0) return false;
    nonblock(fd);
    char hbuf[NI_MAXHOST] = "";
    getnameinfo((sockaddr*)&ss, len, hbuf, sizeof hbuf, nullptr, 0, NI_NUMERICHOST);
    host = hbuf;
    server_side = true;
    if (sctx) {
        ssl = SSL_new(sctx);
        SSL_set_fd(ssl, fd);
        SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        st = HANDSHAKE;
    } else {
        st = OPEN;
    }
    return true;
}

short Conn::events() const {
    switch (st) {
    case RESOLVING: return POLLIN;
    case CONNECTING: return POLLOUT;
    case PROXY: return POLLIN;
    case HANDSHAKE: return want_write ? POLLOUT : POLLIN;
    case OPEN: {
        // a WebSocket: `out` is only ours to send once the upgrade is through, and then only whole lines (else POLLOUT spins)
        bool more = ws.empty() ? !out.empty() : !wsout.empty() || (ws_st == 2 && out.find('\n') != std::string::npos);
        return POLLIN | ((more && !write_wants_read) || want_write || read_wants_write ? POLLOUT : 0);
    }
    default: return 0;
    }
}

bool Conn::pump(short rev, std::string& in) {
    if (st == RESOLVING) {
        if (!res->done.load(std::memory_order_acquire)) return true;
        ::close(fd), fd = -1;
        addrs = res->addrs, laddrs = res->local;
        err = res->err;
        if (!vhost.empty() && !addrs.empty()) {  // each server address from each vhost address of its family, so one that can't be used
            std::vector<sockaddr_storage> pairs;  // (not assigned here, say) leaves the others a turn
            for (auto& a : addrs)
                for (auto& l : laddrs)
                    if (l.ss_family == a.ss_family) pairs.push_back(a), from.push_back(l);
            addrs = pairs;
            if (addrs.empty()) err = "vhost " + vhost + " has no address of the family of " + (px.kind ? px.host : host);
        }
        res.reset();
        return next_addr();  // never fall through: the new socket isn't connected yet
    }
    if (st == CONNECTING) {
        int e = 0;
        socklen_t l = sizeof e;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l);
        if (e) {
            err = strerror(e);
            if (!vhost.empty() && ai > 0) vhost_failed(ip_str(from[ai - 1]) + " to " + ip_str(addrs[ai - 1]) + " (" + err + ")");
            return next_addr();
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // fails on ssh's socketpair, harmless
        if (px.kind && px.kind != Proxy::SSH) { st = PROXY; return proxy_send(); }
        if (tls) { if (!start_tls()) return false; }
        else st = OPEN;
    }
    if (st == PROXY) {
        if (!proxy_read(in)) return false;
        if (st == PROXY) return true;
    }
    if (st == HANDSHAKE) {
        // a server that answers a TLS port in plain text ("ERROR :Too many connections from your host"): show its
        // line, not OpenSSL's "wrong version number". Peeked only before TLS read a byte: a record starts 0x14-0x18
        if (!server_side && BIO_number_read(SSL_get_rbio(ssl)) == 0) {
            char b[512];
            ssize_t n = recv(fd, b, sizeof b - 1, MSG_PEEK);
            if (n > 0 && (unsigned char)b[0] >= 0x20 && (unsigned char)b[0] < 0x7f) {
                std::string l(b, n);
                l = l.substr(0, l.find_first_of("\r\n"));
                if (l.rfind("ERROR :", 0) == 0) l.erase(0, 7);
                err = "server answered without TLS: " + l;
                return false;
            }
        }
        int r = server_side ? SSL_accept(ssl) : SSL_connect(ssl);
        if (r != 1) {
            int e = SSL_get_error(ssl, r);
            want_write = e == SSL_ERROR_WANT_WRITE;
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return true;
            long v = server_side ? X509_V_OK : SSL_get_verify_result(ssl);
            err = v != X509_V_OK ? std::string("certificate: ") + X509_verify_cert_error_string(v)
                                 : ssh_pid > 0 ? ssh_said() : "TLS: " + ssl_errstr();
            return false;
        }
        want_write = false;
        st = OPEN;
    }
    if (st != OPEN) return true;
    if (!ws.empty() && !ws_st && !ws_begin()) return false;
    if (rev & (POLLIN | POLLHUP | POLLERR) || (read_wants_write && (rev & POLLOUT)) || (ssl && SSL_pending(ssl))) {
        read_wants_write = false;
        char buf[16384];
        for (;;) {
            ssize_t n;
            if (ssl) {
                n = SSL_read(ssl, buf, sizeof buf);
                if (n <= 0) {
                    int e = SSL_get_error(ssl, (int)n);
                    if (e == SSL_ERROR_WANT_READ) break;
                    if (e == SSL_ERROR_WANT_WRITE) { read_wants_write = true; break; }
                    err = ssh_pid > 0 ? ssh_said() : e == SSL_ERROR_ZERO_RETURN ? "connection closed" : ssl_errstr();
                    return false;
                }
            } else {
                n = read(fd, buf, sizeof buf);
                if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
                if (n <= 0) { err = n ? strerror(errno) : ssh_pid > 0 ? ssh_said() : "connection closed"; return false; }
            }
            if (ws.empty()) in.append(buf, (size_t)n);
            else if (wsin.append(buf, (size_t)n), !ws_pull(in)) return false;  // per read: wsin stays small, erase() moves little
            if (in_cap && in.size() >= in_cap) break;
            if (in.size() > (1 << 20)) { err = "input flood"; return false; }
        }
    }
    want_write = write_wants_read = false;
    if (ws_st == 2) ws_wrap();
    std::string& w = ws.empty() ? out : wsout;
    while (!w.empty()) {
        ssize_t n;
        if (ssl) {
            n = SSL_write(ssl, w.data(), (int)w.size());
            if (n <= 0) {
                int e = SSL_get_error(ssl, (int)n);
                if (e == SSL_ERROR_WANT_WRITE) { want_write = true; break; }
                if (e == SSL_ERROR_WANT_READ) { write_wants_read = true; break; }  // POLLIN brings us back
                err = ssl_errstr();
                return false;
            }
        } else {
            n = write(fd, w.data(), w.size());
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            if (n < 0) { err = strerror(errno); return false; }
        }
        w.erase(0, (size_t)n);
    }
    return !(closing && out.empty() && wsout.empty());
}

bool Conn::pending() const { return st == OPEN && ssl && SSL_pending(ssl) > 0; }

void Conn::close() {
    if (ssl) SSL_free(ssl), ssl = nullptr;
    if (ctx && !server_side) SSL_CTX_free(ctx), ctx = nullptr;
    if (fd >= 0) ::close(fd), fd = -1;
    if (ssh_err >= 0) ::close(ssh_err), ssh_err = -1;
    if (ssh_pid > 0) kill(ssh_pid, SIGKILL), waitpid(ssh_pid, nullptr, 0), ssh_pid = -1;  // ponytail: a tunnel has nothing to flush
    res.reset();
    st = NONE;
    want_write = closing = read_wants_write = write_wants_read = false;
    ws_st = wsfrag_op = 0, ws_bin = false, wsin.clear(), wsout.clear(), wsfrag.clear();
}

static int listen_ai(const addrinfo* ai, bool v6only, std::string& err) {
    int fd = socket(ai->ai_family, SOCK_STREAM, 0);
    if (fd < 0) { err = strerror(errno); return -1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ai->ai_family == AF_INET6) {
        int v = v6only;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v, sizeof v);
    }
    if (::bind(fd, ai->ai_addr, ai->ai_addrlen) || listen(fd, 16)) {
        err = strerror(errno);
        ::close(fd);
        return -1;
    }
    nonblock(fd);
    return fd;
}

// One address, "::" taking IPv4 too where the system lets it (DCC's offer: one socket, any family)
int listen_tcp(const std::string& bind, int port, std::string& err) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    int r = getaddrinfo(bind.empty() ? nullptr : bind.c_str(), std::to_string(port).c_str(), &hints, &res);
    if (r) { err = gai_strerror(r); return -1; }
    int fd = listen_ai(res, false, err);
    freeaddrinfo(res);
    return fd;
}

std::string sock_name(int fd) {
    sockaddr_storage ss;
    socklen_t l = sizeof ss;
    char h[NI_MAXHOST] = "", p[NI_MAXSERV] = "";
    if (getsockname(fd, (sockaddr*)&ss, &l) || getnameinfo((sockaddr*)&ss, l, h, sizeof h, p, sizeof p, NI_NUMERICHOST | NI_NUMERICSERV)) return "";
    return (strchr(h, ':') ? "[" + std::string(h) + "]:" : std::string(h) + ":") + p;
}

// [bnc]/[web] bind: one listener per address, none of them dual-stack, so "127.0.0.1, ::1" and "0.0.0.0, ::" both work
// on every system. "" or "*" is every address (0.0.0.0 and ::), "::" gets 0.0.0.0 with it (as before, unless it's
// listed too), a name is every address it resolves to. An address listed by itself has to bind; a name, a wildcard
// and the IPv4 that comes with "::" only need one of theirs to (no IPv6 or no IPv4 on this machine is no error)
std::vector<int> listen_all(const std::vector<std::string>& binds, int port, std::string& err) {
    struct Try { std::string host; bool need; };
    std::vector<std::vector<Try>> groups;
    for (auto& b : binds) {
        addrinfo hints{}, *num = nullptr;
        hints.ai_flags = AI_NUMERICHOST;
        bool numeric = !b.empty() && b != "*" && getaddrinfo(b.c_str(), nullptr, &hints, &num) == 0;
        if (num) freeaddrinfo(num);
        if (b.empty() || b == "*") groups.push_back({{"0.0.0.0", false}, {"::", false}});
        else if (b == "::" && std::find(binds.begin(), binds.end(), "0.0.0.0") == binds.end()) groups.push_back({{"::", true}, {"0.0.0.0", false}});
        else groups.push_back({{b, numeric}});
    }
    std::vector<int> fds;
    auto fail = [&](const std::string& host, const std::string& why) {
        for (int o : fds) ::close(o);
        fds.clear();
        err = host + ":" + std::to_string(port) + ": " + why;
        return fds;
    };
    for (auto& g : groups) {
        size_t had = fds.size();
        std::string last, lasthost;
        for (auto& t : g) {
            addrinfo hints{}, *res = nullptr;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_flags = AI_PASSIVE;
            int r = getaddrinfo(t.host.c_str(), std::to_string(port).c_str(), &hints, &res);
            if (r) {
                if (t.need) return fail(t.host, gai_strerror(r));
                last = gai_strerror(r), lasthost = t.host;
                continue;
            }
            for (addrinfo* a = res; a; a = a->ai_next) {
                int fd = listen_ai(a, true, last);
                if (fd >= 0) fds.push_back(fd);
                else if (t.need) { freeaddrinfo(res); return fail(t.host, last); }
                else lasthost = t.host;
            }
            freeaddrinfo(res);
        }
        if (fds.size() == had) return fail(lasthost, last);
    }
    return fds;
}

// ---- proxies ------------------------------------------------------------------------------
static bool host_ok(const std::string& h) {  // a name or an address, never an option for ssh
    if (h.empty() || h[0] == '-' || h.size() > 255) return false;
    for (char ch : h)
        if (!isalnum((unsigned char)ch) && !strchr(".-_:", ch)) return false;
    return true;
}

bool parse_proxy(const std::string& url, Proxy& px, std::string& err) {
    px = {};
    size_t sep = url.find("://");
    std::string sch = sep == std::string::npos ? "" : url.substr(0, sep), rest = sep == std::string::npos ? "" : url.substr(sep + 3);
    for (auto& ch : sch) ch = (char)tolower((unsigned char)ch);
    if (sch == "socks5" || sch == "socks5h") px.kind = Proxy::SOCKS5, px.port = 1080;
    else if (sch == "socks4" || sch == "socks4a") px.kind = Proxy::SOCKS4, px.port = 1080;
    else if (sch == "http") px.kind = Proxy::HTTP, px.port = 8080;
    else if (sch == "ssh") px.kind = Proxy::SSH, px.port = 22;
    else { err = "a proxy is socks5://, socks4://, http:// or ssh://, then [user[:password]@]host[:port]"; return false; }
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    size_t at = rest.rfind('@');  // the last one: a password can hold an '@'. ponytail: no %-escapes
    if (at != std::string::npos) {
        std::string up = rest.substr(0, at);
        rest.erase(0, at + 1);
        size_t c = up.find(':');
        px.user = up.substr(0, c);
        if (c != std::string::npos) px.pass = up.substr(c + 1);
        if (px.user.empty() || px.user.size() > 255 || px.pass.size() > 255) { err = "proxy: a user (and password) of 1-255 characters"; return false; }
    }
    std::string port;
    if (!rest.empty() && rest[0] == '[') {  // [::1]:1080
        size_t c = rest.find(']');
        px.host = rest.substr(1, c == std::string::npos ? std::string::npos : c - 1);
        if (c != std::string::npos && c + 1 < rest.size()) port = rest[c + 1] == ':' ? rest.substr(c + 2) : "x";
    } else {
        size_t c = rest.find(':');
        px.host = rest.substr(0, c);
        if (c != std::string::npos) port = rest.substr(c + 1);
    }
    if (!port.empty()) {
        px.port = port.size() <= 5 && port.find_first_not_of("0123456789") == std::string::npos ? atoi(port.c_str()) : 0;
        if (px.port < 1 || px.port > 65535) { err = "proxy: the port is 1-65535"; return false; }
    }
    if (!host_ok(px.host)) { err = "proxy: no host, or a host with odd characters"; return false; }
    if (px.kind == Proxy::SSH) {
        if (!px.pass.empty()) { err = "ssh:// logs in with keys or an agent, no password in the URL"; return false; }
        if (!px.user.empty() && (px.user[0] == '-' || px.user.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)) {
            err = "ssh://: a user of letters, digits, . _ -";
            return false;
        }
    }
    return true;
}

std::string proxy_desc(const Proxy& px) {
    if (px.kind == Proxy::BAD) return "a proxy that isn't set right";
    static const char* k[] = {"", "socks4", "socks5", "http proxy", "ssh"};
    std::string h = px.host.find(':') != std::string::npos ? "[" + px.host + "]" : px.host;
    return std::string(k[px.kind]) + " " + (px.user.empty() || px.kind != Proxy::SSH ? "" : px.user + "@") + h + ":" + std::to_string(px.port);
}

// the request for this step; ponytail: a few hundred bytes to a socket just connected, one write() takes it all
bool Conn::proxy_send() {
    std::string m, p{(char)(tport >> 8), (char)(tport & 255)};
    unsigned char a[16];
    bool v4 = inet_pton(AF_INET, thost.c_str(), a) == 1, v6 = !v4 && inet_pton(AF_INET6, thost.c_str(), a) == 1;
    if (px.kind == Proxy::SOCKS4) {
        if (v6) { err = "socks4 can't reach an IPv6 address"; return false; }
        // 4a: 0.0.0.1 and the name after the user, the proxy looks it up (no DNS leak here)
        m = "\x04\x01" + p + (v4 ? std::string((char*)a, 4) : std::string("\0\0\0\x01", 4)) + px.user + '\0' + (v4 ? "" : thost + '\0');
    } else if (px.kind == Proxy::HTTP) {
        std::string t = (v6 ? "[" + thost + "]" : thost) + ":" + std::to_string(tport);
        m = "CONNECT " + t + " HTTP/1.1\r\nHost: " + t + "\r\n";
        if (!px.user.empty()) {
            std::string up = px.user + ":" + px.pass, b(4 * ((up.size() + 2) / 3) + 1, '\0');
            b.resize((size_t)EVP_EncodeBlock((unsigned char*)&b[0], (const unsigned char*)up.data(), (int)up.size()));
            m += "Proxy-Authorization: Basic " + b + "\r\n";
        }
        m += "\r\n";
    } else if (pstep == 0) {  // socks5: the methods we have
        m = px.user.empty() ? std::string("\x05\x01\x00", 3) : std::string("\x05\x02\x00\x02", 4);
    } else if (pstep == 1) {  // user and password (RFC 1929)
        m = "\x01" + std::string(1, (char)px.user.size()) + px.user + std::string(1, (char)px.pass.size()) + px.pass;
    } else {  // connect: the name goes to the proxy, it resolves it
        if (thost.size() > 255) { err = "socks5: host name too long"; return false; }
        m = std::string("\x05\x01\x00", 3) + (v4 ? "\x01" + std::string((char*)a, 4) : v6 ? "\x04" + std::string((char*)a, 16)
                                               : "\x03" + std::string(1, (char)thost.size()) + thost) + p;
    }
    if (::write(fd, m.data(), m.size()) != (ssize_t)m.size()) { err = proxy_desc(px) + ": " + strerror(errno); return false; }
    return true;
}

bool Conn::proxy_read(std::string& in) {
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return true;
    std::string who = proxy_desc(px) + ": ";
    if (n <= 0) { err = who + (n ? strerror(errno) : "closed the connection"); return false; }
    pin.append(buf, (size_t)n);
    if (pin.size() > 16384) { err = who + "answer too long"; return false; }
    size_t used = 0;  // the bytes of a full answer
    const unsigned char* u = (const unsigned char*)pin.data();
    if (px.kind == Proxy::SOCKS4) {
        if (pin.size() < 8) return true;
        if (u[1] != 0x5a) { err = who + "refused (code " + std::to_string(u[1]) + ")"; return false; }
        used = 8;
    } else if (px.kind == Proxy::HTTP) {
        size_t e = pin.find("\r\n\r\n");
        if (e == std::string::npos) return true;
        std::string first = pin.substr(0, pin.find("\r\n"));
        int code = 0;
        if (sscanf(first.c_str(), "HTTP/%*s %d", &code) != 1 || code / 100 != 2) {
            err = who + first;
            return false;
        }
        used = e + 4;
    } else if (pstep < 2) {
        if (pin.size() < 2) return true;
        if (pstep == 0 && (u[0] != 5 || (u[1] != 0 && !(u[1] == 2 && !px.user.empty())))) {
            err = who + (u[0] != 5 ? "not a socks5 proxy" : px.user.empty() ? "wants a user and password" : "takes none of our logins");
            return false;
        }
        if (pstep == 1 && u[1] != 0) { err = who + "wrong user or password"; return false; }
        pstep = pstep == 0 && u[1] == 2 ? 1 : 2;
        pin.clear();
        return proxy_send();
    } else {
        if (pin.size() < 2) return true;  // a refusal may be cut short: its code is enough
        static const char* why[] = {"", "general failure", "not allowed by its rules", "network unreachable", "host unreachable",
                                    "connection refused", "TTL expired", "command not supported", "address type not supported"};
        if (u[0] != 5 || u[1] != 0) { err = who + (u[0] != 5 ? "not a socks5 answer" : u[1] < 9 ? why[u[1]] : "refused"); return false; }
        if (pin.size() < 5) return true;
        used = u[3] == 1 ? 10 : u[3] == 4 ? 22 : 7 + (size_t)u[4];
        if (pin.size() < used) return true;
    }
    in.append(pin, used, std::string::npos);  // a plain server can speak first: its bytes may have come along
    pin.clear();
    if (tls) return start_tls();
    st = OPEN;
    return true;
}

// ssh -W: ssh logs in on the jump host and carries the bytes to host:port over its stdin/stdout, our socketpair
bool Conn::spawn_ssh() {
    int sv[2], ep[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { err = strerror(errno); return false; }
    if (pipe(ep)) { err = strerror(errno); ::close(sv[0]), ::close(sv[1]); return false; }
    nonblock(sv[0]), nonblock(ep[0]);
    std::string w = (thost.find(':') != std::string::npos ? "[" + thost + "]" : thost) + ":" + std::to_string(tport),
                dest = (px.user.empty() ? "" : px.user + "@") + px.host, port = std::to_string(px.port);
    std::vector<const char*> argv = {"ssh", "-W", w.c_str(), "-p", port.c_str(), "-o", "BatchMode=yes", "-o", "ExitOnForwardFailure=yes",
                                     "-o", "LogLevel=ERROR", "-o", "ServerAliveInterval=60"};
    if (family) argv.push_back(family == AF_INET6 ? "-6" : "-4");  // ssh's own lookup of the jump host
    if (!vhost.empty()) {  // ssh's own source address: the jump host sees the vhost
        if (!host_ok(vhost)) { err = "vhost " + vhost + " isn't a name or an address"; ::close(sv[0]), ::close(sv[1]), ::close(ep[0]), ::close(ep[1]); return false; }
        argv.insert(argv.end(), {"-b", vhost.c_str()});
    }
    argv.insert(argv.end(), {"--", dest.c_str(), nullptr});
    pid_t pid = fork();
    if (pid < 0) { err = std::string("fork: ") + strerror(errno); ::close(sv[0]), ::close(sv[1]), ::close(ep[0]), ::close(ep[1]); return false; }
    if (pid == 0) {
        setsid();  // no terminal: ssh never asks anything over the TUI (BatchMode: keys or an agent)
        for (int sig : {SIGPIPE, SIGHUP, SIGINT, SIGTERM, SIGQUIT, SIGCHLD}) signal(sig, SIG_DFL);
        dup2(sv[1], 0), dup2(sv[1], 1), dup2(ep[1], 2);
        if (sv[1] > 2) ::close(sv[1]);
        if (ep[1] > 2) ::close(ep[1]);
        execvp("ssh", (char* const*)argv.data());
        dprintf(2, "can't run ssh: %s\n", strerror(errno));
        _exit(127);
    }
    ::close(sv[1]), ::close(ep[1]);
    fd = sv[0], ssh_err = ep[0], ssh_pid = pid;
    st = CONNECTING;  // a socketpair is connected already: the first pump goes on to TLS or OPEN
    return true;
}

std::string Conn::ssh_said() {  // why ssh ended: its first line on stderr, it has exited by now
    char buf[512];
    for (int i = 0; i < 5; i++) {  // ponytail: up to 50ms for the exiting ssh to say it
        ssize_t n = read(ssh_err, buf, sizeof buf - 1);
        if (n > 0) {
            std::string l(buf, (size_t)n);
            l = l.substr(0, l.find_first_of("\r\n"));
            return proxy_desc(px) + ": " + l;
        }
        if (n == 0) break;
        usleep(10000);
    }
    return proxy_desc(px) + ": closed (it logs in with keys or an agent only; try ssh " + px.host + " by hand)";
}
