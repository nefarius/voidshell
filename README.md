# VoidShell

[![Build](https://github.com/nefarius/voidshell/actions/workflows/build-release.yml/badge.svg)](https://github.com/nefarius/voidshell/actions/workflows/build-release.yml)
[![Release](https://img.shields.io/github/v/release/nefarius/voidshell?include_prereleases)](https://github.com/nefarius/voidshell/releases)
[![License: MIT](https://img.shields.io/github/license/nefarius/voidshell)](LICENSE)

PS5 homebrew daemon for a jailbroken console. It serves a dashboard on port 7007, a PKG helper on port 9200, and writes `/data/voidshell/voidshell.pid`.

> **This is a fork.** [nefarius/voidshell](https://github.com/nefarius/voidshell) is a maintained edition of [amilarajans/voidshell](https://github.com/amilarajans/voidshell), which continues the VoidWhisper VoidShell lineage. Modified 2026.
>
> The fork exists to ship the behaviour [PS5LM.Companion](https://github.com/nefarius/PS5LM.Companion) needs on the maintainer's own consoles, including firmware that does not export `sceAppInstUtilAppInstallTitleDir`. Testing and the PS5 release payloads are the scope of this tree.
>
> Problems with this edition belong in [this repository's issues](https://github.com/nefarius/voidshell/issues). Do not ask the upstream project or its maintainers for support.

## What this edition adds

On top of upstream V1.1:

- Runtime resolve of `sceAppInstUtilAppInstallTitleDir`, so a missing export does not stop the payload from starting.
- `GET /api/stats` reports `running_app`, `firmware`, and `semver`. `GET /api/version` keeps the frozen, deprecated `"version":"V1.1"` and reports the public SemVer as `semver`.
- `GET /api/processes` and `POST /api/kill` (pid as plain text, `X-VoidShell-Request: 1`).
- PKG uploads listen on port 9200. Payload inject talks to elfldr on port 9021.
- The dashboard is a single HTML file with Tailwind compiled in. There is no CDN dependency.
- Releases use standard SemVer tags from `v1.2.0` (`v1.2.0`, `v1.2.1`, `v2.0.0`; `-rc.N` for prereleases). Earlier fork tags used `v1.1.1-nefarius.N`. The supported build is the container.
- A new `voidshell.elf` stops a running copy, binds port 7007, then writes `/data/voidshell/voidshell.pid`. A copy that cannot bind the port exits without replacing that file.

## Support scope

- Jailbroken PS5 with an ELF loader on port 9021.
- Dashboard: `http://<ps5-ip>:7007`. PKG helper: port 9200.
- [PS5LM.Companion](https://github.com/nefarius/PS5LM.Companion) uses `/api/version`, `/api/stats`, `/api/library`, `POST /api/launch`, `POST /api/rescan`, `GET /api/processes`, and `POST /api/kill`.
- The REST API has no authentication. Keep port 7007 on a trusted network.
- Not supported: exposing the console to an untrusted network, or treating `/api/kill`'s request header as a login.

## Install

Download `voidshell.elf` and `index.html` from [Releases](https://github.com/nefarius/voidshell/releases) and check them against `SHA256SUMS`.

With an ELF loader listening on port 9021:

```sh
nc -w 5 192.0.2.10 9021 < voidshell.elf
```

Copy `index.html` to `/data/voidshell/www/index.html`, then open `http://192.0.2.10:7007`.

[PS5LM.Companion](https://github.com/nefarius/PS5LM.Companion) can install and replace this build through `setup` and `update`.

## Build

The supported build is the container. It needs Docker with BuildKit and does not need a local copy of the payload SDK.

```sh
docker buildx build --output type=local,dest=dist .
```

`dist/` then contains `voidshell.elf`, `index.html`, and `SHA256SUMS`. Host SDK builds and the test commands are in [docs/building.md](docs/building.md).

## Configuration and API

Config path: `/data/voidshell/config.ini`. Working directories: `/data/voidshell/{www,logs,payloads,history}`.

REST lives on port 7007. PKG upload, list, install, and delete live on port 9200. The endpoint list is in [docs/api.md](docs/api.md).

## Reporting problems

File issues with this edition at [nefarius/voidshell](https://github.com/nefarius/voidshell/issues). Maintenance follows the maintainer's own use, including the PS5LM fleet. The tracker is the place for defects in this tree. It is not a general help desk, and there is no support commitment.

Leave [amilarajans/voidshell](https://github.com/amilarajans/voidshell/issues) alone unless you reproduced the problem on an unmodified upstream build.

## Credits and licence

VoidShell comes from the VoidWhisper design and the [amilarajans/voidshell](https://github.com/amilarajans/voidshell) sources. The console build uses [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk). This fork is maintained by [Benjamin Höglinger-Stelzer](https://github.com/nefarius).

Licensed under the [MIT License](LICENSE).

PlayStation and PS5 are trademarks of Sony Interactive Entertainment. This project is not affiliated with Sony.
