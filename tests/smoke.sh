#!/usr/bin/env bash
# Smoke tests for the native Muse IDE servers.
#
# Runs everything against a throwaway HOME (/tmp/opencode/muse-smoke-*), on
# test ports, so the live ~/muse-code and the live 4747/4748 servers are never
# touched. The mock opencode from the Rust crate stands in for `opencode serve`
# on 4096 (the real port the C server talks to); the test aborts if 4096 is
# already taken rather than fight a live opencode for it.
set -uo pipefail
cd "$(dirname "$0")/.."
REPO=$PWD

PORT_SERVER=${PORT_SERVER:-4757}
PORT_TERM=${PORT_TERM:-4758}
WORK=$(mktemp -d /tmp/opencode/muse-smoke-XXXXXX)
TESTHOME="$WORK/home"
FAILS=0
PIDS=()

cleanup() {
  for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

pass() { printf '  ok   %s\n' "$1"; }
fail() { printf '  FAIL %s\n' "$1"; FAILS=$((FAILS + 1)); }
check() { # name expected actual
  if [ "$2" = "$3" ]; then pass "$1"; else fail "$1 (expected [$2], got [$3])"; fi
}
has() { # name needle haystack
  case "$3" in *"$2"*) pass "$1" ;; *) fail "$1 (missing [$2] in: ${3:0:300})" ;; esac
}
lacks() { # name needle haystack
  case "$3" in *"$2"*) fail "$1 (unexpected [$2])" ;; *) pass "$1" ;; esac
}

# --- build -----------------------------------------------------------------
if [ ! -x c/muse-server ] || [ ! -x terminal/target/release/muse-terminal ] \
   || [ ! -x terminal/target/release/muse-terminal-test ] \
   || [ ! -x terminal/target/release/muse-mock-opencode ]; then
  make >/dev/null || { echo "build failed"; exit 1; }
fi
if [ ! -x terminal/target/release/muse-mock-opencode ] || [ ! -x terminal/target/release/muse-terminal-test ]; then
  echo "cargo test bins missing -- run: cargo build --release --manifest-path terminal/Cargo.toml" >&2
  exit 1
fi

# --- test tree -------------------------------------------------------------
mkdir -p "$TESTHOME/muse-code/opencode" "$TESTHOME/muse-code/subdir" \
         "$TESTHOME/muse-code/.git" "$TESTHOME/muse-code/node_modules"
printf 'line one\nNEEDLE here\nlast line\n' > "$TESTHOME/muse-code/hello.txt"
printf 'nested\n' > "$TESTHOME/muse-code/subdir/nested.txt"
printf 'hidden\n' > "$TESTHOME/muse-code/.git/HEAD"
printf 'junk\n' > "$TESTHOME/muse-code/node_modules/x.js"

# opencode git repo for /api/git
git -C "$TESTHOME/muse-code/opencode" init -q -b main
printf 'smoke\n' > "$TESTHOME/muse-code/opencode/README"
git -C "$TESTHOME/muse-code/opencode" add README
git -C "$TESTHOME/muse-code/opencode" -c user.name=Smoke -c user.email=smoke@test commit -qm "smoke commit"
COMMIT_SHA=$(git -C "$TESTHOME/muse-code/opencode" log -1 --format=%h)

# server token shared by muse-server and the mock opencode
printf 'smoke-token-1234567890\n' > "$TESTHOME/muse-code/.opencode-serve-token"

# run dir with the binary + static assets (the server serves from exe_dir/static)
mkdir -p "$WORK/bin"
cp -f c/muse-server "$WORK/bin/muse-server"
if [ -d /opt/muse-ide/ide/static ]; then
  cp -r -f /opt/muse-ide/ide/static "$WORK/bin/static"
else
  mkdir -p "$WORK/bin/static/vendor"
  printf '<html><title>Muse IDE</title>stub</html>\n' > "$WORK/bin/static/index.html"
fi

# --- start mock opencode on 4096 -------------------------------------------
if ss -ltn 2>/dev/null | grep -q '127.0.0.1:4096 '; then
  echo "port 4096 is in use (a real opencode serve?) -- smoke test needs it free" >&2
  exit 2
fi
HOME="$TESTHOME" terminal/target/release/muse-mock-opencode > "$WORK/mock.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 1 50); do
  curl -s -m 0.5 -o /dev/null http://127.0.0.1:4096/api/info && break
  sleep 0.1
done

# --- start muse-server -----------------------------------------------------
HOME="$TESTHOME" "$WORK/bin/muse-server" --port "$PORT_SERVER" > "$WORK/server.log" 2>&1 &
SERVER_PID=$!
PIDS+=($SERVER_PID)
for _ in $(seq 1 50); do
  curl -s -m 0.5 -o /dev/null "http://127.0.0.1:$PORT_SERVER/" && break
  sleep 0.1
done
BASE="http://127.0.0.1:$PORT_SERVER"

http() { # method url [json]  -> HTTP_BODY, HTTP_CODE
  local out
  if [ "$1" = GET ]; then
    if [ -n "${3:-}" ]; then out=$(curl -s -w '\n%{http_code}' "$2"); else out=$(curl -s -w '\n%{http_code}' "$2"); fi
  else
    out=$(curl -s -w '\n%{http_code}' -X "$1" -H 'Content-Type: application/json' -d "${3:-}" "$2")
  fi
  HTTP_CODE=${out##*$'\n'}
  HTTP_BODY=${out%$'\n'*}
}

echo "== muse-server (C) on $PORT_SERVER, HOME=$TESTHOME =="

http GET "$BASE/"
check "GET / -> 200" 200 "$HTTP_CODE"
has "GET / serves the IDE page" "Muse IDE" "$HTTP_BODY"
check "GET / content-type text/html" "text/html" "$(curl -s -o /dev/null -w '%{content_type}' "$BASE/")"

http GET "$BASE/api/list?path="
check "GET /api/list -> 200" 200 "$HTTP_CODE"
has "list has hello.txt" '{"name":"hello.txt","dir":false,"path":"hello.txt"}' "$HTTP_BODY"
has "list has subdir (dir:true)" '"name":"subdir","dir":true' "$HTTP_BODY"
lacks "list hides .git" '.git' "$HTTP_BODY"
lacks "list hides node_modules" 'node_modules' "$HTTP_BODY"

http GET "$BASE/api/list?path=subdir"
has "list subdir path is relative" '"path":"subdir"' "$HTTP_BODY"
has "list subdir has nested.txt" '"path":"subdir/nested.txt"' "$HTTP_BODY"

http GET "$BASE/api/list?path=../"
check "GET /api/list?path=../ -> 403" 403 "$HTTP_CODE"
http GET "$BASE/api/list?path=/etc"
check "GET /api/list?path=/etc -> 403" 403 "$HTTP_CODE"

http GET "$BASE/api/file?path=hello.txt"
check "GET /api/file -> 200" 200 "$HTTP_CODE"
has "file content + path" '"path":"hello.txt","content":"line one\nNEEDLE here\nlast line\n"' "$HTTP_BODY"

http GET "$BASE/api/file?path=missing.txt"
check "GET /api/file missing -> 404" 404 "$HTTP_CODE"
http GET "$BASE/api/file?path=../etc/passwd"
check "GET /api/file outside root -> 404" 404 "$HTTP_CODE"

http POST "$BASE/api/create" '{"path":"newdir/sub/new.txt","kind":"file"}'
check "POST /api/create file -> 200" 200 "$HTTP_CODE"
has "create returns ok+path" '"ok":true,"path":"newdir/sub/new.txt"' "$HTTP_BODY"
[ -f "$TESTHOME/muse-code/newdir/sub/new.txt" ] && pass "created file on disk" || fail "created file missing on disk"

http POST "$BASE/api/create" '{"path":"newdir/sub/new.txt","kind":"file"}'
check "POST /api/create duplicate -> 400" 400 "$HTTP_CODE"
has "duplicate says already exists" 'already exists' "$HTTP_BODY"

http POST "$BASE/api/create" '{"path":"newdir/folder","kind":"folder"}'
check "POST /api/create folder -> 200" 200 "$HTTP_CODE"
[ -d "$TESTHOME/muse-code/newdir/folder" ] && pass "created folder on disk" || fail "created folder missing"

http POST "$BASE/api/save" '{"path":"newdir/sub/new.txt","content":"saved ünïcode\nline2\n"}'
check "POST /api/save -> 200" 200 "$HTTP_CODE"
http GET "$BASE/api/file?path=newdir/sub/new.txt"
has "save round-trips unicode content" 'saved ünïcode\nline2\n' "$HTTP_BODY"

http POST "$BASE/api/create" '{"path":"../escape.txt","kind":"file"}'
check "POST /api/create outside root -> 403" 403 "$HTTP_CODE"
http POST "$BASE/api/save" '{"path":"/etc/muse-should-not-exist","content":"x"}'
check "POST /api/save absolute outside root -> 403" 403 "$HTTP_CODE"

http GET "$BASE/api/search?q=NEEDLE"
check "GET /api/search -> 200" 200 "$HTTP_CODE"
has "search finds hello.txt:2" '{"path":"hello.txt","line":2,"text":"NEEDLE here"}' "$HTTP_BODY"
has "search echoes query" '"query":"NEEDLE"' "$HTTP_BODY"
http GET "$BASE/api/search?q="
check "GET /api/search empty -> 400" 400 "$HTTP_CODE"
has "empty query error" '"error":"empty query"' "$HTTP_BODY"

http GET "$BASE/api/git"
check "GET /api/git -> 200" 200 "$HTTP_CODE"
has "git branch main" '"branch":"main"' "$HTTP_BODY"
has "git lastCommit" "\"lastCommit\":\"$COMMIT_SHA smoke commit\"" "$HTTP_BODY"
has "git repo path" "$TESTHOME/muse-code/opencode" "$HTTP_BODY"

http POST "$BASE/api/run" '{"cmd":"echo out1; echo err1 >&2; exit 3"}'
check "POST /api/run -> 200" 200 "$HTTP_CODE"
has "run exit code 3" '"code":3' "$HTTP_BODY"
has "run captures stdout" 'out1' "$HTTP_BODY"
has "run captures stderr" 'err1' "$HTTP_BODY"
http POST "$BASE/api/run" '{"cmd":"   "}'
check "POST /api/run empty -> 400" 400 "$HTTP_CODE"
http POST "$BASE/api/run" '{"cmd":"pwd"}'
has "run cwd is root" "$TESTHOME/muse-code" "$HTTP_BODY"

http POST "$BASE/api/delete" '{"path":"newdir"}'
check "POST /api/delete dir -> 200" 200 "$HTTP_CODE"
[ ! -e "$TESTHOME/muse-code/newdir" ] && pass "deleted dir on disk" || fail "dir still on disk"
http POST "$BASE/api/delete" '{"path":"."}'
check "POST /api/delete root -> 403" 403 "$HTTP_CODE"
has "delete root error" '"error":"bad path"' "$HTTP_BODY"
http POST "$BASE/api/delete" '{"path":"nope"}'
check "POST /api/delete missing -> 404" 404 "$HTTP_CODE"

http POST "$BASE/api/log" '{"event":"smoke_event","title":"smoke title","host":"127.0.0.1","error":""}'
check "POST /api/log -> 200" 200 "$HTTP_CODE"
has "log line written" '"event":"smoke_event"' "$(cat "$TESTHOME/muse-code/muse-view.log" 2>/dev/null)"
has "log has src renderer" '"src":"renderer"' "$(cat "$TESTHOME/muse-code/muse-view.log" 2>/dev/null)"

http GET "$BASE/api/opencode-health"
check "GET /api/opencode-health -> 200" 200 "$HTTP_CODE"
has "health ok against mock opencode" '"ok":true,"status":"connected","version":"mock-1.0","hostname":"smoke-test","providers":1' "$HTTP_BODY"
has "health authStore false before auth.json exists" '"authStore":false' "$HTTP_BODY"
mkdir -p "$TESTHOME/.local/share/opencode"
: > "$TESTHOME/.local/share/opencode/auth.json"
http GET "$BASE/api/opencode-health"
has "health authStore true after auth.json" '"authStore":true' "$HTTP_BODY"

http POST "$BASE/api/opencode/start" '{}'
check "POST /api/opencode/start -> 200" 200 "$HTTP_CODE"
has "start reports connected" '"ok":true,"status":"connected","version":"mock-1.0"' "$HTTP_BODY"

http POST "$BASE/api/chat/send" '{"text":"hello"}'
check "POST /api/chat/send -> 200" 200 "$HTTP_CODE"
has "chat ok + sessionID + reply" '"ok":true,"sessionID":"ses_mock","reply":"mock reply: hello"' "$HTTP_BODY"
has "chat returns messages array" '"messages":[{"role":"user","text":"hello"},{"role":"assistant","text":"mock reply: hello","error":""}]' "$HTTP_BODY"

http POST "$BASE/api/chat/send" '{"text":"PROVIDER_ERROR"}'
check "POST /api/chat/send provider error -> 200" 200 "$HTTP_CODE"
has "provider error type" '"errorType":"provider"' "$HTTP_BODY"
has "provider error plain text" 'The model provider refused the request: model not found: mock' "$HTTP_BODY"
has "provider error detail" '"detail":"{\"message\":\"model not found: mock\"}"' "$HTTP_BODY"

http POST "$BASE/api/chat/send" '{"text":"   "}'
check "POST /api/chat/send empty -> 400" 400 "$HTTP_CODE"
has "empty message error" '"error":"empty message"' "$HTTP_BODY"

http GET "$BASE/vendor/xterm.css"
check "GET /vendor/xterm.css -> 200" 200 "$HTTP_CODE"
check "vendor css content-type" "text/css" "$(curl -s -o /dev/null -w '%{content_type}' "$BASE/vendor/xterm.css")"
check "GET /vendor/nope.js -> 404" 404 "$(curl -s -o /dev/null -w '%{http_code}' "$BASE/vendor/nope.js")"
check "GET /api/nope -> 404" 404 "$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/nope")"
check "POST /api/nope -> 404" 404 "$(curl -s -o /dev/null -w '%{http_code}' -X POST -d '{}' "$BASE/api/nope")"

# second copy on the same port must say so in one line and exit 0
SECOND_OUT=$(HOME="$TESTHOME" "$WORK/bin/muse-server" --port "$PORT_SERVER" 2>&1); SECOND_RC=$?
check "second muse-server exits 0" 0 "$SECOND_RC"
has "second muse-server says already in use" "already in use" "$SECOND_OUT"
lacks "second muse-server has no traceback" "Traceback" "$SECOND_OUT"

if grep -qi 'traceback\|segmentation\|panic' "$WORK/server.log"; then
  fail "server log clean (found traceback/panic)"
else
  pass "server log clean"
fi

# --- muse-terminal (Rust) --------------------------------------------------
echo "== muse-terminal (Rust) on $PORT_TERM, HOME=$TESTHOME =="
HOME="$TESTHOME" terminal/target/release/muse-terminal --port "$PORT_TERM" > "$WORK/terminal.log" 2>&1 &
TERM_PID=$!
PIDS+=($TERM_PID)
sleep 0.5

HOME="$TESTHOME" terminal/target/release/muse-terminal-test --port "$PORT_TERM" > "$WORK/termtest.log" 2>&1
TERM_RC=$?
cat "$WORK/termtest.log"
if [ "$TERM_RC" -eq 0 ]; then pass "muse-terminal-test ALL PASS"; else fail "muse-terminal-test failed (rc=$TERM_RC)"; fi

SECOND_TOUT=$(HOME="$TESTHOME" terminal/target/release/muse-terminal --port "$PORT_TERM" 2>&1); SECOND_TRC=$?
check "second muse-terminal exits 0" 0 "$SECOND_TRC"
has "second muse-terminal says already in use" "already in use" "$SECOND_TOUT"

# the session thread logs "session closed" once its shell is reaped; give it a beat
sleep 1
has "terminal.log written" "session closed" "$(cat "$TESTHOME/muse-code/terminal.log" 2>/dev/null)"
has "terminal.log logged rejected origin" "rejected origin" "$(cat "$TESTHOME/muse-code/terminal.log" 2>/dev/null)"

if grep -qi 'panic\|thread .* panicked' "$WORK/terminal.log"; then
  fail "terminal log clean (found panic)"
else
  pass "terminal log clean"
fi

# --- summary ---------------------------------------------------------------
echo
if [ "$FAILS" -eq 0 ]; then
  echo "SMOKE RESULT: ALL PASS"
else
  echo "SMOKE RESULT: $FAILS FAILURE(S)"
  echo "--- server.log ---"; cat "$WORK/server.log"
  echo "--- terminal.log ---"; cat "$WORK/terminal.log"
fi
exit "$FAILS"
