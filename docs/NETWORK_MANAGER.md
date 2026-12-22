# Network manager (networking guide Phase 2: PPP-NAT consolidation)

Status: implemented and unit-tested; simulated end to end with real `nft`/`iptables`
in network namespaces for three kinds of host (Docker, DROP policy without Docker, no
firewall at all); and run on M013 with the Jornada 720 on 2026-12-18 (rules installed in
`table ip syncd` and DOCKER-USER, DNS answered through the forwarder, browsing worked).
See `PHASE2_HARDWARE_TEST_CHECKLIST.md` for the lifecycle parts and "Unverified" below.

## What it is

`connectivity/network/` provides network services on top of an established device
link. It is told "interface X, host address A, device address B" and nothing else,
so it is the same code for USB-serial PPP today and IrCOMM later. The PPP provider
and `ppp_session` contain no forwarding, NAT or DNS-service code.

| File | Role |
|---|---|
| `address_allocator.[ch]` | Leases host/device address pairs per session. Legacy profile keeps ttyUSB0 = 192.168.131.1 / .129. |
| `firewall_manager.[ch]` | Owns `table ip syncd` and the tagged iptables bridge rules. |
| `dns_forwarder.[ch]` | Native per-link DNS forwarder (replaces `syncd-dns-forwarder.py`). |
| `network_config.c` | Defaults, key/value setter, `[network...]` config-file loader. |
| `network_manager.[ch]` | Ties the above to device sessions; ip_forward handling; housekeeping. |
| `../tools/syncd-netctl.c` | Drive the manager by hand: `render`, `run`, `cleanup`. |

## Where it hooks into syncd

`syncd/main.c` only:

1. start-up: load config, create the manager, remove stale state from a crashed run;
2. session start: lease the address pair, pass it to pppd (same command line as before);
3. after the device is CONNECTED/AUTHENTICATED: `network_manager_link_up()`;
4. keepalive loop: `network_manager_tick()`;
5. every teardown path: `link_down` -> stop pppd -> release the lease.

A network failure never fails a session; it is logged as `DEGRADED` with a reason and
RAPI/FUSE carry on. Sharing starts only after authentication.

## Turning it on

Everything is off by default. Either flags:

    sudo ./syncd --tty /dev/ttyUSB0 --net-share        # forwarding + masquerade + DNS
    sudo ./syncd --daemon --net-share

or `/etc/syncd/syncd.conf` (see `syncd.conf.example`). Individual switches:
`--net-forward`, `--net-masquerade`, `--net-dns`, `--net-upstream IFACE`,
`--net-dns-upstream IP[,IP]`, `--net-set network.KEY=VALUE`, `--config FILE`.

## What Syncd owns on the host, exactly

**1. One nftables table**, re-rendered from the live session list and swapped in
atomically on every change; deleted when the last sharing session ends:

    table ip syncd {
        chain prerouting {  type nat hook prerouting priority -110; policy accept;
            iifname "ppp0" ip saddr 192.168.131.129 ip daddr 192.168.131.1 udp dport 53 counter redirect to :5353 comment "syncd:ttyUSB0 dns-udp"
            iifname "ppp0" ip saddr 192.168.131.129 ip daddr 192.168.131.1 tcp dport 53 counter redirect to :5353 comment "syncd:ttyUSB0 dns-tcp"
        }
        chain forward {     type filter hook forward priority -10; policy accept;
            iifname "ppp0" oifname "eth0" ip saddr 192.168.131.129 counter accept comment "syncd:ttyUSB0 out"
            iifname "eth0" oifname "ppp0" ip daddr 192.168.131.129 ct state established,related counter accept comment "syncd:ttyUSB0 in"
        }
        chain postrouting { type nat hook postrouting priority 90; policy accept;
            oifname "eth0" ip saddr 192.168.131.129 counter masquerade comment "syncd:ttyUSB0 nat"
        }
    }

**2. Two tagged rules per sharing session in one iptables chain** — only on hosts that
need them. An `accept` in Syncd's own table cannot override a DROP in another table at
the same hook, and Docker sets the iptables FORWARD policy to DROP. So, like the proven
PoC, the device must also be accepted inside iptables:

    iptables -I DOCKER-USER 1 -i ppp0 -o eth0 -s 192.168.131.129/32 -m comment --comment syncd:ttyUSB0 -j ACCEPT
    iptables -I DOCKER-USER 1 -i eth0 -o ppp0 -d 192.168.131.129/32 -m conntrack --ctstate RELATED,ESTABLISHED -m comment --comment syncd:ttyUSB0 -j ACCEPT

Chain choice (`bridge_chain = "auto"`): `DOCKER-USER` if it exists; else `FORWARD` if
its policy is DROP or it has rules; else none. They are removed with an exact-match
`iptables -D`.

**3. `net.ipv4.ip_forward`** — set to 1 only if it was 0 and a session needs forwarding.
Restored to 0 only if Syncd changed it, no session needs it, and no container/VM bridge
interface exists. Remembered across restarts in `/run/syncd-network.state`.

**4. One DNS listener per sharing session** on `<host PPP address>:5353` (next free port
if busy), UDP+TCP, serving only that device.

Syncd never flushes a chain or table it does not own, never changes a policy, and never
deletes a rule without its own tag. The unit tests assert this over every command issued.

## Recovery

- Daemon start: a leftover `table ip syncd` and any rule tagged `syncd:` in
  DOCKER-USER/FORWARD are removed (`syncd-netctl cleanup` does the same by hand).
- Every ~30 s: if the owned table or a bridge rule has gone missing (e.g.
  `systemctl restart nftables`), it is re-installed.
- Interface disappears: that session's services are released without waiting for the
  session thread.
- Default route moves to another interface (`upstream_interface = "auto"`): rules follow.

## Inspecting a live system

    sudo nft list table ip syncd                 # counters show DNS redirects / forwarded / NATed packets
    sudo iptables -S DOCKER-USER | grep syncd:
    cat /proc/sys/net/ipv4/ip_forward
    sudo ./syncd-netctl render --iface ppp0 --local 192.168.131.1 --peer 192.168.131.129 --share

## Tests

- `ctest`: `address_allocator`, `firewall_manager`, `dns_forwarder`, `network_manager`
  (no root, no hardware; nft/iptables are an in-memory fake that records every command).
- `sudo sh connectivity/tests/netns_nat_test.sh build/syncd-netctl [slow]`: real
  nft/iptables/kernel in three private network namespaces. Does not touch the host's
  firewall. `HOSTFW=docker` (default), `HOSTFW=drop` or `HOSTFW=open` in front of the
  command picks the kind of host imitated (see the next section).

## Hosts without Docker

`DOCKER-USER` is the name of an iptables *chain* that Docker creates for administrators'
rules — not a user account, and Syncd does not depend on Docker. It is used only when it
exists, because on a Docker host that is the one place an accept survives Docker's DROP
policy. What happens elsewhere (`bridge_chain = "auto"`):

| Host | Where the two accept rules go | Log shows |
|---|---|---|
| Docker installed | `DOCKER-USER` | `bridge=DOCKER-USER` |
| No Docker, iptables FORWARD policy DROP (or FORWARD has rules) | the standard `FORWARD` chain, inserted first | `bridge=FORWARD` |
| No Docker, nothing filtering forwarded traffic | nowhere: `table ip syncd` is sufficient | `bridge=none` |

DNS never depends on any of this: the redirect and the masquerade always live in
`table ip syncd`. All three rows pass the namespace test, including teardown, crash
clean-up and self-repair. Force a choice with `bridge_chain = "FORWARD"` (or `"none"`).

## Limits (by design, for now)

- IPv4 only. AAAA answers pass through DNS but there is no IPv6 route for the device.
- Hosts whose forwarding is dropped by a *native nftables* ruleset (not iptables-nft),
  by firewalld, or by Docker's experimental nftables backend are not handled: add an
  allow for the PPP interface yourself, or it will show up as "ping works to the Pi but
  not beyond".
- A restrictive INPUT policy must allow the device to reach the forwarder port.
- Syncd only adds accepts for device <-> upstream interface. On a DROP-policy host that
  means the device cannot reach containers or other local networks; on an open host
  Syncd does not add drops to prevent it.
- No `syncd network status` CLI yet (Phase 7); status is in the log line at link-up.
- Do not run `syncd-dns-forwarder.py` together with `--net-dns`/`--net-share`.

## Unverified

- On hardware, only the Docker path has run (M013). The FORWARD and no-bridge paths
  are covered by the namespace test only.
- Lifecycle parts of the checklist not yet reported from hardware: reconnect, cable
  pull, crash recovery, self-repair, failure isolation.
- How the Jornada's resolver reacts to SERVFAIL and whether it ever uses TCP DNS.
