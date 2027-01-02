# PJPROJECT for Raspberry Pi Pico W

This port runs **PJLIB, PJLIB-UTIL, PJMEDIA, PJMEDIA-AUDIODEV, PJMEDIA-CODEC (G.711), PJSIP, and PJSIP-UA** on the **Raspberry Pi Pico W** (RP2040, dual Cortex-M0+ at 125 MHz, 264 KB SRAM, 2 MB Flash, CYW43439 Wi-Fi) over **FreeRTOS** and **lwIP**, with a real **`pjmedia-audiodev` I2S audio backend** driven by RP2040 PIO + ping-pong DMA.

## Architecture

The port is split into three clean layers:

1. **Generic FreeRTOS + lwIP core** (`cmake/freertos/pjproject.cmake`):
   - `pjlib/include/pj/compat/os_freertos.h`, `pjlib/src/pj/os_core_freertos.c`, `pjlib/src/pj/os_timestamp_freertos.c`
   - Static FreeRTOS kernel objects (`StaticSemaphore_t` / `StaticEventGroup_t`) embedded inside `pj_mutex_t`, `pj_sem_t`, `pj_event_t`, and `pj_barrier_t` when `configSUPPORT_STATIC_ALLOCATION=1`
   - Generation-counted TLS slots (`tls_gen`) so freed/reallocated keys never return stale pointers on existing tasks
   - `EventGroup`-backed manual-reset `pj_event_t`
   - lwIP interface discovery and routing in `pjlib/src/pj/sock_common.c` (`pj_getipinterface()`) and `pjlib/src/pj/ip_helper_generic.c` (`NETIF_FOREACH` under `LOCK_TCPIP_CORE()`)
   - RP2040-sized configuration preset `PJ_CONFIG_PICO` in `pjlib/include/pj/config_site_sample.h`

2. **RP2040 / Pico W audio backend**:
   - **`pjmedia/src/pjmedia-audiodev/pico_dev.c`** & **`pjmedia/include/pjmedia-audiodev/pico_audio.h`**: full `pjmedia_aud_dev_factory` / `pjmedia_aud_stream` implementation (8 kHz mono 16-bit PCM, 20 ms frames = 160 samples) with a dedicated 3 KB audio worker task, pluggable `pjmedia_pico_audio_hw_ops`, software 20 ms mock-I/O mode for emulator/CI testing, and runtime capture/playback/underrun/overrun counters.
   - **`pjsip-apps/src/pico/common/pico_i2s.pio`** & **`pico_i2s_hw.c`**: 13-instruction full-duplex Philips I2S PIO state machine (exact `61 + 9/256` clock divider at 125 MHz for 8 kHz × 64 BCLK) + chained ping-pong DMA with 5,120 B static SRAM buffers and a RAM-resident `__not_in_flash_func` ISR on shared `DMA_IRQ_1` (dynamically claiming PIO/DMA resources to coexist cleanly with CYW43 Wi-Fi's PIO SPI + `DMA_IRQ_0`).

3. **Pico W firmware & `pico_ua` sample** (`cmake/pico/pjproject.cmake`, `pjsip-apps/src/pico/`):
   - **`pico_ua`**: single-call SIP over UDP (RFC 3261) + MD5 Digest REGISTER + G.711 PCMU/PCMA bidirectional RTP + `pico_dev.c` audio (`--audio i2s|mock-tone|loopback`), built directly on `pjsip` + `pjsip-ua` + `pjmedia` (deliberately omitting `pjsua-lib`, TLS/mbedTLS, ICE/TURN, resampler, and AEC to fit comfortably in 264 KB SRAM).
   - **`netcheck`**: UDP echo + `pj_gethostip()` sanity check.
   - **`pjlib_test`**: upstream PJLIB unit test suite on RP2040.
   - Automatically disables CYW43 Wi-Fi power-save (`CYW43_NO_POWERSAVE_MODE`) while a call's media is active (`pico_net_set_low_latency()`).

## Scope & Intentional RP2040 Exclusions

Within RP2040's 264 KB SRAM (no hardware FPU, ~115 KB consumed by CYW43 Wi-Fi + lwIP + FreeRTOS + I2S DMA + boot stacks), the port intentionally scopes to:

- **Included**: SIP over UDP, MD5 Digest auth (`pjsip_regc`), SDP offer/answer (`pjsip_inv`), 1 concurrent G.711 PCMU/PCMA 8 kHz call, RTCP, adaptive 200 ms jitter buffer, WSOLA-lite PLC, and full-duplex I2S audio via `pjmedia-audiodev`.
- **Excluded by design**: `pjsua-lib` (~195 KB static state), SIP over TLS / mbedTLS (~299 KB RAM for 1 call), SRTP/DTLS, ICE/TURN, wideband codecs (G.722/Opus), resampler, AEC, and video.

## Measured Flash & SRAM Footprint

Built at `-Os -ffunction-sections -fdata-sections -Wl,--gc-sections` with `arm-none-eabi-gcc 13.2.1` and Pico SDK (`PICO_BOARD=pico_w`):

| Target | Network | Flash (2,048 KB max) | Static RAM (`.data`+`.bss`) | Measured Active-Call Heap Peak | Estimated Total Peak SRAM (264 KB max) | Remaining SRAM Headroom |
|---|---|---:|---:|---:|---:|---:|
| `wifi/pico_ua.elf` | CYW43 Wi-Fi + USB CDC + I2S/PWM | **659.0 KB** (674,768 B) | **96.3 KB** (98,576 B) | **109.2 KB** (111,772 B) | **213.4 KB** (218,540 B)\* | **50.6 KB** (51,796 B) |
| `sim/pico_ua.elf` | SLIP UART1 + I2S/PWM | 424.9 KB (435,076 B) | 90.8 KB (93,028 B) | 109.2 KB (111,772 B) | 208.0 KB (212,992 B)\* | 56.0 KB (57,344 B) |
| `wifi/netcheck.elf` | CYW43 Wi-Fi + USB CDC | 351.1 KB (359,512 B) | 94.0 KB (96,284 B) | 0 KB | 102.0 KB (104,476 B)\* | 162.0 KB |
| `wifi/pjlib_test.elf` | CYW43 Wi-Fi + USB CDC | 480.2 KB (491,752 B) | 203.1 KB (207,924 B) | test-dependent | — | — |

These figures change with every build; `test_pico_voip.py` prints the current ones for `wifi/pico_ua.elf`.

\* *Includes 8 KB reserved for RP2040 scratch/boot stacks (`0x20040000..0x20042000`). `wifi/pico_ua.elf` static RAM includes the CYW43 Wi-Fi driver, TinyUSB CDC console, lwIP (`PBUF_POOL_SIZE=8`, `MEM_SIZE=8192`), FreeRTOS heap (`26 KB`, 7,704 B minimum free during active call), and the 5,200 B static I2S ping-pong DMA buffers + RAM-resident DMA ISR.*

After 2 consecutive SIP+RTP calls with Digest auth (`test_pico_voip.py`), residual libc heap is **4 B** (zero leaks), `app` task stack high-water mark is **1,324 B** free, and audio underruns/overruns are **0 / 0**.

## Audio Hardware Wiring (Default Pinout)

`pico_i2s_hw.c` drives standard Philips 32-bit-per-channel I2S (compatible with **INMP441** / **SPH0645** mic + **MAX98357A** / **PCM5102A** DAC, or an integrated codec like **WM8960** / **SGTL5000** in slave mode). The speaker can instead be driven by **PWM** (`pico_ua --spk-pwm GPIO`), and then I2S only clocks the mic.

| Signal | Pico W GPIO | Pin | Notes |
|---|---:|---:|---|
| `BCLK` (Bit Clock) | GP10 | 14 | 512 kHz (8 kHz × 64 BCLK/frame) |
| `LRCLK` / `WS` | GP11 | 15 | 8 kHz word select (must be `BCLK + 1`) |
| `DOUT` (Speaker TX) | GP12 | 16 | Pico → DAC/amp (`DIN`), unused with PWM |
| `DIN` (Mic RX) | GP13 | 17 | Mic (`SD`/`DOUT`) → Pico |
| PWM speaker (`--spk-pwm 15`) | GP15 | 20 | Any free GPIO; 122 kHz carrier, 10-bit levels |

**I2S MEMS mic (e.g. INMP441):** `VDD` → 3V3, `GND` → GND, `SCK` → GP10, `WS` → GP11, `SD` → GP13, and `L/R` → GND (left slot), or 3V3 together with `pico_ua --mic-right`. Such mics give low levels (−26 dBFS at 94 dB SPL), so `pico_ua` applies `--mic-gain 18` (dB, 0–48 in 6 dB steps) by default; use `--mic-gain 0` for a codec's line input.

**Speaker:** the simplest option is an I2S amplifier module such as the **MAX98357A** (`BCLK` → GP10, `LRC` → GP11, `DIN` → GP12). With `--spk-pwm`, never connect a speaker directly to the GPIO: it would draw far more current than a pin can supply. Feed a small amplifier module (e.g. PAM8302 or an LM386 board) through an RC low-pass that removes the PWM carrier, such as 1 kΩ in series and 33 nF to GND. The PWM output rests low between calls and jumps to mid-level when a call's audio starts, so expect a click at the start and end of each call. Both I2S and PWM playback volume can be scaled in software via `--spk-vol 0..100` (default `100`, backed by `PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING` in `pico_dev.c`).

Override any pin via `pico_i2s_config` (start from `pico_i2s_config_default()`) passed to `pico_i2s_hw_register(&cfg)`.

## Building

Prerequisites: `arm-none-eabi-gcc`, `cmake`, `ninja`, `pico-sdk` (with `lib/lwip`, `lib/cyw43-driver`, and `lib/tinyusb` submodules), and `FreeRTOS-Kernel`.

### Real Pico W Wi-Fi Firmware (`PICO_NET=wifi`)

```bash
export PICO_SDK_PATH=/path/to/pico-sdk
export FREERTOS_KERNEL_PATH=/path/to/FreeRTOS-Kernel

cmake -G Ninja -S pjsip-apps/src/pico -B build-pico-wifi \
  -DPICO_BOARD=pico_w -DPICO_NET=wifi
cmake --build build-pico-wifi
```

Optionally pass `-DWIFI_SSID="YourSSID" -DWIFI_PASSWORD="YourPassword"` to embed credentials at build time, or omit them to be prompted interactively at boot.

Flash `build-pico-wifi/pico_ua.uf2` (or `netcheck.uf2`) over USB BOOTSEL, then open the Pico W's **USB serial console** (`/dev/ttyACM0`, `/dev/cu.usbmodem*`, or COM port) or UART0 (`115200 8N1`, GP0/GP1):

```text
wifi ssid> MyNetwork
wifi pass> ********
Connecting to Wi-Fi network MyNetwork...
Connected, address 192.168.1.42
args> -p 5060 -r 192.168.1.10:5060 -u pico -w secret --audio i2s
```

### Standalone Toy Phone Firmware (`toy_phone`)

`toy_phone.uf2` is a battery-friendly, headless Wi-Fi toy phone built directly on this PJSIP port (687.8 KB Flash, 46.9 KB SRAM headroom):

- **Auto-STA / AP fallback**: Scans for `TOY_WIFI_SSID` on boot (with randomized jitter) and hosts that SSID at `192.168.4.1` with a built-in DHCP server if not found. Never blocks waiting for USB serial.
- **Serverless peer discovery & Ring-All**: Discovers other toy phones via UDP port `5061`. Short-pressing `CALL` rings all idle phones in parallel; the first to press `CALL` answers 1-on-1 (G.711 over INMP441 + MAX98357A) and the others receive `CANCEL`.
- **Single-button volume + parent-lock (persisted in flash)**:
  - **Unlocked (`TOY_VOLUME_PARENT_LOCK=OFF`, default)**: Hold `CALL` ≥ 0.7 s (idle or mid-call) to cycle speaker volume `25 / 50 / 75 / 100%` with LED purple→white preview and audible chirp; saved automatically to the last 4 KB flash sector once idle.
  - **Parent-locked (`TOY_VOLUME_PARENT_LOCK=ON`)**: Runtime volume changes are disabled; hold `CALL` while switching power ON to enter Boot Volume Setup Mode, tap `CALL` to pick `25 / 50 / 75 / 100%`, and wait 3.5 s for the save chime.
- **Controls & LEDs** (override any pin or default in `pjsip-apps/src/pico/toy_phone/toy_phone_config.h` or via CMake — each component has its own dedicated middle-of-board pin block & `GND` pin, with zero Y-split signal wires):
  - `GP7`–`GP9` + Pin 13 `GND` (Pins 10–13, left middle): dedicated **INMP441** mic (`SCK`, `WS`, `SD`; `TOY_MIC_AUTO_SLOT=1` auto-detects Left/Right slot so floating, `GND`, or `3V3` `L/R` all work)
  - `GP19`–`GP21` + Pin 28 `GND` (Pins 25–28, right middle): dedicated **MAX98357A** amp (`GP21`=`LRC`, `GP20`=`BCLK`, `GP19`=`DIN`, driven in lockstep with the mic via a 2nd PIO SM on the same PIO block)
  - `GP13` + Pin 18 `GND` (Pins 17–18, left): `CALL` button → `GND`
  - `GP18` + Pin 23 `GND` (Pins 23–24, right): 1 (or 2 daisy-chained) **WS2812B** LED(s)
  - `GP15` / `GP16` (Pins 20–21): optional `VOL+` / `VOL-` buttons → `GND` (leave unwired for 1-button build)
  - USB serial bench self-tests: type `led`, `tone`, `mic`, `loop`, `btn`, `status`, or `help` over USB CDC (`115200 8N1`).

Configure Wi-Fi name, password, volume, gain, LED count, or parent-lock at CMake time:

```bash
cmake -G Ninja -S pjsip-apps/src/pico -B build-pico-wifi \
  -DPICO_BOARD=pico_w -DPICO_NET=wifi \
  -DTOY_WIFI_SSID="ToyPhoneNet" -DTOY_WIFI_PASSWORD="toyphone123" \
  -DTOY_DEFAULT_SPK_VOL=50 -DTOY_MIC_GAIN_DB=18 -DTOY_WS2812_COUNT=1 \
  -DTOY_VOLUME_PARENT_LOCK=OFF
cmake --build build-pico-wifi --target toy_phone
```

### Simulator Firmware (`PICO_NET=sim`, for `rp2040js`)

```bash
cmake -G Ninja -S pjsip-apps/src/pico -B build-pico-sim \
  -DPICO_BOARD=pico_w -DPICO_NET=sim
cmake --build build-pico-sim
```

## Autonomous Testing (Two-Tier Verification)

No physical Pico W is required to verify the FreeRTOS + lwIP port, `pico_dev.c` audio backend, full SIP/RTP call flow, or RP2040 Flash/SRAM budgets.

### Tier 1: Native Linux FreeRTOS-Posix + lwIP (`tests/freertos-sim/`)

Compiles the exact same `os_core_freertos.c`, `sock_common.c`, `ip_helper_generic.c`, and `pico_dev.c` code natively on Linux at full speed:

```bash
cmake -G Ninja -S tests/freertos-sim -B build-freertos-sim \
  -DFREERTOS_KERNEL_PATH="$FREERTOS_KERNEL_PATH" \
  -DLWIP_DIR="$PICO_SDK_PATH/lib/lwip"
cmake --build build-freertos-sim
./tests/freertos-sim/run_tests.sh build-freertos-sim
```

Covers `pico_port_tests` (lwIP `pj_gethostip()`, TLS generation reuse, manual-reset `pj_event_t`, `pico_dev.c` + G.711 RTP audio loopback), `pjlib-test`, `pjlib-util-test`, `pjmedia-test` (SDP, conference bridge, tone detector, text & audio streams), and `pjsip-test`.

### Tier 2: Real ARM Cortex-M0+ Execution in `rp2040js` (`tests/pico-sim/`)

Runs the actual compiled ARM Thumb `pico_ua.bin` / `netcheck.bin` / `pjlib_test.bin` binaries in `rp2040js` and enforces the RP2040 Flash/SRAM budget gate against `wifi/pico_ua.elf`:

```bash
./tests/pico-sim/setup.sh   # one-time: installs rp2040js + B1 bootrom
python3 tests/pico-sim/test_pico_voip.py \
  --sim-build build-pico-sim \
  --wifi-build build-pico-wifi
python3 tests/pico-sim/test_toy_phone.py \
  --sim-build build-pico-sim \
  --wifi-build build-pico-wifi
```

This verifies:
1. **`netcheck`**: SLIP networking + `pj_gethostip() == 10.0.2.15` + 3/3 UDP echo.
2. **`pico_ua`**: SIP `REGISTER` with 401 MD5 Digest challenge + 2 consecutive `INVITE -> 180 -> 200 -> ACK -> RTP -> BYE` calls with bidirectional G.711 PCMU waveform verification (Goertzel 1 kHz check on Pico→host RTP, energy check on host→Pico 500 Hz audio consumed by `pico_dev.c`), 0 audio underruns/overruns, and zero memory leaks.
3. **`pico_ua` with an I2S mic and I2S amp**: the same calls with `--audio i2s`, so the real PIO program and DMA chains run in the emulator. The harness acts as an INMP441-style I2S mic sending a −26 dBFS 1 kHz tone, in step with the BCLK/LRCLK the firmware drives, and as a MAX98357A-style amp decoding DOUT: the tone must reach the host at the level `--mic-gain` sets, and the host's 500 Hz must reach the amp unchanged in both channels.
4. **`pico_ua` with an I2S mic and PWM speaker**: the same with `--spk-pwm 15`, capturing the DMA-timer-paced PWM levels.
5. **Footprint Gate**: Enforces `wifi/pico_ua.elf` Flash ≤ 1,500 KB and combined `wifi/pico_ua.elf` static RAM + `sim` runtime active-call heap peak + 8 KB boot stacks ≤ 244 KB (current figures in the table above).

## Physical Hardware Bring-Up Checklist

Everything except the CYW43 driver and the electrical side of audio is verified in Tiers 1–2 (the PIO program, DMA and PWM run in the emulator, though not with real-time accuracy). When bringing up on a physical Pico W + audio hardware, verify:

1. **Wi-Fi association & DHCP**: Flash `wifi/netcheck.uf2` and confirm DHCP IP assignment and UDP echo over real CYW43439 RF.
2. **I2S electrical clocks**: Probe `GP10` (512 kHz BCLK) and `GP11` (8 kHz LRCLK, 50% duty) during an active `pico_ua --audio i2s` call with a logic analyzer/scope.
3. **Audio polarity & alignment**: Verify 1-BCLK Philips I2S MSB alignment and mic channel (left/right `L/R` tie pin on INMP441) with `--audio loopback` before making a live SIP call.
4. **Coexistence under Wi-Fi load**: Confirm zero `aud_udr` / `aud_ovr` in `PICO-CALL-STATS:` over a 5-minute real Wi-Fi call (verifies `DMA_IRQ_1` + CYW43 `DMA_IRQ_0` coexistence and `CYW43_NO_POWERSAVE_MODE`).
