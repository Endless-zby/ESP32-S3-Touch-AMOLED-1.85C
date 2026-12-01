#!/usr/bin/env python3
"""Measure how fast the Realtime API streams TTS audio compared with real time.
No audio is played. Usage: qwen_tts_rate_probe.py <host> <model> <keyfile> [seconds-of-speech]
Prints, per response.audio.delta: wall time since the first delta, cumulative audio seconds,
and the arrival/realtime ratio. A ratio below 1.0 means the device must buffer or stutter."""
import sys, ssl, socket, json, base64, os, struct, time

host, model, keyfile = sys.argv[1], sys.argv[2], sys.argv[3]
want = int(sys.argv[4]) if len(sys.argv) > 4 else 20
key = open(keyfile).read().strip()
RATE = 24000

ctx = ssl.create_default_context()
t_conn = time.time()
s = ctx.wrap_socket(socket.create_connection((host, 443), timeout=20), server_hostname=host)
path = f"/api-ws/v1/realtime?model={model}"
wskey = base64.b64encode(os.urandom(16)).decode()
s.send((f"GET {path} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {wskey}\r\nSec-WebSocket-Version: 13\r\nAuthorization: Bearer {key}\r\n\r\n").encode())
buf = b""
while b"\r\n\r\n" not in buf:
    d = s.recv(4096)
    if not d: break
    buf += d
head, _, rest = buf.partition(b"\r\n\r\n")
print("HANDSHAKE:", head.split(b"\r\n")[0].decode(), f"({(time.time()-t_conn)*1000:.0f} ms)")
if b" 101 " not in head.split(b"\r\n")[0]:
    print(head.decode(errors="replace")); sys.exit(1)
s.settimeout(0.2)
rx = bytearray(rest)

def send(obj):
    data = json.dumps(obj, ensure_ascii=False).encode()
    mask = os.urandom(4)
    hdr = bytes([0x81]); n = len(data)
    if n < 126: hdr += bytes([0x80 | n])
    elif n < 65536: hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
    else: hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
    s.send(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

frag = b""
def events(timeout):
    global rx, frag
    end = time.time() + timeout
    while time.time() < end:
        while True:
            if len(rx) < 2: break
            b0, b1 = rx[0], rx[1]
            fin, op = b0 & 0x80, b0 & 0x0F
            ln = b1 & 0x7F; off = 2
            if ln == 126:
                if len(rx) < 4: break
                ln = struct.unpack(">H", rx[2:4])[0]; off = 4
            elif ln == 127:
                if len(rx) < 10: break
                ln = struct.unpack(">Q", rx[2:10])[0]; off = 10
            if len(rx) < off + ln: break
            payload = bytes(rx[off:off+ln]); del rx[:off+ln]
            if op == 0x8: print("CLOSE", payload[2:].decode(errors="replace")); return
            if op in (0x9, 0xA): continue
            frag += payload
            if not fin: continue
            data, frag = frag, b""
            try: yield json.loads(data), len(data)
            except Exception: pass
        try:
            d = s.recv(65536)
            if not d: return
            rx += d
        except socket.timeout:
            pass

send({"type": "session.update", "session": {
    "modalities": ["text", "audio"],
    "instructions": "你是酒店客房语音助手，语气自然。",
    "input_audio_format": "pcm16", "output_audio_format": os.environ.get("OUT_FMT","pcm16"),
    "turn_detection": {"type": "server_vad"},
    "enable_search": True, "search_options": {"enable_source": True}}})
for ev, n in events(5):
    if ev.get("type") == "session.updated": print("session.updated out=", ev["session"].get("output_audio_format")); break
    if ev.get("type") == "error": print("ERROR", ev["error"].get("message")); sys.exit(2)

send({"type": "conversation.item.create", "item": {"type": "message", "role": "user",
      "content": [{"type": "input_text", "text": "（客人刚唤醒了设备）"}]}})
if os.environ.get("ASSIST_ITEM"):
    send({"type": "conversation.item.create", "item": {"type": "message", "role": "assistant",
          "content": [{"type": "output_text", "text": os.environ["ASSIST_ITEM"]}]}})
    for ev, n in events(3):
        if ev.get("type") in ("conversation.item.created", "error"):
            print("assistant item ->", ev.get("type"), (ev.get("error") or {}).get("message", "")); break
send({"type": "response.create", "response": {
    "instructions": f"请用大约{want}秒钟，连续介绍一下酒店客房里常见的设施和服务，不要停顿，不要列表。"}})
t0 = None; audio = 0.0; frames = 0; last_print = 0.0; gaps = []
t_create = time.time(); last_arrival = None
for ev, n in events(90):
    t = ev.get("type")
    if t == "response.audio.delta":
        now = time.time()
        if t0 is None:
            t0 = now; print(f"first audio after {(now-t_create)*1000:.0f} ms")
        raw = base64.b64decode(ev["delta"])
        if frames == 0: print("first delta bytes:", raw[:16].hex(), "len", len(raw))
        dump = os.environ.get("DUMP")
        if dump: open(dump, "ab").write(raw)
        pcm = len(raw)
        audio += pcm / 2 / RATE; frames += 1
        if last_arrival is not None: gaps.append(now - last_arrival)
        last_arrival = now
        wall = now - t0
        if wall - last_print >= 1.0 or frames <= 3:
            last_print = wall
            lead = audio - wall
            print(f"  t={wall:5.1f}s audio={audio:5.1f}s frame={n:6d}B lead={lead:+5.1f}s ratio={audio/max(wall,0.05):.2f}")
    elif t == "response.done":
        wall = time.time() - t0 if t0 else 0
        print(f"done: audio={audio:.1f}s arrived in {wall:.1f}s  ratio={audio/max(wall,0.05):.2f}  frames={frames}  "
              f"max gap between frames={max(gaps)*1000 if gaps else 0:.0f} ms  gaps>300ms={sum(1 for g in gaps if g>0.3)}")
        break
    elif t == "error":
        print("ERROR", ev); break
