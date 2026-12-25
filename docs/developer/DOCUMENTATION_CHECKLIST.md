# Release documentation checklist

Go through this before a release, and the matching lines with every change that a user or developer can see.

## True

- [ ] Every "verified" on any page has a row in [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md). A self-test on a PC is
  not hardware verification.
- [ ] [../KNOWN_LIMITATIONS.md](../KNOWN_LIMITATIONS.md) and [../SYNCE_COMPATIBILITY.md](../SYNCE_COMPATIBILITY.md) agree with the matrix.
- [ ] No page promises cancelling, progress in percent, or state kept over a restart unless the code does it.
- [ ] Nothing says "not yet", "coming" or "planned" about something that now exists.

## Matches the program

- [ ] [../COMMANDS.md](../COMMANDS.md): every installed program is listed, and its commands match its usage text.
- [ ] [../CONFIGURATION.md](../CONFIGURATION.md) and `syncd.conf.example`: every key the parsers accept, with the real default.
- [ ] [../SYNCD_API.md](../SYNCD_API.md): methods and roles match `syncd-api call syncd.describe`; topics match its `topics`.
- [ ] [CLIENT_LIBRARY.md](CLIENT_LIBRARY.md): functions match `client/syncd_client.h`, and the examples compile.
- [ ] [../INSTALL.md](../INSTALL.md): packages, paths and the installed files match `cmake --install`.
- [ ] Versions: product version, API version and `SYNCD_CLIENT_API_MAJOR` are the released ones.

## Readable

- [ ] User pages contain no development phases, milestones or work-package names.
- [ ] One subject is explained on one page. Others link to it.
- [ ] Every relative link works, and every `docs/...` path in a source comment exists.
- [ ] A new page is listed in [../README.md](../README.md).

## In the archive

- [ ] `LICENSE`, `THIRD_PARTY_NOTICES.md`, `CHANGELOG.md` and the release notes are there and carry the release version.
- [ ] No personal data in logs, examples and test files.
