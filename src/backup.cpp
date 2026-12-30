// /backup and /restore: the config folder's state (settings, servers, passwords with their secret.key, plugins and their data,
// your themes, the BNC's certificate and MOTD) in one file, <config dir>/backups/<name>.isebak, sealed with a passphrase (scrypt +
// AES-256-GCM, the same as /e2e), so the passwords inside stay private on a USB stick.
//
//   "iSEBAK1"  salt(16)  nonce|ciphertext|tag
//
// The ciphertext holds records "<size>\t<path>\n<bytes>". Not compressed: a backup is a few KB to some tens of KB, and
// zlib would be one more dependency for that. Left out on purpose: logs, history, the webchat's logins (web.sessions) and
// its Face ID devices (web.passkeys: an old backup must not bring back a phone you removed).
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <openssl/rand.h>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include "core.h"
#include "plugin/internal.h"

static const char MAGIC[] = "iSEBAK1";  // 7 bytes
static const size_t HEAD = 7, SALT = 16;
static const size_t MAX_FILE = 64u << 20;  // a backup is a few KB: a bigger file is not one (and /dev/zero is no file to read)

static bool stem_ok(const std::string& s) {  // a backup's or theme's name: letters, digits, . _ - (never a path)
    if (s.empty() || s[0] == '.' || s.find("..") != std::string::npos) return false;
    for (unsigned char ch : s)
        if (!isalnum(ch) && ch != '_' && ch != '-' && ch != '.') return false;
    return true;
}

// the only files a backup holds, and so the only ones /restore writes (a crafted backup can't reach anything else)
bool backup_path_ok(const std::string& p) {
    if (p == "isekur.conf" || p == "secret.key" || p == "bnc.crt" || p == "bnc.key" || p == "bnc.motd") return true;
    auto ext = [&](const char* pre, const char* e) {
        size_t a = strlen(pre), n = strlen(e);
        return p.rfind(pre, 0) == 0 && p.size() > a + n && p.compare(p.size() - n, n, e) == 0 ? p.substr(a, p.size() - a - n) : std::string();
    };
    for (const char* e : {".lua", ".data"})
        if (std::string s = ext("plugins/", e); !s.empty()) return plugin_name_ok(s);
    if (std::string s = ext("themes/", ".theme"); !s.empty()) return stem_ok(s);
    return false;
}

std::string backup_pack(const std::vector<BackupFile>& files, const std::string& pass) {
    std::string body;
    for (auto& f : files) body += std::to_string(f.data.size()) + "\t" + f.path + "\n" + f.data;
    unsigned char r[SALT];
    if (RAND_bytes(r, sizeof r) != 1) return "";
    std::string salt((char*)r, sizeof r), key = e2e_key(pass, salt);
    if (key.empty()) return "";
    return MAGIC + salt + unb64(e2e_seal(key, body, MAGIC));  // the header is authenticated too
}

bool backup_unpack(const std::string& in, const std::string& pass, std::vector<BackupFile>& out, std::string& err) {
    out.clear();
    if (in.size() < HEAD + SALT + 28 || in.compare(0, HEAD, MAGIC) != 0) { err = "not an iSekur backup"; return false; }
    std::string key = e2e_key(pass, in.substr(HEAD, SALT)), body;
    if (key.empty() || !e2e_open(key, b64(in.substr(HEAD + SALT)), body, MAGIC)) {
        err = "wrong passphrase, or the file is damaged";
        return false;
    }
    for (size_t at = 0; at < body.size();) {
        size_t tab = body.find('\t', at), nl = body.find('\n', at);
        if (tab == std::string::npos || nl == std::string::npos || tab >= nl || tab == at ||
            body.find_first_not_of("0123456789", at) != tab || tab - at > 12) { err = "the backup is damaged"; return false; }
        size_t sz = (size_t)strtoull(body.c_str() + at, nullptr, 10), data = nl + 1;
        if (sz > body.size() - data) { err = "the backup is damaged"; return false; }
        out.push_back({body.substr(tab + 1, nl - tab - 1), body.substr(data, sz)});
        at = data + sz;
    }
    return true;
}

// ---- the Core side ----------------------------------------------------------------------------
static bool slurp(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

static std::vector<std::string> ls(const std::string& dir) {  // the plain files in a folder, A-Z
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') out.push_back(e->d_name);
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// A file is written whole beside its target (put_tmp), then renamed over it (put_done): a full disk or a crash leaves the
// old one. A config or theme symlinked into a dotfiles repo stays a symlink, like write_file in config.cpp
static std::string real_path(const std::string& link) {
    char r[PATH_MAX];
    return realpath(link.c_str(), r) ? r : link;
}
static bool put_tmp(const std::string& path, const std::string& data, std::string& err) {  // 0600: there are passwords in it
    std::string tmp = real_path(path) + ".tmp";
    unlink(tmp.c_str());  // one a crash left: whatever its mode was
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (size_t at = 0; ok && at < data.size();) {
        ssize_t n = write(fd, data.data() + at, data.size() - at);
        if (n > 0) at += (size_t)n;
        else if (n == 0 || errno != EINTR) ok = false;
    }
    if (ok && fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP) ok = false;  // on the disk before the rename (some network folders can't)
    if (!ok) err = path + ": " + strerror(errno);
    if (fd >= 0 && close(fd) != 0 && ok) ok = false, err = path + ": " + strerror(errno);
    if (!ok && fd >= 0) unlink(tmp.c_str());
    return ok;
}
static bool put_done(const std::string& path, std::string& err) {
    std::string to = real_path(path), tmp = to + ".tmp";
    if (rename(tmp.c_str(), to.c_str()) == 0) return true;
    err = path + ": " + strerror(errno), unlink(tmp.c_str());
    return false;
}

// the warning /restore shows in the chat before it asks: the dialog's own lines say the same, in the box
static const char* const WIPE = "\xe2\x9a\xa0 /restore WIPES your current configuration (settings, servers, passwords, plugins, your themes) and replaces it with the backup's";

static std::string kb(size_t n) { return n < 1024 ? std::to_string(n) + " B" : std::to_string((n + 512) / 1024) + " KB"; }

static std::string mval(const std::string& man, const std::string& key) {  // MANIFEST's key=value line
    for (auto& l : split(man, '\n'))
        if (l.rfind(key + "=", 0) == 0) return l.substr(key.size() + 1);
    return "";
}

std::string Core::backups_dir() const { return cfg_path.substr(0, cfg_path.rfind('/') + 1) + "backups"; }

std::vector<BackupFile> Core::backup_files() const {  // what is on disk now (unsaved /set changes aren't)
    std::string dir = cfg_path.substr(0, cfg_path.rfind('/') + 1);
    std::vector<BackupFile> out;
    for (auto& p : plugins) plug::store_flush(p.get());  // what they changed in the last seconds is only in memory
    auto add = [&](const std::string& rel, const std::string& path) {
        if (std::string d; slurp(path, d)) out.push_back({rel, d});
    };
    add("isekur.conf", cfg_path);
    for (const char* f : {"secret.key", "bnc.crt", "bnc.key", "bnc.motd"}) add(f, dir + f);
    for (const char* sub : {"plugins", "themes"})
        for (auto& n : ls(dir + sub))
            if (backup_path_ok(std::string(sub) + "/" + n)) add(std::string(sub) + "/" + n, dir + sub + "/" + n);
    return out;
}

struct BakStat { size_t files = 0, size = 0; };
static bool make_backup(const Core& c, const std::string& path, const std::string& pass, BakStat& st, std::string& err) {
    auto files = c.backup_files();
    if (files.empty() || files[0].path != "isekur.conf") { err = "no config at " + c.cfg_path; return false; }
    char host[256] = "";
    gethostname(host, sizeof host - 1);
    st.files = files.size();
    files.insert(files.begin(), {"MANIFEST", "created=" + std::to_string((long long)time(nullptr)) + "\nhost=" + host + "\nversion=" + version_string() +
                                                 "\ndir=" + c.cfg_path.substr(0, c.cfg_path.rfind('/') + 1) + "\n"});
    std::string bytes = backup_pack(files, pass);
    if (bytes.empty()) { err = "couldn't lock the file (no random numbers, or not enough memory for the key)"; return false; }
    if (bytes.size() > MAX_FILE) { err = "it would be " + kb(bytes.size()) + ", more than /restore reads: is there a huge file in plugins/ or themes/?"; return false; }
    mkdir_p(path.substr(0, path.rfind('/')));
    if (access(path.c_str(), F_OK) == 0) { err = path + " is there already"; return false; }  // made while the passphrase was typed
    if (!put_tmp(path, bytes, err) || !put_done(path, err)) return false;
    st.size = bytes.size();
    return true;
}

static bool is_bak(const std::string& n) { return n.size() > 7 && n.compare(n.size() - 7, 7, ".isebak") == 0; }

std::vector<std::pair<std::string, std::string>> Core::backup_list() const {
    std::vector<std::tuple<time_t, std::string, std::string>> have;
    for (auto& n : ls(backups_dir()))
        if (struct stat sb; is_bak(n) && stat((backups_dir() + "/" + n).c_str(), &sb) == 0)
            have.push_back({sb.st_mtime, n.substr(0, n.size() - 7), kb((size_t)sb.st_size) + "  " + fmt_time(sb.st_mtime, "%Y-%m-%d %H:%M")});
    std::stable_sort(have.begin(), have.end(), [](auto& x, auto& y) { return std::get<0>(x) > std::get<0>(y); });
    std::vector<std::pair<std::string, std::string>> out;
    for (auto& [at, name, note] : have) out.push_back({name, note});
    return out;
}

// the names iSekur knows for a command's next word
std::vector<std::pair<std::string, std::string>> Core::arg_names(const Buffer* b, const std::string& cmd, const std::vector<std::string>& before) const {
    std::vector<std::pair<std::string, std::string>> out;
    const Server* s = b ? b->srv : nullptr;
    size_t n = before.size();
    std::string w = n ? irc_lower(before[0]) : "";
    auto is = [&](std::initializer_list<const char*> l) { return n == 1 && std::any_of(l.begin(), l.end(), [&](const char* x) { return w == x; }); };
    auto mine = [&](const char* key) { return s ? split(ini_get(cfg, "server." + s->cfg.name, key), ' ') : std::vector<std::string>(); };
    if (((cmd == "connect" || cmd == "servers") && !n) || (cmd == "server" && is({"del", "rename"})))
        for (auto& sv : servers) out.push_back({sv->cfg.name, sv->cfg.host + (sv->state == SS::CONNECTED ? "  (connected)" : "")});
    else if (cmd == "restore" && !n) out = backup_list();
    else if (cmd == "alias" && (!n || is({"del"}))) {
        if (cfg.count("aliases"))
            for (auto& [k, v] : cfg.at("aliases")) if (!v.empty()) out.push_back({k, perform_show(v)});
    } else if (cmd == "win" && !n)
        for (auto& t : bufs) { if (int i = num(t.get()); i >= 0) out.push_back({std::to_string(i), t->name + (t->srv && t->type != BT::STATUS ? "  " + t->srv->cfg.name : "")}); }
    else if (cmd == "theme" && is({"update"})) for (auto& t : theme_names()) out.push_back({t, ""});
    else if (cmd == "perform" && is({"preset"})) out = {{"undernet", "X"}, {"quakenet", "Q"}, {"eggdrop", "a bot"}, {"idlerpg", "the IdleRPG bot"}};
    else if (cmd == "hilight" && is({"del"})) for (auto& h : mine("hilight_words")) out.push_back({h, ""});
    else if (cmd == "notify" && is({"del"})) for (auto& h : mine("notify")) out.push_back({h, ""});
    else if (cmd == "unignore" && !n) {
        for (auto& h : mine("ignore")) out.push_back({ign_mask(h), ""});
        if (s) for (auto& h : s->blocked) out.push_back({h, "kept by the bouncer"});
    }
    else if (cmd == "keys" && is({"set", "add", "default"})) {
        for (auto& st : settings()) if (st.key.rfind("keys.", 0) == 0) out.push_back({st.key.substr(5), st.val});
    } else if (cmd == "plugin" && is({"install"})) {
        auto have = plug::plugin_files(plugin_dir());
        for (auto e : catalog_cache)
            if (std::find(have.begin(), have.end(), e["name"]) == have.end()) out.push_back({e["name"], e["description"]});
    } else if (cmd == "plugin" && is({"remove", "update", "reload", "enable", "disable", "set"})) {
        for (auto& f : plug::plugin_files(plugin_dir()))
            if (bool on = plug::wanted(*this, f); w == "enable" ? !on : (w != "disable" && w != "reload") || on) out.push_back({f, on ? "on" : "off"});
    } else if (cmd == "plugin" && n == 2 && w == "set") {
        std::string pre = "plugin." + before[1].substr(0, before[1].find('@')) + ".";
        for (auto& st : settings()) if (st.key.rfind(pre, 0) == 0) out.push_back({st.key.substr(pre.size()), st.val});
    }
    return out;
}

// /backup [name]: asks a passphrase twice, then writes <config dir>/backups/<name>.isebak
void Core::backup_cmd(Buffer* b, const std::string& args) {
    auto argv = split(args, ' ');
    std::string name = argv.empty() ? "" : argv[0];
    if (is_bak(name)) name.resize(name.size() - 7);
    if (name.empty()) name = "isekur-" + fmt_time(time(nullptr), "%Y%m%d-%H%M%S");
    else if (!stem_ok(name)) { print(b, LK::ERROR, "A backup's name takes letters, digits and . _ - : /backup [name]"); return; }
    std::string path = backups_dir() + "/" + name + ".isebak";
    if (access(path.c_str(), F_OK) == 0) { print(b, LK::ERROR, path + " is there already: /backup with another name (a backup is never overwritten)"); return; }
    if (access(cfg_path.c_str(), R_OK) != 0) { print(b, LK::ERROR, "No config file at " + cfg_path + " to back up"); return; }
    if (!unsaved.empty()) info_note(b, "Unsaved /set changes aren't in the backup, only the saved file is: /save first to include them");
    ask_pass(b, "passphrase", [this, b, path, name](const std::string& p1) {
        if (index_of(b) < 0) return;
        if (p1.size() < 8) { print(b, LK::ERROR, "A passphrase takes 8 characters or more: /backup to try again"); return; }
        ask_pass(b, "passphrase again", [this, b, path, name, p1](const std::string& p2) {
            if (index_of(b) < 0) return;
            if (p1 != p2) { print(b, LK::ERROR, "The passphrases don't match, nothing was saved: /backup to try again"); return; }
            BakStat st;
            std::string err;
            if (!make_backup(*this, path, p1, st, err)) { print(b, LK::ERROR, "Backup failed: " + err); return; }
            print(b, LK::INFO, "Backup saved: " + path);
            print(b, LK::INFO, std::to_string(st.files) + (st.files == 1 ? " file, " : " files, ") + kb(st.size) + ", locked with your passphrase (iSekur can't recover it)");
            std::string certs;  // a login by certificate is lost without its file, and on the new computer it's too late to know
            for (auto& [sec, kv] : cfg)
                if (sec.rfind("server.", 0) == 0 || sec == "bnc" || sec == "web")
                    for (const char* k : {"cert", "key"})
                        if (std::string f = ini_get(cfg, sec, k); !f.empty()) certs += (certs.empty() ? "" : ", ") + f + " (" + sec + "." + k + ")";
            if (!certs.empty()) info_note(b, "Not in the backup, copy yourself: " + certs);
            info_note(b, "To move to another computer: install iSekur there, start it once, copy " + name + ".isebak into ~/.config/isekur/backups/ "
                         "(make the folder if it isn't there), and type /restore " + name + " in iSekur. /restore /any/folder/" + name + ".isebak works too");
        }, true, "Backup", {"Type it again"});
    }, true, "Backup", {"Settings, servers, passwords, plugins", "and themes go into one file.", "The passphrase locks it: 8+ characters.", "Lose it and nobody can open the backup."});
}

// /restore [name | path]: the backup replaces what is in the config folder
void Core::restore_cmd(Buffer* b, const std::string& args) {
    std::string dir = backups_dir(), a = trim(args);  // a path may have spaces in it
    if (a.empty()) {  // what is there, then which one
        auto have = backup_list();
        print(b, LK::INFO, have.empty() ? "No backups in " + dir + " yet: /backup makes one, or give /restore the path of a .isebak file" : "Backups in " + dir + ", newest first:");
        for (auto& [n, note] : have) print(b, LK::INFO, "  " + n + "  " + note);
        print(b, LK::ERROR, WIPE);
        std::vector<std::string> info = {"!\xe2\x9a\xa0 This WIPES your current configuration", "!and replaces it with the backup's.",
                                         have.empty() ? "No backups in the backups folder yet." : "Backups here, newest first:"};
        for (size_t i = 0; i < have.size() && i < 4; i++) info.push_back("  " + have[i].first.substr(0, 40));
        info.push_back("Or the full path of a .isebak file.");
        ask_pass(b, "backup (name or path)", [this, b](const std::string& n) { if (index_of(b) >= 0) exec(b, "/restore " + n); }, false, "Restore backup", info);
        return;
    }
    std::string path, bytes;
    if (a.rfind("~/", 0) == 0)
        if (const char* h = getenv("HOME")) a = h + a.substr(1);
    path = a.find('/') != std::string::npos ? a : dir + "/" + (is_bak(a) ? a : a + ".isebak");
    if (struct stat sb; stat(path.c_str(), &sb) == 0 && (!S_ISREG(sb.st_mode) || (size_t)sb.st_size > MAX_FILE)) { print(b, LK::ERROR, path + " isn't an iSekur backup"); return; }
    if (!slurp(path, bytes)) { print(b, LK::ERROR, "Can't read " + path + (a.find('/') == std::string::npos ? ": /restore lists the backups in " + dir : "")); return; }
    if (bytes.compare(0, HEAD, MAGIC) != 0) { print(b, LK::ERROR, path + " isn't an iSekur backup"); return; }
    std::string stem = dir + "/before-restore-" + fmt_time(time(nullptr), "%Y%m%d-%H%M%S"), snap = stem + ".isebak";
    for (int i = 2; access(snap.c_str(), F_OK) == 0; i++) snap = stem + "-" + std::to_string(i) + ".isebak";
    print(b, LK::ERROR, WIPE);
    if (!unsaved.empty()) info_note(b, "Your unsaved /set changes go too, and the copy of what you have now won't have them: cancel and /save first to keep them");
    std::string base = cfg_path.substr(cfg_path.rfind('/') + 1), others;  // several iSekurs can share the folder, each with its own .conf
    for (auto& n : ls(cfg_path.find('/') == std::string::npos ? "." : cfg_path.substr(0, cfg_path.rfind('/') + 1)))
        if (n != base && n.size() > 5 && n.compare(n.size() - 5, 5, ".conf") == 0) others += (others.empty() ? "" : ", ") + n;
    if (!others.empty()) info_note(b, "Also in this folder: " + others + ". It shares secret.key, plugins/ and themes/ with this config: they become the backup's too, and passwords saved in it may have to be set again");
    ask_pass(b, "passphrase of the backup", [this, b, path, bytes, snap](const std::string& pass) { restore_apply(b, path, bytes, snap, pass); }, true,
             "Restore backup",
             {"!\xe2\x9a\xa0 This WIPES your current configuration:", "!settings, servers, passwords, plugins,", "!themes. The backup's replaces them.", "A copy of what you have now is saved to",
              snap.substr(snap.rfind('/') + 1), "with the same passphrase first."});
}

void Core::restore_apply(Buffer* b, const std::string& path, const std::string& bytes, const std::string& snap, const std::string& pass) {
    if (index_of(b) < 0) return;
    std::vector<BackupFile> files, put;
    std::string err, man;
    if (!backup_unpack(bytes, pass, files, err)) { print(b, LK::ERROR, "Nothing changed: " + err); return; }
    for (auto& f : files) {
        if (f.path == "MANIFEST") { man = f.data; continue; }
        if (!backup_path_ok(f.path)) { print(b, LK::ERROR, "Nothing changed: the backup holds a file iSekur doesn't restore (" + f.path + ")"); return; }
        put.push_back(f);
    }
    if (std::none_of(put.begin(), put.end(), [](auto& f) { return f.path == "isekur.conf"; })) { print(b, LK::ERROR, "Nothing changed: there is no config in that backup"); return; }
    const bool snapped = access(cfg_path.c_str(), F_OK) == 0;
    if (snapped) {  // what you have now, first: the way back
        BakStat st;
        if (!make_backup(*this, snap, pass, st, err)) { print(b, LK::ERROR, "Nothing changed: couldn't save what you have now first (" + err + ")"); return; }
    }
    std::string dir = cfg_path.substr(0, cfg_path.rfind('/') + 1);
    auto rank = [](const std::string& p) { return p == "secret.key" ? 0 : p == "isekur.conf" ? 2 : 1; };  // the config's passwords need the key: key first, config last
    std::stable_sort(put.begin(), put.end(), [&](auto& x, auto& y) { return rank(x.path) < rank(y.path); });
    mkdir_p(dir + "plugins"), mkdir_p(dir + "themes");
    auto to = [&](const BackupFile& f) { return f.path == "isekur.conf" ? cfg_path : dir + f.path; };
    for (size_t i = 0; i < put.size(); i++)
        if (!put_tmp(to(put[i]), put[i].data, err)) {  // a full disk, a folder that can't be written: found out before anything is replaced
            while (i--) unlink((real_path(to(put[i])) + ".tmp").c_str());
            if (snapped) unlink(snap.c_str());  // the way back from nothing
            print(b, LK::ERROR, "Nothing changed: " + err);
            return;
        }
    std::set<std::string> kept;
    for (size_t i = 0; i < put.size(); i++) {
        if (!put_done(to(put[i]), err)) {
            while (++i < put.size()) unlink((real_path(to(put[i])) + ".tmp").c_str());
            print(b, LK::ERROR, "Stopped half way: " + err + ". What you had before is in " + snap + ": /restore " + snap.substr(snap.rfind('/') + 1) + " puts it back");
            return;
        }
        kept.insert(put[i].path);
    }
    size_t gone = 0;  // plugins and themes the backup doesn't have: not part of that configuration
    for (const char* sub : {"plugins", "themes"})
        for (auto& n : ls(dir + sub))
            if (std::string rel = std::string(sub) + "/" + n; backup_path_ok(rel) && !kept.count(rel) && unlink((dir + rel).c_str()) == 0) gone++;
    unsaved.clear(), set_was.clear();  // the unsaved changes belonged to the configuration that is gone
    for (auto& p : plugins) p->store_dirty = false;  // what they hold in memory is from before: it must not land on the restored .data
    plugins.clear();  // reload() starts the ones the restored config has on, from their restored files
    reload(b);  // settings, theme, servers, plugins
    long long made = atoll(mval(man, "created").c_str());
    std::string host = mval(man, "host");
    print(b, LK::INFO, "Restored " + std::to_string(put.size()) + (put.size() == 1 ? " file from " : " files from ") + path + (made ? ", made " + fmt_time((time_t)made, "%Y-%m-%d %H:%M") : "") +
                           (host.empty() ? "" : " on " + host) + (gone ? "; " + std::to_string(gone) + " plugin/theme files it doesn't have were removed" : ""));
    print(b, LK::INFO, "What you had before is in " + snap + " (same passphrase): /restore " + snap.substr(snap.rfind('/') + 1) + " undoes this");
    if (std::string from = mval(man, "dir"); !from.empty() && from != dir)
        info_note(b, "This backup was made in " + from + ": folders it names (log_dir, dcc_dir, certificates) may not exist here, /checkconf lists what doesn't");
    info_note(b, "/restart applies everything: until then, open connections keep their old settings, and networks the backup doesn't have stay open");
}
