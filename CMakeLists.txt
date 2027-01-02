# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
# The product version. Defined here and nowhere else: the build derives
# syncd_version.h (daemon, CLI and every tool's --version) from it.
project(syncd VERSION 1.1.0 LANGUAGES C)

configure_file(cmake/syncd_version.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/syncd_version.h @ONLY)
include_directories(${CMAKE_CURRENT_BINARY_DIR}/generated)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra)

# glibc feature-test profile for htole*/le*toh/clock_gettime/localtime_r.
# (support/byteorder.h and support/log.c also define this defensively at the
# top of their own translation units, in case a file including only the
# header gets compiled without this project-wide default.)
add_compile_definitions(_DEFAULT_SOURCE=)

find_package(Threads REQUIRED)
enable_testing()

# --- What to build and what to install. ---
# Install components: core (everything a working installation needs),
# development (libsyncd-client, its header, pkg-config file and examples) and
# diagnostics (the rapi-*, rra-* and other troubleshooting tools). Tests are
# never installed. With SYNCD_INSTALL_DIAGNOSTICS off, a plain `cmake --install`
# leaves the diagnostics out; `cmake --install . --component diagnostics` still
# installs them from the same build.
option(SYNCD_BUILD_TESTS "Build the test suite (needed by ctest)" ON)
option(SYNCD_BUILD_DIAGNOSTICS "Build the optional diagnostic tools" ON)
option(SYNCD_BUILD_EXAMPLES "Build the libsyncd-client example programs" ON)
option(SYNCD_INSTALL_DIAGNOSTICS "Include the diagnostic tools in a plain install" OFF)
option(SYNCD_INSTALL_SYSTEMD "Install the systemd unit" ON)
option(SYNCD_INSTALL_CONFIG "Install a starting /etc/syncd/syncd.conf when there is none" ON)
if(SYNCD_INSTALL_DIAGNOSTICS AND NOT SYNCD_BUILD_DIAGNOSTICS)
    message(FATAL_ERROR "SYNCD_INSTALL_DIAGNOSTICS needs SYNCD_BUILD_DIAGNOSTICS")
endif()

include(GNUInstallDirs)
function(syncd_install_diagnostics DESTINATION)
    set(EXCLUDE EXCLUDE_FROM_ALL)
    if(SYNCD_INSTALL_DIAGNOSTICS)
        set(EXCLUDE "")
    endif()
    install(TARGETS ${ARGN} RUNTIME DESTINATION ${DESTINATION} COMPONENT diagnostics ${EXCLUDE})
endfunction()

# --- support: shared plumbing (architecture doc §2.6) ---
add_library(support STATIC
    support/wstr.c
    support/log.c
    support/ioutil.c
)
target_include_directories(support PUBLIC support)

# --- connectivity: the transport-neutral link layer (Phase 1). ---
# connectivity_ppp  generic pppd process manager (no knowledge of USB/TTY/addresses)
# connectivity      descriptor + provider registry + the USB-serial provider (which
#                   owns the tty->address scheme, 115200 and the syncd peer)
# The peers-file name is defined HERE, before its first use, and is the single place
# it is spelled out: it is baked into the provider below and used by the peers-file
# install rule further down.
set(SYNCD_PPP_PEER_NAME "syncd")

add_library(connectivity_ppp STATIC
    connectivity/ppp/ppp_session.c
)
target_link_libraries(connectivity_ppp PUBLIC support)
target_include_directories(connectivity_ppp PUBLIC connectivity/ppp)

add_library(connectivity STATIC
    connectivity/connection.c
    connectivity/manager/provider_registry.c
    connectivity/providers/usb_serial/usb_serial_provider.c
)
target_link_libraries(connectivity PUBLIC connectivity_ppp support)
target_include_directories(connectivity PUBLIC connectivity)
target_compile_definitions(connectivity PRIVATE
    "USB_SERIAL_PEER_NAME=\"${SYNCD_PPP_PEER_NAME}\""
)

# --- connectivity/network: network services on an established link (Phase 2). ---
# Transport-independent: address allocator (legacy 192.168.131.0/24 profile),
# Syncd-owned nftables table + tagged iptables bridge rules, per-link DNS
# forwarder, and the network manager tying them to device sessions. Nothing in
# connectivity_ppp or the providers knows about forwarding/NAT/DNS.
add_library(connectivity_network STATIC
    connectivity/network/address_allocator.c
    connectivity/network/firewall_manager.c
    connectivity/network/dns_forwarder.c
    connectivity/network/network_config.c
    connectivity/network/network_manager.c
)
target_link_libraries(connectivity_network PUBLIC support Threads::Threads)
target_include_directories(connectivity_network PUBLIC connectivity/network)

# Hardware-free, root-free unit tests (fake nft/iptables via the exec hook, the
# DNS forwarder against a fake resolver on loopback).
if(SYNCD_BUILD_TESTS)
add_executable(test_address_allocator connectivity/tests/test_address_allocator.c)
target_link_libraries(test_address_allocator PRIVATE connectivity_network support)
add_test(NAME address_allocator COMMAND test_address_allocator)

add_executable(test_firewall_manager connectivity/tests/test_firewall_manager.c)
target_link_libraries(test_firewall_manager PRIVATE connectivity_network support)
add_test(NAME firewall_manager COMMAND test_firewall_manager)

add_executable(test_dns_forwarder connectivity/tests/test_dns_forwarder.c)
target_link_libraries(test_dns_forwarder PRIVATE connectivity_network support Threads::Threads)
add_test(NAME dns_forwarder COMMAND test_dns_forwarder)

add_executable(test_network_manager connectivity/tests/test_network_manager.c)
target_link_libraries(test_network_manager PRIVATE connectivity_network support Threads::Threads)
add_test(NAME network_manager COMMAND test_network_manager)
endif()

# syncd-netctl: drive the network manager by hand (render / run / cleanup).
# Also what connectivity/tests/netns_nat_test.sh uses (root, no hardware; NOT
# part of ctest — run it explicitly).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(syncd-netctl connectivity/tools/syncd-netctl.c)
target_link_libraries(syncd-netctl PRIVATE connectivity_network support Threads::Threads)
syncd_install_diagnostics(${CMAKE_INSTALL_SBINDIR} syncd-netctl)
endif()

if(SYNCD_BUILD_TESTS)
add_executable(test_connectivity connectivity/tests/test_connectivity.c)
target_link_libraries(test_connectivity PRIVATE connectivity support)
add_test(NAME connectivity COMMAND test_connectivity)
endif()

# --- connectivity/manager: provider selection + link lifecycle (Phase 3). ---
# Owns what syncd/main.c used to do inline: pick a provider for a candidate,
# lease an address pair, open the link, wait for readiness, register it with the
# network manager, tear it all down in order, and refuse duplicate links/devices.
add_library(connectivity_manager STATIC
    connectivity/manager/connectivity_manager.c
)
target_link_libraries(connectivity_manager PUBLIC connectivity connectivity_network support Threads::Threads)
target_include_directories(connectivity_manager PUBLIC connectivity/manager)

# Hardware-free: fake providers, the real address allocator, a fake firewall exec.
if(SYNCD_BUILD_TESTS)
add_executable(test_connectivity_manager connectivity/tests/test_connectivity_manager.c)
target_link_libraries(test_connectivity_manager PRIVATE connectivity_manager support Threads::Threads)
add_test(NAME connectivity_manager COMMAND test_connectivity_manager)
endif()

# --- rapi/wire: the wire codec (architecture doc §2.4, Phase 2) ---
add_library(rapi_wire STATIC
    rapi/wire/rapi_buffer.c
)
target_link_libraries(rapi_wire PUBLIC support)
target_include_directories(rapi_wire PUBLIC rapi/wire)

if(SYNCD_BUILD_TESTS)
add_executable(test_rapi_buffer rapi/tests/test_rapi_buffer.c)
target_link_libraries(test_rapi_buffer PRIVATE rapi_wire support)
add_test(NAME rapi_buffer COMMAND test_rapi_buffer)

# WP1 wire hardening: frame-size cap, bounds-checked skips, counted strings.
# socketpair-based, so it takes no loopback port.
add_executable(test_rapi_buffer_hardening rapi/tests/test_rapi_buffer_hardening.c)
target_link_libraries(test_rapi_buffer_hardening PRIVATE rapi_wire support)
add_test(NAME rapi_buffer_hardening COMMAND test_rapi_buffer_hardening)
endif()

# --- transport/auth: shared password codec (RE findings §5), used by both
# transport/control and rapi/session (architecture doc's Phase 1/3 auth work) ---
add_library(transport_auth STATIC
    transport/auth/password_codec.c
)
target_link_libraries(transport_auth PUBLIC support)
target_include_directories(transport_auth PUBLIC transport/auth)

if(SYNCD_BUILD_TESTS)
add_executable(test_password_codec transport/tests/test_password_codec.c)
target_link_libraries(test_password_codec PRIVATE transport_auth support)
add_test(NAME password_codec COMMAND test_password_codec)
endif()

# --- transport/control: the port-5679 DCCM control connection (architecture
# doc §2.3/§4, informed by RE findings §3/§5, Phase 1) ---
add_library(transport_control STATIC
    transport/control/dccm_control.c
)
target_link_libraries(transport_control PUBLIC support transport_auth)
target_include_directories(transport_control PUBLIC transport/control)

if(SYNCD_BUILD_TESTS)
add_executable(test_dccm_control transport/tests/test_dccm_control.c)
target_link_libraries(test_dccm_control PRIVATE transport_control support)
add_test(NAME dccm_control COMMAND test_dccm_control)
endif()

# --- transport/ppp: brings up pppd over a serial/USB-serial tty (architecture
# doc §2.3, confirmed from synceconnector.py.in / synce-serial-chat.c) ---
# ppp_link.c is now a thin COMPATIBILITY SHIM over the connectivity layer above
# (ppp_session + the usb-serial provider). It keeps the old ppp_link_* API alive
# for syncd/main.c and test_ppp_link.c during the migration.
add_library(transport_ppp STATIC
    transport/ppp/ppp_link.c
)
target_link_libraries(transport_ppp PUBLIC connectivity support)
target_include_directories(transport_ppp PUBLIC transport/ppp)

# pppd's "connect" program — a standalone binary, not linked into anything;
# pppd invokes it directly by path.
add_executable(syncd-serial-connect transport/ppp/serial_connect_helper.c)

if(SYNCD_BUILD_TESTS)
add_executable(test_ppp_link transport/tests/test_ppp_link.c)
target_link_libraries(test_ppp_link PRIVATE transport_ppp support)
add_test(NAME ppp_link COMMAND test_ppp_link)

add_executable(test_serial_connect_helper transport/tests/test_serial_connect_helper.c)
add_dependencies(test_serial_connect_helper syncd-serial-connect)
add_test(NAME serial_connect_helper COMMAND test_serial_connect_helper $<TARGET_FILE:syncd-serial-connect>)

add_executable(test_dccm_listener_accept_from transport/tests/test_dccm_listener_accept_from.c)
target_link_libraries(test_dccm_listener_accept_from PRIVATE transport_control support Threads::Threads)
add_test(NAME dccm_listener_accept_from COMMAND test_dccm_listener_accept_from)
endif()

# --- identity: the identity-resolution layer (architecture doc §2.7 plus the
# "deliberately dumb candidate device" udev-equivalent design) ---
add_library(identity STATIC
    identity/device_registry.c
    identity/profile_dir.c
    identity/hotplug_scan.c
    identity/session_orchestrator.c
)
# session_orchestrator consumes the transport-neutral connection descriptor
# (connectivity/connection.h) since Phase 3, hence the connectivity dependency.
target_link_libraries(identity PUBLIC support transport_control connectivity)
target_include_directories(identity PUBLIC identity)

if(SYNCD_BUILD_TESTS)
add_executable(test_profile_dir identity/tests/test_profile_dir.c)
target_link_libraries(test_profile_dir PRIVATE identity)
add_test(NAME profile_dir COMMAND test_profile_dir)

add_executable(test_device_registry identity/tests/test_device_registry.c)
target_link_libraries(test_device_registry PRIVATE identity support)
add_test(NAME device_registry COMMAND test_device_registry)

add_executable(test_hotplug_scan identity/tests/test_hotplug_scan.c)
target_link_libraries(test_hotplug_scan PRIVATE identity support)
add_test(NAME hotplug_scan COMMAND test_hotplug_scan)

add_executable(test_session_orchestrator identity/tests/test_session_orchestrator.c)
target_link_libraries(test_session_orchestrator PRIVATE identity transport_control transport_auth support Threads::Threads)
add_test(NAME session_orchestrator COMMAND test_session_orchestrator)
endif()

# --- identity/fuse_mount: syncd's fork/exec wrapper that spawns/tears down a
# per-device rapi-fuse mount as part of a device session's lifecycle
# (Milestone 4 daemon integration — see identity/fuse_mount.h). Grouped with
# the rest of identity/ since it's session-lifecycle plumbing, same as
# session_orchestrator.c above. This only forks+execs the already-built
# rapi-fuse binary, so it needs `support` for logging and nothing from
# libfuse/FUSE3 itself. ---
add_library(fuse_mount STATIC
    identity/fuse_mount.c
    identity/mount_user.c
)
target_link_libraries(fuse_mount PUBLIC support)
target_include_directories(fuse_mount PUBLIC identity)

# --- session_directory: the in-memory table of LIVE sessions (what
# `syncd status` reports, and how `syncd password provide` reaches a session
# thread that is waiting on a locked device). ---
add_library(session_directory STATIC
    identity/session_directory.c
)
target_link_libraries(session_directory PUBLIC identity support Threads::Threads)
target_include_directories(session_directory PUBLIC identity)

# --- control_server: the query verbs (PING/STATUS/PASSWORD) on syncd's
# control socket, next to the udev shim's one-way ATTACH/REMOVE. ---
add_library(control_server STATIC
    syncd/control_server.c
)
target_link_libraries(control_server PUBLIC session_directory identity transport_control support Threads::Threads)

# cli/syncd_cli.c is the `syncd <command>` housekeeping CLI in the same binary.
# --- syncd: minimal end-to-end wiring for on-device testing (not the
# eventual production daemon — see syncd/main.c's own doc comment) ---
# syncd/main.c is the supervisor (configuration, control socket, session slots,
# shutdown). The per-device lifecycle is the device_session library below, which
# drives links through connectivity_manager; main.c no longer uses transport_ppp
# (ppp_link.c stays as a compatibility shim for its own test and old callers).
add_executable(syncd syncd/main.c cli/syncd_cli.c)
target_link_libraries(syncd PRIVATE control_server session_directory device_session connectivity_manager identity transport_control transport_auth connectivity_network fuse_mount support Threads::Threads)
add_dependencies(syncd syncd-serial-connect)

# WP2b: the credential handoff to the rapi-fuse child (inherited pipe, never
# argv). Uses a shell script standing in for rapi-fuse, so no FUSE needed.
if(SYNCD_BUILD_TESTS)
add_executable(test_fuse_mount_creds identity/tests/test_fuse_mount_creds.c)
target_link_libraries(test_fuse_mount_creds PRIVATE fuse_mount support)
add_test(NAME fuse_mount_creds COMMAND test_fuse_mount_creds)
add_executable(test_mount_user identity/tests/test_mount_user.c)
target_link_libraries(test_mount_user PRIVATE fuse_mount support)
add_test(NAME mount_user COMMAND test_mount_user)
endif()

# --- udev: attach/remove notifications for syncd's --daemon mode ---
# syncd-udev-notify is the udev RUN+= target: a small, fast, non-blocking
# shim that forwards $ACTION/$DEVPATH/$DEVNAME to syncd's control socket
# (see udev/syncd-udev-notify.c and udev/syncd_control_socket.h for why this
# doesn't link libudev, same reasoning as identity/hotplug_scan.h).
add_executable(syncd-udev-notify udev/syncd-udev-notify.c)

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(UDEV QUIET udev)
endif()
if(UDEV_FOUND)
    pkg_get_variable(UDEV_BASE_DIR udev udevdir)
endif()
if(NOT UDEV_BASE_DIR)
    set(UDEV_BASE_DIR "/lib/udev") # fallback when udev.pc isn't installed/found
endif()
set(UDEV_RULES_INSTALL_DIR "${UDEV_BASE_DIR}/rules.d" CACHE PATH "Where the udev rule is installed")
set(SYNCD_PPP_PEERS_DIR "/etc/ppp/peers" CACHE PATH "Where the pppd peers file is installed")
set(SYNCD_SYSTEMD_UNIT_DIR "${CMAKE_INSTALL_PREFIX}/lib/systemd/system" CACHE PATH "Where the systemd unit is installed")
set(SYNCD_LIBEXEC_DIR "${CMAKE_INSTALL_FULL_LIBEXECDIR}/syncd")

# Bakes the *installed* path of syncd-serial-connect into syncd itself, the
# same reasoning as the udev rule below: pppd's "connect" program runs
# through /bin/sh -c, which only consults $PATH, and a libexec directory is
# deliberately not on $PATH — a bare command name only resolves by
# accident. See syncd/main.c's own comment on g_connect_helper.
target_compile_definitions(syncd PRIVATE
    "SYNCD_SERIAL_CONNECT_PATH=\"${SYNCD_LIBEXEC_DIR}/syncd-serial-connect\""
)

# Bakes the *installed* path of rapi-fuse into syncd itself — same reasoning
# as SYNCD_SERIAL_CONNECT_PATH above: fuse_mount_start() execl()'s this
# directly (no shell, no $PATH search), and rapi-fuse's install bindir isn't
# assumed to be on it either. See syncd/main.c's own comment on
# g_rapi_fuse_path.
target_compile_definitions(syncd PRIVATE
    "RAPI_FUSE_PATH=\"${CMAKE_INSTALL_FULL_BINDIR}/rapi-fuse\""
)

# Bakes the *installed* path of syncd-udev-notify into the rule at configure
# time — the udev rule always needs an absolute path (it never sees $PATH),
# same reason the original's 85-synce.rules.in substitutes @UDEVDIR@ via
# autoconf. CMake's configure_file() @ONLY substitution is the direct
# equivalent here.
set(SYNCD_NOTIFY_HELPER "${SYNCD_LIBEXEC_DIR}/syncd-udev-notify")
configure_file(
    udev/85-syncd.rules.in
    ${CMAKE_CURRENT_BINARY_DIR}/85-syncd.rules
    @ONLY
)

# pppd peers file for the legacy serial/PPP link (see
# transport/ppp/syncd.peers.in and ppp_link_open()'s own comment
# on why noauth/connect live here instead of on pppd's command line: pppd
# only trusts those two "privileged" options from a root-owned,
# non-world/group-writable file when the invoking process's real UID isn't
# 0, which is exactly what a root `cmake --install` produces here — same
# baked-path substitution as SYNCD_SERIAL_CONNECT_PATH/SYNCD_NOTIFY_HELPER
# above, just landing in a pppd-specific system path instead of a compile
# definition). /etc/ppp/peers is pppd's own fixed system location, not a
# GNUInstallDirs-relative one, so it's hardcoded the same way UDEV_BASE_DIR
# falls back to a fixed path above.
configure_file(
    transport/ppp/syncd.peers.in
    ${CMAKE_CURRENT_BINARY_DIR}/syncd.peers
    @ONLY
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/syncd.peers
    DESTINATION ${SYNCD_PPP_PEERS_DIR}
    RENAME ${SYNCD_PPP_PEER_NAME}
    COMPONENT core
)

# The peer name used in pppd's "call <peer>" argument is baked into the
# `connectivity` library (USB_SERIAL_PEER_NAME), from the same
# SYNCD_PPP_PEER_NAME variable that names the installed file above. For a manual,
# non-CMake build, usb_serial_provider.c falls back to "syncd".

install(TARGETS syncd DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT core) # needs root; not a normal user-facing binary
install(TARGETS syncd-serial-connect syncd-udev-notify DESTINATION ${SYNCD_LIBEXEC_DIR} COMPONENT core)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/85-syncd.rules DESTINATION ${UDEV_RULES_INSTALL_DIR} COMPONENT core)

# The systemd unit, with ExecStart pointing at the installed daemon. systemd reads
# /usr/local/lib/systemd/system and /usr/lib/systemd/system itself; a copy an
# administrator put in /etc/systemd/system keeps precedence over this one.
if(SYNCD_INSTALL_SYSTEMD)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS systemd/syncd.service)
    file(READ systemd/syncd.service SYNCD_UNIT)
    if(NOT SYNCD_UNIT MATCHES "ExecStart=/usr/local/sbin/syncd ")
        message(FATAL_ERROR "systemd/syncd.service: ExecStart=/usr/local/sbin/syncd not found")
    endif()
    string(REPLACE "ExecStart=/usr/local/sbin/syncd " "ExecStart=${CMAKE_INSTALL_FULL_SBINDIR}/syncd "
        SYNCD_UNIT "${SYNCD_UNIT}")
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/syncd.service "${SYNCD_UNIT}")
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/syncd.service DESTINATION ${SYNCD_SYSTEMD_UNIT_DIR} COMPONENT core)
endif()

# Configuration: the commented example always, and as /etc/syncd/syncd.conf only
# when that file does not exist. /etc/syncd is fixed because the daemon reads it
# there whatever the prefix. file(COPY) keeps the live file out of
# install_manifest.txt, so removing the files listed there never removes it.
install(FILES syncd.conf.example DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT core)
if(SYNCD_INSTALL_CONFIG)
    configure_file(syncd.conf.example ${CMAKE_CURRENT_BINARY_DIR}/etc/syncd.conf COPYONLY)
    install(CODE "
        set(SYNCD_CONF \"\$ENV{DESTDIR}/etc/syncd/syncd.conf\")
        if(EXISTS \"\${SYNCD_CONF}\")
            message(STATUS \"Keeping: \${SYNCD_CONF}\")
        else()
            message(STATUS \"Installing: \${SYNCD_CONF}\")
            file(COPY \"${CMAKE_CURRENT_BINARY_DIR}/etc/syncd.conf\"
                DESTINATION \"\$ENV{DESTDIR}/etc/syncd\"
                FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
        endif()" COMPONENT core)
endif()

# Licence texts go with every component, so each can be packaged on its own.
set(SYNCD_NOTICES LICENSE THIRD_PARTY_NOTICES.md)
install(FILES ${SYNCD_NOTICES} DESTINATION ${CMAKE_INSTALL_DOCDIR} COMPONENT core)
install(FILES ${SYNCD_NOTICES} DESTINATION ${CMAKE_INSTALL_DOCDIR}-client COMPONENT development)
if(SYNCD_INSTALL_DIAGNOSTICS)
    install(FILES ${SYNCD_NOTICES} DESTINATION ${CMAKE_INSTALL_DOCDIR}-diagnostics COMPONENT diagnostics)
elseif(SYNCD_BUILD_DIAGNOSTICS)
    install(FILES ${SYNCD_NOTICES} DESTINATION ${CMAKE_INSTALL_DOCDIR}-diagnostics COMPONENT diagnostics EXCLUDE_FROM_ALL)
endif()

# --- rapi/session: the port-990 RAPI session (CeRapiInit-equivalent connect +
# password check, then the begin/call request pattern) — architecture doc
# Phase 3, confirmed directly from connection.c/rapi_context.c/password.c ---
add_library(rapi_session STATIC
    rapi/session/rapi_session.c
)
target_link_libraries(rapi_session PUBLIC rapi_wire support transport_auth)
target_include_directories(rapi_session PUBLIC rapi/session)

if(SYNCD_BUILD_TESTS)
add_executable(test_rapi_session rapi/tests/test_rapi_session.c)
target_link_libraries(test_rapi_session PRIVATE rapi_session rapi_wire support Threads::Threads)
add_test(NAME rapi_session COMMAND test_rapi_session)
endif()

# --- rapi-get-version: standalone tool proving the first real RAPI :990
# call (CeGetVersionEx, opcode 0x3b) against real hardware -- deliberately
# separate from syncd and from any future rapi_ops abstraction, per the
# project roadmap's Phase B ("prove RAPI" before "turn RAPI into an API").
# See rapi/tools/rapi-get-version.c's own header for the wire format this
# was confirmed against (misc.c's _CeGetVersionEx()). ---
# tool_creds: shared password handling for the rapi-* tools (WP2c) — keeps
# secrets off argv (fd / $SYNCD_PASSWORD / -W prompt).
add_library(tool_creds STATIC rapi/tools/tool_creds.c)
target_link_libraries(tool_creds PUBLIC support)
target_include_directories(tool_creds PUBLIC rapi/tools)

if(SYNCD_BUILD_TESTS)
add_executable(test_tool_creds rapi/tests/test_tool_creds.c)
target_link_libraries(test_tool_creds PRIVATE tool_creds support)
add_test(NAME tool_creds COMMAND test_tool_creds)
endif()

if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rapi-get-version rapi/tools/rapi-get-version.c)
target_link_libraries(rapi-get-version PRIVATE rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rapi-get-version)
endif()

# --- rapi/ops: one module per RAPI operation family, all built on
# rapi_session_t (file_ops: M1/M5; version_ops: CeGetVersionEx; invoke_ops:
# M6 CeRapiInvoke, buffered + stream; cedb_ops: WP5 CEDB reads + WP9 CEDB
# writes; registry_ops: WP4a registry reads + Track B registry writes;
# system_ops: the misc/system family). Not yet built: client/, fs_cache/ — see
# README.md and the roadmap. ---
add_library(rapi_ops STATIC
    rapi/ops/file_ops.c
    rapi/ops/version_ops.c
    rapi/ops/invoke_ops.c
    rapi/ops/cedb_ops.c
    rapi/ops/registry_ops.c
    rapi/ops/system_ops.c
)
target_link_libraries(rapi_ops PUBLIC rapi_session)
target_include_directories(rapi_ops PUBLIC rapi/ops)

if(SYNCD_BUILD_TESTS)
add_executable(test_file_ops rapi/tests/test_file_ops.c)
target_link_libraries(test_file_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME file_ops COMMAND test_file_ops)

add_executable(test_version_ops rapi/tests/test_version_ops.c)
target_link_libraries(test_version_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME version_ops COMMAND test_version_ops)

# invoke_ops tests: fake-device loopback (buffered persistence, opt-in trailer,
# stream ack/echo, stream -> detach -> ordinary RAPI call on the same
# connection). Needs version_ops, which rapi_ops already carries.
add_executable(test_invoke_ops rapi/tests/test_invoke_ops.c)
target_link_libraries(test_invoke_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME invoke_ops COMMAND test_invoke_ops)

# cedb_ops tests (WP5): scripted fake device on loopback port 19906 (the
# roadmap's allocation for this suite) — request-byte assertions plus
# deliberately malformed replies. Wire shapes are from the original source;
# what a device has confirmed is listed in docs/architecture/RAPI.md.
add_executable(test_cedb_ops rapi/tests/test_cedb_ops.c)
target_link_libraries(test_cedb_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME cedb_ops COMMAND test_cedb_ops)

# cedb_ops real-fixture test: the property-buffer decoder against bytes
# captured from a real Jornada. Pure parser test: no network, no ports.
add_executable(test_cedb_real_fixtures rapi/tests/test_cedb_real_fixtures.c)
target_link_libraries(test_cedb_real_fixtures PRIVATE rapi_ops rapi_session rapi_wire support)
add_test(NAME cedb_real_fixtures COMMAND test_cedb_real_fixtures)

# cedb write-family tests (WP9: CeCreateDatabase/CeDeleteDatabase/
# CeWriteRecordProps/CeDeleteRecord): golden buffers from the original
# librapi2 marshaller + scripted fake device on loopback port 19909.
# Source-derived; NOT hardware-confirmed until `rapi-cedb <ip> selftest` passes.
add_executable(test_cedb_write_ops rapi/tests/test_cedb_write_ops.c)
target_link_libraries(test_cedb_write_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME cedb_write_ops COMMAND test_cedb_write_ops)
endif()

# rapi-cedb: the "database microscope" (ls/info/records/dump/dump-all), plus the
# gated write commands (selftest/create-db/write/delete-record/delete-db).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rapi-cedb rapi/tools/rapi-cedb.c)
target_link_libraries(rapi-cedb PRIVATE rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rapi-cedb)
endif()

# --- WP4a: registry read ops (registry_ops.c is part of the rapi_ops library above) ---
# registry_ops tests: scripted fake device on loopback port 19905.
if(SYNCD_BUILD_TESTS)
add_executable(test_registry_ops rapi/tests/test_registry_ops.c)
target_link_libraries(test_registry_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME registry_ops COMMAND test_registry_ops)

# registry write ops tests (Track B: create/set/delete + verify): scripted
# fake device on loopback port 19908.
add_executable(test_registry_write_ops rapi/tests/test_registry_write_ops.c)
target_link_libraries(test_registry_write_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME registry_write_ops COMMAND test_registry_write_ops)
endif()

# rapi-reg: read-only registry browser (get / ls / dump).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rapi-reg rapi/tools/rapi-reg.c)
target_link_libraries(rapi-reg PRIVATE rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rapi-reg)
endif()

# system_ops tests: scripted fake device on loopback port 19907.
if(SYNCD_BUILD_TESTS)
add_executable(test_system_ops rapi/tests/test_system_ops.c)
target_link_libraries(test_system_ops PRIVATE rapi_ops rapi_session rapi_wire support Threads::Threads)
add_test(NAME system_ops COMMAND test_system_ops)
endif()

# rapi-sys: the system/misc family from the command line (info, clock, exec,
# power, programs, ... plus gated write/danger commands; see its header).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rapi-sys rapi/tools/rapi-sys.c)
target_link_libraries(rapi-sys PRIVATE rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rapi-sys)
endif()

# rapi-invoke: CeRapiInvoke driver / validation-ladder tool (see its header
# for options: --stream, --send, --repeat, --then-version).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rapi-invoke rapi/tools/rapi-invoke.c)
target_link_libraries(rapi-invoke PRIVATE rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rapi-invoke)
endif()

target_link_libraries(syncd PRIVATE rapi_ops)

# --- syncd/device_session: the unified device-session lifecycle (Phase 3) ---
# candidate -> provider -> link -> DCCM -> identity -> authentication -> session
# (network services, RAPI probe, supervised FUSE mount, keepalive). A library so
# the whole lifecycle can be tested without hardware: fake provider + fake DCCM
# device on loopback (binds DCCM port 5679 like the session_orchestrator and
# dccm tests, so those must not run in parallel with it).
add_library(device_session STATIC
    syncd/device_session.c
)
target_link_libraries(device_session PUBLIC connectivity_manager identity fuse_mount rapi_ops rapi_session
    transport_control support Threads::Threads)
target_include_directories(device_session PUBLIC syncd)

if(SYNCD_BUILD_TESTS)
add_executable(test_device_session syncd/tests/test_device_session.c)
target_link_libraries(test_device_session PRIVATE device_session support Threads::Threads)
add_test(NAME device_session COMMAND test_device_session)
set_tests_properties(device_session session_orchestrator dccm_listener_accept_from
    PROPERTIES RESOURCE_LOCK dccm_port)
endif()

# --- sync/: host-side sync housekeeping (the desktop half of ActiveSync). ---
# sync_prefs   global [services]/[services.sync] switches + per-device stream
#              preferences and partnership records (<device>.sync sidecar).
#              This is what the RRA replication code asks before starting a stream.
# partnership  the device's two partnership slots (HKLM\...\Partners), through
#              the verified registry writes; never deletes a key or value.
add_library(sync_prefs STATIC
    sync/sync_prefs.c
)
target_link_libraries(sync_prefs PUBLIC identity support)
target_include_directories(sync_prefs PUBLIC sync)

add_library(partnership STATIC
    sync/partnership.c
)
target_link_libraries(partnership PUBLIC rapi_ops rapi_session)
target_include_directories(partnership PUBLIC sync)

target_link_libraries(syncd PRIVATE partnership sync_prefs tool_creds rapi_session rapi_wire)

# Hardware-free tests. test_syncd_cli runs the real `syncd` binary against a
# stateful fake device registry on loopback port 19930 and a private control
# socket; the others take no port.
if(SYNCD_BUILD_TESTS)
add_executable(test_sync_prefs sync/tests/test_sync_prefs.c)
target_link_libraries(test_sync_prefs PRIVATE sync_prefs identity support)
add_test(NAME sync_prefs COMMAND test_sync_prefs)

add_executable(test_partnership sync/tests/test_partnership.c)
target_link_libraries(test_partnership PRIVATE partnership rapi_ops rapi_session rapi_wire support)
add_test(NAME partnership COMMAND test_partnership)

add_executable(test_control_server syncd/tests/test_control_server.c)
target_link_libraries(test_control_server PRIVATE control_server session_directory identity transport_control transport_auth support Threads::Threads)
add_test(NAME control_server COMMAND test_control_server)

add_executable(test_syncd_cli cli/tests/test_syncd_cli.c)
target_link_libraries(test_syncd_cli PRIVATE control_server session_directory identity rapi_wire support Threads::Threads)
add_dependencies(test_syncd_cli syncd)
add_test(NAME syncd_cli COMMAND test_syncd_cli $<TARGET_FILE:syncd>)
endif()

if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rapi-probe rapi/tools/rapi-probe.c)
target_link_libraries(rapi-probe PRIVATE rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rapi-probe)
endif()

# `syncd rapi <family>`: the rapi-* tools above, compiled into syncd so that a
# core installation has them too. The sources are used as they are; only their
# main() gets another name. cli/syncd_cli.c finds the device and the cached
# password and calls them. The standalone programs stay as they were.
foreach(RAPI_CLI get-version probe invoke cedb reg sys)
    string(REPLACE "-" "_" RAPI_CLI_ID ${RAPI_CLI})
    add_library(rapi_cli_${RAPI_CLI_ID} OBJECT rapi/tools/rapi-${RAPI_CLI}.c)
    target_compile_definitions(rapi_cli_${RAPI_CLI_ID} PRIVATE main=rapi_${RAPI_CLI_ID}_main)
    target_link_libraries(rapi_cli_${RAPI_CLI_ID} PUBLIC rapi_ops rapi_session rapi_wire tool_creds support)
    target_link_libraries(syncd PRIVATE rapi_cli_${RAPI_CLI_ID})
endforeach()

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)

add_executable(rapi-fuse rapi/tools/rapi_fuse.c rapi/tools/fuse_rename.c)
target_link_libraries(rapi-fuse PRIVATE rapi_ops rapi_session rapi_wire support PkgConfig::FUSE3)
target_compile_definitions(rapi-fuse PRIVATE _FILE_OFFSET_BITS=64)

install(TARGETS rapi-fuse DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT core)

# fuse_rename tests: POSIX rename over CeMoveFile, against an in-memory device.
# Links no RAPI code: the test supplies the file_ops verbs itself.
if(SYNCD_BUILD_TESTS)
add_executable(test_fuse_rename rapi/tests/test_fuse_rename.c rapi/tools/fuse_rename.c)
target_include_directories(test_fuse_rename PRIVATE rapi/ops rapi/session rapi/wire transport/auth)
target_link_libraries(test_fuse_rename PRIVATE support)
add_test(NAME fuse_rename COMMAND test_fuse_rename)
endif()

# fuse_mount_start() execs the rapi-fuse binary by path at runtime, so make
# that dependency explicit rather than relying on incidental target order.
add_dependencies(syncd rapi-fuse)

# --- rra: the native Remote Replication Agent subsystem (RRA milestone 1: one
# complete READ-ONLY replication transaction, File datastore first). See
# docs/design/RRA_M1_DESIGN.md. Layers: wire (framing + the read-only gate), transport
# (the listener the device dials back to on port 5678), session, protocol
# (type discovery, subscription, notifications), replication (the transaction),
# store (raw object capture). This library links ONLY `support`: it must never
# depend on rapi_session/rapi_ops. Device activation is a caller-supplied hook. ---
add_library(rra STATIC
    rra/rra_status.c
    rra/wire/rra_io.c
    rra/wire/rra_command.c
    rra/wire/rra_data.c
    rra/transport/rra_listener.c
    rra/session/rra_session.c
    rra/protocol/rra_types.c
    rra/protocol/rra_notify.c
    rra/protocol/rra_protocol.c
    rra/replication/rra_read.c
    rra/replication/rra_transaction.c
    rra/replication/rra_report.c
    rra/store/rra_sha256.c
    rra/store/rra_store.c
)
target_link_libraries(rra PUBLIC support)
target_include_directories(rra PUBLIC rra)

# --- sync: where synchronization orchestration lives. rra_pull is the one place
# RAPI and RRA meet: it supplies the RRA transaction's activation hook from
# rapi_ops' sys_request_replication (CeStartReplication, opcode 0x38). ---
add_library(sync_rra STATIC
    sync/rra_pull.c
)
target_link_libraries(sync_rra PUBLIC rra rapi_ops rapi_session)
target_include_directories(sync_rra PUBLIC sync)

# rra tests. Hardware-free: a scripted fake device (rra/tests/fake_device.h)
# over socketpairs, plus loopback TCP on ports 19920-19923 where the listener
# itself is under test. Golden request bytes come from librra-0.14's own
# marshalling code (see test_rra_wire.c); none are hardware captures.
if(SYNCD_BUILD_TESTS)
add_executable(test_rra_sha256 rra/tests/test_rra_sha256.c)
target_link_libraries(test_rra_sha256 PRIVATE rra)
add_test(NAME rra_sha256 COMMAND test_rra_sha256)

add_executable(test_rra_wire rra/tests/test_rra_wire.c)
target_link_libraries(test_rra_wire PRIVATE rra Threads::Threads)
add_test(NAME rra_wire COMMAND test_rra_wire)

add_executable(test_rra_listener rra/tests/test_rra_listener.c)   # port 19920
target_link_libraries(test_rra_listener PRIVATE rra Threads::Threads)
add_test(NAME rra_listener COMMAND test_rra_listener)

add_executable(test_rra_protocol rra/tests/test_rra_protocol.c)
target_link_libraries(test_rra_protocol PRIVATE rra Threads::Threads)
add_test(NAME rra_protocol COMMAND test_rra_protocol)

add_executable(test_rra_read rra/tests/test_rra_read.c)
target_link_libraries(test_rra_read PRIVATE rra Threads::Threads)
add_test(NAME rra_read COMMAND test_rra_read)

add_executable(test_rra_store rra/tests/test_rra_store.c)
target_link_libraries(test_rra_store PRIVATE rra)
add_test(NAME rra_store COMMAND test_rra_store)

add_executable(test_rra_transaction rra/tests/test_rra_transaction.c)   # port 19921
target_link_libraries(test_rra_transaction PRIVATE rra Threads::Threads)
add_test(NAME rra_transaction COMMAND test_rra_transaction)

add_executable(test_rra_pull rra/tests/test_rra_pull.c)   # ports 19922 (fake RAPI), 19923 (RRA)
target_link_libraries(test_rra_pull PRIVATE sync_rra Threads::Threads)
add_test(NAME rra_pull COMMAND test_rra_pull)

# Decoupling guard: fails the test run if anything under rra/ (other than the
# rra-pull tool, which is an orchestrator) starts including RAPI headers.
add_test(NAME rra_no_rapi_dependency
    COMMAND ${CMAKE_COMMAND} -DRRA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/rra -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_rra_decoupled.cmake)
endif()

# rra-pull: one complete read-only RRA transaction against a connected device
# (the hardware entry point for this milestone; see docs/hardware-tests/RRA_M1_HARDWARE_CHECKLIST.md).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rra-pull rra/tools/rra-pull.c)
target_link_libraries(rra-pull PRIVATE sync_rra rra rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rra-pull)
endif()

# --- RRA write path (docs/design/RRA_WRITE_DESIGN.md): the device-mutating operations
# (acknowledge, put/update, delete) behind a per-session write policy that
# defaults to everything off, the host-side id lists, and the rra-write tool.
# Kept in separate libraries so the read-only `rra` target's source list is
# untouched; they add no dependency beyond `rra` (and RAPI only in sync_rra_push).
add_library(rra_write STATIC
    rra/replication/rra_write.c
    rra/replication/rra_write_runs.c
    rra/replication/rra_file_object.c
    rra/store/rra_idset.c
)
target_link_libraries(rra_write PUBLIC rra)

add_library(sync_rra_push STATIC
    sync/rra_push.c
)
target_link_libraries(sync_rra_push PUBLIC sync_rra rra_write)

if(SYNCD_BUILD_TESTS)
add_executable(test_rra_write_wire rra/tests/test_rra_write_wire.c)
target_link_libraries(test_rra_write_wire PRIVATE rra_write Threads::Threads)
add_test(NAME rra_write_wire COMMAND test_rra_write_wire)

add_executable(test_rra_write_ops rra/tests/test_rra_write_ops.c)
target_link_libraries(test_rra_write_ops PRIVATE rra_write Threads::Threads)
add_test(NAME rra_write_ops COMMAND test_rra_write_ops)

add_executable(test_rra_write_runs rra/tests/test_rra_write_runs.c)   # port 19924
target_link_libraries(test_rra_write_runs PRIVATE rra_write Threads::Threads)
add_test(NAME rra_write_runs COMMAND test_rra_write_runs)

add_executable(test_rra_idset rra/tests/test_rra_idset.c)
target_link_libraries(test_rra_idset PRIVATE rra_write)
add_test(NAME rra_idset COMMAND test_rra_idset)
endif()


# rra-write: acknowledge / self-test / delete against a connected device. Every
# device-changing step needs an explicit --allow-* switch.
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rra-write rra/tools/rra-write.c)
target_link_libraries(rra-write PRIVATE sync_rra_push rra_write sync_rra rra rapi_ops rapi_session rapi_wire tool_creds support)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rra-write)
endif()

# The rra-write BINARY end to end: a fake RAPI server (port 19925) answers
# CeStartReplication and makes the stateful fake device dial the tool's RRA
# listener (port 19926), once per session.
if(SYNCD_BUILD_TESTS AND SYNCD_BUILD_DIAGNOSTICS)
add_executable(test_rra_write_tool rra/tests/test_rra_write_tool.c)
target_link_libraries(test_rra_write_tool PRIVATE rra_write Threads::Threads)
add_test(NAME rra_write_tool COMMAND test_rra_write_tool $<TARGET_FILE:rra-write>)
endif()

# --- pim: native decoders for Pocket Outlook records (Contact, Appointment,
# Task) into vCard 3.0 / iCalendar 2.0. Pure functions over payload bytes;
# links only `support`. See docs/design/RRA_PIM_READ.md.
add_library(pim STATIC
    pim/pim_buf.c
    pim/pim_time.c
    pim/pim_zone.c
    pim/pim_record.c
    pim/pim_recurrence.c
    pim/pim.c
    pim/pim_contact.c
    pim/pim_appointment.c
    pim/pim_task.c
    pim/pim_text.c
    pim/pim_encode.c
)
target_link_libraries(pim PUBLIC support)
target_include_directories(pim PUBLIC pim)

# --- canon: PROVISIONAL stand-in for the canonical store (flat files). To be
# replaced by the store from the API/store design; links only `support`.
add_library(canon STATIC
    canon/canon_store.c
)
target_link_libraries(canon PUBLIC support)
target_include_directories(canon PUBLIC canon)

# --- sync_pim: the one place raw capture store, pim decoders and canonical
# store meet (decode a captured object, then store it). No RAPI.
add_library(sync_pim STATIC
    sync/pim_ingest.c
)
target_link_libraries(sync_pim PUBLIC rra pim canon)
target_include_directories(sync_pim PUBLIC sync)

# pim / canon tests. Hardware-free and socket-free. Inputs are SYNTHETIC
# records built in the tests from librra's documented layout (and, where
# noted, bytes produced by librra-0.14's own writers); none are device captures.
if(SYNCD_BUILD_TESTS)
foreach(PIM_TEST pim_buf pim_time pim_record pim_recurrence pim_contact pim_appointment pim_task pim_robustness
        pim_text pim_encode)
    add_executable(test_${PIM_TEST} pim/tests/test_${PIM_TEST}.c)
    target_link_libraries(test_${PIM_TEST} PRIVATE pim)
    add_test(NAME ${PIM_TEST} COMMAND test_${PIM_TEST})
endforeach()

add_executable(test_canon_store canon/tests/test_canon_store.c)
target_link_libraries(test_canon_store PRIVATE canon)
add_test(NAME canon_store COMMAND test_canon_store)

add_executable(test_pim_ingest sync/tests/test_pim_ingest.c)
target_link_libraries(test_pim_ingest PRIVATE sync_pim)
add_test(NAME pim_ingest COMMAND test_pim_ingest)

# Real Jornada 720 records (pim/tests/device_fixtures.inc), checked against the
# SHA-256 and the decoder output of the 2026-12-19 hardware run.
add_executable(test_pim_device sync/tests/test_pim_device.c)
target_link_libraries(test_pim_device PRIVATE sync_pim)
add_test(NAME pim_device COMMAND test_pim_device)

# Decoupling guard: pim/ and canon/ must stay free of RRA and RAPI includes.
add_test(NAME pim_canon_decoupled
    COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_pim_decoupled.cmake)
endif()

# rra-pim-decode: offline decode of captured PIM objects (never contacts the device).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(rra-pim-decode pim/tools/rra-pim-decode.c)
target_link_libraries(rra-pim-decode PRIVATE sync_pim)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} rra-pim-decode)
endif()

# rra-pull gains --canon / PIM --describe and saves the device time zone.
if(SYNCD_BUILD_DIAGNOSTICS)
    target_link_libraries(rra-pull PRIVATE sync_pim)
endif()

# --- store: the canonical store (docs/design/SYNCD_API_AND_STORE_DESIGN.md section 4).
# SQLite index + content-addressed blob files. Links only `support`, the
# in-tree SHA-256 and SQLite; nothing outside store/ includes sqlite3.h.
# Needs: apt install libsqlite3-dev
find_package(PkgConfig REQUIRED)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
add_library(syncd_store STATIC
    store/syncd_store.c
    rra/store/rra_sha256.c
)
target_link_libraries(syncd_store PUBLIC support PkgConfig::SQLITE3 Threads::Threads)
target_include_directories(syncd_store PUBLIC store)

if(SYNCD_BUILD_TESTS)
add_executable(test_syncd_store store/tests/test_syncd_store.c)
target_link_libraries(test_syncd_store PRIVATE syncd_store)
add_test(NAME syncd_store COMMAND test_syncd_store)
endif()

# --- api: Syncd's public API (docs/design/SYNCD_API_AND_STORE_DESIGN.md sections 5-7,
# docs/SYNCD_API.md).
# syncd_json    in-tree JSON reader/writer, libc only (shared with the client library)
# syncd_api     API core (one function table, permissions, events), the JSON-RPC
#               unix-socket front end, and the runtime glue syncd/main.c calls
# syncd-client  C client library (libc only) + the syncd-api command-line tool
add_library(syncd_json STATIC api/sjson.c)
target_include_directories(syncd_json PUBLIC api)

add_library(syncd_api STATIC
    api/api_config.c
    api/api_core.c
    api/api_server.c
    api/api_runtime.c
)
target_link_libraries(syncd_api PUBLIC syncd_store syncd_json sync_prefs session_directory identity support Threads::Threads)
target_include_directories(syncd_api PUBLIC api)

add_library(syncd-client STATIC client/syncd_client.c client/syncd_client_device.c api/sjson.c)
target_include_directories(syncd-client PUBLIC client)
set_target_properties(syncd-client PROPERTIES PUBLIC_HEADER client/syncd_client.h)

add_executable(syncd-api client/tools/syncd-api.c)
target_link_libraries(syncd-api PRIVATE syncd-client)

if(SYNCD_BUILD_EXAMPLES)
add_executable(example-list-contacts client/examples/list-contacts.c)
target_link_libraries(example-list-contacts PRIVATE syncd-client)
add_executable(example-copy-file client/examples/copy-file.c)
target_link_libraries(example-copy-file PRIVATE syncd-client)
endif()

if(SYNCD_BUILD_TESTS)
add_executable(test_sjson api/tests/test_sjson.c)
target_link_libraries(test_sjson PRIVATE syncd_json)
add_test(NAME sjson COMMAND test_sjson)

add_executable(test_api api/tests/test_api.c)
target_link_libraries(test_api PRIVATE syncd_api syncd-client Threads::Threads)
add_test(NAME api COMMAND test_api)
endif()

install(TARGETS syncd-api DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT core)
# libsyncd-client is the one public library. Static on purpose: its structs are
# still growing, so there is no shared-library ABI to promise yet.
install(TARGETS syncd-client
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT development
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT development)
configure_file(client/syncd-client.pc.in ${CMAKE_CURRENT_BINARY_DIR}/syncd-client.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/syncd-client.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig COMPONENT development)
install(DIRECTORY client/examples/ DESTINATION ${CMAKE_INSTALL_DOCDIR}-client/examples COMPONENT development
    FILES_MATCHING PATTERN "*.c" PATTERN "*.py")

# syncd serves the public API and owns the canonical store.
target_link_libraries(syncd PRIVATE syncd_api)

# syncd-store-import: rra-pull capture directory -> canonical store (a tool, so
# it may link both the capture reader in rra and the store).
if(SYNCD_BUILD_DIAGNOSTICS)
add_executable(syncd-store-import store/tools/syncd-store-import.c)
target_link_libraries(syncd-store-import PRIVATE syncd_store rra)
syncd_install_diagnostics(${CMAKE_INSTALL_BINDIR} syncd-store-import)
if(SYNCD_BUILD_TESTS)
add_executable(test_store_import store/tests/test_store_import.c)
target_link_libraries(test_store_import PRIVATE syncd_store rra)
add_test(NAME store_import COMMAND test_store_import $<TARGET_FILE:syncd-store-import>)
endif()
endif()

# syncd-store: check (integrity, blobs, lengths) and back up the canonical store
add_executable(syncd-store store/tools/syncd-store.c)
target_link_libraries(syncd-store PRIVATE syncd_store)
install(TARGETS syncd-store DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT core)

# --- sync engine (docs/architecture/SYNC_ENGINE.md): one replication run for one device.
# sync_codec    the only place the engine calls codecs (File both ways, PIM
#               decode; the PIM encoders plug in here)
# sync_engine   RRA read -> store, checkpoint, THEN acknowledge, then push the
#               store's pending host changes. Knows no RAPI: sessions come from
#               a runner, so the tests drive it with the stateful fake device.
add_library(sync_engine STATIC
    sync/file_mirror.c
    sync/sync_codec.c
    sync/sync_engine.c
)
target_link_libraries(sync_engine PUBLIC rra_write rra pim syncd_store sync_prefs)
target_include_directories(sync_engine PUBLIC sync)

if(SYNCD_BUILD_TESTS)
add_executable(test_sync_engine sync/tests/test_sync_engine.c)
target_link_libraries(test_sync_engine PRIVATE sync_engine Threads::Threads)
add_test(NAME sync_engine COMMAND test_sync_engine)
endif()

# sync_service  runs the engine inside syncd: automatic on "ready", on request
#               through API methods sync.run / sync.status, events sync.*.
# operations    the job manager: operation.*, one job per device at a time
# session_service  session.* and the events session.*, network.changed
# device_api*   device.* and partnership.*: RAPI work as operations
# device_ops    API method cli.run: the daemon runs a vetted housekeeping
#               command so `syncd <command>` needs no sudo.
add_library(sync_service STATIC
    syncd/operations.c
    syncd/sync_service.c
    syncd/device_ops.c
    syncd/session_service.c
    syncd/device_api.c
    syncd/device_api_files.c
    syncd/device_api_registry.c
    syncd/device_api_databases.c
    syncd/device_api_system.c
    syncd/device_api_partnership.c
    syncd/device_api_companion.c
    syncd/device_app.c
)
target_link_libraries(sync_service PUBLIC companion_server)
target_compile_definitions(sync_service PRIVATE
    SYNCD_COMPANION_DIR="${CMAKE_INSTALL_FULL_DATADIR}/syncd/companion")
target_link_libraries(sync_service PUBLIC sync_engine sync_rra_push syncd_api session_directory identity partnership sync_prefs
    connectivity_manager connectivity_network rapi_ops rapi_session rapi_wire support Threads::Threads m)
target_link_libraries(syncd PRIVATE sync_service sync_engine sync_rra_push rra_write sync_rra rra pim syncd-client)

if(SYNCD_BUILD_TESTS)
add_executable(test_sync_service syncd/tests/test_sync_service.c)
target_link_libraries(test_sync_service PRIVATE sync_service syncd-client Threads::Threads)
add_test(NAME sync_service COMMAND test_sync_service)

# every device.*, partnership.*, session.* and operation.* method against a
# stateful fake device on loopback port 19950
add_executable(test_device_api syncd/tests/test_device_api.c)
target_link_libraries(test_device_api PRIVATE sync_service syncd-client Threads::Threads)
add_test(NAME device_api COMMAND test_device_api)
endif()

# --- dav: the embedded CalDAV / CardDAV server (docs/SYNCD_DAV.md, design
# section 8.3). A front end over the canonical store: in-tree HTTP and XML
# written for the request set DAV clients send, PBKDF2 passwords on the
# in-tree SHA-256. No new dependency.
# syncd_dav          the server library: links only the store (+ support, pthreads)
# syncd_dav_runtime  the glue syncd/main.c calls: reads [services.dav], serves the
#                    daemon's store, forwards changes as API events
# syncd-dav-passwd   manages /etc/syncd/dav-users
# syncd-dav-serve    test tool: the DAV server on a store directory, no daemon
add_library(syncd_dav STATIC
    dav/dav_xml.c
    dav/dav_http.c
    dav/dav_auth.c
    dav/dav_ical.c
    dav/dav_config.c
    dav/dav_server.c
)
target_link_libraries(syncd_dav PUBLIC syncd_store support Threads::Threads)
target_include_directories(syncd_dav PUBLIC dav)

add_library(syncd_dav_runtime STATIC dav/dav_runtime.c)
target_link_libraries(syncd_dav_runtime PUBLIC syncd_dav syncd_api)

add_executable(syncd-dav-passwd dav/tools/syncd-dav-passwd.c)
target_link_libraries(syncd-dav-passwd PRIVATE syncd_dav)
if(SYNCD_BUILD_TESTS)
add_executable(syncd-dav-serve dav/tools/syncd-dav-serve.c)
target_link_libraries(syncd-dav-serve PRIVATE syncd_dav)
endif()
install(TARGETS syncd-dav-passwd DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT core)

if(SYNCD_BUILD_TESTS)
foreach(DAV_TEST dav_xml dav_auth dav_ical dav_http dav_server)
    add_executable(test_${DAV_TEST} dav/tests/test_${DAV_TEST}.c)
    target_link_libraries(test_${DAV_TEST} PRIVATE syncd_dav)
    add_test(NAME ${DAV_TEST} COMMAND test_${DAV_TEST})
endforeach()

# The DAV library must stay a front end over the store: no RRA, RAPI, codec or API include.
add_test(NAME dav_decoupled
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -P ${CMAKE_SOURCE_DIR}/cmake/check_dav_decoupled.cmake)
endif()

# syncd serves DAV when [services.dav] enabled = true.
target_link_libraries(syncd PRIVATE syncd_dav_runtime)

# Taskbar companion on the handheld: its host-side server (off unless
# [services.companion] enabled = true). The device EXE is under companion/.
add_library(companion_server STATIC syncd/companion_server.c)
target_link_libraries(companion_server PUBLIC syncd_api sync_prefs identity support Threads::Threads)
target_include_directories(companion_server PUBLIC syncd)
target_link_libraries(syncd PRIVATE companion_server)

# The built device programs, one directory per CPU (companion/build.sh).
# `syncd companion install` picks the one that matches the device.
file(GLOB SYNCD_COMPANION_BINARIES companion/prebuilt/*/synccomp.exe)
foreach(exe IN LISTS SYNCD_COMPANION_BINARIES)
    get_filename_component(arch_dir ${exe} DIRECTORY)
    get_filename_component(arch ${arch_dir} NAME)
    install(FILES ${exe} DESTINATION ${CMAKE_INSTALL_DATADIR}/syncd/companion/${arch} COMPONENT core)
endforeach()
if(NOT SYNCD_COMPANION_BINARIES)
    message(STATUS "Companion program not built: run companion/build.sh to include it")
endif()

if(SYNCD_BUILD_TESTS)
add_executable(test_device_app syncd/tests/test_device_app.c syncd/device_app.c)
target_include_directories(test_device_app PRIVATE rapi/ops rapi/session rapi/wire transport/auth)
add_test(NAME device_app COMMAND test_device_app)
endif()

# `cmake --build <dir> --target companion-device` builds the Windows CE EXE.
# Never part of the default build: it needs cegcc.
set(SYNCD_CEGCC "" CACHE PATH "cegcc prefix for the device companion")
if(SYNCD_CEGCC)
    add_custom_target(companion-device
        COMMAND make -C ${CMAKE_SOURCE_DIR}/companion CEGCC=${SYNCD_CEGCC} BUILD=${CMAKE_BINARY_DIR}/companion)
endif()

# --- PIM writes: the scratch-record self-test (create / read back / ack /
# update / read back / delete one Contact, Appointment or Task of its own),
# built on the RRA write self-test. See docs/architecture/PIM.md.
add_library(sync_pim_write STATIC
    sync/pim_selftest.c
)
target_link_libraries(sync_pim_write PUBLIC pim rra_write)

if(SYNCD_BUILD_TESTS)
add_executable(test_pim_selftest sync/tests/test_pim_selftest.c)   # socketpairs, no ports
target_link_libraries(test_pim_selftest PRIVATE sync_pim_write Threads::Threads)
add_test(NAME pim_selftest COMMAND test_pim_selftest)
endif()
# rra-write gains the `pim-selftest` command.
if(SYNCD_BUILD_DIAGNOSTICS)
    target_link_libraries(rra-write PRIVATE sync_pim_write)
endif()

# Every command-line tool reports the one product version. Tools a build option
# leaves out are skipped.
if(SYNCD_BUILD_TESTS)
foreach(VERSION_TOOL syncd syncd-api syncd-store syncd-store-import syncd-dav-passwd syncd-dav-serve syncd-netctl
        rapi-probe rapi-get-version rapi-cedb rapi-reg rapi-sys rapi-invoke rapi-fuse rra-pull rra-write rra-pim-decode)
    if(TARGET ${VERSION_TOOL})
        add_test(NAME version_${VERSION_TOOL} COMMAND ${VERSION_TOOL} --version)
        set_tests_properties(version_${VERSION_TOOL} PROPERTIES
            PASS_REGULAR_EXPRESSION "^${VERSION_TOOL} ${PROJECT_VERSION}\n$")
    endif()
endforeach()
endif()

# The suites do real work inside assert(), so an NDEBUG build type (Release,
# RelWithDebInfo) must not reach them.
if(SYNCD_BUILD_TESTS)
    get_property(SYNCD_TARGETS DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(TARGET_NAME ${SYNCD_TARGETS})
        if(TARGET_NAME MATCHES "^test_")
            target_compile_options(${TARGET_NAME} PRIVATE -UNDEBUG)
        endif()
    endforeach()
endif()
