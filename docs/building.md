# Building

PS5 release builds of this fork are produced in a container. That is the build to use. A host install of the payload SDK is a fallback.

## Container

Requires Docker with BuildKit (`docker buildx`). The [build workflow](../.github/workflows/build-release.yml) runs the same command on `ubuntu-24.04`.

```sh
docker buildx build --output type=local,dest=dist .
```

`dist/` receives:

- `voidshell.elf`, the daemon payload
- `index.html`, the dashboard with compiled Tailwind and the Preact bundle inlined
- `SHA256SUMS`

Git `v*` tags are the single source of truth for `VOIDSHELL_SEMVER` (via `scripts/resolve-version.sh`, MinVer-style). On a tag push (`vMAJOR.MINOR.PATCH[-prerelease]`, for example `v1.2.0`), CI stamps that SemVer into `voidshell.elf` and publishes the three files as a GitHub release (tags containing `-rc.` are marked prerelease). On untagged commits, CI and local host `make` builds derive a prerelease SemVer from the nearest reachable `v*` tag (for example `1.2.1-alpha.0.3` three commits past `v1.2.0`). Because `.dockerignore` excludes `.git/`, pass `--build-arg VOIDSHELL_SEMVER="$(./scripts/resolve-version.sh)"` to stamp a local container build; an unstamped container build falls back to `0.0.0-dev` from `src/types.h`. `"version"` stays frozen at `V1.1`. Do not manually bump `src/types.h` or `ui/package.json` for releases.

The image downloads [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) `v0.45` and checks `SDK_SHA256` before unpacking it to `/opt/ps5-payload-sdk`. The ELF stage is Ubuntu 24.04 with `clang-18` and `lld-18`. The UI stage is `oven/bun` and fails the build if `cdn.tailwindcss.com` remains in `index.html`.

## PS5 SDK on the host

With [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) installed:

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make
cd ui && bun install --frozen-lockfile && bun run build
```

`make` writes `build/voidshell.elf`. The UI build writes `www/index.html`. `./deploy.sh <ps5-ip>` builds both and sends the ELF to port 9021. Copy `www/index.html` to `/data/voidshell/www/index.html` separately.

## Tests

Host C tests do not need the payload SDK:

```sh
make test
```

That target builds `tests/c` with `-Wall -Wextra -Werror -fsanitize=address,undefined` and runs the utils, config, logging, and HTTP helper checks.

Dashboard checks:

```sh
cd ui
bun install --frozen-lockfile
bunx tsc --noEmit
bun test
bun run build
```

`python3 test_fixes.py` checks the C and UI sources, the built `www/index.html`, and a mock of the REST and PKG protocol.
