// isekur.* for what is drawn: tabs, the theme and nick colors, the folded join/part rows, the screensaver, the focus view and the
// plugin window. Their state lives in Core (core.h); the terminal and the webchat draw it.
#include "plugin/internal.h"

using namespace plug;

static int l_sort_tabs(lua_State* L) {  // sort_tabs(): each network's tabs together, status first, then *snotices, the rest by name; true if the order changed
    auto& bs = self(L)->c->bufs;
    std::map<const Server*, size_t> first;  // a network's group sits where its first tab is, so networks keep their order
    for (size_t i = 0; i < bs.size(); i++)
        if (bs[i]->srv) first.emplace(bs[i]->srv, i);
    auto grp = [&](size_t i) { return bs[i]->srv ? first[bs[i]->srv] : i; };
    std::vector<size_t> ord(bs.size());
    for (size_t i = 0; i < ord.size(); i++) ord[i] = i;
    std::stable_sort(ord.begin(), ord.end(), [&](size_t x, size_t y) { return grp(x) < grp(y); });
    // within a network: a tab the user /moved keeps its place in the group, the others fill the rest by name
    for (size_t s = 0, e; s < ord.size(); s = e) {
        for (e = s; e < ord.size() && grp(ord[e]) == grp(ord[s]); e++) {}
        std::vector<size_t> free;
        for (size_t k = s; k < e; k++) if (!bs[ord[k]]->placed) free.push_back(ord[k]);
        auto key = [&](size_t i) { std::string n = bs[i]->name; return std::make_tuple(bs[i]->type == BT::STATUS ? 0 : n == "*snotices" ? 1 : 2, to_lower(n)); };  // to_lower works in place
        std::stable_sort(free.begin(), free.end(), [&](size_t x, size_t y) { return key(x) < key(y); });
        for (size_t k = s, f = 0; k < e; k++) if (!bs[ord[k]]->placed) ord[k] = free[f++];
    }
    bool moved = !std::is_sorted(ord.begin(), ord.end());  // ord is a permutation: sorted means unchanged
    if (moved) {
        std::vector<std::unique_ptr<Buffer>> out;
        out.reserve(bs.size());
        for (size_t i : ord) out.push_back(std::move(bs[i]));
        bs = std::move(out);
        Core* c = self(L)->c;
        c->dirty = true;
        if (c->active) c->notify(Ev::BUFFER, c->active);  // the webchat's tab list follows
    }
    lua_pushboolean(L, moved);
    return 1;
}

// isekur.theme(): the loaded theme's colors, 0xRRGGBB (nil: the terminal's own)
static int l_theme(lua_State* L) {
    const Theme& t = self(L)->c->theme;  // the configured one, not a view's
    Style d = t.get("default");
    lua_createtable(L, 0, 6);
    lua_pushstring(L, t.name.c_str()), lua_setfield(L, -2, "name");
    auto col = [&](const char* k, RGB c) { if (c >= 0) lua_pushinteger(L, c), lua_setfield(L, -2, k); };
    col("fg", d.fg), col("bg", d.bg), col("hilight", t.get("hilight").fg), col("timestamp", t.get("timestamp").fg);
    if (self(L)->c->own_nick_on()) col("self", t.self_nick);  // your nick's own color (own_nick_color): none of `nicks`
    lua_createtable(L, (int)t.nicks.size(), 0);
    for (size_t i = 0; i < t.nicks.size(); i++) lua_pushinteger(L, t.nicks[i]), lua_rawseti(L, -2, (lua_Integer)i + 1);
    lua_setfield(L, -2, "nicks");
    return 1;
}
// isekur.nick_color(srv, nick): the color the chat gives that nick, 0xRRGGBB: yours is its own (the theme's `self`), anyone's else
// comes from a hash of the nick (one of the theme's `nicks`). nil when the theme has no nick colors
static int l_nick_color(lua_State* L) {
    Core& c = *self(L)->c;
    RGB r = c.nick_color(srv_arg(L, 1), str_arg(L, 2), c.theme);
    if (r < 0) lua_pushnil(L);
    else lua_pushinteger(L, r);
    return 1;
}
// the web gets each channel again (its "nc" says whether the list is painted); the terminal just draws
void plug::nicklist_by(Core& c, const std::string& by) {
    if (by == c.nicklist_by) return;
    c.nicklist_by = by, c.dirty = true;
    for (auto& b : c.bufs)
        if (b->type == BT::CHANNEL) c.notify(Ev::BUFFER, b.get());
}
// isekur.nicklist_colors(on): the user list shows each nick in its chat color, in the tabs where your plugin is on (display only).
// One plugin at a time; it ends with the plugin. isekur.nicklist_colors() says whether yours is on
static int l_nicklist_colors(lua_State* L) {
    Plugin* p = self(L);
    Core& c = *p->c;
    if (lua_isnone(L, 1)) return lua_pushboolean(L, c.nicklist_by == p->name), 1;
    if (lua_toboolean(L, 1)) nicklist_by(c, p->name);
    else if (c.nicklist_by == p->name) nicklist_by(c, "");
    return 0;
}
void plug::fold_by(Core& c, const std::string& by) {
    if (by == c.fold_by) return;
    c.fold_by = by, c.dirty = true;
    for (auto& b : c.bufs)
        if (b->type == BT::CHANNEL) c.notify(Ev::BUFFER, b.get());  // the webchat re-reads how to draw it
}
// isekur.fold(on): runs of joins, parts, quits and nick changes show as one row, a click opens them, in the tabs where your
// plugin is on (display only). It reads your settings names, nicks (booleans) and quiet ("hide" | "fold"). One plugin at a
// time; it ends with the plugin. isekur.fold() says whether yours is on
static int l_fold(lua_State* L) {
    Plugin* p = self(L);
    Core& c = *p->c;
    if (lua_isnone(L, 1)) return lua_pushboolean(L, c.fold_by == p->name), 1;
    if (lua_toboolean(L, 1)) fold_by(c, p->name);
    else if (c.fold_by == p->name) fold_by(c, "");
    return 0;
}

// ---- the screensaver (API 5) ------------------------------------------------------------
static std::vector<Core::SCell>* g_grid = nullptr;  // the frame being drawn
static int g_gw = 0, g_gh = 0;
// put(x, y, text, color 0xRRGGBB): only from a screen frame; off the grid is clipped. x and y may be fractions:
// the webchat draws between cells (smooth slow motion), the terminal in the cell
static int l_put(lua_State* L) {
    if (!g_grid) return luaL_error(L, "put: only while drawing a screen frame");
    double fx = luaL_checknumber(L, 1), fy = luaL_checknumber(L, 2);
    if (!std::isfinite(fx) || !std::isfinite(fy) || fx < -1e6 || fx > 1e6 || fy < -1e6 || fy > 1e6) return 0;
    int x = (int)std::floor(fx), y = (int)std::floor(fy);
    auto ox = (uint8_t)std::min(7, (int)((fx - x) * 8)), oy = (uint8_t)std::min(7, (int)((fy - y) * 8));
    std::string s = str_arg(L, 3);
    int fg = (int)(luaL_optinteger(L, 4, 0xffffff) & 0xffffff);
    if (y < 0 || y >= g_gh) return 0;
    for (size_t i = 0; i < s.size() && x < g_gw; x++) {
        uint32_t ch = utf8_next(s, i);
        if (x >= 0) (*g_grid)[(size_t)y * g_gw + x] = {ch == ' ' ? 0 : ch, fg, ox, oy};
    }
    return 0;
}
static int l_screen(lua_State* L) {  // screen(fn, fps): a screensaver until a key, true if it started (not with no terminal or webchat attached); screen(false) ends yours; screen(): is one up
    Plugin* p = self(L);
    Core& c = *p->c;
    if (lua_isnone(L, 1)) return lua_pushboolean(L, !c.screen_by.empty()), 1;
    if (!lua_isfunction(L, 1)) {
        if (c.screen_by == p->name) c.screen_end();
        return 0;
    }
    if (!c.ui_on) return lua_pushboolean(L, 0), 1;  // nobody at a terminal or a webchat to see it
    luaL_unref(L, LUA_REGISTRYINDEX, p->screen_fn);
    lua_pushvalue(L, 1);
    p->screen_fn = luaL_ref(L, LUA_REGISTRYINDEX);
    c.screen_fps = std::clamp((int)luaL_optinteger(L, 2, 15), 1, 30);
    bool was = !c.screen_by.empty();
    crumb("screen", p->name.c_str());
    c.screen_by = p->name, c.screen_t0 = now_ms(), c.dirty = true;
    if (!was) c.notify(Ev::SCREEN, nullptr);
    return lua_pushboolean(L, 1), 1;
}
// view{term, web, width, lines, theme, events}: the focus view (zen) on the terminal and/or the webchat: only the chat, in a
// centered column `width` wide, the lines before the last `lines` dimmed, join/part/quit lines hidden unless `events`,
// drawn in `theme` (nil: the configured one), which is never saved. true, or nil and why. view(false) ends yours, view(): is one up
static int l_view(lua_State* L) {
    Plugin* p = self(L);
    Core& c = *p->c;
    if (lua_isnone(L, 1)) return lua_pushboolean(L, !c.view.by.empty()), 1;
    if (!lua_istable(L, 1)) {
        if (c.view.by == p->name) c.view_end();
        return 0;
    }
    Core::View v;
    v.by = p->name;
    auto flag = [&](const char* k, bool def) { lua_getfield(L, 1, k); bool r = lua_isnil(L, -1) ? def : lua_toboolean(L, -1); lua_pop(L, 1); return r; };
    auto num = [&](const char* k, int def, int lo, int hi) { lua_getfield(L, 1, k); int r = lua_isnumber(L, -1) ? (int)std::clamp<lua_Number>(lua_tonumber(L, -1), lo, hi) : def; lua_pop(L, 1); return r; };
    v.term = flag("term", true), v.web = flag("web", true), v.events = flag("events", true);
    v.width = num("width", 80, 20, 400), v.lines = num("lines", 5, 1, 100);
    lua_getfield(L, 1, "theme");
    std::string tn = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    std::string err;
    if (!tn.empty() && !(v.own = load_theme(tn, v.theme, err))) return lua_pushnil(L), lua_pushstring(L, err.c_str()), 2;
    c.view = v, c.dirty = true;
    c.notify(Ev::THEME, nullptr);
    return lua_pushboolean(L, 1), 1;
}

// isekur.tint{r, g, b, dim, term, web, media, fade, out}: every color the terminal and the webchat draw is multiplied by r, g, b (0 to 1, default 1)
// and darkened by dim (0 to 0.9), on the screens `term` and `web` say (both by default); `media` (default true): the webchat's pictures and videos too. It glides there over `fade` seconds (0 to 600,
// default 0: at once), and when your plugin goes (disabled, removed, failing) it glides back over `out` (default: fade): never a jump to
// bright in a dark room. isekur.tint(false) starts that too, isekur.tint() says whether yours is on. One plugin at a time: a new one takes over
static int l_tint(lua_State* L) {
    Plugin* p = self(L);
    Core& c = *p->c;
    if (lua_isnone(L, 1)) return lua_pushboolean(L, c.tint.by == p->name), 1;
    if (!lua_istable(L, 1)) {
        if (c.tint.by == p->name) c.tint_end();
        return 0;
    }
    auto num = [&](const char* k, double def, double lo, double hi) {
        lua_getfield(L, 1, k);
        double v = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : def;
        lua_pop(L, 1);
        return std::isfinite(v) ? std::clamp(v, lo, hi) : def;
    };
    auto flag = [&](const char* k) { lua_getfield(L, 1, k); bool r = lua_isnil(L, -1) ? true : lua_toboolean(L, -1); lua_pop(L, 1); return r; };
    double to[4] = {num("r", 1, 0, 1), num("g", 1, 0, 1), num("b", 1, 0, 1), num("dim", 0, 0, 0.9)};
    double fade = num("fade", 0, 0, 600);
    c.tint_set(p->name, to, flag("term"), flag("web"), flag("media"), fade, num("out", fade, 0, 600));
    return 0;
}

static const long long BOOT_MS = now_ms();  // when iSekur started: a tint set in its first seconds shows at once (see Core::tint_instant_ms)

void Core::tint_set(const std::string& by, const double to[4], bool tm, bool wb, bool md, double secs, double out) {
    long long ms = now_ms();
    if (!tint.on() && ms - BOOT_MS < tint_instant_ms) secs = 0;
    bool screens = tm != tint.term || wb != tint.web || md != tint.media;
    tint_at(ms, tint.from);
    std::copy(to, to + 4, tint.to);
    tint.by = by, tint.term = tm, tint.web = wb, tint.media = md, tint.t0 = ms, tint.secs = secs, tint.out = out;
    if (screens) tint.ver++, dirty = true, notify(Ev::TINT, nullptr);
    tint_step(ms);
}

void Core::tint_end() {  // the plugin went: back to no tint over tint.out
    if (tint.by.empty()) return;
    static const double none[4] = {1, 1, 1, 0};
    long long ms = now_ms();
    tint.by.clear();
    tint_at(ms, tint.from);  // from where the fade is now: read before t0 moves
    std::copy(none, none + 4, tint.to);
    tint.t0 = ms, tint.secs = tint.out;
    tint_step(ms);
}

void Core::tint_at(long long ms, double v[4]) const {
    auto& t = tint;
    double k = t.secs <= 0 ? 1 : std::clamp((ms - t.t0) / (t.secs * 1000.0), 0.0, 1.0), e = k * k * (3 - 2 * k);
    for (int i = 0; i < 4; i++) v[i] = k >= 1 ? t.to[i] : t.from[i] + (t.to[i] - t.from[i]) * e;
}

// smoothstep from where the fade started to its target. What is shown moves in steps of at least 1.2% (a long ramp is a few dozen
// redraws and webchat updates, not one a second) and lands exactly on the target
void Core::tint_step(long long ms) {
    auto& t = tint;
    if (std::equal(t.now, t.now + 4, t.to)) return;
    double v[4];
    tint_at(ms, v);
    bool big = false;
    for (int i = 0; i < 4; i++) big |= std::fabs(v[i] - t.now[i]) >= 0.012;
    if (!big && !(t.secs <= 0 || ms - t.t0 >= t.secs * 1000.0)) return;
    std::copy(v, v + 4, t.now);
    t.ver++, dirty = true;
    notify(Ev::TINT, nullptr);
}

// the strings of t[key] (a list), one line each, at most n of them and len bytes each (never cut inside a UTF-8 character)
static std::vector<std::string> str_list(lua_State* L, int t, const char* key, size_t n, size_t len) {
    std::vector<std::string> v;
    lua_getfield(L, t, key);
    if (lua_istable(L, -1))
        for (lua_Integer i = 1; (size_t)v.size() < n; i++) {
            lua_rawgeti(L, -1, i);
            if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }
            std::string s = luaL_tolstring(L, -1, nullptr);
            lua_pop(L, 2);
            for (char& ch : s)
                if ((unsigned char)ch < 32 || ch == 127) ch = ' ';
            if (s.size() > len) {
                s.resize(len);
                while (!s.empty() && ((unsigned char)s.back() & 0xc0) == 0x80) s.pop_back();
                if (!s.empty() && (unsigned char)s.back() >= 0xc0) s.pop_back();
            }
            v.push_back(s);
        }
    lua_pop(L, 1);
    return v;
}
// isekur.window{title, display = {lines}, items = {rows}, subs = {a second line for each row}, sel, mark, star, buttons = {labels}, icons = {a symbol for each button}, reels, slider = {value, max, step, icon},
// tabs = {labels}, tab, search = "placeholder", query, list = "id"}: opens or updates your window, in the
// terminal and the webchat. sel is the row the cursor starts on (it moves when this number changes), mark the row that is playing and
// star one drawn with a ★ (1-based, 0: none). reels: a cassette in the display, its reels turning when true, still when false (nothing if left out). A click, Enter or Esc comes back as the `window` event. isekur.window(false) closes it, isekur.window() says if it's open.
// API 17: tabs (up to 6) are a strip under the display, tab the active one: a click, Tab or its number comes back as the event's action "tab" (index), and Backspace as "back". subs are shown under the rows (a dim second line).
// search is the placeholder of a text field that replaces the list's own filter: its Enter comes back as action "search" with `text`; query is what it holds (pass what you were given, or "" to clear it).
// list names what the rows are (a tab, a folder, a page of results): when it changes the cursor goes to `sel` (the first row when 0) and the list scrolls to the top
static int l_window(lua_State* L) {
    Plugin* p = self(L);
    Core& c = *p->c;
    if (lua_isnone(L, 1)) return lua_pushboolean(L, c.pwin.open && c.pwin.by == p->name), 1;
    if (!lua_istable(L, 1)) {
        if (c.pwin.open && c.pwin.by == p->name) c.pwin = Core::PWin{}, c.dirty = true, c.notify(Ev::PWIN, nullptr);
        return 0;
    }
    Core::PWin w;
    w.by = p->name, w.open = true;
    lua_getfield(L, 1, "title");
    w.title = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)).substr(0, 60) : p->name;
    lua_pop(L, 1);
    w.display = str_list(L, 1, "display", 4, 200), w.items = str_list(L, 1, "items", 300, 120), w.buttons = str_list(L, 1, "buttons", 6, 16), w.icons = str_list(L, 1, "icons", 6, 8);
    auto row = [&](const char* k) {
        lua_getfield(L, 1, k);
        int r = lua_isnumber(L, -1) ? (int)std::clamp<lua_Number>(lua_tonumber(L, -1), 0, (lua_Number)w.items.size()) : 0;
        lua_pop(L, 1);
        return r;
    };
    w.sel = row("sel"), w.mark = row("mark"), w.star = row("star");
    w.tabs = str_list(L, 1, "tabs", 6, 16), w.subs = str_list(L, 1, "subs", 300, 120);
    w.subs.resize(w.subs.empty() ? 0 : w.items.size());  // one for each row, none when there are none
    w.links = str_list(L, 1, "links", 300, 2001);
    w.links.resize(w.links.empty() ? 0 : w.items.size());
    for (auto& u : w.links)  // web addresses only, and whole: it goes to a browser
        if (u.size() > 2000 || (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) || u.find_first_of(" <>\"") != std::string::npos) u.clear();
    lua_getfield(L, 1, "tab");
    w.tab = w.tabs.empty() || !lua_isnumber(L, -1) ? 0 : (int)std::clamp<lua_Number>(lua_tonumber(L, -1), 0, (lua_Number)w.tabs.size());
    lua_pop(L, 1);
    const std::tuple<const char*, std::string*, size_t> texts[] = {{"search", &w.search, 60}, {"query", &w.query, 120}, {"list", &w.list, 60}};
    for (auto& [k, dst, len] : texts) {
        lua_getfield(L, 1, k);
        std::string v = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)) : "";
        for (char& ch : v) if ((unsigned char)ch < 32 || ch == 127) ch = ' ';
        if (v.size() > len) {  // cut, and not inside a character
            v.resize(len);
            while (!v.empty() && ((unsigned char)v.back() & 0xc0) == 0x80) v.pop_back();
            if (!v.empty() && (unsigned char)v.back() >= 0xc0) v.pop_back();
        }
        *dst = v;
        lua_pop(L, 1);
    }
    lua_getfield(L, 1, "reels");
    w.reels = lua_isboolean(L, -1) ? lua_toboolean(L, -1) : -1;
    lua_pop(L, 1);
    lua_getfield(L, 1, "sky");  // a sun and a moon in the display: 0 day .. 1 night
    w.sky = lua_isnumber(L, -1) ? std::round(std::clamp<lua_Number>(lua_tonumber(L, -1), 0, 1) * 20) / 20 : -1;
    lua_pop(L, 1);
    lua_getfield(L, 1, "slider");  // {value, max, step, icon}: a bar under the list (the radio's volume)
    if (lua_istable(L, -1)) {
        auto num = [&](const char* k, int def, int lo, int hi) { lua_getfield(L, -1, k); int r = lua_isnumber(L, -1) ? (int)std::clamp<lua_Number>(lua_tonumber(L, -1), lo, hi) : def; lua_pop(L, 1); return r; };
        w.slider_max = num("max", 100, 1, 1000), w.slider_step = num("step", 5, 1, w.slider_max), w.slider = num("value", 0, 0, w.slider_max);
        lua_getfield(L, -1, "icon");
        if (lua_isstring(L, -1)) w.slider_icon = one_line(lua_tostring(L, -1)).substr(0, 8);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (!c.pwin.same(w)) c.pwin = w, c.dirty = true, c.notify(Ev::PWIN, nullptr);
    return 0;
}

// isekur.choose{id, title, text = {lines}, items = {rows}, sel, input, value}: asks the user to pick one of up to 8 rows, in a box in the terminal and the webchat (with `input`, the label of a one-line text field under the rows, whose text comes back in the event; a
// question after another waits its turn). The answer comes back as the `choice` event: `id` as you gave it, `index` the row (1-based), 0 when it was
// cancelled (Esc, the close button), `text` what was typed. true, or nil and why
static int l_choose(lua_State* L) {
    Plugin* p = self(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    Core::Choice q;
    q.by = p->name;
    lua_getfield(L, 1, "id");
    q.id = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)).substr(0, 80) : "";
    lua_pop(L, 1);
    lua_getfield(L, 1, "title");
    q.title = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)).substr(0, 40) : p->name;
    lua_pop(L, 1);
    q.text = str_list(L, 1, "text", 6, 300), q.items = str_list(L, 1, "items", 8, 80);
    lua_getfield(L, 1, "input");  // a text field under the items, its label; `value`: what it starts with
    q.input = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)).substr(0, 40) : "";
    lua_pop(L, 1);
    lua_getfield(L, 1, "value");
    q.value = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)).substr(0, 300) : "";
    lua_pop(L, 1);
    if (q.items.empty()) return lua_pushnil(L), lua_pushstring(L, "no items"), 2;
    if (p->c->choices.size() >= 20) return lua_pushnil(L), lua_pushstring(L, "too many questions waiting"), 2;
    lua_getfield(L, 1, "sel");
    q.sel = lua_isnumber(L, -1) ? (int)std::clamp<lua_Number>(lua_tonumber(L, -1), 1, (lua_Number)q.items.size()) : 1;
    lua_pop(L, 1);
    p->c->choices.push_back(q);
    p->c->dirty = true;
    p->c->notify(Ev::CHOICE, nullptr);
    lua_pushboolean(L, 1);
    return 1;
}
// isekur.copy(text): into the clipboard of the terminal (OSC 52: most terminals ask or allow it) and of the webchat (the browser may only let it
// when you tapped something a moment ago: then it shows the text with a Copy button)
static int l_copy(lua_State* L) {
    std::string t = str_arg(L, 1);
    if (t.size() > 4096) return lua_pushboolean(L, 0), 1;
    self(L)->c->copy_text_out(t);
    lua_pushboolean(L, 1);
    return 1;
}

// a click, Enter or Esc in the plugin's window: its `window` event (action "pick" with the row, "button" with the button and the row
// the cursor is on, "close"); only to the plugin that owns it
void Core::pwin_act(const std::string& a, int i, int bt, const std::string& text) {
    if (!pwin.open) return;
    std::string by = pwin.by;
    PArgs args{{"action", a == "close" || a == "pick" || a == "slider" || a == "tab" || a == "search" || a == "back" ? a : std::string("button")}};
    if (a == "close") pwin = PWin{}, dirty = true, notify(Ev::PWIN, nullptr);
    else if (a == "tab") {  // a tab picked: both screens follow at once, the plugin fills it
        if (i < 1 || i > (int)pwin.tabs.size()) return;
        pwin.tab = i, dirty = true;
        notify(Ev::PWIN, nullptr);
        args.push_back({"index", i});
    } else if (a == "search") {  // the field's Enter: its text is what both screens show until the plugin says otherwise
        if (pwin.search.empty()) return;
        std::string t = text.substr(0, 120);
        for (char& ch : t) if ((unsigned char)ch < 32 || ch == 127) ch = ' ';
        if (text.size() > 120) {  // cut, and not inside a character
            while (!t.empty() && ((unsigned char)t.back() & 0xc0) == 0x80) t.pop_back();
            if (!t.empty() && (unsigned char)t.back() >= 0xc0) t.pop_back();
        }
        t.erase(0, t.find_first_not_of(' ')), t.erase(t.find_last_not_of(' ') + 1);  // what was typed, trimmed
        pwin.query = t, dirty = true;
        notify(Ev::PWIN, nullptr);
        args.push_back({"text", t});
    } else if (a == "back") {  // Backspace: only a window with tabs asks for it, the others have no use for it
        if (pwin.tabs.empty()) return;
    }
    else if (a == "slider") {  // its new value; the other side (terminal or webchat) follows
        if (pwin.slider < 0) return;
        i = std::clamp(i, 0, pwin.slider_max);
        pwin.slider = i, dirty = true;
        notify(Ev::PWIN, nullptr);
        args.push_back({"value", i});
    } else {
        i = std::clamp(i, 0, (int)pwin.items.size());
        if (i) pwin.sel = i;
        args.push_back({"index", i});
        if (a != "pick") {
            if (bt < 1 || bt > (int)pwin.buttons.size()) return;
            args.push_back({"button", pwin.buttons[(size_t)bt - 1]});
        }
    }
    emit_only = by;
    plugin_emit("window", nullptr, "", args);
    emit_only.clear();
}
// isekur.panel{lines = {up to 3}, sky = 0..1, actions = {{"Label", "/yourcommand ..."}, up to 4}}: what the plugin manager's page for your plugin
// (/plugin, in the terminal and the webchat) shows above its settings: your status lines, a sun and moon (0 day .. 1 night) and buttons. A button runs
// one of YOUR OWN commands (isekur.command) with its arguments, as if the user typed it; any other is left out. isekur.panel(false) clears it,
// isekur.panel() says whether it is set. Call it again to update it: nothing is sent anywhere until the manager asks
static int l_panel(lua_State* L) {
    Plugin* p = self(L);
    if (lua_isnone(L, 1)) return lua_pushboolean(L, !p->panel.lines.empty() || p->panel.sky >= 0 || !p->panel.actions.empty()), 1;
    p->panel = {};
    if (!lua_istable(L, 1)) return 0;
    p->panel.lines = str_list(L, 1, "lines", 3, 120);
    lua_getfield(L, 1, "sky");
    p->panel.sky = lua_isnumber(L, -1) ? std::round(std::clamp<lua_Number>(lua_tonumber(L, -1), 0, 1) * 20) / 20 : -1;
    lua_pop(L, 1);
    lua_getfield(L, 1, "actions");
    if (lua_istable(L, -1))
        for (lua_Integer i = 1; i <= 4; i++) {
            lua_rawgeti(L, -1, i);
            if (!lua_istable(L, -1)) { lua_pop(L, 1); break; }
            lua_rawgeti(L, -1, 1), lua_rawgeti(L, -2, 2);
            std::string lab = lua_type(L, -2) == LUA_TSTRING ? one_line(lua_tostring(L, -2)).substr(0, 16) : "",
                        cmd = lua_type(L, -1) == LUA_TSTRING ? one_line(lua_tostring(L, -1)).substr(0, 200) : "";
            lua_pop(L, 3);
            if (!lab.empty() && cmd.size() > 1 && cmd[0] == '/') p->panel.actions.push_back({lab, cmd});
        }
    lua_pop(L, 1);
    return 0;
}
static int l_inactive(lua_State* L) { lua_pushinteger(L, time(nullptr) - self(L)->c->active_at); return 1; }
static int l_lock(lua_State* L) {  // lock(): locks like /lock when a lock password is set; false: none is
    Core& c = *self(L)->c;
    if (c.lock_on() && !c.locked) c.set_lock(true);
    lua_pushboolean(L, c.locked);
    return 1;
}

bool Core::screen_frame(int w, int h, const char* ui, std::vector<SCell>& g) {
    g.assign((size_t)std::max(0, w) * std::max(0, h), SCell{});
    std::shared_ptr<Plugin> p;
    for (auto& x : plugins)
        if (x->name == screen_by && !x->dead && x->screen_fn != LUA_NOREF) p = x;
    if (!p || g.empty() || g_grid) {  // unloaded, or a frame inside a frame
        if (!p) screen_end();
        return false;
    }
    lua_State* L = p->L;
    lua_rawgeti(L, LUA_REGISTRYINDEX, p->screen_fn);
    lua_createtable(L, 0, 4);
    lua_pushinteger(L, w), lua_setfield(L, -2, "w");
    lua_pushinteger(L, h), lua_setfield(L, -2, "h");
    lua_pushstring(L, ui), lua_setfield(L, -2, "ui");
    lua_pushinteger(L, now_ms() - screen_t0), lua_setfield(L, -2, "t");
    g_grid = &g, g_gw = w, g_gh = h;
    bool ok = call(p.get(), 1, 0);
    g_grid = nullptr;
    if (!ok) screen_end();  // one error, not one a frame
    reap(*this);
    return ok;
}

// the user list of b is painted: a plugin asked (isekur.nicklist_colors) and is on in that channel
bool Core::nicklist_colored(const Buffer* b) const {
    return !nicklist_by.empty() && b->srv && b->type == BT::CHANNEL && truthy(plugin_opt(nicklist_by, "enabled", b->srv, b->name, "off", 'c'));
}

Core::FoldCfg Core::fold_cfg(const Buffer* b) const {
    FoldCfg f;
    if (fold_by.empty() || !b->srv || b->type != BT::CHANNEL || !truthy(plugin_opt(fold_by, "enabled", b->srv, b->name, "off", 'c'))) return f;
    f.on = true;
    f.names = truthy(plugin_opt(fold_by, "names", b->srv, b->name, "off", 'c'));
    f.joins = truthy(plugin_opt(fold_by, "joins", b->srv, b->name, "on", 'c'));
    f.leaves = truthy(plugin_opt(fold_by, "leaves", b->srv, b->name, "on", 'c'));
    f.nicks = truthy(plugin_opt(fold_by, "nicks", b->srv, b->name, "on", 'c'));
    f.hosts = truthy(plugin_opt(fold_by, "hosts", b->srv, b->name, "off", 'c'));
    f.modes = truthy(plugin_opt(fold_by, "modes", b->srv, b->name, "off", 'c'));
    f.kicks = truthy(plugin_opt(fold_by, "kicks", b->srv, b->name, "off", 'c'));
    f.topics = truthy(plugin_opt(fold_by, "topics", b->srv, b->name, "off", 'c'));
    f.quiet = plugin_opt(fold_by, "quiet", b->srv, b->name, "hide", 'c') == "fold";
    return f;
}

// tab{topic, nick, text, action, notice, focus, time, clear}: the plugin's own tab, "*" + its name: opened when it isn't there (you stay
// where you are, unless focus), emptied first with clear and, with text, a line added. tab(): whether it is open. The user closes it like any other
static int l_tab(lua_State* L) {
    Core& c = *self(L)->c;
    std::string name = "*" + self(L)->name;
    if (lua_isnoneornil(L, 1)) { lua_pushboolean(L, c.find(nullptr, name) != nullptr); return 1; }
    luaL_checktype(L, 1, LUA_TTABLE);
    if (c.bufs.empty()) luaL_error(L, "no tabs yet");  // the first one is the console
    auto str = [&](const char* k) {
        lua_getfield(L, 1, k);
        std::string v = lua_isstring(L, -1) ? one_line(lua_tostring(L, -1)) : "";
        lua_pop(L, 1);
        return v;
    };
    auto yes = [&](const char* k) { lua_getfield(L, 1, k); bool v = lua_toboolean(L, -1); lua_pop(L, 1); return v; };
    Buffer* b = c.open(nullptr, BT::QUERY, name);
    if (std::string t = str("topic"); !t.empty() && t != b->topic) b->topic = t, c.dirty = true, c.notify(Ev::BUFFER, b);
    if (yes("clear")) b->lines.clear(), b->scroll = 0, c.dirty = true, c.notify(Ev::CLEAR, b);  // as /clear does
    if (std::string t = str("text"); !t.empty()) {
        std::string nick = str("nick");
        LK k = yes("action") ? LK::ACTION : yes("notice") ? LK::NOTICE : nick.empty() ? LK::INFO : LK::MSG;
        lua_getfield(L, 1, "time");  // a line it kept from before: when it was said
        time_t now = time(nullptr), at = lua_isnumber(L, -1) ? std::clamp((time_t)lua_tonumber(L, -1), (time_t)0, now) : now;
        lua_pop(L, 1);
        bool was = c.quiet_add;
        c.quiet_add = was || at < now;  // an old line doesn't type itself out
        Line l{at, k, nick, t, false, false, true};  // not a highlight: the line it copies has rung already
        std::string id = std::to_string(l.id = ++c.line_seq);
        c.add(b, l);
        c.quiet_add = was;
        if (yes("focus")) c.select(b);
        static bool telling = false;  // a handler that adds a line to its own tab isn't told of that one, or it would never end
        if (!telling) telling = true, c.plugin_emit("tab", nullptr, name, {{"nick", nick}, {"text", t}, {"id", id}}), telling = false;  // last: a handler may close the tab
        return 0;
    }
    if (yes("focus")) c.select(b);
    return 0;
}

// a line as a notification can carry it: no formatting or control characters (an ESC would end the terminal's sequence), n characters at most
static std::string popup_line(const std::string& s, size_t n) {
    std::string out;
    bool cut = false;
    mirc_walk(s, Style{}, [&](uint32_t cp, const Style&) {
        if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) cp = ' ';
        if (n) n--, utf8_put(out, cp);
        else cut = true;
    });
    return cut ? out + "\u2026" : out;
}

std::string popup_seq(const std::string& term, const std::string& prog, const std::string& lc_term, std::string title, const std::string& text, bool any) {
    auto has = [&](const char* s) { return term.find(s) != std::string::npos; };
    if (term == "linux") return "";  // the console would print it
    bool tmux = prog == "tmux" || term.rfind("tmux", 0) == 0;
    bool osc9 = prog == "iTerm.app" || lc_term == "iTerm2" || has("kitty");
    bool osc777 = has("ghostty") || term.rfind("foot", 0) == 0 || prog == "ghostty" || prog == "WezTerm";
    if (!any && (tmux || (!osc9 && !osc777))) return "";  // tmux passes it on only with allow-passthrough
    std::replace(title.begin(), title.end(), ';', ',');   // it ends the title there
    std::string s = osc9 ? "\x1b]9;" + title + ": " + text + "\x07" : "\x1b]777;notify;" + title + ";" + text + "\x07";
    return tmux ? "\x1bPtmux;\x1b" + s + "\x1b\\" : s;
}

std::string popup_body(const std::string& text) {
    std::string o;
    for (char ch : text) o += ch == '&' ? "&amp;" : ch == '<' ? "&lt;" : ch == '>' ? "&gt;" : ch == '\\' ? "\\\\" : std::string(1, ch);
    return o;
}

// popup{title, text, srv, target, desktop, box, secs}: a notification: the desktop's, through the terminal iSekur is on (desktop, the
// default), and/or a box in the terminal and the webchat (box) for secs; a click on the box goes to srv's tab target. false: nothing
// is attached to show it, or the screen is locked (it would show what the lock hides)
static int l_popup(lua_State* L) {
    Core& c = *self(L)->c;
    luaL_checktype(L, 1, LUA_TTABLE);
    auto str = [&](const char* k) {
        lua_getfield(L, 1, k);
        std::string v = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);
        return v;
    };
    auto yes = [&](const char* k, bool def) { lua_getfield(L, 1, k); bool v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1); lua_pop(L, 1); return v; };
    Core::Popup p{popup_line(str("title"), 80), popup_line(str("text"), 300)};
    if (p.title.empty()) p.title = self(L)->name;
    lua_getfield(L, 1, "secs");
    double secs = lua_isnumber(L, -1) ? std::clamp((double)lua_tonumber(L, -1), 1.0, 60.0) : 8;
    lua_pop(L, 1);
    bool desktop = yes("desktop", true) && c.tty, box = yes("box", false) && (c.tty || c.web_up);
    if (c.locked || (!desktop && !box)) { lua_pushboolean(L, 0); return 1; }
    std::string srv = str("srv");
    Buffer* to = nullptr;
    for (auto& s : c.servers)
        if (s->cfg.name == srv)
            to = str("target").empty() ? s->status : c.find(s.get(), str("target"));
    p.buf = to ? to->id : 0;
    if (desktop) c.popup_out.push_back(p);
    if (box) {
        p.until = now_ms() + (long long)(secs * 1000);
        c.popup = p;
        Line l{(time_t)secs, LK::INFO, p.title, p.text};  // the time is how long it stays
        c.notify(Ev::POPUP, to, &l);
    }
    c.dirty = true;
    lua_pushboolean(L, 1);
    return 1;
}

// what the isekur table gets from this file (host.cpp's load registers it)
const luaL_Reg plug::api_ui[] = {
    {"window", l_window}, {"choose", l_choose}, {"copy", l_copy}, {"screen", l_screen}, {"put", l_put}, {"inactive", l_inactive}, {"view", l_view},
    {"lock", l_lock}, {"tint", l_tint}, {"panel", l_panel}, {"sort_tabs", l_sort_tabs}, {"theme", l_theme}, {"nick_color", l_nick_color},
    {"nicklist_colors", l_nicklist_colors}, {"fold", l_fold}, {"tab", l_tab}, {"popup", l_popup},
    {nullptr, nullptr}};
