# Muse IDE native servers: C HTTP server + Rust terminal server.
# No dependencies to install -- cc + cargo, both already on the box.

CC ?= cc
CARGO ?= cargo

all: c/muse-server terminal/target/release/muse-terminal

c/muse-server: c/muse-server.c c/json.c c/json.h
	$(MAKE) -C c

terminal/target/release/muse-terminal: terminal/Cargo.toml $(wildcard terminal/src/*.rs) $(wildcard terminal/src/bin/*.rs)
	$(CARGO) build --release --offline --manifest-path terminal/Cargo.toml

# Same build without --offline, for a fresh clone on a machine that is not this one.
test: all
	bash tests/smoke.sh

install: all
	bash install.sh

clean:
	$(MAKE) -C c clean
	$(CARGO) clean --manifest-path terminal/Cargo.toml

.PHONY: all test install clean
