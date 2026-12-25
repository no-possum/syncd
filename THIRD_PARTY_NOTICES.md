# Third-party notices

Syncd is MIT licensed (see `LICENSE`). It is a new implementation of the
protocols the SynCE project worked out, and parts of it follow SynCE's own
source closely enough that the notices of the packages below are kept here.
Keep this file with every source or binary distribution.

`docs/design/PROVENANCE.md` lists, component by component, what was used and how.

## SynCE: synce-core (librapi2, libsynce, the device manager and its scripts)

<https://sourceforge.net/projects/synce/>. Used for the RAPI wire format and
operations (`rapi/`), the DCCM control connection and password codec
(`transport/`), the serial handshake, and the udev rule
(`udev/85-syncd.rules.in`), whose match lines are adapted from
`85-synce.rules.in`. Expected bytes in `rapi/tests/test_cedb_write_ops.c` were
produced by running its record marshaller.

```
Copyright (c) 2002-2003 David Eriksson <twogood@users.sourceforge.net>
Copyright (c) 2007-2011 Mark Ellis <mark_ellis@users.sourceforge.net>

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

```

## SynCE: librra 0.14

<https://sourceforge.net/projects/synce/>. Used for the RRA protocol messages
(`rra/`), the PIM record layout, property identifiers and recurrence layout
(`pim/`), and the partnership registry sequences (`sync/partnership.c`).
Expected bytes in `pim/tests/librra_golden.inc` and
`rra/tests/test_rra_write_wire.c` were produced by running its code.

```
Copyright (c) 2002 David Eriksson <twogood@users.sourceforge.net>

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

```

## Libraries linked at build time

Not included in this source tree; a binary distribution links against them.

- **libfuse 3** (`rapi-fuse` only): LGPL-2.1, used as a shared library.
- **SQLite**: public domain.

## Names

HP and Jornada are trademarks of HP; Windows, Windows CE and ActiveSync are
trademarks of Microsoft. Syncd is not affiliated with either, nor with the
SynCE project.
