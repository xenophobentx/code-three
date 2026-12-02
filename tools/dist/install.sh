#!/bin/sh
# install.sh - installs, updates or removes Code Three, a patch for Need for Speed: Hot Pursuit (2010), on Linux and
# the Steam Deck (Steam + Proton).
#
#   sh install.sh                     install or update
#   sh install.sh --uninstall         remove the patch, put back what the install had moved away (= sh uninstall.sh)
#   sh install.sh --game-dir DIR      use this game folder (the one with NFS11.exe) instead of searching
#
# What it does: copies dinput8.dll, hp.conf (only if there is none) and hp.conf.example next to NFS11.exe and tells
# Wine (in the game's Proton prefix) to load that dinput8.dll, so no launch option is needed. Anything it replaces goes
# into <game folder>/patch-backup/YYYY-MM-DD_HHMMSS first. It never touches the game's own files or the saves.
set -u

APPID=47870
EXE=NFS11.exe
NAME='Need for Speed: Hot Pursuit'
# Strings in the patch's dinput8.dll: "Code Three" in every release, "NFS Hot Pursuit patch" in the test builds before it.
MARK1='Code Three'
MARK2='NFS Hot Pursuit patch'
# The prefix key: an override for NFS11.exe only (Wine reads WINEDLLOVERRIDES first, then this key, then the
# prefix-wide [Software\\Wine\\DllOverrides]; Proton's WINEDLLOVERRIDES does not name dinput8).
REGKEY='[Software\\Wine\\AppDefaults\\NFS11.exe\\DllOverrides]'
REGVAL='"dinput8"="native,builtin"'
LAUNCH='WINEDLLOVERRIDES="dinput8=n,b" %command%'

HERE=$(cd "$(dirname "$0")" && pwd)
MODE=install
GAME=""
while [ $# -gt 0 ]; do
  case "$1" in
    --uninstall|-u|uninstall) MODE=uninstall ;;
    --game-dir) shift; GAME=${1:-} ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "Unknown option: $1 (use --uninstall or --game-dir DIR)"; exit 2 ;;
  esac
  shift
done

STAMP=$(date +%Y-%m-%d_%H%M%S)
BK=""
say() { printf '%s\n' "$*"; }
die() { printf 'STOPPED: %s\n' "$*"; exit 1; }

# ---------------------------------------------------------------- Steam libraries and the game folder
LIBS=""
add_lib() {
  [ -d "$1/steamapps" ] || return 0
  p=$(cd "$1" 2>/dev/null && pwd -P) || return 0
  case "
$LIBS
" in *"
$p
"*) return 0 ;; esac
  LIBS="$LIBS
$p"
}
for root in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root" \
            "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam" "$HOME/snap/steam/common/.local/share/Steam"; do
  [ -d "$root/steamapps" ] || continue
  add_lib "$root"
  vdf="$root/steamapps/libraryfolders.vdf"
  [ -f "$vdf" ] || continue
  # lines like:   "path"   "/run/media/mmcblk0p1"   (a backslash is written as \\)
  sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$vdf" | sed 's/\\\\/\\/g' > "${TMPDIR:-/tmp}/c3-libs.$$"
  while IFS= read -r lib; do add_lib "$lib"; done < "${TMPDIR:-/tmp}/c3-libs.$$"
  rm -f "${TMPDIR:-/tmp}/c3-libs.$$"
done

GAMELIB=""
if [ -z "$GAME" ]; then
  while IFS= read -r lib; do
    [ -n "$lib" ] || continue
    acf="$lib/steamapps/appmanifest_$APPID.acf"
    [ -f "$acf" ] || continue
    dir=$(sed -n 's/^[[:space:]]*"installdir"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$acf" | head -n 1)
    [ -n "$dir" ] && [ -f "$lib/steamapps/common/$dir/$EXE" ] || continue
    GAME="$lib/steamapps/common/$dir"; GAMELIB="$lib"; break
  done <<EOF
$LIBS
EOF
fi
if [ -z "$GAME" ]; then
  say "$NAME was not found in the Steam libraries."
  if [ -t 0 ]; then
    printf 'Type the game folder (the folder with %s) and press Enter: ' "$EXE"
    IFS= read -r GAME || GAME=""
  fi
  [ -n "$GAME" ] || die "no game folder. Run again with: sh install.sh --game-dir \"/path/to/Need for Speed Hot Pursuit\""
fi
GAME=${GAME%/}
[ -f "$GAME/$EXE" ] || die "$EXE is not in $GAME"
say "Code Three, a patch for $NAME (2010)"
say "Game folder: $GAME"

# The Proton prefix: compatdata/<appid> in the game's library first, then in the other libraries.
REG=""
while IFS= read -r lib; do
  [ -n "$lib" ] || continue
  if [ -f "$lib/steamapps/compatdata/$APPID/pfx/user.reg" ]; then REG="$lib/steamapps/compatdata/$APPID/pfx/user.reg"; break; fi
done <<EOF
$GAMELIB
$LIBS
EOF

# ---------------------------------------------------------------- the game must not run
running() {
  if command -v pgrep >/dev/null 2>&1; then
    # Wine names the game's process NFS11.exe; its command line holds ...\NFS11.exe
    pgrep -i -x 'nfs11\.exe' >/dev/null 2>&1 && return 0
    pgrep -f -i '[\\/]nfs11\.exe' >/dev/null 2>&1 && return 0
  else
    ps -e -o args= 2>/dev/null | grep -i -q '[\\/][n]fs11\.exe' && return 0
  fi
  # The prefix's wineserver keeps the registry in memory and writes it back when it exits. Its working folder is
  # /tmp/.wine-<uid>/server-<device>-<inode> of the prefix folder.
  [ -n "$REG" ] && [ -d /proc ] || return 1
  di=$(stat -L -c '%d %i' "$(dirname "$REG")" 2>/dev/null) || return 1
  sdir=$(printf '/tmp/.wine-%s/server-%x-%x' "$(id -u)" $di)
  for pid in $(pgrep -x wineserver 2>/dev/null); do
    [ "$(readlink "/proc/$pid/cwd" 2>/dev/null)" = "$sdir" ] && return 0
  done
  return 1
}
if running; then
  die "$NAME (or its Proton prefix) is still running. Quit the game, wait a few seconds and run this again."
fi

# ---------------------------------------------------------------- helpers
is_ours() { grep -a -q -e "$MARK1" -e "$MARK2" "$1" 2>/dev/null; }
backup_dir() {
  [ -n "$BK" ] && return 0
  mkdir -p "$GAME/patch-backup" || die "cannot make $GAME/patch-backup"
  b="$GAME/patch-backup/$STAMP"; n=2
  while ! mkdir "$b" 2>/dev/null; do b="$GAME/patch-backup/$STAMP-$n"; n=$((n + 1)); [ $n -lt 50 ] || die "cannot make a backup folder"; done
  BK="$b"
}
# move_away NAME KIND: moves <game>/NAME into the backup folder; KIND is patch (ours) or foreign (to restore on uninstall)
move_away() {
  backup_dir
  mv "$GAME/$1" "$BK/$1" || die "cannot move $1 into $BK"
  printf '%s %s\n' "$2" "$1" >> "$BK/backup.txt"
  say "  $1 moved to patch-backup/$(basename "$BK")/"
}
copy_in() { cp "$HERE/$1" "$GAME/$2.c3-new" && mv -f "$GAME/$2.c3-new" "$GAME/$2" || die "cannot write $GAME/$2 (is the folder writable?)"; }

# user.reg: has_override / edit_reg set|unset
has_override() {
  C3KEY=$REGKEY awk 'BEGIN { k = tolower(ENVIRON["C3KEY"]); f = 1 }
    /^\[/ { s = (index(tolower($0), k) == 1); next }
    s && tolower($0) == "\"dinput8\"=\"native,builtin\"" { f = 0 }
    END { exit f }' "$REG"
}
edit_reg() {
  now=$(date +%s)
  ft=$(printf '%x' $(( (now + 11644473600) * 10000000 )))
  C3KEY=$REGKEY C3VAL=$REGVAL C3MODE=$1 C3NOW=$now C3FT=$ft awk '
    BEGIN { k = tolower(ENVIRON["C3KEY"]); v = ENVIRON["C3VAL"]; m = ENVIRON["C3MODE"]; seen = 0; s = 0; pend = 0 }
    function put() { if (pend) { if (m == "set") print v; pend = 0 } }
    /^\[/ { put(); s = (index(tolower($0), k) == 1); if (s) { seen = 1; pend = 1 } print; next }
    pend && /^#time=/ { print; put(); next }
    { put() }
    s && tolower($0) ~ /^"dinput8"=/ { next }
    { print }
    END { put(); if (m == "set" && !seen) { print ""; print ENVIRON["C3KEY"] " " ENVIRON["C3NOW"]; print "#time=" ENVIRON["C3FT"]; print v } }
  ' "$REG" > "$REG.c3-new" || { rm -f "$REG.c3-new"; die "could not edit $REG"; }
  # keep the file's owner and mode: write the new text into the existing file
  cat "$REG.c3-new" > "$REG" && rm -f "$REG.c3-new" || die "could not write $REG"
}
backup_reg() {
  backup_dir
  cp -p "$REG" "$BK/user.reg" || die "cannot back up $REG"
  printf 'copy user.reg (from %s)\n' "$REG" >> "$BK/backup.txt"
}

# ---------------------------------------------------------------- uninstall
if [ "$MODE" = uninstall ]; then
  STAMP="$STAMP-uninstall"
  if [ -f "$GAME/dinput8.dll" ]; then
    if is_ours "$GAME/dinput8.dll"; then move_away dinput8.dll patch
    else say "  dinput8.dll is not the patch's; left alone"; fi
  fi
  for f in hp.conf hp.conf.example hp.conf.new hp-patch.log hp-patch.prev.log hp-keys.txt; do
    [ -f "$GAME/$f" ] && move_away "$f" patch
  done
  # put back what an install moved away (the newest copy), unless something is there again
  for f in dinput8.dll; do
    [ -e "$GAME/$f" ] && continue
    for d in $(ls -1 "$GAME/patch-backup" 2>/dev/null | sort -r); do
      if grep -q -x "foreign $f" "$GAME/patch-backup/$d/backup.txt" 2>/dev/null && [ -f "$GAME/patch-backup/$d/$f" ]; then
        cp -p "$GAME/patch-backup/$d/$f" "$GAME/$f" && say "  $f put back from patch-backup/$d/"
        break
      fi
    done
  done
  if [ -n "$REG" ]; then
    if grep -i -q '^"dinput8"=' "$REG" && C3KEY=$REGKEY awk 'BEGIN { k = tolower(ENVIRON["C3KEY"]); f = 1 }
         /^\[/ { s = (index(tolower($0), k) == 1); next } s && tolower($0) ~ /^"dinput8"=/ { f = 0 } END { exit f }' "$REG"; then
      backup_reg; edit_reg unset; say "  dinput8 override removed from the Proton prefix"
    fi
  fi
  say "Removed. Left alone: your saves and patch-backup/ (what the patch replaced; your settings file is in the"
  say "newest folder there)."
  say "If you had set the launch option $LAUNCH, remove it in Steam (game > Properties > General)."
  exit 0
fi

# ---------------------------------------------------------------- install / update
for f in dinput8.dll hp.conf.example; do
  [ -f "$HERE/$f" ] || die "$f is missing next to install.sh (unpack the whole zip and run install.sh from there)"
done

# dinput8.dll
if [ -f "$GAME/dinput8.dll" ] && cmp -s "$HERE/dinput8.dll" "$GAME/dinput8.dll"; then
  say "  dinput8.dll is already this version"
else
  if [ -e "$GAME/dinput8.dll" ]; then
    if is_ours "$GAME/dinput8.dll"; then move_away dinput8.dll patch
    else say "  another dinput8.dll (another mod or loader) is in the game folder:"; move_away dinput8.dll foreign; fi
  fi
  copy_in dinput8.dll dinput8.dll; say "  dinput8.dll installed"
fi

# the settings file: an existing one is the player's and stays; hp.conf.example always holds this version's defaults
if [ ! -f "$GAME/hp.conf" ]; then
  copy_in hp.conf.example hp.conf; say "  hp.conf installed (default settings)"
else
  say "  your hp.conf is kept"
fi
if cmp -s "$HERE/hp.conf.example" "$GAME/hp.conf.example"; then
  say "  hp.conf.example is already this version"
else
  copy_in hp.conf.example hp.conf.example; say "  hp.conf.example installed (this version's defaults, with a comment for each key)"
fi

# the dinput8 override in the Proton prefix
if [ -z "$REG" ]; then
  say ""
  say "The game's Proton prefix does not exist yet (the game has never been started)."
  say "Start $NAME once from Steam, quit it, and run this script again."
  say "Or set this launch option instead (Steam: game > Properties > General > Launch options):"
  say "  $LAUNCH"
  exit 0
fi
if has_override; then
  say "  dinput8 override is already set in the Proton prefix"
else
  backup_reg; edit_reg set
  if has_override; then say "  dinput8 override set in the Proton prefix ($REG)"
  else die "the override could not be written into $REG; use the launch option: $LAUNCH"; fi
fi
[ -n "$BK" ] && say "Backup of what was replaced: $BK"
say ""
say "Done. Start $NAME from Steam; no launch option is needed."
say "Settings in the game: F1, or hold Back (View) on the pad."
say "If Steam resets the prefix (another Proton version, or \"delete compatibility data\"), run this again or set:"
say "  $LAUNCH"
say "To remove the patch later: sh uninstall.sh"
