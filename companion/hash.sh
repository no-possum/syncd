#!/bin/bash
# One hash over everything the companion is built from.
cd "$(dirname "$0")" || exit 1
cat src/synccomp.c src/resource.h synccomp.rc res/*.ico | sha256sum | cut -d' ' -f1
