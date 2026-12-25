# Connectivity and transport

How a docked device becomes an IP link. What happens on that link afterwards is
[DEVICE_SESSION_LIFECYCLE.md](DEVICE_SESSION_LIFECYCLE.md); routing and NAT are [NETWORK_MANAGER.md](NETWORK_MANAGER.md).

## From the cable to an address

1. The kernel's `ipaq` driver claims the cradle and creates `/dev/ttyUSB0`.
2. A udev rule (`udev/85-syncd.rules.in`) runs `syncd-udev-notify`, which writes `ATTACH <devpath> <devname>` to
   `/run/syncd/control.sock`. Removal sends `REMOVE <devpath>`. `syncd --scan` looks for the same driver without udev.
3. The daemon gives the candidate to the connectivity manager, which picks a provider and leases an address pair.
4. The `usb-serial` provider starts `pppd` with `/etc/ppp/peers/syncd`. pppd runs `syncd-serial-connect`, which answers
   the device's `CLIENT` with `CLIENTSERVER`, the exchange Windows CE uses to start a direct connection.
5. The link counts as up when the host can bind the PPP address, tested every 100 ms. That is what the original SynCE
   did, and it is reliable where a fixed delay is not.
6. The device then opens a connection back to the host on TCP 5679. Completing PPP is the trigger; a serial device
   gets no UDP wake-up packet.

## The connection descriptor

`connectivity/connection.h` defines `syncd_connection_t`: transport type, provider, adapter, tty, interface name and
the two addresses. Everything above this layer works from the descriptor, so nothing above it knows about ttys or pppd.

## Providers

A provider establishes one kind of link. The interface is `connectivity/providers/provider.h`:

| Operation | Contract |
|---|---|
| `open` | start the link and return once it survives its first moments; fill the descriptor except readiness |
| `wait_ready` | block, with a limit, until the link is usable; return early if it dies |
| `is_alive` | non-blocking health check |
| `close` | tear down; safe after the link has died |
| `address_slot_hint`, `process_id` | optional: preferred address slot; the helper process, for diagnostics |

`usb-serial` is the only provider built. The descriptor reserves transport types for infrared (IrCOMM, IrNET, IrLAN)
and there is no code behind them. RNDIS, which Windows Mobile 5 and later use over USB, has no provider.
[../developer/EXTENDING.md](../developer/EXTENDING.md) shows how to add one.

## The connectivity manager

`connectivity/manager/connectivity_manager.h`. It owns provider selection, the address lease, the provider link, the
registration with the network manager and duplicate protection. Teardown always runs in one order: network services,
provider link, address lease. The two levels of duplicate protection are described in
[DEVICE_SESSION_LIFECYCLE.md](DEVICE_SESSION_LIFECYCLE.md).

## Addresses

`address_allocator` hands out pairs from `[network.ppp] address_pool`. With `addressing = "legacy"` the tty number
chooses the slot, so `/dev/ttyUSB0` is always `192.168.131.1` for the host and `.129` for the device. With `"pool"` the
lowest free pair is used. No two live links share a pair.
