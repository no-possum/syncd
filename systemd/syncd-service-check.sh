#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# syncd-service-check.sh -- after installing the unit (and again after adding the hardening
# drop-in) check that the service came up the way the manual `sudo syncd --daemon` did.
# Read-only: it changes nothing. Run with sudo.
set -u
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 2; }
PASS=0; FAIL=0; WARN=0
ok()   { PASS=$((PASS+1)); printf '  PASS  %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  FAIL  %s\n' "$1"; }
warn() { WARN=$((WARN+1)); printf '  WARN  %s\n' "$1"; }
PROFILE=${PROFILE_DIR:-/var/lib/syncd/devices}
GROUP=${API_GROUP:-syncd}

echo "== service"
if systemctl is-active --quiet syncd; then ok "syncd.service is active"; else bad "syncd.service is not active (systemctl status syncd; journalctl -u syncd -b)"; fi
PID=$(systemctl show -p MainPID --value syncd)
[ "${PID:-0}" != 0 ] && ok "main process $PID" || bad "no main process"
N=$(systemctl show -p NRestarts --value syncd)
[ "${N:-0}" = 0 ] && ok "no restarts since start" || warn "restarted $N time(s): journalctl -u syncd -b | grep -i -B2 -A5 'exit\|fail'"
systemctl is-enabled --quiet syncd && ok "enabled at boot" || warn "not enabled at boot (sudo systemctl enable syncd)"

echo; echo "== sockets"
stat_of() { stat -c '%a %U:%G' "$1" 2>/dev/null; }
C=/run/syncd/control.sock; A=/run/syncd/api.sock
[ -S "$C" ] && { [ "$(stat_of $C)" = "600 root:root" ] && ok "control.sock exists, mode 600 root" || warn "control.sock is $(stat_of $C), expected 600 root:root"; } || bad "no control socket $C (the udev hook cannot reach the daemon)"
if [ -S "$A" ]; then
	m=$(stat_of "$A")
	case "$m" in "660 root:$GROUP") ok "api.sock exists, mode 660 group $GROUP" ;; *) warn "api.sock is $m (expected 660 root:$GROUP; check [api] socket_group and that the group exists)" ;; esac
else bad "no API socket $A (is [api] enabled in /etc/syncd/syncd.conf?)"; fi

echo; echo "== listeners (who can connect from the network)"
ss -ltnpH 2>/dev/null | grep "pid=$PID," | awk '{printf "    %-28s %s\n", $4, $6}' | sort -u
ss -lunpH 2>/dev/null | grep "pid=$PID," | awk '{printf "    %-28s (udp) %s\n", $4, $6}' | sort -u
if ss -ltnH 2>/dev/null | awk '{print $4}' | grep -qE '^(0\.0\.0\.0|\*|\[::\]):(8008)$'; then
	warn "DAV listens on every address; fine on a trusted LAN, but traffic is not encrypted (docs/SYNCD_DAV.md)"
fi

echo; echo "== device profiles (cached device passwords live here)"
if [ -d "$PROFILE" ]; then
	n=$(find "$PROFILE" -mindepth 1 -maxdepth 1 | wc -l)
	[ "$n" -gt 0 ] && ok "$PROFILE has $n entr$([ "$n" = 1 ] && echo y || echo ies), mode $(stat -c %a "$PROFILE")" || warn "$PROFILE is empty: the daemon will not know the device or its cached password"
else warn "$PROFILE does not exist yet"; fi
for legacy in /var/lib/synce-revisited/devices /root/.synce-revisited/devices /home/*/.synce-revisited/devices; do
	[ -d "$legacy" ] && [ -n "$(ls -A "$legacy" 2>/dev/null)" ] && [ "$legacy" != "$PROFILE" ] && warn "profiles also exist in $legacy (an older build used it); see docs/INSTALL.md; copy with: sudo cp -a $legacy/. $PROFILE/"
done

echo; echo "== privileges of the running daemon"
if [ "${PID:-0}" != 0 ]; then
	grep -E '^(NoNewPrivs|CapBnd|Seccomp):' /proc/$PID/status | sed 's/^/    /'
	if command -v capsh >/dev/null; then
		bnd=$(awk '/^CapBnd/{print $2}' /proc/"$PID"/status)
		echo "    CapBnd = $(capsh --decode="$bnd" | sed 's/^0x[0-9a-f]*=//')"
	fi
fi

echo; echo "== log since this start"
errs=$(journalctl -u syncd -b -p err --no-pager -q 2>/dev/null | tail -n 8)
[ -z "$errs" ] && ok "no error-level log lines" || { warn "error-level log lines:"; printf '%s\n' "$errs" | sed 's/^/    /'; }
denied=$(journalctl -u syncd -b --no-pager -q 2>/dev/null | grep -i -E 'operation not permitted|permission denied|EPERM|EACCES' | tail -n 5)
[ -z "$denied" ] && ok "no permission errors (matters most after adding the hardening drop-in)" || { bad "permission errors, a directive in the drop-in may be too strict:"; printf '%s\n' "$denied" | sed 's/^/    /'; }

echo; echo "== API and store"
if command -v syncd-api >/dev/null; then
	out=$(syncd-api call store.check 2>&1)
	printf '%s' "$out" | grep -q '"ok":true' && ok "store.check through the API: sound" || bad "store.check: $out"
fi

echo; echo "== by hand, with the device cradled"
echo "    sudo syncd sync now          (the same four streams as before, no permission errors)"
echo "    ls /run/media/*/             (the device's files, if you use the FUSE view)"
echo "    ip addr show | grep -A2 ppp  (the PPP link, if you use internet pass-through)"
printf '\n%d passed, %d failed, %d warning(s)\n' "$PASS" "$FAIL" "$WARN"
[ "$FAIL" = 0 ]
