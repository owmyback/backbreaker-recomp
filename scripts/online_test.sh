#!/bin/bash
# Two copies of the game play each other through a local session service (roadmap phase 12, the
# LAN proof): the Xbox LIVE menu, the pregame lobby, team select, the coin toss and the kickoff.
# Needs the Title Update 2 build and a saved profile; nothing leaves this computer.
#
#   scripts/online_test.sh [--code|--code-public|--code-late|--list|--tamper|--crash|--fault|--hang] [BUILD_DIR] [OUT_DIR]     (build-tu2, and a new folder under /tmp)
#
# Without a mode, by Quick Match: the first copy finds no session and hosts; the second starts 20
# seconds later, finds it and joins. With --code, by friend code: the first copy creates a private
# match, and the second is started with the code from the first one's log (--online-join), which
# the game takes as an accepted invitation. With --code-public the same, into a public match: the
# first copy hosts by Quick Match. With --code-late the same again, but the second copy is given
# the code ten seconds after its Start press, at the main menu: as a player is who types it with
# the game already running. With --list, by the "who's hosting" list: the first copy hosts by
# Quick Match, the test waits until the service's list file (--list-file) names it, and the
# second copy goes to Custom Match, searches, and joins the match in the game's Hosted Games
# table. With --tamper, Quick Match through a relay that repeats every
# match packet, changes some and adds its own (tests/tampering_service.py): passes when both
# games dropped those and the match went on all the same. With --crash, Quick Match, and 20
# seconds into the match the test crashes the second copy (SIGSEGV) and starts it again, with
# --keyboard-text to answer the question its next start asks: passes when the crash left its
# note and the service kept a report after the crash (#223; runtime/online/crash_note.h). With
# --fault, Quick Match, and 45 seconds after the players meet the second copy's online update
# faults the way a message it can't take makes it (BB_TEST_PEER_FAULT), holding a guest lock;
# with --hang the first copy's update goes round without end from then (BB_TEST_PEER_HANG). Each
# passes when that game ends the match and not itself (runtime/online/peer_guards.h): the lock
# let go, the other player cut off, both games back out of the session and running to the end,
# and the question about a report asked at once and, answered with --keyboard-text, kept.
#
# The service needs Python's `cryptography` package; ONLINE_TEST_PYTHON names another python3
# than the system's (one in a virtual environment that has it).
#
# Each copy records the match datagrams it receives (--online-record, in OUT/host/logs and
# OUT/client/logs): tests/fuzz/datagram_check_test.cpp reads those files.
# Both copies start at 30 frames a second (a headless run's default) and must step at 60 in the
# session (runtime/frame_rate.cpp). ONLINE_TEST_HOST_FPS=60: the first copy starts at 60 and steps
# at 60 throughout; ONLINE_TEST_CLIENT_FPS=60: the second does. ONLINE_TEST_CLIENT_FLAGS: more options for the second copy (--online-catch-up 0, say).
# ONLINE_TEST_CAPTURE=DIR: each copy also writes DIR/host.capture or DIR/client.capture 40 seconds
# before its end, in the match, and the datagrams it is given after that to .seeds/ beside it
# (--fuzz-capture, for tests/fuzz; #214). A capture holds the game's memory: keep it in .local/.
#
# Each copy gets its own user folder with a copy of game/saves (without a saved profile the menus
# go to Training Camp first). Passes when both logs show the session joined and started and match
# traffic going both ways through the relay; the screenshots show how far the match got.
set -u
cd "$(dirname "$0")/.." || exit 2
mode=quick
case "${1:-}" in
    --code) mode=private; shift ;;
    --code-public) mode=public; shift ;;
    --code-late) mode=late; shift ;;
    --list) mode=list; shift ;;
    --tamper) mode=tamper; shift ;;
    --crash) mode=crash; shift ;;
    --fault) mode=fault; shift ;;
    --hang) mode=hang; shift ;;
esac
BUILD=${1:-build-tu2}
OUT=${2:-$(mktemp -d /tmp/backbreaker-online-test.XXXXXX)}
PLAY=${ONLINE_TEST_PLAY_SECONDS:-150} # from the second copy's side choice: enough for the kickoff and a few downs

[ -x "$BUILD/backbreaker" ] || { echo "no $BUILD/backbreaker: build the Title Update 2 game first (docs/title-update.md)" >&2; exit 2; }
# A build folder says so in its cache; an installed game (an online test installer's bin/) has
# no cache, and its program is looked in instead
if [ -f "$BUILD/CMakeCache.txt" ]; then
    grep -q '^BB_ONLINE:BOOL=ON' "$BUILD/CMakeCache.txt" ||
        { echo "$BUILD was built without online play: cmake -B $BUILD -DBB_ONLINE=ON, then build again" >&2; exit 2; }
else
    grep -aq 'connected to the session service at' "$BUILD/backbreaker" ||
        { echo "$BUILD/backbreaker has no online play" >&2; exit 2; }
fi
[ -d game/saves ] || { echo "no game/saves: the route needs a saved profile (play once past the first Training Camp)" >&2; exit 2; }

mkdir -p "$OUT/host" "$OUT/client"
cp -r game/saves "$OUT/host/saves"
cp -r game/saves "$OUT/client/saves"

PYTHON=${ONLINE_TEST_PYTHON:-python3}
hostflags=""
[ -n "${ONLINE_TEST_HOST_FPS:-}" ] && hostflags="--fps $ONLINE_TEST_HOST_FPS"
clientflags="${ONLINE_TEST_CLIENT_FLAGS:-}"
[ -n "${ONLINE_TEST_CLIENT_FPS:-}" ] && clientflags="$clientflags --fps $ONLINE_TEST_CLIENT_FPS"
"$PYTHON" -c 'import cryptography' 2>/dev/null ||
    { echo "$PYTHON has no 'cryptography' package, which the session service needs (pip install cryptography, or set ONLINE_TEST_PYTHON)" >&2; exit 2; }
service_script=tools/session_service.py
[ "$mode" = tamper ] && service_script=tests/tampering_service.py
# A small puzzle for new installations (4 bits: 16 tries on average, under a second), so that both
# copies solve one before their Quick Match, as a player's game does in about a minute
servicefiles="--work-bits 4 --identities-file $OUT/identities"
case $mode in crash|fault|hang) servicefiles="$servicefiles --reports-file $OUT/reports" ;; esac
# shellcheck disable=SC2086  # $servicefiles is a list of flags
"$PYTHON" "$service_script" --port 0 --key-file "$OUT/service.key" --list-file "$OUT/hosting.json" $servicefiles --verbose >"$OUT/service.log" 2>&1 &
service=$!
trap 'kill $service 2>/dev/null' EXIT
port=
key=
for _ in $(seq 50); do
    port=$(sed -n 's/.*listening on [^:]*:\([0-9]*\) .*/\1/p' "$OUT/service.log")
    key=$(sed -n 's/.*public key: \([0-9a-f]*\)$/\1/p' "$OUT/service.log")
    [ -n "$port" ] && [ -n "$key" ] && break
    sleep 0.1
done
[ -n "$port" ] && [ -n "$key" ] || { echo "the session service did not start: $OUT/service.log" >&2; exit 2; }

presses() { # first second, last second: A every five seconds (team select, ready, the toss, the play, the kick)
    for t in $(seq "$1" 5 "$2"); do printf ',a@%s' "$t"; done
}
run() { # folder, name, presses, seconds, more flags, and the log's name if not the folder's
    local capture="" out=${6:-$1}
    [ -n "${ONLINE_TEST_CAPTURE:-}" ] && capture="--fuzz-capture $ONLINE_TEST_CAPTURE/$1.capture@$(($4 - 40))"
    # Only the scripted pad: a real controller plugged in would steer the test
    # shellcheck disable=SC2086  # $5 and $capture are lists of flags
    SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT=0x0001/0x0001 nice -n 15 "$BUILD/backbreaker" --headless --mute --fixed-seed \
        --user-dir "$OUT/$1" --online "127.0.0.1:$port" --online-key "$key" --online-name "$2" --game-log --online-record $5 $capture \
        --press "$3" --timeout "$4" --screenshot-at "$(($4 - 80)),$(($4 - 5))" >"$OUT/$out.log" 2>&1
    echo "$?" >"$OUT/$out.exit"
}

# Start, Xbox LIVE, Exhibition, Player Match
menu="a@20,right@28,right@30,right@32,a@35,a@40,a@45"
if [ $mode = quick ] || [ $mode = tamper ] || [ $mode = crash ] || [ $mode = fault ] || [ $mode = hang ]; then
    # Quick Match on both. The second copy is in the lobby 55 seconds after its start, 75 after the first's.
    delay=20
    total=$((delay + 70 + PLAY))
    # --fault and --hang: what the match's end asks is answered (one word: the flags are split on spaces)
    hosttest='' clienttest=''
    [ $mode = hang ] && hosttest=45 hostflags="$hostflags --keyboard-text stuck_by_the_test"
    [ $mode = fault ] && clienttest=45 clientflags="$clientflags --keyboard-text ended_by_the_test"
    BB_TEST_PEER_HANG=$hosttest run host Hosty "$menu,a@50,left@85,a@88$(presses 93 $((total - 10)))" "$total" "$hostflags" &
    first=$!
    sleep $delay
    BB_TEST_PEER_FAULT=$clienttest run client Clienty "$menu,a@50,right@67,a@70$(presses 75 $((total - delay - 10)))" "$((total - delay))" "$clientflags" &
    second=$!
    if [ $mode = crash ]; then
        for _ in $(seq 360); do
            grep -Eq '\[session\] session [0-9A-F]+ started' "$OUT/client.log" 2>/dev/null && break
            sleep 0.5
        done
        sleep 20 # into the match
        pkill -SEGV -f -- "--user-dir $OUT/client "
        wait $second
        # Started again: its question is answered with --keyboard-text (one word: the flags are split on spaces)
        run client Clienty "a@30" 40 "$clientflags --keyboard-text froze_at_their_kickoff" client-again
        pkill -TERM -f -- "--user-dir $OUT/host "
    fi
    wait $first $second
else
    if [ $mode = private ]; then
        # Create Match, the stadium, its options, then Availability (the seventh match option): private
        host="$menu,down@50,down@52,a@55,a@62,a@69,down@76,down@78,down@80,down@82,down@84,down@86,right@88,a@92"
    else
        host="$menu,a@50" # Quick Match finds nothing and hosts
    fi
    # When the second copy is in the lobby, counted from the first one's start: the list's way is
    # the longest (the menus, a search, the table)
    lobby=135
    [ $mode = list ] && lobby=165
    total=$((lobby + 5 + PLAY))
    run host Hosty "$host,left@$lobby,a@$((lobby + 3))$(presses $((lobby + 8)) $((total - 10)))" "$total" "$hostflags" &
    first=$!
    started=$SECONDS
    if [ $mode = list ]; then
        found=
        for _ in $(seq 240); do
            grep -q '"host":"Hosty"' "$OUT/hosting.json" 2>/dev/null && { found=1; break; }
            sleep 0.5
        done
        if [ -z "$found" ]; then
            echo "FAIL  the service's list has no match of the first copy's after two minutes ($OUT/hosting.json)"
            wait $first
            exit 1
        fi
        cp "$OUT/hosting.json" "$OUT/hosting-listed.json" # the file itself goes on changing
        echo "ok    the service's list names the first copy's match"
        left=$((total - (SECONDS - started)))
        # Custom Match, Search, then Join on the one match in the Hosted Games table
        run client Clienty "$menu,down@50,a@53,a@60,a@68,right@82,a@85$(presses 90 $((left - 10)))" "$left" "$clientflags" &
    else
        code=
        for _ in $(seq 240); do
            code=$(sed -n 's/.*this session.s friend code: \([A-Z0-9]*\).*/\1/p' "$OUT/host.log" 2>/dev/null | head -1)
            [ -n "$code" ] && break
            sleep 0.5
        done
        if [ -z "$code" ]; then
            echo "FAIL  the first copy's log has no friend code after two minutes ($OUT/host.log)"
            wait $first
            exit 1
        fi
        echo "ok    the first copy's match has a friend code"
        # Start is the second copy's only press before the lobby: the invitation takes it there
        left=$((total - (SECONDS - started)))
        if [ $mode = late ]; then
            run client Friendy "a@20,right@52,a@55$(presses 60 $((left - 10)))" "$left" "$clientflags --online-join $code@30" &
        else
            run client Friendy "a@20,right@40,a@43$(presses 48 $((left - 10)))" "$left" "$clientflags --online-join $code" &
        fi
    fi
    wait $first $!
fi

failed=0
check() { # file, pattern, what
    if grep -Eq "$2" "$OUT/$1"; then echo "ok    $3"; else echo "FAIL  $3  ($OUT/$1 has no /$2/)"; failed=1; fi
}
check host.log '\[online\] connected to the session service .* encrypted' "the first copy's connection is encrypted"
check client.log '\[online\] connected to the session service .* encrypted' "the second copy's connection is encrypted"
check host.log '\[net\] checking the other player'"'"'s packets as the host' "the first copy checks what it is sent as the host (#214)"
check client.log '\[net\] checking the other player'"'"'s packets as the game that joined' "the second copy as the game that joined"
check host.log '\[sandbox\] system calls: ' "the first copy is in its sandbox (#213)"
check client.log '\[sandbox\] system calls: ' "the second copy is in its sandbox"
check host.log '\[sandbox\] window, audio and controllers are up' "the first copy takes no new local connections once it is up"
check client.log '\[sandbox\] window, audio and controllers are up' "the second copy neither"
check host.log '\[online\] match traffic with .* is sealed between the two games' "the first copy has a key with the second that the relay doesn't"
check client.log '\[online\] match traffic with .* is sealed between the two games' "the second copy has that key with the first"
if [ "$mode" = tamper ]; then
    # Thousands by the end of the run: every datagram came twice
    check host.log '\[online\] 1000 datagram\(s\) of match traffic did not open' "the first copy dropped what the relay repeated, changed and made up"
    check client.log '\[online\] 1000 datagram\(s\) of match traffic did not open' "the second copy dropped it too"
elif grep -aq 'did not open with the players' "$OUT/host.log" "$OUT/client.log"; then
    echo "FAIL  match traffic arrived that did not open with the players' key"
    failed=1
else
    echo "ok    all the match traffic opened with the players' key"
fi
check host.log "\\[online\\] this installation's puzzle is solved" "the first copy, new to the service, solved its puzzle"
check client.log "\\[online\\] this installation's puzzle is solved" "the second copy too"
check host.log '\[session\] hosting session' "the first copy hosts"
if [ "${ONLINE_TEST_HOST_FPS:-30}" = 30 ]; then
    check host.log '\[game\] gameplay steps at 60 a second while in an online session' "the first copy, started at 30 fps, steps at 60 in the session"
else
    check host.log '\[game\] gameplay tick 1/60 s' "the first copy steps at 60"
fi
if [ "${ONLINE_TEST_CLIENT_FPS:-30}" = 30 ]; then
    check client.log '\[game\] gameplay steps at 60 a second while in an online session' "the second copy, started at 30 fps, steps at 60 in the session"
else
    check client.log '\[game\] gameplay tick 1/60 s' "the second copy steps at 60"
fi
if [ $mode = quick ] || [ $mode = tamper ] || [ $mode = crash ] || [ $mode = fault ] || [ $mode = hang ]; then
    check client.log '\[session\] search: 1 session' "the second copy's Quick Match finds it"
elif [ $mode = list ]; then
    if grep -Eq '127\.0\.0\.1|"10\.|[0-9A-Fa-f]{16}' "$OUT/hosting-listed.json"; then
        echo "FAIL  the list has an address or an identifier in it ($OUT/hosting-listed.json)"
        failed=1
    else
        echo "ok    the list has no address and no identifier in it"
    fi
    check client.log '\[session\] search: 1 session' "the second copy's Custom Match finds it"
    check client.log 'QoS lookup completed' "and asks the service about the match for the Hosted Games table"
else
    if [ $mode = private ]; then
        check host.log '\[session\] hosting session .* 0 public and 2 private' "its session is private"
    else
        check host.log '\[session\] hosting session .* 2 public and 0 private' "its session is public"
    fi
    check client.log '\[session\] friend code [A-Z0-9]+ is session' "the service resolves the code for the second copy"
    check client.log '\[session\] search by ID: found' "the game takes the invitation and looks the session up"
fi
check client.log 'XNetQosLookup: session 0: round trip to its host through the relay [0-9]+ ms' "the second copy is told a measured round trip to the host"
check client.log '\[session\] joined session' "the second copy joins"
check host.log '\[session\] remote player joined' "the host has the second player in its session"
check client.log '\[session\] remote player joined' "the second copy has the host in its session"
check host.log '\[session\] session [0-9A-F]+ started' "the host starts the match"
check client.log '\[session\] session [0-9A-F]+ started' "the second copy starts the match"
heard=2048 # the log counts in powers of two; a crash 20 seconds into the match is too soon for this one
case $mode in crash|fault|hang) heard=1 ;; esac
check host.log "WSARecvFrom: .*datagram $heard from the relay" "the host hears the match's traffic"
check client.log "WSARecvFrom: .*datagram $heard from the relay" "the second copy hears the match's traffic"
if [ $mode = crash ]; then
    if [ "$(cat "$OUT/client.exit")" = 139 ]; then echo "ok    the second copy crashed (SIGSEGV, from the test)"; else echo "FAIL  the second copy exited with $(cat "$OUT/client.exit") ($OUT/client.log)"; failed=1; fi
    check client.log '\[online\] the game crashed in a match with another player: the next start asks whether to report it' "and left a note for its next start"
    check client-again.log '\[session\] the game crashed in an online match [0-9]+ minute\(s\) ago \(SIGSEGV' "its next start read the note"
    check client-again.log '\[session\] a report after the crash, about [0-9A-F]{16}: status 0, kept' "and, answered with --keyboard-text, the service kept the report"
    if [ -e "$OUT/client/logs/online-crash.txt" ]; then echo "FAIL  the note is still there after the report"; failed=1; else echo "ok    the note is gone once reported"; fi
    kill $service 2>/dev/null
    wait $service 2>/dev/null
    check service.log 'report from [0-9a-f]{8} about [0-9a-f]{8}: crash, the two played that match.*kept for review' "the service checked that the two played that match"
    check reports '"kind": "crash".*"note": "froze_at_their_kickoff"' "and kept the report, with the crash and the player's words"
elif [ $mode = fault ] || [ $mode = hang ]; then
    if [ $mode = fault ]; then
        ended=client other=host
        check client.log '\[online\] BB_TEST_PEER_FAULT: a fault in the online update' "the second copy's online update faults, from the test"
        check client.log "stopped the game's online update \(match ended: a write at guest 00000014" "and the game ends the match, not itself"
        check client.log '\[online\] BB_TEST_PEER_FAULT: the lock at [0-9A-F]{8} is free again' "the guest lock it held is let go"
    else
        ended=host other=client
        check host.log '\[online\] BB_TEST_PEER_HANG: the online update goes round without end' "the first copy's online update is stuck, from the test"
        check host.log "the game's online update has been stuck for 5 s on what the other player sent: ending the match" "the watch sees it after 5 seconds"
        check host.log "stopped the game's online update \(match ended: stuck 5 s" "and the game ends the match, not itself"
    fi
    check $ended.log '\[online\] [0-9]+ player\(s\) cut off' "the other player is cut off"
    check $ended.log '\[session\] remote player left' "the game takes the other player out of its session"
    check $other.log '\[session\] remote player left' "and the other game finds it gone too"
    check $ended.log '\[session\] session [0-9A-F]+ left' "the game leaves the session"
    check $other.log '\[session\] session [0-9A-F]+ left' "and so does the other"
    check $ended.log '\[session\] the game ended an online match 0 minute\(s\) ago \(match ended:' "the game asks about a report once out of the session"
    check $ended.log '\[session\] a report after the crash, about [0-9A-F]{16}: status 0, kept' "and, answered with --keyboard-text, the service kept the report"
    if [ -e "$OUT/$ended/logs/online-crash.txt" ]; then echo "FAIL  the note is still there after the report"; failed=1; else echo "ok    the note is gone once reported"; fi
    for who in host client; do
        if [ "$(cat "$OUT/$who.exit")" = 124 ]; then echo "ok    $who ran to the end"; else echo "FAIL  $who exited with $(cat "$OUT/$who.exit") ($OUT/$who.log)"; failed=1; fi
    done
    kill $service 2>/dev/null
    wait $service 2>/dev/null
    check service.log 'report from [0-9a-f]{8} about [0-9a-f]{8}: crash, the two played that match.*kept for review' "the service checked that the two played that match"
    check reports '"crash": "match ended: .*"kind": "crash"' "and kept the report, with where the update stopped"
else
    check host.log '\[online\] recorded [0-9]{4,} match datagram\(s\) \(0 dropped by the (framing check|checks)\)' "the host recorded what it heard, and the checks dropped none of it"
    check client.log '\[online\] recorded [0-9]{4,} match datagram\(s\) \(0 dropped by the (framing check|checks)\)' "the second copy too"
    for who in host client; do
        # 124 is --timeout's exit: the game ran to the end of the test
        if [ "$(cat "$OUT/$who.exit")" = 124 ]; then echo "ok    $who ran to the end"; else echo "FAIL  $who exited with $(cat "$OUT/$who.exit") ($OUT/$who.log)"; failed=1; fi
    done
    if ls "$OUT"/host/logs/online-crash.txt "$OUT"/client/logs/online-crash.txt >/dev/null 2>&1; then
        echo "FAIL  a match that ended without a crash left a note after a crash"; failed=1
    else
        echo "ok    no note after a crash, with no crash"
    fi
    kill $service 2>/dev/null
    wait $service 2>/dev/null
fi
[ "$mode" = tamper ] && check service.log 'tampering: [1-9][0-9]* repeated, [1-9][0-9]* changed, [1-9][0-9]* invented' "the relay did tamper"
echo "the relay: $(sed -n 's/.*stopped (\(.*\))/\1/p' "$OUT/service.log")"
echo "logs and screenshots: $OUT"
exit $failed
