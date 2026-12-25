# SPDX-License-Identifier: MIT
# Fails if the DAV server library starts depending on RRA, RAPI, the PIM codecs
# or the API. dav/ is a front end over the canonical store: "HTTP in, store
# calls out". The only RRA-tree header it may use is the shared SHA-256
# (rra_sha256.h, as the store does). dav/dav_runtime.c is the daemon glue and
# is the one file allowed to include the API.
file(GLOB_RECURSE SOURCES "${SOURCE_DIR}/dav/*.c" "${SOURCE_DIR}/dav/*.h")
set(OFFENDERS "")
foreach(SRC ${SOURCES})
    if(SRC MATCHES "/dav/dav_runtime\\.c$")
        continue()
    endif()
    file(STRINGS "${SRC}" HITS REGEX "#[ \t]*include[ \t]*[\"<]([^\">]*/)?(rra_[a-z0-9_]+|rapi[a-z0-9_]*|[a-z0-9_]+_ops|pim[a-z0-9_]*|canon_store|api_[a-z0-9_]+|sqlite3)\\.h[\">]")
    foreach(HIT ${HITS})
        if(NOT HIT MATCHES "rra_sha256\\.h")
            list(APPEND OFFENDERS "${SRC}: ${HIT}")
        endif()
    endforeach()
endforeach()
if(OFFENDERS)
    string(REPLACE ";" "\n  " TEXT "${OFFENDERS}")
    message(FATAL_ERROR "dav/ must only depend on the store, support and libc:\n  ${TEXT}")
endif()
list(LENGTH SOURCES COUNT)
message(STATUS "dav/ is free of RRA/RAPI/codec/API includes (${COUNT} files checked)")
