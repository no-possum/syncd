# Phase 2 hardware test checklist — PPP-NAT on M013 with the Jornada 720

Goal: USB PPP, RAPI, the filesystem mount and **real internet access from the Jornada**
working together, with Docker's firewall untouched and everything cleaned up afterwards.

Work top to bottom; each part assumes the previous one passed. Stop at the first failure
and send back the syncd output plus the three "evidence" commands in part 0.
Tick boxes as you go; "Expect" lines are what a pass looks like.

Fixture assumed (from the PoC): Pi `m013`, upstream `eth0` 192.168.1.127, gateway/DNS
192.168.1.254, Jornada on `/dev/ttyUSB0` -> `ppp0`, 192.168.131.1 <-> 192.168.131.129,
Docker installed, host dnsmasq on port 53.

---

## 0. Build, and capture the baseline

    sudo apt install nftables iptables python3        # all normally present already
    cd synce-revisited && mkdir -p build && cd build
    cmake .. && make -j4
    ctest --output-on-failure

- [ ] Build finishes with no new warnings from `connectivity/network/`.
- [ ] `ctest`: everything passes, including the four new suites
      `address_allocator`, `firewall_manager`, `dns_forwarder`, `network_manager`.
      (`ppp_link` taking ~30 s is old behaviour, not a hang.)

Baseline snapshot, **before any syncd runs** (kept for the diffs later):

    mkdir -p ~/p2 && cd ~/p2
    sudo iptables-save | grep -v '^#' | sed 's/\[[0-9]*:[0-9]*\]//' > ipt.before
    sudo nft list ruleset > nft.before
    cat /proc/sys/net/ipv4/ip_forward > fwd.before
    ip -4 route show default; cat /etc/resolv.conf

- [ ] Note the default-route interface: `__________` and the resolver(s): `__________`
- [ ] `sudo iptables -S DOCKER-USER` works (chain exists). If it does not, note it —
      Syncd will then use FORWARD or nothing, and the "Expect" lines naming
      DOCKER-USER change accordingly.

Evidence commands (run these whenever something fails):

    sudo nft list table ip syncd
    sudo iptables -S DOCKER-USER; sudo iptables -S FORWARD | head
    ip -4 addr show ppp0; ip -4 route; cat /proc/sys/net/ipv4/ip_forward

## 1. Simulated run on the Pi's real kernel (no Jornada needed)

    sudo sh ../connectivity/tests/netns_nat_test.sh ./syncd-netctl slow

Uses three private network namespaces; it does not touch the Pi's own firewall.

- [ ] Ends with `ALL PASSED` (takes about a minute with `slow`).
- [ ] `sudo iptables-save | grep -v '^#' | sed 's/\[[0-9]*:[0-9]*\]//' | diff - ~/p2/ipt.before` prints nothing.

To check the paths a host WITHOUT Docker would take (M013 itself has Docker, so the
real session can only exercise DOCKER-USER):

    sudo HOSTFW=drop sh ../connectivity/tests/netns_nat_test.sh ./syncd-netctl   # rules go in the standard FORWARD chain
    sudo HOSTFW=open sh ../connectivity/tests/netns_nat_test.sh ./syncd-netctl   # no iptables rules needed at all

- [ ] Both end with `ALL PASSED` (status lines show `bridge=FORWARD` and `bridge=none`).

## 2. Regression: sync only (no network flags)

    sudo ./syncd --tty /dev/ttyUSB0

- [ ] Startup prints `Network: pool 192.168.131.0/24 (legacy), forwarding=off masquerade=off dns=off`.
- [ ] pppd line is unchanged: `... /dev/ttyUSB0 115200 192.168.131.1:192.168.131.129 ms-dns 192.168.131.1 linkname synce-revisited call synce-revisited`.
- [ ] Device identifies, `connected.`, `RAPI available: CE 3.0 ...`, mount appears as before.
- [ ] After `connected.`: `network (ppp0): forwarding=off masquerade=off dns=off bridge=none`.
- [ ] `sudo nft list table ip syncd` -> "No such file or directory".
- [ ] `sudo iptables -S DOCKER-USER | grep -c syncd:` -> `0`.
- [ ] On the Jornada, a browser/ping to an internet address fails (no internet by default).
- [ ] Ctrl-C: clean shutdown as before.

## 3. Internet sharing on — the acceptance test

    sudo ./syncd --tty /dev/ttyUSB0 --net-share

- [ ] Startup prints `forwarding=on masquerade=on dns=on`.
- [ ] After `connected.`, one line like
      `network (ppp0): forwarding=on(eth0) masquerade=on dns=on(:5353 via 192.168.1.254) bridge=DOCKER-USER`
      with **no** `DEGRADED`. (Port may be 5354+ if 5353 is taken by avahi; resolver is
      whatever `/etc/resolv.conf` lists first.) Record the line: `____________________`
- [ ] RAPI and the mount still come up exactly as in part 2 (list a folder through the mount).

On the Pi, second terminal:

    sudo nft list table ip syncd
    sudo iptables -S DOCKER-USER | grep syncd:
    sudo tcpdump -ni ppp0 port 53 &
    sudo tcpdump -ni eth0 host 192.168.131.129 &      # must stay SILENT (see below)

- [ ] Table has `prerouting` (2 redirect rules), `forward` (2), `postrouting` (1 masquerade).
- [ ] Exactly two `syncd:ttyUSB0` rules in DOCKER-USER, at the top.

On the Jornada:

- [ ] **Browse to `http://theoldnet.com`** — page renders with images. *(This is the
      acceptance criterion: real internet access from the device.)*
- [ ] A second site by name (e.g. `http://frogfind.com`) loads.
- [ ] If a ping tool is on the device: `ping 1.1.1.1` answers.

Back on the Pi:

- [ ] ppp0 tcpdump shows queries `192.168.131.129 -> 192.168.131.1.53` and replies back
      from `192.168.131.1.53`.
- [ ] The `eth0 host 192.168.131.129` capture printed **nothing**: the device's address
      never appears on the LAN (masquerade works).
- [ ] `sudo nft list table ip syncd` counters are non-zero on dns-udp, out, in and nat.
- [ ] `hpcfactor.com` not loading is a known browser/site issue, not a failure here.

## 4. Coexistence while sharing is active

- [ ] `sudo iptables-save | grep -v '^#' | sed 's/\[[0-9]*:[0-9]*\]//' | grep -v syncd: | diff - ~/p2/ipt.before` prints nothing
      (Docker's chains and the DROP policy are byte-for-byte unchanged).
- [ ] `sudo iptables -S FORWARD | head -1` is still `-P FORWARD DROP`.
- [ ] A container still has network: `docker run --rm alpine ping -c1 1.1.1.1`
      (or check one of your running containers).
- [ ] Host dnsmasq still answers its usual clients: `dig @127.0.0.1 debian.org +short`.
- [ ] RAPI tool works alongside browsing: `./rapi-get-version ...` or `ls` on the mount
      while a page is loading.

## 5. Teardown

Ctrl-C the syncd from part 3.

- [ ] Log shows `network: link ttyUSB0 released`.
- [ ] `sudo nft list table ip syncd` -> "No such file or directory".
- [ ] `sudo iptables-save | grep -v '^#' | sed 's/\[[0-9]*:[0-9]*\]//' | diff - ~/p2/ipt.before` prints nothing.
- [ ] `sudo nft list ruleset | diff - ~/p2/nft.before` prints nothing (counters aside).
- [ ] `cat /proc/sys/net/ipv4/ip_forward` equals `~/p2/fwd.before` (expected `1` on a
      Docker host: Syncd did not enable it, so it does not disable it).
- [ ] `sudo ss -lunp | grep 192.168.131.1` -> nothing listening.

## 6. Reconnect and unplug

- [ ] Run part 3 again, browse, Ctrl-C — three times. Each time exactly two
      `syncd:` rules while up, zero after.
- [ ] While browsing, **pull the USB cable**. Within a few seconds syncd reports the
      link gone; then table gone, no `syncd:` rules, no listener.
- [ ] Daemon mode: `sudo ./syncd --daemon --net-share`, dock, browse, undock, dock
      again, browse. One set of rules each time; none while undocked.

## 7. Crash recovery

With sharing active and the Jornada connected:

    sudo pkill -KILL syncd; sudo pkill pppd
    sudo nft list table ip syncd; sudo iptables -S DOCKER-USER | grep syncd:

- [ ] Stale table and two stale rules are still there (expected after SIGKILL).

    sudo ./syncd --tty /dev/ttyUSB0 --net-share

- [ ] Startup logs `cleaned up 3 stale firewall item(s) from a previous run`.
- [ ] Session comes up; exactly one set of rules; browsing works.
- [ ] (Alternative clean-up without starting a session: `sudo ./syncd-netctl cleanup`.)

## 8. Self-repair

With sharing active:

    sudo nft delete table ip syncd

- [ ] Browsing breaks immediately.
- [ ] Within ~30 s syncd logs `firewall rules are missing ... re-installing them`, and
      browsing works again without reconnecting.

## 9. Failure isolation (network trouble must not hurt sync)

    sudo ./syncd --tty /dev/ttyUSB0 --net-share --net-dns-upstream 192.0.2.1   # a resolver that never answers

- [ ] Session, RAPI and mount come up normally.
- [ ] Browsing by name fails fairly quickly (device gets SERVFAIL); syncd keeps running;
      the mount keeps working.

    sudo ./syncd --tty /dev/ttyUSB0 --net-share --net-upstream nosuch0

- [ ] Session, RAPI and mount fine; no internet from the device; clean teardown.

## 10. Record

| Item | Value |
|---|---|
| Date / tester | |
| `uname -r` | |
| `nft --version`, `iptables --version`, `docker --version` | |
| Bridge chain reported | |
| DNS port / upstream reported | |
| Sites that loaded on the Jornada | |
| Parts passed (0-9) | |
| Notes / deviations | |

**Phase 2 is accepted when parts 2, 3, 4 and 5 pass** (USB PPP + RAPI + filesystem +
internet together, host firewall intact, clean teardown). Parts 6-9 are the lifecycle
hardening from the PoC document's launch list; record any that fail as follow-ups.

## Not covered here (untested, tracked for later)

Multiple devices at once, IPv6, TCP DNS from the device, large/truncated DNS answers,
HTTPS/TLS compatibility of the CE browser, a default route that moves between eth0 and
wlan0 during a session, and hosts without Docker (FORWARD-chain and no-bridge paths are
only covered by the simulated tests).
