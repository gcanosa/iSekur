// New versions of iSekur itself: the daily check (check_updates) and /update. Both read the build.txt that .github/workflows/release.yml
// puts next to the packages, in the latest release or, with update_channel = nightly, in the one replaced every night:
//   v0.6.3-34-g705cbbb                               the build, as git describe names it (a release: v0.6.4)
//   <sha256>  isekur-nightly-0.6.3-34-linux-x86_64.tar.gz    and the packages (a release: isekur-0.6.4-..., 0.6.3: no version at all)
#include <fcntl.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <regex>
#include <sstream>
#include <thread>
#include <utility>

#include "core.h"
#include "version.h"  // ISEKUR_BUILD

struct UpdateJob {  // on a thread; `done` publishes what it found
    bool nightly = false, yes = false;    // yes: /update -y, go back to the last release from a newer build
    int buf = 0;                          // /update's tab; 0: the daily check, which only tells
    std::string url, have, prefix, how;   // have: the version there is already; prefix: where to install; how: what to type instead
    std::string build, err;
    bool installed = false, back = false;  // back: this build is newer than the last release, and there is a way back to it
    std::atomic<bool> done{false};
};

std::string build_version(const std::string& build) {
    static const std::regex re("v([0-9]+(\\.[0-9]+)*(-[0-9]+)?)(-g[0-9a-f]+)?(-dirty)?");
    std::smatch m;
    return build.size() < 80 && std::regex_match(build, m, re) ? m[1].str() : "";
}

// what a build that isn't a release calls itself: made by release.yml's nightly, or by you from a newer source
std::string build_label(const std::string& build, bool nightly) {
    return build_version(build).find('-') == std::string::npos ? "" : nightly ? "NIGHTLY" : "DEV";
}
std::string build_label() { return build_label(ISEKUR_BUILD, ISEKUR_NIGHTLY); }

// this iSekur's own; built with no git around (the source package) it only knows the release
std::string own_version() {
    std::string v = build_version(ISEKUR_BUILD);
    return v.empty() ? ISEKUR_VERSION : v;
}

// what GitHub calls a build: a nightly's commit, a release's tag
static std::string build_ref(const std::string& build) {
    size_t g = build.find("-g");
    return g == std::string::npos ? build : build.substr(g + 2, build.find('-', g + 2) - g - 2);
}

std::string update_system() {
#ifdef __CYGWIN__
    return "windows-x86_64";
#else
    utsname u{};
    if (uname(&u) == 0) {
        std::string s = u.sysname, m = u.machine;
#ifdef __GLIBC__
        const std::string libc = "linux-";
#else
        const std::string libc = "alpine-";  // musl
#endif
        if (s == "Darwin" && (m == "arm64" || m == "x86_64")) return "macos-" + m;
        if (s == "Linux" && (m == "x86_64" || m == "aarch64")) return libc + (m == "x86_64" ? m : "arm64");
    }
    return "";
#endif
}

// this system's package in build.txt's list, without its .tar.gz (the folder inside has that name too), and its sha256: "" when there is none
#ifdef __CYGWIN__
static const std::string PKG_EXT = ".zip";
#else
static const std::string PKG_EXT = ".tar.gz";
#endif
static std::string package_in(const std::string& list, std::string& sum) {
    const std::string end = "-" + update_system() + PKG_EXT;
    std::istringstream in(list);
    for (std::string name; in >> sum >> name;)
        if (sum.size() == 64 && name.rfind("isekur", 0) == 0 && name.size() >= 6 + end.size() && name.compare(name.size() - end.size(), end.size(), end) == 0 &&
            name.find('/') == std::string::npos)
            return name.substr(0, name.size() - PKG_EXT.size());
    return "";
}

// the prefix /update can install a package in: iSekur runs as <prefix>/bin/isekur, one of the two install.sh knows, and you can write there
// (iSekur never runs as root, so /usr/local is rarely one). Else "", and how says what to type ({pkg}: the package, {tag}: the release, once build.txt has named them)
static std::string update_prefix(const std::string& self, const std::string& url, bool nightly, std::string& how) {
    std::error_code ec;
    std::string real = std::filesystem::canonical(self, ec).string(), sys = update_system();
    std::string dir = real.substr(0, real.rfind('/') + 1);
    // from the source a release is its tag, main is the newest code. Not fetch --tags: it fails once the nightly tag has moved
    const std::string get = nightly ? "git checkout main && git pull" : "git fetch origin tag {tag} && git checkout {tag}";
    if (real.find("/Cellar/") != std::string::npos) {
        how = !nightly ? "brew upgrade isekur" : "Homebrew only has the releases. For the nightly builds: brew uninstall isekur && " +
              (sys.empty() ? "build it from the source" : "curl -fL " + url + "{pkg}.tar.gz | tar xz && {pkg}/install.sh ~/.local");
        return "";
    }
    if (!dir.empty() && access((dir + "src/core.cpp").c_str(), F_OK) == 0) { how = get + " && make, in " + dir; return ""; }
#ifdef __CYGWIN__
    how = "download " + url + "{pkg}.zip and unpack it in place of this one, with iSekur closed";
    return "";
#endif
    if (sys.empty()) { how = "there is no package for this system: " + get + " && make && sudo make install, in your copy of the source (gmake on the BSDs)"; return ""; }
    const char* h = getenv("HOME");
    std::string home = h && *h ? std::filesystem::canonical(std::string(h) + "/.local", ec).string() : "";
    for (const std::string& p : {home, std::string("/usr/local")}) {
        if (p.empty() || real != p + "/bin/isekur") continue;
        bool can = true;
        for (const char* d : {"/bin", "/share/isekur", "/share/isekur/themes"}) can &= access((p + d).c_str(), W_OK) == 0 || (access((p + d).c_str(), F_OK) != 0 && access((p + "/share").c_str(), W_OK) == 0);
        if (can) return p;
    }
    how = "curl -fL " + url + "{pkg}.tar.gz | tar xz && sudo {pkg}/install.sh  (or {pkg}/install.sh ~/.local, with no sudo: from then on /update does it by itself)";
    return "";
}

// runs argv with no shell and no input: its exit code, what it printed in out
static int run(std::initializer_list<std::string> argv, std::string& out) {
    std::vector<char*> av;
    for (auto& a : argv) av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    int p[2], st = 0;
    out.clear();
    if (pipe(p) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int nul = ::open("/dev/null", O_RDONLY);
        dup2(nul, 0), dup2(p[1], 1), dup2(p[1], 2);
        for (int fd = 3; fd < 1024; fd++) ::close(fd);
        execvp(av[0], av.data());
        _exit(127);
    }
    ::close(p[1]);
    char b[4096];
    for (ssize_t n; pid > 0 && ((n = read(p[0], b, sizeof b)) > 0 || (n < 0 && errno == EINTR));)
        if (n > 0 && out.size() < 65536) out.append(b, (size_t)n);
    ::close(p[0]);
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// the package, checked against its sha256, unpacked beside the program and tried before anything is replaced: "" or what went wrong
static std::string install(const UpdateJob& j, const std::string& pkg, const std::string& sum) {
    std::string file = pkg + PKG_EXT, body, out, bin = j.prefix + "/bin/isekur";
    if (!catalog_fetch(j.url, file, 64 << 20, body, "ISEKUR_UPDATE_URL")) return body;
    if (sha256_of(body) != sum) return file + " is not the one build.txt lists (a new one may be going up right now): nothing was changed, try again in a few minutes";
    std::string dir = j.prefix + "/bin/.isekur-update-XXXXXX";
    if (!mkdtemp(&dir[0])) return "can't write in " + j.prefix + "/bin: " + strerror(errno);
    struct Gone { std::string d; ~Gone() { std::error_code ec; std::filesystem::remove_all(d, ec); } } gone{dir};
    std::ofstream(dir + "/p.tgz", std::ios::binary) << body;
    if (run({"tar", "-xzf", dir + "/p.tgz", "-C", dir}, out)) return "can't unpack " + file + ": " + out;
    // a library it needs isn't here, another libc...: found out now, not at the /restart
    std::string v = build_version(j.build), fresh = dir + "/" + pkg;
    if (run({fresh + "/isekur", "--version"}, out) || out.rfind("iSekur ", 0) != 0 || out.find(v) == std::string::npos)
        return "the new iSekur doesn't run here, so yours was left as it is: " + out.substr(0, 300);
    unlink((bin + ".old").c_str());
    if (link(bin.c_str(), (bin + ".old").c_str())) return "can't keep the old one as " + bin + ".old: " + strerror(errno);
    if (run({"sh", fresh + "/install.sh", j.prefix}, out)) return "install.sh: " + out;
    return "";
}

static void update_run(UpdateJob& j) {
    std::string txt;
    if (!catalog_fetch(j.url, "build.txt", 1 << 16, txt, "ISEKUR_UPDATE_URL")) { j.err = txt; return; }
    size_t nl = txt.find('\n');
    std::string v = build_version(j.build = txt.substr(0, nl));
    if (v.empty()) { j.build.clear(), j.err = j.url + "build.txt doesn't name a build"; return; }
    const bool newer = version_newer(v, j.have);
    if (!newer && (j.nightly || !version_newer(j.have, v))) return;
    std::string sum, pkg = nl == std::string::npos ? "" : package_in(txt.substr(nl), sum);
    const bool by_pkg = !j.prefix.empty() || j.how.find("{pkg}") != std::string::npos;
    if (newer && by_pkg && pkg.empty()) { j.err = "that build has no package for " + update_system(); return; }
    j.back = !newer && (!by_pkg || pkg.find(v) != std::string::npos);  // 0.6.3's package, with no version in its name, only knows /usr/local
    for (const auto& [k, to] : {std::pair<std::string, std::string>{"{pkg}", pkg}, {"{tag}", j.build}})
        for (size_t p; (p = j.how.find(k)) != std::string::npos;) j.how.replace(p, k.size(), to);
    if (j.prefix.empty() || !(newer || (j.back && j.yes))) return;
    j.err = install(j, pkg, sum);
    j.installed = j.err.empty();
}

void Core::update_start(Buffer* b, bool yes) {
    if (upd && upd->buf) { print(b, LK::INFO, "Still at it: one moment"); return; }
    auto j = std::make_shared<UpdateJob>();
    j->yes = yes, j->nightly = upd_nightly = opt(nullptr, "update_channel", "stable") == "nightly";
    j->url = catalog_base("ISEKUR_UPDATE_URL", "https://github.com/gcanosa/iSekur/releases/") + (j->nightly ? "download/nightly/" : "latest/download/");
    j->have = upd_got.empty() ? own_version() : upd_got;
    if (b) {
        j->buf = b->id, j->prefix = update_prefix(self, j->url, j->nightly, j->how);
        print(b, LK::INFO, std::string("Looking for a new ") + (j->nightly ? "nightly build" : "release") + "...");
    }
    upd = j;  // a daily check still running is dropped: this one says the same
    std::thread([j] {
        update_run(*j);
        j->done.store(true, std::memory_order_release);
    }).detach();
}

bool Core::nightly_offer() const {
    return !update_system().empty() && build_label().empty() && opt(nullptr, "update_channel", "stable") != "nightly";
}

void Core::update_done(const UpdateJob& j) {
    std::string v = build_version(j.build), mine = own_version(), what = j.nightly ? "nightly build" : "release";
    if (version_newer(v, mine) && v != update_ver) {
        update_ver = v;
        if (!j.buf) {
            std::string from = build_version(ISEKUR_BUILD).empty() ? "v" ISEKUR_VERSION : build_ref(ISEKUR_BUILD);
            info_note(nullptr, "\x02\u2191 A new " + what + " is available: iSekur " + v + "\x02 (you have " + mine + ")");
            print(nullptr, LK::INFO, "  \x02/update\x02 installs it, or says how \u00b7 What's new: https://github.com/gcanosa/iSekur/" +
                                         (j.nightly ? "compare/" + from + "..." + build_ref(j.build) : "releases/tag/" + j.build));
        }
        if (Buffer* a = find(nullptr, "*about")) if (a == active) about(nullptr);
        notify(Ev::UPDATE, nullptr);
    }
    if (!j.buf) return;
    Buffer* b = nullptr;  // its tab may be closed by now: the console
    for (auto& x : bufs) if (x->id == j.buf) b = x.get();
    if (!j.err.empty()) print(b, LK::ERROR, (v.empty() ? "Can't look for updates: " : "Can't update to iSekur " + v + ": ") + j.err);
    else if (j.installed) {
        upd_got = v;
        did(b, "iSekur " + v + " is installed: /restart starts it. The old one stays as isekur.old");
    } else if (!upd_got.empty() && !version_newer(v, upd_got)) print(b, LK::INFO, "iSekur " + upd_got + " is installed already: /restart starts it");
    else if (version_newer(v, mine)) print(b, LK::INFO, "iSekur " + v + " is out (you have " + mine + "). To update: " + j.how);
    else if (version_newer(mine, v)) print(b, LK::INFO, "You have iSekur " + mine + ", newer than the last " + what + " (" + v + ")" +
                                                          (j.back ? ". To go back to it now: " + (j.prefix.empty() ? j.how : "/update -y") + ". Or stay:" : ":") + " /update gets the next one once it's out");
    else print(b, LK::INFO, "You have the newest " + what + ": iSekur " + v + (nightly_offer() ? ". Want to test what's next? /set update_channel nightly" : ""));
}

void Core::check_update(time_t now) {
    if (upd && upd->done.load(std::memory_order_acquire)) update_done(*std::exchange(upd, nullptr));
    if (upd) return;
    if (bool n = opt(nullptr, "update_channel", "stable") == "nightly"; n != upd_nightly) {  // /set update_channel: what the other one had doesn't count, look again now
        upd_nightly = n, upd_at = 0;
        if (!update_ver.empty()) update_ver.clear(), notify(Ev::UPDATE, nullptr);
    }
    if (now < upd_at || !opt_on(nullptr, "check_updates", true)) return;
    upd_at = now + 86400;
    plugin_updates_check();
    theme_updates_check();
    update_start(nullptr);
}
