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
- `--i2s-mic BCLK,DIN[,HZ[,DBFS[,right]]]` — act as a 24-bit I2S MEMS mic
  (like the INMP441) on these GPIOs, sending a tone (default 1000 Hz at
  −26 dBFS) in the left slot, or the right one.
- `--i2s-dac BCLK,DOUT,FILE` — act as an I2S amp (like the MAX98357A) on
  these GPIOs, saving what it receives as interleaved left/right 16-bit PCM
  to FILE at exit.
- `--pwm-capture GPIO,FILE` — save each PWM level the firmware sets on GPIO,
  as 16-bit PCM, to FILE at exit.

### Differences from rp2040js

`run.mjs` works around rp2040js 1.4.4 where it differs from the RP2040:

- Core 1 and the inter-core FIFO are not emulated: the FIFO reads as empty.
- PIO state machines are clocked from simulated time, by their clock
  divider; rp2040js steps them from a timer of its own, far slower than the
  CPU, so I2S would run at a fraction of its rate.
- DMA pacing timers run at clk_sys × X / Y; rp2040js inverts the fraction,
  so a timer-paced channel would run unthrottled.
- Changing a state machine's FJOIN bits clears its FIFOs, which
  `pio_sm_clear_fifos()` relies on; rp2040js keeps their contents.

## End-to-End VoIP & Footprint Verification

`test_pico_voip.py` runs `netcheck`, runs `pico_ua` against a local
clock-agnostic SIP Registrar (Digest MD5 auth) + UAC + G.711 PCMU RTP peer
for two consecutive calls (verifying bidirectional audio through
`pjmedia-audiodev`'s `pico_dev.c`), runs them again through the I2S mic
with the speaker on an I2S amp and then on PWM (`--i2s-mic`, `--i2s-dac`,
`--pwm-capture`), and
enforces RP2040 2 MB Flash and 264 KB SRAM limits against the
`PICO_NET=wifi` ELF:

```sh
python3 tests/pico-sim/test_pico_voip.py \
        --sim-build build-sim --wifi-build build-wifi
```
