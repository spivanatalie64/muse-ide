# muse-ide

Muse IDE -- Natalie's local IDE for Muse.

Native rewrite of the two Python servers that shipped in Muse IDE 1.3.0:

| old (Python)                   | new (native)              | language | port |
|--------------------------------|---------------------------|----------|------|
| `/opt/muse-ide/ide/server.py`          | `muse-server`   | C11 (no deps, pthreads) | 4747 |
| `/opt/muse-ide/ide/terminal-server.py` | `muse-terminal` | Rust (std only, no crates) | 4748 |

No Python on the hot path. The IDE page (`static/`) is unchanged and served by
`muse-server` exactly like before.

## Build

```sh
make            # builds both: c/muse-server and terminal/target/release/muse-terminal
```

## Run

```sh
c/muse-server                      # 127.0.0.1:4747, root ~/muse-code
terminal/target/release/muse-terminal   # 127.0.0.1:4748
```

## Layout

- `c/`        -- `muse-server.c`, `json.c/h`, `Makefile` (HTTP API, opencode proxy, file ops)
- `terminal/` -- Cargo project, `src/main.rs` (websocket <-> PTY bridge, std only)
- `tests/`    -- smoke tests for both
- `install.sh` -- installs binaries into `/opt/muse-ide/ide/` (needs root)
