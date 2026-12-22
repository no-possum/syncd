/*
 * synce_control_socket.h — single source of truth for syncd's control
 * socket path, shared between syncd (the listener) and the udev notify
 * shim (its only currently-known client).
 *
 * This has to be a fixed, well-known path rather than something derived
 * from $HOME/profile-dir: udev's RUN+= processes run inside udev's own
 * minimal, sanitized environment, where $HOME is not reliably set the same
 * way — or at all — as it is for a manually-run `sudo ./syncd --daemon`.
 * If the daemon and the shim ever disagreed on this path (e.g. because one
 * picked it up from $HOME and the other didn't), the shim would silently
 * fail to notify anyone and nothing would ever explain why. A fixed path
 * removes the possibility of disagreement entirely.
 *
 * /run is tmpfs and root-writable unconditionally, matching where a real
 * systemd unit would want this anyway (ideally via RuntimeDirectory=
 * synce-revisited, which is tmpfs-backed and auto-cleaned on stop/crash —
 * not done here; syncd currently just mkdir -p's this itself at startup,
 * the same way it already does for --profile-dir).
 */
#ifndef SYNCE_REVISITED_CONTROL_SOCKET_H
#define SYNCE_REVISITED_CONTROL_SOCKET_H

#define SYNCE_CONTROL_SOCKET_DEFAULT "/run/synce-revisited/control.sock"

#endif /* SYNCE_REVISITED_CONTROL_SOCKET_H */
