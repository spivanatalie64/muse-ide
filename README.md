# muse-ide

Muse IDE -- Natalie's local IDE for Muse. Native rewrite of the two Python
servers that shipped in Muse IDE 1.3.0.

| old (Python) | new (native) | language | port |
|---|---|---|---|
| `/opt/muse-ide/ide/server.py` | `c/muse-server` | C11, libc + pthreads, no deps | 4747 |
| `/opt/muse-ide/ide/terminal-server.py` | `terminal/target/release/muse-terminal` | Rust, std only, no crates | 4748 |

The IDE page (`static/`) is unchanged and served by `muse-server` exactly like
before. Same bind (`127.0.0.1`), same routes, same JSON contract, same root
(`~/muse-code`).

## Build

```sh
make            # c/muse-server + terminal/target/release/muse-terminal
make test       # tests/smoke.sh (see below)
```

`cc` (gcc/clang) and `cargo` are the only build requirements. The Rust crate
has zero dependencies and builds `--offline`.

## Run

```sh
c/muse-server                            # 127.0.0.1:4747, root ~/muse-code
terminal/target/release/muse-terminal    # 127.0.0.1:4748
```

Both accept `--port N` (and `MUSE_IDE_PORT` / `MUSE_TERM_PORT`) -- that exists
for smoke tests so they don't fight the live servers for 4747/4748.

Second start on a port that is already taken: one line on stderr
(`... is already in use -- Muse IDE is already running, not starting a second
copy.`) and exit 0. No traceback.

## Layout

- `c/muse-server.c` -- HTTP API, opencode proxy, file ops, grep/git/shell
- `c/json.c` / `c/json.h` -- the JSON parser/writer (no library)
- `terminal/src/` -- websocket (handshake, frame codec, SHA-1, base64), PTY,
  session logic, all `std`
- `terminal/src/bin/muse-terminal-test.rs` -- websocket PTY test client
- `terminal/src/bin/muse-mock-opencode.rs` -- mock `opencode serve` on :4096
- `tests/smoke.sh` -- end-to-end tests in a throwaway HOME
- `install.sh` -- installs the two binaries into `/opt/muse-ide/ide/` (root)

## API contract

Everything `static/index.html` calls is implemented on both servers:

- `GET /`, `/index.html`, `/vendor/*`
- `GET /api/list`, `/api/file`, `/api/opencode-health`, `/api/search`, `/api/git`
- `POST /api/save`, `/api/create`, `/api/delete`, `/api/run`, `/api/log`,
  `/api/opencode/start`, `/api/chat/send`
- terminal websocket on 4748: `{"type":"input"|"resize"|"restart"}` in, binary
  frames out, text notices for shell exit/restart; Origin gate allows only
  `127.0.0.1:4747` and `localhost:4747`

JSON output is compact (no spaces after `:` / `,`); the parsed objects are
identical to what the Python server produced. Raw file responses (`/` and
`/vendor/*`) are byte-identical.

## Still to do outside this repo

- `install.sh` (or `sudo make install`) puts the binaries next to `static/` in
  `/opt/muse-ide/ide/`. The old `.py` files are left in place.
- Electron `main.js` (inside `/opt/muse-ide/resources/app.asar` and the
  `muse-code/electron-app` build tree) still spawns
  `python3 server.py` / `python3 terminal-server.py`. It needs to spawn
  `/opt/muse-ide/ide/muse-server` and `/opt/muse-ide/ide/muse-terminal`
  instead. That file lives in the AppImage/asar and needs root to replace.
