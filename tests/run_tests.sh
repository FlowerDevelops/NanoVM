#!/bin/sh
# NanoVM test suite: no Firecracker/KVM required for the core tests.
# Everything runs against a temporary NANOVM_HOME / NANOVM_CONFIG.
# Set NANOVM_TEST_BOOT=1 to also boot-test with a real Firecracker binary
# (then NANOVM_FIRECRACKER must point at it and a real image is built).
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN="$ROOT/nanovm"
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); printf 'ok   %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf 'FAIL %s\n' "$1"; }
check(){ if eval "$2"; then ok "$1"; else bad "$1"; fi; }

[ -x "$BIN" ] || { echo "build first: make" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'kill %1 %2 2>/dev/null; rm -rf "$TMP"' EXIT INT TERM
export NANOVM_HOME="$TMP/home"
export NANOVM_CONFIG="$TMP/config"
mkdir -p "$NANOVM_HOME" "$NANOVM_CONFIG" "$TMP/work"

run() { "$BIN" "$@"; }

echo "== basics =="
OUT=$(run --version 2>&1); check "version mentions NanoVM" "echo \"\$OUT\" | grep -q NanoVM"
OUT=$(run --help 2>&1);    check "help lists commands" "echo \"\$OUT\" | grep -q 'snapshot create' && echo \"\$OUT\" | grep -q 'proxy'"
OUT=$(run doctor 2>&1);    check "doctor runs" "echo \"\$OUT\" | grep -qi firecracker"
OUT=$(run completion bash 2>&1); check "bash completion" "echo \"\$OUT\" | grep -q _nanovm"

echo "== presets / images (make your own) =="
run preset init "$TMP/work/myimg" --name myimg >/dev/null 2>&1
check "preset init scaffolds" "[ -f '$TMP/work/myimg/preset.conf' ]"
# Dummy kernel/rootfs: enough for NanoVM logic (Firecracker never runs here).
head -c 1048576 /dev/zero > "$TMP/work/myimg/vmlinux"
head -c 1048576 /dev/zero > "$TMP/work/myimg/rootfs.ext4"
OUT=$(run import "$TMP/work/myimg" 2>&1); check "import local preset folder" "echo \"\$OUT\" | grep -q Imported"
OUT=$(run images 2>&1);       check "images lists imported image" "echo \"\$OUT\" | grep -q myimg"
OUT=$(run preset show myimg 2>&1); check "preset show" "echo \"\$OUT\" | grep -q 'vcpu='"

echo "== VM lifecycle without starting (create/clone/ps/rm) =="
OUT=$(run create --name test1 myimg 2>&1)
check "create prints name" "echo \"\$OUT\" | grep -q '^test1'"
check "vm.conf + own rootfs copy exist" "[ -f '$NANOVM_HOME/vms/test1/vm.conf' ] && [ -f '$NANOVM_HOME/vms/test1/rootfs.ext4' ]"
OUT=$(run ps -a 2>&1); check "ps -a shows stopped VM" "echo \"\$OUT\" | grep -q test1"
OUT=$(run inspect test1 2>&1); check "inspect shows image" "echo \"\$OUT\" | grep -q 'image=myimg'"
OUT=$(run run --dry-run myimg 2>&1)
check "run --dry-run prints Firecracker plan" "echo \"\$OUT\" | grep -q InstanceStart && echo \"\$OUT\" | grep -q /boot-source"
OUT=$(run start test1 --dry-run 2>&1); check "start --dry-run" "echo \"\$OUT\" | grep -q /machine-config"
OUT=$(run clone test1 test2 2>&1); check "clone" "echo \"\$OUT\" | grep -q Cloned"
OUT=$(run rm test2 2>&1); check "rm cloned VM" "echo \"\$OUT\" | grep -q Removed"
OUT=$(run snapshot ls test1 2>&1); check "snapshot ls (none)" "echo \"\$OUT\" | grep -qi 'No snapshots'"
OUT=$(run preset export myimg "$TMP/work/exported" 2>&1); check "preset export (share)" "[ -f '$TMP/work/exported/preset.conf' ]"
OUT=$(run import "$TMP/work/exported" --name myimg-copy 2>&1); check "re-import exported as other name" "echo \"\$OUT\" | grep -q myimg-copy"

echo "== pull: API later, local-only now =="
OUT=$(run pull some-remote-preset 2>&1); rc=$?
check "pull explains API-not-wired-yet" "echo \"\$OUT\" | grep -qi 'not wired yet' && [ $rc -ne 0 ]"

echo "== proxy: allow/deny + fake->real token swap =="
freep() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'; }
PPORT=$(freep); UPORT=$(freep)
cat > "$NANOVM_CONFIG/proxy.conf" <<EOF
listen=127.0.0.1:$PPORT
default=deny
allow=127.0.0.1
deny=blocked.example
EOF
printf 'sub=FAKE_TOKEN_FOR_TEST=>REAL_SECRET_123\n' > "$NANOVM_CONFIG/secrets.conf"
chmod 600 "$NANOVM_CONFIG/secrets.conf"

cat > "$TMP/upstream.py" <<'PY'
import http.server, sys
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = ("auth=" + (self.headers.get("Authorization") or "")).encode()
        self.send_response(200); self.send_header("Content-Type","text/plain")
        self.send_header("Content-Length", str(len(body))); self.end_headers()
        self.wfile.write(body)
    def log_message(self, *a): pass
http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
PY
python3 "$TMP/upstream.py" "$UPORT" & UPID=$!
# Launch $BIN directly (not via the run() function) so $! is the proxy pid and kill works.
"$BIN" proxy --foreground --listen "127.0.0.1:$PPORT" >"$TMP/proxy.out" 2>"$TMP/proxy.log" & PROXYPID=$!
# Wait for BOTH servers by raw TCP connect only. (An HTTP request to the
# proxy with no upstream would make it try to proxy to itself; and curl
# must not arrive before the python upstream has bound its port.)
for i in $(seq 1 50); do
  python3 -c "import socket,sys
def ok(p):
 s=socket.socket(); s.settimeout(0.2); r=s.connect_ex(('127.0.0.1', p)); s.close(); return r==0
sys.exit(0 if ok($PPORT) and ok($UPORT) else 1)" && break
  sleep 0.1
done

# This host may set no_proxy=127.0.0.1, which makes curl bypass any proxy
# for loopback targets. Clear proxy-related env for the test curls only.
unset no_proxy NO_PROXY http_proxy HTTP_PROXY https_proxy HTTPS_PROXY
OUT=$(curl -s --max-time 5 --noproxy "" -x "http://127.0.0.1:$PPORT" "http://127.0.0.1:$UPORT/" -H "Authorization: Bearer FAKE_TOKEN_FOR_TEST")
check "proxy swaps fake token for real (upstream sees real)" "echo \"\$OUT\" | grep -q REAL_SECRET_123"
check "upstream never saw the fake token" "! echo \"\$OUT\" | grep -q FAKE_TOKEN_FOR_TEST"
check "real token never written to proxy log" "! grep -q REAL_SECRET_123 '$TMP/proxy.log'"
OUT=$(curl -s --max-time 5 --noproxy "" -w '\n%{http_code}' -x "http://127.0.0.1:$PPORT" "http://blocked.example/" 2>/dev/null)
check "proxy denies blocked domain (403)" "echo \"\$OUT\" | grep -q 403"
OUT=$(run proxy test 127.0.0.1 2>&1); rc=$?
check "proxy test: allowed host verdict" "echo \"\$OUT\" | grep -q '^allow' && [ $rc -eq 0 ]"
OUT=$(run proxy test blocked.example 2>&1); rc=$?
check "proxy test: denied host verdict" "echo \"\$OUT\" | grep -q '^deny' && [ $rc -ne 0 ]"
OUT=$(run proxy status 2>&1)
check "proxy status shows policy without leaking secrets" "echo \"\$OUT\" | grep -q 'token substitution' && ! echo \"\$OUT\" | grep -q REAL_SECRET_123"
kill "$PROXYPID" "$UPID" 2>/dev/null; wait "$PROXYPID" 2>/dev/null; wait "$UPID" 2>/dev/null

echo "== proxy vsock-UDS mode (guest-initiated vsock lands here as a plain stream) =="
UPORT2=$(freep)
python3 "$TMP/upstream.py" "$UPORT2" & UPID2=$!
"$BIN" proxy --uds "$TMP/v.sock_3128" >"$TMP/proxy-uds.out" 2>"$TMP/proxy-uds.log" & PROXYPID2=$!
for i in $(seq 1 50); do
  [ -S "$TMP/v.sock_3128" ] && python3 -c "import socket,sys; s=socket.socket(); s.settimeout(0.2); sys.exit(0 if s.connect_ex(('127.0.0.1', $UPORT2))==0 else 1)" && break
  sleep 0.1
done
OUT=$(python3 - "$TMP/v.sock_3128" "$UPORT2" <<'PYEOF'
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5)
s.connect(sys.argv[1])
s.sendall(f"GET http://127.0.0.1:{sys.argv[2]}/ HTTP/1.1\r\nHost: 127.0.0.1:{sys.argv[2]}\r\nAuthorization: Bearer FAKE_TOKEN_FOR_TEST\r\nConnection: close\r\n\r\n".encode())
data = b""
while True:
    try: chunk = s.recv(4096)
    except socket.timeout: break
    if not chunk: break
    data += chunk
print(data.decode(errors="replace"))
PYEOF
)
check "vsock-UDS proxy swaps fake token for real" "echo \"\$OUT\" | grep -q REAL_SECRET_123"
kill "$PROXYPID2" "$UPID2" 2>/dev/null; wait "$PROXYPID2" 2>/dev/null; wait "$UPID2" 2>/dev/null

echo "== share: graceful errors (live vsock transfer is tested manually) =="
OUT=$(run share ls nosuchvm /root 2>&1); rc=$?
check "share ls on missing VM fails cleanly" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'no such VM'"
OUT=$(run share ls test1 /root 2>&1); rc=$?
check "share ls on stopped VM fails cleanly" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'not running'"
check "guest share agent built" "[ -x '$ROOT/guest/nanovm-share' ]"

echo "== TUI smoke (pty, press q) =="
printf 'q' > "$TMP/tui-in"
OUT=$(cd "$ROOT" && NANOVM_HOME="$NANOVM_HOME" NANOVM_CONFIG="$NANOVM_CONFIG" timeout 8 script -qec "$BIN tui" "$TMP/tui-typescript" < "$TMP/tui-in" 2>&1 || true)
check "tui renders dashboard and quits on q" "grep -aq NanoVM '$TMP/tui-typescript' 2>/dev/null || echo \"\$OUT\" | grep -aq NanoVM"

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" -eq 0 ]
