/*
 * Emulated audio hardware for the firmware's I2S and PWM audio path:
 *
 * I2sMic: a 24-bit Philips I2S MEMS mic (like the INMP441) sending a sine
 * tone, in step with the BCLK and LRCLK that the firmware's PIO drives.
 *
 * I2sDac: an I2S amplifier or DAC (like the MAX98357A) taking the samples
 * the firmware sends, saved as interleaved left/right 16-bit PCM (the top
 * 16 bits of each 32-bit slot).
 *
 * PwmCapture: the PWM speaker output, as 16-bit PCM, one sample for each
 * level the firmware writes to the PWM slice.
 */
import { writeFileSync } from 'fs';

const PIN_LOW = 0;
const PIN_HIGH = 1;
/* A gap in BCLK this long means the clocks were stopped */
const BCLK_STOPPED_NANOS = 50_000;

/* "BCLK,DIN[,HZ[,DBFS[,right]]]", e.g. "10,13,1000,-26" */
export function parseI2sMic(spec) {
  const [bclk, din, hz, dbfs, slot] = spec.split(',');
  return {
    bclk: parseInt(bclk, 10),
    din: parseInt(din, 10),
    toneHz: hz ? parseFloat(hz) : 1000,
    dbfs: dbfs ? parseFloat(dbfs) : -26,
    right: slot === 'right',
  };
}

export class I2sMic {
  constructor(mcu, { bclk, din, toneHz, dbfs, right, rateHz = 8000 }) {
    this.din = mcu.gpio[din];
    this.lrclk = mcu.gpio[bclk + 1];
    this.right = right;
    this.amplitude = Math.round(0x7fffff * 10 ** (dbfs / 20));
    this.step = (2 * Math.PI * toneHz) / rateHz;
    this.samples = 0;
    this.ws = null;
    this.mine = false;
    this.bit = 0;
    this.word = 0;
    mcu.gpio[bclk].addListener((value, old) => {
      if (old === PIN_HIGH && value === PIN_LOW) this.falling();
    });
  }

  /* Data changes on BCLK falling edges; the MSB comes one BCLK after LRCLK
   * changes, and the mic leaves the line low in the other slot.
   */
  falling() {
    const ws = this.lrclk.value === PIN_HIGH;
    let out = false;
    if (ws !== this.ws) {
      this.ws = ws;
      this.mine = ws === this.right;
      if (this.mine) this.word = this.nextWord();
      this.bit = 0;
    } else if (this.mine && this.bit < 24) {
      out = ((this.word >>> (31 - this.bit)) & 1) === 1;
      this.bit++;
    }
    this.din.setInputValue(out);
  }

  nextWord() {
    const s = Math.round(this.amplitude * Math.sin(this.step * this.samples++));
    return (s << 8) >>> 0;
  }
}

/* "BCLK,DOUT,FILE" */
export function parseI2sDac(spec) {
  const [bclk, dout, file] = spec.split(',');
  return { bclk: parseInt(bclk, 10), dout: parseInt(dout, 10), file };
}

export class I2sDac {
  constructor(mcu, { bclk, dout, file }) {
    this.clock = mcu.clock;
    this.lastEdge = 0;
    this.dout = mcu.gpio[dout];
    this.lrclk = mcu.gpio[bclk + 1];
    this.file = file;
    this.samples = [];
    this.ws = null;
    this.word = 0;
    this.bits = 0;
    this.left = null;
    mcu.gpio[bclk].addListener((value, old) => {
      if (old === PIN_LOW && value === PIN_HIGH) this.rising();
    });
  }

  /* Data is read on BCLK rising edges. LRCLK changes during the LSB of a
   * word, so the bit read when it has changed ends the previous slot's
   * word. As real amps do, start afresh when BCLK has stopped.
   */
  rising() {
    const now = this.clock.nanos;
    if (now - this.lastEdge > BCLK_STOPPED_NANOS) {
      this.ws = null;
      this.left = null;
      this.word = 0;
      this.bits = 0;
    }
    this.lastEdge = now;
    const ws = this.lrclk.value === PIN_HIGH;
    const bit = this.dout.value === PIN_HIGH ? 1 : 0;
    this.word = ((this.word << 1) | bit) >>> 0;
    this.bits++;
    if (ws === this.ws) return;
    if (this.bits === 32) {
      const sample = (this.word | 0) >> 16;
      if (!this.ws) {
        this.left = sample;
      } else if (this.left !== null) {
        this.samples.push(this.left, sample);
        this.left = null;
      }
    }
    this.ws = ws;
    this.word = 0;
    this.bits = 0;
  }

  save() {
    const buf = Buffer.alloc(this.samples.length * 2);
    this.samples.forEach((s, i) => buf.writeInt16LE(s, i * 2));
    writeFileSync(this.file, buf);
    return this.samples.length / 2;
  }
}

/* "GPIO,FILE" */
export function parsePwmCapture(spec) {
  const [gpio, file] = spec.split(',');
  return { gpio: parseInt(gpio, 10), file };
}

export class PwmCapture {
  constructor(mcu, { gpio, file }) {
    const slice = (gpio >> 1) & 7;
    const shift = gpio & 1 ? 16 : 0;
    const ccOffset = slice * 0x14 + 0x0c;
    const topOffset = slice * 0x14 + 0x10;
    this.file = file;
    this.samples = [];
    const pwm = mcu.pwm;
    const write = pwm.writeUint32.bind(pwm);
    pwm.writeUint32 = (offset, value) => {
      write(offset, value);
      if (offset === ccOffset) {
        const top = pwm.readUint32(topOffset) & 0xffff;
        const level = (value >>> shift) & 0xffff;
        this.samples.push(Math.round((level * 65536) / (top + 1)) - 32768);
      }
    };
  }

  save() {
    const buf = Buffer.alloc(this.samples.length * 2);
    this.samples.forEach((s, i) =>
      buf.writeInt16LE(Math.max(-32768, Math.min(32767, s)), i * 2));
    writeFileSync(this.file, buf);
    return this.samples.length;
  }
}
