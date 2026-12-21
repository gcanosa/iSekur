// Detach / attach over a unix socket; see session.h.
#include "session.h"
#include <algorithm>
#include <cerrno>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>
#include "core.h"

static const char* HELLO = "isekur-attach 1\n";
static const char* STOP_HELLO = "isekur-stop 1\n";  // then the answer: Y quit, ? lock password (the client sends P<password>), N<why not>
// what the terminal's side decides: terminfo, truecolor, character widths, which notifications it has, the desktop it is on
static const char* ENV_KEYS[] = {"TERM", "COLORTERM", "NO_COLOR", "LANG", "LC_ALL", "LC_CTYPE", "TERM_PROGRAM", "LC_TERMINAL", "DISPLAY", "WAYLAND_DISPLAY"};
// SSH_CONNECTION and ISEKUR_TTY come along too, only for the audit lines: never
// setenv'd here (/exec would inherit them)
std::string attach_who(const std::string& ssh, const std::string& tty) {
    std::string ip = ssh.substr(0, ssh.find(' '));  // "client_ip client_port server_ip server_port"
    return (ip.empty() ? "local" : ip + " (ssh)") + (tty.empty() ? "" : " on " + tty);
}

// <dir>/<name>.<ext> beside <dir>/<name>.conf: each config its own socket and log,
// so several iSekurs can share ~/.config/isekur (isekur.conf keeps isekur.sock)
std::string cfg_side(const std::string& cfg_path, const std::string& ext) {
    std::string p = cfg_path;
    size_t n = p.size();
    if (n > 5 && p.compare(n - 5, 5, ".conf") == 0 && p[n - 6] != '/') p.resize(n - 5);
    return p + "." + ext;
}

std::string sock_path_for(const std::string& cfg_path) { return cfg_side(cfg_path, "sock"); }

static bool sock_addr(const std::string& path, sockaddr_un& a) {
    a = sockaddr_un{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) return false;
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return true;
}

static void cloexec(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }

// The socket is in a 0700 directory and 0600 itself; this also covers
// systems that ignore socket file permissions.
static bool same_user(int fd) {
#if defined(__CYGWIN__)
    return false;  // listen() refuses there
#elif defined(__linux__)
    ucred cr{};
    socklen_t len = sizeof cr;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) == 0 && cr.uid == geteuid();
#else
    uid_t u;
    gid_t g;
    return getpeereid(fd, &u, &g) == 0 && u == geteuid();
#endif
}

int Session::listen(const std::string& p, std::string& err) {
    path = p;
#ifdef __CYGWIN__
    err = "Cygwin's unix sockets can't pass a terminal";  // ponytail: the TUI stays in-process there
    return 0;
#endif
    sockaddr_un a;
    if (!sock_addr(p, a)) { err = "socket path too long: " + p; return 0; }
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) { err = strerror(errno); return 0; }
    if (connect(s, (sockaddr*)&a, sizeof a) == 0) { ::close(s); return -1; }  // someone answers
    ::close(s);
    unlink(p.c_str());  // left over from a crash
    if (p.find('/') != std::string::npos) mkdir_p(p.substr(0, p.rfind('/')));  // "isekur.sock": the current dir
    if ((s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) { err = strerror(errno); return 0; }
    mode_t old = umask(077);
    int r = bind(s, (sockaddr*)&a, sizeof a);
    umask(old);
    if (r < 0 || ::listen(s, 4) < 0) {
        err = p + ": " + strerror(errno);
        ::close(s);
        return 0;
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
    cloexec(s);
    lfd = s;
    return 1;
}

void Session::close() {
    for (int fd : pending) ::close(fd);
    for (int fd : stopping) ::close(fd);
    pending.clear(), stopping.clear();
    if (lfd >= 0) ::close(lfd), unlink(path.c_str());
    lfd = -1;
}

void Session::add_fds(std::vector<pollfd>& fds) {
    first = fds.size();
    if (lfd >= 0) fds.push_back({lfd, POLLIN, 0});
    if (cfd >= 0) fds.push_back({cfd, POLLIN, 0});
    for (int fd : pending) fds.push_back({fd, POLLIN, 0});
    for (int fd : stopping) fds.push_back({fd, POLLIN, 0});
    n = fds.size() - first;
}

// one message: the hello + environment, with the terminal fd attached
static int recv_tty(int s, std::string& data) {
    char buf[2048];
    iovec io{buf, sizeof buf};
    union { cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } ctl;
    msghdr m{};
    m.msg_iov = &io, m.msg_iovlen = 1;
    m.msg_control = ctl.b, m.msg_controllen = sizeof ctl.b;
    ssize_t r = recvmsg(s, &m, 0);
    data.clear();
    if (r <= 0) return -1;
    data.assign(buf, (size_t)r);
    int fd = -1;
    for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}

int Session::process(const std::vector<pollfd>& fds, bool busy) {
    int got = -1;
    for (size_t i = first; i < first + n && i < fds.size(); i++) {
        const pollfd& p = fds[i];
        if (!p.revents) continue;
        if (p.fd == lfd) {
            int c = accept(lfd, nullptr, nullptr);
            if (c < 0) continue;
            if (!same_user(c) || pending.size() + stopping.size() >= 4) { ::close(c); continue; }
            cloexec(c);
            pending.push_back(c);
        } else if (p.fd == cfd) {  // 'W' = resized; nothing = the attach process is gone
            char b[64];
            ssize_t k = read(cfd, b, sizeof b);
            if (k <= 0) lost = true;
            else if (memchr(b, 'W', (size_t)k)) raise(SIGWINCH);  // termbox re-reads the size
        } else if (std::find(stopping.begin(), stopping.end(), p.fd) != stopping.end()) {
            stopping.erase(std::remove(stopping.begin(), stopping.end(), p.fd), stopping.end());
            stop_pass(p.fd);
        } else {
            pending.erase(std::remove(pending.begin(), pending.end(), p.fd), pending.end());
            std::string env;
            int t = recv_tty(p.fd, env);
            if (t < 0 && env.rfind(STOP_HELLO, 0) == 0) { stop_hello(p.fd); continue; }
            if (t < 0 || !isatty(t) || env.rfind(HELLO, 0) != 0) {
                if (t >= 0) ::close(t);
                ::close(p.fd);
                continue;
            }
            std::map<std::string, std::string> kv;
            for (auto& l : split(env.substr(strlen(HELLO)), '\n')) {
                size_t eq = l.find('=');
                if (eq != std::string::npos) kv[l.substr(0, eq)] = l.substr(eq + 1);
            }
            std::string w = attach_who(kv["SSH_CONNECTION"], kv["ISEKUR_TTY"]);
            if (busy || cfd >= 0 || got >= 0) {
                refused = w;
                if (write(p.fd, "B", 1) < 0) {}
                ::close(t), ::close(p.fd);
                continue;
            }
            cloexec(t);
            for (const char* k : ENV_KEYS) unsetenv(k);
            for (const char* k : ENV_KEYS)
                if (kv.count(k)) setenv(k, kv[k].c_str(), 1);
            setlocale(LC_CTYPE, "");
            cfd = p.fd, tty = got = t, lost = false, who = w;
        }
    }
    return got;
}

// the answer to a --stop client: Y (and it's over: stopped), ? (it sends the password next), N<why>
void Session::stop_hello(int fd) {
    std::string r = stop_auth ? stop_auth(nullptr) : "No --stop here";
    if (r == "?") {
        if (write(fd, "?\n", 2) >= 0) { stopping.push_back(fd); return; }
    } else if (r.empty()) {
        if (write(fd, "Y\n", 2) < 0) {}
        stopped = true;
    } else {
        r = "N" + r + "\n";
        if (write(fd, r.data(), r.size()) < 0) {}
    }
    ::close(fd);
}

void Session::stop_pass(int fd) {
    char b[1024];
    ssize_t k = read(fd, b, sizeof b - 1);
    if (k > 1 && b[0] == 'P') {
        std::string pw(b + 1, (size_t)k - 1), r;
        pw.resize(pw.find_first_of("\r\n") == std::string::npos ? pw.size() : pw.find_first_of("\r\n"));
        r = stop_auth ? stop_auth(&pw) : "No --stop here";
        if (r.empty()) stopped = true;
        r = r.empty() ? "Y\n" : "N" + r + "\n";
        if (write(fd, r.data(), r.size()) < 0) {}
    }
    ::close(fd);
}

void Session::release(char why) {
    if (cfd >= 0) {
        if (write(cfd, &why, 1) < 0) {}
        ::close(cfd);
    }
    if (tty >= 0) ::close(tty);
    cfd = tty = -1;
    lost = false;
}

// ---- the --attach client ---------------------------------------------------
static int g_winch[2] = {-1, -1};

int attach_main(const std::string& path, const std::string& how) {
    // the terminal's own device: on macOS and the BSDs /dev/tty means "my
    // controlling terminal" on every call, which is nothing to the receiver
    int tty = -1;
    std::string tname;
    for (int fd = 0; fd < 3 && tty < 0; fd++)
        if (const char* name = isatty(fd) ? ttyname(fd) : nullptr) tname = name, tty = open(name, O_RDWR | O_NOCTTY);
    if (tty < 0) tty = open("/dev/tty", O_RDWR | O_NOCTTY);
    if (tty < 0) { fprintf(stderr, "isekur --attach needs a terminal\n"); return 1; }
    sockaddr_un a;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (!sock_addr(path, a) || s < 0 || connect(s, (sockaddr*)&a, sizeof a) < 0) {
        fprintf(stderr, "No iSekur is running for this config (nothing at %s)\n", path.c_str());
        return 1;
    }
    std::string env = HELLO;
    for (const char* k : ENV_KEYS)
        if (const char* v = getenv(k)) env += std::string(k) + "=" + v + "\n";
    if (const char* v = getenv("SSH_CONNECTION")) env += std::string("SSH_CONNECTION=") + v + "\n";
    if (!tname.empty()) env += "ISEKUR_TTY=" + tname + "\n";
    iovec io{&env[0], env.size()};
    union { cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } ctl;
    memset(&ctl, 0, sizeof ctl);
    msghdr m{};
    m.msg_iov = &io, m.msg_iovlen = 1;
    m.msg_control = ctl.b, m.msg_controllen = sizeof ctl.b;
    cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &tty, sizeof tty);
    // iSekur puts the terminal in raw mode; if it dies without undoing that, we do
    termios saved{};
    bool have = tcgetattr(tty, &saved) == 0;
    auto restore = [&]() {
        if (have) tcsetattr(tty, TCSANOW, &saved);
        static const char reset[] = "\x1b[?1006l\x1b[?1015l\x1b[?1002l\x1b[?1000l\x1b[0m\x1b[?25h\x1b[?1049l";
        if (write(tty, reset, sizeof reset - 1) < 0) {}
    };
    if (sendmsg(s, &m, 0) < 0) { perror("isekur --attach"); return 1; }

    // resizes reach us (the terminal's foreground process); pass them on
    if (pipe(g_winch) == 0) {
        struct sigaction sa{};
        sa.sa_handler = [](int) { if (write(g_winch[1], "W", 1) < 0) {} };
        sigaction(SIGWINCH, &sa, nullptr);
    }
    for (;;) {
        pollfd p[2] = {{s, POLLIN, 0}, {g_winch[0], POLLIN, 0}};
        if (poll(p, g_winch[0] >= 0 ? 2 : 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char ch;
        if (p[1].revents && read(g_winch[0], &ch, 1) == 1 && write(s, "W", 1) < 0) break;
        if (!p[0].revents) continue;
        if (read(s, &ch, 1) != 1) break;
        if (ch == 'B') {
            fprintf(stderr, "iSekur is on another terminal right now. Detach it there first (Alt+D or /detach)\n");
            return 1;
        }
        if (ch == 'D') { printf("Detached; iSekur keeps running. Back with: %s\n", how.c_str()); return 0; }
        if (ch == 'Q') { puts("iSekur quit."); return 0; }
        if (ch == 'R') {  // /restart: the new iSekur listens again within a moment; take this terminal to it
            restore();
            ::close(s);
            fputs("iSekur is restarting...\n", stderr);
            for (int i = 0; i < 150; i++, usleep(100000)) {  // up to 15 s
                int t = socket(AF_UNIX, SOCK_STREAM, 0);
                bool up = t >= 0 && connect(t, (sockaddr*)&a, sizeof a) == 0;
                if (t >= 0) ::close(t);
                if (up) return attach_main(path, how);
            }
            std::string log = path.size() > 5 && path.compare(path.size() - 5, 5, ".sock") == 0 ? path.substr(0, path.size() - 5) + ".log" : path + ".log";
            fprintf(stderr, "iSekur didn't come back (see its log, %s). Start it again with: %s\n", log.c_str(), how.c_str());
            return 1;
        }
        if (ch == 'F') {
            restore();
            fprintf(stderr, "iSekur couldn't use this terminal; it is still running (its first window says why)\n");
            return 1;
        }
    }
    restore();
    fprintf(stderr, "Lost the connection to iSekur\n");
    return 1;
}

// ---- --list: the iSekurs running from these config folders ----------------------
// a socket that answers is a running one; one left by a crash doesn't
int list_main(const std::vector<std::string>& dirs, const std::string& default_cfg) {
    std::set<std::string> seen;
    int n = 0;
    for (const std::string& dir : dirs) {
        if (!seen.insert(dir).second) continue;
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) {
            std::string f = e->d_name;
            if (f.size() > 5 && f.compare(f.size() - 5, 5, ".sock") == 0) names.push_back(f);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const std::string& f : names) {
            std::string sock = dir + "/" + f;
            sockaddr_un a;
            int s = socket(AF_UNIX, SOCK_STREAM, 0);
            bool up = s >= 0 && sock_addr(sock, a) && connect(s, (sockaddr*)&a, sizeof a) == 0;
            if (s >= 0) ::close(s);
            if (!up) continue;
            std::string stem = sock.substr(0, sock.size() - 5), cfg = stem + ".conf";
            if (access(cfg.c_str(), F_OK) != 0) cfg = stem;  // a config named without .conf
            if (!n++) puts("Running iSekurs:");
            printf("  %-12s %s\n", stem.substr(stem.rfind('/') + 1).c_str(),
                   (cfg == default_cfg ? std::string("isekur --attach") : "isekur -c " + cfg + " --attach").c_str());
        }
    }
    if (!n) puts("No iSekur is running (isekur starts one)");
    return 0;
}

// ---- the --stop client -----------------------------------------------------
static bool reachable(const std::string& path) {
    sockaddr_un a;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    bool up = s >= 0 && sock_addr(path, a) && connect(s, (sockaddr*)&a, sizeof a) == 0;
    if (s >= 0) ::close(s);
    return up;
}

// what's typed, not shown (on a terminal); from a pipe, the first line
std::string read_secret(const char* prompt) {
    termios old{}, quiet{};
    bool tty = tcgetattr(0, &old) == 0;
    if (tty) quiet = old, quiet.c_lflag &= ~(tcflag_t)ECHO, tcsetattr(0, TCSANOW, &quiet);
    fprintf(stderr, "%s", prompt);
    char buf[512] = "";
    bool got = fgets(buf, sizeof buf, stdin) != nullptr;
    if (tty) tcsetattr(0, TCSANOW, &old), fputc('\n', stderr);
    buf[strcspn(buf, "\r\n")] = 0;
    return got ? buf : "";
}

int stop_main(const std::string& path) {
    sockaddr_un a;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (!sock_addr(path, a) || s < 0 || connect(s, (sockaddr*)&a, sizeof a) < 0) {
        fprintf(stderr, "No iSekur is running for this config (nothing at %s)\n", path.c_str());
        return 1;
    }
    auto say = [&](const std::string& m) { return write(s, m.data(), m.size()) == (ssize_t)m.size(); };
    auto answer = [&]() {  // the one-line reply
        char b[512];
        ssize_t k = read(s, b, sizeof b - 1);
        return k > 0 ? std::string(b, (size_t)k) : std::string();
    };
    std::string r = say(STOP_HELLO) ? answer() : "";
    if (r.rfind("?", 0) == 0) {
        std::string pw = read_secret("iSekur is locked. Password: ");
        if (pw.empty()) { fprintf(stderr, "Not stopped: no password\n"); return 1; }
        r = say("P" + pw + "\n") ? answer() : "";
    }
    ::close(s);
    if (r.empty()) { fprintf(stderr, "This iSekur doesn't answer --stop (an older one?): /exit in it, or kill its process\n"); return 1; }
    if (r[0] != 'Y') { fprintf(stderr, "Not stopped: %s", r.c_str() + 1); return 1; }
    for (int i = 0; i < 150; i++) {  // it says QUIT to every network first: up to 15 s
        if (!reachable(path)) { puts("iSekur stopped"); return 0; }
        usleep(100000);
    }
    fprintf(stderr, "iSekur was asked to quit but is still running\n");
    return 1;
}
