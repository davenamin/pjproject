#!/usr/bin/env python3
"""
End-to-end autonomous verification for the Raspberry Pi Pico W Toy Phone
firmware (toy_phone.bin in rp2040js + wifi/toy_phone.elf footprint gate).

Verifies:
  1. UDP peer discovery (Pico discovers Peer B and Peer C on 5061 and emits
     its own TOY1 beacons).
  2. Ring-All outgoing call: pressing CALL makes Pico send parallel SIP
     INVITEs to BOTH Peer B and Peer C; Peer B answers 200 OK; Pico
     immediately sends CANCEL to Peer C; bidirectional G.711 PCMU RTP runs
     through real PIO I2S mic + I2S DAC (MAX98357A); VOL- adjusts speaker
     volume live; pressing CALL hangs up with BYE.
  3. Incoming Ring -> Answer: Peer C sends INVITE; Pico replies 180 Ringing
     (does NOT auto-answer!) and plays ringtone; pressing CALL sends 200 OK
     and connects bidirectional G.711 PCMU RTP; Peer C hangs up with BYE;
     zero underruns/overruns and clean heap/stack teardown.
  4. RP2040 Flash (2 MB), SRAM (264 KB), and lwIP __errno footprint gate
     on the real PICO_NET=wifi toy_phone.elf (CYW43 Wi-Fi + AP DHCP server +
     WS2812B PIO + I2S PIO/DMA).
"""
import argparse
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

from test_pico_voip import (
    elf_sections,
    free_udp_port,
    goertzel_power,
    parse_kv_line,
    ulaw_decode_sample,
    ulaw_encode_sample,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
RUN_MJS = REPO_ROOT / "tests" / "pico-sim" / "run.mjs"

AMP_BCLK, AMP_DOUT = 20, 19
MIC_BCLK, MIC_DIN = 7, 9
MIC_DBFS, MIC_GAIN_DB = -26, 18
MIC_PEAK = 32768 * 10 ** ((MIC_DBFS + MIC_GAIN_DB) / 20)


def sip_hdr(msg: str, name: str) -> str:
    m = re.search(rf"(?im)^{re.escape(name)}\s*:\s*(.+?)\r?$", msg)
    return m.group(1).strip() if m else ""


class VirtualPhonePeer:
    """Simulated remote toy phone speaking TOY1 discovery + SIP/UDP + G.711 RTP."""

    def __init__(self, peer_id: str, pico_sip_fwd: int, pico_rtp_fwd: int,
                 pico_disc_fwd: int, tone_hz: float = 500.0):
        self.peer_id = peer_id
        self.pico_sip_fwd = pico_sip_fwd
        self.pico_rtp_fwd = pico_rtp_fwd
        self.pico_disc_fwd = pico_disc_fwd
        self.tone_hz = tone_hz

        self.sip = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sip.bind(("127.0.0.1", 0))
        self.sip.settimeout(0.1)
        self.sip_port = self.sip.getsockname()[1]

        self.rtp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.rtp.bind(("127.0.0.1", 0))
        self.rtp.settimeout(0.05)
        self.rtp_port = self.rtp.getsockname()[1]

        self.tx_ulaw_frame = bytes(
            ulaw_encode_sample(int(14000 * math.sin(2 * math.pi * tone_hz * i / 8000)))
            for i in range(160)
        )

    def close(self):
        self.sip.close()
        self.rtp.close()

    def send_beacon(self, sock: socket.socket, state: str = "IDLE"):
        msg = f"TOY1 {self.peer_id} {self.sip_port} {state}".encode()
        sock.sendto(msg, ("127.0.0.1", self.pico_disc_fwd))

    def recv_sip(self, timeout_s: float = 20.0):
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                data, _ = self.sip.recvfrom(4096)
                return data.decode(errors="replace")
            except socket.timeout:
                continue
        return None

    def send_sip(self, msg: str):
        self.sip.sendto(msg.encode(), ("127.0.0.1", self.pico_sip_fwd))

    def answer_invite(self, inv_msg: str) -> dict:
        via = sip_hdr(inv_msg, "Via")
        frm = sip_hdr(inv_msg, "From")
        to = sip_hdr(inv_msg, "To")
        cid = sip_hdr(inv_msg, "Call-ID")
        cseq = sip_hdr(inv_msg, "CSeq")
        tag = f"tag_{self.peer_id}"
        to_tagged = to if ";tag=" in to else f"{to};tag={tag}"

        ringing = (
            "SIP/2.0 180 Ringing\r\n"
            f"Via: {via}\r\nFrom: {frm}\r\nTo: {to_tagged}\r\n"
            f"Call-ID: {cid}\r\nCSeq: {cseq}\r\n"
            "Content-Length: 0\r\n\r\n"
        )
        self.send_sip(ringing)

        sdp = (
            "v=0\r\n"
            f"o={self.peer_id} 1 1 IN IP4 10.0.2.2\r\n"
            "s=toy\r\n"
            "c=IN IP4 10.0.2.2\r\n"
            "t=0 0\r\n"
            f"m=audio {self.rtp_port} RTP/AVP 0\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=ptime:20\r\n"
        )
        ok = (
            "SIP/2.0 200 OK\r\n"
            f"Via: {via}\r\nFrom: {frm}\r\nTo: {to_tagged}\r\n"
            f"Call-ID: {cid}\r\nCSeq: {cseq}\r\n"
            f"Contact: <sip:{self.peer_id}@10.0.2.2:{self.sip_port}>\r\n"
            "Content-Type: application/sdp\r\n"
            f"Content-Length: {len(sdp)}\r\n\r\n"
            + sdp
        )
        self.send_sip(ok)
        return {"via": via, "from": frm, "to": to_tagged, "cid": cid, "cseq": cseq}

    def exchange_rtp(self, target_pkts: int = 20):
        # Drain stale packets
        while True:
            try:
                self.rtp.recvfrom(2048)
            except socket.timeout:
                break

        seq = 100
        ts = 1600
        rx_pkts = 0
        good_1k = 0
        peak_1k = 0
        deadline = time.monotonic() + 30.0
        while rx_pkts < target_pkts and time.monotonic() < deadline:
            hdr = struct.pack("!BBHII", 0x80, 0, seq & 0xFFFF, ts & 0xFFFFFFFF, 0xCAFEBABE)
            self.rtp.sendto(hdr + self.tx_ulaw_frame, ("127.0.0.1", self.pico_rtp_fwd))
            seq += 1
            ts += 160
            try:
                pkt, _ = self.rtp.recvfrom(2048)
            except socket.timeout:
                continue
            if len(pkt) >= 12 + 160 and (pkt[1] & 0x7F) == 0:
                pcm = [ulaw_decode_sample(b) for b in pkt[12:172]]
                p_1k = goertzel_power(pcm, 1000.0)
                p_noise = goertzel_power(pcm, 350.0) + goertzel_power(pcm, 2300.0) + 1.0
                if p_1k > 1e6 and p_1k > p_noise * 20.0:
                    good_1k += 1
                    peak_1k = max(peak_1k, max(abs(x) for x in pcm))
                rx_pkts += 1
        return rx_pkts, good_1k, peak_1k


def run_toy_phone_test(sim_build: Path, verbose: bool = False) -> dict:
    print("\n=== [Test 1] toy_phone Discovery + Ring-All + CANCEL + Incoming Ring/Answer + I2S Audio ===")
    pico_sip_fwd = free_udp_port()
    pico_rtp_fwd = free_udp_port()
    pico_disc_fwd = free_udp_port()

    disc_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    disc_sock.bind(("127.0.0.1", 0))
    disc_sock.settimeout(0.1)
    host_disc_port = disc_sock.getsockname()[1]

    peer_b = VirtualPhonePeer("peerBBBB00000002", pico_sip_fwd, pico_rtp_fwd, pico_disc_fwd, tone_hz=500.0)
    peer_c = VirtualPhonePeer("peerCCCC00000003", pico_sip_fwd, pico_rtp_fwd, pico_disc_fwd, tone_hz=500.0)

    capture = sim_build / "toy_i2s_capture.raw"
    capture.unlink(missing_ok=True)

    cmd = [
        "node", str(RUN_MJS),
        "--image", str(sim_build / "toy_phone.bin"),
        "--net",
        "--stdin",
        f"--udp-fwd={pico_sip_fwd}:5060",
        f"--udp-fwd={pico_rtp_fwd}:44000",
        f"--udp-fwd={pico_disc_fwd}:5061",
        f"--i2s-mic={MIC_BCLK},{MIC_DIN},1000,{MIC_DBFS},right",
        f"--i2s-dac={AMP_BCLK},{AMP_DOUT},{capture}",
        f"--args=-p 5060 --disc-port 5061 --beacon-dst 10.0.2.2:{host_disc_port} "
        f"--spk-vol 50 --mic-gain {MIC_GAIN_DB} --calls 2 --timeout 60",
        "--timeout", os.environ.get("PICO_SIM_TIMEOUT", "240"),
    ]

    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )

    out_lines = []
    ready_ev = threading.Event()
    discovered_count = [0]
    discovered_ev = threading.Event()
    ringing_ev = threading.Event()
    vol_ev = threading.Event()

    def reader():
        for line in proc.stdout:
            out_lines.append(line)
            if verbose:
                sys.stdout.write(f"  [pico] {line}")
                sys.stdout.flush()
            if "ready at 10.0.2.15:5060" in line:
                ready_ev.set()
            if "Discovered peer " in line:
                discovered_count[0] += 1
                if discovered_count[0] >= 2:
                    discovered_ev.set()
            if "Ringing! Press CALL button to answer." in line:
                ringing_ev.set()
            if "Speaker volume -> 75%" in line:
                vol_ev.set()

    rt = threading.Thread(target=reader, daemon=True)
    rt.start()

    try:
        assert ready_ev.wait(timeout=30.0), "toy_phone did not boot and start SIP"

        # 1. Verify Pico emits TOY1 discovery beacons and discovers BOTH Peer B & Peer C
        pico_beacons = 0
        deadline = time.monotonic() + 20.0
        while (not discovered_ev.is_set() or pico_beacons == 0) and time.monotonic() < deadline:
            peer_b.send_beacon(disc_sock, "IDLE")
            peer_c.send_beacon(disc_sock, "IDLE")
            try:
                data, _ = disc_sock.recvfrom(256)
                if data.startswith(b"TOY1 "):
                    pico_beacons += 1
            except socket.timeout:
                pass
        assert pico_beacons >= 1, "Did not receive TOY1 beacon from toy_phone"
        assert discovered_ev.is_set(), f"Pico only discovered {discovered_count[0]}/2 peers"
        print(f"  [1/4] Discovery PASS: saw {pico_beacons} Pico beacon(s), Pico discovered 2 peers")

        # 2. Press CALL -> Ring-All: verify BOTH Peer B and Peer C receive INVITE
        proc.stdin.write("call\n")
        proc.stdin.flush()

        inv_b = peer_b.recv_sip(timeout_s=20.0)
        inv_c = peer_c.recv_sip(timeout_s=20.0)
        assert inv_b and inv_b.startswith("INVITE "), f"Peer B did not receive INVITE: {inv_b}"
        assert inv_c and inv_c.startswith("INVITE "), f"Peer C did not receive INVITE: {inv_c}"

        # Peer C replies 180 Ringing (stays ringing), Peer B answers 200 OK!
        via_c = sip_hdr(inv_c, "Via")
        frm_c = sip_hdr(inv_c, "From")
        to_c = sip_hdr(inv_c, "To") + ";tag=tagC"
        cid_c = sip_hdr(inv_c, "Call-ID")
        cseq_c = sip_hdr(inv_c, "CSeq")
        peer_c.send_sip(
            "SIP/2.0 180 Ringing\r\n"
            f"Via: {via_c}\r\nFrom: {frm_c}\r\nTo: {to_c}\r\n"
            f"Call-ID: {cid_c}\r\nCSeq: {cseq_c}\r\n"
            "Content-Length: 0\r\n\r\n"
        )
        peer_b.answer_invite(inv_b)

        # Wait for ACK on Peer B and CANCEL on Peer C!
        got_ack_b = False
        got_cancel_c = False
        deadline = time.monotonic() + 20.0
        while (not got_ack_b or not got_cancel_c) and time.monotonic() < deadline:
            if not got_ack_b:
                m = peer_b.recv_sip(timeout_s=0.3)
                if m and m.startswith("ACK "):
                    got_ack_b = True
            if not got_cancel_c:
                m = peer_c.recv_sip(timeout_s=0.3)
                if m and m.startswith("CANCEL "):
                    got_cancel_c = True
                    # Reply 200 OK to CANCEL + 487 Request Terminated to INVITE
                    peer_c.send_sip(
                        "SIP/2.0 200 OK\r\n"
                        f"Via: {sip_hdr(m, 'Via')}\r\nFrom: {frm_c}\r\nTo: {to_c}\r\n"
                        f"Call-ID: {cid_c}\r\nCSeq: {sip_hdr(m, 'CSeq')}\r\n"
                        "Content-Length: 0\r\n\r\n"
                    )
                    peer_c.send_sip(
                        "SIP/2.0 487 Request Terminated\r\n"
                        f"Via: {via_c}\r\nFrom: {frm_c}\r\nTo: {to_c}\r\n"
                        f"Call-ID: {cid_c}\r\nCSeq: {cseq_c}\r\n"
                        "Content-Length: 0\r\n\r\n"
                    )

        assert got_ack_b, "Peer B did not receive ACK"
        assert got_cancel_c, "Peer C did not receive CANCEL when Peer B answered!"
        print("  [2/4] Ring-All PASS: INVITE sent to Peer B & C, Peer B answered, Peer C CANCELed!")

        # Exchange real I2S G.711 RTP with Peer B and test live 1-button long-press volume cycle (50% -> 75%)
        proc.stdin.write("vol\n")
        proc.stdin.flush()
        rx1, good1, peak1 = peer_b.exchange_rtp(target_pkts=18)
        assert vol_ev.wait(timeout=5.0), "Single-button vol cycle did not change volume to 75%"
        assert good1 >= 12, f"Call 1 mic 1kHz tone failed ({good1}/{rx1})"

        # Press CALL to hang up active call (Pico sends BYE to Peer B)
        proc.stdin.write("call\n")
        proc.stdin.flush()
        bye_msg = None
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            m = peer_b.recv_sip(timeout_s=0.3)
            if m and m.startswith("BYE "):
                bye_msg = m
                break
        assert bye_msg, "Peer B did not receive BYE on CALL button hangup"
        peer_b.send_sip(
            "SIP/2.0 200 OK\r\n"
            f"Via: {sip_hdr(bye_msg, 'Via')}\r\nFrom: {sip_hdr(bye_msg, 'From')}\r\n"
            f"To: {sip_hdr(bye_msg, 'To')}\r\nCall-ID: {sip_hdr(bye_msg, 'Call-ID')}\r\n"
            f"CSeq: {sip_hdr(bye_msg, 'CSeq')}\r\nContent-Length: 0\r\n\r\n"
        )
        print(f"  [3/4] Call 1 RTP + Live 1-Btn Vol Cycle + Hangup PASS: {good1}/{rx1} 1kHz mic frames (peak={peak1})")

        # 3. Incoming Call from Peer C: verify 180 Ringing (no auto-answer), then press CALL to answer!
        time.sleep(0.5)
        call_id2 = "incoming-ring-test@peerC"
        branch2 = "z9hG4bKinc2"
        sdp2 = (
            "v=0\r\n"
            "o=peerC 2 1 IN IP4 10.0.2.2\r\n"
            "s=toy\r\n"
            "c=IN IP4 10.0.2.2\r\n"
            "t=0 0\r\n"
            f"m=audio {peer_c.rtp_port} RTP/AVP 0\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=ptime:20\r\n"
        )
        invite2 = (
            "INVITE sip:phone@10.0.2.15:5060 SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP 10.0.2.2:{peer_c.sip_port};branch={branch2};rport\r\n"
            "Max-Forwards: 70\r\n"
            f"From: <sip:{peer_c.peer_id}@10.0.2.2>;tag=incC2\r\n"
            "To: <sip:phone@10.0.2.15>\r\n"
            f"Call-ID: {call_id2}\r\n"
            "CSeq: 1 INVITE\r\n"
            f"Contact: <sip:{peer_c.peer_id}@10.0.2.2:{peer_c.sip_port}>\r\n"
            "Content-Type: application/sdp\r\n"
            f"Content-Length: {len(sdp2)}\r\n\r\n"
            + sdp2
        )
        peer_c.send_sip(invite2)

        got_180 = False
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            m = peer_c.recv_sip(timeout_s=0.3)
            if not m:
                continue
            first = m.splitlines()[0]
            assert " 200 " not in first, "Pico auto-answered before CALL button was pressed!"
            if " 180 " in first:
                got_180 = True
                break
        assert got_180 and ringing_ev.wait(timeout=5.0), "Pico did not enter Ringing state"

        # Let it ring briefly, then press CALL to answer!
        time.sleep(0.4)
        proc.stdin.write("call\n")
        proc.stdin.flush()

        ok2 = None
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            m = peer_c.recv_sip(timeout_s=0.3)
            if m and " 200 " in m.splitlines()[0] and "INVITE" in sip_hdr(m, "CSeq"):
                ok2 = m
                break
        assert ok2, "Pico did not send 200 OK after pressing CALL to answer"

        to2 = sip_hdr(ok2, "To")
        peer_c.send_sip(
            "ACK sip:phone@10.0.2.15:5060 SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP 10.0.2.2:{peer_c.sip_port};branch={branch2}ack;rport\r\n"
            "Max-Forwards: 70\r\n"
            f"From: <sip:{peer_c.peer_id}@10.0.2.2>;tag=incC2\r\n"
            f"To: {to2}\r\n"
            f"Call-ID: {call_id2}\r\n"
            "CSeq: 1 ACK\r\n"
            "Content-Length: 0\r\n\r\n"
        )

        rx2, good2, peak2 = peer_c.exchange_rtp(target_pkts=18)
        assert good2 >= 12, f"Call 2 mic 1kHz tone failed ({good2}/{rx2})"

        # Peer C hangs up with BYE -> Pico completes 2nd call and exits cleanly
        peer_c.send_sip(
            "BYE sip:phone@10.0.2.15:5060 SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP 10.0.2.2:{peer_c.sip_port};branch={branch2}bye;rport\r\n"
            "Max-Forwards: 70\r\n"
            f"From: <sip:{peer_c.peer_id}@10.0.2.2>;tag=incC2\r\n"
            f"To: {to2}\r\n"
            f"Call-ID: {call_id2}\r\n"
            "CSeq: 2 BYE\r\n"
            "Content-Length: 0\r\n\r\n"
        )
        m = peer_c.recv_sip(timeout_s=10.0)
        assert m and " 200 " in m.splitlines()[0], f"Expected 200 OK to BYE, got {m}"
        print(f"  [4/4] Incoming Ring->Answer + RTP + Remote BYE PASS: {good2}/{rx2} 1kHz mic frames (peak={peak2})")

        proc.stdin.close()
        proc.wait(timeout=30)
        rt.join(timeout=5)
        stderr_text = proc.stderr.read()
    finally:
        if proc.poll() is None:
            proc.kill()
        peer_b.close()
        peer_c.close()
        disc_sock.close()

    stdout_text = "".join(out_lines)
    if proc.returncode != 0:
        print(stdout_text)
        print(stderr_text)
        raise AssertionError(f"toy_phone exited with rc={proc.returncode}")

    call_stats = parse_kv_line(stdout_text, "TOY-CALL-STATS:")
    mem_stats = parse_kv_line(stdout_text, "PICO-STATS:")
    print(f"  Toy call stats: {call_stats}")
    print(f"  Toy mem  stats: {mem_stats}")

    # Verify I2S DAC speaker output captured 500 Hz audio (at 75% vol) with 0 L/R mismatch
    data = capture.read_bytes() if capture.exists() else b""
    pcm = struct.unpack(f"<{len(data) // 2}h", data)
    mismatches = sum(1 for l, r in zip(pcm[0::2], pcm[1::2]) if l != r)
    left = pcm[0::2]
    tone_500_frames = 0
    for off in range(0, len(left) - 159, 160):
        frame = left[off:off + 160]
        p_500 = goertzel_power(frame, 500.0)
        p_other = (goertzel_power(frame, 1000.0) + goertzel_power(frame, 350.0) +
                   goertzel_power(frame, 2300.0) + 1.0)
        if p_500 > 1e6 and p_500 > p_other * 15.0:
            tone_500_frames += 1
    print(f"  I2S amp capture: {len(left)} samples, {tone_500_frames} frames of 500 Hz, {mismatches} L/R mismatches")

    assert call_stats.get("calls") == 2, f"Expected 2 calls: {call_stats}"
    assert call_stats.get("out_inv") == 2, f"Expected 2 Ring-All INVITEs: {call_stats}"
    assert call_stats.get("out_cancel") >= 1, f"Expected CANCEL of losing peer: {call_stats}"
    assert call_stats.get("in_ring") == 1 and call_stats.get("in_ans") == 1, f"Bad incoming stats: {call_stats}"
    assert call_stats.get("vol") == 75, f"Expected final vol=75: {call_stats}"
    assert "saved speaker volume 75%" in stdout_text, "Deferred NV volume save did not run"
    assert call_stats.get("aud_udr", 0) == 0, f"Unexpected audio underruns: {call_stats}"
    assert call_stats.get("aud_ovr", 0) == 0, f"Unexpected audio overruns: {call_stats}"
    assert mismatches == 0, f"I2S L/R mismatch in {mismatches} frames"
    assert tone_500_frames >= 15, f"Insufficient 500 Hz speaker frames ({tone_500_frames})"
    assert mem_stats.get("libc_used", 999999) <= 256, f"Heap leak: {mem_stats}"
    assert mem_stats.get("app_stack_hwm", 0) >= 512, f"Low app stack HWM: {mem_stats}"
    print("  PASS: Full Toy Phone multi-peer lifecycle + I2S audio verified!")
    return mem_stats


def run_hw_self_test(sim_build: Path, verbose: bool = False) -> None:
    print("\n=== [Test 2] toy_phone Dedicated-Pin Self-Tests (LED GP18 + Tone GP20/21/19 + Left-Slot Mic GP7/8/9 -> Loopback) ===")
    capture = sim_build / "toy_hwtest_capture.raw"
    capture.unlink(missing_ok=True)

    cmd = [
        "node", str(RUN_MJS),
        "--image", str(sim_build / "toy_phone.bin"),
        "--net",
        "--stdin",
        f"--i2s-mic={MIC_BCLK},{MIC_DIN},1000,{MIC_DBFS}",
        f"--i2s-dac={AMP_BCLK},{AMP_DOUT},{capture}",
        f"--args=--spk-vol 50 --mic-gain {MIC_GAIN_DB} --timeout 30",
        "--timeout", os.environ.get("PICO_SIM_TIMEOUT", "240"),
    ]
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    out_lines = []
    ready_ev = threading.Event()
    led_done_ev = threading.Event()
    tone_done_ev = threading.Event()
    loop_done_ev = threading.Event()

    def reader():
        for line in proc.stdout:
            out_lines.append(line)
            if verbose:
                sys.stdout.write(f"  [pico] {line}")
                sys.stdout.flush()
            if "ready at 10.0.2.15:5060" in line:
                ready_ev.set()
            if "[test] LED test done" in line:
                led_done_ev.set()
            if "[test] Tone test done" in line:
                tone_done_ev.set()
            if "[test] Mic test done" in line:
                loop_done_ev.set()

    rt = threading.Thread(target=reader, daemon=True)
    rt.start()
    try:
        assert ready_ev.wait(timeout=30.0), "toy_phone did not boot for HW self-test"

        proc.stdin.write("led\n")
        proc.stdin.flush()
        assert led_done_ev.wait(timeout=60.0), "LED self-test did not finish"

        proc.stdin.write("tone\n")
        proc.stdin.flush()
        assert tone_done_ev.wait(timeout=60.0), "Tone self-test did not finish"

        proc.stdin.write("loop\n")
        proc.stdin.flush()
        assert loop_done_ev.wait(timeout=120.0), "Mic->Amp loopback self-test did not finish"

        proc.stdin.write("quit\n")
        proc.stdin.flush()
        proc.stdin.close()
        proc.wait(timeout=30)
        rt.join(timeout=5)
        stderr_text = proc.stderr.read()
    finally:
        if proc.poll() is None:
            proc.kill()

    stdout_text = "".join(out_lines)
    if proc.returncode != 0:
        print(stdout_text)
        print(stderr_text)
        raise AssertionError(f"HW self-test exited with rc={proc.returncode}")

    assert "WS2812B test: ready=1" in stdout_text and "pin=GP18" in stdout_text, (
        f"WS2812B LED test did not report ready=1 pin=GP18:\n{stdout_text}"
    )
    assert "auto-selected Left slot" in stdout_text, (
        f"Left-slot mic auto-detection did not trigger:\n{stdout_text}"
    )
    peaks = [int(m) for m in re.findall(r"\bpeak=(\d+)", stdout_text)]
    assert peaks and max(peaks) >= 8000, f"Low mic VU peaks during loopback: {peaks}"

    data = capture.read_bytes() if capture.exists() else b""
    pcm = struct.unpack(f"<{len(data) // 2}h", data)
    mismatches = sum(1 for l, r in zip(pcm[0::2], pcm[1::2]) if l != r)
    left = pcm[0::2]
    tone_440_frames = 0
    loop_1k_frames = 0
    for off in range(0, len(left) - 159, 160):
        frame = left[off:off + 160]
        p_440 = goertzel_power(frame, 440.0) + goertzel_power(frame, 480.0)
        p_1k = goertzel_power(frame, 1000.0)
        p_noise = goertzel_power(frame, 2300.0) + 1.0
        if p_440 > 1e6 and p_440 > (p_1k + p_noise) * 10.0:
            tone_440_frames += 1
        elif p_1k > 1e6 and p_1k > (p_440 + p_noise) * 15.0:
            loop_1k_frames += 1

    mem_stats = parse_kv_line(stdout_text, "PICO-STATS:")
    print(f"  HW test DAC capture: {len(left)} samples, {tone_440_frames} tone frames (440+480 Hz), "
          f"{loop_1k_frames} loopback frames (1 kHz), {mismatches} L/R mismatches, mic peak={max(peaks)}")
    print(f"  HW test mem stats  : {mem_stats}")

    assert mismatches == 0, f"I2S DAC L/R mismatch in {mismatches} frames"
    assert tone_440_frames >= 50, f"Insufficient 440+480 Hz test tone frames ({tone_440_frames})"
    assert loop_1k_frames >= 100, f"Insufficient 1 kHz mic->amp loopback frames ({loop_1k_frames})"
    assert mem_stats.get("libc_used", 999999) <= 256, f"Heap leak after repeated PIO open/close: {mem_stats}"
    print("  PASS: Dedicated-pin LED, tone player, Left-slot mic, and mic->amp loopback all verified!")


def run_parent_lock_test(sim_build: Path, verbose: bool = False) -> None:
    print("\n=== [Test 3] toy_phone Parent-Lock + Boot Volume Setup Mode ===")
    cmd = [
        "node", str(RUN_MJS),
        "--image", str(sim_build / "toy_phone.bin"),
        "--net",
        "--stdin",
        "--args=--parent-lock --boot-vol-setup --spk-vol 50 --timeout 20",
        "--timeout", os.environ.get("PICO_SIM_TIMEOUT", "120"),
    ]
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    out_lines = []
    boot_setup_ev = threading.Event()
    saved_ev = threading.Event()
    ready_ev = threading.Event()
    status_ev = threading.Event()

    def reader():
        for line in proc.stdout:
            out_lines.append(line)
            if verbose:
                sys.stdout.write(f"  [pico] {line}")
                sys.stdout.flush()
            if "Boot Volume Setup Mode" in line:
                boot_setup_ev.set()
            if "saved speaker volume 75%" in line:
                saved_ev.set()
            if "ready at 10.0.2.15:5060" in line:
                ready_ev.set()
            if "TOY-STATUS:" in line:
                status_ev.set()

    rt = threading.Thread(target=reader, daemon=True)
    rt.start()
    try:
        assert boot_setup_ev.wait(timeout=20.0), "Did not enter Boot Volume Setup Mode"
        # Press CALL once during boot setup: 50% -> 75%
        proc.stdin.write("call\n")
        proc.stdin.flush()
        # Wait for 3.5 s inactivity auto-save + 240 ms save chime + normal boot
        assert saved_ev.wait(timeout=90.0), "Did not save 75% volume after boot setup"
        assert ready_ev.wait(timeout=30.0), "Did not continue to normal SIP boot"

        # Verify runtime volume changes are blocked under --parent-lock
        proc.stdin.write("vol\nvol-\nvol+\nstatus\nquit\n")
        proc.stdin.flush()
        assert status_ev.wait(timeout=15.0), "Did not receive TOY-STATUS"
        proc.stdin.close()
        proc.wait(timeout=20)
        rt.join(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()

    stdout_text = "".join(out_lines)
    status_kv = parse_kv_line(stdout_text, "TOY-STATUS:")
    print(f"  Parent-lock status: {status_kv}")
    assert proc.returncode == 0, f"parent-lock test failed rc={proc.returncode}\n{stdout_text}"
    assert status_kv.get("vol") == 75, f"Expected vol=75 locked, got {status_kv}"
    assert status_kv.get("lock") == 1, f"Expected lock=1, got {status_kv}"
    print("  PASS: Boot Volume Setup saved 75% and parent-lock blocked runtime volume changes!")


def check_toy_footprint(wifi_build: Path, sim_mem_stats: dict) -> None:
    print("\n=== [Test 4] RP2040 Flash (2 MB) & SRAM (264 KB) Footprint Gate (wifi/toy_phone.elf) ===")
    elf = wifi_build / "toy_phone.elf"
    secs = elf_sections(elf)

    sock_obj = list(wifi_build.glob("CMakeFiles/toy_phone.dir/**/lwip/src/api/sockets.c.o"))
    assert sock_obj, f"Could not find lwIP sockets.c.o under {wifi_build}"
    nm_out = subprocess.check_output(["arm-none-eabi-nm", "-u", str(sock_obj[0])], text=True)
    undef_syms = {line.split()[-1] for line in nm_out.splitlines() if line.strip()}
    assert "__errno" in undef_syms and "errno" not in undef_syms, (
        f"lwIP sockets.c.o has split errno symbols: {sorted(undef_syms)}"
    )

    flash_bytes = (
        secs.get(".boot2", 0) + secs.get(".text", 0) + secs.get(".rodata", 0)
        + secs.get(".binary_info", 0) + secs.get(".data", 0)
    )
    static_ram = secs.get(".ram_vector_table", 0) + secs.get(".data", 0) + secs.get(".bss", 0)
    boot_stacks = 8192
    heap_peak = sim_mem_stats.get("libc_peak", 0)
    est_peak_sram = static_ram + heap_peak + boot_stacks
    sram_total = 264 * 1024
    headroom = sram_total - est_peak_sram

    print(f"  wifi/toy_phone.elf Flash      : {flash_bytes:,} B ({flash_bytes/1024:.1f} KB / 2,048 KB)")
    print(f"  wifi/toy_phone.elf Static RAM : {static_ram:,} B ({static_ram/1024:.1f} KB)")
    print(f"    (includes CYW43 Wi-Fi, AP DHCP server, WS2812B PIO, lwIP, FreeRTOS, 5 KB I2S DMA)")
    print(f"  Measured active-call heap     : {heap_peak:,} B ({heap_peak/1024:.1f} KB peak)")
    print(f"  Estimated peak total SRAM     : {est_peak_sram:,} B ({est_peak_sram/1024:.1f} KB / 264.0 KB)")
    print(f"  Remaining SRAM headroom       : {headroom:,} B ({headroom/1024:.1f} KB)")

    assert flash_bytes <= 1500 * 1024, f"Flash exceeded 1500 KB budget: {flash_bytes}"
    assert est_peak_sram <= sram_total - 20 * 1024, (
        f"Peak SRAM too close to 264 KB limit: {est_peak_sram} B (headroom {headroom} B)"
    )
    print("  PASS: Toy Phone Flash and SRAM budgets comfortably within RP2040 limits!")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sim-build", required=True, type=Path)
    ap.add_argument("--wifi-build", required=True, type=Path)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    mem_stats = run_toy_phone_test(args.sim_build, verbose=args.verbose)
    run_hw_self_test(args.sim_build, verbose=args.verbose)
    run_parent_lock_test(args.sim_build, verbose=args.verbose)
    check_toy_footprint(args.wifi_build, mem_stats)
    print("\nALL TOY PHONE AUTONOMOUS CHECKS PASSED!")


if __name__ == "__main__":
    main()
