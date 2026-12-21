/*
 * A UART of the emulated RP2040 as a byte stream. Bytes for the firmware
 * are paced in simulated time, and held while the receive FIFO is full.
 */

/* Simulated time per byte, as a 1 Mbit/s line would take */
const BYTE_NANOS = 10_000;

export class UartLink {
  constructor(mcu, index) {
    this.onByte = null;
    this.queue = [];
    this.head = 0;
    this.uart = mcu.uart[index];
    this.uart.onByte = (b) => this.onByte?.(b);
    this.alarm = mcu.clock.createAlarm(() => this.feed());
  }

  write(data) {
    const idle = this.head === this.queue.length;
    for (const b of data) this.queue.push(b);
    if (idle) this.alarm.schedule(BYTE_NANOS);
  }

  feed() {
    if (!this.uart.rxFIFO.full) {
      this.uart.feedByte(this.queue[this.head++]);
      if (this.head === this.queue.length) {
        this.queue = [];
        this.head = 0;
        return;
      }
    }
    this.alarm.schedule(BYTE_NANOS);
  }
}
