/*
 * The emulated Pico's network: IPv4 over SLIP on a UART, connected to the
 * host by a user-space UDP NAT, much like QEMU's "user" networking.
 *
 *   10.0.2.15  the Pico
 *   10.0.2.2   the host (packets to it go to --host-addr)
 *   10.0.2.3   DNS, relayed to the host's resolver
 *
 * UDP from the Pico leaves through a host socket per Pico port, which
 * also receives the replies. A forwarded port (--udp-fwd) is the host
 * socket that carries a Pico port in both directions, so peers on the
 * host can send to the Pico first. TCP is not supported: a connection
 * attempt is refused at once.
 */
import { createSocket } from 'dgram';
import { getServers } from 'dns';

const PICO_IP = ip('10.0.2.15');
const HOST_IP = ip('10.0.2.2');
const DNS_IP = ip('10.0.2.3');

const PROTO_ICMP = 1;
const PROTO_TCP = 6;
const PROTO_UDP = 17;

const SLIP_END = 0xc0;
const SLIP_ESC = 0xdb;
const SLIP_ESC_END = 0xdc;
const SLIP_ESC_ESC = 0xdd;

/* "HOSTPORT[:PICOPORT]" */
export function parseForward(spec) {
  const [h, p] = spec.split(':');
  const hostPort = parseInt(h, 10);
  const picoPort = p === undefined ? hostPort : parseInt(p, 10);
  if (!(hostPort > 0 && hostPort < 65536 && picoPort > 0 && picoPort < 65536)) {
    throw new Error(`Invalid port forward: ${spec}`);
  }
  return { hostPort, picoPort };
}

function ip(s) {
  return s.split('.').reduce((a, o) => ((a << 8) | parseInt(o, 10)) >>> 0, 0);
}

function ipStr(a) {
  return [a >>> 24, (a >>> 16) & 255, (a >>> 8) & 255, a & 255].join('.');
}

function checksum(buf, initial = 0) {
  let sum = initial;
  for (let i = 0; i + 1 < buf.length; i += 2) sum += (buf[i] << 8) | buf[i + 1];
  if (buf.length & 1) sum += buf[buf.length - 1] << 8;
  while (sum > 0xffff) sum = (sum & 0xffff) + (sum >>> 16);
  return ~sum & 0xffff;
}

function pseudoHeaderSum(src, dst, proto, len) {
  return (src >>> 16) + (src & 0xffff) + (dst >>> 16) + (dst & 0xffff) +
         proto + len;
}

function ipPacket(src, dst, proto, payload) {
  const pkt = Buffer.alloc(20 + payload.length);
  pkt[0] = 0x45;
  pkt.writeUInt16BE(pkt.length, 2);
  pkt.writeUInt16BE(Math.floor(Math.random() * 65536), 4);
  pkt[8] = 64;
  pkt[9] = proto;
  pkt.writeUInt32BE(src, 12);
  pkt.writeUInt32BE(dst, 16);
  pkt.writeUInt16BE(checksum(pkt.subarray(0, 20)), 10);
  payload.copy(pkt, 20);
  return pkt;
}

function udpPacket(src, sport, dst, dport, data) {
  const udp = Buffer.alloc(8 + data.length);
  udp.writeUInt16BE(sport, 0);
  udp.writeUInt16BE(dport, 2);
  udp.writeUInt16BE(udp.length, 4);
  data.copy(udp, 8);
  const sum = checksum(udp, pseudoHeaderSum(src, dst, PROTO_UDP, udp.length));
  udp.writeUInt16BE(sum === 0 ? 0xffff : sum, 6);
  return ipPacket(src, dst, PROTO_UDP, udp);
}

/*
 * opt: { hostAddr, forwards: [{ hostPort, picoPort }], log(msg) }
 */
export class NetSim {
  constructor(link, opt) {
    this.link = link;
    this.opt = opt;
    this.rx = [];
    this.escaped = false;
    this.forwards = new Map();  /* host socket by Pico port */
    this.nat = new Map();       /* host socket by Pico port */
    this.warnedTcp = false;
    link.onByte = (b) => this.slipByte(b);
    this.dnsServer = getServers().find((s) => s.includes('.')) ?? '8.8.8.8';
  }

  async start() {
    for (const fwd of this.opt.forwards) {
      const sock = createSocket('udp4');
      await new Promise((res, rej) => {
        sock.once('error', rej);
        sock.bind(fwd.hostPort, this.opt.hostAddr, () => res());
      });
      sock.on('message', (msg, rinfo) => {
        this.toPico(this.mapIn(rinfo.address), rinfo.port, fwd.picoPort, msg);
      });
      this.forwards.set(fwd.picoPort, sock);
      this.opt.log(`udp ${this.opt.hostAddr}:${fwd.hostPort} -> ` +
                   `pico:${fwd.picoPort}`);
    }
  }

  close() {
    for (const s of this.forwards.values()) s.close();
    for (const e of this.nat.values()) e.sock.close();
  }

  mapIn(addr) {
    if (addr === this.opt.hostAddr || addr.startsWith('127.')) return HOST_IP;
    return ip(addr);
  }

  mapOut(dst) {
    if (dst === HOST_IP) return this.opt.hostAddr;
    if (dst === DNS_IP) return this.dnsServer;
    if ((dst >>> 24) === 10 && ((dst >>> 8) & 0xffff) === 0x0002) return null;
    if ((dst >>> 28) >= 0xe) return null;   /* multicast, broadcast */
    return ipStr(dst);
  }

  slipByte(b) {
    if (b === SLIP_END) {
      if (this.rx.length) this.fromPico(Buffer.from(this.rx));
      this.rx = [];
      this.escaped = false;
    } else if (this.escaped) {
      this.rx.push(b === SLIP_ESC_END ? SLIP_END :
                   b === SLIP_ESC_ESC ? SLIP_ESC : b);
      this.escaped = false;
    } else if (b === SLIP_ESC) {
      this.escaped = true;
    } else {
      this.rx.push(b);
    }
  }

  sendSlip(pkt) {
    const out = [SLIP_END];
    for (const b of pkt) {
      if (b === SLIP_END) out.push(SLIP_ESC, SLIP_ESC_END);
      else if (b === SLIP_ESC) out.push(SLIP_ESC, SLIP_ESC_ESC);
      else out.push(b);
    }
    out.push(SLIP_END);
    this.link.write(Uint8Array.from(out));
  }

  toPico(src, sport, dport, data) {
    this.sendSlip(udpPacket(src, sport, PICO_IP, dport, data));
  }

  fromPico(pkt) {
    if (pkt.length < 20 || (pkt[0] >> 4) !== 4) return;
    const ihl = (pkt[0] & 15) * 4;
    const total = pkt.readUInt16BE(2);
    if (total > pkt.length || ihl < 20) return;
    const proto = pkt[9];
    const src = pkt.readUInt32BE(12);
    const dst = pkt.readUInt32BE(16);
    const payload = pkt.subarray(ihl, total);

    if (proto === PROTO_UDP && payload.length >= 8) {
      const sport = payload.readUInt16BE(0);
      const dport = payload.readUInt16BE(2);
      this.udpOut(sport, dst, dport, payload.subarray(8));
    } else if (proto === PROTO_ICMP && payload[0] === 8 &&
               (dst === HOST_IP || dst === DNS_IP)) {
      const reply = Buffer.from(payload);
      reply[0] = 0;
      reply.writeUInt16BE(0, 2);
      reply.writeUInt16BE(checksum(reply), 2);
      this.sendSlip(ipPacket(dst, src, PROTO_ICMP, reply));
    } else if (proto === PROTO_TCP && payload.length >= 20) {
      this.refuseTcp(src, dst, payload);
    }
  }

  udpOut(sport, dst, dport, data) {
    const addr = this.mapOut(dst);
    if (!addr) return;
    let sock = this.forwards.get(sport);
    if (!sock) {
      let entry = this.nat.get(sport);
      if (!entry) {
        if (this.nat.size >= 64) {
          const now = Date.now();
          for (const [k, v] of this.nat) {
            if (now - v.lastUsed > 60_000 || this.nat.size >= 64) {
              v.sock.close();
              this.nat.delete(k);
              if (this.nat.size < 64) break;
            }
          }
        }
        const s = createSocket('udp4');
        s.on('message', (msg, rinfo) => {
          const e = this.nat.get(sport);
          if (e) e.lastUsed = Date.now();
          const from = rinfo.address === this.dnsServer && rinfo.port === 53 ?
                       DNS_IP : this.mapIn(rinfo.address);
          this.toPico(from, rinfo.port, sport, msg);
        });
        s.on('error', (e) => this.opt.log(`udp pico:${sport}: ${e.message}`));
        s.bind(0);
        entry = { sock: s, lastUsed: Date.now() };
        this.nat.set(sport, entry);
      } else {
        entry.lastUsed = Date.now();
      }
      sock = entry.sock;
    }
    sock.send(data, dport, addr);
  }

  /* Answer a SYN with RST, so connect() fails at once */
  refuseTcp(src, dst, tcp) {
    const flags = tcp[13];
    if (!(flags & 0x02) || (flags & 0x04)) return;
    if (!this.warnedTcp) {
      this.opt.log('TCP is not supported, refusing connections');
      this.warnedTcp = true;
    }
    const rst = Buffer.alloc(20);
    rst.writeUInt16BE(tcp.readUInt16BE(2), 0);
    rst.writeUInt16BE(tcp.readUInt16BE(0), 2);
    rst.writeUInt32BE(0, 4);
    rst.writeUInt32BE((tcp.readUInt32BE(4) + 1) >>> 0, 8);
    rst[12] = 5 << 4;
    rst[13] = 0x14;  /* RST, ACK */
    rst.writeUInt16BE(checksum(rst, pseudoHeaderSum(dst, src, PROTO_TCP, 20)),
                      16);
    this.sendSlip(ipPacket(dst, src, PROTO_TCP, rst));
  }
}
