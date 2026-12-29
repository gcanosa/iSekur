// Terminal frontend (termbox2).
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "core.h"

struct Core;
struct Buffer;
struct Theme;
std::vector<std::string> help_text(const Theme& T, const std::string& block, int avail);  // /help's rows as text (the tests)
struct Tui {
    Core& c;
    explicit Tui(Core& core) : c(core) {}
    bool init(std::string& err, int fd = -1);  // fd: a terminal from isekur --attach
    void shutdown();
    void fds(int& tty, int& resize);
    void on_readable();  // drain pending terminal events
    void draw();
    bool remote = false;  // the terminal is over SSH: this machine's desktop isn't the user's
    long long ts_anim_until = 0;  // timestamp_hover: a time fading in or out, redraw ~30 times a second until then

    int blink_wait() const;      // ms to the next on/off of a blinking cursor (-1: none is drawn)
    bool blink_flipped() const;  // it is due: draw again
    bool in_selecting = false;                  // a drag over the input line (main's loop: input_edge while it lasts)
    void input_edge();                          // that drag at an edge: scroll one character that way

private:
    friend struct TuiTest;  // tests/test.cpp presses keys
    std::u32string input;
    int typed_id = 0;  // the tab the input line was last typed in (+typing goes there)
    size_t cur = 0;
    std::map<int, std::pair<std::u32string, size_t>> drafts;  // tab id -> its unsent input line and cursor
    int input_id = 0;  // the tab input belongs to
    void sync_input();  // the active tab changed: park input under the old one, bring back the new one's
    std::string paste;  // a multi-line paste waiting for y/n
    std::string confirm;  // "question\n/command" from a menu, waiting for y/n
    std::string confirm_title;  // the menu item that asked
    size_t back = 0;  // Up/Down: how far back in the tab's sent lines (Buffer::sent), 0: at what you type
    std::u32string unsent;  // what was on the line when Up left it: Down brings it back
    bool browsing() const;  // the line is the history entry Up/Down brought back, unedited
    std::map<std::string, std::string> keymap;
    void apply_cfg();  // mouse, colors, keys
    void load_keys();  // defaults + [keys]; again after /set keys.*  // "M-Right" -> "next_tab"
    std::string panels_of;  // the theme nicklist, tabbar and topicbar were set from
    bool nicklist = true, topicbar = true, tabbar = true, truecolor = true, mouse_on = true;
    // timestamp_hover = term | both: the time shows only on the line under the mouse (moves come with mode 1003)
    bool ts_hover = false, hover_in = false;
    int hover_x = -1, hover_y = -1;
    const void* hover_line = nullptr;  // only compared, never read: a line gone just stops matching
    const void* fade_line = nullptr;
    long long hover_at = 0, fade_at = 0;
    void hover_set(const void* l);
    double hover_alpha(const void* l) const;
    void set_mouse();  // the input mode, and 1003 (every move) while timestamp_hover wants it
    bool zen = false;  // the focus view (Core::view) is on the terminal: no bars, no nicklist, a centered chat (set by draw())
    int top_row() const { return zen ? 1 : (topicbar ? topic_h : 0) + tab_h; }  // first chat row, under the topic and tab bars
    int tab_h = 1;  // tab bar rows, set by draw() (0 with tab_bar_position = left)
    // tab_bar_position = left | right: the tabs as a tree in side_w columns from side_x, a │ at sep_x, the chat from chat_x
    // to chat_end (side_w 0: tabs on top)
    int side_w = 0, side_x = 0, sep_x = -1, chat_x = 0, chat_end = 0, side_top = 0, side_act = -1;  // side_top: first row shown; side_act: the tab it last scrolled to
    bool wdrag_moved = false;  // ...and the width changed: only then is it saved (a click would pin the theme's)
    char wdrag = 0;  // dragging a │: t the side tab list's, n the nicklist's; the width follows the mouse, saved on release
    // topic bar: wheel scrolls it sideways, a click unfolds it, a double click edits it
    int topic_h = 1, topic_off = 0;
    bool topic_open = false;
    const Buffer* topic_buf = nullptr;
    long long click_ms = 0;
    long long chat_click_ms = 0;
    long long nick_click_ms = 0;  // a nick opens a query on a double click: one stray click does nothing
    std::string nick_click;
    std::vector<std::string> nick_sel;  // the nicklist's selection: a click picks one, shift/ctrl+click adds or drops
    int chat_click_y = -1;
    std::string word_at(int x, int y) const;
    // drag in the chat selects text, copied on release (OSC 52)
    int sel_x0 = -1, sel_y0 = 0, sel_x1 = 0, sel_y1 = 0;
    bool selecting = false;
    bool in_sel(int x, int y) const;
    void copy_sel();
    void copy_text(const std::string& s);       // OSC 52 and "Copied N characters"
    void open_link(const std::string& url);     // the browser of this machine (copied over SSH)
    std::u32string shown_input() const;         // the input line as drawn (a password typed: *s)
    void copy_input(size_t a, size_t b);        // input[a, b) to the clipboard
    size_t input_at(int x) const;               // the input character under column x
    int in_px = -1, in_off = 0, in_w = 1;       // where the input line's text starts, its scroll (columns) and width, as last drawn (-1: not drawn)
    int in_drag_x = 0;                          // the mouse's column in a drag over the input line
    size_t isel_a = 0, isel_b = 0;              // a drag over the input line: from, to
    void option_note(uint32_t ch);              // a Mac Option symbol typed: once, how to make Option Alt
    bool option_noted = false;
    // the chat rows of the last draw, so a copy is the lines' text ("00:08 nick text"), not the screen's padding.
    // id: the line it shows (rows of one id join up), -2 the "new" marker (never copied). bx..bend: its text
    struct CopyRow { int y, x0, bx, bend, id; bool first; std::string ts, marker; int tsx0, tsx1; };
    std::vector<CopyRow> crows;
    // eventshidemgr (isekur.fold): a run of joins, parts and quits is one row; a click opens it. fold_open: the runs opened (tab id,
    // the number of the run's first line), all closed again when another tab comes up. fhits: those rows as last drawn
    std::set<std::pair<int, long long>> fold_open;
    int fold_tab = -1;
    struct FoldHit { int y, x0, x1, bid; long long key; };
    std::vector<FoldHit> fhits;
    bool fold_hov = false;  // the pointer is on one of those rows (it is drawn in reverse); a move onto one or off one redraws
    // clickable regions from the last draw(): tabs, activity numbers, nicks
    struct Hit { int y, x0, x1; int tab; std::string nick; };
    int tab_drag = -1;  // the id of the tab pressed on: released on another of its server's tabs, it moves there
    int tab_drop = -1;  // while dragging one: the id of the tab it would land on (drawn reversed)
    std::pair<Buffer*, int> drop_at(int x, int y);  // the dragged tab and its /move N if released there, else {nullptr, 0}
    std::vector<Hit> hits;
    int nl_x = -1, nl_scroll = 0;  // the focused nicklist's │ column (-1: none)
    int nl_x0 = 0, nl_x1 = 0;      // ...and its list's columns [nl_x0, nl_x1)
    bool nl_left = false;          // nicklist_side = left
    int sel_lo = 0, sel_hi = 0;    // the chat text's columns a drag selects and copies in
    // right click on a nick or a channel tab: a menu of commands ("" label = separator); Up/Down/Enter or a click
    struct Menu { int x = 0, y = 0, sel = 0; std::string nick; std::vector<std::pair<std::string, std::string>> items; int buf = 0; };  // buf: the tab a tab menu was opened on, where its commands run (0: the active one)
    int confirm_buf = 0;                        // the same for the question a menu item asked
    Buffer* tab_by_id(int id) const;            // a menu's tab: 0 is the active one; null when it closed meanwhile
    Menu menu;  // items.empty() = closed
    void open_menu(const std::string& nick, int x, int y);
    const Buffer* nl_buf = nullptr;
    // nick completion
    std::vector<std::string> comp;
    size_t comp_i = 0, comp_start = 0;
    bool completing = false;

    void key(int mod, int key, uint32_t ch);
    bool guide_tab() const;  // the *guide tab is shown: Left/Right and clicks turn its pages
    void draw_chat(Buffer* b, int x, int y, int w, int h);  // a tab's lines in that box
    void draw_nicks(Buffer* b, int sx, int x0, int xend, int top, int h, bool focus);  // its │ at sx, the list in [x0, xend)
    struct Box { int x = 0, y = 0, w = 0, h = 0; bool in(int px, int py) const { return w && px >= x && px < x + w && py >= y && py < y + h; } };
    Box other;  // /split: where the unfocused pane was drawn (a click there focuses it, the wheel scrolls it)
    // /split: the first (left/top) pane's share in per mille; a drag on the divider (the │ column, or the lower
    // pane's title row) moves it. div_x / div_y: where the divider was drawn, -1 = none
    int div_x = -1, div_y = -1;
    bool div_drag = false, div_moved = false;
    // a prompt box over the middle of the screen (passwords, the lock screen)
    void draw_dialog(int W, int H, const std::string& title, const std::vector<std::string>& info, const std::string& label,
                     bool hidden, const std::u32string& in, size_t at, const std::string& hint, int dx = 0, int dy = 0, char kind = 0);
    // the close button (× or the red dot) drawn this frame, and which box it closes: s settings, t theme, f find,
    // a a question, c a yes/no, p the paste check (0: none, the lock's are only the look)
    struct XBtn { int y = -1, x0 = 0, x1 = -1; char kind = 0; };
    XBtn xbtn;
    void close_box();
    void present();          // draw()'s end: isekur.popup's box over whatever it drew, then the frame goes out
    void draw_popup();
    void desktop_popup(const Core::Popup& p);
    Box pop_box;             // where that box is (w 0: none), for clicks
    int pop_x0 = -1, pop_x1 = -1;  // its close button's columns
    void draw_lock(int W, int H, long long ms);  // the lock screen; ms: how far into Core::lock_anim
    std::u32string lock_in;  // the lock screen's password, apart from the input line
    long long peek_at = 0;  // locked under a screensaver: the password box is over it since (last key), 0 = only the screensaver
    std::vector<uint8_t> pass_dots;  // how many dots each typed password character shows
    void mouse(int mod, int key, int x, int y);
    // /set alone: every setting in a window over the chat; categories left, keys right, a search on top
    struct SetWin {
        bool open = false, editing = false, searching = false;  // searching: "/" was typed, keys go to the search
        int focus = 1, sel = 0, top = 0, ctop = 0;  // focus: 0 categories, 1 keys; ctop: the first category shown
        std::string cat;                           // the chosen category ("" All, "general/Look", "server.x"...)
        std::u32string q, ed;                      // the search; the value being edited
        size_t ecur = 0;
        std::string msg;                           // the last thing done, under the list
        int x0 = 0, y0 = 0, w = 0, h = 0, nav_w = 0, list_y = 0;  // where it was drawn, for the mouse
        long long click_ms = 0;
        bool to_servers = false;                   // /servers: opens at the first server's category
        bool plist = false;                        // Enter on perform: its commands, one per row (editing: one of them)
        int psel = 0;                              // ...the one chosen (its size: the "add a command" row)
    };
    SetWin sw;
    void draw_settings(int W, int H);
    void settings_key(int mod, int k, uint32_t ch);
    void settings_mouse(int k, int x, int y);
    void settings_preset(const std::string& srv);  // p: perform's presets for that network, in a menu
    void settings_login(const std::string& srv);   // l: how that network logs in (/login), in a menu
    // /theme alone: the installed themes and the catalog's in a box, a filter on top; moving previews them (the webchat too)
    struct ThemeWin {
        bool open = false;
        std::u32string q;
        std::string orig;  // Esc goes back to it
        int sel = 0, top = 0, x0 = 0, w = 0, list_y = 0, rows = 0;
        long long click_ms = 0;
        std::string del;  // uninstall this one? (y/n)
    };
    ThemeWin tw;
    // the rows: 'h' a group's header, 'n' a note (both never picked), 'i' an installed theme, 'a' one the catalog has
    struct ThemeRow { char kind; std::string name; };
    std::vector<ThemeRow> theme_list() const;  // what the filter matches
    int theme_row(const std::vector<ThemeRow>& l, int at, int step) const;  // the pickable row at `at`, else the next that way; -1: none
    void theme_find(const std::string& name);  // the cursor on that theme, else the first one
    void theme_move(int at, int step);         // ...there, previewing it
    void draw_themes(int W, int H);
    void theme_key(int k, uint32_t ch);
    void ask_exit(std::string msg, bool restart = false);  // /exit, Alt+Q, /restart
    void theme_mouse(int k, int x, int y);
    // Ctrl+G / Alt+J: go to a tab by typing part of its name (channel, query, network)
    struct FindWin {
        bool open = false;
        std::u32string q;
        int sel = 0, top = 0, x0 = 0, w = 0, list_y = 0, rows = 0;
    };
    FindWin fw;
    // Ctrl+C's palette over the input line: shows while the cursor is in the color code it put there (\x03, \x03NN, \x03NN,BB).
    // fg/bg -1: none; b/u/i: bold, underline, italic, put before the code
    struct Pal {
        bool open = false, on_bg = false, b = false, u = false, i = false;
        bool guard = false;              // the closing \x03 has \x02\x02 after it (a digit follows: it would read as a color)
        int fg = -1, bg = -1, x0 = -1, y0 = 0, w = 0, h = 0;
        size_t close_at = std::u32string::npos;  // a selection wrapped: its closing \x03
        std::u32string seen;             // the code's digits as last read: typed ones move the highlight
    };
    Pal pal;
    bool pal_more = false;               // the palette shows the extended colors too (16-98): kept for the next Ctrl+C
    bool isel_keep = false;              // a finished drag over the input line still selects it: Ctrl+C colors that part
    size_t pal_code() const;             // the \x03 the cursor is in the code of, npos if none
    bool pal_on();                       // shows (closed when the cursor left its code)
    void pal_open();                     // Ctrl+C: the code at the cursor, or around the selection
    void pal_put();                      // the pick into the line
    bool pal_key(int k, uint32_t ch);    // false: not its key
    void pal_mouse(int x, int y);
    void draw_pal(int W, int y);         // above row y
    std::vector<Buffer*> find_list() const;  // the tabs the filter matches: own name first, then by network
    void draw_find(int W, int H);
    void find_key(int k, uint32_t ch);
    void find_mouse(int k, int x, int y);
    // /keys, F1, Alt+K: every key binding as keycaps, by group, from the live keymap ([keys] included)
    // a row picked (Enter, a click) learns a key: act is the action, got the key or two pressed, btn the button Tab is on
    struct KeysWin {
        bool open = false;
        int top = 0, rows = 0, n = 0, x0 = 0, w = 0, list_y = 0, sel = -1, btn = 0, btn_y = -1;
        std::string act, desc, msg;
        std::vector<std::string> got;
        std::vector<std::pair<int, int>> bx;  // the buttons' columns as last drawn
    };
    KeysWin kw;
    std::string chord;  // the first key of a two-key binding, waiting for the second
    bool is_prefix(const std::string& spec, const char* act = nullptr) const;
    void draw_learn(int W, int H);
    void learn_act(int btn);  // 0 Replace, 1 Add, 2 Default, 3 Cancel
    void keys_mouse(int mod, int k, int x, int y);
    // /plugin alone: the installed plugins and the catalog's, a tab each; c configures one, per scope
    struct PlugWin {
        bool open = false, avail = false;  // avail: the Available tab
        int sel = 0, top = 0, rows = 0, x0 = 0, w = 0, list_y = 0, tab_y = 0, tab_mid = 0;  // tab_mid: Installed | Available
        std::string cfg;                   // configuring this plugin ("" = the lists)
        int scope = 0;                     // index into Core::plugin_scopes()
        bool editing = false;
        std::u32string ed;
        std::string ask;                   // remove this one? (y/n)
        std::vector<std::array<int, 3>> pbtn;  // the plugin's panel buttons as last drawn: y, x0, x1
        std::string about;                 // the About box of this one (a)
        long long mark = -1;               // mb->added when an action ran: mb's newest line since then is the message
        Buffer* mb = nullptr;
        long long click_ms = 0;
    };
    PlugWin pw;
    // a plugin's window (isekur.window, the radio's): Core::pwin is what it shows, this is where the cursor is
    struct PWinUi { bool live = false, filtering = false; int fy = -1, ty = -1, sy = -1, bar0 = 0, barn = 0, cur = 0, top = 0, rows = 0, rowh = 1, x0 = 0, w = 0, list_y = 0, btn_y = 0, last_sel = -1, last_tab = -1; long long click_ms = 0; std::vector<std::pair<int, int>> bx, tx; std::u32string q; std::string last_query, last_list; };  // cur: the row's number in the plugin's list; top: the first row shown, counted among those q lets through; rowh: screen rows for one (2 with subs); tx: the tabs' columns; last_*: what the plugin said last, so only a change moves ours
    PWinUi pu;
    // a plugin's question (isekur.choose, API 16): the box over everything. The cursor is ours (Core::choices.front().sel is where it starts)
    struct ChoiceUi { std::string key; int sel = 1, y0 = 0, x0 = 0, w = 0; long long at = 0; std::u32string text; size_t cur = 0; };  // y0: the screen row of the first item; at: when it came up; text, cur: the field's
    ChoiceUi cu;
    void draw_choice(int W, int H);
    void choice_key(int mod, int k, uint32_t ch);
    void choice_mouse(int mod, int k, int x, int y);
    void draw_pwin(int W, int H);
    std::vector<int> pwin_vis() const;  // the rows (1-based) the filter lets through
    void pwin_do(const std::string& action, int bt = 0);
    void pwin_key(int k, uint32_t ch);
    void pwin_mouse(int k, int x, int y);
    void draw_plugins(int W, int H);
    void plugin_key(int k, uint32_t ch);
    void plugin_mouse(int k, int x, int y);
    void plug_run(const std::string& cmd);
    // /logs: the log browser. Left the tree (network > channel or query > days), right the day's lines or what a
    // search found; a find line on top, a calendar of the days a channel has logs (c)
    struct LogNode { int lvl; std::string net, name; int file, n; };  // lvl 0 network, 1 channel/query, 2 a day (file)
    struct LogItem { int file; size_t line; const Line* l; };       // l null: a day's heading (search results)
    struct LogWin {
        bool open = false;
        int focus = 0, back = 0;  // 0 the tree, 1 the log, 2 the find line, 3 the calendar; back: where Esc leaves the find line for
        std::vector<LogFile> files;
        std::set<std::string> unfolded;  // "net", "net\tname"
        int sel = 0, ttop = 0;           // the tree
        int file = -1;                   // the day shown
        std::vector<Line> lines;
        bool cut = false;                // only its last 32 MB
        std::u32string q;
        bool events = true;              // joins, parts, quits, nick changes shown
        bool searched = false, more = false;  // the right side lists a search's hits (more: there were more than shown)
        std::string found_in;            // what was searched: "#c" or "network"
        size_t found_days = 0;
        std::vector<LogHit> hits;
        std::vector<LogItem> view;
        int cur = 0, ltop = 0;           // the log's cursor and its first item on screen
        std::string msg;                 // the last thing that went wrong, on the hint row until the next key
        bool ok = false;                 // ...or went right (an export, a delete)
        std::string ask;                 // delete these? (y/n): the question
        LogNode del{};                   // ...what: lvl 0 a network, 1 a channel or query, 2 a day; lvl -1 every log
        int cy = 0, cm = 0, cd = 0;      // the calendar's year, month (1-12) and day
        std::string cnet, cname;         // ...of this channel
        // where it was drawn, for the mouse
        int x0 = 0, y0 = 0, w = 0, body_y = 0, rows = 0, xd = 0, find_x = 0, cal_x = 0, cal_y = 0;
        std::vector<int> row_item;       // the log rows: which item each shows (-1 none)
        long long click_ms = 0;
    };
    LogWin lw;
    std::vector<LogNode> log_tree() const;
    void logs_init();
    void logs_open(int file, long line);  // line: its index, -1 the top, -2 the end
    void logs_view();                     // view from lines (filtered) or hits
    void logs_search();
    void logs_select(int file);           // the tree shows and selects that day
    void logs_cal();                      // the calendar, at the tree's channel
    void logs_delete();                   // lw.del, once the y (and the lock password, for more than a day) said so
    void draw_logs(int W, int H);
    void logs_key(int k, uint32_t ch);
    void logs_mouse(int k, int x, int y);
    // /ban, /bans: a channel's ban list (or exceptions, invite exceptions, quiets) in a box: who set each ban and when.
    // Letters are commands (u unban, a add, r reload, s sort, Tab the next list, / filter)
    struct BanWin {
        bool open = false, filtering = false, adding = false;
        int buf = 0;                  // the channel's tab
        char sort = 't';              // t newest first, m mask, s who set it
        bool rev = false;
        std::string sel;              // the selected mask (it stays through a reload)
        std::string ask;              // unban this one? (y/n)
        std::u32string q, ed;         // the filter; the mask being added
        int top = 0, rows = 0, x0 = 0, w = 0, list_y = 0, head_y = 0, tab_y = 0, filter_y = 0, mask_w = 0;
        std::vector<std::pair<int, int>> tabs;  // each list kind's columns, in Server::chanmodes order
        std::string kinds;
        long long click_ms = 0;
    };
    BanWin bw;
    void draw_bans(int W, int H);
    void bans_key(int k, uint32_t ch);
    void bans_mouse(int k, int x, int y);
    void draw_keys(int W, int H);
    void keys_key(int mod, int k, uint32_t ch);
    bool action(const std::string& a);
    void complete();
    size_t taken_to(size_t from, const std::u32string& w) const;
    // live list under the input line: config keys after "/set ", commands while
    // typing the first word or after "/help ", then the command's usage with the field being typed marked, over what fits there
    struct Sugg { std::string word, sep, val; bool last = false, info = false; std::vector<std::pair<size_t, size_t>> at = {}; bool bad = false; };  // last: nothing follows it (a /set value), so no space after it; info: shown, never taken; at: the marked fields in sep, bad: what's typed can't be one
    int suggest(std::vector<Sugg>& out) const;  // where Tab replaces from; -1 none, -2 shown only
    int sugg_y = 0, sugg_n = 0, sugg_off = 0;  // where the list was drawn, for a click on a row: its first row, how many, the first one's number
    int sugg_sel = -1;  // Up/Down highlight in that list, -1 = none; Enter or Tab puts it in the input line
    void submit();
    int chat_height() const;
};
