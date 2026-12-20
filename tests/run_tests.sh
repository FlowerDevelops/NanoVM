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
export NANOVM_SKIP_AGENT_FETCH=1   # suite must not download real agent binaries
mkdir -p "$NANOVM_HOME" "$NANOVM_CONFIG" "$TMP/work"

run() { "$BIN" "$@"; }

echo "== basics =="
OUT=$(run --version 2>&1); check "version mentions NanoVM" "echo \"\$OUT\" | grep -q NanoVM"
OUT=$(run --help 2>&1);    check "help lists commands" "echo \"\$OUT\" | grep -q 'snapshot create' && echo \"\$OUT\" | grep -q 'proxy'"
check "help lists wipe + uninstall" "echo \"\$OUT\" | grep -q 'wipe --all' && echo \"\$OUT\" | grep -q 'uninstall'"
OUT=$(run doctor 2>&1);    check "doctor runs" "echo \"\$OUT\" | grep -qi firecracker"
OUT=$(run completion bash 2>&1); check "bash completion" "echo \"\$OUT\" | grep -q _nanovm"
check "release signing key shipped, pinned, and cross-linked" "[ -f '$ROOT/keys/nanovm-release-signing.asc' ] && grep -q 'BEGIN PGP PUBLIC KEY BLOCK' '$ROOT/keys/nanovm-release-signing.asc' && grep -q '1B38399B7B799B71F01DE258635AD649FC389D5F' '$ROOT/RELEASING.md' && grep -q '1B38399B7B799B71F01DE258635AD649FC389D5F' '$ROOT/scripts/install-release.sh' && grep -q 'keys.openpgp.org' '$ROOT/README.md' && grep -q 'keys.openpgp.org' '$ROOT/RELEASING.md'"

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
OUT=$(run ps -a -q 2>&1); check "ps -q lists names only" "echo \"\$OUT\" | grep -qx test1 && ! echo \"\$OUT\" | grep -q '^NAME'"
OUT=$(run ps -a --format json 2>&1); check "ps --format json machine-readable" "echo \"\$OUT\" | grep -q '\"name\":\"test1\"' && echo \"\$OUT\" | grep -q '\"state\":\"stopped\"'"
OUT=$(run ps --format yaml 2>&1); rc=$?
check "ps --format bogus rejected" "[ $rc -ne 0 ]"
OUT=$(run inspect test1 2>&1); check "inspect shows image" "echo \"\$OUT\" | grep -q 'image=myimg'"
OUT=$(run run --dry-run myimg 2>&1)
check "run --dry-run prints Firecracker plan" "echo \"\$OUT\" | grep -q InstanceStart && echo \"\$OUT\" | grep -q /boot-source"
OUT=$(run start test1 --dry-run 2>&1); check "start --dry-run" "echo \"\$OUT\" | grep -q /machine-config"
OUT=$(run clone test1 test2 2>&1); check "clone" "echo \"\$OUT\" | grep -q Cloned"
OUT=$(run rm test2 2>&1); check "rm cloned VM" "echo \"\$OUT\" | grep -q Removed"
echo "== permanence: per-VM kernel copies, image independence, stale pidfiles =="
check "VM has its OWN kernel copy (not just the image's)" "[ -f '$NANOVM_HOME/vms/test1/vmlinux' ] && grep -q '^kernel=vmlinux' '$NANOVM_HOME/vms/test1/vm.conf'"
run preset init "$TMP/work/permimg" --name permimg >/dev/null 2>&1
head -c 1048576 /dev/zero > "$TMP/work/permimg/vmlinux"
head -c 1048576 /dev/zero > "$TMP/work/permimg/rootfs.ext4"
OUT=$(run import "$TMP/work/permimg" >/dev/null 2>&1)
OUT=$(run create --name permvm permimg 2>&1)
OUT=$(run preset rm permimg 2>&1)
check "deleting the source image leaves the VM intact+runnable files" "[ -f '$NANOVM_HOME/vms/permvm/vmlinux' ] && [ -f '$NANOVM_HOME/vms/permvm/rootfs.ext4' ] && [ -f '$NANOVM_HOME/vms/permvm/vm.conf' ]"
OUT=$(run inspect permvm 2>&1); check "permvm inspect works after image rm" "echo \"\$OUT\" | grep -q 'image=permimg'"
OUT=$(run create --name badnet --net bogus myimg 2>&1); rc=$?
check "create --net bogus rejected (post-opts validation)" "[ $rc -ne 0 ] && [ ! -d '$NANOVM_HOME/vms/badnet' ]"
OUT=$(run create --name badcpu --cpus 9999 myimg 2>&1); rc=$?
check "create --cpus 9999 rejected" "[ $rc -ne 0 ] && [ ! -d '$NANOVM_HOME/vms/badcpu' ]"
OUT=$(run create --name badagent --agent not-an-agent myimg 2>&1); rc=$?
check "create --agent bogus rejected" "[ $rc -ne 0 ] && [ ! -d '$NANOVM_HOME/vms/badagent' ]"
OUT=$(run create --name agentvm --agent claude-code,codex myimg 2>&1); rc=$?
check "create --agent records agents in vm.conf" "[ $rc -eq 0 ] && grep -q '^agent=claude-code,codex' '$NANOVM_HOME/vms/agentvm/vm.conf'"
run preset init "$TMP/work/ubuntu-fc" --name ubuntu-fc >/dev/null 2>&1
head -c 1048576 /dev/zero > "$TMP/work/ubuntu-fc/vmlinux"
head -c 1048576 /dev/zero > "$TMP/work/ubuntu-fc/rootfs.ext4"
OUT=$(run import "$TMP/work/ubuntu-fc" >/dev/null 2>&1)
OUT=$(run create --name claudecode claude 2>&1); rc=$?
check "agent name shorthand picks ubuntu-fc image + agent" "[ $rc -eq 0 ] && grep -q '^image=ubuntu-fc' '$NANOVM_HOME/vms/claudecode/vm.conf' && grep -q '^agent=claude-code' '$NANOVM_HOME/vms/claudecode/vm.conf' && echo \"\$OUT\" | grep -qi 'agent preset, not an image'"
OUT=$(run agent show agentvm 2>&1); rc=$?
check "agent show prints per-VM agents" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q 'claude-code,codex'"
OUT=$(run agent set agentvm bogus-agent 2>&1); rc=$?
check "agent set bogus preset rejected" "[ $rc -ne 0 ]"
OUT=$(run agent set nosuchvm claude-code 2>&1); rc=$?
check "agent set missing VM rejected" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'no such VM'"
OUT=$(run create --name defnetvm --agent codex myimg 2>&1); rc=$?
check "--agent without --net defaults to vsock" "[ $rc -eq 0 ] && grep -q '^net=vsock' '$NANOVM_HOME/vms/defnetvm/vm.conf'"
OUT=$(run create --name proxiedvm --agent gemini myimg 2>&1); rc=$?
check "create --agent auto-applies host proxy preset" "[ $rc -eq 0 ] && grep -q '^allow=generativelanguage.googleapis.com' '$NANOVM_CONFIG/proxy.conf' && grep -q 'sub=nv-fake-google-key=' '$NANOVM_CONFIG/secrets.conf'"
if "$BIN" doctor 2>/dev/null | grep -q 'compiled in,'; then
  check "auto proxy setup enables mitm=on" "grep -q '^mitm=on' '$NANOVM_CONFIG/proxy.conf'"
else
  ok "auto proxy setup mitm check skipped (no OpenSSL build)"
fi
OUT=$(run create --name fakevm myimg >/dev/null 2>&1)
python3 -c 'import os,sys; os.execv(sys.argv[2], ["firecracker", sys.argv[1], "30"])' "$NANOVM_HOME/vms/fakevm/fc.sock" "$(command -v sleep)" & FAKEPID=$!
printf '%s\n' "$FAKEPID" > "$NANOVM_HOME/vms/fakevm/fc.pid"
: > "$NANOVM_HOME/vms/fakevm/fc.sock"
OUT=$(run start fakevm 2>&1); rc=$?
check "start on running VM is idempotent no-op" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -qi 'already running'"
check "idempotent start did not kill the process" "kill -0 $FAKEPID 2>/dev/null"
kill "$FAKEPID" 2>/dev/null; wait "$FAKEPID" 2>/dev/null
OUT=$(run rm fakevm >/dev/null 2>&1)
OUT=$(run create --name sshvm myimg >/dev/null 2>&1)
OUT=$(run ssh sshvm -- echo hi 2>&1); rc=$?
check "ssh -- cmd parses and reaches guest_ip check" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'guest_ip'"
OUT=$(run ssh nosuchvm -- echo hi 2>&1); rc=$?
check "ssh -- cmd on missing VM fails cleanly" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'no such VM'"
OUT=$(run exec nosuchvm -- echo hi 2>&1); rc=$?
check "exec missing VM fails cleanly" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'no such VM'"
OUT=$(run create --name execvm myimg >/dev/null 2>&1)
OUT=$(run exec execvm -- echo hi 2>&1); rc=$?
check "exec on stopped VM fails cleanly" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'not running'"
OUT=$(run run myimg apt-get-update 2>&1); rc=$?
check "run with trailing guest command rejected loudly (use exec)" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'unexpected argument'"
OUT=$(run cp test1 whatever 2>&1); rc=$?
check "cp no longer aliases whole-VM clone" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -q 'share push|pull'"
# Stale pidfile (simulated host reboot): recycled pid must be treated
# as stopped and must NEVER be signalled by stop.
OUT=$(run create --name stalevm myimg >/dev/null 2>&1)
sleep 30 & SLEEPPID=$!
printf '%s\n' "$SLEEPPID" > "$NANOVM_HOME/vms/stalevm/fc.pid"
: > "$NANOVM_HOME/vms/stalevm/fc.sock"
OUT=$(run ps -a 2>&1); check "stale/recycled pidfile shows stopped, not running" "echo \"\$OUT\" | grep -q 'stalevm.*stopped'"
OUT=$(run stop stalevm 2>&1)
check "stop does not kill the recycled-pid process" "kill -0 $SLEEPPID 2>/dev/null"
kill "$SLEEPPID" 2>/dev/null; wait "$SLEEPPID" 2>/dev/null
OUT=$(run rm stalevm 2>&1); check "stalevm removable" "echo \"\$OUT\" | grep -q Removed"

echo "== wipe: secure erase one VM / rm --wipe / snapshot fork + traversal =="
OUT=$(run create --name wipevm myimg >/dev/null 2>&1)
echo "SECRET_MARKER" > "$NANOVM_HOME/vms/wipevm/serial.log"
OUT=$(run rm --wipe wipevm 2>&1); rc=$?
check "rm --wipe erases the VM dir" "[ $rc -eq 0 ] && [ ! -e '$NANOVM_HOME/vms/wipevm' ]"
OUT=$(run create --name wipe2 myimg >/dev/null 2>&1)
OUT=$(run wipe wipe2 2>&1); rc=$?
check "wipe <vm> erases the VM dir" "[ $rc -eq 0 ] && [ ! -e '$NANOVM_HOME/vms/wipe2' ]"
mkdir -p "$NANOVM_HOME/vms/test1/snapshots/fakesnap"
cp "$NANOVM_HOME/vms/test1/rootfs.ext4" "$NANOVM_HOME/vms/test1/snapshots/fakesnap/rootfs.ext4"
cp "$NANOVM_HOME/vms/test1/vm.conf" "$NANOVM_HOME/vms/test1/snapshots/fakesnap/vm.conf"
: > "$NANOVM_HOME/vms/test1/snapshots/fakesnap/snapshot"; : > "$NANOVM_HOME/vms/test1/snapshots/fakesnap/mem"
OUT=$(run snapshot fork test1 fakesnap forked1 2>&1); rc=$?
check "snapshot fork creates stopped VM from snapshot disk" "[ $rc -eq 0 ] && [ -f '$NANOVM_HOME/vms/forked1/rootfs.ext4' ] && [ -f '$NANOVM_HOME/vms/forked1/vmlinux' ]"
OUT=$(run snapshot rm test1 ../.. 2>&1); rc=$?
check "snapshot rm ../.. traversal refused, VM intact" "[ $rc -ne 0 ] && [ -d '$NANOVM_HOME/vms/test1' ]"
OUT=$(run snapshot rm test1 fakesnap 2>&1); rc=$?
check "snapshot rm erases the snapshot" "[ $rc -eq 0 ] && [ ! -e '$NANOVM_HOME/vms/test1/snapshots/fakesnap' ]"

OUT=$(run snapshot ls test1 2>&1); check "snapshot ls (none)" "echo \"\$OUT\" | grep -qi 'No snapshots'"
printf 'l1\nl2\nl3\n' > "$NANOVM_HOME/vms/test1/serial.log"
OUT=$(run logs --tail 2 test1 2>&1); check "logs --tail 2 shows only last 2 lines" "echo \"\$OUT\" | grep -qx l3 && echo \"\$OUT\" | grep -qx l2 && ! echo \"\$OUT\" | grep -qx l1"
OUT=$(run preset export myimg "$TMP/work/exported" 2>&1); check "preset export (share)" "[ -f '$TMP/work/exported/preset.conf' ]"
OUT=$(run import "$TMP/work/exported" --name myimg-copy 2>&1); check "re-import exported as other name" "echo \"\$OUT\" | grep -q myimg-copy"

echo "== pull: API later, local-only now =="
OUT=$(run pull some-remote-preset 2>&1); rc=$?
check "pull explains API-not-wired-yet" "echo \"\$OUT\" | grep -qi 'not wired yet' && [ $rc -ne 0 ]"

echo "== proxy presets: one-command agent allowlists + secret placeholders =="
OUT=$(run proxy preset ls 2>&1)
check "proxy preset ls lists agents + dev" "echo \"\$OUT\" | grep -q claude-code && echo \"\$OUT\" | grep -q opencode && echo \"\$OUT\" | grep -q '^dev' && echo \"\$OUT\" | grep -q 'downloads.claude.ai' && echo \"\$OUT\" | grep -q 'opencode.ai'"
OUT=$(run proxy preset apply claude-code 2>&1); rc=$?
check "preset apply claude-code creates proxy.conf + secrets.conf" "[ $rc -eq 0 ] && grep -q '^allow=api.anthropic.com' '$NANOVM_CONFIG/proxy.conf' && grep -q 'sub=nv-fake-anthropic-key=' '$NANOVM_CONFIG/secrets.conf'"
SECMODE=$(stat -c %a "$NANOVM_CONFIG/secrets.conf" 2>/dev/null)
check "preset-created secrets.conf is mode 600" "[ \"$SECMODE\" = 600 ]"
OUT=$(run proxy preset apply codex 2>&1); rc=$?
NDUP=$(grep -c '^allow=api.anthropic.com' "$NANOVM_CONFIG/proxy.conf")
check "second preset merges without duplicating rules" "[ $rc -eq 0 ] && [ \"$NDUP\" = 1 ] && grep -q 'sub=nv-fake-openai-key=' '$NANOVM_CONFIG/secrets.conf'"
OUT=$(run proxy preset apply not-a-preset 2>&1); rc=$?
check "unknown preset rejected with list" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -q 'unknown preset'"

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
        # Record what the upstream REALLY received (the proxy must swap
        # fake->real here), while the echoed body lets us verify the
        # proxy filters the real token back out of the response.
        try:
            with open(sys.argv[2], "w") as fh:
                fh.write(self.headers.get("Authorization") or "")
        except Exception:
            pass
        body = ("auth=" + (self.headers.get("Authorization") or "")).encode()
        self.send_response(200); self.send_header("Content-Type","text/plain")
        self.send_header("Content-Length", str(len(body))); self.end_headers()
        self.wfile.write(body)
    def log_message(self, *a): pass
http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
PY
python3 "$TMP/upstream.py" "$UPORT" "$TMP/upstream_auth.txt" & UPID=$!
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
check "proxy swaps fake token for real (upstream received real)" "grep -q REAL_SECRET_123 '$TMP/upstream_auth.txt'"
check "upstream never saw the fake token" "! grep -q FAKE_TOKEN_FOR_TEST '$TMP/upstream_auth.txt'"
check "echoed response does not leak the real token back (reverse-filtered to fake)" "echo \"\$OUT\" | grep -q FAKE_TOKEN_FOR_TEST && ! echo \"\$OUT\" | grep -q REAL_SECRET_123"
check "real token never written to proxy log" "! grep -q REAL_SECRET_123 '$TMP/proxy.log'"
OUT=$(curl -s --max-time 5 --noproxy "" -w '\n%{http_code}' -x "http://127.0.0.1:$PPORT" "http://blocked.example/" 2>/dev/null)
check "proxy denies blocked domain (403)" "echo \"\$OUT\" | grep -q 403"
OUT=$(run proxy test 127.0.0.1 2>&1); rc=$?
check "proxy test: allowed host verdict" "echo \"\$OUT\" | grep -q '^allow' && [ $rc -eq 0 ]"
OUT=$(run proxy test blocked.example 2>&1); rc=$?
check "proxy test: denied host verdict" "echo \"\$OUT\" | grep -q '^deny' && [ $rc -ne 0 ]"
OUT=$(run proxy status 2>&1)
check "proxy status shows policy without leaking secrets" "echo \"\$OUT\" | grep -q 'token substitution' && ! echo \"\$OUT\" | grep -q REAL_SECRET_123"
OUT=$(python3 - "$PPORT" "$UPORT" <<'PYEOF'
import socket, sys
def conn(port):
    s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
    s.sendall(f"CONNECT 127.0.0.1:{port} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n\r\n".encode())
    data = s.recv(4096).decode(errors="replace")
    s.close()
    parts = data.split(" ")
    return parts[1] if len(parts) > 1 else "?"
print(conn(sys.argv[2]))
print(conn(443))
PYEOF
)
C1=$(printf '%s\n' "$OUT" | sed -n 1p); C2=$(printf '%s\n' "$OUT" | sed -n 2p)
check "CONNECT to non-443 port denied by connect_ports policy (403)" "[ \"$C1\" = 403 ]"
check "CONNECT to port 443 passes policy (not 403; upstream may 502)" "[ \"$C2\" != 403 ] && [ -n \"$C2\" ]"
kill "$PROXYPID" "$UPID" 2>/dev/null; wait "$PROXYPID" 2>/dev/null; wait "$UPID" 2>/dev/null

echo "== proxy vsock-UDS mode (guest-initiated vsock lands here as a plain stream) =="
UPORT2=$(freep)
python3 "$TMP/upstream.py" "$UPORT2" "$TMP/upstream_auth2.txt" & UPID2=$!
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
check "vsock-UDS proxy swaps fake token for real (upstream received it)" "grep -q REAL_SECRET_123 '$TMP/upstream_auth2.txt'"
check "vsock-UDS response does not echo the real token back" "! echo \"\$OUT\" | grep -q REAL_SECRET_123"
kill "$PROXYPID2" "$UPID2" 2>/dev/null; wait "$PROXYPID2" 2>/dev/null; wait "$UPID2" 2>/dev/null

echo "== proxy MITM: token swap inside HTTPS (needs OpenSSL build + openssl cli) =="
if command -v openssl >/dev/null 2>&1 && "$BIN" doctor 2>/dev/null | grep -q 'compiled in,'; then
cat > "$TMP/mitm_test.py" <<'PYEOF'
import os, socket, subprocess, sys, time, ssl
BIN, T = sys.argv[1], sys.argv[2]
os.makedirs(T, exist_ok=True)
def freeport():
    s=socket.socket(); s.bind(("127.0.0.1",0)); p=s.getsockname()[1]; s.close(); return p
PPORT, UPORT = freeport(), freeport()
conf = os.path.join(T, "conf"); os.makedirs(conf, exist_ok=True)
open(os.path.join(T,"san.ext"),"w").write("subjectAltName=IP:127.0.0.1\n")
dn = subprocess.DEVNULL
subprocess.check_call(["openssl","req","-x509","-newkey","rsa:2048","-keyout",f"{T}/ca.key","-out",f"{T}/ca.crt","-days","2","-nodes","-subj","/CN=TestCA"], stdout=dn, stderr=dn)
subprocess.check_call(["openssl","req","-newkey","rsa:2048","-keyout",f"{T}/srv.key","-out",f"{T}/srv.csr","-nodes","-subj","/CN=127.0.0.1"], stdout=dn, stderr=dn)
subprocess.check_call(["openssl","x509","-req","-in",f"{T}/srv.csr","-CA",f"{T}/ca.crt","-CAkey",f"{T}/ca.key","-CAcreateserial","-out",f"{T}/srv.crt","-days","2","-extfile",f"{T}/san.ext"], stdout=dn, stderr=dn)
open(os.path.join(conf,"proxy.conf"),"w").write(f"listen=127.0.0.1:{PPORT}\ndefault=deny\nallow=127.0.0.1\nmitm=on\nconnect_ports=443,{UPORT}\n")
open(os.path.join(conf,"secrets.conf"),"w").write("sub=FAKE_TOKEN_FOR_TEST=>REAL_SECRET_123\n")
os.chmod(os.path.join(conf,"secrets.conf"),0o600)
srv = '''
import ssl, socket, sys
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(sys.argv[2], sys.argv[3])
ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
ls.bind(("127.0.0.1", int(sys.argv[1]))); ls.listen(1)
conn, _ = ls.accept()
s = ctx.wrap_socket(conn, server_side=True)
data = b""
while b"\\r\\n\\r\\n" not in data:
    chunk = s.recv(4096)
    if not chunk: break
    data += chunk
auth = ""
for line in data.decode(errors="replace").split("\\r\\n"):
    if line.lower().startswith("authorization:"):
        auth = line.split(":",1)[1].strip()
open(sys.argv[4],"w").write(auth)
body = ("auth=" + auth).encode()
s.sendall(b"HTTP/1.1 200 OK\\r\\nContent-Type: text/plain\\r\\nContent-Length: " + str(len(body)).encode() + b"\\r\\n\\r\\n" + body)
s.close(); ls.close()
'''
open(os.path.join(T,"upstream.py"),"w").write(srv)
up = subprocess.Popen([sys.executable, os.path.join(T,"upstream.py"), str(UPORT), f"{T}/srv.crt", f"{T}/srv.key", f"{T}/auth.txt"])
env = dict(os.environ, NANOVM_HOME=f"{T}/home", NANOVM_CONFIG=conf, SSL_CERT_FILE=f"{T}/ca.crt")
proxy = subprocess.Popen([BIN,"proxy","--foreground","--listen",f"127.0.0.1:{PPORT}"], env=env, stdout=open(f"{T}/proxy.log","wb"), stderr=subprocess.STDOUT)
ok = False
try:
    for _ in range(50):
        try:
            s=socket.create_connection(("127.0.0.1",PPORT),timeout=.3); s.close(); break
        except OSError: time.sleep(.1)
    ca = os.path.join(conf,"mitm-ca.crt")
    s = socket.create_connection(("127.0.0.1",PPORT),timeout=5)
    s.sendall(f"CONNECT 127.0.0.1:{UPORT} HTTP/1.1\r\nHost: 127.0.0.1:{UPORT}\r\n\r\n".encode())
    resp = b""
    while b"\r\n\r\n" not in resp: resp += s.recv(4096)
    ctx = ssl.create_default_context(cafile=ca)
    ss = ctx.wrap_socket(s, server_hostname="127.0.0.1")
    ss.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer FAKE_TOKEN_FOR_TEST\r\nConnection: close\r\n\r\n")
    data = b""; ss.settimeout(8)
    try:
        while True:
            c = ss.recv(4096)
            if not c: break
            data += c
    except Exception:
        pass
    up.wait(timeout=10)
    seen = open(f"{T}/auth.txt").read()
    ok = (seen == "Bearer REAL_SECRET_123" and "REAL_SECRET_123" not in data.decode(errors="replace"))
finally:
    proxy.terminate()
    try: proxy.wait(timeout=3)
    except Exception: proxy.kill()
print("MITM_SWAP_OK:", ok)
sys.exit(0 if ok else 1)
PYEOF
OUT=$(python3 "$TMP/mitm_test.py" "$BIN" "$TMP/mitmtest" 2>&1); rc=$?
check "MITM swaps fake->real inside HTTPS, echo filtered back" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q 'MITM_SWAP_OK: True'"
else
  ok "MITM test skipped (needs OpenSSL build + openssl CLI)"
fi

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

echo "== installer: all-distro script (dry-run/help only; real install tested manually) =="
OUT=$(sh "$ROOT/scripts/install.sh" --help 2>&1); rc=$?
check "install.sh --help documents options" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q -- '--with-image' && echo \"\$OUT\" | grep -q -- '--system'"
OUT=$(sh "$ROOT/scripts/install.sh" --dry-run --prefix "$TMP/drypfx" 2>&1); rc=$?
check "install.sh --dry-run prints plan, installs nothing" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q 'package-manager=' && echo \"\$OUT\" | grep -q \"make install PREFIX=$TMP/drypfx\" && [ ! -e '$TMP/drypfx/bin/nanovm' ]"
OUT=$(sh "$ROOT/scripts/install.sh" --dry-run --system 2>&1)
check "install.sh --system dry-run targets /usr/local" "echo \"\$OUT\" | grep -q 'PREFIX=/usr/local'"
OUT=$(sh "$ROOT/scripts/install-firecracker.sh" --help 2>&1); rc=$?
check "install-firecracker.sh --help" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q 'prefix'"
OUT=$(sh "$ROOT/scripts/fetch-agent-cli.sh" 2>&1); rc=$?
check "fetch-agent-cli.sh usage errors cleanly" "[ $rc -ne 0 ] && echo \"\$OUT\" | grep -qi 'usage'"
BEFORE_VER=$(cat "$ROOT/VERSION")
OUT=$(sh "$ROOT/scripts/publish-release.sh" 9.9.9 --dry-run 2>&1); rc=$?
AFTER_VER=$(cat "$ROOT/VERSION")
check "publish-release.sh dry-run plans everything, changes nothing" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q 'scripts/release.sh' && echo \"\$OUT\" | grep -q 'gh release upload' && [ \"$AFTER_VER\" = \"$BEFORE_VER\" ]"

echo "== uninstall + erase-all (binaries vs data are separate) =="
OUT=$(run wipe --all </dev/null 2>&1); rc=$?
check "wipe --all without --yes refuses (non-interactive)" "[ $rc -ne 0 ] && [ -f '$NANOVM_HOME/vms/test1/vm.conf' ]"
OUT=$(make -C "$ROOT" -n uninstall PREFIX="$TMP/pfx" DESTDIR="$TMP/stage" 2>&1)
check "make uninstall target exists and is DESTDIR/PREFIX aware" "echo \"\$OUT\" | grep -q \"$TMP/stage$TMP/pfx/bin/nanovm\""
make -C "$ROOT" install PREFIX="$TMP/pfx" >/dev/null 2>&1
check "make install puts binaries in prefix" "[ -x '$TMP/pfx/bin/nanovm' ] && [ -x '$TMP/pfx/bin/nanovm-bridge' ]"
make -C "$ROOT" uninstall PREFIX="$TMP/pfx" >/dev/null 2>&1
check "make uninstall removes binaries but KEEPS data" "[ ! -e '$TMP/pfx/bin/nanovm' ] && [ -f '$NANOVM_HOME/vms/test1/vm.conf' ]"
OUT=$(sh "$ROOT/scripts/uninstall.sh" --prefix "$TMP/pfx" --dry-run 2>&1); rc=$?
check "scripts/uninstall.sh --dry-run describes removal, removes nothing" "[ $rc -eq 0 ] && echo \"\$OUT\" | grep -q 'dry-run' && [ -f '$NANOVM_HOME/vms/test1/vm.conf' ]"
mkdir -p "$TMP/bin"
cp "$BIN" "$TMP/bin/nanovm"; : > "$TMP/bin/nanovm-bridge"; : > "$TMP/bin/nanovm-share"; chmod +x "$TMP/bin/nanovm-bridge" "$TMP/bin/nanovm-share"
OUT=$("$TMP/bin/nanovm" uninstall --yes </dev/null 2>&1); rc=$?
check "installed-layout nanovm uninstall removes itself+agents, keeps data" "[ $rc -eq 0 ] && [ ! -e '$TMP/bin/nanovm' ] && [ ! -e '$TMP/bin/nanovm-bridge' ] && [ -f '$NANOVM_HOME/vms/test1/vm.conf' ]"
OUT=$(run wipe --all --yes </dev/null 2>&1); rc=$?
check "wipe --all --yes erases VMs, images and config/secrets" "[ $rc -eq 0 ] && [ ! -e '$NANOVM_HOME/vms/test1' ] && [ ! -e '$NANOVM_HOME/images/myimg' ] && [ ! -e '$NANOVM_CONFIG/secrets.conf' ]"

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" -eq 0 ]
