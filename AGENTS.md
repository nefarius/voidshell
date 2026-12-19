# VoidShell

PS5 homebrew daemon (`voidshell.elf`) plus a Bun/Preact dashboard. REST is port 7007. PKG helper is port 9200. Payload inject uses elfldr on port 9021.

- Layout: `src/` C daemon, `ui/` dashboard, `tests/c/` host tests, `docs/`.
- `GET /api/version` keeps `"version":"V1.1"` and reports the fork SemVer as `semver`. Do not change that contract: PS5LM.Companion keys off it.
- Companion also depends on `/api/stats` (`running_app`, `firmware`), `/api/library`, `POST /api/launch`, `POST /api/rescan`, `GET /api/processes`, `POST /api/kill` with `X-VoidShell-Request: 1`, and `/data/voidshell/voidshell.pid`.
- Warnings are errors (`-Wall -Wextra -Werror`). SQLite stays on its own compile line.
- The supported build is `docker buildx build --output type=local,dest=dist .`.
- `make test` runs the host C suite under ASan and UBSan. UI checks: `bunx tsc --noEmit`, `bun test`, `bun run build`. Protocol checks: `python3 test_fixes.py`.
- Workflow rules: `.cursor/rules/feature-workflow.mdc`. C daemon rules: `.cursor/rules/c-daemon-safety.mdc`. README style: `.cursor/rules/readme-style.mdc`.
