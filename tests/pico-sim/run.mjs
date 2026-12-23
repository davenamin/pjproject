/*
 * Runs Raspberry Pi Pico firmware of pjsip-apps/src/pico in the rp2040js
 * emulator; see README.md.
 */
import { existsSync, readFileSync } from 'fs';
import { dirname, join } from 'path';
import { fileURLToPath } from 'url';
import { parseArgs } from 'util';
import { NetSim, parseForward } from './netsim.mjs';
import { I2sDac, I2sMic, PwmCapture, parseI2sDac, parseI2sMic, parsePwmCapture }
  from './audio-hw.mjs';
import { UartLink } from './uart-link.mjs';

const EXIT_MARKER = 'PICO-APP-EXIT:';
const ARGS_PROMPT = 'args> ';
const FLASH_START = 0x10000000;
const HERE = dirname(fileURLToPath(import.meta.url));
const BOOTROM = join(HERE, 'node_modules', 'rp2040-bootrom-b1.ts');

const { values: opt } = parseArgs({
  options: {
    image: { type: 'string' },
    args: { type: 'string', default: '' },
    timeout: { type: 'string', default: '600' },
    net: { type: 'boolean', default: false },
    'udp-fwd': { type: 'string', multiple: true, default: [] },
    'host-addr': { type: 'string', default: '127.0.0.1' },
    'i2s-mic': { type: 'string' },
    'i2s-dac': { type: 'string' },
    'pwm-capture': { type: 'string' },
    stdin: { type: 'boolean', default: false },
    quiet: { type: 'boolean', default: false },
    verbose: { type: 'boolean', default: false },
  },
});

if (!opt.image) {
  console.error(`Usage: node run.mjs --image FIRMWARE.bin|.uf2
    [--args=ARGS]          command line typed at the firmware's prompt
    [--timeout SEC]        wall clock limit (default 600)
    [--net]                network over SLIP on UART1
    [--udp-fwd HOSTPORT[:PICOPORT]]...
    [--host-addr ADDR]     host address of 10.0.2.2 (default 127.0.0.1)
    [--i2s-mic BCLK,DIN[,HZ[,DBFS[,right]]]]
                           I2S mic sending a tone (default 1000 Hz, -26 dBFS)
    [--i2s-dac BCLK,DOUT,FILE]
                           save what an I2S amp receives as 16-bit stereo PCM
    [--pwm-capture GPIO,FILE]
                           save the PWM levels on GPIO as 16-bit PCM
    [--quiet]              don't echo the console
    [--verbose]            log the emulator's warnings`);
  process.exit(2);
}

if (!existsSync(BOOTROM)) {
  console.error('The emulator is not set up, run setup.sh');
  process.exit(2);
}

const { ConsoleLogger, LogLevel, Simulator } = await import('rp2040js');

/* The RP2040 B1 boot ROM, as rp2040js's demo/bootrom.ts has it */
function loadBootrom() {
  const text = readFileSync(BOOTROM, 'utf8');
  const words = text.slice(text.indexOf('[')).match(/0x[0-9a-f]+/gi);
  return Uint32Array.from(words, (w) => parseInt(w, 16));
}

function loadImage(flash, file) {
  const data = readFileSync(file);
  if (file.endsWith('.uf2')) {
    for (let off = 0; off + 512 <= data.length; off += 512) {
      const addr = data.readUInt32LE(off + 12);
      const size = data.readUInt32LE(off + 16);
      flash.set(data.subarray(off + 32, off + 32 + size), addr - FLASH_START);
    }
  } else {
    flash.set(data, 0);
  }
}

const sim = new Simulator();
const mcu = sim.rp2040;
/* Errors include unaligned accesses, which fault on a real Cortex-M0+ */
mcu.logger = new ConsoleLogger(opt.verbose ? LogLevel.Debug : LogLevel.Error);

/*
 * rp2040js runs core 0 only and has no inter-core FIFO. FreeRTOS drains
 * it at start and the SDK may signal through it: model it as always
 * empty, with writes dropped by an idle core 1.
 */
const SIO_FIFO_ST = 0x50, SIO_FIFO_WR = 0x54, SIO_FIFO_RD = 0x58;
const SIO_FIFO_ST_RDY = 0x2;
const sioRead = mcu.sio.readUint32.bind(mcu.sio);
const sioWrite = mcu.sio.writeUint32.bind(mcu.sio);
mcu.sio.readUint32 = (offset) =>
  offset === SIO_FIFO_ST ? SIO_FIFO_ST_RDY :
  offset === SIO_FIFO_RD ? 0 : sioRead(offset);
mcu.sio.writeUint32 = (offset, value) => {
  if (offset !== SIO_FIFO_WR && offset !== SIO_FIFO_ST) sioWrite(offset, value);
};
/*
 * rp2040js 1.4.4 inverts the DMA pacing timers' X/Y fraction, so a paced
 * channel runs unthrottled (and it misreads TIMER3's X). The period of a
 * timer is Y / X cycles of clk_sys.
 */
const TREQ_TIMER0 = 59;
mcu.dma.getTimer = function (treq) {
  const reg = [this.timer0, this.timer1, this.timer2, this.timer3][
    treq - TREQ_TIMER0];
  const x = reg >>> 16, y = reg & 0xffff;
  return reg !== undefined && x && y ? ((y / x) * 1e6) / this.rp2040.clkSys : 0;
};
/*
 * rp2040js steps PIO from its own timer, unrelated to simulated time, so a
 * PIO program runs far slower than it should next to the CPU. Clock each
 * state machine from simulated time instead, by its clock divider and the
 * cycles (delays included) that rp2040js counts.
 */
const PIO_STEP_NANOS = 16_000;
const PIO_IDLE_NANOS = 1_000_000;
let pioLastNanos = 0;
/* rp2040js calls run() when a state machine starts: begin stepping now */
for (const pio of mcu.pio) {
  pio.run = () => {
    pioLastNanos = mcu.clock.nanos;
    pioAlarm.schedule(PIO_STEP_NANOS);
  };
}
const pioAlarm = mcu.clock.createAlarm(() => {
  const now = mcu.clock.nanos;
  const elapsed = ((now - pioLastNanos) * mcu.clkSys) / 1e9;
  let active = false;
  pioLastNanos = now;
  for (const pio of mcu.pio) {
    for (const m of pio.machines) {
      if (!m.enabled) {
        m.budget = 0;
        continue;
      }
      active = true;
      const div = (m.clockDivInt || 65536) + m.clockDivFrac / 256;
      m.budget = (m.budget ?? 0) + elapsed / div;
      while (m.budget >= 1) {
        const before = m.cycles;
        m.step();
        pio.checkChangedPins();
        const used = m.cycles - before;
        if (used <= 0) {
          m.budget = 0;   /* stalled for the rest of this period */
          break;
        }
        m.budget -= used;
      }
    }
  }
  pioAlarm.schedule(active ? PIO_STEP_NANOS : PIO_IDLE_NANOS);
});
pioAlarm.schedule(PIO_IDLE_NANOS);

/*
 * Changing a state machine's FJOIN bits clears its FIFOs, which is how the
 * SDK's pio_sm_clear_fifos() works; rp2040js keeps their contents.
 */
const SM_SHIFTCTRL = 0x0d0 - 0x0c8;
const SHIFTCTRL_FJOIN = 0xc0000000;
for (const pio of mcu.pio) {
  for (const m of pio.machines) {
    const write = m.writeUint32.bind(m);
    m.writeUint32 = (offset, value) => {
      const joinChanged = offset === SM_SHIFTCTRL &&
                          ((m.shiftCtrl ^ value) & SHIFTCTRL_FJOIN) !== 0;
      write(offset, value);
      if (joinChanged) {
        m.txFIFO.reset();
        m.rxFIFO.reset();
        m.updateDMATx();
        m.updateDMARx();
      }
    };
  }
}
mcu.loadBootrom(loadBootrom());
loadImage(mcu.flash, opt.image);
mcu.core.PC = FLASH_START;

let netsim = null;
let finished = false;
const started = Date.now();

if (opt['i2s-mic']) new I2sMic(mcu, parseI2sMic(opt['i2s-mic']));
const i2sDac = opt['i2s-dac'] ? new I2sDac(mcu, parseI2sDac(opt['i2s-dac'])) :
               null;
const pwmCapture = opt['pwm-capture'] ?
                   new PwmCapture(mcu, parsePwmCapture(opt['pwm-capture'])) :
                   null;

function finish(code, reason) {
  if (finished) return;
  finished = true;
  sim.stop();
  const simSec = (mcu.clock.nanos / 1e9).toFixed(2);
  const wallSec = ((Date.now() - started) / 1000).toFixed(2);
  console.error(`\n[pico-sim] ${reason} (simulated ${simSec}s, ` +
                `wall ${wallSec}s)`);
  if (i2sDac) {
    console.error(`[pico-sim] I2S DAC: ${i2sDac.save()} frames to ` +
                  i2sDac.file);
  }
  if (pwmCapture) {
    console.error(`[pico-sim] PWM: ${pwmCapture.save()} samples to ` +
                  pwmCapture.file);
  }
  /* Let the network send what the firmware sent last */
  setTimeout(() => {
    netsim?.close();
    process.exit(code);
  }, netsim ? 200 : 0);
}

const console0 = new UartLink(mcu, 0);
let line = '';
console0.onByte = (b) => {
  if (!opt.quiet) process.stdout.write(Buffer.from([b]));
  if (b === 10) {
    if (line.startsWith(EXIT_MARKER)) {
      const rc = parseInt(line.slice(EXIT_MARKER.length), 10);
      finish(rc === 0 ? 0 : 1, `firmware exited with ${rc}`);
    }
    line = '';
  } else if (b !== 13) {
    line += String.fromCharCode(b);
    if (line === ARGS_PROMPT) console0.write(Buffer.from(opt.args + '\r'));
  }
};

if (opt.stdin) {
  process.stdin.on('data', (chunk) => {
    if (!finished) console0.write(chunk);
  });
}

if (opt.net) {
  netsim = new NetSim(new UartLink(mcu, 1), {
    hostAddr: opt['host-addr'],
    forwards: opt['udp-fwd'].map(parseForward),
    log: (msg) => console.error(`[netsim] ${msg}`),
  });
  await netsim.start();
}

mcu.onBreak = (code) => {
  const r = mcu.core.registers;
  finish(3, `breakpoint ${code} at pc=${hex(mcu.core.PC)} lr=${hex(r[14])}` +
            `\n[pico-sim] stack: ${stackCodeAddresses(r[13]).map(hex).join(' ')}`);
};

const hex = (v) => '0x' + (v >>> 0).toString(16);

/* Words on the stack that look like return addresses, for addr2line */
function stackCodeAddresses(sp) {
  const found = [];
  for (let a = sp; a < 0x20042000 && found.length < 24; a += 4) {
    const v = mcu.readUint32(a);
    if ((v & 1) && v >= FLASH_START && v < FLASH_START + 0x200000) {
      found.push(v - 1);
    }
  }
  return found;
}

/* The logger throws on errors, such as an access that would fault */
process.on('uncaughtException', (e) => {
  const r = mcu.core.registers;
  finish(3, `fault: ${e.message}\n[pico-sim] pc=${hex(mcu.core.PC)} ` +
            `lr=${hex(r[14])} sp=${hex(r[13])}\n[pico-sim] stack: ` +
            stackCodeAddresses(r[13]).map(hex).join(' '));
});

setTimeout(() => {
  const r = mcu.core.registers;
  finish(124, `timeout at pc=${hex(mcu.core.PC)} lr=${hex(r[14])} ` +
              `sp=${hex(r[13])}\n[pico-sim] stack: ` +
              stackCodeAddresses(r[13]).map(hex).join(' '));
}, parseFloat(opt.timeout) * 1000);
sim.execute();
