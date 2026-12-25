# Building and contributing

## Build

```
sudo apt install build-essential cmake pkg-config libsqlite3-dev libfuse3-dev
cmake -S . -B build
cmake --build build -j4
ctest --test-dir build -j4 --output-on-failure
```

C11, CMake 3.16 or newer. Everything is built by default: the daemon, the client library, all tools and all tests.

| Option | Default | Effect |
|---|---|---|
| `CMAKE_INSTALL_PREFIX` | `/usr/local` | where to install |
| `SYNCD_BUILD_TESTS` | `ON` | the tests and `syncd-dav-serve` |
| `SYNCD_BUILD_DIAGNOSTICS` | `ON` | the diagnostic tools; `OFF` also leaves out the test of `rra-write` |
| `SYNCD_BUILD_EXAMPLES` | `ON` | the client example |
| `SYNCD_INSTALL_DIAGNOSTICS` | `OFF` | puts the diagnostic tools in a plain install |
| `SYNCD_INSTALL_SYSTEMD` | `ON` | installs the service unit |
| `SYNCD_INSTALL_CONFIG` | `ON` | writes `/etc/syncd/syncd.conf` if there is none |
| `UDEV_RULES_INSTALL_DIR`, `SYNCD_PPP_PEERS_DIR`, `SYNCD_SYSTEMD_UNIT_DIR` | from udev; `/etc/ppp/peers`; `<prefix>/lib/systemd/system` | install locations |

For a package: `-DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSYNCD_BUILD_TESTS=OFF`.

Install components are `core`, `development` (the client library) and `diagnostics`; a plain install takes the first two.
Test with the default, unset build type: that is what the recorded results used.

What goes where is in [../INSTALL.md](../INSTALL.md).

## Tests

The suite needs no device and no root. Devices, `pppd`, the firewall tools and the replication partner are simulated on
loopback. It takes about a minute with `-j4`.

* Do not run it while `syncd` is running: a few tests bind TCP 5679, the port devices call.
* `dns_forwarder` and `sync_service` use the same loopback port (19940). If one of them fails under `-j`, run it alone before looking
  for a bug. `device_api` uses 19950. A new test should use a port the system picks.
* `connectivity/tests/netns_nat_test.sh` tests the firewall rules with the real tools in private network namespaces. It needs
  root, does not touch the host's rules and is not part of `ctest`.
* `dav/tests/clients/` runs the python `caldav` library and vdirsyncer against a scratch server. It is not part of `ctest`.

A passing suite says nothing about a real device. What does is in [../hardware-tests/README.md](../hardware-tests/README.md).

## Source layout

[../architecture/OVERVIEW.md](../architecture/OVERVIEW.md) names every directory and the rules between them. Three tests fail the build of a
change that breaks the rules: `rra_no_rapi_dependency`, `pim_canon_decoupled`, `dav_decoupled`.

## Contributing

* Keep a change to one subject and say how it was tested. "Tested on a device" needs the model and the output.
* Add a test with every fix. A device's behaviour is worth a test with the bytes the device sent.
* Device data is untrusted. Check lengths, counts and offsets before using them.
* An operation that changes the device sits behind a policy or a switch that is off by default.
* Mark where protocol knowledge comes from: seen on a device, or read in which file of which SynCE package.
* Do not copy code from `synce-sync-engine` (GPL version 2) or from the device's ROM. See
  [../design/PROVENANCE.md](../design/PROVENANCE.md).
* Update the documentation in the same change: [DOCUMENTATION_CHECKLIST.md](DOCUMENTATION_CHECKLIST.md).

Style: tabs, a `module_` prefix on public functions, comments that say why, no new compiler warnings.
