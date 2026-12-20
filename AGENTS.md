# VoidShell

PS5 homebrew daemon (`voidshell.elf`) plus a Bun/Preact dashboard. REST is port 7007. PKG helper is port 9200. Payload inject uses elfldr on port 9021.

- Layout: `src/` C daemon, `ui/` dashboard, `tests/c/` host tests, `docs/`.
- `GET /api/version` and `GET /api/stats` keep the frozen, deprecated `"version":"V1.1"` and report the canonical public SemVer as `semver`. Never bump or remove `"version"`. Git `vX.Y.Z` tags (from `v1.2.0`) are the single source of truth for `VOIDSHELL_SEMVER` via `scripts/resolve-version.sh`; keep `src/types.h` at `"0.0.0-dev"` and `ui/package.json` at `"0.0.0"`. See `.cursor/rules/versioning.mdc`.
- Companion also depends on `/api/stats` (`running_app`, `firmware`, `semver`), `/api/library`, `POST /api/launch`, `POST /api/rescan`, `GET /api/processes`, `POST /api/kill` with `X-VoidShell-Request: 1`, and `/data/voidshell/voidshell.pid`. A new copy stops a running VoidShell, binds port 7007, then writes that pid file.
- Warnings are errors (`-Wall -Wextra -Werror`). SQLite stays on its own compile line.
- The supported build is `docker buildx build --output type=local,dest=dist .`.
- `make test` runs the host C suite under ASan and UBSan. UI checks: `bunx tsc --noEmit`, `bun test`, `bun run build`. Protocol checks: `python3 test_fixes.py`.
- Workflow rules: `.cursor/rules/feature-workflow.mdc`. Versioning: `.cursor/rules/versioning.mdc`. C daemon rules: `.cursor/rules/c-daemon-safety.mdc`. README style: `.cursor/rules/readme-style.mdc`.
