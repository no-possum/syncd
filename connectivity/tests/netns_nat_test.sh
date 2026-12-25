#!/bin/sh
# SPDX-License-Identifier: MIT
# netns_nat_test.sh — end-to-end test of Syncd's PPP-NAT network manager with
# the REAL nft and iptables, but no Jornada: the "device" is a network
# namespace. Needs root. Not part of ctest; run it by hand:
#
#     sudo sh connectivity/tests/netns_nat_test.sh /path/to/build/syncd-netctl
#
# It builds three private namespaces and never touches the host's own
# firewall, routes or sysctls:
#
#   synt-dev  (the "Jornada")   192.168.131.129  --veth--+
#   synt-rtr  (the "Pi")        192.168.131.1            |  <- syncd-netctl runs here
#                               10.99.0.2  --veth--+
#   synt-wan  (the "internet")  10.99.0.1          |   DNS + HTTP test servers
#
# synt-rtr is given a host firewall first. By default a Docker-style one:
# iptables FORWARD policy DROP, a DOCKER-USER chain, and Docker-like rules.
# Set HOSTFW=drop (DROP policy, no Docker) or HOSTFW=open (no iptables rules)
# to test a host WITHOUT Docker:
#     sudo HOSTFW=drop sh connectivity/tests/netns_nat_test.sh build/syncd-netctl
# synt-wan has NO route back to 192.168.131.0/24, so anything that works from
# synt-dev proves masquerade.
#
# Requires: ip (iproute2), nft, iptables (iptables-nft), python3, ping.
# Add "slow" as a 2nd argument to also test repair after an external ruleset
# flush (waits ~40 s for the periodic check).

set -u
NETCTL="${1:-./syncd-netctl}"
SLOW="${2:-}"
HOSTFW="${HOSTFW:-docker}"
DEV=synt-dev RTR=synt-rtr WAN=synt-wan
TABLE=syncd_nstest
WORK="$(mktemp -d /tmp/syncd_netns_test.XXXXXX)"
STATE="$WORK/state"
FAILS=0
NETCTL_PID=""

say()  { printf '%s\n' "$*"; }
pass() { say "  PASS  $*"; }
fail() { say "  FAIL  $*"; FAILS=$((FAILS + 1)); }
check() { # check "description" command...
	desc="$1"; shift
	if "$@" >/dev/null 2>&1; then pass "$desc"; else fail "$desc"; fi
}
check_not() {
	desc="$1"; shift
	if "$@" >/dev/null 2>&1; then fail "$desc"; else pass "$desc"; fi
}
rtr() { ip netns exec "$RTR" "$@"; }
dev() { ip netns exec "$DEV" "$@"; }
wan() { ip netns exec "$WAN" "$@"; }

cleanup() {
	[ -n "$NETCTL_PID" ] && kill "$NETCTL_PID" 2>/dev/null
	[ -f "$WORK/servers.pid" ] && kill "$(cat "$WORK/servers.pid")" 2>/dev/null
	sleep 0.3
	for ns in "$DEV" "$RTR" "$WAN"; do ip netns del "$ns" 2>/dev/null; done
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

[ "$(id -u)" = 0 ] || { say "must be run as root"; exit 2; }
[ -x "$NETCTL" ] || { say "syncd-netctl not found at $NETCTL (pass its path as the first argument)"; exit 2; }
for tool in ip nft iptables python3 ping; do
	command -v "$tool" >/dev/null 2>&1 || { say "missing required tool: $tool"; exit 2; }
done
for ns in "$DEV" "$RTR" "$WAN"; do ip netns del "$ns" 2>/dev/null; done

# ---------- topology ----------
ip netns add "$DEV" && ip netns add "$RTR" && ip netns add "$WAN" || { say "cannot create network namespaces"; exit 2; }
ip link add synt-j0 netns "$RTR" type veth peer name synt-j1 netns "$DEV"
ip link add synt-u0 netns "$RTR" type veth peer name synt-u1 netns "$WAN"
for ns in "$DEV" "$RTR" "$WAN"; do ip netns exec "$ns" ip link set lo up; done
# Point-to-point style addressing on the device link, like pppd does.
rtr ip addr add 192.168.131.1 peer 192.168.131.129 dev synt-j0
dev ip addr add 192.168.131.129 peer 192.168.131.1 dev synt-j1
rtr ip link set synt-j0 up; dev ip link set synt-j1 up
dev ip route add default via 192.168.131.1
rtr ip addr add 10.99.0.2/24 dev synt-u0; wan ip addr add 10.99.0.1/24 dev synt-u1
rtr ip link set synt-u0 up; wan ip link set synt-u1 up
rtr ip route add default via 10.99.0.1
rtr sh -c 'echo 0 > /proc/sys/net/ipv4/ip_forward'

# ---------- the host firewall in the router namespace ----------
# HOSTFW selects what kind of host is imitated:
#   docker (default)  iptables FORWARD policy DROP + Docker's chains  -> rules go in DOCKER-USER
#   drop              iptables FORWARD policy DROP, no Docker at all  -> rules go in FORWARD
#   open              no iptables rules at all                        -> Syncd's own nft table only
case "$HOSTFW" in
docker)
	rtr iptables -w -N DOCKER-USER
	rtr iptables -w -N DOCKER-FORWARD
	rtr iptables -w -A FORWARD -j DOCKER-USER
	rtr iptables -w -A FORWARD -j DOCKER-FORWARD
	rtr iptables -w -A DOCKER-FORWARD -i docker0 -j ACCEPT
	rtr iptables -w -A DOCKER-USER -s 172.31.0.0/16 -m comment --comment "admin rule" -j RETURN
	rtr iptables -w -P FORWARD DROP
	rtr iptables -w -t nat -N DOCKER
	rtr iptables -w -t nat -A PREROUTING -m addrtype --dst-type LOCAL -j DOCKER
	rtr iptables -w -t nat -A POSTROUTING -s 172.17.0.0/16 ! -o docker0 -j MASQUERADE
	CHAIN=DOCKER-USER; NRULES=2; NSTALE=3 ;;
drop)
	rtr iptables -w -A FORWARD -s 172.31.0.0/16 -m comment --comment "admin rule" -j ACCEPT
	rtr iptables -w -P FORWARD DROP
	CHAIN=FORWARD; NRULES=2; NSTALE=3 ;;
open)
	CHAIN=FORWARD; NRULES=0; NSTALE=1 ;;
*)
	say "HOSTFW must be docker, drop or open"; exit 2 ;;
esac
[ "$NRULES" = 0 ] && WANT_BRIDGE=none || WANT_BRIDGE=$CHAIN
tagged() { rtr iptables -w -S "$CHAIN" 2>/dev/null | grep -c "$TABLE:" ; }
# ...and an unrelated native nft table that must survive untouched.
rtr nft -f - <<'NFT'
table inet synt_unrelated {
	chain input {
		type filter hook input priority 0; policy accept;
		counter comment "not syncd's"
	}
}
NFT

# What the host firewall looks like without Syncd (counters stripped).
snapshot() { rtr iptables-save | grep -v '^#' | sed 's/\[[0-9]*:[0-9]*\]//' | grep -v "$TABLE:"; rtr nft list table inet synt_unrelated | grep -v counter; }
snapshot > "$WORK/before"

# ---------- test servers in the "internet" namespace ----------
cat > "$WORK/servers.py" <<'PY'
import socket, socketserver, struct, sys, threading, http.server

def answer(q):
    # Echo the question and add one A record 203.0.113.80 (name compressed).
    hdr = q[:2] + b"\x81\x80" + q[4:6] + b"\x00\x01\x00\x00\x00\x00"
    off = 12
    while q[off] != 0: off += q[off] + 1
    question = q[12:off + 5]
    rr = b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x3c\x00\x04" + bytes([203, 0, 113, 80])
    return hdr + question + rr

class Udp(socketserver.BaseRequestHandler):
    def handle(self):
        data, sock = self.request
        sock.sendto(answer(data), self.client_address)

class Tcp(socketserver.BaseRequestHandler):
    def handle(self):
        while True:
            h = self.request.recv(2)
            if len(h) < 2: return
            n = struct.unpack("!H", h)[0]
            r = answer(self.request.recv(n))
            self.request.sendall(struct.pack("!H", len(r)) + r)

class Http(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = ("client=" + self.client_address[0]).encode()
        self.send_response(200); self.send_header("Content-Length", str(len(body))); self.end_headers()
        self.wfile.write(body)
    def log_message(self, *a): pass

socketserver.ThreadingUDPServer.allow_reuse_address = True
socketserver.ThreadingTCPServer.allow_reuse_address = True
servers = [socketserver.ThreadingUDPServer(("10.99.0.1", 53), Udp),
           socketserver.ThreadingTCPServer(("10.99.0.1", 53), Tcp),
           http.server.ThreadingHTTPServer(("10.99.0.1", 80), Http)]
for s in servers[:-1]: threading.Thread(target=s.serve_forever, daemon=True).start()
print("up", flush=True)
servers[-1].serve_forever()
PY
cat > "$WORK/client.py" <<'PY'
import socket, struct, sys, urllib.request
mode, host = sys.argv[1], sys.argv[2]
port = int(sys.argv[3]) if len(sys.argv) > 3 else 53
q = b"\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00" + b"\x09theoldnet\x03com\x00" + b"\x00\x01\x00\x01"
def ok(r): return r[:2] == b"\x12\x34" and r[3] & 0x0f == 0 and r[-4:] == bytes([203, 0, 113, 80])
if mode == "udp":
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(3)
    s.sendto(q, (host, port)); r, src = s.recvfrom(2048)
    sys.exit(0 if ok(r) and src == (host, port) else 1) # the answer must appear to come from host:53
if mode == "tcp":
    s = socket.create_connection((host, 53), timeout=3)
    for _ in range(2):                                   # two queries on one connection
        s.sendall(struct.pack("!H", len(q)) + q)
        n = struct.unpack("!H", s.recv(2))[0]; r = s.recv(n)
        if not ok(r): sys.exit(1)
    sys.exit(0)
if mode == "http":
    print(urllib.request.urlopen("http://%s/" % host, timeout=3).read().decode())
PY
wan python3 "$WORK/servers.py" > "$WORK/servers.out" 2>&1 &
echo $! > "$WORK/servers.pid"
for i in 1 2 3 4 5 6 7 8 9 10; do grep -q up "$WORK/servers.out" 2>/dev/null && break; sleep 0.3; done
grep -q up "$WORK/servers.out" || { say "test servers did not start:"; cat "$WORK/servers.out"; exit 2; }

start_netctl() { # extra args...
	# Not via the rtr() helper: $! must be syncd-netctl itself (ip execs it), not a subshell.
	ip netns exec "$RTR" "$NETCTL" run --iface synt-j0 --local 192.168.131.1 --peer 192.168.131.129 --id jornada \
		--share --state-file "$STATE" --set network.firewall.table=$TABLE \
		--set network.forwarding.dns_upstreams=10.99.0.1 "$@" > "$WORK/netctl.out" 2>&1 &
	NETCTL_PID=$!
	for i in $(seq 1 30); do grep -q '^ready' "$WORK/netctl.out" 2>/dev/null && return 0; sleep 0.2; done
	say "syncd-netctl did not become ready:"; cat "$WORK/netctl.out"; return 1
}
stop_netctl() { kill -TERM "$NETCTL_PID" 2>/dev/null; wait "$NETCTL_PID" 2>/dev/null; NETCTL_PID=""; }

say "== 1. baseline (host firewall style: $HOSTFW), no Syncd rules =="
check     "device reaches the router's link address"        dev ping -c1 -W2 192.168.131.1
check_not "device cannot reach the internet side"            dev ping -c1 -W1 10.99.0.1
check_not "device gets no DNS answer from 192.168.131.1:53"  dev python3 "$WORK/client.py" udp 192.168.131.1

say "== 2. network sharing on (forwarding + masquerade + DNS) =="
start_netctl || exit 1
say "       $(grep '^synt-j0:' "$WORK/netctl.out" | head -1)"
check "status reports bridge=$WANT_BRIDGE"                   grep -q "bridge=$WANT_BRIDGE\$" "$WORK/netctl.out"
check "status is not degraded"                               sh -c "! grep -q DEGRADED '$WORK/netctl.out'"
check "ip_forward was enabled in the router namespace"       rtr grep -q 1 /proc/sys/net/ipv4/ip_forward
check "owned table ip $TABLE exists"                         rtr nft list table ip $TABLE
check "$NRULES tagged rule(s) in $CHAIN"                      sh -c "[ $(tagged) = $NRULES ]"
check "device pings the internet side (forward + return path)" dev ping -c2 -W2 10.99.0.1
HTTP_OUT="$(dev python3 "$WORK/client.py" http 10.99.0.1 2>/dev/null)"
[ "$HTTP_OUT" = "client=10.99.0.2" ] && pass "HTTP works and the server sees the router's address (masquerade): $HTTP_OUT" \
	|| fail "HTTP through NAT (got: '$HTTP_OUT', wanted client=10.99.0.2)"
check "DNS over UDP via 192.168.131.1:53 (redirect + forwarder)" dev python3 "$WORK/client.py" udp 192.168.131.1
check "DNS over TCP via 192.168.131.1:53 (two queries, one connection)" dev python3 "$WORK/client.py" tcp 192.168.131.1
FWD_PORT="$(sed -n 's/.*dns=on(:\([0-9]*\) .*/\1/p' "$WORK/netctl.out" | head -1)"
check     "the forwarder's port is reported"                 test -n "$FWD_PORT"
check_not "the DNS forwarder ignores non-device sources (asked directly from the router)" rtr python3 "$WORK/client.py" udp 192.168.131.1 "${FWD_PORT:-5353}"
check_not "the internet side cannot use the router as a resolver" wan python3 "$WORK/client.py" udp 10.99.0.2
snapshot > "$WORK/during"
check "host firewall (Docker chains, policies, unrelated nft table) unchanged while active" cmp -s "$WORK/before" "$WORK/during"
[ "$HOSTFW" = open ] || check "FORWARD policy is still DROP"   sh -c "ip netns exec $RTR iptables -w -S FORWARD | grep -q -- '-P FORWARD DROP'"

if [ "$SLOW" = slow ]; then
	say "== 2b. external flush of the owned table and a bridge rule (waits for the periodic check) =="
	rtr nft delete table ip $TABLE
	# also delete one bridge rule by hand (rule number = listing line - 1: line 1 is -N/-P)
	LN="$(rtr iptables -w -S "$CHAIN" | grep -n "$TABLE:jornada" | head -1 | cut -d: -f1)"
	[ -n "$LN" ] && rtr iptables -w -D "$CHAIN" "$((LN - 1))"
	check_not "sharing is broken right after the flush"      dev ping -c1 -W1 10.99.0.1
	sleep 40
	check "owned table was re-installed"                     rtr nft list table ip $TABLE
	check "bridge rules are back, without duplicates"        sh -c "[ $(tagged) = $NRULES ]"
	check "device reaches the internet side again"           dev ping -c1 -W2 10.99.0.1
fi

say "== 3. clean teardown (SIGTERM) =="
stop_netctl
say "       $(grep '^dns:' "$WORK/netctl.out")"
check_not "owned table is gone"                              rtr nft list table ip $TABLE
check "no tagged rules left in $CHAIN"                       sh -c "[ $(tagged) = 0 ]"
check "ip_forward restored to 0 (Syncd had enabled it)"      rtr grep -q 0 /proc/sys/net/ipv4/ip_forward
check_not "state file removed"                               test -e "$STATE"
check_not "device can no longer reach the internet side"     dev ping -c1 -W1 10.99.0.1
snapshot > "$WORK/after"
check "host firewall identical to before"                    cmp -s "$WORK/before" "$WORK/after"
check "nothing listens on the forwarder port any more"       sh -c "! ip netns exec $RTR python3 -c 'import socket;s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.bind((\"192.168.131.1\",5353))' 2>&1 | grep -q ."

say "== 4. reconnect: exactly one set of rules again =="
start_netctl || exit 1
check "device pings the internet side after reconnect"       dev ping -c1 -W2 10.99.0.1
check "still exactly $NRULES tagged rule(s)"                 sh -c "[ $(tagged) = $NRULES ]"
check "exactly one masquerade rule in the owned table"       sh -c "[ \$(ip netns exec $RTR nft list table ip $TABLE | grep -c masquerade) = 1 ]"

say "== 5. crash (SIGKILL) leaves state behind; the next start cleans it up =="
kill -KILL "$NETCTL_PID"; wait "$NETCTL_PID" 2>/dev/null; NETCTL_PID=""
check "stale table present after the crash"                  rtr nft list table ip $TABLE
check "stale tagged rules present after the crash"           sh -c "[ $(tagged) = $NRULES ]"
CLEAN_OUT="$(rtr "$NETCTL" cleanup --state-file "$STATE" --set network.firewall.table=$TABLE 2>&1 | tail -1)"
[ "$CLEAN_OUT" = "removed $NSTALE stale item(s)" ] && pass "cleanup: $CLEAN_OUT" || fail "cleanup said: $CLEAN_OUT"
check_not "owned table is gone"                              rtr nft list table ip $TABLE
check "ip_forward restored after crash recovery"             rtr grep -q 0 /proc/sys/net/ipv4/ip_forward
snapshot > "$WORK/after2"
check "host firewall identical to before"                    cmp -s "$WORK/before" "$WORK/after2"

say "== 6. interface disappears (cable pulled / pppd died) =="
start_netctl || exit 1
dev ip link del synt-j1                                      # removes both ends of the device veth
for i in $(seq 1 40); do kill -0 "$NETCTL_PID" 2>/dev/null || break; sleep 0.25; done
check_not "syncd-netctl exited by itself once the link vanished" kill -0 "$NETCTL_PID"
NETCTL_PID=""
check_not "owned table is gone"                              rtr nft list table ip $TABLE
check "no tagged rules left"                                 sh -c "[ $(tagged) = 0 ]"
snapshot > "$WORK/after3"
check "host firewall identical to before"                    cmp -s "$WORK/before" "$WORK/after3"

say
if [ "$FAILS" = 0 ]; then say "ALL PASSED"; exit 0; fi
say "$FAILS CHECK(S) FAILED"
say "--- last syncd-netctl output ---"; cat "$WORK/netctl.out"
exit 1
