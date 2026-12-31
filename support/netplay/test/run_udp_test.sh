#!/usr/bin/env bash
# Host and join as two processes over real UDP on localhost (SPEC.md T3).
set -u
here="$(cd "$(dirname "$0")" && pwd)"
bin="$here/udp_harness"
frames="${1:-600}"
tmp="$(mktemp -d)"
mkdir -p "$tmp/host" "$tmp/join"
# NP_SYSTEM=snes: the SNES core (game in roms/SNES on the server, .sfc)
# NP_SYSTEM=gb2p: Game Boy 2P (roms/GB, .gb), NP_TWO=1 with two games
case "${NP_SYSTEM:-}" in
	snes) sysdir=SNES; ext=sfc ;;
	gb2p) sysdir=GB; ext=gb ;;
	arcade) sysdir=; ext=nes ;;   # nothing from the server: the games are MRA files
	gba) sysdir=GBA; ext=gba ;;   # wireless adapter (SPEC.md 13): each side its own game
	ao486) sysdir=; ext=nes ;;    # network card (SPEC.md 15.4): a LAN room, no game
	*)    sysdir=; ext=nes ;;
esac

# NP_SERVER_BIN: meet through a real netplay-server, which also hands out the game
if [ -n "${NP_SERVER_BIN:-}" ]; then
	mkdir -p "$tmp/srv/roms/$sysdir"
	"$bin" makerom "$tmp/srv/roms/$sysdir/game.$ext"
	[ -n "${NP_TWO:-}" ] && "$bin" makerom "$tmp/srv/roms/$sysdir/game2.$ext" 1
	printf 'port=47846\nkey=testkey\nroms=roms\n' > "$tmp/srv/netplay-server.ini"
	# NP_MEMBERS=required: a closed server (SPEC.md 7, Members): both sides play
	# with their member cards, and neither shows "members only" while its card
	# logs in (the first REG can go before the ticket)
	[ -n "${NP_MEMBERS:-}" ] && printf 'members=%s\n' "$NP_MEMBERS" >> "$tmp/srv/netplay-server.ini"
	"$NP_SERVER_BIN" -config "$tmp/srv/netplay-server.ini" > "$tmp/server.log" 2>&1 &
	sp=$!
	trap 'kill $sp 2>/dev/null' EXIT
	export NP_SERVER=127.0.0.1:47846 NP_KEY=testkey
	# the server is ready (UDP and TCP bound) once it says "MiSTer
	# netplay.ini:", its last line at the start (older servers too); a fixed
	# half second lost the race now and then: the host's first requests were
	# refused and its lobby stayed empty past the harness's 10 s. A server
	# from before member cards (2026-11-23) has no features line.
	for i in $(seq 100); do grep -q "MiSTer netplay.ini:" "$tmp/server.log" && break; sleep 0.1; done
	if [ -n "${NP_MEMBERS:-}" ] && ! grep -qE "features: netplay, (.*, )?members" "$tmp/server.log"; then
		echo "SKIP udp (server members=$NP_MEMBERS): $NP_SERVER_BIN has no member cards"
		exit 0
	fi
fi

"$bin" host "$tmp/host" "$frames" > "$tmp/host.log" 2>&1 &
hp=$!
# NP_DECOY: a second host waits with the same game (nobody joins it)
dp=
if [ -n "${NP_DECOY:-}" ]; then
	mkdir -p "$tmp/decoy"
	NP_NAME=Decoy "$bin" host "$tmp/decoy" "$frames" > "$tmp/decoy.log" 2>&1 &
	dp=$!
fi
sleep 0.3
# through a server the join starts once the server has the host's room open (at most 10 s; its
# log says "opens it", for a game's room and an ao486 room alike), so that the join finds it at
# its first ask, as it did with the Go server, which answered at once (the .NET server's first
# answers take longer)
if [ -n "${NP_SERVER_BIN:-}" ]; then
	for i in $(seq 100); do grep -q " opens it" "$tmp/server.log" && break; sleep 0.1; done
fi
${NP_NEO_SPLIT_JOIN:+env NP_NEO_SPLIT=1} "$bin" join "$tmp/join" "$frames" > "$tmp/join.log" 2>&1 &
jp=$!
# NP_AO486_PLAYERS=3: a third MiSTer joins the ao486 room (through the server, SPEC.md 15.6)
tp=
if [ "${NP_AO486_PLAYERS:-2}" -ge 3 ]; then
	mkdir -p "$tmp/third"
	sleep 0.3
	NP_NAME=Third NP_AO486_TAG=CC "$bin" join "$tmp/third" "$frames" > "$tmp/third.log" 2>&1 &
	tp=$!
fi
wait $hp; hr=$?
wait $jp; jr=$?
tr=0
[ -n "$tp" ] && { wait $tp; tr=$?; }
[ -n "$dp" ] && kill $dp 2>/dev/null

h=$(grep RESULT "$tmp/host.log"); j=$(grep RESULT "$tmp/join.log")
echo "host: $h"
echo "join: $j"
hd=${h##*digest=}; jd=${j##*digest=}
repair_what="turns Netplay off and on"; [ -n "${NP_AO486_RELOAD:-}" ] && repair_what="loads the core again"
label="udp${NP_SYSTEM:+ $NP_SYSTEM}${NP_AO486_NET_OFF:+ (Network Off at the start)}${NP_AO486_PLAYERS:+ ($NP_AO486_PLAYERS players)}${NP_TWO:+ (two games)}${NP_NEO_RAN:+ (host played first: core reload)}${NP_NEO_SPLIT_JOIN:+ (the join has the program in two files)}${NP_OSD:+ (OSD mode${NP_OSD_STEPS:+, stepping})}${NP_SERVER_BIN:+ (server${NP_MEMBERS:+ members=$NP_MEMBERS}${NP_MENU:+, room from the menu}${NP_INCORE:+, Join room in the core}${NP_DECOY:+, two rooms}${NP_AUTOJOIN:+, Join same game}${NP_DIRECT:+, direct=$NP_DIRECT}${NP_SAV:+, .sav})}${NP_GBA_RELOAD:+ ($NP_GBA_RELOAD loads the game again)}${NP_AO486_REPAIR:+ ($NP_AO486_REPAIR $repair_what)}${NP_JOIN_STATUS:+ (the join has $NP_JOIN_STATUS: takes the host settings)}${NP_MATCHMAKER:+ (Netplay > Host and Join in the main menu)}"
ok=0
[ $hr -eq 0 ] && [ $jr -eq 0 ] && [ $tr -eq 0 ] && [ -n "$hd" ] && [ "$hd" = "$jd" ] && ok=1
# NP_MATCHMAKER: the host picked its game in Netplay >
# Host, the join the host's room in Netplay > Join; each core's Main loaded
# them (with the save) from the MGL it was started from
if [ $ok -eq 1 ] && [ -n "${NP_MATCHMAKER:-}" ]; then
	grep -q "picked _Netplay/_Host/" "$tmp/host.log" || { echo "host: did not pick in Netplay > Host"; ok=0; }
	grep -q "picked _Netplay/_Join/.*Host - " "$tmp/join.log" || { echo "join: did not pick the host's room in Netplay > Join"; ok=0; }
	# the MGLs name the core where it is: _Netplay/_Cores, or _Netplay on an older install (the Game Boy run)
	coredir="_Netplay/_Cores/"
	[ "${NP_SYSTEM:-}" = gb2p ] && coredir="_Netplay/GAMEBOY2P"
	grep -q "<rbf>$coredir" "$tmp/host.log" && grep -q "<rbf>$coredir" "$tmp/join.log" || { echo "the MGLs do not name the core in $coredir"; ok=0; }
	for side in host join; do
		grep -q "the pick loads" "$tmp/$side.log" || { echo "$side: the pick's Main loaded nothing"; ok=0; }
	done
fi
# NP_JOIN_STATUS: the host refused the join's settings,
# the join took the host's (its OSD set) and the session played in step
if [ $ok -eq 1 ] && [ -n "${NP_JOIN_STATUS:-}" ]; then
	grep -q "took the host's setting" "$tmp/join.log" || { echo "join: did not take the host's settings"; ok=0; }
	grep -q "\[harness\] status_set" "$tmp/join.log" || { echo "join: no OSD setting set"; ok=0; }
	grep -q "\[harness\] status_set" "$tmp/host.log" && { echo "host: its own settings changed"; ok=0; }
fi
# GBA wireless adapter: both linked (and through the server: with the other's name)
if [ $ok -eq 1 ] && [ "${NP_SYSTEM:-}" = gba ]; then
	for side in host join; do
		grep -q "wireless adapter linked" "$tmp/$side.log" || { echo "$side: not linked"; ok=0; }
	done
	if [ -n "${NP_SERVER_BIN:-}" ]; then
		grep -q "linked with Joinor" "$tmp/host.log" || { echo "host: name of join missing"; ok=0; }
		grep -q "linked with Par..Host" "$tmp/join.log" || { echo "join: name of host missing"; ok=0; }
	fi
fi
# ao486's network card: all linked; through the server the room is a switch
# (SPEC.md 15.6): linked with the room, never direct, the room's names
if [ $ok -eq 1 ] && [ "${NP_SYSTEM:-}" = ao486 ]; then
	sides="host join"; [ -n "$tp" ] && sides="host join third"
	for side in $sides; do
		grep -q "network linked" "$tmp/$side.log" || { echo "$side: not linked"; ok=0; }
		grep "\[harness\] ao486" "$tmp/$side.log"
		# NP_AO486_NET_OFF: Network was Off; Host/Join turns the card on (SPEC.md 15.4)
		if [ -n "${NP_AO486_NET_OFF:-}" ]; then
			grep -q "Network turned On by netplay" "$tmp/$side.log" || { echo "$side: Network not turned on"; ok=0; }
		fi
		if [ -n "${NP_SERVER_BIN:-}" ]; then
			grep -q "network linked with the room (through the server)" "$tmp/$side.log" || { echo "$side: not linked with the room"; ok=0; }
			grep -q "direct connection" "$tmp/$side.log" && { echo "$side: went direct in a switch room"; ok=0; }
		fi
	done
	if [ -n "${NP_SERVER_BIN:-}" ]; then
		grep -q "in the room: .*Joinor" "$tmp/host.log" || { echo "host: name of join missing"; ok=0; }
		grep -q "in the room: Par..Host" "$tmp/join.log" || { echo "join: name of host missing"; ok=0; }
		if [ -n "$tp" ]; then
			grep -q "3 in the room: Par..Host, Joinor, Third" "$tmp/host.log" || { echo "host: the third player not in the room's names"; ok=0; }
		fi
	fi
fi
# a server with TLS (SPEC.md 7, Encryption): each side met it over TLS (its
# fingerprint kept in netplay/servers.txt) and no REG carried the key or a
# member's ticket in clear (t2, the ticket's MAC)
if [ $ok -eq 1 ] && [ -n "${NP_SERVER_BIN:-}" ] && grep -q "TLS on port" "$tmp/server.log"; then
	fp=$(grep -o "fingerprint: [0-9a-f ]*" "$tmp/server.log" | head -1 | sed 's/fingerprint: //; s/ //g')
	for side in host join third; do
		[ -d "$tmp/$side" ] || continue
		grep -q "$fp" "$tmp/$side/netplay/servers.txt" 2>/dev/null || { echo "$side: the server's fingerprint not kept (no TLS?)"; ok=0; }
	done
	grep -q "the key in clear" "$tmp/server.log" && { echo "server: a REG with the key in clear"; ok=0; }
	grep -q "the ticket in clear" "$tmp/server.log" && { echo "server: a REG with a member's ticket in clear"; ok=0; }
	grep -q "server: nonce" "$tmp/host.log" "$tmp/join.log" && { echo "h1's nonce shown on the OSD"; ok=0; }
fi
# through a server: the path the session took, and the names
if [ $ok -eq 1 ] && [ -n "${NP_SERVER_BIN:-}" ] && [ "${NP_SYSTEM:-}" != gba ] && [ "${NP_SYSTEM:-}" != ao486 ]; then
	for side in host join; do
		if [ "${NP_DIRECT:-yes}" = no ]; then
			grep -q "playing with .*through the server" "$tmp/$side.log" || { echo "$side: not through the server"; ok=0; }
			grep -q "direct connection" "$tmp/$side.log" && { echo "$side: went direct with direct=no"; ok=0; }
		else
			grep -q "playing with .*direct" "$tmp/$side.log" || { echo "$side: no direct connection"; ok=0; }
		fi
	done
	if [ -n "${NP_MEMBERS:-}" ]; then
		[ "$(grep -c "is a new member" "$tmp/server.log")" = 2 ] || { echo "server: not two new member cards"; ok=0; }
		grep -q "members only" "$tmp/host.log" "$tmp/join.log" && { echo "members only shown while a card logged in"; ok=0; }
	fi
	grep -q "playing with Joinor" "$tmp/host.log" || { echo "host: name of join missing"; ok=0; }
	grep -q "playing with Par..Host" "$tmp/join.log" || { echo "join: name of host missing"; ok=0; }
	if [ -z "${NP_AUTOJOIN:-}" ]; then
		# Game Boy 2P room names keep the extension (it picks GBC or DMG mode)
		if [ "${NP_SYSTEM:-}" = gb2p ]; then g1=game.$ext g2=game2.$ext; else g1=game g2=game2; fi
		if [ "${NP_SYSTEM:-}" = arcade ]; then
			grep -q "room file: Par..Host - Bubble Bobble (Japan, Ver 0.1).mra" "$tmp/join.log" || { echo "join: room file name"; ok=0; }
			grep -q "room file" "$tmp/host.log" && { echo "host: listed its own room"; ok=0; }
		elif [ -n "${NP_MATCHMAKER:-}" ]; then
			grep -q "the pick loads .*/Rooms/Par..Host - $g1/game.$ext" "$tmp/join.log" || { echo "join: room file name"; ok=0; }
		elif [ -n "${NP_TWO:-}" ]; then
			grep -qE "room file: Par..Host - $g1 \+ $g2/game2?\.$ext" "$tmp/join.log" || { echo "join: room file name"; ok=0; }
		else
			grep -q "room file: Par..Host - $g1/game.$ext" "$tmp/join.log" || { echo "join: room file name"; ok=0; }
		fi
	fi
fi
# NP_OSD_STEPS: stepping past the other choice must not have started a session
if [ $ok -eq 1 ] && [ -n "${NP_OSD_STEPS:-}" ]; then
	grep -q "connecting to host\|joining\|peer=" "$tmp/host.log" && { echo "host: a join session started while stepping through the OSD"; ok=0; }
	grep -q "waiting for player 2" "$tmp/join.log" && { echo "join: a host session started while stepping through the OSD"; ok=0; }
fi
# NP_EXPECT=text: the session must not start, and the host must say why
if [ -n "${NP_EXPECT:-}" ]; then
	label="$label (refused: $NP_EXPECT)"
	ok=1
	grep -q "playing" "$tmp/host.log" "$tmp/join.log" && { echo "a session started"; ok=0; }
	grep -q "$NP_EXPECT" "$tmp/host.log" || { echo "host: no \"$NP_EXPECT\""; ok=0; }
	# NP_JOIN_STUCK: the join took the host's settings once, was refused again
	# and gave up (no loop)
	if [ -n "${NP_JOIN_STUCK:-}" ]; then
		grep -q "host refused: Different core settings" "$tmp/join.log" || { echo "join: did not give up"; ok=0; }
		[ "$(grep -c '\[harness\] status_set' "$tmp/join.log")" = 1 ] || { echo "join: took the settings more than once"; ok=0; }
	fi
fi
if [ $ok -eq 1 ]; then
	echo "PASS $label"
	rm -rf "$tmp"
	exit 0
fi
echo "FAIL $label (logs in $tmp)"
tail -n 20 "$tmp/host.log" "$tmp/join.log" ${tp:+"$tmp/third.log"} ${NP_SERVER_BIN:+"$tmp/server.log"}
exit 1
