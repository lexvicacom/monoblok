# monoblok

Signal conditioning, transformation, and routing in a NATS-native message processor.

https://monoblok.host/

>**monoblok speaks NATS.**
>
>Point existing publishers at it or have it subscribe to existing subjects. Declare the processing rules you need, and monoblok republishes clean, actionable subjects for subscribers.
>
> Fix noisy raw streams once, not in every subscriber.

## Rationale

It is not uncommon for systems to contain some _caretaker_ services that subscribe to ingress NATS subjects to clean up and republish a raw stream before the real business starts. This might include rounding, dedup, deadband, JSON demux, OHLC bars, threshold alerts and so on. High velocity or miniscule changes don't always have value downstream. monoblok lets you declare that tidying work once, leveraging efficient implementations of common tasks as rules at the broker, instead of writing _rounding logic_ N times in N services.

**Declare it once, as rules, at the edge.**

![monoblok round and squelch demo](./docs/monoblok-round-squelch-fixed.gif)


Rules live in [patchbay](./docs/patchbay.md), a small DSL which can be expressed as YAML, EDN or JSON. A walked example lives in [patchbay.edn](./patchbay.edn). You can also [write patchbay files as YAML](https://github.com/lexvicacom/monoblok/blob/main/examples/demo.yml). 

<a href="https://lexvicacom.github.io/monoblok/show-n-tell/moonwell_linkedin_demo.html" target="_blank" rel="noopener noreferrer">patchbay also lends itself well to help from coding assistants</a> with the portable [Patchbay authoring skill](docs/AGENTS_PATCHBAY.md) for Codex and Claude Code. [Download and installation instructions](https://lexvicacom.github.io/monoblok/docs/agents.html) work without a repository checkout. There is a fuller [patchbay guide](https://github.com/lexvicacom/monoblok/blob/main/docs/patchbay.md) and  [cheatsheet](https://github.com/lexvicacom/monoblok/blob/main/docs/patchbay-cheatsheet.md).


#### Common ways of running monoblok:
- **Tap into existing NATS:** monoblok subscribes to selected subjects on your NATS environment, treats them as private patchbay input, then emits back only the cleaned or derived subjects your rules choose.
- **Signal conditioning front door:** publishers send raw events to monoblok, monoblok cleans them, then forwards selected subjects to a  NATS cluster.
- **Standalone broker:** NATS clients connect directly to monoblok for lightweight NATS-core pub/sub with signal conditioning built in.

### Tiny and fast
monoblok is written in C with libuv and builds on Linux and macOS. It aims to be simple, lightweight and **fast**, even on entry level/shared hardware. Smoke tests and load checks are part of the build; dedicated benchmark helpers live in [scripts/](./scripts). The [saved benchmark runs](./bench-results) span up to **2-18 million msgs/sec** across a 2-core ARM VPS, an 8-core x86_64 VPS, and an Apple Silicon M4 Mac mini for simple publish and fan-out workloads. Treat those numbers as directional samples/trends and not capacity promises in the real world. See [running tests](#running-tests) for tests that exercise the router and parser without network.

### Read more
[tinyblok](https://github.com/lexvicacom/tinyblok) is an implementation for microcontrollers relaying cleaned sensor data into NATS.

See [Overview](./docs/overview.md), [Patchbay](./docs/patchbay.md), and the runnable files in [examples/](./examples/) to better get a feel. There's a [demo server](https://github.com/lexvicacom/monoblok/blob/main/docs/demo.md). Also, there's [the introductory blog post](https://alexjreid.dev/posts/monoblok/) [and friends](https://alexjreid.dev/tags/monoblok/).

## Run it

### Binary

```sh
curl -fsSL https://raw.githubusercontent.com/lexvicacom/monoblok/main/scripts/start.sh | bash
```
The [release helper](./scripts/start.sh) downloads the latest monoblok (macOS/Linux) and extracts it into the current directory. On startup it sends one HTTPS ping to `monoblok.host`, which logs the request IP, OS, CPU architecture, and requested release version. To skip the ping, use `MONOBLOK_NO_PING=1 bash` after the pipe.

To run the unpacked binary:

```sh
./monoblok-*/monoblok --port 14222 --patchbay ./monoblok-*/patchbay.edn
```

On Raspberry Pi, the helper selects `linux-aarch64` for a 64-bit OS and
`linux-armv6-gnueabihf` for a 32-bit OS, including Pi 1 and Pi Zero W.
The 32-bit binary targets ARMv6 hard-float Linux with glibc 2.36 or newer,
such as Raspberry Pi OS Bookworm or newer.

The standalone release tarballs require OpenSSL 3. Install it with
`brew install openssl@3` on macOS or your distribution's OpenSSL 3 runtime
package on Linux.

The directory contains runnable examples. Run the `.sh` files.

To add as a service on systemd Linux, run `scripts/install-systemd.sh`.

### Container

The multi-arch image includes OpenSSL 4.

```sh
docker run --rm -p 14222:14222 ghcr.io/lexvicacom/monoblok:latest --port 14222
```

### Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/monoblok --port 14222 --patchbay patchbay.edn
```

Requires CMake 3.22+, a compiler with C23 mode (GCC 11+ or current Apple Clang),
and system OpenSSL (1.1.1, 3.x or 4.x). Release tarballs are built against
OpenSSL 3 (macOS packaging uses Homebrew's `openssl@3`); CI also builds against
OpenSSL 4 on Ubuntu 26.10. Vendored dependencies keep their own language settings.

## Running tests

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Fast integration smoke:

```sh
cmake --build build --target smoke
```

`smoke` runs the TCP server smoke, patchbay `soundcheck`, `load-smoke`, and
the larger `load-soak` profile.
The subchecks can also be run directly:

```sh
cmake --build build --target soundcheck
cmake --build build --target load-smoke
cmake --build build --target load-soak
```

`load-smoke` starts a temporary daemon and verifies exact TCP fan-out plus
derived `moving-avg`, `moving-sum`, and `count!` streams. `load-soak` runs the
same check with a heavier subscriber/message profile.

Benchmark helpers are separate from the test targets because they depend on the
NATS CLI, and the comparison script uses `nats-server` when available:

```sh
scripts/bench.sh
scripts/bench-with-nats-server.sh
```

Saved sample output lives in [bench-results/](./bench-results). On Linux these
scripts default to monoblok's opt-in libuv io_uring path to match the saved
runs; pass `--epoll` to benchmark the production-default epoll path.

## Feedback

I'd **love** to hear from anyone who tries monoblok out and finds it useful.

It's open source, without restrictions (per MIT license re attribution) or paid commercial features. However, [my company](https://lexvica.com) provides services around monoblok. I'd be happy to learn about your environment, requirements and work with you to deliver a proof of concept, case study or complete solution.

[Drop me a line](mailto:alex@lexvica.com).

## License

Copyright (c) 2026 Alex Reid.

MIT. See `LICENSE`.
