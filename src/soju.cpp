// soju (soju.im/bouncer-networks): a login without a network name lists the bouncer's networks and
// gets one [server.x] each (bouncer = that server, bouncer_netid), bound with BOUNCER BIND. Also
// CHATHISTORY TARGETS, which any chathistory server answers: private chats we missed.
#include <algorithm>
#include "core.h"

static const size_t MAX_NETS = 50;  // a bouncer can't fill the config for ever

// may this connection ask for the list? BIND needs SASL (soju checks a PASS only after registration)
bool Server::discovers() const {
    return cfg.bouncer_networks && cfg.netid.empty() && cfg.bouncer.empty() && cfg.cap && cfg.auto_identify &&
           (!cfg.sasl_user.empty() || !cfg.cert.empty()) && cfg.sasl_user.find('/') == std::string::npos &&
           cfg.user.find('/') == std::string::npos;
}

// the networks added through server <name>
std::vector<std::string> Core::bouncer_children(const std::string& name) const {
    std::vector<std::string> out;
    for (auto& [sec, kv] : cfg)
        if (sec.rfind("server.", 0) == 0 && sec != "server." + name && ini_get(cfg, sec, "bouncer") == name)
            out.push_back(sec.substr(7));
    return out;
}

// out of iSekur and the config; false: err says why the file couldn't be written
bool Core::drop_server(const std::string& name, std::string& err) {
    std::string sec = "server." + name;
    for (auto& sv : servers)
        if (sv->cfg.name == name) { close(sv->status); break; }  // disconnects and closes its tabs
    cfg.erase(sec), unsaved.erase(sec), set_was.erase(sec), temp_servers.erase(name);
    return cfg_path.empty() || ini_drop_section(cfg_path, sec, err);
}

void Core::bouncer_report(Server* s) {
    if (s->bouncer_added.empty()) return;
    std::string list;
    for (auto& n : s->bouncer_added) list += (list.empty() ? "" : ", ") + n;
    size_t n = s->bouncer_added.size();
    s->bouncer_added.clear();
    info_note(s->status, "This bouncer has " + std::string(n == 1 ? "a network" : "networks") + " for you, added: " + list +
                             ". Add or delete networks in the bouncer (/msg BouncerServ help). To use only one, set the login to "
                             "user/network; to stop adding them: /set server." + s->cfg.name + ".bouncer_networks off");
}

// BOUNCER NETWORK <netid> <attributes, as message tags> | *
void Core::bouncer_network(Server* s, const Msg& m) {
    std::string id = m.p(1), name = s->cfg.name;
    if (id.empty() || id.size() > 20 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) return;
    std::string have;
    for (auto& c : bouncer_children(name))
        if (ini_get(cfg, "server." + c, "bouncer_netid") == id) have = c;
    if (m.p(2) == "*") {  // deleted in the bouncer: at the next tick, the main loop still holds the connections now
        s->bouncer_seen.erase(id);
        if (!have.empty()) bouncer_gone.push_back(have);
        return;
    }
    if (!s->bouncer_seen.insert(id).second) return;  // a change of state, or one removed here with /server del
    if (!have.empty()) {  // known: connect it if it never tried (this server was /connect-ed by hand)
        for (auto& sv : servers)
            if (sv->cfg.name == have && sv->state == SS::DISCONNECTED && !sv->user_quit && !sv->reconnect_at &&
                ini_get(cfg, "server." + have, "autoconnect", "on") != "false" && ini_get(cfg, "server." + have, "autoconnect", "on") != "off")
                sv->reconnect_at = time(nullptr);
        return;
    }
    Msg a;  // the attributes are written like tags
    if (!irc_parse("@" + m.p(2) + " X", a)) return;
    std::string net = a.tags["name"].empty() ? a.tags["host"] : a.tags["name"];
    if (net.empty()) return;
    // added by hand already, as user/network on the same bouncer
    std::string me = irc_lower(s->cfg.sasl_user.empty() ? s->cfg.user : s->cfg.sasl_user), want = irc_lower(net);
    for (auto& sv : servers) {
        if (irc_lower(sv->cfg.host) != irc_lower(s->cfg.host)) continue;
        for (std::string login : {sv->cfg.sasl_user, sv->cfg.user, sv->cfg.pass}) {
            login = irc_lower(login.substr(0, login.find(':')));
            size_t sl = login.find('/');
            if (sl != std::string::npos && login.substr(0, login.find_first_of("/@")) == me &&
                login.substr(sl + 1, login.find('@', sl) - sl - 1) == want) {
                info_note(s->status, net + " is " + sv->cfg.name + " already (login " + me + "/" + want + "): not added again");
                return;
            }
        }
    }
    if (bouncer_children(name).size() >= MAX_NETS) return;
    for (char& ch : net)
        if (!server_name_ok(std::string(1, ch))) ch = '-';
    net = net.substr(0, 40);
    auto taken = [&](const std::string& n) {
        for (auto& sv : servers)
            if (sv->cfg.name == n) return true;
        return cfg.count("server." + n) > 0;
    };
    std::string child = net;
    if (taken(child)) child = name + "-" + net;
    for (int i = 2; taken(child); i++) child = name + "-" + net + "-" + std::to_string(i);
    std::string sec = "server." + child, err;
    Ini part{{sec, {{"bouncer", name}, {"bouncer_netid", id}}}};
    cfg[sec] = part[sec];
    if (temp(name)) unsaved[sec] = part[sec], temp_servers.insert(child);  // its bouncer isn't kept either
    else if (cfg_path.empty() || !ini_save(cfg_path, part, err)) {
        unsaved[sec] = part[sec];
        if (!err.empty()) print(s->status, LK::ERROR, err);
    }
    add_server(server_cfg(child))->reconnect_at = time(nullptr);  // tick() connects
    s->bouncer_added.push_back(child);
    if (!m.tags.count("batch")) bouncer_report(s);
}

// networks the bouncer deleted: their tabs and their [server.x] go too
void Core::bouncer_drop_gone() {
    std::vector<std::string> gone;
    gone.swap(bouncer_gone);
    for (auto& name : gone) {
        std::string up = ini_get(cfg, "server." + name, "bouncer"), err;
        if (up.empty()) continue;  // deleted here meanwhile
        bool ok = drop_server(name, err);
        Buffer* b = bufs.front().get();
        for (auto& sv : servers)
            if (sv->cfg.name == up) b = sv->status;
        if (!ok) print(b, LK::ERROR, err);
        info_note(b, name + " was deleted in the bouncer: removed here too (its logs stay)");
    }
}

// CHATHISTORY TARGETS: who wrote since we last heard, so private chats with no tab open come back too
void Core::history_targets(Server* s) {
    int fetch = atoi(opt(s, "history_fetch", "100").c_str());
    if (fetch <= 0 || !s->caps.count("draft/chathistory")) return;
    if (s->cfg.netid.empty() && s->caps.count("soju.im/bouncer-networks")) return;  // the bouncer itself: no chats
    time_t now = time(nullptr);
    if (!s->hist_since) s->hist_since = now - 86400;  // nothing to go by: the last day
    int limit = 100, most = s->isupport.count("CHATHISTORY") ? atoi(s->isupport["CHATHISTORY"].c_str()) : 0;
    if (most > 0) limit = std::min(limit, most);
    s->send("CHATHISTORY TARGETS timestamp=" + iso_utc(s->hist_since, ".000Z") + " timestamp=" + iso_utc(now + 60, ".000Z") + " " +
            std::to_string(limit), true);
}

// the newest chat line iSekur has for this network, open or kept for after a restart (0: none)
time_t Core::newest_chat(Server* s) {
    time_t last = 0;
    auto see = [&](const Line& l) {
        if (l.kind == LK::MSG || l.kind == LK::ACTION || l.kind == LK::NOTICE) last = std::max(last, l.ts);
    };
    for (auto& b : bufs)
        if (b->srv == s && (b->type == BT::CHANNEL || b->type == BT::QUERY))
            for (auto& l : b->lines) see(l);
    hist_read();
    std::string pre = s->cfg.name + "\t";
    for (auto it = hist_cache.lower_bound(pre); it != hist_cache.end() && it->first.rfind(pre, 0) == 0; ++it)
        for (auto& l : it->second) see(l);
    return last;
}
