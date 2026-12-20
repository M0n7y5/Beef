#!/bin/bash
# Usage: test_helper.sh [path to BeefHelper]. Exits 1 after "FAILED: <check>" and the helper's log.

SCRIPTPATH=$(cd -P -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
ROOTPATH="$(dirname "$(dirname "$SCRIPTPATH")")"
HELPER=${1:-$ROOTPATH/IDE/dist/BeefHelper}
BEEFBUILD=$(dirname "$HELPER")/BeefBuild
TMP=$(mktemp -d /tmp/beefhelper-test.XXXXXX)
WS=$TMP/Tiny
LOG=$TMP/helper.log
export XDG_RUNTIME_DIR=$TMP/run
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
HELPERPID=

cleanup() {
	if [[ -n $HELPERPID ]] && kill -0 "$HELPERPID" 2>/dev/null; then
		kill -9 "$HELPERPID" 2>/dev/null
	fi
	jobs -p | xargs -r kill -9 2>/dev/null
	rm -rf "$TMP"
}
trap cleanup EXIT

fail() {
	echo "FAILED: $1"
	echo "---- helper log"
	cat "$LOG"
	exit 1
}

pass() {
	echo "ok: $1"
}

start_helper() {
	setsid "$HELPER" -workspace="$WS" "$@" </dev/null >>"$LOG" 2>&1 &
	disown
	local line
	line=$("$HELPER" -connect -workspace="$WS" -wait=30 status | head -1)
	HELPERPID=$(sed -n 's/.* pid=\([0-9]*\) .*/\1/p' <<<"$line")
	[[ -n $HELPERPID ]] || fail "helper did not start"
}

client() {
	"$HELPER" -connect -workspace="$WS" "$@"
}

build() {
	OUT=$(client build)
	EXIT=$?
	END=$(grep '^@@ end ' <<<"$OUT")
}

# A build after a source came or went, or after its declarations changed, ends the helper: start a new one and build
build_restarting() {
	build
	RESTART=$(grep '^@@ bye restart ' <<<"$OUT")
	[[ -n $RESTART && $EXIT == 4 && -z $END ]] || fail "$1: no restart: $OUT"
	wait_gone "$HELPERPID" || fail "$1: helper still running after its restart reply"
	start_helper
	build
}

run_tiny() {
	"$WS/build/Debug_Linux64/Tiny/Tiny"
}

set_main() {
	printf 'using System;\n\nnamespace Tiny;\n\nclass Program\n{\n\tpublic static int Main(String[] args)\n\t{\n\t\t%s\n\t\treturn 0;\n\t}\n}\n' "$1" >"$WS/src/Program.bf"
}

wait_gone() {
	for _ in $(seq 100); do
		kill -0 "$1" 2>/dev/null || return 0
		sleep 0.1
	done
	return 1
}

mkdir -p "$WS/src"
printf 'FileVersion = 1\nProjects = {Tiny = {Path = "."}}\n\n[Workspace]\nStartupProject = "Tiny"\n' >"$WS/BeefSpace.toml"
printf 'FileVersion = 1\n\n[Project]\nName = "Tiny"\nStartupObject = "Tiny.Program"\n' >"$WS/BeefProj.toml"
set_main 'Console.WriteLine("tiny v1");'
SOCKET=$("$HELPER" -socketpath -workspace="$WS")
[[ $SOCKET == "$XDG_RUNTIME_DIR"/beefhelper/Tiny-Debug-Linux64-*.sock ]] || fail "socket path $SOCKET"

start_helper
grep -q '^BeefHelper ready ' "$LOG" || fail "ready line"
build
[[ $EXIT == 0 && $END == "@@ end exit=0 errors=0 warnings=0 "* && $(run_tiny) == "tiny v1" ]] || fail "first build: $OUT"
pass "first build"

build
[[ $EXIT == 0 && $(run_tiny) == "tiny v1" ]] || fail "no-change build: $OUT"
pass "no-change build"

set_main 'Console.WriteLine("tiny v2");'
build
[[ $EXIT == 0 && $(run_tiny) == "tiny v2" ]] || fail "changed body: $OUT"
pass "changed body runs"

set_main 'Console.WriteLine("tiny v2"); int32 x = Missing;'
build
[[ $EXIT == 1 && $END == "@@ end exit=1 errors=1 warnings=1 "* ]] || fail "compile error end line: $OUT"
[[ $(grep -c '^ERROR: Identifier not found at line 9:43 in ' <<<"$OUT") == 1 ]] || fail "error line once: $OUT"
[[ $(grep -c "^WARNING(2): BF0168: The variable 'x' is assigned but its value is never used at line 9:39 in " <<<"$OUT") == 1 ]] || fail "warning line once: $OUT"
grep -qx 'Errors: 1. Warnings: 1.' <<<"$OUT" || fail "count line: $OUT"
grep -q '^ERROR-SOFT: Compile failed.' <<<"$OUT" || fail "ERROR-SOFT line: $OUT"
if [[ -x $BEEFBUILD ]]; then
	cp -r "$WS" "$TMP/Cold"
	rm -rf "$TMP/Cold/build"
	COLD=$("$BEEFBUILD" -workspace="$TMP/Cold" 2>&1)
	# Stock BeefBuild draws its progress bar into a pipe as well, and the helper never draws it
	strip() { grep -v '^@@ \|time: \|Total build time\|^\*\+$' | sed -e "s#$1#WS#g" -e 's/^\[ *\]\x08*\**//'; }
	diff <(strip "$TMP/Cold" <<<"$COLD") <(strip "$WS" <<<"$OUT") >/dev/null || fail "output differs from BeefBuild's: $(diff <(strip "$TMP/Cold" <<<"$COLD") <(strip "$WS" <<<"$OUT"))"
	pass "compile error in BeefBuild's form, counted once"
else
	pass "compile error counted once (no BeefBuild beside the helper to compare with)"
fi

set_main 'Console.WriteLine("tiny v3");'
build
[[ $EXIT == 0 && $(run_tiny) == "tiny v3" ]] || fail "fix: $OUT"
pass "fix builds"

printf 'namespace Tiny;\n\nstatic class Extra\n{\n\tpublic static int Value() => 7;\n}\n' >"$WS/src/Extra.bf"
set_main 'Console.WriteLine("tiny v4 {}", Extra.Value());'
build_restarting "new file"
grep -q 'Extra.bf added' <<<"$RESTART" || fail "new file reason: $RESTART"
[[ $EXIT == 0 && $(run_tiny) == "tiny v4 7" ]] || fail "new file: $OUT"
pass "new file restarts the helper, which builds it"

printf 'namespace Tiny;\n\nstatic class Extra\n{\n\tpublic static int Value() => 8;\n}\n' >"$WS/src/Extra.bf"
build
[[ $EXIT == 0 && -n $END && $(run_tiny) == "tiny v4 8" ]] || fail "body change in the new file: $OUT"
printf 'namespace Tiny;\n\nstatic class Extra\n{\n\tpublic static int Value() => 8;\n\tpublic static int Other() => 9;\n}\n' >"$WS/src/Extra.bf"
build
[[ $EXIT == 0 && -n $END ]] || fail "a new member is not a declaration change: $OUT"
pass "body and member changes build in the same helper"

printf 'namespace Tiny;\n\nstatic class Extra\n{\n\tpublic static int Value() => 8;\n\tpublic static int Other() => 9;\n}\n\nstruct Added\n{\n}\n' >"$WS/src/Extra.bf"
build_restarting "declaration change"
grep -q 'Extra.bf declarations changed' <<<"$RESTART" || fail "declaration change reason: $RESTART"
[[ $EXIT == 0 && $(run_tiny) == "tiny v4 8" ]] || fail "after a declaration change: $OUT"
pass "a declaration change restarts the helper"

mkdir -p "$WS/src/Sub/Deeper"
printf 'namespace Tiny;\n\nstatic class Deep\n{\n\tpublic static int Value() => 11;\n}\n' >"$WS/src/Sub/Deeper/Deep.bf"
set_main 'Console.WriteLine("tiny v5 {} {}", Extra.Value(), Deep.Value());'
build_restarting "new folder"
[[ $EXIT == 0 && $(run_tiny) == "tiny v5 8 11" ]] || fail "new folder: $OUT"
pass "new folder"

rm -r "$WS/src/Sub"
set_main 'Console.WriteLine("tiny v6 {}", Extra.Value());'
build_restarting "deleted folder"
[[ $EXIT == 0 && $(run_tiny) == "tiny v6 8" ]] || fail "deleted folder: $OUT"
pass "deleted folder"

rm "$WS/src/Extra.bf"
set_main 'Console.WriteLine("tiny v7");'
build_restarting "deleted file"
grep -q 'Extra.bf removed' <<<"$RESTART" || fail "deleted file reason: $RESTART"
[[ $EXIT == 0 && $(run_tiny) == "tiny v7" ]] || fail "deleted file: $OUT"
set_main 'Console.WriteLine("tiny v8 {}", Extra.Value());'
build
[[ $EXIT == 1 ]] && grep -q "^ERROR: " <<<"$OUT" || fail "deleted file still compiled: $OUT"
set_main 'Console.WriteLine("tiny v8");'
build
[[ $EXIT == 0 && $(run_tiny) == "tiny v8" ]] || fail "after deleted file: $OUT"
pass "deleted file"

SPIN=${SPIN:-1000000000}
slow() {
	printf 'using System;\n\nnamespace Tiny;\n\nstatic class Slow\n{\n\t[Comptime]\n\tstatic int Spin()\n\t{\n\t\tint sum = 0;\n\t\tfor (int i < %s)\n\t\t\tsum += i %% 7;\n\t\treturn sum;\n\t}\n\n\tpublic const int Value = Spin();\n}\n' "$1" >"$WS/src/Slow.bf"
}
# A comptime loop long enough to cancel and to watch from a second client: each change of its bound runs it again
slow $SPIN
set_main 'Console.WriteLine("tiny v9 {}", Slow.Value);'
build_restarting "slow file"
[[ $EXIT == 0 && $(run_tiny) == "tiny v9 "* ]] || fail "slow build: $OUT"
slow $((SPIN + 1))
client build >"$TMP/slow.out" &
SLOWCLIENT=$!
sleep 1
STATUS=$(client status)
grep -q '^@@ status state=building ' <<<"$STATUS" || fail "second client during a build: $STATUS"
pass "second client answered during a build"
CANCEL=$(client cancel)
grep -q '^@@ cancel sent' <<<"$CANCEL" || fail "cancel reply: $CANCEL"
wait $SLOWCLIENT
grep -q '^@@ end exit=1 ' "$TMP/slow.out" && grep -q 'Build canceled' "$TMP/slow.out" || fail "cancelled build: $(cat "$TMP/slow.out")"
pass "cancel"

slow $((SPIN + 2))
BUILDS=$(client status | sed -n 's/.* builds=\([0-9]*\) .*/\1/p')
client build >"$TMP/gone.out" &
GONECLIENT=$!
sleep 1
kill -9 $GONECLIENT
wait $GONECLIENT 2>/dev/null
for _ in $(seq 600); do
	grep -q "state=idle .*builds=$((BUILDS + 1)) " <<<"$(client status)" && break
	sleep 0.5
done
grep -q "state=idle .*builds=$((BUILDS + 1)) " <<<"$(client status)" || fail "build of a client that went away: $(client status)"
build
[[ $EXIT == 0 && $(run_tiny) == "tiny v9 "* ]] || fail "after a client went away: $OUT"
pass "a client that goes away leaves its build to finish"

rm "$WS/src/Slow.bf"
set_main 'Console.WriteLine("tiny v10");'
build_restarting "slow file removed"
[[ $EXIT == 0 && $(run_tiny) == "tiny v10" ]] || fail "after slow: $OUT"

"$HELPER" -workspace="$WS" </dev/null >"$TMP/second.log" 2>&1
SECOND=$?
[[ $SECOND == 3 ]] && grep -q 'another helper serves' "$TMP/second.log" || fail "second helper: exit $SECOND, $(cat "$TMP/second.log")"
pass "a second helper for the workspace refuses"

kill -TERM "$HELPERPID"
wait_gone "$HELPERPID" || fail "SIGTERM did not end the helper"
[[ ! -e $SOCKET ]] || fail "socket left after SIGTERM"
grep -q '^BeefHelper ended: terminate' "$LOG" || fail "SIGTERM end line"
pass "SIGTERM ends it and removes the socket"

start_helper
kill -9 "$HELPERPID"
wait_gone "$HELPERPID"
[[ -S $SOCKET ]] || fail "no stale socket after kill -9"
start_helper
build
[[ $EXIT == 0 && $(run_tiny) == "tiny v10" ]] || fail "build after a stale socket: $OUT"
pass "a stale socket is replaced"

touch -d '+1 minute' "$WS/BeefProj.toml"
OUT=$(client build)
EXIT=$?
[[ $EXIT == 4 ]] && grep -q '^@@ bye restart .*BeefProj.toml changed' <<<"$OUT" || fail "project file change: $OUT"
wait_gone "$HELPERPID" || fail "helper still running after a project file change"
pass "a changed project file ends the helper"

start_helper -maxmem=1
OUT=$(client build status)
grep -q '^@@ end exit=0 ' <<<"$OUT" && grep -q '^@@ bye memory' <<<"$OUT" || fail "memory ceiling: $OUT"
wait_gone "$HELPERPID" || fail "helper still running above the memory ceiling"
pass "the memory ceiling ends the helper after a build"

start_helper -idle=2
sleep 4
wait_gone "$HELPERPID" || fail "idle timeout"
grep -q '^BeefHelper ended: idle' "$LOG" || fail "idle end line"
[[ ! -e $SOCKET ]] || fail "socket left after idle"
pass "idle timeout"

start_helper
OUT=$(client quit)
grep -q '^@@ bye quit' <<<"$OUT" || fail "quit: $OUT"
wait_gone "$HELPERPID" || fail "helper still running after quit"
[[ ! -e $SOCKET ]] || fail "socket left after quit"
pass "quit"

echo "All BeefHelper tests passed"
