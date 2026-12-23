# Notice

## Origin

CokacRemote is a modified version of **TailRemote**
(<https://github.com/LewisOrton/tailremote>), created by Lewis Orton and the
TailRemote contributors and released under the GNU Affero General Public License,
version 3. The complete upstream commit history, with its authorship, is preserved
in this repository's version control history. The fork was taken from upstream
commit `fcf3144` (TailRemote v2.3.1).

    TailRemote      Copyright (C) Lewis Orton and TailRemote Contributors
    CokacRemote     Copyright (C) 2026 CokacRemote Contributors (modifications)

CokacRemote is not the official TailRemote, and is not affiliated with or endorsed
by its author. "TailRemote" is used here only to state where this work comes from.
TailRTC, TailHTTP and TailOpus are the names of upstream components that this fork
still contains.

## Modifications

This work was modified from TailRemote starting on **19 December 2026**. In summary:

- A remote password is required before any remote screen, input, clipboard or file
  access (`shared/auth/`, the three hosts, and the web viewer).
- Direct Network (LAN / VPN) mode is disabled and its tab is hidden.
- Automatic updates are disabled; the hosts contact no update server.
- Locale packs are served by the host instead of a content delivery network.
- The program was renamed (name, command, identifiers, icon) and its links point at
  this repository.
- Upstream's marketing pages, translated READMEs, artwork, funding file and
  issue/pull-request automation were removed.

The exact changes are the commits after `fcf3144` in this repository, and are
summarized in [CHANGELOG.md](CHANGELOG.md).

The modified program has been checked by its maintainer on macOS only. The Windows
and Linux hosts carry the same modifications but have not been verified.

## License

This program is free software: you can redistribute it and/or modify it under the
terms of the GNU Affero General Public License as published by the Free Software
Foundation, version 3 of the License.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU Affero General Public License for more details.

The full license text is in [LICENSE](LICENSE). Notices for third-party code are in
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

## Source code

The complete corresponding source of this version is this repository:
<https://github.com/kstost/cokactail>.

This unofficial Windows build is modified further. Its complete source is in the
`windows-2.4` branch of <https://github.com/neverlikekami/cokactail>, with a tag for
each release.

The optional macOS viewer app, CokacRemote Viewer, is a separate program with its
own repository and the same license: <https://github.com/kstost/cokactail-viewer>.

Section 13 of the license applies to this program: if you run a modified version
and let others interact with it over a network, you must offer those users the
corresponding source of your version. The connection screen of the web viewer
carries a "Source code" link for that purpose (`web/index.html`). If you modify
CokacRemote, point that link at the source of your own version.
