#!/bin/sh
# Installs a release package:
#   ./install.sh ~/.local      for you, without sudo: /update then updates it by itself
#   sudo ./install.sh          for everyone, in /usr/local
# iSekur looks for its themes in the share/isekur of both.
set -e
P=${1:-/usr/local}
case $P in /*) ;; *) P=$PWD/$P ;; esac
cd "$(dirname "$0")"
install -d "$P/bin" "$P/share/isekur/themes" "$P/share/man/man1"
install -m 644 isekur.1 "$P/share/man/man1/isekur.1"
install -m 644 themes/*.theme "$P/share/isekur/themes/"
install -m 644 iSekur.conf.example README.md LICENSE "$P/share/isekur/"
# last, and in one step: whatever fails before this leaves the iSekur you have, even while it runs
install -m 755 isekur "$P/bin/isekur.new"
mv -f "$P/bin/isekur.new" "$P/bin/isekur"
echo "installed $P/bin/isekur"
case ":$PATH:" in *":$P/bin:"*) ;; *) echo "$P/bin is not in your PATH: add it, or start iSekur as $P/bin/isekur" ;; esac
