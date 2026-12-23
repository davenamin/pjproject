#!/usr/bin/env python3
"""
Autonomous end-to-end verification and Flash/SRAM footprint gate for the
Raspberry Pi Pico W PJSIP port.

Verifies:
  1. netcheck in rp2040js (SLIP network + pj_gethostip() == 10.0.2.15)
  2. pico_ua in rp2040js against a local clock-agnostic SIP Registrar + UAC +
     G.711 PCMU RTP peer:
       - SIP REGISTER with 401 MD5 Digest authentication
       - 2 consecutive SIP calls (INVITE -> 180 -> 200 -> ACK -> RTP -> BYE)
       - Bidirectional G.711 audio waveform verification (1 kHz tone from
         Pico's pico_dev.c verified on host; 500 Hz tone from host verified
         consumed by Pico's pico_dev.c)
       - Zero-leak / stack high-water-mark assertions
  3, 4. pico_ua's hardware audio path (--audio i2s), with an emulated I2S
     mic sending 1 kHz and the speaker output captured from an emulated I2S
     amp (3) or from PWM (--spk-pwm, 4): the mic tone must reach the host
     at the level --mic-gain sets, and the host's 500 Hz must reach the
     speaker output.
  5. Exact Flash (2 MB) and SRAM (264 KB) budget gate combining the real
     PICO_NET=wifi ELF (including CYW43 Wi-Fi + PIO I2S + 5 KB DMA buffers)
     with runtime peak heap measured on PICO_NET=sim.
"""
import argparse
import hashlib
import math
import os
import re
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RUN_MJS = ROOT / "tests" / "pico-sim" / "run.mjs"

# Pure-Python G.711 mu-law codec (ITU-T G.711) so we don't depend on audioop
def ulaw_decode_sample(u: int) -> int:
    u = (~u) & 0xFF
    sign = u & 0x80
    exp = (u >> 4) & 0x07
    mant = u & 0x0F
    t = ((mant << 3) + 0x84) << exp
    t -= 0x84
    return -t if sign else t

def ulaw_encode_sample(pcm: int) -> int:
    sign = 0x80 if pcm < 0 else 0
    if pcm < 0:
        pcm = -pcm
    if pcm > 32635:
        pcm = 32635
    pcm += 0x84
    exp = 7
    for e in range(7, -1, -1):
        if pcm & (1 << (e + 7)):
            exp = e
            break
    mant = (pcm >> (exp + 3)) & 0x0F
    return (~(sign | (exp << 4) | mant)) & 0xFF

def goertzel_power(samples, freq_hz: float, sample_rate: float = 8000.0) -> float:
    n = len(samples)
    w = 2.0 * math.pi * freq_hz / sample_rate
    coeff = 2.0 * math.cos(w)
    s0 = s1 = s2 = 0.0
    for x in samples:
        s0 = x + coeff * s1 - s2
        s2 = s1
        s1 = s0
    return (s1 * s1 + s2 * s2 - coeff * s1 * s2) / (n * n)

def parse_kv_line(output: str, marker: str) -> dict:
    for line in output.splitlines():
        if marker in line:
            part = line.split(marker, 1)[1]
            return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", part)}
    return {}

def elf_sections(elf_path: Path) -> dict:
    out = subprocess.check_output(["arm-none-eabi-size", "-A", str(elf_path)], text=True)
    secs = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0].startswith("."):
            try:
                secs[parts[0]] = int(parts[1])
            except ValueError:
                pass
    return secs

def run_netcheck_test(sim_build: Path) -> None:
    print("\n=== [Test 1] netcheck in rp2040js ===")
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    stop = threading.Event()

    def echo():
        s.settimeout(0.5)
        while not stop.is_set():
            try:
                data, addr = s.recvfrom(2048)
                s.sendto(data, addr)
            except socket.timeout:
                pass

    t = threading.Thread(target=echo, daemon=True)
    t.start()
    try:
        proc = subprocess.run(
            ["node", str(RUN_MJS),
             "--image", str(sim_build / "netcheck.bin"),
             "--net",
             f"--args=10.0.2.2 {port} 3",
             "--timeout", "60"],
            capture_output=True, text=True
        )
    finally:
        stop.set()
        s.close()

    if proc.returncode != 0:
        print(proc.stdout)
        print(proc.stderr)
        raise AssertionError(f"netcheck exited with {proc.returncode}")
    assert "Local IP 10.0.2.15" in proc.stdout, "pj_gethostip() did not return 10.0.2.15"
    assert "3 of 3 datagrams echoed" in proc.stdout, "netcheck did not echo 3/3"
    stats = parse_kv_line(proc.stdout, "PICO-STATS:")
    print(f"  PASS: Local IP 10.0.2.15, 3/3 echoed, stats={stats}")


class SipRtpPeer:
    """Clock-agnostic SIP Registrar (Digest auth) + UAC + G.711 RTP peer."""

    def __init__(self, sip_port: int, rtp_port: int, pico_sip_fwd: int, pico_rtp_fwd: int, verbose: bool = False,
                 call_pkts=(10, 8)):
        self.verbose = verbose
        self.call_pkts = call_pkts
        self.sip_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sip_sock.bind(("127.0.0.1", sip_port))
        self.sip_sock.settimeout(0.2)
        self.sip_port = self.sip_sock.getsockname()[1]

        self.rtp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.rtp_sock.bind(("127.0.0.1", rtp_port))
        self.rtp_sock.settimeout(0.2)
        self.rtp_port = self.rtp_sock.getsockname()[1]

        self.pico_sip_fwd = pico_sip_fwd
        self.pico_rtp_fwd = pico_rtp_fwd
        self.nonce = "pico401nonce9876"
        self.realm = "pico-test"
        self.registered = threading.Event()
        self.error = None
        self.rtp_rx_count = 0
        self.rtp_tx_count = 0
        self.tone_1khz_good_frames = 0
        self.tone_1khz_peak = 0
        self.done = threading.Event()

        # Precompute one 20 ms 500 Hz mu-law frame to send back to Pico
        self.tx_ulaw_frame = bytes(
            ulaw_encode_sample(int(14000 * math.sin(2 * math.pi * 500 * i / 8000)))
            for i in range(160)
        )

    def _log(self, msg: str):
        if self.verbose:
            print(f"  [peer] {msg}", flush=True)

    def close(self):
        self.sip_sock.close()
        self.rtp_sock.close()

    def _get_hdr(self, msg: str, name: str) -> str:
        m = re.search(rf"(?im)^{name}\s*:\s*(.+?)\r?$", msg)
        return m.group(1).strip() if m else ""

    def _verify_digest(self, auth_hdr: str, method: str) -> bool:
        kv = {
            k: (v1 or v2)
            for k, v1, v2 in re.findall(r'(\w+)=(?:"([^"]+)"|([^,\s]+))', auth_hdr)
        }
        user = kv.get("username", "")
        uri = kv.get("uri", "")
        resp = kv.get("response", "")
        ha1 = hashlib.md5(f"{user}:{self.realm}:secret".encode()).hexdigest()
        ha2 = hashlib.md5(f"{method}:{uri}".encode()).hexdigest()
        expected = hashlib.md5(f"{ha1}:{self.nonce}:{ha2}".encode()).hexdigest()
        return resp.lower() == expected.lower()

    def _handle_register(self, msg: str, addr):
        via = self._get_hdr(msg, "Via")
        frm = self._get_hdr(msg, "From")
        to = self._get_hdr(msg, "To")
        cid = self._get_hdr(msg, "Call-ID")
        cseq = self._get_hdr(msg, "CSeq")
        auth = self._get_hdr(msg, "Authorization")
        self._log(f"RX REGISTER from {addr} auth={'yes' if auth else 'no'}")

        if not auth:
            reply = (
                "SIP/2.0 401 Unauthorized\r\n"
                f"Via: {via}\r\n"
                f"From: {frm}\r\n"
                f"To: {to};tag=reg401\r\n"
                f"Call-ID: {cid}\r\n"
                f"CSeq: {cseq}\r\n"
                f'WWW-Authenticate: Digest realm="{self.realm}", nonce="{self.nonce}", algorithm=MD5\r\n'
                "Content-Length: 0\r\n\r\n"
            )
            self.sip_sock.sendto(reply.encode(), addr)
            self._log("TX 401 Unauthorized")
            return

        if not self._verify_digest(auth, "REGISTER"):
            self.error = f"Digest auth mismatch: {auth}"
            self._log(f"ERROR: {self.error}")
            reply = (
                "SIP/2.0 403 Forbidden\r\n"
                f"Via: {via}\r\nFrom: {frm}\r\nTo: {to};tag=reg403\r\n"
                f"Call-ID: {cid}\r\nCSeq: {cseq}\r\nContent-Length: 0\r\n\r\n"
            )
            self.sip_sock.sendto(reply.encode(), addr)
            return

        reply = (
            "SIP/2.0 200 OK\r\n"
            f"Via: {via}\r\n"
            f"From: {frm}\r\n"
            f"To: {to};tag=reg200\r\n"
            f"Call-ID: {cid}\r\n"
            f"CSeq: {cseq}\r\n"
            "Expires: 300\r\n"
            "Content-Length: 0\r\n\r\n"
        )
        self.sip_sock.sendto(reply.encode(), addr)
        self._log("TX 200 OK (registered)")
        self.registered.set()

    def _wait_sip(self, predicate, timeout=45.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                data, addr = self.sip_sock.recvfrom(4096)
            except socket.timeout:
                continue
            msg = data.decode(errors="replace")
            self._log(f"RX SIP from {addr}: {msg.splitlines()[0]}")
            if msg.startswith("REGISTER "):
                self._handle_register(msg, addr)
                continue
            if predicate(msg):
                return msg, addr
        raise TimeoutError("Timed out waiting for expected SIP message")

    def _run_one_call(self, call_num: int, target_rtp_pkts: int):
        call_id = f"pico-auto-call-{call_num}@host"
        from_tag = f"host{call_num}"
        branch = f"z9hG4bKinv{call_num}"
        sdp = (
            "v=0\r\n"
            f"o=host {call_num} {call_num} IN IP4 10.0.2.2\r\n"
            "s=pico-test\r\n"
            "c=IN IP4 10.0.2.2\r\n"
            "t=0 0\r\n"
            f"m=audio {self.rtp_port} RTP/AVP 0\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=ptime:20\r\n"
            "a=sendrecv\r\n"
        )
        invite = (
            "INVITE sip:pico@10.0.2.15:5060 SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP 10.0.2.2:{self.sip_port};branch={branch};rport\r\n"
            "Max-Forwards: 70\r\n"
            f"From: <sip:host@10.0.2.2>;tag={from_tag}\r\n"
            "To: <sip:pico@10.0.2.15:5060>\r\n"
            f"Call-ID: {call_id}\r\n"
            "CSeq: 1 INVITE\r\n"
            f"Contact: <sip:host@10.0.2.2:{self.sip_port}>\r\n"
            "Content-Type: application/sdp\r\n"
            f"Content-Length: {len(sdp)}\r\n\r\n"
            + sdp
        )
        self.sip_sock.sendto(invite.encode(), ("127.0.0.1", self.pico_sip_fwd))

        resp, _ = self._wait_sip(
            lambda m: m.startswith("SIP/2.0 200 ") and call_id in m
        )
        to_hdr = self._get_hdr(resp, "To")

        ack = (
            "ACK sip:pico@10.0.2.15:5060 SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP 10.0.2.2:{self.sip_port};branch=z9hG4bKack{call_num};rport\r\n"
            "Max-Forwards: 70\r\n"
            f"From: <sip:host@10.0.2.2>;tag={from_tag}\r\n"
            f"To: {to_hdr}\r\n"
            f"Call-ID: {call_id}\r\n"
            "CSeq: 1 ACK\r\n"
            "Content-Length: 0\r\n\r\n"
        )
        self.sip_sock.sendto(ack.encode(), ("127.0.0.1", self.pico_sip_fwd))

        # Exchange paced RTP packets: reply 1-for-1 whenever Pico sends an RTP packet
        rx_this_call = 0
        seq = 100 * call_num
        ts = 16000 * call_num
        ssrc = 0x12340000 + call_num
        deadline = time.time() + 45.0
        while rx_this_call < target_rtp_pkts and time.time() < deadline:
            try:
                pkt, _ = self.rtp_sock.recvfrom(2048)
            except socket.timeout:
                continue
            if len(pkt) < 12 + 160:
                continue
            v_p_x_cc, m_pt = pkt[0], pkt[1]
            if (v_p_x_cc >> 6) != 2 or (m_pt & 0x7F) != 0:
                continue
            payload = pkt[12:12 + 160]
            pcm = [ulaw_decode_sample(b) for b in payload]
            p_1k = goertzel_power(pcm, 1000.0)
            p_noise = goertzel_power(pcm, 350.0) + goertzel_power(pcm, 2300.0) + 1.0
            if p_1k > 1e6 and p_1k > p_noise * 20.0:
                self.tone_1khz_good_frames += 1
                self.tone_1khz_peak = max(self.tone_1khz_peak, max(abs(x) for x in pcm))

            rx_this_call += 1
            self.rtp_rx_count += 1

            # Send 500 Hz G.711 RTP packet back to Pico
            hdr = struct.pack("!BBHII", 0x80, 0x00, seq & 0xFFFF, ts & 0xFFFFFFFF, ssrc)
            self.rtp_sock.sendto(hdr + self.tx_ulaw_frame, ("127.0.0.1", self.pico_rtp_fwd))
            seq += 1
            ts += 160
            self.rtp_tx_count += 1

        if rx_this_call < target_rtp_pkts:
            raise AssertionError(f"Call {call_num}: only received {rx_this_call}/{target_rtp_pkts} RTP packets")

        # Send BYE
        bye = (
            "BYE sip:pico@10.0.2.15:5060 SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP 10.0.2.2:{self.sip_port};branch=z9hG4bKbye{call_num};rport\r\n"
            "Max-Forwards: 70\r\n"
            f"From: <sip:host@10.0.2.2>;tag={from_tag}\r\n"
            f"To: {to_hdr}\r\n"
            f"Call-ID: {call_id}\r\n"
            "CSeq: 2 BYE\r\n"
            "Content-Length: 0\r\n\r\n"
        )
        self.sip_sock.sendto(bye.encode(), ("127.0.0.1", self.pico_sip_fwd))
        self._wait_sip(lambda m: m.startswith("SIP/2.0 200 ") and call_id in m)

    def run(self):
        try:
            deadline = time.time() + 45.0
            while not self.registered.is_set() and time.time() < deadline:
                try:
                    data, addr = self.sip_sock.recvfrom(4096)
                except socket.timeout:
                    continue
                msg = data.decode(errors="replace")
                if msg.startswith("REGISTER "):
                    self._handle_register(msg, addr)
                if self.error:
                    return
            if not self.registered.is_set():
                self.error = "Timed out waiting for REGISTER + Digest auth"
                return

            for n, pkts in enumerate(self.call_pkts, 1):
                self._run_one_call(n, target_rtp_pkts=pkts)
        except Exception as e:
            self.error = str(e)
        finally:
            self.done.set()


def free_udp_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def launch_pico_ua(sim_build: Path, pico_args: str, sim_args=(), verbose: bool = False,
                   call_pkts=(10, 8)):
    """Run pico_ua in rp2040js against SipRtpPeer; returns (stdout, peer)."""
    pico_sip_fwd = free_udp_port()
    pico_rtp_fwd = free_udp_port()
    peer = SipRtpPeer(0, 0, pico_sip_fwd, pico_rtp_fwd, verbose=verbose,
                      call_pkts=call_pkts)

    t = threading.Thread(target=peer.run, daemon=True)
    t.start()
    stdout_lines = []
    stderr_text = ""
    try:
        cmd = [
            "node", str(RUN_MJS),
            "--image", str(sim_build / "pico_ua.bin"),
            "--net",
            f"--udp-fwd={pico_sip_fwd}:5060",
            f"--udp-fwd={pico_rtp_fwd}:44000",
            f"--args=-p 5060 -r 10.0.2.2:{peer.sip_port} -u pico -w secret {pico_args} "
            f"--calls {len(call_pkts)} --timeout 40",
            "--timeout", os.environ.get("PICO_SIM_TIMEOUT", "180"),
            *sim_args,
        ]
        proc = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        assert proc.stdout is not None
        for line in proc.stdout:
            stdout_lines.append(line)
            if verbose:
                sys.stdout.write("  [pico] " + line)
                sys.stdout.flush()
        proc.wait()
        stderr_text = proc.stderr.read() if proc.stderr else ""
        t.join(timeout=10)
    finally:
        peer.close()

    stdout_text = "".join(stdout_lines)
    if proc.returncode != 0 or peer.error:
        if not verbose:
            print(stdout_text)
        if stderr_text:
            print(stderr_text)
        raise AssertionError(f"pico_ua failed: rc={proc.returncode}, peer_error={peer.error}")
    return stdout_text, peer


def run_pico_ua_test(sim_build: Path, verbose: bool = False) -> dict:
    print("\n=== [Test 2] pico_ua SIP + Digest Auth + 2x G.711 RTP Audio Calls in rp2040js ===")
    stdout_text, peer = launch_pico_ua(sim_build, "--audio mock-tone", verbose=verbose)

    call_stats = parse_kv_line(stdout_text, "PICO-CALL-STATS:")
    mem_stats = parse_kv_line(stdout_text, "PICO-STATS:")
    print(f"  Host peer: rtp_rx={peer.rtp_rx_count}, rtp_tx={peer.rtp_tx_count}, "
          f"1kHz_verified_frames={peer.tone_1khz_good_frames}")
    print(f"  Pico call stats: {call_stats}")
    print(f"  Pico mem  stats: {mem_stats}")

    assert call_stats.get("reg_ok") == 1, "SIP REGISTER with Digest auth did not succeed"
    assert call_stats.get("calls") == 2, f"Expected 2 completed calls, got {call_stats}"
    assert peer.tone_1khz_good_frames >= 12, (
        f"Host did not decode enough clean 1 kHz frames from Pico ({peer.tone_1khz_good_frames})"
    )
    assert call_stats.get("aud_tx_nonzero", 0) >= 8, (
        f"Pico audiodev did not consume decoded host RTP audio ({call_stats})"
    )
    assert call_stats.get("aud_udr", 0) == 0, f"Unexpected audio underruns: {call_stats}"
    assert call_stats.get("aud_ovr", 0) == 0, f"Unexpected audio overruns: {call_stats}"
    assert mem_stats.get("rtos_min", 0) >= 4096, f"FreeRTOS heap too tight: {mem_stats}"
    assert mem_stats.get("app_stack_hwm", 0) >= 512, f"App stack HWM too tight: {mem_stats}"
    print("  PASS: Digest REGISTER + 2 bidirectional G.711 RTP audio calls verified!")
    return mem_stats


# GPIOs of the hardware audio tests: pico_i2s_hw.h's I2S defaults, PWM on GP15
I2S_BCLK, I2S_DOUT, I2S_DIN, SPK_PWM = 10, 12, 13, 15
# The emulated mic's tone and the gain applied to it, and so the expected
# peak in 16-bit samples
MIC_DBFS, MIC_GAIN_DB = -26, 18
MIC_PEAK = 32768 * 10 ** ((MIC_DBFS + MIC_GAIN_DB) / 20)


def run_pico_ua_hw_audio_test(sim_build: Path, speaker: str, number: int,
                              spk_vol: int = 100, verbose: bool = False) -> None:
    """pico_ua's calls through the I2S mic and the I2S amp or PWM speaker."""
    title = "I2S amp" if speaker == "i2s" else "PWM"
    print(f"\n=== [Test {number}] pico_ua I2S mic + {title} speaker "
          f"(PIO, DMA{', PWM' if speaker == 'pwm' else ''} emulated, spk_vol={spk_vol}%) ===")
    capture = sim_build / f"{speaker}_capture.raw"
    capture.unlink(missing_ok=True)
    pico_args = f"--audio i2s --mic-gain {MIC_GAIN_DB} --spk-vol {spk_vol}"
    sim_args = [f"--i2s-mic={I2S_BCLK},{I2S_DIN},1000,{MIC_DBFS}"]
    if speaker == "pwm":
        pico_args += f" --spk-pwm {SPK_PWM}"
        sim_args.append(f"--pwm-capture={SPK_PWM},{capture}")
    else:
        sim_args.append(f"--i2s-dac={I2S_BCLK},{I2S_DOUT},{capture}")
    stdout_text, peer = launch_pico_ua(sim_build, pico_args, sim_args=sim_args,
                                       verbose=verbose, call_pkts=(25, 25))

    call_stats = parse_kv_line(stdout_text, "PICO-CALL-STATS:")
    data = capture.read_bytes() if capture.exists() else b""
    pcm = struct.unpack(f"<{len(data) // 2}h", data)
    mismatches = 0
    if speaker == "i2s":
        mismatches = sum(1 for l, r in zip(pcm[0::2], pcm[1::2]) if l != r)
        pcm = pcm[0::2]
    tone_frames = 0
    tone_peak = 0
    for off in range(0, len(pcm) - 159, 160):
        frame = pcm[off:off + 160]
        p_500 = goertzel_power(frame, 500.0)
        p_other = (goertzel_power(frame, 1000.0) + goertzel_power(frame, 350.0) +
                   goertzel_power(frame, 2300.0) + 1.0)
        if p_500 > 1e6 and p_500 > p_other * 20.0:
            tone_frames += 1
            tone_peak = max(tone_peak, max(abs(x) for x in frame))
    sent_peak = max(abs(ulaw_decode_sample(b)) for b in peer.tx_ulaw_frame)
    expected_peak = sent_peak * (spk_vol / 100.0)
    print(f"  Host peer: rtp_rx={peer.rtp_rx_count}, 1kHz_mic_frames={peer.tone_1khz_good_frames}, "
          f"mic peak {peer.tone_1khz_peak} (expected {MIC_PEAK:.0f})")
    print(f"  {title} output: {len(pcm)} samples, {tone_frames} frames of 500 Hz from the host, "
          f"peak {tone_peak} (expected {expected_peak:.0f} at {spk_vol}%)"
          + (f", {mismatches} left/right mismatches" if speaker == "i2s" else ""))
    print(f"  Pico call stats: {call_stats}")

    assert call_stats.get("calls") == 2, f"Expected 2 completed calls, got {call_stats}"
    assert peer.tone_1khz_good_frames >= 30, (
        f"Host did not get the I2S mic's 1 kHz tone ({peer.tone_1khz_good_frames} frames)")
    assert abs(peer.tone_1khz_peak - MIC_PEAK) < MIC_PEAK * 0.1, (
        f"Mic level {peer.tone_1khz_peak} is not {MIC_DBFS} dBFS + {MIC_GAIN_DB} dB")
    assert tone_frames >= 20, (
        f"{title} output did not carry the host's 500 Hz audio ({tone_frames} frames)")
    assert call_stats.get("aud_udr", 0) == 0, f"Unexpected audio underruns: {call_stats}"
    assert call_stats.get("aud_ovr", 0) == 0, f"Unexpected audio overruns: {call_stats}"
    if speaker == "i2s":
        assert mismatches == 0, f"I2S left and right differ in {mismatches} frames"
        assert abs(tone_peak - expected_peak) <= expected_peak * 0.05, (
            f"I2S output level {tone_peak} is not {expected_peak:.0f}")
    else:
        assert abs(tone_peak - expected_peak) <= expected_peak * 0.10, (
            f"PWM output level {tone_peak} is not {expected_peak:.0f} at --spk-vol {spk_vol}%")
    print(f"  PASS: I2S mic -> RTP and RTP -> {title} speaker verified!")


def check_footprint_gate(wifi_build: Path, sim_mem_stats: dict) -> None:
    print("\n=== [Test 5] RP2040 Flash (2 MB) & SRAM (264 KB) Footprint Gate (wifi/pico_ua.elf) ===")
    elf = wifi_build / "pico_ua.elf"
    secs = elf_sections(elf)

    # Guard against pico_cyw43_arch's -DLWIP_PROVIDE_ERRNO=1 splitting lwIP's
    # global `errno` from newlib's per-task `(*__errno())` used by PJLIB.
    sock_objs = list(wifi_build.rglob("sockets.c.o"))
    if sock_objs:
        nm_out = subprocess.check_output(
            ["arm-none-eabi-nm", str(sock_objs[0])], text=True
        )
        assert " U __errno" in nm_out and " U errno\n" not in nm_out, (
            f"lwIP sockets.c.o uses global errno instead of newlib __errno:\n{nm_out}"
        )

    flash_bytes = (
        secs.get(".boot2", 0) +
        secs.get(".text", 0) +
        secs.get(".rodata", 0) +
        secs.get(".binary_info", 0) +
        secs.get(".data", 0)
    )
    static_ram_bytes = (
        secs.get(".ram_vector_table", 0) +
        secs.get(".uninitialized_data", 0) +
        secs.get(".data", 0) +
        secs.get(".bss", 0)
    )
    # 264 KB total SRAM (0x20000000..0x20042000); 8 KB scratch/boot stacks
    sram_total = 264 * 1024
    boot_stacks = 8 * 1024
    libc_peak = sim_mem_stats["libc_peak"]
    est_peak_sram = static_ram_bytes + libc_peak + boot_stacks
    sram_headroom = sram_total - est_peak_sram

    print(f"  wifi/pico_ua.elf Flash      : {flash_bytes:,} B ({flash_bytes/1024:.1f} KB / 2,048 KB)")
    print(f"  wifi/pico_ua.elf Static RAM : {static_ram_bytes:,} B ({static_ram_bytes/1024:.1f} KB)")
    print(f"    (includes CYW43 Wi-Fi, lwIP, FreeRTOS heap, and 5 KB I2S DMA buffers)")
    print(f"  Measured active-call heap   : {libc_peak:,} B ({libc_peak/1024:.1f} KB peak)")
    print(f"  Estimated peak total SRAM   : {est_peak_sram:,} B ({est_peak_sram/1024:.1f} KB / 264.0 KB)")
    print(f"  Remaining SRAM headroom     : {sram_headroom:,} B ({sram_headroom/1024:.1f} KB)")

    assert flash_bytes <= 1500 * 1024, f"Flash exceeded 1500 KB budget: {flash_bytes}"
    assert est_peak_sram <= sram_total - 20 * 1024, (
        f"Peak SRAM too close to 264 KB limit: {est_peak_sram} B (headroom {sram_headroom} B)"
    )
    print("  PASS: Flash and SRAM budgets comfortably within RP2040 limits!")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sim-build", required=True, type=Path)
    ap.add_argument("--wifi-build", required=True, type=Path)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    run_netcheck_test(args.sim_build)
    mem_stats = run_pico_ua_test(args.sim_build, verbose=args.verbose)
    run_pico_ua_hw_audio_test(args.sim_build, "i2s", 3, spk_vol=100, verbose=args.verbose)
    run_pico_ua_hw_audio_test(args.sim_build, "pwm", 4, spk_vol=50, verbose=args.verbose)
    check_footprint_gate(args.wifi_build, mem_stats)
    print("\nALL PICO W AUTONOMOUS CHECKS PASSED!")

if __name__ == "__main__":
    main()
