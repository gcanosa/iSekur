// iSekur: colorful terminal IRC client with a built-in webchat.
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <pwd.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <algorithm>
#include <chrono>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#endif
#ifdef __linux__
#include <link.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif
#include "core.h"
#include "session.h"
#include "tui.h"
#include "web.h"
#include "bnc.h"
#include <utility>
#include <sys/utsname.h>
#include <openssl/crypto.h>

static volatile sig_atomic_t g_term = 0;

// A crash (segfault, abort...) appends what it knows to isekur.crash next to the config, then dies as
// it would have (a core dump too, if ulimit -c allows): the signal and the faulting address, the build id
// (which binary: with its symbols, addr2line -Cfpe isekur.debug 0x... resolves the +0x offsets; atos on macOS), the end
// of the log (glibc says "malloc(): corrupted top size" there before it aborts), what the last frame drew and the last
// things that happened (core.h crumb), then the backtrace. Only async-signal-safe calls in the handler; the file is
// opened up front, and the handler runs on its own stack, so a stack overflow gets written too.
static int g_crash_fd = -1;
static bool g_run_log;  // stderr is the run log: a crash says there where its details went
static char g_crash_head[256], g_build_id[72], g_crash_note[600];
static char g_altstack[1 << 16];
#ifdef __linux__
static int find_build_id(dl_phdr_info* i, size_t, void*) {  // the main program's GNU build-id note
    for (int k = 0; k < i->dlpi_phnum; k++) {
        const ElfW(Phdr)& ph = i->dlpi_phdr[k];
        if (ph.p_type != PT_NOTE) continue;
        const char* p = (const char*)(i->dlpi_addr + ph.p_vaddr);
        const char* end = p + ph.p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            auto* n = (const ElfW(Nhdr)*)p;
            auto* desc = (const unsigned char*)p + sizeof *n + ((n->n_namesz + 3) & ~3u);
            if (n->n_type == NT_GNU_BUILD_ID && n->n_descsz <= 32)
                for (unsigned j = 0; j < n->n_descsz; j++) snprintf(g_build_id + 2 * j, 3, "%02x", desc[j]);
            p = (const char*)desc + ((n->n_descsz + 3) & ~3u);
        }
    }
    return 1;  // the first object is the program
}
#endif
static void on_crash(int sig, siginfo_t* si, void*) {
    if (g_crash_fd >= 0) {
        auto put = [](const char* s) { (void)!write(g_crash_fd, s, strlen(s)); };
        put(g_crash_head);
        char n[160];
        snprintf(n, sizeof n, "signal %d, code %d, address %p, at %lld\nbuild-id %s\n", sig, si ? si->si_code : 0,
                 si ? si->si_addr : nullptr, (long long)time(nullptr), *g_build_id ? g_build_id : "?");  // ponytail: snprintf isn't strictly signal-safe, fine in practice
        put(n);
        struct stat st;  // stderr is the log in the background process
        if (fstat(2, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            char tail[400];
            off_t from = st.st_size > (off_t)sizeof tail ? st.st_size - (off_t)sizeof tail : 0;
            ssize_t got = pread(2, tail, sizeof tail - 1, from);
            if (got > 0) tail[got] = 0, put("end of the log:\n"), put(tail), put(tail[got - 1] == '\n' ? "" : "\n");
        }
        crumbs_write(g_crash_fd);
        put("backtrace:\n");
#if __has_include(<execinfo.h>)
        void* bt[64];
        backtrace_symbols_fd(bt, backtrace(bt, 64), g_crash_fd);
#endif
        put("\n");
        if (g_run_log) (void)!write(2, g_crash_note, strlen(g_crash_note));
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
static std::string g_crash_path;
static void crash_dumps(const std::string& path) {
    g_crash_fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    g_crash_path = path;
    snprintf(g_crash_note, sizeof g_crash_note, "--- crashed: the details are in %s\n", path.c_str());
    atexit([] {  // a clean exit with no crash logged leaves no empty isekur.crash behind
        struct stat st;
        if (g_crash_fd >= 0 && fstat(g_crash_fd, &st) == 0 && st.st_size == 0) unlink(g_crash_path.c_str());
    });
    snprintf(g_crash_head, sizeof g_crash_head, "--- %s crashed: ", version_string().c_str());
#ifdef __linux__
    dl_iterate_phdr(find_build_id, nullptr);
#elif defined(__APPLE__)
    auto* mh = (const mach_header_64*)_dyld_get_image_header(0);
    auto* lc = (const load_command*)(mh + 1);
    for (uint32_t i = 0; mh && i < mh->ncmds; i++, lc = (const load_command*)((const char*)lc + lc->cmdsize))
        if (lc->cmd == LC_UUID)
            for (int j = 0; j < 16; j++) snprintf(g_build_id + 2 * j, 3, "%02x", ((const uuid_command*)lc)->uuid[j]);
#endif
#if __has_include(<execinfo.h>)
    void* warm[1];
    backtrace(warm, 1);  // loads libgcc now: the first call may malloc, not allowed in the handler
#endif
    stack_t ss{};
    ss.ss_sp = g_altstack, ss.ss_size = sizeof g_altstack;
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;  // a crash inside the handler ends it, no loop
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL}) sigaction(sig, &sa, nullptr);
}

static const char* USAGE =
    "usage: isekur [options] [irc://host[:port]/#channel ...]\n"
    "  -c, --config FILE  config file (default ~/.config/isekur/isekur.conf)\n"
    "  -d, --daemon       run headless in the background; attach with --attach or the webchat\n"
    "  -f, --foreground   like --daemon but stays in this process, log on stdout/stderr (systemd, Docker, launchd)\n"
    "  -a, --attach       bring a detached iSekur (Alt+D, /detach, --daemon) back to this terminal;\n"
    "                     with none running, start a new one\n"
    "  -l, --list         the iSekurs running (one per config) and how to attach each\n"
    "  --stop             quit the iSekur running for this config (asks the lock password if it has one)\n"
    "  -s, --server ADDR  connect to host[:port] or an irc:// or ircs:// address, for this run only\n"
    "  --tls              TLS for the -s servers (ircs:// has it already)\n"
    "  -j, --join #chans  join these channels (comma separated) on the last server given\n"
    "  --web, --no-web    start the webchat or not, whatever [web] autostart says\n"
    "  --no-bnc           don't start the BNC, whatever [bnc] autostart says\n"
    "  --safe             start clean for this run: the nocolor theme and no plugins (the config isn't changed)\n"
    "  --noautoconnect    start without connecting to any network (-s servers still connect)\n"
    "  --bnc              run headless in the background as a bouncer only (no terminal, no webchat;\n"
    "                     --web adds it): other IRC clients connect to [bnc]\n"
    "  --hash-password    read a password and print a password_hash value ([web] or [bnc])\n"
    "  --check            list the config's problems (unknown keys, bad values...) and exit; 1 if any\n"
    "  --print-config     print a fresh config file (every setting, commented) and exit\n"
    "  -h, --help         this text\n"
    "  -v, --version      the version\n";

static int usage(bool asked) {  // --help: stdout and 0; a wrong option: stderr and 2
    fputs(USAGE, asked ? stdout : stderr);
    return asked ? 0 : 2;
}

// --version on a color terminal: the banner in a gradient, then a small card. Piped, NO_COLOR or TERM=dumb: the plain lines
// (the first one is just "iSekur 0.6": scripts and brew's test read it)
static std::string version_screen(bool color, bool truecolor) {
    utsname u{};
    std::string os = uname(&u) == 0 ? std::string(u.sysname) + " " + u.release + " (" + u.machine + ")" : "unknown";
    std::string ssl = OpenSSL_version(OPENSSL_VERSION);
    struct Row { const char* label; std::string value; bool link; };
    std::vector<Row> rows = {
        {"Author", "Gerardo Canosa", false}, {"Source", "https://github.com/gcanosa/iSekur", true},
        {"Issues", "https://github.com/gcanosa/iSekur/issues", true}, {"Web", "https://gcanosa.github.io/isekur-site/", true},
        {"IRC", "#iSekur on irc.sekurnet.org", false}, {"License", "GPL-3.0-or-later", false},
        {"Runs on", os + ", " + ssl, false}};
    const char* tag = "A small, very colorful terminal IRC client with a built-in webchat";
    std::string out;
    if (!color) {
        out = version_string() + "\n" + tag + "\n";
        for (auto& r : rows) out += std::string(r.label) + ":" + std::string(8 - strlen(r.label), ' ') + r.value + "\n";
        return out;
    }
    auto fg = [&](RGB c) {
        int r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
        if (truecolor) return "\x1b[38;2;" + std::to_string(r) + ";" + std::to_string(g) + ";" + std::to_string(b) + "m";
        auto q = [](int v) { return v < 48 ? 0 : v < 115 ? 1 : (v - 35) / 40; };  // xterm's 6x6x6 cube
        return "\x1b[38;5;" + std::to_string(16 + 36 * q(r) + 6 * q(g) + q(b)) + "m";
    };
    const std::string R = "\x1b[0m", B = "\x1b[1m", U = "\x1b[4m", I = "\x1b[3m";
    const RGB ACCENT = 0x6bc5ff, DIM = 0x7f8794, TEXT = 0xe6e9ef;
    Theme t;  // the banner's own colors, whatever theme the user has
    t.nicks = {0xff6b9d, 0xff9f6b, 0xffd36b, 0x6bffb0, 0x6bc5ff, 0xb06bff};
    t.el["timestamp"].fg = 0x4a5160;
    out = "\n";
    for (auto& l : banner_lines(t)) {  // mIRC \x04rrggbb and \x0f, as ANSI
        out += "  ";
        for (size_t i = 0; i < l.size(); i++) {
            if (l[i] == '\x04' && i + 6 < l.size()) out += fg((RGB)strtol(l.substr(i + 1, 6).c_str(), nullptr, 16)), i += 6;
            else if (l[i] == '\x0f') out += R;
            else out += l[i];
        }
        out += R + "\n";
    }
    std::string v = version_string().substr(7), build;  // "0.6" or "0.6 (v0.6-3-gabc)"
    if (size_t sp = v.find(' '); sp != std::string::npos) build = v.substr(sp + 1), v.erase(sp);
    out += "\n  " + B + fg(TEXT) + "iSekur" + R + " " + B + fg(ACCENT) + v + R + (build.empty() ? "" : " " + fg(DIM) + build + R) + "\n";
    out += "  " + I + fg(DIM) + tag + R + "\n  " + fg(0x4a5160);
    for (int i = 0; i < 52; i++) out += "\u2500";
    out += R + "\n";
    for (auto& r : rows) {
        std::string pad(9 - strlen(r.label), ' ');
        out += "  " + fg(DIM) + r.label + R + pad + (r.link ? U + fg(ACCENT) : fg(TEXT)) + r.value + R + "\n";
    }
    return out + "\n";
}

static int hash_pw_cmd() {
    std::string pw = read_secret("Password: ");
    if (pw.empty()) return 1;
    printf("password_hash = %s\n", hash_password(pw).c_str());
    return 0;
}

// Background iSekur in a new session, stdio on the log: 1 in it, 0 back in
// the caller when keep_parent (which then attaches to it), -1 if fork failed.
// Done before anything starts a thread: fork() keeps only the calling one,
// and on macOS a child of a threaded process can't use the resolver.
static int daemonize(const std::string& log, bool keep_parent) {
    fflush(stdout), fflush(stderr);
    pid_t p = fork();
    if (p < 0) return -1;
    if (p > 0) {
        if (!keep_parent) _exit(0);
        waitpid(p, nullptr, 0);  // the middle process exits right away
        return 0;
    }
    setsid();
    if ((p = fork()) < 0) _exit(1);
    if (p > 0) _exit(0);
    struct stat st;  // ponytail: one old copy past 1 MiB, no rotation schedule
    if (stat(log.c_str(), &st) == 0 && st.st_size > (1 << 20)) rename(log.c_str(), (log + ".old").c_str());
    int in = open("/dev/null", O_RDONLY), out = open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    dup2(in, 0);
    if (out >= 0) dup2(out, 1), dup2(out, 2);
    return 1;
}

// macOS poll() can't wait on terminals (POLLNVAL right away: a busy loop), so
// there it's select(), fine for the few dozen descriptors a client has
static int wait_fds(std::vector<pollfd>& fds, int timeout_ms) {
#ifdef __APPLE__
    fd_set r, w;
    FD_ZERO(&r), FD_ZERO(&w);
    int maxfd = -1;
    for (auto& p : fds) {
        if (p.fd >= FD_SETSIZE) return poll(fds.data(), (nfds_t)fds.size(), timeout_ms);
        if (p.events & POLLIN) FD_SET(p.fd, &r);
        if (p.events & POLLOUT) FD_SET(p.fd, &w);
        maxfd = std::max(maxfd, p.fd);
    }
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    int n = select(maxfd + 1, &r, &w, nullptr, timeout_ms < 0 ? nullptr : &tv);
    for (auto& p : fds)
        p.revents = n <= 0 ? 0 : (short)((FD_ISSET(p.fd, &r) ? POLLIN : 0) | (FD_ISSET(p.fd, &w) ? POLLOUT : 0));
    return n;
#else
    return poll(fds.data(), (nfds_t)fds.size(), timeout_ms);
#endif
}

// slow.log next to the config: a pass of the main loop that took over SLOW_US (the keyboard waited that long,
// the idle wait not counted), with the stages that took 1ms or more. Past 256KB it starts over (the last one: slow.log.old)
struct Probe {
    static constexpr long long SLOW_US = 15000;
    std::string path, spent;
    long long t0 = 0, last = 0;
    static long long us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void start() { t0 = last = us(), spent.clear(); }
    void skip() { long long t = us(); t0 += t - last, last = t; }  // the poll() wait: not iSekur's time
    void lap(const char* stage) {
        long long t = us();
        if (t - last >= 1000) spent += std::string(spent.empty() ? "" : ", ") + stage + " " + std::to_string((t - last) / 1000) + "ms";
        last = t;
    }
    void end() {
        long long total = us() - t0;
        if (total < SLOW_US) return;
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && st.st_size > 256 * 1024) rename(path.c_str(), (path + ".old").c_str());
        if (FILE* f = fopen(path.c_str(), "a"))
            fprintf(f, "%s %lldms: %s\n", fmt_time(time(nullptr), "%Y-%m-%d %H:%M:%S").c_str(), total / 1000, spent.c_str()), fclose(f);
    }
};

// Where this iSekur was started from, absolute (the way it was typed, not resolved: a brew upgrade or a make install
// leaves the symlink or the path pointing at the new build), for /restart to run it again.
static std::string find_self(const char* a0) {
    std::string p = a0;
    char cwd[4096];
    if (p.find('/') == std::string::npos) {  // started through PATH: the search the shell made
        const char* path = getenv("PATH");
        for (auto& d : split(path ? path : "", ':'))
            if (access((d + "/" + p).c_str(), X_OK) == 0) { p = d + "/" + p; break; }
    }
    return p[0] != '/' && getcwd(cwd, sizeof cwd) ? std::string(cwd) + "/" + p : p;
}

// iSekur won't run with administrator rights: it talks to strangers all day (IRC servers, links, files, plugins, the
// webchat) and anything that goes wrong in it would have the whole machine. Windows (Cygwin): the elevated
// Administrators group (544) or SYSTEM, which a plain admin user's token doesn't carry
static bool privileged() {
    if (getuid() == 0 || geteuid() == 0) return true;
#ifdef __CYGWIN__
    if (getuid() == 18) return true;
    gid_t g[256];
    int n = getgroups(256, g);
    for (int i = 0; i < n; i++)
        if (g[i] == 544) return true;
#endif
    return false;
}

static int refuse_privileged() {
    bool win =
#ifdef __CYGWIN__
        true;
#else
        false;
#endif
    const char *nc = getenv("NO_COLOR"), *term = getenv("TERM");
    bool color = isatty(2) && !(nc && *nc) && !(term && !strcmp(term, "dumb"));  // like --version
    auto c = [&](const char* code) { return color ? code : ""; };
    const char *R = c("\033[0m"), *title = c("\033[1;31m"), *head = c("\033[1;33m"), *ok = c("\033[1;32m"), *cmd = c("\033[36m");
    const char* via = getenv("SUDO_USER") ? getenv("SUDO_USER") : getenv("DOAS_USER") ? getenv("DOAS_USER") : nullptr;
    fprintf(stderr,
            "\n%siSekur won't run as root (or as an administrator).%s\n\n"
            "%sWhy:%s iSekur connects to servers and people you don't control, downloads files and themes, runs plugins and can\n"
            "serve a webchat. Everything it does would run with full rights over the whole machine, so one bug, one hostile\n"
            "server or a malicious plugin or link could read or change any file, any user's, install software or take the\n"
            "system over. As a normal user, the worst it can reach is that user's own files.\n\n"
            "%sWhat to do:%s run it as your normal user, without %ssudo%s or %sdoas%s%s.\n",
            title, R, head, R, ok, R, cmd, R, cmd, R, win ? " (not from a window opened with \"Run as administrator\")" : "");
    if (via) fprintf(stderr, "You started it with sudo/doas from %s: just run %sisekur%s as %s.\n", via, cmd, R, via);
    else if (!win) fprintf(stderr, "Logged in as root on purpose? Make a user for it (%sadduser isekur%s) and log in as that user: %ssu - isekur%s\n", cmd, R, cmd, R);
    fputs("\n", stderr);
    return 1;
}

int main(int argc, char** argv) {
    setlocale(LC_ALL, "");
    signal(SIGPIPE, SIG_IGN);
    bool daemon = false, attach = false, list = false, bnc_mode = false, check = false, resume = false;  // resume: /restart's, already in the background
    bool foreground = false, stop = false, no_bnc = false, tls_all = false;
    int web_flag = -1;  // --web / --no-web; -1 = [web] autostart decides
    std::vector<IrcTarget> targets;  // -s and irc:// addresses: connected for this run, not saved
    std::vector<std::string> join_chans;
    Core c;
    auto bad = [](const std::string& m) { fprintf(stderr, "isekur: %s\n", m.c_str()); return 2; };
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a.rfind("--config=", 0) == 0 && a.size() > 9) c.cfg_path = a.substr(9);
        else if ((a == "-c" || a == "--config") && i + 1 < argc) c.cfg_path = argv[++i];
        else if (a == "-s" || a == "--server") {
            IrcTarget t;
            if (i + 1 >= argc || !parse_irc_target(argv[i + 1], t)) return bad(a + " takes host[:port] or an irc:// or ircs:// address");
            targets.push_back(t), i++;
        }
        else if (a == "-j" || a == "--join") {
            IrcTarget t;
            if (i + 1 >= argc || !parse_irc_target(std::string("irc://x/") + argv[i + 1], t) || t.chans.empty()) return bad(a + " takes channels, like #iSekur,#help");
            join_chans.insert(join_chans.end(), t.chans.begin(), t.chans.end()), i++;
        }
        else if (a == "--tls") tls_all = true;
        else if (a.find("://") != std::string::npos) {  // irc://irc.sekurnet.org/#iSekur
            IrcTarget t;
            if (!parse_irc_target(a, t)) return bad("not an irc:// or ircs:// address: " + a);
            targets.push_back(t);
        }
        else if (a == "-f" || a == "--foreground") foreground = daemon = true;
        else if (a == "--stop") stop = true;
        else if (a == "--no-bnc") no_bnc = true;
        else if (a == "--print-config") { fputs(fresh_config().c_str(), stdout); return 0; }
        else if (a == "-h" || a == "--help") return usage(true);
        else if (a == "-d" || a == "--daemon") daemon = true;
        else if (a == "-a" || a == "--attach") attach = true;
        else if (a == "-l" || a == "--list") list = true;
        else if (a == "--bnc") bnc_mode = daemon = true;
        else if (a == "--web") web_flag = 1;
        else if (a == "--no-web") web_flag = 0;
        else if (a == "--safe") c.safe = true;
        else if (a == "--noautoconnect") c.no_autoconnect = true;
        else if (a == "--resume") resume = true;  // not in --help: only /restart passes it
        else if (a == "--hash-password") return hash_pw_cmd();
        else if (a == "--check") check = true;
        else if (a == "-v" || a == "--version") {
            const char *nc = getenv("NO_COLOR"), *term = getenv("TERM"), *ct = getenv("COLORTERM");
            bool color = isatty(1) && !(nc && *nc) && !(term && !strcmp(term, "dumb")), tc = ct && (!strcmp(ct, "truecolor") || !strcmp(ct, "24bit"));
            fputs(version_screen(color, tc).c_str(), stdout);
            return 0;
        }
        else return usage(false);
    }
    if (!join_chans.empty() || tls_all) {
        if (targets.empty()) return bad(std::string(tls_all ? "--tls" : "-j") + " goes with a server: -s host or an irc:// address");
        if (!join_chans.empty()) targets.back().chans.insert(targets.back().chans.end(), join_chans.begin(), join_chans.end());
        if (tls_all) for (auto& t : targets) t.tls = true;
    }
    if (bnc_mode && no_bnc) return bad("--bnc and --no-bnc don't go together");
    bool own_cfg = !c.cfg_path.empty();
    if (c.cfg_path.empty()) c.cfg_path = default_config_path();
    if (check) {  // the config's problems, without starting
        auto p = conf_check(c.cfg_path);
        for (auto& l : p) printf("%s: %s\n", c.cfg_path.c_str(), l.c_str());
        if (p.empty()) printf("%s: no problems found\n", c.cfg_path.c_str());
        return p.empty() ? 0 : 1;
    }
    if (list) {  // the default config's folder, and -c's
        auto dir = [](const std::string& p) { return p.find('/') == std::string::npos ? std::string(".") : p.substr(0, p.rfind('/')); };
        return list_main({dir(default_config_path()), dir(c.cfg_path)}, default_config_path());
    }
    std::string how = std::string("isekur --attach") + (own_cfg ? " -c " + c.cfg_path : "");
    std::string sock = sock_path_for(c.cfg_path);
    if (stop) return stop_main(sock);  // (allowed as root too: to end one an older version left running)
    if (privileged()) return refuse_privileged();
    // --attach with nothing running starts one, like plain isekur, and says it's new (below)

    // One iSekur per config (a second one would join the same channels
    // twice): starting it again attaches to the one that runs.
    Session ses;
    std::string err;
    int ls = ses.listen(sock, err);
    if (ls < 0 && daemon) {
        fprintf(stderr, "iSekur is already running with %s. Attach to it: %s\n", c.cfg_path.c_str(), how.c_str());
        return 1;
    }
    if (ls < 0 && (c.safe || c.no_autoconnect || !targets.empty())) {  // attaching would look like they worked
        fprintf(stderr, "iSekur is already running with %s, so --safe, --noautoconnect and servers on the command line can't apply.\n"
                        "Attach to it (%s) and use /server, or isekur --stop and start it again with them.\n", c.cfg_path.c_str(), how.c_str());
        return 1;
    }
    if (ls < 0) return attach_main(sock, how);
    if (bnc_mode) {  // say what's missing here, not in the log once in the background
        Ini pre;
        ini_load(c.cfg_path, pre);
        if (ini_get(pre, "bnc", "user").empty() || ini_get(pre, "bnc", "password_hash").rfind("pbkdf2$", 0) != 0) {
            fprintf(stderr, "--bnc needs [bnc] user and password_hash in %s (isekur --hash-password makes one,\n"
                            "or /set bnc.user and /bnc password in iSekur)\n", c.cfg_path.c_str());
            return 1;
        }
    }
    // Like tmux: the IRC side runs in the background from the start and this
    // process lends it the terminal, so detaching (Alt+D, a closed window, a
    // dropped SSH) only ends this side. Without the socket (`local`), the
    // terminal is driven here and there is no detaching.
    std::string log = cfg_side(c.cfg_path, "log");  // isekur.conf: isekur.log
    bool local = !daemon && ls == 0;
    if (!local && !resume && !foreground) {
        int d = daemonize(log, !daemon);
        if (d < 0) { perror("fork"); return 1; }
        if (d == 0) return attach_main(sock, how);
    }
    if (!local) signal(SIGHUP, SIG_IGN);
    c.run_log_on = g_run_log = !local;  // stderr is the log file, or the service manager's with --foreground
    crash_dumps(cfg_side(c.cfg_path, "crash"));
    signal(SIGTERM, [](int sig) { g_term = sig; });
    signal(SIGINT, [](int sig) { g_term = sig; });

    ses.stop_auth = [&](const std::string* pw) -> std::string {  // isekur --stop: with a lock password, it asks for it too
        if (!c.lock_on()) return "";
        return pw ? c.lock_try(*pw, "") : "?";
    };
    c.daemon = !local && !ses.listening();  // the webchat is the only way back in
    c.self = find_self(argv[0]);
    c.run_log(std::string(resume ? "Restarted: " : "Started: ") + version_string() + ", pid " + std::to_string(getpid()) + ", " +
              (bnc_mode ? "--bnc" : foreground ? "--foreground" : daemon ? "--daemon" : "in the background") + ", config " + c.cfg_path);
    c.load_config();
    Buffer* home = c.bufs.front().get();
    if (resume) {  // /restart ran us: say which build we are, and which one it was
        const char* was = getenv("ISEKUR_WAS");
        std::string now = version_string();
        c.info_note(home, was && *was && was != now ? "Restarted: " + std::string(was) + " \u2192 " + now : "Restarted: " + now);
    }
    unsetenv("ISEKUR_WAS");  // /exec would inherit it
    if (ls == 0) c.print(home, LK::ERROR, "Detaching is not available: " + err);
    if (attach && !daemon)
        c.print(home, LK::INFO, "\x03" "01,08" "\x02" " NEW SESSION " "\x0f" " Nothing was running to attach to: this is a fresh start, not a recovered session");
    Web web(c);
    // --daemon always starts the webchat; it can also be attached from a terminal
    bool web_on = bnc_mode ? web_flag == 1 : daemon || (web_flag < 0 ? Web::autostart(c.cfg) : web_flag == 1);
    if (web_on) {
        if (!web.start(err)) {
            c.print(home, LK::ERROR, "Webchat not started: " + err);
            if (c.daemon && !bnc_mode) { c.run_log("Stopped: --daemon needs the webchat"); return 1; }
        } else c.info_note(home, "Webchat on " + web.url), c.run_log("Webchat on " + web.url);
    } else if (!bnc_mode) c.info_note(home, "Webchat off: /web start, or /set web.autostart on");
    c.web_url = web.url;
    Bnc bnc(c);
    if (bnc_mode || (!no_bnc && Bnc::autostart(c.cfg))) {
        if (!bnc.start(err)) {
            c.print(home, LK::ERROR, "BNC not started: " + err);
            if (bnc_mode) { c.run_log("Stopped: --bnc needs the BNC"); return 1; }
        } else c.info_note(home, "BNC on " + bnc.url), c.run_log("BNC on " + bnc.url);
    } else c.info_note(home, "BNC off: /bnc start, or /set bnc.autostart on");
    for (auto& t : targets) {  // for this run only: /server without -save
        int port = t.port.empty() ? (t.tls ? 6697 : 6667) : atoi(t.port.c_str());
        Server* sv = nullptr;  // already one of the config's: that one, not a second connection to the same server
        for (auto& x : c.servers)
            if (x->cfg.host == t.host && x->cfg.port == port && x->cfg.tls == t.tls) { sv = x.get(); break; }
        std::string args = t.host + (t.port.empty() ? "" : " " + t.port) + (t.tls ? " -tls" : "");
        if (!sv) {
            c.exec(home, "/server " + args);
            for (auto& x : c.servers) if (x->cfg.name == new_server_name(args)) sv = x.get();
        } else if (sv->conn.st == Conn::NONE) c.exec(home, "/connect " + sv->cfg.name);
        if (!sv) continue;
        for (auto& ch : t.chans)  // read at registration, which no pass of the loop has reached yet
            if (std::none_of(sv->cfg.autojoin.begin(), sv->cfg.autojoin.end(), [&](const std::string& e) { return irc_lower(split(e, ' ')[0]) == irc_lower(ch); }))
                sv->cfg.autojoin.push_back(ch);
    }
    c.fifo_open();  // [general] fifo: a named pipe (not on native Windows)
    c.listener = [&](Ev e, Buffer* b, const Line* l) { web.on_event(e, b, l); };
    c.radio_sink = [&](const char* d, size_t n) { web.radio_data(d, n); };

    Tui tui(c);
    tui.remote = getenv("SSH_CONNECTION") || getenv("SSH_TTY");
    if (local && !tui.init(err)) { fprintf(stderr, "terminal: %s\n", err.c_str()); return 1; }
    c.tty = local;
    if (local && c.lock_on()) c.set_lock(true, false);  // just the password: the screensaver waits for its idle time
    bool hinted = false;
    time_t tty_on = 0, tty_off = 0;  // the terminal's last attach and detach

    // banner_anim: a light sweeps the banner (home's first 6 lines) once, ~1.2s,
    // when a terminal first shows it (usually an attach a moment after start); not in banner_mono
    long long anim0 = 0, screen_drawn = 0;
    bool anim_due = c.opt_on(nullptr, "banner_anim", true) && !c.opt_on(nullptr, "banner_mono", false);
    bool ss_resume = false;  // locked under a screensaver when the last terminal or webchat left
    time_t last_sec = 0;
    std::vector<pollfd> fds;
    std::vector<Server*> polled;
    // nothing in a stage may take iSekur down (and every IRC connection with it): an exception is said in the console
    auto guard = [&](const char* stage, auto&& fn) {
        crumb_stage(stage);
        try { fn(); } catch (const std::exception& e) { c.print(home, LK::ERROR, std::string("Internal error in ") + stage + ": " + e.what()); }
    };
    Probe probe;
    probe.path = c.cfg_path.substr(0, c.cfg_path.rfind('/') + 1) + "slow.log";
    long long drawn = 0;  // the last frame (ms): while a backlog drains, ~30 frames a second, a key's at once
    while (!c.quit && !g_term) {
        probe.start();
        fds.clear(), polled.clear();
        if (c.tty) {
            int tty = -1, rsz = -1;
            tui.fds(tty, rsz);
            fds.push_back({tty, POLLIN, 0});
            fds.push_back({rsz, POLLIN, 0});
        }
        size_t srv0 = fds.size();
        for (auto& s : c.servers)
            if (s->conn.fd >= 0) fds.push_back({s->conn.fd, s->conn.events(), 0}), polled.push_back(s.get());
        web.add_fds(fds);
        bnc.add_fds(fds);
        ses.add_fds(fds);
        size_t fifo0 = fds.size();
        if (c.fifo_fd >= 0) fds.push_back({c.fifo_fd, POLLIN, 0});
        size_t job0 = fds.size();
        for (auto& j : c.jobs)
            if (j.fd >= 0) fds.push_back({j.fd, POLLIN, 0});
        size_t dcc0 = fds.size();
        for (auto& d : c.dccs)
            if (d->conn.fd >= 0) fds.push_back({d->conn.fd, d->conn.events(), 0});
            else if (d->lfd >= 0) fds.push_back({d->lfd, POLLIN, 0});
        size_t radio0 = fds.size();
        c.radio_fds(fds);

        Buffer* about = c.about_tab();
        bool typing = c.tty && now_ms() < c.typing_until;  // a line is typing itself out: redraw ~30 times a second
        int wait = c.drain();
        if (anim0 || typing || (c.tty && c.lock_anim)) wait = std::min(wait, 33);
        if (c.tty && now_ms() < tui.ts_anim_until) wait = std::min(wait, 33), c.dirty = true;  // timestamp_hover: a time fading
        if (!c.screen_by.empty()) wait = std::min(wait, 1000 / c.screen_fps);
        if (c.tty && c.popup.until) wait = std::min(wait, (int)std::max(0LL, c.popup.until - now_ms()));
        if (c.flash_until) wait = std::min(wait, (int)std::max(0LL, c.flash_until - now_ms()));
        if (c.radio_on() || !c.radio.dying.empty()) wait = std::min(wait, 1000);  // its timeouts and restarts
        bool reels = c.tty && c.pwin.open && c.pwin.reels == 1;  // a plugin window's cassette turns in the terminal: ~8 frames a second
        if (reels) wait = std::min(wait, 120);
        if (c.tty && tui.in_selecting) wait = std::min(wait, 40);  // a drag over the input line held at an edge scrolls it
        if (int bw = c.tty ? tui.blink_wait() : -1; bw >= 0) wait = std::min(wait, bw);  // a blinking cursor: wake for its next flip
        if (about) {  // ~30 frames a second while the light sweeps or a line types, else asleep until the next sweep
            long long ph = (now_ms() - c.about_t0) % 3500;
            wait = std::min(wait, ph < 1200 || !c.about_typed.empty() ? 33 : (int)(3500 - ph));
        }
        bool behind = std::any_of(c.servers.begin(), c.servers.end(), [](auto& s) { return Core::rx_backlog(s.get()); });
        if (behind) wait = 0;  // lines left from the last pass: no poll() wakes us for them
        probe.lap("before the wait");
        if (wait_fds(fds, wait) < 0 && errno != EINTR) { c.run_log(std::string("Stopped: waiting for input failed: ") + strerror(errno)); break; }
        probe.skip();
        if (typing || reels) c.dirty = true;
        if (c.tty && tui.blink_flipped()) c.dirty = true;
        if (c.tty && tui.in_selecting) tui.input_edge();
        if (c.popup.until && now_ms() >= c.popup.until) c.popup = {}, c.dirty = true;
        if (c.flash_until && now_ms() >= c.flash_until) c.flash.clear(), c.flash_until = 0, c.dirty = true;
        guard("DCC", [&] { c.dccs_poll(fds, dcc0); });
        probe.lap("DCC");
        // servers first: their handlers never delete servers, so `polled` stays valid.
        // 8ms of lines a pass, all servers together: a burst can't keep the keys below waiting (Core::on_readable)
        crumb_stage("IRC servers");
        long long until = now_ms() + 8;
        for (size_t i = 0; i < polled.size(); i++)
            if (fds[srv0 + i].revents || Core::rx_backlog(polled[i])) c.on_readable(polled[i], fds[srv0 + i].revents, until);
        probe.lap("IRC servers");
        // the attach process quit (closed window, dropped SSH) or the terminal hung up
        bool hung = !local && (ses.lost || (c.tty && (fds[0].revents & (POLLHUP | POLLERR))));
        bool keys = c.tty && !hung && (fds[0].revents || fds[1].revents);
        if (keys) guard("keyboard input", [&] { tui.on_readable(); });
        probe.lap("keyboard input");
        crumb_stage("webchat"), web.process(fds);
        probe.lap("webchat");
        crumb_stage("BNC"), bnc.process(fds);
        probe.lap("BNC");
        guard("FIFO", [&] { c.fifo_poll(fds, fifo0); });
        guard("/exec", [&] { c.jobs_poll(fds, job0); });
        guard("radio", [&] { c.radio_poll(fds, radio0); });
        probe.lap("FIFO, /exec");
        crumb_stage("session");
        int t = ses.process(fds, c.tty);
        if (ses.stopped && !g_term) c.print(home, LK::INFO, "\u25a0 Stopped by isekur --stop"), g_term = -1;
        // the audit lines: who attached from where, for how long, and who was turned away
        if (!ses.refused.empty())
            c.print(home, LK::ERROR, "\u2715 Refused attach: " + ses.refused + ", a terminal is already attached"), ses.refused.clear();
        if (c.detach_req && local) c.print(c.active, LK::ERROR, "Detaching is not available: " + err);
        else if (c.tty && (hung || c.detach_req)) {
            tui.shutdown();
            ses.release('D');
            c.tty = false, c.popup_out.clear();
            tty_off = time(nullptr);
            crumb("tty", hung ? "gone" : "detach");
            std::string msg = std::string(hung ? "\u25c0 Terminal gone: " : "\u25c0 Detached: ") + ses.who + ", attached " +
                              fmt_dur((long)(tty_off - tty_on)) + "; " + how + " brings it back";
            c.print(home, LK::INFO, msg), c.run_log(msg.substr(msg.find(' ') + 1));
        }
        c.detach_req = false;
        if (t >= 0) {
            tui.remote = ses.who.find(" (ssh)") != std::string::npos;
            if (!tui.init(err, t)) {
                c.print(home, LK::ERROR, "Attach failed: " + err), ses.release('F');
            }
            else {
                c.tty = c.dirty = true;
                crumb("tty", "attach");
                tty_on = time(nullptr);
                const passwd* pw = getpwuid(geteuid());  // always us: the socket takes no one else
                std::string msg = "Attached: " + std::string(pw ? pw->pw_name : "?") + ", " + ses.who +
                                  (tty_off ? ", after " + fmt_dur((long)(tty_on - tty_off)) + " away" : "");
                c.print(home, LK::INFO, "\u25b6 " + msg), c.run_log(msg);
                if (c.lock_on()) c.set_lock(true, false);  // every attach asks again (the webchat too)
                if (!hinted) c.print(home, LK::INFO, "Alt+D (Option+D on a Mac) or /detach leaves iSekur running in the background"), hinted = true;
            }
        }
        crumb_stage("webchat out"), web.flush();
        if (c.web_req != Core::WebReq::NONE) {
            Buffer* to = c.index_of(c.web_req_buf) >= 0 ? c.web_req_buf : c.bufs.front().get();
            if (c.web_req == Core::WebReq::RESTART && web.running()) web.stop(), c.web_req = Core::WebReq::START;
            if (c.web_req == Core::WebReq::STOP && web.running()) {
                web.stop();
                c.info_note(to, "Webchat stopped"), c.run_log("Webchat stopped");
            } else if (c.web_req == Core::WebReq::STOP) {
                c.info_note(to, "Webchat is not running");
            } else if (web.running()) {
                c.info_note(to, "Webchat already on " + web.url);
            } else if (!web.start(err)) {
                c.print(to, LK::ERROR, "Webchat not started: " + err);
            } else {
                c.info_note(to, "Webchat on " + web.url), c.run_log("Webchat on " + web.url);
            }
            c.web_req = Core::WebReq::NONE, c.web_url = web.url;
        }
        if (c.bnc_req != Core::BncReq::NONE) {
            Buffer* to = c.index_of(c.bnc_req_buf) >= 0 ? c.bnc_req_buf : c.bufs.front().get();
            auto rq = c.bnc_req;
            c.bnc_req = Core::BncReq::NONE;
            if (rq == Core::BncReq::RESTART && bnc.running()) bnc.stop(), rq = Core::BncReq::START;
            if (rq == Core::BncReq::STATUS)
                for (auto& l : bnc.status()) c.info_note(to, l);
            else if (rq == Core::BncReq::STOP && bnc.running()) bnc.stop(), c.info_note(to, "BNC stopped"), c.run_log("BNC stopped");
            else if (rq == Core::BncReq::STOP) c.info_note(to, "BNC is not running");
            else if (bnc.running()) c.info_note(to, "BNC already on " + bnc.url);
            else if (!bnc.start(err)) c.print(to, LK::ERROR, "BNC not started: " + err);
            else c.info_note(to, "BNC on " + bnc.url), c.run_log("BNC on " + bnc.url);
        }
        guard("what plugins asked for", [&] { c.plugins_later(); });
        c.drain();

        time_t now = time(nullptr);
        c.set_attached(c.tty || web.attached() || bnc.attached());
        c.web_up = web.attached();
        if (bool ui = c.tty || c.web_up; ui != c.ui_on) {  // someone sits down: idle starts over; nobody left: no screensaver
            c.ui_on = ui;
            if (ui) c.active_at = now;
            else ss_resume = c.locked && !c.screen_by.empty(), c.screen_end();
            // back to the screensaver nobody was left to see: the plugin starts one again under the box (its on_lock)
            if (ui && std::exchange(ss_resume, false) && c.locked) c.plugin_emit("lock", nullptr, "");
        }
        probe.lap("session, webchat out, requests");
        if (now != last_sec) last_sec = now, c.dirty = true, guard("the clock tick", [&] { c.tick(now); });  // status bar clock, uptime seconds; pings, reconnects, away: all by the second
        probe.lap("the clock tick (plugins)");
        if (anim_due && c.tty && !c.locked) anim_due = false, anim0 = home->lines.size() >= 6 ? now_ms() : 0;
        if (!c.screen_by.empty() && c.tty && now_ms() - screen_drawn >= 1000 / c.screen_fps) screen_drawn = now_ms(), c.dirty = true;
        if (c.lock_anim) {  // the lock screen's animations: 900ms at most (tui.cpp draw_lock)
            if (now_ms() - c.lock_anim_at < 900) c.dirty = true;
            else c.lock_anim = 0, c.dirty = true;
        }
        if (anim0) {
            double t = (now_ms() - anim0) / 1200.0;  // 0..1 over the sweep
            bool done = t >= 1 || !c.tty || home->lines.size() < 6;
            auto art = banner_lines(c.theme, false, done ? -99 : -10 + t * 64);
            for (size_t i = 0; i < 6 && i < home->lines.size(); i++) home->lines[i].text = art[i];
            if (done) anim0 = 0;
            c.dirty = true;
        }
        about = c.about_tab();  // again: what ran since may have closed it (/close, Ctrl+W, the webchat) or emptied it (/clear)
        if (about && !c.about_typed.empty()) {  // type the lines out in turn, ~30 a second, a ▌ cursor ahead
            long long t = now_ms() - c.about_t0 - 400;  // after the first sweep has started
            bool all = true;
            for (int idx : c.about_typed) {
                if (idx >= (int)about->lines.size() || idx >= (int)c.about_full.size()) continue;
                const std::string& full = c.about_full[(size_t)idx];
                size_t len = mirc_strip(full).size(), n = t <= 0 ? 0 : (size_t)(t / 33);  // ponytail: byte length, the typed lines are ASCII
                std::string want = n >= len ? full : mirc_prefix(full, n) + "\x0f\u258C";
                if (about->lines[(size_t)idx].text != want) about->lines[(size_t)idx].text = want, c.dirty = true;
                if (n < len) { all = false; break; }  // the next line waits for this one
                t -= (long long)len * 33 + 300;
            }
            if (all) c.about_typed.clear();
        }
        if (about) {  // the light crosses the banner every 3.5s, for as long as the tab is shown
            long long ph = (now_ms() - c.about_t0) % 3500;
            static bool lit = false;
            if (ph < 1200 || lit) {
                auto art = banner_lines(c.theme, false, ph < 1200 ? -10 + ph / 1200.0 * 64 : -99);
                for (size_t i = 0; i < 6; i++) about->lines[i].text = art[i];
                lit = ph < 1200, c.dirty = true;
            }
        }
        probe.lap("animations");
        behind = std::any_of(c.servers.begin(), c.servers.end(), [](auto& s) { return Core::rx_backlog(s.get()); });
        if (c.tty && c.dirty && (keys || !behind || now_ms() - drawn >= 33)) drawn = now_ms(), guard("drawing", [&] { tui.draw(); });
        probe.lap("drawing");
        probe.end();
    }

    c.run_log(c.restart ? "Restarting: /restart" : g_term == -1 ? "Stopped: isekur --stop" : g_term == SIGTERM ? "Stopped: SIGTERM"
              : g_term == SIGINT ? "Stopped: SIGINT" : c.quit ? "Stopped: /exit" : "");
    // flush QUITs for up to a second
    for (auto& s : c.servers)
        if (s->state != SS::DISCONNECTED && !s->user_quit) s->send_now("QUIT :" + (c.quit_msg.empty() ? c.bye(s.get(), "quit_message") : c.quit_msg));
    long long until = now_ms() + 1000;
    while (now_ms() < until) {
        fds.clear(), polled.clear();
        for (auto& s : c.servers)
            if (s->conn.st == Conn::OPEN && !s->conn.out.empty())
                fds.push_back({s->conn.fd, POLLOUT, 0}), polled.push_back(s.get());
        if (fds.empty()) break;
        poll(fds.data(), (nfds_t)fds.size(), 100);
        for (size_t i = 0; i < polled.size(); i++)
            if (fds[i].revents) polled[i]->conn.pump(fds[i].revents, polled[i]->inbuf);
    }
    c.radio_stop();  // its ffmpeg and player go with us
    c.save_history();
    for (auto& b : c.bufs) c.log_close(b.get());
    c.fifo_close();
    if (c.tty) tui.shutdown();
    ses.close();  // the socket first: an attach client told 'R' waits for the new iSekur's, not this one's
    ses.release(c.restart ? 'R' : 'Q');
    if (c.restart) {  // /restart: the same command line, minus --attach (a fresh start isn't one), the one-run --safe and
        // --noautoconnect, and an older --resume, plus --resume
        std::vector<std::string> args{argv[0]};
        for (int i = 1; i < argc; i++)
            if (std::string a = argv[i]; a != "-a" && a != "--attach" && a != "--resume" && a != "--safe" && a != "--noautoconnect") args.push_back(a);
        args.push_back("--resume");
        std::vector<char*> av;
        for (auto& a : args) av.push_back(&a[0]);
        av.push_back(nullptr);
        setenv("ISEKUR_WAS", version_string().c_str(), 1);
        long mx = sysconf(_SC_OPEN_MAX);
        for (int fd = 3; fd < (mx < 0 || mx > 65536 ? 65536 : mx); fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);  // the webchat's and BNC's ports, DCC, shells: the new one binds its own (close-on-exec, not close(): on macOS closing what
        // the system frameworks hold kills the process)
        execv(c.self.c_str(), av.data());
        std::string e = "Stopped: /restart can't run " + c.self + ": " + strerror(errno);
        if (c.run_log_on) c.run_log(e);
        else fprintf(stderr, "%s\n", e.c_str());  // the terminal was ours
        return 1;
    }
    return 0;
}
