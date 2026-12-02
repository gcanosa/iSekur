// Detach / attach: a unix socket next to the config. `isekur --attach` passes
// its terminal over it (SCM_RIGHTS) and the running iSekur draws on it.
#pragma once
#include <functional>
#include <poll.h>
#include <string>
#include <vector>

struct Session {
    std::string path;
    bool listening() const { return lfd >= 0; }
    // 1 listening, 0 failed (err says why), -1 another iSekur already owns the socket
    int listen(const std::string& sock_path, std::string& err);
    void close();  // stop listening, remove the socket
    void add_fds(std::vector<pollfd>& fds);
    // after poll(): a terminal handed over by `isekur --attach`, with its TERM
    // and locale applied, or -1. `busy`: already drawing on one, so refuse it.
    int process(const std::vector<pollfd>& fds, bool busy);
    void release(char why);  // 'D' detached / 'Q' quit / 'R' restarting / 'F' unusable terminal: tell the attach process, close its terminal
    int tty = -1;            // the attached terminal
    bool lost = false;       // the attach process went away (closed terminal, dropped SSH)
    // who the attached terminal is, for the home tab: "203.0.113.7 (ssh) on /dev/ttys004" or
    // "local on /dev/ttys001"; refused: the same for one turned away (busy), "" once printed
    std::string who, refused;
    // `isekur --stop`: asks whether it may quit. pass is null the first time, then what was typed. "" = go ahead,
    // "?" = the lock password is needed, anything else = why not (said to the one asking)
    std::function<std::string(const std::string* pass)> stop_auth;
    bool stopped = false;  // a --stop was accepted: quit

private:
    int lfd = -1, cfd = -1;    // listener; the attach process while attached
    std::vector<int> pending;  // accepted, terminal not received yet
    std::vector<int> stopping; // a --stop waiting for the lock password
    void stop_hello(int fd);
    void stop_pass(int fd);
    size_t first = 0, n = 0;   // our slots in the pollfd vector
};

// the attach audit line's source: SSH_CONNECTION's client IP ("" = local) and the tty
std::string attach_who(const std::string& ssh_connection, const std::string& tty);
std::string cfg_side(const std::string& cfg_path, const std::string& ext);  // <dir>/<name>.conf -> <dir>/<name>.ext
std::string sock_path_for(const std::string& cfg_path);  // <dir>/<name>.sock
// --list: the running ones whose sockets are in dirs, each with the command that attaches it
int list_main(const std::vector<std::string>& dirs, const std::string& default_cfg);
// the --attach client; `how` is the command that attaches again, for its messages
int attach_main(const std::string& sock_path, const std::string& how);
// the --stop client: asks the running iSekur to quit (with the lock password, if it has one) and waits until it has. 0 = it's gone
int stop_main(const std::string& sock_path);
std::string read_secret(const char* prompt);  // a password typed without echo (a pipe: its first line); "" = none
