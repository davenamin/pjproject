# Pico Simulator (`tests/pico-sim`)

Runs `pjsip-apps/src/pico` firmware images (`.bin` / `.uf2`) on the
[rp2040js](https://github.com/wokwi/rp2040js) Cortex-M0+ emulator with a
user-space IPv4 UDP/ICMP/DNS network over SLIP on UART1.

## Setup

```sh
./tests/pico-sim/setup.sh
```

This installs `rp2040js` via `npm` and downloads the RP2040 B1 boot ROM into
`node_modules/`.

## Running Firmware

Build with `-DPICO_NET=sim`:

```sh
cmake -G Ninja -S pjsip-apps/src/pico -B build-sim \
      -DPICO_BOARD=pico_w -DPICO_NET=sim
cmake --build build-sim
```

Run `pjlib_test`, `netcheck`, or `pico_ua`:

```sh
node tests/pico-sim/run.mjs --image build-sim/pjlib_test.bin --net
node tests/pico-sim/run.mjs --image build-sim/netcheck.bin --net \
     --args="10.0.2.2 40000 5"
```

### Options

- `--image FILE` — `.bin` or `.uf2` image to load at `0x10000000`.
- `--args=ARGS` — command line sent automatically at the firmware's `args> ` prompt.
- `--net` — attach `NetSim` (SLIP on UART1):
  - `10.0.2.15` — emulated Pico
  - `10.0.2.2` — host (`--host-addr`, default `127.0.0.1`)
  - `10.0.2.3` — DNS relayed to the host resolver
- `--udp-fwd HOSTPORT[:PICOPORT]` — forward host UDP port to a Pico UDP port.
- `--timeout SEC` — wall-clock timeout (default 600s).

## End-to-End VoIP & Footprint Verification

`test_pico_voip.py` runs `netcheck`, runs `pico_ua` against a local
clock-agnostic SIP Registrar (Digest MD5 auth) + UAC + G.711 PCMU RTP peer
for two consecutive calls (verifying bidirectional audio through
`pjmedia-audiodev`'s `pico_dev.c`), and enforces RP2040 2 MB Flash and 264 KB
SRAM limits against the `PICO_NET=wifi` ELF:

```sh
python3 tests/pico-sim/test_pico_voip.py \
        --sim-build build-sim --wifi-build build-wifi
```
