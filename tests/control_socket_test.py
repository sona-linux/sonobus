#!/usr/bin/env python3
"""SonoBus's control socket, end to end: three headless SonoBus instances
(Alice, Bob and Carol), each with a private PipeWire of its own, meet on a
private connection server (sonobus-aooserver) and send sound to each other.

    tests/private.sh tests/control-socket-test.sh SONOBUS AOOSERVER

(control-socket-test.sh says more.) Alice plays a 440 Hz tone into her
made-up microphone; Bob's and Carol's made-up speakers are recorded and the
tone is measured. What is checked:
  - the list of send qualities (Opus at its bitrates, PCM 16, 24, 32 bit);
  - Alice's send quality, for everyone and for one person, really reaches
    the other side (the format Bob receives), and so does the quality Carol
    asks Alice to send her; mono and stereo too;
  - Alice muting her sending, and her microphone level, change what Bob
    hears; Bob's volume, pan and mute for Alice change only what Bob hears,
    not what Carol hears; Alice not sending to Carol silences only Carol;
    Bob muting everyone silences Bob;
  - hearing yourself, with its level;
  - the jitter buffer: fixed in milliseconds holds while sound flows,
    automatic, and reset buffer;
  - the metronome, recording with the chosen format and bits, the packet
    counts and their reset, the audio device's buffer sizes;
  - after quitting and starting again, the choices are kept: send quality,
    mono or stereo, metronome, recording, and for each person their
    volume, pan, buffer and send quality.
"""

import os
import sys
import time
import wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sbtest import (Sound, SonoBus, background, check, failures, heard,  # noqa: E402
                    proved_private, stop_all, wait_for)

SILENT = -60.0   # dBFS: below this the tone is not there


def setup_audio(sb):
    r = sb.call("set_audio", type="ALSA", input="PipeWire Sound Server",
                output="PipeWire Sound Server")
    return r.get("ok") and r.get("running")


def join(sb, port, user):
    r = sb.call("connect", server=f"127.0.0.1:{port}", group="h17band", username=user)
    if not r.get("ok"):
        return False
    return bool(sb.wait_event("group_joined", 15, lambda e: e.get("ok")))


def all_connected(sb, names):
    def ok():
        ps = sb.call("peers").get("peers", [])
        got = {p["name"]: p for p in ps}
        return all(n in got and got[n].get("connected") for n in names)
    if wait_for(ok, 30, 0.5):
        return True
    print("      peers:", [(p.get("name"), p.get("connected"), p.get("receiving"))
                           for p in sb.call("peers").get("peers", [])])
    return False


def settle(seconds=1.5):
    time.sleep(seconds)


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    binary, aooserver, top = sys.argv[1:]
    proved_private()
    folders = {n: os.path.join(top, n) for n in ("alice", "bob", "carol", "server")}
    for f in folders.values():
        os.makedirs(f, exist_ok=True)
    sounds = {n: Sound(folders[n]) for n in ("alice", "bob", "carol")}
    for n, s in sounds.items():
        check(s.start(), f"{n}'s private sound system has made-up speakers and microphone")
    port = 23998
    background([aooserver, "-p", str(port)], sounds["alice"].env,
               open(os.path.join(folders["server"], "aooserver.log"), "w"))
    time.sleep(0.5)

    names = {"alice": "Alice", "bob": "Bob", "carol": "Carol"}
    sb = {n: SonoBus(binary, sounds[n], names[n]) for n in names}
    for n, s in sb.items():
        s.start()
        check(setup_audio(s), f"{names[n]}'s SonoBus plays and records through her or his own PipeWire")
    alice, bob, carol = sb["alice"], sb["bob"], sb["carol"]

    # ---------- the qualities SonoBus offers ----------
    r = alice.call("formats")
    fmts = r.get("formats", [])
    names_list = [f.get("name") for f in fmts]
    check(r.get("ok") and "PCM 16 bit" in names_list and "PCM 24 bit" in names_list
          and "PCM 32 bit float" in names_list and "96 kbps/ch" in names_list
          and all(f.get("codec") in ("opus", "pcm") for f in fmts),
          f"formats lists Opus at its bitrates and PCM 16, 24 and 32 bit ({names_list})")
    opus = [f for f in fmts if f.get("codec") == "opus"]
    check(opus and all(isinstance(f.get("kbps"), int) for f in opus)
          and any(f.get("recommended") is False for f in opus)
          and any(f.get("recommended") is True for f in opus),
          "each Opus quality says its kilobits per channel, and the low ones are not recommended")

    # set the qualities before joining, so all start the same
    for s in sb.values():
        s.call("set_send", quality="96 kbps/ch", channels="stereo")
    st = alice.call("status")
    check(st.get("send_quality_name") == "96 kbps/ch" and st.get("send_channels") == "stereo",
          f"status says the send quality and stereo ({st.get('send_quality_name')}, {st.get('send_channels')})")

    for n, s in sb.items():
        check(join(s, port, names[n]), f"{names[n]} joins the group on the private server")
    for n, s in sb.items():
        others = [names[m] for m in names if m != n]
        check(all_connected(s, others), f"{names[n]} is connected with {', '.join(others)}")

    # nobody but Alice makes a sound
    for s in (bob, carol):
        s.call("set_mic", muted=True)
    sounds["alice"].play_tone(440, -12)
    settle(3)

    # ---------- send quality reaches the other side ----------
    def incoming(listener, who):
        p = listener.peer(who) or {}
        return p.get("incoming_quality")

    r = alice.call("set_send", quality="PCM 24 bit")
    check(r.get("ok"), "set_send quality PCM 24 bit is taken")
    check(wait_for(lambda: incoming(bob, "Alice") == "PCM 24 bit"
                   and incoming(carol, "Alice") == "PCM 24 bit", 8),
          f"Bob and Carol now receive Alice in PCM 24 bit ({incoming(bob, 'Alice')}, {incoming(carol, 'Alice')})")
    p = alice.peer("Bob") or {}
    check(p.get("send_quality_name") == "PCM 24 bit", "Alice's line for Bob says she sends PCM 24 bit")
    r = alice.call("set_peer", peer="Bob", send_quality="pcm16")
    check(r.get("ok") and (r.get("peer") or {}).get("send_quality_name") == "PCM 16 bit",
          "set_peer send_quality PCM 16 bit for Bob alone")
    check(wait_for(lambda: incoming(bob, "Alice") == "PCM 16 bit", 8)
          and incoming(carol, "Alice") == "PCM 24 bit",
          f"Bob receives PCM 16 bit, Carol still PCM 24 bit ({incoming(bob, 'Alice')}, {incoming(carol, 'Alice')})")
    r = alice.call("set_send", quality=5)   # by number, from formats
    want = fmts[5]["name"] if len(fmts) > 5 else "?"
    check(wait_for(lambda: incoming(bob, "Alice") == want and incoming(carol, "Alice") == want, 8),
          f"quality given by its number ({want}) reaches both")

    # ---------- the quality Carol asks Alice to send her ----------
    r = carol.call("set_peer", peer="Alice", receive_quality="PCM 32 bit float")
    check(r.get("ok") and (r.get("peer") or {}).get("receive_quality_name") == "PCM 32 bit float",
          "Carol asks Alice for PCM 32 bit float")
    check(wait_for(lambda: incoming(carol, "Alice") == "PCM 32 bit float", 8),
          f"Carol now receives Alice in PCM 32 bit float ({incoming(carol, 'Alice')})")
    check(wait_for(lambda: (alice.peer("Carol") or {}).get("send_quality_name") == "PCM 32 bit float", 5),
          "Alice's line for Carol says she sends what Carol asked for")
    check(incoming(bob, "Alice") == want, "Bob's quality did not change with Carol's request")
    r = carol.call("set_peer", peer="Alice", receive_quality="none")
    check(r.get("ok") and (r.get("peer") or {}).get("receive_quality") == -1,
          "receive_quality none takes the request back (no preference)")
    alice.call("set_send", quality="96 kbps/ch")
    check(wait_for(lambda: incoming(bob, "Alice") == "96 kbps/ch"
                   and incoming(carol, "Alice") == "96 kbps/ch", 8), "back to 96 kbps/ch for both")
    r = alice.call("set_send", quality="pcm 8 bit")
    check(not r.get("ok") and r.get("error"), f"an unknown quality is refused in words ({r.get('error')})")

    # ---------- mono and stereo ----------
    alice.call("set_send", channels="mono")
    check(wait_for(lambda: (bob.peer("Alice") or {}).get("channels") == 1, 8),
          "Alice sends mono: Bob receives one channel")
    check(alice.call("status").get("send_channels") == "mono", "status says mono")
    alice.call("set_send", channels="stereo")
    check(wait_for(lambda: (bob.peer("Alice") or {}).get("channels") == 2, 8),
          "Alice sends stereo: Bob receives two channels")
    settle(2)

    # ---------- what Bob and Carol hear ----------
    _l, _r, base_b = heard(sounds["bob"])
    _l, _r, base_c = heard(sounds["carol"])
    check(base_b > -30 and base_c > -30, f"Bob and Carol hear Alice's tone ({base_b:.1f}, {base_c:.1f} dBFS)")

    alice.call("set_mic", muted=True)
    settle()
    _l, _r, b = heard(sounds["bob"])
    check(b < SILENT, f"Alice mutes her sending: Bob hears nothing ({b:.1f} dBFS)")
    st = alice.call("status")
    check(st.get("mic_muted") is True, "status says Alice's sending is muted")
    alice.call("set_send", muted=False)
    b = wait_for(lambda: (lambda x: x if abs(x - base_b) < 2 else None)(heard(sounds["bob"])[2]), 8) or -120
    check(abs(b - base_b) < 2, f"set_send muted false: Bob hears her again ({b:.1f} dBFS)")

    alice.call("set_mic", gain_db=-6)
    settle()
    _l, _r, b = heard(sounds["bob"])
    check(abs((base_b - b) - 6) < 1.5, f"Alice's microphone at -6 dB: Bob hears 6 dB less ({base_b - b:.1f} dB)")
    alice.call("set_mic", gain_db=0)

    r = bob.call("set_peer", peer="Alice", gain_db=-6)
    settle()
    _l, _r, b = heard(sounds["bob"])
    _l, _r, c = heard(sounds["carol"])
    heard_db = (r.get("peer") or {}).get("heard_gain_db", -12)
    check(abs((base_b - b) + heard_db) < 1.5,
          f"Bob turns Alice down: he hears {base_b - b:.1f} dB less (heard_gain_db {heard_db})")
    check(abs(c - base_c) < 1.5, f"Carol still hears Alice as before ({c:.1f} dBFS)")
    bob.call("set_peer", peer="Alice", gain=1.0)

    bob.call("set_peer", peer="Alice", muted=True)
    settle(2)
    _l, _r, b = heard(sounds["bob"])
    _l, _r, c = heard(sounds["carol"])
    check(b < SILENT and c > -30, f"Bob mutes Alice: he hears nothing, Carol still does ({b:.1f}, {c:.1f})")
    bob.call("set_peer", peer="Alice", muted=False)
    check(wait_for(lambda: heard(sounds["bob"])[2] > -30, 8), "Bob unmutes Alice: he hears her again")

    # pan, Bob's own
    r = bob.call("set_peer", peer="Alice", pan=-1.0)
    check(r.get("ok") and abs((r.get("peer") or {}).get("pan", 0) + 1.0) < 0.01, "set_peer pan -1 is taken")
    settle()
    left, right, _b = heard(sounds["bob"])
    check(left - right > 20, f"Alice panned left: Bob hears her on the left ({left:.1f}, {right:.1f} dBFS)")
    bob.call("set_peer", peer="Alice", pan=1.0)
    settle()
    left, right, _b = heard(sounds["bob"])
    check(right - left > 20, f"Alice panned right: Bob hears her on the right ({left:.1f}, {right:.1f})")
    # Alice in mono: the pan works the same
    alice.call("set_send", channels="mono")
    wait_for(lambda: (bob.peer("Alice") or {}).get("channels") == 1, 8)
    bob.call("set_peer", peer="Alice", pan=-1.0)
    settle()
    left, right, _b = heard(sounds["bob"])
    check(left - right > 20, f"Alice in mono, panned left: Bob hears her on the left ({left:.1f}, {right:.1f})")
    alice.call("set_send", channels="stereo")
    wait_for(lambda: (bob.peer("Alice") or {}).get("channels") == 2, 8)
    bob.call("set_peer", peer="Alice", pan=1.0)
    settle()
    lc, rc, _c = heard(sounds["carol"])
    check(abs(lc - rc) < 3, f"Carol's pan did not change ({lc:.1f}, {rc:.1f})")
    bob.call("set_peer", peer="Alice", pan=0.0)
    settle()
    left, right, _b = heard(sounds["bob"])
    check(abs(left - right) < 3, f"pan 0: both sides again ({left:.1f}, {right:.1f})")
    r = bob.call("set_peer", peer="Alice", pan=3)
    check(not r.get("ok"), "a pan beyond -1 to 1 is refused")

    # Alice stops sending to Carol only
    r = alice.call("set_peer", peer="Carol", sending=False)
    check(r.get("ok") and (r.get("peer") or {}).get("sending_allowed") is False,
          "set_peer sending false for Carol")
    settle(2)
    _l, _r, b = heard(sounds["bob"])
    _l, _r, c = heard(sounds["carol"])
    check(c < SILENT and b > -30, f"Alice sends to Bob, not to Carol ({b:.1f}, {c:.1f} dBFS)")
    alice.call("set_peer", peer="Carol", sending=True)
    check(wait_for(lambda: heard(sounds["carol"])[2] > -30, 8), "sending to Carol again: she hears Alice")

    # Bob mutes everyone
    r = bob.call("set_output", muted=True)
    settle(2)
    _l, _r, b = heard(sounds["bob"])
    check(r.get("output_muted") is True and b < SILENT, f"Bob mutes everyone: he hears nothing ({b:.1f})")
    bob.call("set_output", muted=False)
    check(wait_for(lambda: heard(sounds["bob"])[2] > -30, 8), "Bob unmutes everyone: he hears Alice again")

    # ---------- hearing yourself ----------
    _l, _r, a = heard(sounds["alice"])
    check(a < SILENT, f"Alice does not hear herself to start with ({a:.1f})")
    r = alice.call("set_monitor", on=True, level=0.5)
    settle()
    _l, _r, a = heard(sounds["alice"])
    check(r.get("monitor_on") and a > -40, f"Alice hears herself at half level ({a:.1f} dBFS)")
    alice.call("set_monitor", level=1.0)
    settle()
    _l, _r, a2 = heard(sounds["alice"])
    check(abs((a2 - a) - 6) < 1.5, f"hear myself at full level is 6 dB louder ({a2 - a:.1f} dB)")
    alice.call("set_monitor", on=False)
    settle()
    _l, _r, a = heard(sounds["alice"])
    check(a < SILENT, f"hear myself off: silent again ({a:.1f})")

    # ---------- the jitter buffer ----------
    r = bob.call("set_peer", peer="Alice", buffer_mode="manual", buffer_ms=60)
    check(r.get("ok"), "Bob fixes his buffer for Alice at 60 milliseconds")
    time.sleep(6)
    p = bob.peer("Alice") or {}
    check(p.get("buffer_mode") == "manual" and abs(p.get("buffer_ms", 0) - 60) < 3,
          f"after 6 seconds of sound it is still fixed at 60 ms ({p.get('buffer_mode')}, {p.get('buffer_ms')})")
    _l, _r, b = heard(sounds["bob"])
    check(b > -30, "and the sound still comes through")
    bob.call("set_peer", peer="Alice", buffer_ms=250)
    p = bob.peer("Alice") or {}
    check(abs(p.get("buffer_ms", 0) - 250) < 3, f"fixed at 250 ms ({p.get('buffer_ms')})")
    r = bob.call("set_peer", peer="Alice", reset_buffer=True)
    p = r.get("peer") or {}
    check(r.get("ok") and p.get("buffer_ms", 999) < 30,
          f"reset buffer brings it to the smallest ({p.get('buffer_ms')} ms)")
    bob.call("set_peer", peer="Alice", buffer_mode="auto", buffer_ms=250)
    r = bob.call("reset_buffer")
    check(r.get("ok") and r.get("reset", 0) >= 1, f"reset_buffer for everyone on automatic ({r.get('reset')})")
    p = bob.peer("Alice") or {}
    check(p.get("buffer_mode") == "auto" and p.get("buffer_ms", 999) < 100,
          f"automatic again, and smaller after the reset ({p.get('buffer_ms')} ms)")

    # ---------- packet counts ----------
    p = bob.peer("Alice") or {}
    check(p.get("packets_received", 0) > 100 and "packet_loss_percent" in p and "packets_sent" in p,
          f"packets received and lost are counted ({p.get('packets_received')}, {p.get('packet_loss_percent')}%)")
    r = bob.call("set_peer", peer="Alice", reset_stats=True)
    p = r.get("peer") or {}
    check(r.get("ok") and p.get("packets_received_since_reset", 999999) < 100 and p.get("packets_dropped", 1) == 0
          and p.get("packet_loss_percent") == 0,
          f"reset_stats starts the counts again ({p.get('packets_received_since_reset')}, {p.get('packet_loss_percent')}%)")
    time.sleep(1)
    p = bob.peer("Alice") or {}
    check(p.get("packets_received_since_reset", 0) > 50, "and counts on from there")

    # ---------- metronome ----------
    r = alice.call("set_metronome", on=True, tempo=133, level=0.4, send=True)
    st = alice.call("status")
    check(st.get("metronome_on") and abs(st.get("metronome_tempo", 0) - 133) < 0.1
          and abs(st.get("metronome_level", 0) - 0.4) < 0.01 and st.get("metronome_sent") is True,
          "status says the metronome is on, 133 a minute, level 0.4, sent to the others")
    alice.call("set_mic", input_muted=True)    # her microphone is silenced: only the metronome is sent
    settle(2)
    left, right = sounds["bob"].record(2.0)
    from sbtest import rms_db
    m = rms_db(left)
    check(m > -60, f"Bob hears Alice's metronome ({m:.1f} dBFS)")
    alice.call("set_metronome", on=False)
    alice.call("set_mic", input_muted=False)

    # ---------- recording ----------
    recdir = os.path.join(folders["bob"], "rec")
    r = bob.call("set_recording", format="wav", bits=24, what=["mix", "self"], folder=recdir)
    check(r.get("ok") and r.get("record_format") == "wav" and r.get("record_bits") == 24
          and sorted(r.get("record_what", [])) == ["mix", "self"],
          f"set_recording wav, 24 bit, the mix and yourself ({r.get('record_format')}, {r.get('record_bits')}, {r.get('record_what')})")
    r = bob.call("record_start")
    f = r.get("file", "")
    check(r.get("ok") and f.endswith(".wav") and f.startswith(recdir), f"recording starts in the chosen folder as WAV ({f})")
    time.sleep(2)
    r = bob.call("record_stop")
    check(r.get("ok") and r.get("seconds", 0) > 1, "recording stops")
    try:
        with wave.open(f) as w:
            bits, frames = w.getsampwidth() * 8, w.getnframes()
    except (OSError, wave.Error, EOFError):
        bits, frames = 0, 0
    check(bits == 24 and frames > 48000, f"the file is 24 bit WAV with sound in it ({bits} bit, {frames} frames)")
    others = [x for x in (os.listdir(recdir) if os.path.isdir(recdir) else []) if x != os.path.basename(f)]
    check(len(others) >= 1, f"a second file, of Bob himself, was made too ({others})")

    # ---------- the audio device ----------
    r = bob.call("audio")
    check(r.get("ok") and r.get("buffer_sizes") and r.get("buffer_size") in r.get("buffer_sizes", []),
          f"audio lists the buffer sizes the device offers ({r.get('buffer_sizes')})")

    # ---------- choices are kept ----------
    alice.call("set_send", quality="PCM 24 bit", channels="mono")
    alice.call("set_metronome", tempo=111, level=0.3, send=False)
    # (a person's pan follows their own layout when they change between mono
    # and stereo, as in SonoBus's window; so Bob waits for her mono first)
    wait_for(lambda: (bob.peer("Alice") or {}).get("channels") == 1, 8)
    bob.call("set_peer", peer="Alice", gain_db=-3, pan=-0.5, buffer_mode="manual", buffer_ms=45,
             send_quality="PCM 16 bit")
    time.sleep(1)
    for s in (alice, bob):
        check(s.quit() == 0, f"{s.name} quits cleanly")
    for s in (alice, bob):
        s.events.clear()
        s.start()
        setup_audio(s)
    st = alice.call("status")
    check(st.get("send_quality_name") == "PCM 24 bit" and st.get("send_channels") == "mono"
          and abs(st.get("metronome_tempo", 0) - 111) < 0.1 and abs(st.get("metronome_level", 0) - 0.3) < 0.01
          and st.get("metronome_sent") is False,
          "Alice's send quality, mono and metronome are kept after a restart")
    st = bob.call("status")
    check(st.get("record_format") == "wav" and st.get("record_bits") == 24
          and sorted(st.get("record_what", [])) == ["mix", "self"],
          "Bob's recording choices are kept after a restart")
    for s in (alice, bob):
        join(s, port, s.name)
    check(all_connected(bob, ["Alice", "Carol"]), "Bob is back with Alice and Carol")
    p = wait_for(lambda: bob.peer("Alice"), 10) or {}
    check(abs(p.get("gain_db", 0) + 3) < 0.2 and abs(p.get("pan", 0) + 0.5) < 0.02
          and p.get("buffer_mode") == "manual" and abs(p.get("buffer_ms", 0) - 45) < 3
          and p.get("send_quality_name") == "PCM 16 bit",
          f"Bob's settings for Alice are kept: volume, pan, buffer, quality ({p.get('gain_db')}, "
          f"{p.get('pan')}, {p.get('buffer_mode')}, {p.get('buffer_ms')}, {p.get('send_quality_name')})")

    # ---------- public groups ----------
    carol.call("disconnect")
    r = carol.call("connect", server=f"127.0.0.1:{port}", group="h17open", username="Carol", public=True)
    check(r.get("ok") and carol.wait_event("group_joined", 15, lambda e: e.get("ok")),
          "Carol starts a public group")
    alice.call("disconnect")
    alice.events.clear()
    r = alice.call("public_groups", server=f"127.0.0.1:{port}", username="Alice")
    check(r.get("ok") and r.get("watching"), "Alice asks for the server's public groups without joining one")
    check(bool(alice.wait_event("connected", 15, lambda e: e.get("ok"))), "she is connected to the server")
    ev = alice.wait_event("public_group", 15, lambda e: e.get("group") == "h17open")
    check(ev is not None and ev.get("count") == 1, f"she is told of Carol's public group, with one person ({ev})")
    r = alice.call("public_groups")
    groups = {g.get("group"): g.get("count") for g in r.get("groups", [])}
    check(groups.get("h17open") == 1 and "h17band" not in groups,
          f"the list has the public group and not the private one ({groups})")
    check(not alice.call("status").get("group"), "she has not joined a group by looking")
    r = alice.call("connect", server=f"127.0.0.1:{port}", group="h17open", username="Alice", public=True)
    check(r.get("ok") and alice.wait_event("group_joined", 15, lambda e: e.get("ok")),
          "Alice joins the public group")
    check(all_connected(alice, ["Carol"]), "and is connected with Carol there")

    # ---------- options ----------
    r = carol.call("set_options", default_peer_level=0.5)
    check(r.get("ok") and abs(r.get("default_peer_level", 0) - 0.5) < 0.01,
          "set_options default_peer_level 0.5")
    r = carol.call("set_options", udp_port=80)
    check(not r.get("ok"), "a UDP port below 1024 is refused")
    r = carol.call("set_options", udp_port=24555)
    check(r.get("ok") and r.get("udp_port") == 24555 and r.get("udp_local_port") == 24555,
          f"set_options udp_port: SonoBus now uses that port ({r.get('udp_local_port')})")

    for s in sb.values():
        s.quit()
    return 0


if __name__ == "__main__":
    code = 1
    try:
        code = main()
    finally:
        stop_all()
    if failures:
        print(f"{len(failures)} FAILED:")
        for f in failures:
            print("  " + f)
        sys.exit(1)
    if code == 0:
        print("All control socket checks passed.")
    sys.exit(code)
