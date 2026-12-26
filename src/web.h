// Built-in webchat: HTTPS + WebSocket mirror of the live session.
#pragma once
#include <ctime>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <poll.h>
#include <unistd.h>
#include "core.h"

struct Web {
    Core& c;
    explicit Web(Core& core) : c(core) {}
    ~Web();
    bool start(std::string& err);  // listen now (no-op if already running)
    void stop();
    static bool autostart(const Ini& cfg);
    std::string url;  // where it listens, "" when stopped
    void add_fds(std::vector<pollfd>& v);
    void process(const std::vector<pollfd>& v);  // after poll()
    void on_event(Ev e, Buffer* b, const Line* l);
    void flush();  // once per loop pass: send coalesced buffer updates
    bool running() const { return !lfds.empty(); }
    bool attached() const;  // a logged-in browser is connected
    std::string stat_json();  // the status line: per network umodes, lag and away, status_info
    std::string theme_json();
    std::string themecat_json();  // the page's theme message: the theme (in the tint's colors, if one is on), its layout, the themes' names
    void radio_data(const char* d, size_t n);  // the radio's MP3 to every /radio/stream; (nullptr, 0): it ended, they close
    std::map<std::string, std::pair<int, time_t>> fails;  // failed logins: lock_key(ip) (or "via <proxy peer>") -> (count, locked until)
    time_t ws_seen = 0;  // last time a browser was attached
    // phones: login -> last time it was attached and unlocked (lock_web_grace); any lock empties it
    std::map<std::string, time_t> phone_seen;

private:
    struct Client {
        Conn conn;
        std::string in;
        bool ws = false;
        std::string frag;  // a fragmented message so far
        int frag_op = 0;
        time_t since = 0;    // accepted; a WebSocket: last heard from
        time_t pinged = 0;   // a WebSocket: our last ping
        std::string ip;      // a WebSocket: the browser's address (client_ip)
        std::string who;     // a WebSocket: address, proxy and browser, for the run log
        std::string origin, ua;  // a WebSocket: its page's origin (https://host[:port]) and browser, for Face ID
        std::string phone;       // a WebSocket from a phone or tablet: its login (a key of sessions), for lock_web_grace
        std::string bio_chal;    // the Face ID challenge it was given (raw), single use
        time_t bio_until = 0;
        bool bio_new = false;    // bio_chal is for setting up a device (the password was right)
        bool radio = false;    // GET /radio/stream: the radio's MP3 goes into conn.out as it comes
        FILE* file = nullptr;  // GET /files/name: streamed into conn.out as it drains
        unsigned long long left = 0;
        FILE* up = nullptr;  // POST /upload: the body goes into a file in uploads/ as it comes
        unsigned long long up_left = 0;
        std::string up_path, up_name;
        int up_buf = 0;
        ~Client() {
            if (file) fclose(file);
            if (up) fclose(up), unlink(up_path.c_str());  // a browser that went away halfway: no half a file left
        }
    };
    std::vector<int> lfds;  // one listener per address in [web] bind (comma-separated)
    SSL_CTX* ctx = nullptr;
    bool secure = false;
    std::string user, pass_hash;
    std::vector<std::unique_ptr<Client>> clients;
    size_t fd_start = 0, fd_count = 0;
    std::set<int> pending, known;  // buffer ids: updates to send / already sent
    std::string last_order;
    std::map<std::string, time_t> sessions;                   // sha256(token) -> expiry
    std::string sessions_path;
    void load_sessions();
    void save_sessions();

    bool start_(std::string& err);
    void http(Client& cl);
    void send_file(Client& cl, const std::string& fp, const std::map<std::string, std::string>& h, const std::string& head);
    void shared(Client& cl, const std::string& path, const std::map<std::string, std::string>& h);
    void ws_frames(Client& cl);
    void broadcast(const std::string& json);
    void snapshot(Client& cl);
    std::string buf_json(Buffer* b, bool full = false);  // full: with the nick list even if the browsers have it
    std::map<int, std::string> sent_nicks;  // buffer id -> the nick list JSON the browsers last got
    std::string order_json();
    Client* typist = nullptr;  // the browser whose typed line is being kept: it has it already
    std::string lines_json(Buffer* b);  // the last BACKLOG, for a new tab or browser
    std::string lines_json(Buffer* b, const char* t, size_t from, size_t to);
    void flush_buf(Buffer* b);
    std::string dcc_json(std::string* sig = nullptr);  // the transfers going on; sig: just which and their states
    std::string last_dcc, last_dcc_sig;
    time_t last_dcc_at = 0;
    std::string keys_json();  // [keys] for the webchat's own bindings
    std::string lock_json();
    void bio(Client& cl, std::map<std::string, std::string>& m, Buffer* b);  // the Face ID messages (b null while locked)
    std::string bio_list_json();
    // the screensaver: frames at the size the last page asked for (ssize; other pages stretch it), only the cells that changed
    int ss_w = 0, ss_h = 0;
    long long ss_at = 0;
    std::vector<Core::SCell> ss_last;
    void screen_poll();
    std::string radio_json();    // the radio: state (off, resolving, playing), name, host
    std::string pwin_json();     // a plugin's window
    std::string update_json();   // /lock: on, msg (the box's error line)
    std::string split_json();  // the terminal's /split: buf (-1: none), first, mode, pm
    std::string last_keys, last_stat, last_cmds;
    std::string cmds_json();  // the commands for Tab and the suggestions: iSekur's, then your /alias ones
    time_t last_stat_at = 0;
    // the audit lines: ip -> (attached, last seen); gone once 30s pass without it (a reload or a blip isn't)
    std::map<std::string, std::pair<time_t, time_t>> ws_ips;
    void files(Client& cl, const std::string& path, const std::map<std::string, std::string>& h);  // dcc_web
    void feed(Client& cl);
    void upload_begin(Client& cl, unsigned long long clen, const std::string& target, bool allowed);  // POST /upload?buf=ID&name=NAME: a file for the plugin that takes dropped files
    void upload_feed(Client& cl);
    std::string choice_json();  // the plugin question on screen (isekur.choose), open: false when none
};

// exposed for tests and --hash-password
std::string hash_password(const std::string& pw);
bool gen_selfsigned(const std::string& crt, const std::string& key, std::string& err);  // the webchat's and the BNC's own certificate
bool check_password(const std::string& pw, const std::string& stored);
std::string json_str(const std::string& s);
// the browser's address: the proxy's X-Forwarded-For (its last hop) when the peer is this machine, else the peer
std::string client_ip(const std::string& peer, const std::string& xff);
std::string ua_short(const std::string& ua);  // "Firefox on macOS", "" when unknown
std::map<std::string, std::string> json_flat(const std::string& s);
// WebAuthn: a browser's answer for Face ID. cdj: clientDataJSON, ad: authenticatorData, both as sent; type
// "webauthn.create" (setting up: no signature) or "webauthn.get" (unlocking: sig, DER ES256, checked with spki,
// the device's SPKI DER key). "" when good; count: the device's signature counter
std::string webauthn_check(const std::string& type, const std::string& cdj, const std::string& ad, const std::string& chal,
                           const std::string& origin, const std::string& spki, const std::string& sig, uint32_t* count);
std::string b64url(const std::string& s);  // no padding
