# Saved benchmark runs

These are saved script outputs used to check that monoblok is performing roughly
where expected on a few representative machines. They are useful for spotting
regressions and understanding workload shape. They are **not** broad performance
claims.

Files ending in `-vs-nats.txt` come from:

```sh
scripts/bench-with-nats-server.sh
```

Files ending in `-pb.txt` come from:

```sh
scripts/bench.sh
```

The saved hosts are:

- `hetzner-cax11`: Linux/aarch64, 2 cores, 4 GB.
- `hetzner-cpx42`: Linux/x86_64, 8 cores, 15 GB.
- `mac-mini-m4`: macOS/arm64, 10 cores, 16 GB.
- `mac-mbp-m2`: macOS/arm64, 8 cores, 16 GB.
- `mac-arm64-10c`: macOS 27/arm64, 10 cores, 16 GB (same machine class as `mac-mini-m4`).
  Recorded after the publish hot-path changes (per-batch clock reads, no
  repeated subject validation, single-pass subject check, literal rule filters).

Each output records the host, monoblok version, NATS CLI version, optional
`nats-server` version, libuv mode, workloads, and msgs/sec table. On Linux the
benchmark scripts default to monoblok's opt-in libuv io_uring path, matching the
saved Linux runs. Pass `--epoll` to compare the production-default epoll path on
your own hardware.

## Sustained-load comparison

The script runs above are short (a fraction of a second per workload), which
understates throughput differences. A one-off sustained run on `mac-arm64-10c`
used `nats bench pub --clients=8 --msgs=40000000 --size=128` against each server
(median of 4 alternating runs, aggregate msgs/sec, load generator on the same
machine):

| Server | 8 clients x 128 B | with one patchbay rule |
|---|---|---|
| nats-server v2.12.7 | 7.6M | n/a |
| monoblok before the hot-path changes | 11.9M | 8.3M |
| monoblok after | 19.1M | 12.8M |

At one publisher all three servers are limited by the NATS CLI load generator at
about 7M msgs/sec, so that workload does not separate them. This is a single
machine and a directional sample, not a capacity claim.
