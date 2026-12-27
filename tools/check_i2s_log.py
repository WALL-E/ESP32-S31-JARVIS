import sys, time, serial

port = sys.argv[1] if len(sys.argv) > 1 else "COM3"
dur = float(sys.argv[2]) if len(sys.argv) > 2 else 30.0

s = serial.Serial(port, 115200, timeout=0.2)
# Hard reset through the auto-reset circuit (EN low via RTS, IO0 high via DTR)
s.dtr = False
s.rts = True
time.sleep(0.15)
s.rts = False
s.dtr = False

end = time.time() + dur
buf = b""
lines = []
while time.time() < end:
    chunk = s.read(4096)
    if not chunk:
        continue
    buf += chunk
    while b"\n" in buf:
        raw, buf = buf.split(b"\n", 1)
        line = raw.decode("utf-8", "replace").rstrip("\r")
        lines.append(line)
        print(line, flush=True)
s.close()

bad = [l for l in lines if "has not been enabled yet" in l or "i2s_channel_disable" in l]
print("\n===== SUMMARY =====", flush=True)
print("total lines:", len(lines), flush=True)
print("i2s disable errors:", len(bad), flush=True)
for l in bad:
    print("  BAD:", l, flush=True)
for kw in ("Wake word listening armed", "ES8311 ready", "Opus ready", "Cloud config ready"):
    print(f"{kw!r}:", any(kw in l for l in lines), flush=True)
