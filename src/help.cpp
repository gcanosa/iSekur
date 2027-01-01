// Command reference: /help, /help <command>, and the list Tab completes from.
#include "core.h"
#include <algorithm>
#include <cstring>
#include <set>

// mIRC colors, so the terminal and the webchat both show them
#define BOLD "\x02"
#define RESET "\x0f"
#define C_DIM "\x03" "14"        // grey

static const std::vector<CmdInfo> CMDS = {
    // ---- Connection
    {"server", "Connection", "host [port] [-tls] [-noverify] [-name name] [-nick nick] [-host vhost] [-cap|-nocap] [-cmdspeed ms] [-cmdmax n] [-noproxy] [-4|-6] [-wsproto auto|text|binary] [-rawlog] [-login method] [-save] [-noconnect] | rename [old] [new] | del name", "Connect to a new server, rename or delete one",
     "Opens a server tab and connects. With -tls the port defaults to 6697, otherwise 6667. The options can come before the address too, as in irssi: /server -host vhost.example.org irc.sekurnet.org 6697 -tls. "
     "-noverify skips the certificate check (self-signed servers). -name is its [server.<name>] "
     "(default: the host), -nick its own nick (default: [general] nick), -host the local hostname or IP to connect from "
     "(a vhost: a name is looked up and its address of the server's family (IPv4 or IPv6) used, so either works as long as the machine has it and the server has an address of that family; kept as "
     "server.<name>.vhost; over a proxy it is the address the proxy sees, and ssh gets it as -b; DCC downloads connect from it and DCC offers carry it), "
     "-nocap skips the IRCv3 capability negotiation (CAP LS) for a server or bouncer that chokes on it: no SASL then, NickServ still works; -cap puts it back "
     "(server.<name>.cap). -cmdspeed is the milliseconds between commands once the flood protection starts and -cmdmax how many go out at once before it does "
     "(this network's flood_interval_ms and flood_burst; 0 ms: no protection). -noproxy connects direct whatever a proxy plugin says (server.<name>.noproxy). "
     "-4 or -6 connects over IPv4 or IPv6 only: the name is looked up for that family alone, and a server with no address of it is an error, not a try of the other one "
     "(server.<name>.ip_version = 4, 6 or auto; the last of -4 and -6 wins, and /set server.<name>.ip_version auto goes back to either; over a proxy it is the connection to the proxy, "
     "and ssh gets it as -4 or -6). "
     "-rawlog opens the /rawlog tab before it connects, so the handshake is in it (not kept). -login sasl, cert, nickserv or password asks for that login "
     "before it connects (see /login). -noconnect only adds it (with -save it is kept): /connect name connects it later, and the webchat's Servers window uses it for its Save button. An IPv6 address works bare or "
     "in brackets with its port: /server [2001:db8::1]:6697 -tls (named 2001-db8--1). A ws:// or wss:// URL as the host "
     "is IRC over WebSocket (IRCv3), for a network that only listens that way or sits behind an HTTPS proxy: the scheme "
     "says TLS, the URL the port (443 or 80 without one) and the path, -noverify still applies. "
     "-wsproto text or binary offers only that WebSocket subprotocol (text.ircv3.net, binary.ircv3.net) and sends that kind of frame; auto, the default, offers both and the server picks "
     "(server.<name>.ws_protocol). A network with a legacy encoding wants binary: a text frame has to be UTF-8. "
     "Without -save the "
     "server is temporary: it stays out of /servers and the config, /save leaves it out, and it is gone at the next start. "
     "/autojoin snap saves it with its channels, and so does -save (written at once, as in /server irc.sekurnet.org 6697 -tls -name sekurnet -save, "
     "or /server sekurnet -save for one already open); so does anything else that saves a network's keys, like /autojoin add or /login. Naming a server you already have "
     "reconnects it. Twitch chat works too: /server irc.chat.twitch.tv 6697 -tls -name twitch -nick "
     "yourlogin, then /set server.twitch.password oauth:yourtoken and /connect twitch; /join #streamer "
     "(lowercase is done for you). Names, colors, badges, subs, raids, timeouts and room modes show up; "
     "WHOIS, DCC and Twitch's /ban /timeout don't exist over its IRC. A server that asks for TLS "
     "(IRCv3 STS) gets it: iSekur reconnects with TLS on the port it names, and remembers that for as long "
     "as the server says (the sts file next to the config; delete it to forget). /server rename gives a network a new name: "
     "its [server.<name>] in the config (saved at once, comments kept), its tab, its logs folder and kept history follow, "
     "no reconnect needed (the name is only yours, and what the tabs show; a network added without -name shows its own). Without the names it asks, for the tab you're in; the settings window's "
     "name row and r do the same.",
     {"/server irc.sekurnet.org 6697 -tls -name sekurnet -save", "/server irc.sekurnet.org 6697 -tls -name sekurnet -save -noconnect", "/server irc.sekurnet.org 6697 -tls", "/server wss://irc.sekurnet.org/ws", "/server rename sekurnet sn", "/server irc.sekurnet.org", "/server 10.0.0.5 6697 -tls -noverify", "/server irc.sekurnet.org 6697 -tls -host vhost.example.org", "/server irc.sekurnet.org 6697 -tls -6", "/server irc.sekurnet.org 6697 -tls -cmdspeed 1000 -cmdmax 8 -rawlog",
      "/server irc.chat.twitch.tv 6697 -tls -name twitch -nick mylogin"}},
    {"twitch", "Connection", "[token]", "Open the Twitch chat tab",
     "Opens the tab of your Twitch server (any [server.<name>] on twitch.tv; made as [server.twitch] if "
     "there's none). Already set up: asks to connect. Otherwise it says what's missing (your login and an "
     "OAuth token with chat:read and chat:edit) and asks for them, so the token never lands in your input "
     "history. They're kept like /set does: /save writes them to the config. /twitch token shows how to get "
     "a token: register an app at dev.twitch.tv/console (redirect http://localhost), open Twitch's sign-in "
     "link with its Client ID, approve, and copy access_token from the address bar. Once connected, "
     "/join streamer joins the chat of twitch.tv/streamer; /autojoin add #streamer and /save keep it.",
     {"/twitch", "/twitch token", "/join somestreamer"}},
    {"connect", "Connection", "[name]", "Reconnect a configured server",
     "Connects the server of the current tab, or the [server.<name>] you give.",
     {"/connect", "/connect sekurnet"}},
    {"servers", "Connection", "[name]", "Manage your servers",
     "The terminal: the settings window at the first server (or the one you name; Edit network in a server tab's menu does that), where c connects the selected one, l sets how it logs in (SASL, NickServ, a certificate, a server password: /login), r renames it, x deletes "
     "it (it asks first), n adds one (kept in the config; it asks how it logs in, then connects, or \"No login: save only\" adds it without connecting) and p adds a login preset (X, Q, eggdrop, IdleRPG); its keys edit it, On connect has the user modes and /perform's commands. The webchat: the Servers window (the server-rack button), "
     "with a Login section: the method, then its account and password, or the certificate; for a new network Save adds it to the config and Connect adds it and connects, and \"Connect at startup\" is each network's autoconnect. Elsewhere it "
     "lists them. A network still on a legacy charset: /set server.sekurnet.encoding iso-8859-9 (any iconv name), used from its next connect.",
     {"/servers", "/servers sekurnet"}},
    {"login", "Connection", "sasl|cert|nickserv|password|none", "How this network logs you in",
     "Asks for what the method needs and saves it for the network of this tab; passwords are hidden and kept encrypted in the config. "
     "sasl: your services account (account name, password), used while connecting; SCRAM instead of PLAIN: /set server.sekurnet.sasl_mech SCRAM-SHA-256 (left empty, a server that lists its mechanisms without PLAIN gets SCRAM-SHA-256 or EXTERNAL). "
     "cert: a .pem client certificate (CertFP, SASL EXTERNAL); a key in its own file: /set server.sekurnet.key. "
     "nickserv: /msg NickServ IDENTIFY when it connects, for networks without SASL. password: the server password, for a bouncer "
     "(ZNC user/network:pass). soju: a SASL login with just your user name adds every network you have there as a server of its own "
     "(added and removed as you change them in soju, with /msg BouncerServ; /set server.name.bouncer_networks off stops it); a user name "
     "written user/network connects to that one network. A new login replaces the one the network had, none removes it. It is used from the next connect "
     "(/reconnect). A new network can ask first: /server host -login sasl. In /servers: l. The webchat's Servers window has a Login section for the same.",
     {"/login sasl", "/login nickserv", "/login none", "/server irc.sekurnet.org 6697 -tls -name sekurnet -login sasl"}},
    {"perform", "Connection", "[add <command> | set N <command> | del N | move N M | preset <name>]", "Commands run when the server connects",
     "Without arguments, lists this server's on-connect commands (passwords as ********). They run in order once "
     "connected, after the user modes (umodes = +ix) and before autojoin; $nick is your nick. add / set / del / move "
     "change the list and write it to the config at once: one perform = line per command in [server.x], encrypted when it has a password in it (a login, ident, /oper). "
     "preset asks what a login needs and adds it: undernet (X), quakenet (Q), eggdrop (ident), idlerpg. "
     "X and Q also add +x, and with join_wait on (the default) the channels are joined once the hidden host is set "
     "(10s at most). Also in /servers (Enter on perform, p: a preset) and the webchat's Servers window.",
     {"/perform", "/perform preset undernet", "/perform add /msg MyBot ident s3cret", "/perform add /oper me s3cret", "/perform del 2",
      "/set server.sekurnet.umodes +i"}},
    {"autoconnect", "Connection", "[on|off]", "Connect this server when iSekur starts",
     "Without arguments, says whether this tab's server connects at startup. on / off change it and write it to "
     "the config at once ([server.<name>] autoconnect). Also in a server tab's right-click menu.",
     {"/autoconnect", "/autoconnect off"}},
    {"reconnect", "Connection", "[message]", "Drop and connect again",
     "Quits this server (with the message, else quit_message) and connects again right away; "
     "the channels are joined again. Also in the menu of a right click on a server tab.",
     {"/reconnect", "/reconnect brb, new config"}},
    {"disconnect", "Connection", "[message]", "Quit this server, keep the tabs",
     "Sends QUIT to the server of the current tab and does not reconnect. Its tabs stay open; "
     "one that is down and keeps trying stops trying (Stop reconnecting in the menu of a right click on its tab). "
     "/connect brings it back and rejoins the channels.",
     {"/disconnect", "/disconnect brb, rebooting"}},
    {"quit", "Connection", "[message]", "Quit the server of this tab",
     "Sends QUIT to the server of the tab you're on, like /disconnect: its tabs stay and /connect comes back. "
     "In a tab with no server (the home tab) it does nothing. To close iSekur, use /exit.",
     {"/quit", "/quit see you tomorrow"}},
    {"exit", "Connection", "[-y] [message]", "Quit every server and close iSekur",
     "Sends QUIT everywhere (with the message, else quit_message) and exits. While a network is connected it "
     "asks first; -y doesn't ask. With a lock password (/lock on) it asks for that too, -y or not, so an "
     "unlocked terminal or an open webchat can't close iSekur. Alt+Q (Option+Q on a Mac) does the same. To keep "
     "iSekur running in the background instead, use /detach or Alt+D (Option+D on a Mac).",
     {"/exit", "/exit see you tomorrow", "/exit -y"}},
    {"restart", "Connection", "[-y] [message]", "Quit every server and start iSekur again",
     "Like /exit, then iSekur runs again from the same place with the same options, except --safe and --noautoconnect (so an "
     "upgrade, brew or make install, takes effect): every network is left with a QUIT and joined again when it is back, the webchat and the BNC "
     "start again, and a terminal attached with --attach or Alt+D is taken to the new one by itself. Each tab "
     "starts empty (the logs keep what was said) and settings not saved with /save are lost. It asks first like /exit "
     "(-y doesn't, the lock password does), and does nothing if the program it was started from is gone. "
     "The webchat page reconnects by itself; reload it after an upgrade to get the new page.",
     {"/restart", "/restart brb, new version", "/restart -y"}},
    {"nick", "Connection", "newnick", "Change your nickname",
     "Changes your nick on the server of the current tab; /nick alone shows it. When disconnected, it is used on the next connect. "
     "iSekur remembers it per network ([server.x] last_nick, written to the config at once), so "
     "reconnects and restarts use it; /set nick (or server.x.nick) goes back to the configured one. "
     "If it is in use when you connect you get altnick (nick_), and your nick back by itself once it is free: iSekur watches it with MONITOR, or ISON every "
     "30 seconds. A /nick to another one stops that until the next connect; /set keep_nick off turns it off everywhere, "
     "/set server.x.keep_nick off on one network. /ghost doesn't wait.",
     {"/nick ethernet", "/nick ethernet_away"}},
    {"ghost", "Connection", "", "Disconnect the old connection that has your nick",
     "When your nick was in use as you connected (your old connection, not timed out yet), this asks NickServ to disconnect "
     "whoever has it (GHOST), and iSekur takes it back (keep_nick). The nick has to be yours: log in first, or have nickserv_pass set. "
     "iSekur suggests it when you are logged in, and never does it by itself: it could be you, on another device.",
     {"/ghost"}},
    {"setname", "Connection", "real name", "Change your real name without reconnecting",
     "Sends SETNAME on servers with IRCv3 setname; others see it in WHOIS and the webchat nick list's tooltip. "
     "It lasts until you disconnect: /set realname keeps one for the next connect.",
     {"/setname Gerardo from SekurNet"}},
    {"avatar", "Connection", "[https://address|off|nick]", "Your picture, for the people whose client shows them",
     "Sets the picture others see next to your name, on servers that have avatars (IRCv3 metadata). It is an https:// address, kept for "
     "this network (avatar_url; /set avatar_url gives every network one). off takes it away, a nick shows theirs, alone it shows yours. "
     "The webchat draws the pictures; your browser loads each from the site its owner chose, which sees your address. "
     "/set avatars off turns all of it off, /set server.x.avatars off on one network.",
     {"/avatar https://example.org/me.png", "/avatar off", "/avatar ethernet"}},
    {"auth", "Connection", "", "Log in with SASL now",
     "Starts the SASL login of this network (/login sasl, or a certificate) while you are connected. You rarely need it: if you connected "
     "while services were down, or SASL failed, iSekur logs in by itself when the server announces SASL again (IRCv3 cap-notify, "
     "CAP NEW). Suggested by Koragg, as in WeeChat.",
     {"/auth"}},
    {"register", "Connection", "[email]", "Register your nick as an account on this server",
     "On servers with IRCv3 account registration (draft/account-registration), asks for a password (hidden) "
     "and registers your current nick. Some servers need an email, and some send a code to it: /verify finishes "
     "then. Once it works, sasl_user and sasl_pass are set for this server: /save logs you in with SASL from then "
     "on. Elsewhere, use /msg NickServ REGISTER.",
     {"/register", "/register me@example.org"}},
    {"verify", "Connection", "account code", "Finish a /register with the emailed code",
     "Sends the code the server emailed after /register (IRCv3 VERIFY).",
     {"/verify ethernet 4f2a9c"}},

    // ---- Chat
    {"join", "Chat", "#channel [key]", "Join a channel",
     "The # is added when you leave it out. Give the key for channels with +k.",
     {"/join #sekurnet", "/j linux", "/join #private s3cret"}, "j"},
    {"autojoin", "Chat", "[add|del] [#channel [key]] | snap [here] | auto [on|off]", "Channels joined when the server connects",
     "Without arguments, lists this server's autojoin channels. add / del change the list, the "
     "current channel when you name none; add keeps the key you gave /join. Both are written to the config at once. "
     "snap makes every server's autojoin the channels open right now (here: only this server's) "
     "and writes it to the config at once. auto on does it for you on this server: the open channels are added, "
     "then a channel you join is added and one you close or /part is taken out. /set autojoin_sync on does the same everywhere.",
     {"/autojoin", "/autojoin add", "/autojoin add #private s3cret", "/autojoin del #old", "/autojoin snap", "/autojoin auto on"}},
    {"part", "Chat", "[#channel] [message]", "Leave a channel",
     "Leaves the current channel, or the one you name, and closes its tab, like /close and Ctrl+W. "
     "The message, or else part_message, goes with it (not on Twitch, which has none); the server's tab "
     "notes that you left.",
     {"/part", "/part #linux off to bed"}},
    {"cycle", "Chat", "[#channel] [message]", "Leave a channel and join it again",
     "Parts and joins right away, and the tab stays: to get ops back from ChanServ, drop out of a stuck state or "
     "clear the nicklist. The key of a +k channel is the one /join or autojoin gave. The message, or else "
     "part_message, goes with the part.",
     {"/cycle", "/cycle #isekur brb"}},
    {"msg", "Chat", "target text", "Send a private message",
     "Sends text to a nick or channel without opening a tab. If a tab for the target is "
     "already open the message shows there. @#channel reaches only its operators and +#channel its voiced and up, "
     "where the server allows it (STATUSMSG, /notice too); such messages show in #channel marked [@#channel].",
     {"/msg NickServ IDENTIFY password", "/msg alice are you around?", "/msg @#isekur ops only"}},
    {"query", "Chat", "nick [text]", "Open a private chat tab",
     "Opens (or switches to) a query tab with nick, and sends text if you give it.",
     {"/query alice", "/query bob hey, got a minute?"}},
    {"e2e", "Chat", "nick | #channel | off [nick|#channel]", "Encrypted chat with other iSekur users",
     "Asks for a password (typed hidden; an empty line cancels) and invites nick. They get a notice and "
     "accept with /e2e yournick and the same password. If the passwords match, both sides see "
     "\"Encrypted chat is on\" and the query is AES-256-GCM encrypted from then on; if not, "
     "both are told and nothing is encrypted. Keys live in memory only: after a restart, start "
     "again. /e2e off ends it (for both sides: the line it sends is sealed with the key, so nobody else can end a chat that is "
     "on, and a new invitation from the same nick waits for your /e2e nick instead of replacing it); /e2e alone lists sessions. Other clients see +iSE2 lines, and an iSekur from before them can't read them. "
     "Each line is tied to who sent it, so the server can't send a line back to you or move it to another nick. "
     "/e2e #channel asks for a password and encrypts what you say there; whoever typed the same "
     "password reads it (lines with 🔒), the rest see +iSE2 noise. No check: a wrong password just "
     "can't open the others' lines. Anyone with the password reads it all; to drop someone, change it. "
     "Also in the channel tab's right click menu. For an autojoin channel the key (not the password) "
     "is saved in the config as e2e_keys, so a restart doesn't ask; anyone who reads the file can read the channel. "
     "Lines that were encrypted show a 🔒 drawn by iSekur (one typed into a message is just text) and (de)crypt themselves "
     "on screen for half a second, in place of /typing for them: /set e2e_effect off turns that off.",
     {"/e2e alice", "/e2e #secret", "/e2e off", "/e2e"}, "sq"},
    {"me", "Chat", "action", "Send an action (/me waves)",
     "Shows as \"* yournick action\" in the channel or query.",
     {"/me waves", "/me is grabbing coffee"}},
    {"spoiler", "Chat", "text", "Send text that stays hidden until someone clicks it",
     "Sends text in black on black (mIRC color 01,01), the way most clients hide a spoiler. In iSekur's webchat click it to show it; "
     "in the terminal it stays a dark block: /reveal prints it in the clear.",
     {"/spoiler the butler did it"}},
    {"reveal", "Chat", "[nick]", "Show the newest spoiler here in the clear",
     "Prints the newest message in this tab that hides text black on black (a /spoiler), or nick's newest, as a line only you see. "
     "It isn't written to the log.",
     {"/reveal", "/reveal alice"}},
    {"sv", "Chat", "[-yes]", "Show your iSekur version, or show it off",
     "Prints the text a CTCP VERSION reply gives (iSekur <version> :: <OS> :: ... :: <website>) as a line only "
     "you see. With -yes it is sent to the channel or query, as \"* yournick is using iSekur ...\".",
     {"/sv", "/sv -yes"}},
    {"tabstats", "Chat", "[-yes]", "Count your tabs and plugins",
     "Prints a line such as \"iSekur Stats: 12 tabs: 8 channels, 2 servers, 1 query, 1 main; 3 plugins\" that only "
     "you see; -yes sends it to the channel or query. \"special\" counts iSekur's own tabs (*raw, *channels ...). "
     "/stats is IRC's own command and still goes to the server.",
     {"/tabstats", "/tabstats -yes"}},
    {"notice", "Chat", "target text", "Send a notice",
     "Notices never trigger automatic replies, which is why bots use them.",
     {"/notice alice the build is green"}},
    {"topic", "Chat", "[#channel] [text|-delete]", "Show, set or clear the channel topic",
     "Without text, shows the topic, who set it and when. With text, sets it (channels with +t need ops); -delete clears it. "
     "A #channel first works on that one from any tab. A double click "
     "on the topic bar opens it in a box to edit, in the terminal and the webchat, when you may change it.",
     {"/topic", "/topic Welcome! Rules: be nice | https://example.org", "/topic -delete", "/topic #isekur"}},
    {"quiet", "Chat", "[off|smart|all|on]", "Hide joins, parts, quits, nick, host and real name changes and mode changes in this tab",
     "For the current tab only, until restart: set join_filter to have it in every channel. all (or on) hides every one of "
     "them; smart hides them unless the person spoke in the last 5 minutes, so lurkers' comings and goings vanish "
     "but a quit from the conversation you're in stays; off shows all. Without an argument it toggles between "
     "off and all. Hidden lines are still logged and come back with /quiet off. Your own joins and parts, your own "
     "mode changes, kicks and topic changes always show. With the eventshidemgr plugin (/plugin) its quiet setting "
     "says what a quiet tab does with its folded rows: hide (the default) hides them with the lines, fold keeps "
     "the rows and hides only the lines of kinds it doesn't fold. The plugin works the same with /quiet off.",
     {"/quiet", "/quiet smart", "/quiet off"}},
    {"mute", "Chat", "[on|off]", "Mute hilights and alerts from this tab",
     "Toggles for the current tab and saves it in the network's mute setting right away. Your nick and hilight_words stop highlighting, "
     "ringing and being copied to the console; messages still show and light up the tab. Muted tabs show 🔇. "
     "Also in the channel tab's right-click menu.",
     {"/mute", "/mute off"}},
    {"reply", "Chat", "nick text", "Reply to someone's last message here",
     "Sends text as an IRCv3 reply to nick's newest message in this tab: clients that know replies "
     "show it under that message, and iSekur shows it as \"↪ nick: “what they said”\" before your text. "
     "A reply to one of your messages hilights. On servers without message tags (or in an /e2e tab) it "
     "goes as \"nick: text\". A private message that belongs to a channel (a bot answering your command there, "
     "IRCv3 channel-context) is shown in that channel as \"[only you]\"; /reply, /react and /redact on it "
     "stay private.",
     {"/reply alice yes, tonight", "/reply bob thanks!"}},
    {"react", "Chat", "emoji [nick]", "React to the last message here",
     "Sends an IRCv3 reaction to the newest message in this tab (or nick's newest). Reactions show as a "
     "line: \"bob reacted 👍 to your message “…”\". Needs message tags on the server. Type :thumbsup or :joy and Tab to get the emoji "
     "(any message takes :name the same way).",
     {"/react 👍", "/react 😂 alice", "/react :tada"}},
    {"redact", "Chat", "[reason]", "Delete your last message here",
     "On servers with IRCv3 message redaction, deletes your newest message in this tab for everyone: it "
     "shows as [message deleted]. Ops deleting others' messages show the same way. Your log keeps the message as it was said, "
     "and gets a line saying who deleted it.",
     {"/redact", "/redact wrong channel"}},
    {"notify", "Chat", "[add|del] nick [nick...]", "Be told when a nick comes online or goes",
     "Watches nicks on this tab's network: \"bob is online\" in the server tab (a hilight, so it rings and "
     "goes to the console) and \"bob went offline\". It uses MONITOR, or ISON once a minute on servers "
     "without it. Alone it lists them, online first. add / del write the network's notify setting at once.",
     {"/notify", "/notify add alice bob", "/notify del bob"}},
    {"statusbar", "Chat", "[on|off] | item... [on|off]", "Show uptime, CPU, memory, load, battery or lag in the status bar",
     "Right of the status bar. The items: up = how long iSekur has run, cpu = this "
     "machine's CPU use, mem = memory free/total, load = load average (1, 5, 15 min), bat = battery as 3 bars (green, yellow, orange, red "
     "below 15%) and its %, only on machines that have one. "
     "lag = the current tab's network, always shown next to the tab name (without it, only from 1s on); measured every 30s. "
     "/statusbar alone lists what is on. /statusbar on or off: every item. /statusbar up mem: just those items, the rest off. "
     "/statusbar cpu on or /statusbar cpu bat off: add or remove items, keeping the others. "
     "Kept until restart; /save writes it to status_info in the config (none = nothing). cpu and mem turn yellow, orange and red as they pass "
     "cpu_levels (default 50 75 90) and mem_levels (memory in use, default 70 85 95): "
     "/set cpu_levels 60 80 95. The theme sets the colors: status_info, status_ok, status_warn, "
     "status_high, status_crit and status_bat. What doesn't fit is left out from the end.",
     {"/statusbar", "/statusbar up mem", "/statusbar cpu on", "/statusbar bat off", "/statusbar off"}},
    {"ctcp", "Chat", "target VERSION|TIME|PING|...", "Send a CTCP request",
     "PING shows the round trip time when the reply arrives.",
     {"/ctcp alice VERSION", "/ctcp alice PING"}},
    {"raw", "Chat", "line", "Send a raw IRC line",
     "Sends the line to the server exactly as typed. Unknown commands do this too.",
     {"/raw PRIVMSG #chan :hello", "/quote WHO #sekurnet"}, "quote"},
    {"rawlog", "Chat", "[on|off]", "Show every line to and from this server in a *raw tab",
     "For debugging: what the server sent (\xe2\x86\x90) and what iSekur sent (\xe2\x86\x92), as they are on the wire, "
     "numerics, CAP and replies iSekur doesn't know included. Per server, never logged; passwords and SASL payloads "
     "show as ***. /rawlog again, /rawlog off or closing the tab stops it.",
     {"/rawlog", "/rawlog off"}},

    // ---- Channel ops
    {"op", "Channel ops", "nick ...", "Give ops", "In the channel's tab; several nicks at once.", {"/op alice bob"}},
    {"deop", "Channel ops", "nick ...", "Take ops", "In the channel's tab.", {"/deop alice"}},
    {"halfop", "Channel ops", "nick ...", "Give halfop (+h)", "In the channel's tab, on servers with halfops.", {"/halfop alice"}},
    {"dehalfop", "Channel ops", "nick ...", "Take halfop", "In the channel's tab.", {"/dehalfop alice"}},
    {"voice", "Channel ops", "nick ...", "Give voice", "In the channel's tab.", {"/voice alice bob"}},
    {"devoice", "Channel ops", "nick ...", "Take voice", "In the channel's tab.", {"/devoice alice"}},
    {"ban", "Channel ops", "[nick|mask ...]", "Ban, or list the bans",
     "In the channel's tab. A bare nick bans nick!*@*; /kickban finds the host. /ban alone opens the ban list "
     "(/bans). Changing bans takes halfop or more.",
     {"/ban", "/ban troll", "/ban *!*@bad.host"}},
    {"bans", "Channel ops", "[b|e|I|q]", "The channel's ban list in a window",
     "Who set each ban and how long ago, sortable and filterable; add or lift one from the window (halfop or more). "
     "b is the default; e lists the ban exceptions, I the invite exceptions, q the quiets, on servers that have them. "
     "Without a window (no terminal or webchat attached) the list is printed.",
     {"/bans", "/bans e"}},
    {"unban", "Channel ops", "mask ...", "Lift a ban", "In the channel's tab; the mask as /ban lists it.", {"/unban *!*@bad.host"}},
    {"massop", "Channel ops", "", "Op everyone in the channel",
     "Gives +o to everyone who isn't an op yet, several per MODE line (as many as the server's "
     "MODES allows). Needs ops.",
     {"/massop"}},
    {"massdeop", "Channel ops", "", "Deop everyone except yourself",
     "Takes +o from every op but you. Needs ops.",
     {"/massdeop"}},
    {"massvoice", "Channel ops", "", "Voice everyone",
     "Gives +v to everyone below halfop who doesn't have it. Handy with /lockdown: the regulars can "
     "keep talking while the channel is moderated.",
     {"/massvoice"}},
    {"massdevoice", "Channel ops", "", "Remove voice from everyone",
     "Takes +v from everyone but you.",
     {"/massdevoice"}},
    {"masskick", "Channel ops", "[-yes] [reason]", "Kick everyone who isn't an op or halfop",
     "Asks first: without -yes it only says how many users it would kick. Ops, halfops and you stay. "
     "Kicks go through flood control, so a big channel takes a while.",
     {"/masskick spam wave", "/masskick -yes spam wave"}},
    {"lockdown", "Channel ops", "", "Lock the channel: +mntsi",
     "Moderated (only voiced and ops talk), no outside messages, topic lock, secret, invite only. "
     "Use it during a flood or raid; /unlock lifts it.",
     {"/lockdown", "/lockdown then /massvoice to let the regulars talk"}},
    {"unlock", "Channel ops", "", "Lift a lockdown: -msi",
     "Removes moderated, secret and invite only. +n and +t stay.",
     {"/unlock"}},
    {"kickban", "Channel ops", "nick [reason]", "Ban *!*@host and kick, in one go",
     "Bans the user's host (so a new nick doesn't get them back in) and kicks them. If the host isn't "
     "known yet iSekur asks the server for it first. When they're logged in to an account and the server "
     "has account bans (EXTBAN ~a: or $a:), the account is banned too: a new IP or cloak doesn't get them "
     "back in either.",
     {"/kickban troll", "/kb troll flooding the channel"}, "kb"},
    {"tempban", "Channel ops", "nick minutes [reason]", "Kick + ban, unbanned after some minutes",
     "Like /kickban, then lifts the ban after the given minutes (1 to 10080). The unban is sent by "
     "iSekur, so it has to be running then. /chanstats lists the pending ones.",
     {"/tempban troll 30 spam", "/tempban flooder 1440 come back tomorrow"}},
    {"chanstats", "Channel ops", "", "Users, ops, voices, topic and modes",
     "Counts the nicklist (ops, halfops, voiced, regular, away) and shows the modes, the topic, "
     "the topic rotation and pending temp bans. Nothing is sent to the server.",
     {"/chanstats"}},
    {"topicrotate", "Channel ops", "minutes topic | topic ... | off", "Change the topic on a timer",
     "Sets the topics in turn, one every N minutes (1 to 1440), starting right away. Separate them "
     "with |. Without arguments shows what's rotating; off stops it. It runs while iSekur runs and "
     "is not saved.",
     {"/topicrotate 60 Welcome! | Rules: be nice | Meeting Friday 18:00 UTC", "/topicrotate", "/topicrotate off"}},

    // ---- Windows
    {"win", "Windows", "N", "Go to tab N",
     "Same as Alt+1..9, but works for tabs past 9. The first network is 1, whatever is above it: the console is 0 (Alt+0, "
     "which there goes back to the tab you came from), and the tabs under it, a plugin's or *guide, have no number. /set tab_numbers off hides them all in the tab list.",
     {"/win 3", "/win 12", "/win 0"}, "window"},
    {"move", "Windows", "N", "Move this tab to place N among its server's tabs (a server tab: among the servers)",
     "1 is right after the server tab. In a server tab it moves the server, with all its tabs. Dragging a tab onto "
     "another of its server (a server tab onto another server's), here or in the webchat, does the same. The order is "
     "kept: channels in the server's autojoin list, servers in [general] server_order.",
     {"/move 1", "/move 3"}, "window"},
    {"close", "Windows", "", "Close the current tab",
     "Parts the channel first, like /part (with part_message). On a server tab it disconnects and closes all of the server's tabs.",
     {"/close"}, "wc"},
    {"split", "Windows", "[side|stack] [N|name|off]", "Show two tabs at once",
     "Opens a second pane with tab N or the tab named so (this server's first), or the next tab "
     "when none is given. side puts them side by side, stack one over the other; without either it goes "
     "by the window's width. /split side or /split stack while split just changes the layout. "
     "Each channel pane has its own nicklist (hidden when its pane gets too narrow; F2 hides them all). "
     "Typing and the topic follow the focused pane: F6 or Alt+O switches (the "
     "[keys] action is other_pane), and so does a click in the other pane or picking its tab. "
     "Changing tabs changes the focused pane only. In the webchat it works the same, per browser. "
     "Alone, while split, it says what's in the other pane.",
     {"/split 3", "/split side #linux", "/split stack 2", "/split stack", "/split off"}},
    {"unsplit", "Windows", "", "Back to one tab at a time",
     "Closes the second pane from /split; the focused tab stays on screen. Closing the tab that's "
     "in the other pane does it too.",
     {"/unsplit"}, "merge"},
    {"fold", "Windows", "", "Hide or show a server's channels, or the console's tabs, in the tab bar",
     "The server's tab shows +N for them, colored like their news; Ctrl+N/P, Ctrl+A and /win still go "
     "to them. In the console, or a tab under it (a plugin's, *guide), it does the same with those tabs. Also a click on the arrow in the "
     "network's or the console's row in the webchat, and in the right click menu of a server tab or the console.",
     {"/fold"}},
    {"markall", "Windows", "", "Mark every tab read",
     "On every network at once: no tab is lit up or has unread lines anymore. Nothing is deleted. Ctrl+R does the same. "
     "Where the server or bouncer keeps read markers (IRCv3), your other clients on that account see them read too.",
     {"/markall"}},
    {"clear", "Windows", "", "Clear the current tab's scrollback",
     "Only clears what is on screen; logs are untouched.",
     {"/clear"}},
    {"grep", "Windows", "[-all] text", "Search the scrollback",
     "Shows the lines of the current tab that contain text (nick or message, case insensitive), "
     "the last 50 at most. -all searches every tab.",
     {"/grep http", "/grep -all alice"}},
    {"logs", "Windows", "[text]", "Browse and search the chat logs",
     "Opens the log browser (terminal and webchat) at this tab's logs: a tree of networks, their channels and queries "
     "and each one's days (newest first), the picked day's lines on the right. Typing in the find line filters the day "
     "as you type; Enter searches every day of the channel or network picked in the tree (in the webchat, with a day "
     "picked, of its channel). The find line takes words "
     "(all of them, any case), \"a phrase\" and nick:alice (only her lines, joins and quits too). Enter (or a double "
     "click) on a found line opens its day there. c opens a calendar of the channel's month with its logged days in "
     "color; pick one to read it. [ and ] go to the day before or after, e shows or hides joins, parts, quits, nick, "
     "host and mode changes, Tab moves between the tree and the log, / goes to the find line, Esc closes. x copies the picked day's "
     "file to dcc_dir (the webchat downloads it to your computer); d deletes the picked day, channel or network, D "
     "every log; with locking on, a delete asks for the lock password. With text, it opens "
     "searching every day of this tab for it. Needs log = on (/set log on, /save); logs of networks no longer in the "
     "config are listed too. log_keep deletes old days: /set log_keep 30 keeps 30 days, also 2w, 6m (months), 1y; "
     "0 keeps all.",
     {"/logs", "/logs release", "/logs nick:alice green"}},
    {"keys", "Windows", "[set|add|default action [key]]", "Show every keyboard shortcut, and change them",
     "Opens a window with every key binding drawn as keycaps, by group (tabs, view, session, typing), in the terminal "
     "and the webchat; F1 or Alt+K open it too. To change one, pick its action (Up/Down and Enter, or a click), press "
     "the new key, and choose Replace, Add (the old keys stay too) or Default; it is saved at once. Press two keys for a "
     "combo like tmux's: Ctrl+B then D (the second one can be a plain letter). Only keys that reach iSekur can be "
     "learned: browsers keep Ctrl+W, Ctrl+T and Ctrl+N, and many terminals send Ctrl+I as Tab and Ctrl+M as Enter. A "
     "first key that formats or edits text (Ctrl+B, Ctrl+U) still does when pressed twice; inside tmux, press Ctrl+B "
     "twice for each one. The same by hand: /keys set <action> <key> (C-b, M-Right, F5; C-b>d for two keys), "
     "/keys add, /keys default <action>. Both UIs share the keys; they are the [keys] section of the config.",
     {"/keys", "/keys set detach C-b>d", "/keys add find_tab F5", "/keys default detach"}},
    {"theme", "Windows", "[name | update [name]]", "Show or switch the color theme",
     "Alone: a picker in the terminal and the webchat; type to filter, Up/Down previews live (both), Enter keeps (as /set theme, so /save writes it), Esc goes back. "
     "Under Installed it lists the community catalog's themes (Available, from github.com/gcanosa/isekur-themes, fetched when the picker opens, again once that copy is 5 minutes old): "
     "Enter installs one into ~/.config/isekur/themes/ (your theme_dir, if you set one) and applies it. A \u25c6 marks a theme that didn't come with iSekur (+ without a UTF-8 locale); "
     "Alt+U (or Delete) uninstalls it after asking, naming the file. In the terminal Alt+U needs Option as Alt on macOS (Ghostty: macos-option-as-alt; Terminal: Use Option as Meta key); Delete always works. "
     "\u2191 update marks one the catalog has a newer version of: F5 (the webchat: the Update button) updates it, /theme update all of them, "
     "/theme update name one. A theme file you changed is yours: never marked or overwritten. The console tab tells you when there is an update, "
     "checked once a day unless check_updates is off. "
     "Both show who made a catalog theme and when it was added; the webchat also shows a screenshot of each theme, built-in ones too, loaded by your browser from GitHub. "
     "$ISEKUR_THEME_URL (https:// or file://) points at another catalog. "
     "Themes are files in themes/*.theme (also ~/.config/isekur/themes/); /set theme_dir ~/mythemes looks in your own folder first, "
     "the shipped ones still found after it. Every theme file names every key a theme can set, live or as a \"# key = ...\" example with what it does and what happens unset, "
     "so copying one is a full template for your own. The switch is live; /set theme name + /save keeps it. "
     "With $NO_COLOR set (no-color.org), the terminal draws the default theme without colors (it is the nocolor theme); "
     "a theme you chose and the webchat keep theirs. --attach brings the attaching shell's NO_COLOR.",
     {"/theme", "/theme dracula", "/theme catppuccin-latte", "/theme update", "/set theme_dir ~/mythemes"}},

    // ---- Settings
    {"set", "Settings", "[[section.]key [value]]", "The settings window, or show or change one setting",
     "Alone it opens the settings window: All, then Global ([general], by topic), each network with its own topics "
     "(open the one you pick), then Web. A network lists its own keys and every Global one it can override: "
     "\"inherits\" shows Global's value, \"overrides Global\" its own (d gives Global's back), and the Global key "
     "names the networks overriding it. "
     "/ searches, Up/Down moves, Tab or Left/Right goes between categories and keys, e or Enter edits, "
     "Space switches on/off (and steps through the themes, applied at once), d or Del puts the default "
     "back, s or Ctrl+S saves, b starts /backup and R /restore (the window gives way to their boxes), q or Esc closes; the mouse works too. The webchat's ⚙ is the same, with "
     "switches, a theme list and Backup and Restore buttons. With a key it shows it; with a value it changes it right away, if the key can "
     "take it: a wrong one (tab_bar_position middle, scrollback lots, tab_bar_width 200) is refused and says what the key takes. "
     "What it changed is said in the console tab and, for a moment, on the status bar, not in the chat you typed it in "
     "(so do /theme, /alias, /ignore, /save...); an error or a value you asked for stays in your tab. "
     "Only keys iSekur reads are taken, in the section that reads them ([plugin.*] takes any); "
     "one already in the config can still be shown or cleared. "
     "The section defaults to [general]. While typing the key, matching keys are listed and Tab completes them; "
     "after the key, what it takes is listed (Tab completes it), and /set key alone says what it is and what it takes. "
     "/set key \"\" empties it, which means its default again. 0 turns off a key that counts: no nick column "
     "(nick_width), never (lock_idle, exec_timeout), no limit (paste_confirm), none (log_history, "
     "history_fetch); a port of 0 is the usual one.",
     {"/set", "/set theme neon", "/set server.sekurnet.autojoin #a,#b", "/set log on"}},
    {"checkconf", "Settings", "", "List the config file's problems",
     "Reads the config file as it is on disk and lists, by line, what iSekur would ignore or misread: unknown "
     "sections and keys (a typo gets a \"did you mean\"), a key in the wrong section ([general] or a network's), "
     "values that aren't one of the key's (on/off, a number, left/right...), a theme that isn't installed, "
     "a key set twice, lines that aren't key = value, a [section without its ], and passwords secret.key can't "
     "decrypt. It changes nothing. Startup and /reload say when there are problems; isekur --check does the "
     "same from the shell. Unsaved /set changes aren't in the file yet: /save first.",
     {"/checkconf"}},
    {"backup", "Settings", "[name]", "Save all your settings in one locked file",
     "Packs the config file (servers, aliases, on-connect commands), secret.key (what opens the saved passwords), your plugins "
     "and their data, your themes and the BNC's certificate and MOTD into one file, locked with a passphrase you type twice "
     "(8 characters or more; nobody can recover it for you). It is saved as <name>.isebak in the backups folder next to the config "
     "(~/.config/isekur/backups/), named isekur-date-time when you give none; an existing backup is never overwritten, and the "
     "message says where it went. Its boxes and messages are in the CMD tab (it takes you there), whatever tab you typed it in. Logs, history, webchat sessions and Face ID keys aren't in it, and neither are certificates kept in other folders (it names those) "
     "or /set changes you haven't saved: /save first. To move to another computer, install iSekur there, start it once, copy the file into "
     "~/.config/isekur/backups/ (make the folder if it isn't there) and type /restore name; a file anywhere else works with "
     "its whole path. Ask for the lock password first when one is set.",
     {"/backup", "/backup before-upgrade"}},
    {"restore", "Settings", "[name | path]", "Replace everything with a backup's settings",
     "WIPES your current configuration (settings, servers, passwords, plugins, your themes, the BNC's certificate) and puts the "
     "backup's in its place, so iSekur is as it was when the backup was made. It asks the passphrase first, and the box says "
     "so. Before anything is replaced, what you have now is saved as before-restore-date-time.isebak in the backups folder "
     "with the same passphrase: /restore that file to undo it. Plugins and themes the backup doesn't have are removed; logs, "
     "history and the plugin catalog's cache are left alone. A wrong passphrase, a damaged file or a full disk changes nothing. "
     "Then it reloads the config and the plugins; /restart applies everything (connections that are open keep their old "
     "settings until then, and networks the backup doesn't have stay open), and /checkconf lists folders or certificates the backup names that aren't on this computer. "
     "Like /backup it talks in the CMD tab, wherever you typed it. With a name it reads that backup from ~/.config/isekur/backups/ (the folder next to your config); with a path, any "
     "file; with nothing, it lists the backups there and asks which one. With a lock password set, that password first.",
     {"/restore", "/restore before-upgrade", "/restore ~/Downloads/isekur-20261122-1953.isebak"}},
    {"reload", "Settings", "", "Re-read the config file",
     "Applies an edited config without restarting: theme, keys, mouse, colors, bell, logging and "
     "the rest right away; server settings on the next /connect; [web] after /web restart. "
     "Servers added to the file are opened (and connected when autoconnect is on); removed "
     "ones stay until you close their tab. /set changes not yet saved stay on top.",
     {"/reload"}},
    {"save", "Settings", "", "Write changed settings to the config file",
     "Saves what /set, /server, /autojoin and /ignore changed. Comments in the file are kept.",
     {"/save"}},
    {"alias", "Settings", "[name [/command && /command]] | del name", "Your own commands",
     "/alias name /command makes /name run it; && runs several in order. In them $1..$9 are the words typed after "
     "/name, $1- that word and the rest, $* all of them, $nick your nick, $channel this tab's channel, $server its "
     "network; with no $1..$9 or $* what you type goes at the end. iSekur's own commands can't be renamed. "
     "Without arguments it lists them; del removes one. Kept in [aliases], written at once; one with a password "
     "in it is saved encrypted.",
     {"/alias ns /msg NickServ $*", "/alias rejoin /part && /join $channel", "/alias brb /away $* && /nick $nick|away",
      "/alias", "/alias del brb"}},
    {"hilight", "Settings", "[add|del] word", "Words highlighted besides your nick on this network",
     "Without arguments, lists them. Each network has its own list (hilight_words in its [server.name] "
     "section). Matching ignores case and takes whole words; * matches anything (isekur*). /save keeps the list.",
     {"/hilight", "/hilight add isekur", "/hilight add ger*", "/hilight del isekur"}},
    {"ignore", "Settings", "[-pcntidjkx] [-w] [-r] [-u time] [nick|mask [0-9]]", "Ignore a nick or mask, or list the ignores",
     "Each network has its own list (ignore in its [server.name] section): the same nick elsewhere is "
     "often someone else; -w puts it on the list for every network ([general]). A bare nick becomes nick!*@*; "
     "a nick and a type 0-9 takes their address from the nicklists, as mIRC does: 0 *!user@host, "
     "1 *!*user@host, 2 *!*@host, 3 *!*user@*.host, 4 *!*@*.host, 5-9 the same with the nick. "
     "Without type letters their messages, notices, CTCPs, invites and DCCs are dropped; with them only "
     "those: p private messages, c channel messages, n notices, t CTCPs, i invites, d DCCs, j their "
     "joins, parts, quits and nick changes, k strips their colors instead. -x makes the mask an exception "
     "that is never ignored (a friend on an ignored host). -u ends the ignore by itself after that time "
     "(60 is seconds, as in mIRC; 30m, 2h, 1d12h, 1w); -r removes. Ignoring a mask again replaces its "
     "types and time. /save keeps the list. On soju, /set server.name.bouncer_ignores on (then reconnect) keeps a plain "
     "/ignore nick on the bouncer instead, for all your clients there; masks, types and times stay here. "
     "The BNC's clients don't get what you ignore either (/set bnc.ignore off: they do).",
     {"/ignore", "/ignore spammer", "/ignore -u2h spammer", "/ignore -pn bot", "/ignore -j chatty",
      "/ignore -k rainbow", "/ignore troll 2", "/ignore -w *!*@*.evil.host", "/ignore -x friend!*@*.evil.host",
      "/ignore -r spammer"}},
    {"unignore", "Settings", "[-w] mask", "Stop ignoring a mask",
     "On this network (-w: the list for every network). Use the mask as /ignore lists it. A nick the bouncer keeps "
     "(bouncer_ignores, see /help ignore) is taken off there, for all your clients.",
     {"/unignore spammer!*@*", "/unignore -w *!*@*.evil.host"}},

    // ---- Session
    {"exec", "Session", "[-o] [-y] command", "Run a shell command",
     "It runs in bash or zsh (your login shell when it is one of them). The output shows up in the cmd tab as it comes, without blocking the chat. With -o it is "
     "said in the tab you typed it in once the command ends, unless it is longer than "
     "paste_confirm lines (0: no limit; -y sends it anyway). Commands are killed after exec_timeout "
     "seconds (default 30) or 1000 lines. /exec alone lists the running ones. Off in the "
     "webchat unless /set exec_web on, since it runs commands on this machine; with a /lock "
     "password set, turning exec_web on or off asks for it.",
     {"/exec ls -la", "/exec -o uptime", "/sh git log --oneline -5"}, "sh"},
    {"dcc", "Session", "[list] | get [number|nick] | send nick file | close number|nick", "Send and receive files (DCC)",
     "A file someone sends you is only offered: nothing is downloaded until you /dcc get it "
     "(the newest offer, the one with that number, or the newest from that nick). It goes into "
     "dcc_dir (default ~/Downloads, on the machine iSekur runs on) without overwriting anything; "
     "a download of ours that broke (a hidden .name.part sits beside it until it's whole) is resumed; a file that merely has the name is never touched. /dcc send "
     "offers a file (a name alone is looked for in dcc_dir; from the webchat only those) and waits "
     "5 minutes for them to take it. Behind a router set dcc_ip to your public address and forward "
     "dcc_ports (e.g. 5000-5010) to this machine. Transfers run in the background with their "
     "progress in the status bar and the webchat. /dcc close refuses an offer, cancels a transfer "
     "or takes a finished one off the list. With dcc_web on, the webchat's Files window downloads "
     "what's in dcc_dir, like a seedbox. dcc = off (/set dcc off, every network) drops offers "
     "and turns off /dcc get and send. Passive DCC is not supported yet.",
     {"/dcc", "/dcc get", "/dcc get 3", "/dcc send bob ~/notes.txt", "/dcc close bob"}},
    {"upload", "Session", "<file>...", "Give files to the plugin that takes them",
     "Hands files to the plugin that takes dropped files (/plugin install dropzone: it sends them to a file host, "
     "litterbox unless you pick another, or self: iSekur's own webchat serves it, no third party; and a box asks whether to send the link to this tab, copy it, or send it to "
     "another channel, names the host that gets the file (a third party: iSekur has nothing to do with it, the plugin only "
     "automates the sharing) and has a field for a message that goes before the link; nothing leaves before you answer). It is the same as dropping the file: onto the webchat (the page "
     "shows what letting go does), pasting a screenshot into it, the paperclip on a phone, or onto this terminal, which types "
     "the file's path: when the line is only the path of a file, it goes to the plugin by itself. A name with spaces: quote it "
     "or put a backslash before each space, as a terminal does. In the webchat /upload alone opens the browser's file picker. "
     "A file the webchat sends waits in uploads/ next to the config until it is sent or half an hour has passed. 1 GB at most. "
     "The link is public: whoever has it can open the file. A plugin can't run /upload: it only gets the files you give it, "
     "and never says where they are.",
     {"/upload ~/Pictures/screenshot.png", "/upload '~/Movies/a clip.mp4' ~/notes.txt"}},
    {"lock", "Session", "[on|off|devices [del name]]", "Lock the session (terminal and webchat) with a password",
     "/lock or Alt+S (Option+S on a Mac) locks now: the terminal and every webchat show only a password box, and the webchat "
     "gets nothing of the session until it's typed (in either one); with the screensaver plugin on, a screensaver "
     "goes on behind it. The first time it asks for "
     "a password (twice) and keeps it: from then on iSekur also locks at startup and on every "
     "--attach. /lock on sets or changes it (the current one first) without locking; /lock off "
     "asks for it and turns locking off. lock_idle = N locks after N minutes without typing "
     "(0, the default: never). After the password was right for a guarded setting, the next ones don't ask for "
     "lock_grace minutes (2; 0: always ask; the terminal and the webchat each on their own, locking ends it; "
     "lock, lock_password_hash and lock_biometric always ask). A phone or tablet that unlocked the webchat and comes back to it within lock_web_grace minutes "
     "(180; 0: as any browser, which asks after 30 seconds away) isn't asked again, unless it was locked meanwhile: /lock, "
     "lock_idle, an --attach, another browser or a restart. Locked under a screensaver, a key shows the password box over it and the "
     "screensaver goes on: Esc or its X puts it away, so does lock_prompt_timeout seconds without a key "
     "(30; 0: only Esc), the password ends both. On the bare box (locked at startup, an attach, the webchat "
     "coming back), Esc with nothing typed starts the screensaver behind it, as Alt+S does. Forgot it? Stop iSekur, set lock = off in the config and start "
     "it again. Three wrong tries wait a minute. While it's set, /exit asks for it as well, and so does "
     "changing what would let a hijacked session reach further: exec_web, dcc_web, dcc_dir, the [web] and [bnc] "
     "settings, and /bnc password, lock_biometric too. The config and logs are not encrypted by it. "
     "In the webchat, Face ID (Touch ID on a Mac, a fingerprint on Android) can unlock instead: the settings window's "
     "Security, lock_biometric's devices, \"Set up on this device\" asks for the password and makes a passkey on it. "
     "Its lock box then asks for Face ID by itself, and the password still works. Each device can be turned off "
     "(the password only there) or removed; lock_biometric = off turns them all off. It needs https and a host name "
     "(https://irc.example.org, not an IP). Face ID only unlocks: /lock off and a new password still take the password. "
     "/lock devices lists them, /lock devices del name removes one (a lost phone).",
     {"/lock", "/lock on", "/lock off", "/set lock_idle 15", "/lock devices", "/lock devices del iPhone"}},
    {"plugin", "Session", "[list] | available|refresh | install|update|remove name | enable|disable name[@network[/#channel]] | set name[@network[/#channel]] key value | reload name",
     "Lua plugins: install, turn on and off, configure",
     "Plugins are Lua 5.4 files in the plugins folder next to the config (<name>.lua), sandboxed: no files, no programs, "
     "no network of their own. /plugin available lists the catalog (github.com/gcanosa/isekur-plugins), kept on disk and fetched again "
     "after 12 hours, or now with /plugin refresh (once a minute at most); /plugin install name fetches one, "
     "checks its sha256 against the catalog and turns it on; /plugin update installs every newer version (a plugin "
     "says its own in a \"-- version: 1.2\" line; the console tab tells you when there is one, checked once a day unless "
     "check_updates is off), /plugin update name also puts back a file you edited; "
     "/plugin remove name deletes it with its settings and saved data. Auto-away is a plugin: /plugin install autoaway "
     "(it moves your old auto_away settings into [plugin.autoaway]). "
     "/plugin (or /plugins) alone opens the plugin window: Installed and Available tabs, Space turns one on or off, "
     "c configures it (←→ picks everywhere, a network or a channel), i installs, d removes; the webchat's puzzle button "
     "opens the same window. /plugin list prints them instead. /plugin enable name turns one on everywhere; "
     "name@sekurnet only in that network, name@sekurnet/#chan only in that channel; disable the same way. "
     "/plugin set name key value sets one of its options ([plugin.name] in the config), name@network or "
     "name@network/#channel for that network or channel only; an empty value goes back to the default. "
     "Every change is written to the config at once. /plugin reload name loads it again after you edited the file. "
     "A plugin that errors 5 times in a row is unloaded until /plugin reload. To write your own: "
     "github.com/gcanosa/isekur-plugins/blob/main/WRITING.md",
     {"/plugin available", "/plugin install autoaway", "/plugin set autoaway@sekurnet idle 15", "/plugin enable seen@sekurnet/#isekur",
      "/plugin", "/plugin reload seen"}, "plugins"},
    {"web", "Session", "[start|stop|restart|status]", "Control the built-in webchat",
     "The webchat mirrors this session in a browser. It needs [web] user and password_hash "
     "(isekur --hash-password prints one, and /set web.password_hash takes the password itself). /web restart picks up changed "
     "[web] settings; after a new user or password, every browser has to log in again.",
     {"/web", "/web start", "/web stop", "/web restart"}},
    {"bnc", "Session", "[start|stop|restart|status|password]", "Control the built-in BNC (bouncer)",
     "The BNC lets your other IRC clients (irssi, weechat, hexchat, mIRC, a phone app) connect to this iSekur and "
     "share its session: the same networks and channels, the last lines of each tab ([bnc] backlog), and from then on "
     "everything live; what they send shows here too. Set it up in /set under BNC: user, port, tls (on, or off for "
     "plain IRC on 127.0.0.1), then /bnc password. In the other client, add a server at the BNC's address and port "
     "with the server password user/network:password (e.g. me/sekurnet:secret; one network: me:secret). Each "
     "connection is one network. With no network (or one iSekur doesn't have) it still logs in, and /msg *isekur lists "
     "(networks), picks (use name) or adds one (server irc.sekurnet.org 6697 -tls -name sekurnet -save keeps it). IRCv3 clients get what they ask for: chathistory (from iSekur's tabs, so they get no "
     "backlog and load their own), message-tags, echo-message, labeled-response, server-time, away, account and host "
     "changes, extended-join, multi-prefix; another iSekur is a full client of this one (/server host 6698 -tls -noverify, "
     "then its password). A bnc.motd file in the config's folder is their MOTD, read at each login. A client with a certificate whose SHA-256 is in /set bnc.certfp logs in with SASL EXTERNAL, no password (TLS only). "
     "People you /ignore are ignored for the clients too (/set bnc.ignore off: they aren't). A client that asks for causal.agency/passive "
     "(a logger, a notifier) doesn't count as you being there, so you still go away without it; /set server.name.bouncer_passive on makes "
     "iSekur itself such a client, of pounce or another iSekur. Suggested by Koragg. /bnc alone shows where it listens and who is on; /bnc restart picks up changed "
     "[bnc] settings; /set bnc.autostart on starts it now and with iSekur (off stops it), and isekur --bnc runs only the BNC in the background.",
     {"/bnc", "/bnc password", "/bnc start", "/bnc restart", "/connect -tls 127.0.0.1 6698 me/sekurnet:secret  (in irssi, to reach it)"}},
    {"detach", "Session", "", "Leave iSekur running in the background",
     "Gives the terminal back; iSekur stays connected, in the channels, logging. isekur --attach "
     "(or just isekur) brings it back, from any terminal or SSH session. Alt+D (Option+D on a Mac) "
     "and Ctrl+Z do the same. Closing the terminal or losing SSH detaches too, instead of quitting. "
     "From another computer, ssh -t host isekur --attach shows that machine's iSekur in your terminal "
     "(if ssh doesn't find isekur there: ssh -t host '$SHELL -lc \"isekur --attach\"').",
     {"/detach", "isekur --attach  (from your shell, later)", "ssh -t vps isekur --attach  (another machine's)"}},
    {"typing", "Session", "[on|off]", "Messages type themselves out",
     "Other people's messages, actions and notices appear letter by letter with a cursor, about "
     "30 a second (a long line still takes at most 2s), in the terminal and the webchat. Alone it "
     "toggles. Kept until restart; /save writes typing_effect to the config. Quiet mode comes on "
     "with it in every channel (joins and parts would be noise between typed lines) and goes off "
     "again with /typing off, except where you turned it on yourself.",
     {"/typing", "/typing off"}},
    {"about", "Session", "", "About iSekur",
     "Opens the *about tab: the version, the author, where to get iSekur, its sponsored network "
     "irc.sekurnet.org and the support channel #iSekur there. The webchat shows it in a dialog (the i button, bottom left).",
     {"/about"}},
    {"update", "Session", "[-y]", "Install the newest iSekur",
     "Downloads the newest release, or the newest nightly build with /set update_channel nightly, checks its sha256, tries it and puts it in "
     "place of this one; /restart then starts it. The one you had stays next to it as isekur.old. It works for a package installed "
     "in ~/.local (./install.sh ~/.local). iSekur never runs as root, so for one in /usr/local, and for Homebrew, Windows or your own build, it says "
     "what to type instead. Nothing is ever installed by itself: once a day the console tab says when there is a new one (check_updates). "
     "Back from the nightly builds with /set update_channel stable: you keep the one you have until the next release, or go back to the last one "
     "at once with /update -y.",
     {"/update", "/update -y", "/set update_channel nightly", "/set update_channel stable"}},
    {"bug", "Session", "", "How to report a bug",
     "Shows where to report a bug in iSekur (a form on GitHub, or #iSekur on irc.sekurnet.org) and a line to copy into it: the version, "
     "the system and OpenSSL. It sends nothing. Builds that aren't a release, the nightly one or your own, say so at the start and in /about.",
     {"/bug"}},
    {"help", "Session", "[command]", "This help",
     "Without arguments lists every command. With a command name shows details and examples. "
     "Tab completes command names here and after \"/\". New here? /guide walks you through the first steps.",
     {"/help", "/help join", "/help set"}},
    {"guide", "Session", "[page|next|prev|on|off]", "The first steps guide, page by page",
     "Opens the *guide tab: the first steps (your nick, a server, channels, Twitch, keys, settings, themes, plugins, "
     "the webchat, safety, what to do when something goes wrong) on pages you turn with Left/Right (empty input line), a click on Prev/Next, or /guide next "
     "and /guide prev; q or Esc (empty input line) or Ctrl+W closes it. /guide 3 jumps to page 3. It opens by itself at startup while show_guide is on: "
     "the \"Don't show this at startup\" box on each page (or /guide off) turns that off, /guide on back on.",
     {"/guide", "/guide 5", "/guide next", "/guide off"}},

    // ---- Server (sent as typed)
    {"whois", "Server", "nick", "Who is this user",
     "The whole answer comes as one block: a frame in the terminal, a card in the webchat; themes that copy a client (irssi, "
     "weechat, bitchx, mirc...) word it as that client does. Double click a channel in it to join. "
     "Unknown commands are sent to the server as typed, so everything your server supports works.",
     {"/whois alice"}},
    {"whowas", "Server", "nick [count]", "Who had this nick",
     "For someone who left or changed nick: a block as /whois's, marked whowas, for each time they were here, the newest first, with when they were "
     "last seen. A count shows only that many. How far back it goes is up to the server.",
     {"/whowas alice", "/whowas alice 1"}},
    {"names", "Server", "[#channel]", "Who is in the channel",
     "A count, then the nicks in columns, ops and voiced first, in the theme's nick list colors. Without a channel: the one in this tab. "
     "/set server.sekurnet.no_implicit_names on (then reconnect) joins channels without their member list, on servers with IRCv3 "
     "no-implicit-names: faster with many channels. A channel's list loads when you first open its tab (or with /names); until then quits and nick "
     "changes of those who were already there aren't shown in it, or logged. Off by default, per network. "
     "Suggested by Koragg.",
     {"/names", "/n #sekurnet"}, "n"},
    {"away", "Server", "[message]", "Set or clear away",
     "With a message marks you away, without one (or /back) clears it. Away by itself when you're idle or detached: /plugin install autoaway (a manual /away is left alone). "
     "Its message, idle time and announcing it in your channels can be set per network (/help plugin). "
     "While you're away the status bar shows [away: network, ...] on every tab, the terminal's and the webchat's.",
     {"/away lunch", "/away", "/back"}},
    {"back", "Server", "", "Come back from away",
     "Clears your away on the server of this tab, like /away without a message.",
     {"/back"}},
    {"mode", "Server", "[target] modes [args]", "Change channel or user modes",
     "In a channel's tab the channel is the target when you start with + or -, and /mode "
     "alone shows its modes. Elsewhere (the server tab, a query) it's you: /mode +x sets your own modes, like /umode.",
     {"/mode +m", "/mode #chan +o alice", "/mode #chan +b *!*@bad.host", "/mode -x"}},
    {"umode", "Server", "[modes]", "Change your own user modes",
     "Sends MODE yournick modes from any tab; alone it shows your user modes. umodes = +ix in a "
     "[server.x] sets them on every connect.", {"/umode +x", "/umode -w+i", "/umode"}},
    {"kick", "Server", "[#channel] nick [reason]", "Kick a user",
     "In a channel's tab the channel can be left out. /kickban kicks and bans in one go.",
     {"/kick troll bye", "/kick #chan troll bye"}},
    {"invite", "Server", "nick [#channel]", "Invite a user to a channel",
     "In a channel's tab the channel can be left out.", {"/invite alice", "/invite alice #private"}},
    {"list", "Server", "[pattern]", "List channels",
     "The server's answer opens in this server's *channels tab as a table, busiest first "
     "(up to 1900 rows; a new /list replaces it). The pattern is sent as typed: *word* "
     "filters by name; many servers also take >N (more than N users). /list sort name|users "
     "(or a click on the Channel or Users header) sorts it again, a second time reverses it; "
     "a word typed in the *channels tab (or /list filter word) keeps the rows whose name or topic has it, "
     "Esc there (or /list filter alone) shows them all again; double click a channel to join it (if the server refuses, "
     "its answer is in the server tab).",
     {"/list", "/list *linux*", "/list sort name", "/list filter linux"}},

    // ---- IRC operator (sent to the server; the reason/message needs no ':')
    {"oper", "IRC operator", "user [password]", "Log in as an IRC operator",
     "Without the password you are asked for it, hidden and kept out of the input history. "
     "While you are +o or +s, notices from the server (whatever their wording) and WALLOPS go to a *snotices tab, the network's first, "
     "(but the answer to a command you typed shows where you typed it, if the server has labeled-response), "
     "each with its kind (CONNECT, EXIT, KILL, BAN, OPER, LINK, SPAM...) in front, the ones to act on highlighted. Right click a nick there for "
     "Whois, Kill and G-line, or the tab to turn its colors, bold and italics off. The nick menu gets Kill and G-line everywhere.",
     {"/oper gera", "/oper gera s3cret"}},
    {"kill", "IRC operator", "nick reason", "Disconnect a user from the network",
     "The user sees \"Killed (yournick (reason))\" and may reconnect; /gline keeps them out.", {"/kill troll flooding #help"}},
    {"wallops", "IRC operator", "message", "Message every user with +w (and the opers)",
     "/globops and /locops (opers only, network or this server) work the same way.",
     {"/wallops services restart in 5 minutes", "/globops checking the spam wave"}},
    {"gline", "IRC operator", "mask [duration] reason", "Ban a user@host from the whole network",
     "/kline (this server), /zline (an IP, before the connection registers) and /shun (connected "
     "but silenced) take the same arguments; /ungline, /unkline, /unzline and /unshun lift them. "
     "Durations: 0 (permanent), 3600, 30m, 1d, 1w. Without arguments lists the active lines.",
     {"/gline *@1.2.3.4 1d spam bots", "/kline *@bad.isp 0 abuse", "/ungline *@1.2.3.4", "/gline"}},
    {"sajoin", "IRC operator", "nick #channel", "Force a user into (or /sapart out of) a channel",
     "/sanick nick newnick and /samode #channel modes work the same way, ignoring channel rules.",
     {"/sajoin alice #help", "/sapart troll #help", "/samode #chan +o alice"}},
    {"chghost", "IRC operator", "nick host", "Change a user's host (/chgident: the ident)",
     "/sethost host changes your own.", {"/chghost alice staff.sekurnet.org"}},
    {"rehash", "IRC operator", "", "Reload the server configuration",
     "/die and /restart stop or restart the server. Server linking: /squit server reason, and "
     "/quote CONNECT server (iSekur's own /connect reconnects you).",
     {"/rehash", "/squit hub.example.org maintenance"}},
};

const std::vector<CmdInfo>& commands() { return CMDS; }

// does word i (0 = the first after "/cmd") take a nick? From the usage: "nick", "target", "[nick|mask ...]";
// "nick ..." repeats; a leading "[#channel]" is skipped when the first word isn't a channel ("/kick troll").
// web/index.html nickArg() is the same
bool nick_arg(std::string u, size_t i, const std::string& first) {
    u = u.substr(0, u.find(" | "));
    std::vector<std::string> t;
    for (auto w : split(u, ' ')) {
        w.erase(0, w.find_first_not_of('['));
        while (!w.empty() && w.back() == ']') w.pop_back();
        bool rep = w.size() >= 3 && w.compare(w.size() - 3, 3, "...") == 0;
        if (rep) w.resize(w.size() - 3);
        if (!w.empty()) t.push_back(w);
        if (rep) t.push_back("...");
    }
    if (!t.empty() && t[0] == "#channel" && (first.empty() || (first[0] != '#' && first[0] != '&'))) t.erase(t.begin());
    if (i >= t.size()) { if (t.empty() || t.back() != "...") return false; i = t.size() - 1; }
    while (i > 0 && t[i] == "...") i--;
    const std::string& w = t[i];
    return w == "nick" || w == "target" || w.rfind("nick|", 0) == 0;
}

// ---- the field being typed: "/kick #chan al" is at nick in "[#channel] nick [reason]". web/index.html usageAt() is the same
struct UsageWord {
    size_t a, b;                    // where it is in the usage, brackets included
    std::vector<std::string> opts;  // "nick|mask": either
    std::vector<bool> lit;          // that one is typed as it is ("on"), it isn't a name for something ("nick")
    bool opt, open, rep;            // in brackets; what follows is inside its bracket ("[#channel [key]]"); "..."
    std::vector<UsageWord> args;    // of a "[-name name]"
};
struct UsageAlt { std::vector<UsageWord> pos, flags; };  // one of "add word | del word"

static const char* const IGNORE_TYPES = "-pcntidjkx";  // /ignore's: any of the letters, together

static std::vector<UsageAlt> usage_parse(const std::string& u) {
    static const std::set<std::string> NAMES = {"nick", "mask", "number", "name", "path", "N", "M", "text", "minutes", "topic", "item", "host", "target", "page", "station"};
    std::vector<UsageAlt> alts(1);
    int depth = 0, flag_in = -1;  // flag_in: inside a "[-name ...", the depth it closes at
    for (size_t i = 0; i < u.size();) {
        if (u[i] == ' ') { i++; continue; }
        if (u[i] == '|') { alts.emplace_back(), flag_in = -1, i++; continue; }
        size_t e = i;
        while (e < u.size() && u[e] != ' ' && !(u[e] == '|' && e > i && u[e - 1] == ']')) e++;  // "[play [station]|stop": another way there too
        UsageWord w{i, e, {}, {}, false, false, false, {}};
        std::string t = u.substr(i, e - i);
        i = e;
        int in = depth;
        for (char ch : t) depth += ch == '[' ? 1 : ch == ']' ? -1 : 0;
        w.opt = in > 0 || t[0] == '[', w.open = depth > in;
        while (t[0] == '[') t.erase(0, 1), w.a++;  // the word itself, not its brackets
        while (!t.empty() && t.back() == ']' && std::count(t.begin(), t.end(), ']') > std::count(t.begin(), t.end(), '[')) t.pop_back(), w.b--;
        if (t.size() >= 3 && t.compare(t.size() - 3, 3, "...") == 0) w.rep = true, t.resize(t.size() - 3);
        if (size_t br = t.find('['); br != std::string::npos) t.resize(br);  // "name[@network]"
        UsageAlt& alt = alts.back();
        if (t.empty()) {  // "nick ..."
            if (w.rep && !alt.pos.empty()) alt.pos.back().rep = true;
            continue;
        }
        if (w.rep && t.back() == '|') w.rep = false, t += '?';  // "VERSION|TIME|...": or anything else
        w.opts = split(t, '|');
        bool flag = t[0] == '-', arg = flag_in >= 0 && !flag;
        for (auto& o : w.opts)
            w.lit.push_back((isalpha((unsigned char)o[0]) || o[0] == '-') && std::all_of(o.begin(), o.end(), [](unsigned char ch) { return isalnum(ch) || ch == '-'; }) &&
                            (flag || o == "del" || o == "here" || (w.opts.size() > 1 && (arg || !NAMES.count(o)))));
        if (flag) {
            if (w.open) flag_in = in;
            alt.flags.push_back(w);
        } else if (arg) alt.flags.back().args.push_back(w);
        else alt.pos.push_back(w);
        if (flag_in >= 0 && depth <= flag_in) flag_in = -1;
    }
    if (alts.size() > 1)  // a word that starts one of several ways says which: "del" in "add word | del word"
        for (auto& a : alts)
            if (!a.pos.empty() && a.pos[0].opts.size() == 1 && (a.flags.empty() || a.flags[0].a > a.pos[0].a))
                if (const std::string& o = a.pos[0].opts[0]; !NAMES.count(o) && std::all_of(o.begin(), o.end(), [](unsigned char ch) { return islower(ch); })) a.pos[0].lit[0] = true;
    return alts;
}

// o is what was typed, or (cur: still being typed) starts with it
static bool usage_is(const std::string& o, const std::string& w, bool cur) {
    std::string l = irc_lower(o), t = irc_lower(w);
    return cur ? l.rfind(t, 0) == 0 : l == t;
}
static bool usage_fits(const UsageWord& u, const std::string& w, bool cur) {
    if (w.empty()) return true;
    bool chan = w[0] == '#' || w[0] == '&';
    for (size_t i = 0; i < u.opts.size(); i++) {
        const std::string& o = u.opts[i];
        if (u.lit[i] ? usage_is(o, w, cur)
            : o[0] == '#' ? chan
            : o == "nick" ? !chan
            : o == "target" && u.opt ? w[0] != '+' && w[0] != '-'  // "/mode +o bob"
            : o == "N" || o == "M" || o == "number" || o == "minutes" || o == "port" ? std::all_of(w.begin(), w.end(), [](unsigned char ch) { return isdigit(ch); })
            : isdigit((unsigned char)o[0]) ? isdigit((unsigned char)w[0]) != 0
                                           : true)
            return true;
    }
    return false;
}

UsageAt usage_at(const std::string& usage, const std::string& args) {
    UsageAt out;
    auto alts = usage_parse(usage);
    auto W = split(args, ' ');
    if (args.empty() || args.back() == ' ') W.push_back("");
    const std::string& now = W.back();
    auto mark = [&](const UsageWord& u) {
        if (std::pair<size_t, size_t> r{u.a, u.b}; std::find(out.at.begin(), out.at.end(), r) == out.at.end()) out.at.push_back(r);
        for (size_t i = 0; i < u.opts.size(); i++)
            if (u.lit[i] && usage_is(u.opts[i], now, true) && u.opts[i] != IGNORE_TYPES && std::find(out.opts.begin(), out.opts.end(), u.opts[i]) == out.opts.end()) out.opts.push_back(u.opts[i]);
    };
    auto walk = [&](const UsageAlt& a) {
        std::vector<UsageWord> pend;  // a -name's own words, still to come
        std::set<size_t> used;
        size_t at = 0;
        bool again = false;  // the word at `at` repeats, and was there already
        for (size_t k = 0; k < W.size(); k++) {
            const std::string& w = W[k];
            bool cur = k + 1 == W.size();
            if (!pend.empty()) {
                if (cur) mark(pend[0]);
                pend.erase(pend.begin());
                continue;
            }
            if (w[0] == '-') {
                bool is = false;
                for (auto& f : a.flags) {
                    bool hit = f.opts[0] == IGNORE_TYPES && w.find_first_not_of(IGNORE_TYPES) == std::string::npos;
                    for (auto& o : f.opts) hit = hit || usage_is(o, w, cur);
                    if (!hit || (cur && used.count(f.a))) continue;
                    is = true;
                    if (cur) mark(f);
                    else { used.insert(f.a), pend = f.args; break; }
                }
                if (is) continue;
            }
            size_t j = at + (again && !w.empty() && at + 1 < a.pos.size() && a.pos[at + 1].lit[0] && usage_fits(a.pos[at + 1], w, cur) ? 1 : 0);  // "item... [on|off]"
            while (j < a.pos.size() && a.pos[j].opt && !usage_fits(a.pos[j], w, cur)) j++;
            bool miss = j >= a.pos.size() || !usage_fits(a.pos[j], w, cur);
            if (miss) j = at;
            if (!cur) { again = j < a.pos.size() && a.pos[j].rep, at = again ? j : j + 1; continue; }
            if (j >= a.pos.size()) return;  // past the last: the rest of a text
            if (!w.empty()) {
                mark(a.pos[j]);
                out.bad = miss && std::all_of(a.pos[j].lit.begin(), a.pos[j].lit.end(), [](bool l) { return l; });
            } else for (; j < a.pos.size(); j++) {  // nothing typed yet: what may be left out, up to the first that must be there
                mark(a.pos[j]);
                if ((!a.pos[j].opt && !again) || a.pos[j].open) break;
                again = false;
            }
        }
    };
    size_t f = 0;  // the first word that is no -option says which way it is
    while (f + 1 < W.size() && W[f][0] == '-') f++;
    bool cur = f + 1 == W.size();
    auto takes = [&](const UsageAlt& a, bool lit) {
        if (W[f].empty() || W[f][0] == '-') return true;
        for (auto& p : a.pos) {
            for (size_t i = 0; i < p.opts.size(); i++)
                if (lit ? p.lit[i] && usage_is(p.opts[i], W[f], cur) : usage_fits(p, W[f], cur)) return true;
            if (!p.opt) break;
        }
        return false;
    };
    bool any = false;
    for (bool lit : {true, false})
        for (auto& a : alts)
            if ((cur ? !lit : !any) && takes(a, lit)) any = true, walk(a);
    if (!any && cur) for (auto& a : alts) walk(a);
    if (out.opts.size() == 1 && usage_is(out.opts[0], now, false)) out.opts.clear();  // typed out already
    return out;
}

const CmdInfo* find_command(const std::string& name) {
    std::string n = irc_lower(name);
    for (auto& c : CMDS) {
        if (n == c.name) return &c;
        for (auto& a : split(c.aliases, ' '))
            if (n == a) return &c;
    }
    return nullptr;
}

// /help is one line of several rows (badge_kind 'h'): the screens give its marks the theme's colors, see help_rows (tui.cpp) and
// helpEl (index.html). BOLD: a command; ARGS: what it takes, or an aside; HEAD: a heading; a tab: what follows it is a second column
#define ARGS "\x1d"
#define HEAD "\x1f"

static std::string usage(const std::string& name, const std::string& takes) {
    return BOLD "/" + name + BOLD + (takes.empty() ? "" : " " ARGS + takes + ARGS);
}

// the /commands in a text, marked
static std::string marked(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        size_t e = i + 1;
        if (s[i] == '/' && (!i || strchr(" (\"", s[i - 1]))) while (e < s.size() && isalnum((unsigned char)s[e])) e++;
        std::string w = s.substr(i, e - i);
        out += e > i + 1 && find_command(w.substr(1)) ? BOLD + w + BOLD : w;
        i = e;
    }
    return out;
}

// a command's details, a point for each sentence ("e.g. this" isn't an end, nor is one inside parentheses)
static std::vector<std::string> sentences(const std::string& s) {
    std::vector<std::string> out;
    size_t from = 0;
    int in = 0;
    for (size_t i = 0; i + 2 < s.size(); i++) {
        in += (s[i] == '(') - (s[i] == ')' && in);
        if (in || s[i] != '.' || s[i + 1] != ' ' || !(isupper((unsigned char)s[i + 2]) || strchr("/-[+\"", s[i + 2]))) continue;
        out.push_back(s.substr(from, i + 1 - from)), from = i + 2;
    }
    out.push_back(s.substr(from));
    return out;
}

void Core::help(Buffer* b, const std::string& topic) {
    std::string q = topic, text;
    if (!q.empty() && q[0] == '/') q.erase(0, 1);
    auto row = [&](const std::string& t) { text += (text.empty() ? "" : "\n") + t; };
    auto pc = plugin_commands();
    if (q.empty()) {
        row(HEAD "iSekur commands" HEAD);
        row(BOLD "/help" BOLD " " ARGS "command" ARGS " says what one takes, with examples. New here? " BOLD "/guide" BOLD " walks you through the first steps");
        const char* group = "";
        for (auto& c : CMDS) {
            if (std::string(group) != c.group) row(""), row(HEAD + std::string(group = c.group) + HEAD);
            row("  " + usage(c.name, "") + "\t" + c.summary);
        }
        if (!pc.empty()) row(""), row(HEAD "Plugins" HEAD " " ARGS "/plugin manages them" ARGS);
        for (auto& [k, u, pl] : pc) row("  " + usage(k, "") + "\tfrom the " + pl + " plugin");
        row("");
        row(ARGS "Anything else starting with / goes to the server as typed. // sends a line that starts with /" ARGS);
    } else if (const CmdInfo* c = find_command(q)) {
        row(usage(c->name, c->usage)), row(c->summary);
        std::string al;
        for (auto& a : split(c->aliases, ' ')) if (!a.empty()) al += (al.empty() ? "" : ", ") + usage(a, "");
        if (!al.empty()) row(ARGS "Also " ARGS + al);
        row("");
        auto v = sentences(c->details);
        for (auto& t : v) row((v.size() > 1 ? "• " : "") + marked(t));
        row(""), row(HEAD + std::string(c->examples.size() > 1 ? "Examples" : "Example") + HEAD);
        for (auto& e : c->examples) row("  " BOLD + std::string(e) + BOLD);
    } else {
        std::string near;
        for (auto& [k, u, pl] : pc) {
            if (k == irc_lower(q)) row(usage(k, u)), row("A command of the " + pl + " plugin"), row(""), row(marked("/plugin shows what it does and its settings (/plugin list, /plugin set " + pl + " key value)"));
            else if (k.find(irc_lower(q)) != std::string::npos) near += " /" + k;
        }
        for (auto& k : CMDS)
            if (std::string(k.name).find(irc_lower(q)) != std::string::npos) near += " /" + std::string(k.name);
        if (text.empty()) { print(b, LK::ERROR, "No such command: /" + q + (near.empty() ? " - /help lists them all. Unknown commands go to the server as typed" : ". Did you mean:" + near + "?")); return; }
    }
    Line l{time(nullptr), LK::INFO, "", text};
    l.nolog = true, l.badge_kind = 'h';
    add(b, l);
}

// ---- /guide: the first steps, one page at a time in the *guide tab ---------
// mIRC codes like the rest, so the webchat shows the same colors
#define G_TITLE "\x03" "00,02" BOLD          // white on blue
#define G_KEY(k) "\x03" "01,15" " " k " " RESET  // a keycap
#define G_CMD(x) "\x03" "11" BOLD x RESET     // something to type
#define G_VAL(x) "\x03" "13" "\x1d" x RESET   // your value: replace it
#define G_HEAD(x) "\x03" "08" BOLD "▸ " x RESET
#define G_TIP "\x03" "01,09" BOLD " TIP " RESET " "
#define G_NOTE "\x03" "01,08" BOLD " NOTE " RESET " "
#define G_WARN "\x03" "00,04" BOLD " CAREFUL " RESET " "
#define G_OK "\x03" "09" "✔ " RESET

// a page fits an 80x24 terminal (tests/test.cpp checks it): the *guide tab has no time or nick column
struct GuidePage { const char* title; std::vector<const char*> lines; };
static const std::vector<GuidePage> GUIDE = {
    {"Welcome to iSekur", {
        "iSekur is a colorful IRC client for the terminal, with " BOLD "many servers at once" RESET,
        "and a " BOLD "built-in webchat" RESET " that mirrors your session in a browser.",
        "",
        G_HEAD("How the screen works"),
        "  " "\x03" "12" "Top" RESET "     the topic bar, then the " BOLD "tabs" RESET ": servers, channels, private chats",
        "  " "\x03" "12" "Middle" RESET "  the chat, and the " BOLD "nick list" RESET " on the right in channels",
        "  " "\x03" "12" "Bottom" RESET "  the status bar and the " BOLD "input line" RESET ": type to talk, " G_CMD("/commands") " to act",
        "",
        G_HEAD("Turning pages"),
        "  " G_KEY("←") " " G_KEY("→") "  with the input line empty, or click the buttons below",
        "  " G_CMD("/guide 4") " jumps to a page, " G_CMD("/guide") " brings it back",
        "  " G_KEY("q") ", " G_KEY("Esc") " or " G_KEY("Ctrl+W") " closes it",
        "",
        G_TIP "Text in " "\x03" "13" "\x1d" "pink italics" RESET " is yours to replace: " G_CMD("/nick ") G_VAL("yournick"),
    }},
    {"Who you are", {
        "Before connecting, pick the name people will see. For every server:",
        "",
        "  " G_CMD("/set nick ") G_VAL("yournick") "          your nickname",
        "  " G_CMD("/set altnick ") G_VAL("yournick_") "      used if the first one is taken",
        "  " G_CMD("/set realname ") G_VAL("Your Name") "    shown in /whois",
        "  " G_CMD("/save") "                       write them to the config file",
        "",
        G_HEAD("Saved or not?"),
        "  " G_CMD("/set") " changes apply " BOLD "right away" RESET ", but only for this run.",
        "  " G_CMD("/save") " keeps them for the next start, any time.",
        "  " G_CMD("/set") " alone opens the settings window, which marks the unsaved ones.",
        "",
        G_TIP "Already connected? " G_CMD("/nick ") G_VAL("newnick") " changes it now, and it's kept.",
    }},
    {"Your first server", {
        "One command connects, opens a tab for the server and remembers it:",
        "",
        "  " G_CMD("/server irc.SekurNet.org 6697 -tls -name sekurnet -save"),
        "  " G_CMD("/join #iSekur") "   say hi: iSekur's home, with help, news and feedback",
        "",
        G_HEAD("The pieces"),
        "  " "\x03" "10" "6697 -tls" RESET "       an encrypted connection (use it when the network has it)",
        "  " "\x03" "10" "-name sekurnet" RESET "  a short name: its settings are in " BOLD "[server.sekurnet]" RESET,
        "  " "\x03" "10" "-save" RESET "           keep it; without it, it's for this run only",
        "  " "\x03" "10" "-nick " RESET G_VAL("other") "     a different nick on this network only",
        "",
        G_HEAD("Coming and going"),
        "  " G_CMD("/disconnect") " leaves a server (tabs stay), " G_CMD("/connect") " comes back",
        "  " G_CMD("/quit") " leaves this tab's server, " G_CMD("/exit") " closes iSekur",
        "",
        G_NOTE BOLD "irc.SekurNet.org" RESET " is iSekur's own network: others work the same way.",
    }},
    {"Logging in, and your servers", {
        G_HEAD("Registered nick? Log in"),
        "  " G_CMD("/login sasl") " asks for your account and password, and saves them",
        "  " G_CMD("/login nickserv") " for networks without SASL (also: cert, password)",
        "  " G_CMD("/register ") G_VAL("you@mail.org") ", then " G_CMD("/verify ") G_VAL("account code") " where offered",
        "  " G_CMD("/ghost") " when your nick is in use: NickServ frees it and iSekur takes it back",
        "",
        G_HEAD("The servers window"),
        "  " G_CMD("/servers") " manages them: " G_KEY("c") " connects, " G_KEY("l") " login, " G_KEY("n") " adds, " G_KEY("x") " deletes",
        "  Right click a server tab: " BOLD "Connect at startup" RESET " or not, " BOLD "Delete server" RESET,
        "",
        G_HEAD("Behind another bouncer"),
        "  " BOLD "soju" RESET ": " G_CMD("/login sasl") " with your plain user name adds all your networks",
        "  " BOLD "ZNC" RESET ": " G_CMD("/login password") ", and give " G_VAL("user/network:password"),
        "",
        G_NOTE "Self-signed server? " G_CMD("-tls -noverify") ", only if you trust it.",
    }},
    {"On connect, and shortcuts", {
        "A network can do things the moment it connects (the tab's network):",
        "",
        "  " G_CMD("/set server.sekurnet.umodes +ix") "   your user modes",
        "  " G_CMD("/perform add ") G_VAL("/msg NickServ identify secret"),
        "                                    a command to run: one per line, in order",
        "  " G_CMD("/perform preset ") G_VAL("quakenet") "        a ready login: also undernet, eggdrop,",
        "                                    idlerpg",
        "  " G_CMD("/perform") " lists them, " G_CMD("/perform del 2") " removes one. Passwords are encrypted.",
        "",
        G_HEAD("Your own commands"),
        "  " G_CMD("/alias ns /msg NickServ $*") "    then " G_CMD("/ns identify secret") " works",
        "  " G_CMD("&&") " runs several. " G_CMD("$1") ".." G_CMD("$9") " are the words after the name, " G_CMD("$*") " all,",
        "  " G_CMD("$nick") ", " G_CMD("$channel") " and " G_CMD("$server") " fill in from where you are.",
        "  " G_CMD("/alias") " lists them, " G_CMD("/alias del ns") " removes one. Kept at once.",
    }},
    {"Channels and talking", {
        G_HEAD("Channels"),
        "  " G_CMD("/join #channel") "    opens a tab and joins",
        "  " G_CMD("/list") "             browse them, double click to join",
        "  " G_CMD("/part") "             leaves and closes the tab (so does " G_KEY("Ctrl+W") ")",
        "  " G_CMD("/topic ") G_VAL("text") "       sets the topic (or double click the topic bar)",
        "",
        G_HEAD("Talking"),
        "  Type and press " G_KEY("Enter") ". " G_CMD("/me waves") " is an action.",
        "  " G_CMD("/msg ") G_VAL("nick text") " a private message, " G_CMD("/query ") G_VAL("nick") " a private tab.",
        "  " G_KEY("Tab") " completes nicks, channels, commands and settings; " G_VAL(":smi") " + Tab an emoji.",
        "",
        G_HEAD("Answering"),
        "  " G_CMD("/reply ") G_VAL("nick text") "    answers their last message",
        "  " G_CMD("/react ") G_VAL("👍") "           reacts to the last message here",
        "  " G_CMD("/redact") "             takes your last one back (the server must allow it)",
        "  " G_CMD("/spoiler ") G_VAL("text") "      sends it hidden; click it (webchat) or " G_CMD("/reveal") " it",
    }},
    {"The input line", {
        G_HEAD("Quicker typing"),
        "  " G_KEY("↑") " " G_KEY("↓") "            what you typed before in this tab, to fix or send again",
        "  " G_KEY("Ctrl+C") "           colors, " BOLD "bold" RESET ", italic and underline, from a palette",
        "  " G_KEY("Ctrl+U") " " G_KEY("Ctrl+K") "  delete to the start / to the end of the line",
        "  " G_KEY("Alt+Backspace") "    delete the word before the cursor",
        "",
        G_HEAD("Several lines"),
        "  A paste waits in the line, with a ↵ at each break, until you press " G_KEY("Enter") ".",
        "  More than 5 lines? iSekur asks first: " G_CMD("/set paste_confirm 10") " changes that.",
        "",
        G_HEAD("Lines that start with /"),
        "  They are commands. One iSekur doesn't know goes to the server as typed.",
        "  Two slashes say one: " G_CMD("//shrug") " sends " BOLD "/shrug" RESET " to the chat.",
        "",
        G_WARN "With a space before the / it's a message, and everyone reads it.",
        "  For passwords use " G_CMD("/login") ", which asks for them.",
    }},
    {"People", {
        G_HEAD("In the nick list"),
        "  " BOLD "@" RESET " operators run the channel, " BOLD "%" RESET " half operators help, " BOLD "+" RESET " has a voice",
        "  " BOLD "Double click" RESET " a nick to talk privately",
        "  " BOLD "Right click" RESET " it for a menu: whois, CTCP, ignore, op, kick...",
        "",
        G_HEAD("Commands"),
        "  " G_CMD("/whois ") G_VAL("nick") "           who someone is",
        "  " G_CMD("/ignore ") G_VAL("nick") "          hides them (" G_CMD("/unignore") " undoes it)",
        "  " G_CMD("/ignore -u 2h ") G_VAL("nick") "    hides them for a while",
        "  " G_CMD("/notify add ") G_VAL("nick") "      tells you when they come online",
        "  " G_CMD("/away ") G_VAL("lunch") "           marks you away, " G_CMD("/back") " clears it",
        "",
        G_TIP "While you type a command, a list shows what fits:",
        "       " G_KEY("↑") " " G_KEY("↓") " pick, " G_KEY("Tab") " fills.",
    }},
    {"Your channels, every time", {
        "Each server has an " BOLD "autojoin" RESET " list: channels it joins when it connects.",
        "",
        G_HEAD("One by one"),
        "  " G_CMD("/autojoin") "                    this server's list",
        "  " G_CMD("/autojoin add") "                add the channel of this tab",
        "  " G_CMD("/autojoin add #private ") G_VAL("key") "   a channel with a key",
        "  " G_CMD("/autojoin del #old") "           take one out",
        "  Written to the config at once; a channel tab's menu does the same.",
        "",
        G_HEAD("Everything at once"),
        "  " G_CMD("/autojoin snap") "        every server: the channels open " BOLD "right now" RESET,
        "  " G_CMD("/autojoin snap here") "   the same, only for this server",
        "",
        G_TIP "Rearrange your channels, then " G_CMD("/autojoin snap") " to keep the new set.",
        G_TIP "Forget to snap? " G_CMD("/autojoin auto on") " does it for you.",
    }},
    {"Running a channel", {
        "When you're an operator (" BOLD "@" RESET "), these save typing (or right click a nick).",
        "",
        G_HEAD("People"),
        "  " G_CMD("/op") " " G_CMD("/deop") " " G_CMD("/voice") " " G_CMD("/devoice") " " G_CMD("/halfop") " " G_VAL("nick") "   several nicks are fine",
        "  " G_CMD("/kick ") G_VAL("nick reason") "          removes them",
        "  " G_CMD("/invite ") G_VAL("nick") "               asks them in",
        "  " G_CMD("/kickban ") G_VAL("nick reason") "       bans their host and kicks",
        "  " G_CMD("/tempban ") G_VAL("nick 30 reason") "    the same, lifted after 30 minutes",
        "",
        G_HEAD("Bans"),
        "  " G_CMD("/bans") " the ban list window (" G_CMD("e") " exceptions, " G_CMD("I") " invites, " G_CMD("q") " quiets)",
        "  " G_CMD("/ban ") G_VAL("nick") " bans, " G_CMD("/unban ") G_VAL("mask") " lifts one",
        "",
        G_HEAD("The whole channel"),
        "  " G_CMD("/lockdown") " locks it (+mntsi), " G_CMD("/unlock") " opens it again",
        "  " G_CMD("/topicrotate 30 ") G_VAL("one | another") "   a new topic every 30 minutes",
    }},
    {"Twitch chat", {
        "Twitch's chat speaks IRC, so it is one more server, in a tab of its own:",
        "",
        "  " G_CMD("/twitch") "            opens it and asks for your login and token",
        "  " G_CMD("/join ") G_VAL("streamer") "    the chat of " "\x03" "12" "twitch.tv/" RESET G_VAL("streamer"),
        "  " G_CMD("/autojoin add") "      in that channel's tab: rejoined on every start",
        "",
        G_HEAD("Getting a token, once"),
        "  " "\x03" "14" "1." RESET " " "\x03" "12" "\x1f" "dev.twitch.tv/console" RESET ": register an app,",
        "     OAuth Redirect URL " BOLD "http://localhost" RESET,
        "  " "\x03" "14" "2." RESET " " G_CMD("/twitch token") " shows the sign-in link (it takes your Client ID)",
        "  " "\x03" "14" "3." RESET " approve, then copy what follows " BOLD "access_token=" RESET " in the address",
        "  " "\x03" "14" "4." RESET " " G_CMD("/twitch") " and paste it when it asks (it's typed hidden)",
        "",
        G_WARN "The token is a password to your account: never paste it in a chat.",
    }},
    {"Getting around", {
        G_HEAD("Tabs"),
        "  " G_KEY("Alt+1") ".." G_KEY("Alt+9") "    go to tab 1-9         " G_KEY("Alt+0") " the console, and back",
        "  " G_KEY("Alt+↑") " " G_KEY("Alt+↓") "     previous / next tab (or " G_KEY("Ctrl+P") " " G_KEY("Ctrl+N") ")",
        "  " G_KEY("Alt+←") " " G_KEY("Alt+→") "     previous / next server (or " G_KEY("Ctrl+X") ")",
        "  " G_KEY("Ctrl+A") "          next tab with news    " G_KEY("Ctrl+R") " mark all read (" G_CMD("/markall") ")",
        "  " G_KEY("Ctrl+G") " " G_KEY("Alt+J") "   find a tab by name    " G_KEY("Ctrl+W") " close the tab",
        "  " G_KEY("PgUp") " " G_KEY("PgDn") "       scroll the chat       " G_CMD("/clear") " empties it",
        "  " G_CMD("/move ") G_VAL("3") "         put this tab in place 3 (or drag it)",
        "",
        G_HEAD("Showing and hiding"),
        "  " G_KEY("Ctrl+L") " nick list   " G_KEY("Ctrl+T") " topic bar   " G_KEY("F3") " mouse   " G_CMD("/fold") " a server",
        "",
        G_HEAD("Leaving"),
        "  " G_KEY("Alt+D") " detach (stays connected)    " G_KEY("Alt+Q") " quit (asks first)",
        "  " G_KEY("Alt+S") " lock the screen (with a " G_CMD("/lock") " password)",
    }},
    {"Mouse, splits and keys", {
        G_HEAD("The mouse"),
        "  Click tabs and the " "\x03" "08" "[Act: 3]" RESET " numbers, wheel scrolls, " BOLD "drag to copy" RESET,
        "  Right click a tab for its menu. Colors: " "\x03" "10" "news" RESET ", " "\x03" "09" "messages" RESET ", " "\x03" "04" "your nick" RESET,
        "  Links: " BOLD "double click" RESET " opens one, " BOLD "right click" RESET " has Open and Copy URL",
        "",
        G_HEAD("Two tabs at once"),
        "  " G_CMD("/split ") G_VAL("3") "   tab 3 too (or " G_CMD("/split ") G_VAL("#chan") "), " G_CMD("/unsplit") " back to one",
        "  " G_CMD("/split side") " or " G_CMD("stack") ",  " G_KEY("F6") " or " G_KEY("Alt+O") " switches panes",
        "",
        G_HEAD("Your keys"),
        "  " G_CMD("/keys") ", " G_KEY("F1") " or " G_KEY("Alt+K") " shows them all. Pick an action, press a key:",
        "  saved at once. Two in a row work too, like tmux: " G_KEY("Ctrl+B") " then " G_KEY("D"),
        "  " G_KEY("Alt+C") " copies the input line",
        "",
        G_NOTE "On a Mac, Alt is " BOLD "Option" RESET ". If Option+A types " BOLD "å" RESET ", set Option as Alt",
        "  (Ghostty: " BOLD "macos-option-as-alt = left" RESET "; iTerm2: " BOLD "Esc+" RESET "; Terminal: " BOLD "Meta" RESET ")",
    }},
    {"Make it yours", {
        G_HEAD("The settings window"),
        "  " G_CMD("/set") " opens every setting by category:",
        "  " G_KEY("/") " search  " G_KEY("e") " edit  " G_KEY("Space") " flip  " G_KEY("d") " default  " G_KEY("s") " save  " G_KEY("Esc") " close",
        "  A network can override Global's keys, for itself only.",
        "",
        G_HEAD("Little extras"),
        "  " G_CMD("/typing on") "                 messages type themselves out",
        "  " G_CMD("/quiet") "                     hide joins, parts and quits here",
        "  " G_CMD("/statusbar cpu on") "          also mem, load, bat",
        "  " G_CMD("/set timestamp %H:%M:%S") "    seconds in the time stamps",
        "  " G_CMD("/set timestamp_hover both") "  the time only under the mouse",
        "  " G_CMD("/set nick_width 16") "         room for longer nicks",
        "  " G_CMD("/set web_nick_grouping off") " webchat: the nick on every line",
        "  " G_CMD("/set tab_bar_position left") " the tabs as a tree down the side",
        "  " G_CMD("/set nicklist_side left") "    the nick list at the left",
        "  " G_CMD("/set cursor block") "          or blink (default), off",
    }},
    {"Themes", {
        G_CMD("/theme") " opens the picker: type to filter, " G_KEY("↑") " " G_KEY("↓") " preview it live,",
        G_KEY("Enter") " keeps it, " G_KEY("Esc") " goes back. No " G_CMD("/save") " needed.",
        "",
        "  " G_CMD("/theme dracula") "   switch by name. Some to try:",
        "  " "\x03" "13" "dracula" RESET "  " "\x03" "12" "tokyonight" RESET "  " "\x03" "06" "catppuccin-mocha" RESET "  " "\x03" "07" "gruvbox" RESET "  " "\x03" "10" "nord" RESET "  " "\x03" "15" "github-light" RESET,
        "  " BOLD "mirc" RESET " draws its windows like Windows 95",
        "",
        G_HEAD("More from the community"),
        "  The picker lists them under " BOLD "Available" RESET ": " G_KEY("Enter") " installs and applies one.",
        "  A " BOLD "◆" RESET " marks the ones that didn't come with iSekur;",
        "  " G_KEY("Alt+U") " or " G_KEY("Delete") " uninstalls it (asks first).",
        "",
        G_HEAD("No colors"),
        "  " G_CMD("/theme nocolor") "; " G_CMD("$NO_COLOR") " does it for the default theme.",
    }},
    {"Plugins", {
        "Small Lua scripts add what iSekur doesn't. They run in a sandbox.",
        "",
        "  " G_CMD("/plugin") "                  the window: installed and available",
        "  " G_CMD("/plugin install ") G_VAL("name") "     also " G_CMD("remove") ", " G_CMD("set") " and " G_CMD("update"),
        "",
        G_HEAD("A few to start with"),
        "  " BOLD "autoaway" RESET "       away when you're idle or detached, back when you return",
        "  " BOLD "awaylog" RESET "        what you missed while away, summed up",
        "  " BOLD "push" RESET "           highlights and private messages on your phone",
        "  " BOLD "preview" RESET "        what a link is, under the message",
        "  " BOLD "dropzone" RESET "       drop a file or " G_CMD("/upload") " it, get a link",
        "  " BOLD "radio" RESET "          " G_CMD("/radio") ": internet radio",
        "  " BOLD "eventshidemgr" RESET "  runs of joins and parts folded into one row",
        "  " BOLD "nickcolors" RESET "     nicks in their colors in messages and the nick list",
        "  " BOLD "urls" RESET "           every link people post, in a tab of its own",
        "  " BOLD "twilight" RESET "       warmer colors after dark. Also: " BOLD "seen" RESET ", " BOLD "remind" RESET ", " BOLD "zen" RESET "...",
    }},
    {"Never miss a thing", {
        G_HEAD("Highlights"),
        "  Lines with your nick light up, ring and are copied to the console (" G_KEY("Alt+0") ").",
        "  " G_CMD("/hilight add ") G_VAL("word") "   other words too (then " G_CMD("/save") ")",
        "  " G_CMD("/mute") "               no highlights or alerts from this tab",
        "  " G_CMD("/set activity messages") "   joins and parts don't light up a tab",
        "",
        G_HEAD("What you missed"),
        "  A restart shows each tab's last lines again, and a server with history",
        "  sends what was said while you were gone.",
        "  A private chat you close stays closed, until they write again.",
        "  " G_CMD("/markall") "            too much to read? Every tab is marked read",
        "",
        G_HEAD("Logs"),
        "  " G_CMD("/set log on") " + " G_CMD("/save") "   writes everything to disk",
        "  " G_CMD("/logs") "                 browse by network, channel and day, and search",
        "  " G_CMD("/grep ") G_VAL("text") "            search this tab",
    }},
    {"Stay online when you leave", {
        G_HEAD("Detach"),
        "  " G_KEY("Alt+D") ", " G_KEY("Ctrl+Z") " or " G_CMD("/detach") " frees the terminal and " BOLD "stays connected" RESET ".",
        "  " G_CMD("isekur --attach") " (or " G_CMD("isekur") ") brings it back, from any terminal.",
        "  " G_CMD("ssh -t ") G_VAL("host") G_CMD(" isekur --attach") "   from another computer",
        "  " G_CMD("isekur -c ") G_VAL("work.conf") "           one per config; " G_CMD("isekur --list"),
        "",
        G_HEAD("Away"),
        "  Detaching doesn't mark you away by itself:",
        "  " G_CMD("/plugin install autoaway") " does.",
        "",
        G_HEAD("Your other IRC clients"),
        "  irssi, WeeChat, HexChat or mIRC can connect " BOLD "to iSekur" RESET " and share it:",
        "  " G_CMD("/bnc password") ", then " G_CMD("/bnc start") " (" G_CMD("/set bnc.autostart on") " to keep it)",
        "  Log in as " BOLD "user/network:password" RESET ".",
        "",
        G_TIP "A closed terminal or a lost SSH " BOLD "detaches" RESET " too: nothing is lost.",
    }},
    {"The webchat", {
        "The same session, live, in a browser (phones too). Set a login once:",
        "",
        "  " "\x03" "14" "1." RESET " in your shell: " G_CMD("isekur --hash-password") " and copy what it prints",
        "  " "\x03" "14" "2." RESET " " G_CMD("/set web.user ") G_VAL("me"),
        "  " "\x03" "14" "3." RESET " " G_CMD("/set web.password_hash ") G_VAL("the-hash") "   then " G_CMD("/save"),
        "  " "\x03" "14" "4." RESET " " G_CMD("/web start") " and open " "\x03" "12" "\x1f" "http://127.0.0.1:8443" RESET,
        "",
        "  " G_CMD("/set web.autostart on") "   starts it now and with iSekur",
        "",
        G_HEAD("From another machine"),
        "  " G_CMD("/set web.bind 0.0.0.0") ": then it's " BOLD "HTTPS only" RESET " (a self-signed",
        "  certificate is made, or give " BOLD "web.cert" RESET " and " BOLD "web.key" RESET ").",
        "",
        G_TIP "On a server, " G_CMD("isekur --daemon") ": always online, chat from anywhere.",
    }},
    {"The webchat, day to day", {
        G_HEAD("On a phone"),
        "  Share, then " BOLD "Add to Home Screen" RESET " makes it an app.",
        "  Long press: menus. Swipe the chat: next tab; the top bar: an active one.",
        "",
        G_HEAD("In the browser"),
        "  " BOLD "‹" RESET " folds the tab list, " BOLD "›" RESET " opens it. " BOLD "👥" RESET " hides the users.",
        "  The server-rack button lists your servers: edit, connect, delete, add.",
        "  " G_CMD("/split") " works there too, for that browser only.",
        "",
        G_HEAD("Its looks"),
        "  " G_CMD("/set web_font sans") ", " G_CMD("/set web_font_size 18") " (or " G_KEY("Alt+[") " " G_KEY("Alt+]") ")",
        "  " G_CMD("/set web_compact on") "          lines and lists closer together",
        "  " G_CMD("/set web_tree_width 280") "      the tab list's width (120 to 600)",
        "  " G_CMD("/set web_tree_lines on") "       lines joining a network to its channels",
        "  " G_CMD("/set web_tree_autohide on") "    the list slides out at the left edge",
        "  " G_CMD("/set web_unread_badge off") "    no unread counts; " G_CMD("web_tab_icons off") " no icons",
    }},
    {"Privacy and safety", {
        G_HEAD("Lock"),
        "  " G_CMD("/lock on") "            a password before anything shows",
        "  " G_CMD("/set lock_idle 10") "   locks after 10 minutes without typing",
        "  In the webchat, " BOLD "Face ID" RESET " or " BOLD "Touch ID" RESET " can unlock it: Settings, Security",
        "  (needs HTTPS and a host name; the password always works).",
        "  Changing " BOLD "web" RESET ", " BOLD "bnc" RESET ", " BOLD "exec_web" RESET " or " BOLD "dcc_dir" RESET " asks for it, so does " G_CMD("/exit") ".",
        "",
        G_HEAD("Encryption and files"),
        "  " G_CMD("/e2e ") G_VAL("nick") "        an encrypted private chat with another iSekur user",
        "  " G_CMD("/e2e #channel") "    encrypted for all who type the same password",
        "  " G_CMD("/dcc") "             files sent to you wait for " G_CMD("/dcc get"),
        "",
        G_WARN "The config file holds your passwords: it is created private.",
        "  Don't paste it anywhere.",
    }},
    {"When something goes wrong", {
        G_HEAD("Start clean"),
        "  " G_CMD("isekur --safe") "            the nocolor theme and no plugins, this once",
        "  " G_CMD("isekur --noautoconnect") "   connects to no network; both can go together",
        "  Your config isn't changed. " G_CMD("/exit") " first if iSekur is running.",
        "",
        G_HEAD("Find the problem"),
        "  " G_CMD("/checkconf") "    lists what's wrong in the config file",
        "  " G_CMD("/rawlog") "       shows every line to and from this server",
        "  " G_CMD("/reload") "       reads the config file again",
        "  " G_CMD("/update") "       installs the newest iSekur, or says how",
        "  " G_CMD("/restart") "      quits and starts again, say after an update",
        "  " G_CMD("/bug") "          says how to report a bug",
        "",
        G_HEAD("Backups, and moving"),
        "  " G_CMD("/backup") "              your setup in one file, locked with a passphrase",
        "  " G_CMD("/restore ") G_VAL("name") "        " BOLD "replaces" RESET " the current setup with a backup's",
    }},
    {"You're ready", {
        G_OK "Set your nick:  " G_CMD("/set nick ") G_VAL("yournick"),
        G_OK "Connect:        " G_CMD("/server irc.SekurNet.org 6697 -tls -name sekurnet -save"),
        G_OK "Join:           " G_CMD("/join #iSekur"),
        G_OK "Every time:     " G_CMD("/autojoin snap"),
        G_OK "Keep the rest:  " G_CMD("/save") "  (themes and autojoin keep themselves)",
        "",
        G_HEAD("Where to look next"),
        "  " G_CMD("/help") "            every command, by group",
        "  " G_CMD("/help ") G_VAL("command") "    details and examples (" G_CMD("/help server") ")",
        "  " G_CMD("/set") "             every setting, explained in the config file too",
        "  " G_CMD("/guide") "           this guide, any time",
        "",
        "  Questions, ideas, bugs? " G_CMD("#iSekur") " on " BOLD "irc.SekurNet.org" RESET ". Have fun!",
    }},
};

// the guide's mIRC colors in the theme's: each code stands for a role (title, key, command...);
// a role the theme leaves at the terminal default keeps the mIRC color
static std::string themed(const Theme& t, const std::string& s) {
    auto fg = [&](const char* k) { return t.get(k).fg; };
    auto bg = [&](const char* k) { RGB c = t.get(k).bg; return c < 0 ? t.get("default").bg : c; };
    RGB dark = bg("default") < 0 ? 0x000000 : bg("default");  // text on a colored label
    auto nick = [&](size_t i) { return t.nicks.empty() ? -1 : t.nicks[i % t.nicks.size()]; };
    const std::map<std::string, std::pair<RGB, RGB>> role = {
        {"00,02", {fg("tab_active"), bg("tab_active")}},   // the page title
        {"01,15", {fg("topic"), bg("topic")}},             // a key
        {"11", {fg("input_prompt"), -1}},                  // a command
        {"13", {fg("set_value"), -1}},                     // your value
        {"08", {fg("set_key"), -1}},                       // a heading
        {"01,09", {dark, fg("join")}},                     // TIP
        {"01,08", {dark, fg("notice")}},                   // NOTE
        {"00,04", {dark, fg("error")}},                    // CAREFUL
        {"00,12", {fg("menu_sel"), bg("menu_sel")}},       // Prev
        {"00,03", {dark, fg("join")}},                     // Next / Done
        {"09", {fg("join"), -1}}, {"03", {fg("nicklist_voice"), -1}},
        {"14", {fg("timestamp"), -1}}, {"15", {fg("nicklist"), -1}},
        {"12", {fg("info"), -1}}, {"10", {fg("action"), -1}},
        {"06", {nick(6), -1}}, {"07", {nick(1), -1}},
    };
    std::string out;
    for (size_t i = 0; i < s.size();) {
        if (s[i] != '\x03' || i + 1 >= s.size() || !isdigit((unsigned char)s[i + 1])) { out += s[i++]; continue; }
        size_t j = i + 1;
        while (j < s.size() && j < i + 3 && isdigit((unsigned char)s[j])) j++;
        if (j + 1 < s.size() && s[j] == ',' && isdigit((unsigned char)s[j + 1])) {
            j += 2;
            if (j < s.size() && isdigit((unsigned char)s[j])) j++;
        }
        std::string code = s.substr(i + 1, j - i - 1);
        auto r = role.find(code);
        if (r == role.end() || r->second.first < 0 || (code.find(',') != std::string::npos && r->second.second < 0)) out += s.substr(i, j - i);
        else out += "\x04" + rgb_hex(r->second.first).substr(1) + (code.find(',') != std::string::npos ? "," + rgb_hex(r->second.second).substr(1) : "");
        i = j;
    }
    return out;
}

void Core::guide(Buffer* from, const std::string& arg) {
    int n = (int)GUIDE.size();
    if (arg == "on" || arg == "off") {
        cfg["general"]["show_guide"] = arg;
        unsaved["general"].erase("show_guide");
        std::string err;
        if (!ini_save(cfg_path, Ini{{"general", {{"show_guide", arg}}}}, err)) print(from, LK::ERROR, err);
        Buffer* g = find(nullptr, "*guide");
        if (g) guide(g, "page");  // redraw the box
        if (g != from) print(from, LK::INFO, arg == "on" ? "The guide opens at startup again" : "The guide won't open at startup (/guide shows it)");
        return;
    }
    if (arg == "close") { if (Buffer* g = find(nullptr, "*guide")) close(g); return; }
    if (arg == "next") guide_page++;
    else if (arg == "prev") guide_page--;
    else if (!arg.empty() && isdigit((unsigned char)arg[0])) guide_page = atoi(arg.c_str()) - 1;
    else if (arg != "page" && !arg.empty()) { print(from, LK::ERROR, "/guide [page|next|prev|on|off]"); return; }
    guide_page = std::max(0, std::min(guide_page, n - 1));
    Buffer* b = open(nullptr, BT::QUERY, "*guide");
    b->lines.clear(), b->scroll = b->unread = 0;
    notify(Ev::CLEAR, b);
    auto out = [&](const std::string& t) {
        Line l{time(nullptr), LK::INFO, "", themed(theme, " " + t)};
        l.nolog = true;
        add(b, l);
    };
    const GuidePage& p = GUIDE[(size_t)guide_page];
    std::string dots;
    for (int i = 0; i < n; i++) dots += i == guide_page ? "\x03" "09●" : i < guide_page ? "\x03" "03●" : "\x03" "14○";
    out(G_TITLE "  " + std::to_string(guide_page + 1) + ". " + p.title + "  " RESET "  " + dots + RESET);
    out("");
    for (auto& l : p.lines) out(l);
    out("");
    bool first = guide_page == 0, last = guide_page == n - 1;
    std::string prev = first ? "\x03" "14" " ◀ Prev " RESET : "\x03" "00,12" BOLD " ◀ Prev " RESET;
    std::string next = last ? "\x03" "00,03" BOLD " ✔ Done " RESET : "\x03" "00,03" BOLD " Next ▶ " RESET;
    std::string box = opt_on(nullptr, "show_guide", false) ? "\x03" "15" "☐ Don't show this at startup" RESET
                                                           : "\x03" "09" "☑" RESET "\x03" "15" " Don't show this at startup" RESET;
    out(prev + C_DIM "  page " + std::to_string(guide_page + 1) + " of " + std::to_string(n) + "  " RESET + next + "      " + box);
    if (from != b) select(b);
    dirty = true;
}
