#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Plays a simulated Bluetooth Magic Mouse 2 into the installed driver and checks what comes out.

  sudo python3 test_driver.py
"""
import glob, os, re, select, struct, subprocess, sys, threading, time

PARAMS = "/sys/module/hid_magicmouse/parameters/"
NAME = "Simulated Magic Mouse"
PAD = "Magic Mouse desktop swipe"
EVENT = struct.Struct("llHHi")
WHEEL, HWHEEL, WHEEL_HI, HWHEEL_HI = 8, 6, 11, 12
BUTTONS = {0x110: "left", 0x111: "right", 0x112: "middle"}
# Report 0x12: two buttons, then 16-bit X and Y
RDESC = bytes.fromhex("05010902a1018512" "05091901290215002501750195028102" "750695018103"
                      "05010901a100" "16018026ff7f" "09300931751095028106" "c0c0")


def event_nodes(name=NAME):
    for path in glob.glob("/sys/class/input/event*/device/name"):
        with open(path) as f:
            if f.read().strip() == name:
                yield "/dev/input/" + path.split("/")[4]


class Mouse:
    def __init__(self):
        self.fd = os.open("/dev/uhid", os.O_RDWR)
        self.send(11, struct.pack("<128s64s64sHHIIII", NAME.encode(), b"", b"", len(RDESC),
                                  5, 0x004C, 0x0269, 0, 0) + RDESC)
        threading.Thread(target=self.answer, daemon=True).start()
        for _ in range(100):
            time.sleep(0.1)
            if (nodes := list(event_nodes())) and (pads := list(event_nodes(PAD))):
                time.sleep(0.3)
                self.input = os.open(nodes[0], os.O_RDONLY | os.O_NONBLOCK)
                self.pad = os.open(pads[0], os.O_RDONLY | os.O_NONBLOCK)
                return
        sys.exit("the driver did not take the simulated mouse")

    def send(self, kind, data=b""):
        os.write(self.fd, struct.pack("<I", kind) + data)

    def answer(self):  # the driver switches multitouch on with a feature report
        while True:
            kind, request = struct.unpack_from("<II", os.read(self.fd, 4400))
            if kind == 13:
                self.send(14, struct.pack("<IH", request, 0))
            elif kind == 9:
                self.send(10, struct.pack("<IHH", request, 5, 0))

    def report(self, *touches, clicks=0, move=0):
        data = struct.pack("<BBhh8x", 0x12, clicks, move, 0)
        for finger, x, y, state in touches:
            x, y = x & 0xFFF, -y & 0xFFF
            data += bytes([x & 0xFF, x >> 8 | (y & 0xF) << 4, y >> 4, 20, 20,
                           15 | (finger & 3) << 6, finger >> 2 | 32 << 2, state])
        self.send(12, struct.pack("<H", len(data)) + data)

    def read(self, seconds, fd=None):
        fd = fd or self.input
        out, end = [], time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            if select.select([fd], [], [], left)[0]:
                data = os.read(fd, EVENT.size * 64)
                out += [EVENT.unpack_from(data, i)[2:] for i in range(0, len(data), EVENT.size)]
        return out

    def swipe(self, dx, dy, steps=12, rest=0.0):
        """One finger, a report every 11 ms, then it lifts. Returns the events up to the lift."""
        self.report((1, 0, 0, 0x30))
        for i in range(1, steps + 1):
            time.sleep(0.011)
            self.report((1, dx * i, dy * i, 0x40))
        time.sleep(rest)
        events = self.read(0.002)
        self.report((1, dx * steps, dy * steps, 0x00))
        return events

    def two(self, one, other, steps=12, clicks=0, move=0):
        """Two fingers, each moves (dx, dy) per report. Returns what the mouse and the touchpad sent."""
        self.report((1, -200, 0, 0x30), (2, 200, 0, 0x30), clicks=clicks)
        for i in range(1, steps + 1):
            time.sleep(0.011)
            self.report((1, -200 + one[0] * i, one[1] * i, 0x40), (2, 200 + other[0] * i, other[1] * i, 0x40),
                        clicks=clicks, move=move)
        time.sleep(0.011)
        # one lifts first, the other still slides: that must not scroll
        for i in range(1, 12):
            time.sleep(0.011)
            self.report((1, -200 + one[0] * (steps + i), one[1] * (steps + i), 0x40), (2, 0, 0, 0x00) if i == 1 else
                        (1, -200 + one[0] * (steps + i), one[1] * (steps + i), 0x40))
        self.report((1, 0, 0, 0x00))
        return self.read(0.5), self.read(0.05, self.pad)


def setting(name, value):
    with open(PARAMS + name, "w") as f:
        f.write(str(value))


def total(events, code):
    return sum(v for kind, c, v in events if kind == 2 and c == code)


failed = False


def check(what, ok, *seen):
    global failed
    failed |= not ok
    print("ok  " if ok else "FAIL", what, *seen, flush=True)


subprocess.run(["modprobe", "uhid"], check=True)
mouse = Mouse()

setting("scroll_speed", 32)
slow = total(mouse.swipe(0, 60), WHEEL_HI)
mouse.read(3)
setting("scroll_speed", 48)
fast = total(mouse.swipe(0, 60), WHEEL_HI)
glide = mouse.read(3)
check("speed 48 scrolls about twice as far as 32", slow and 1.7 < fast / slow < 2.4, slow, fast)
hi, lo = total(glide, WHEEL_HI), total(glide, WHEEL)
check("a flick goes on after the lift, same direction", hi * fast > 0 and abs(hi) > abs(fast), hi)
check("low-res events match the high-res ones", abs(hi - lo * 120) < 120, hi, lo)
check("a vertical flick does not drift sideways", total(glide, HWHEEL_HI) == 0)
moves = [abs(v) for kind, c, v in glide if kind == 2 and c == WHEEL_HI]
check("it slows down", sum(moves[:10]) > 3 * sum(moves[-10:]), moves[:5], moves[-5:])
check("it stops", total(mouse.read(0.5), WHEEL_HI) == 0)

up = total(mouse.swipe(0, -60), WHEEL_HI)
check("the other way", up * fast < 0 and total(mouse.read(3), WHEEL_HI) * up > 0, up)
side = total(mouse.swipe(60, 0), HWHEEL_HI)
check("sideways", total(mouse.read(3), HWHEEL_HI) * side > 0, side)

mouse.swipe(0, 60, rest=0.2)
check("a finger that rested before lifting does not flick", total(mouse.read(0.5), WHEEL_HI) == 0)

mouse.swipe(0, 60)
running = total(mouse.read(0.1), WHEEL_HI)
mouse.report((2, 0, 0, 0x30))
mouse.read(0.05)
check("a new touch stops it", running and total(mouse.read(0.5), WHEEL_HI) == 0)
mouse.report((2, 0, 0, 0x00))

mouse.swipe(0, 60)
running = total(mouse.read(0.1), WHEEL_HI)
mouse.report(clicks=1)
mouse.read(0.05)
check("a click stops it", running and total(mouse.read(0.5), WHEEL_HI) == 0)
mouse.report()

setting("momentum_ms", 0)
mouse.swipe(0, 60)
check("momentum_ms=0 turns it off", total(mouse.read(0.5), WHEEL_HI) == 0)
setting("momentum_ms", 325)

for x, want in (-200, "left"), (-100, "middle"), (100, "middle"), (200, "right"):
    mouse.report((1, x, 0, 0x30), clicks=1)
    got = [BUTTONS[c] for kind, c, v in mouse.read(0.1) if kind == 1 and c in BUTTONS and v == 1]
    mouse.report((1, x, 0, 0x00))
    mouse.read(0.1)
    check(f"a press at {x} is a {want} click", got == [want], got)

ABS_X, TRIPLETAP = 0, 0x14E


def travel(pad):
    xs = [v for kind, c, v in pad if kind == 3 and c == ABS_X]
    return xs[-1] - xs[0] if xs else 0


viewer = subprocess.Popen(["libinput", "debug-events"], stdout=open("libinput.log", "w"))
time.sleep(2)
for way, name in (-60, "left"), (60, "right"):
    scroll, pad = mouse.two((way, 5), (way, 0))
    check(f"two fingers to the {name} are a three-finger swipe", [v for k, c, v in pad if k == 1 and c == TRIPLETAP] == [1, 0])
    check("it moves as far as the fingers", travel(pad) * way > 0 and 0.8 < travel(pad) / (way * 12) < 1.2, travel(pad))
    check("and nothing scrolls", not any(total(scroll, c) for c in (WHEEL, HWHEEL, WHEEL_HI, HWHEEL_HI)))
    time.sleep(0.5)
viewer.terminate()
viewer.wait()
with open("libinput.log") as f:
    log = f.read()
print(log)
swipes = re.findall(r"GESTURE_SWIPE_BEGIN.*?GESTURE_SWIPE_END[^\n]*", log, re.S)
dx = [sum(float(x) for x in re.findall(r"\(\s*(-?[\d.]+)/", s)) for s in swipes]
# KWin switches at a quarter of 200 of these units
check("libinput sees both swipes, long enough for KDE", len(dx) == 2 and dx[0] < -50 and dx[1] > 50, dx)
check("and no click, tap or pointer movement from them", not re.search("POINTER_(BUTTON|MOTION)", log))

for what, one, other, how in (
        ("up and down", (0, 60), (0, 60), {}), ("in opposite directions", (-60, 0), (60, 0), {}),
        ("with one resting", (60, 0), (0, 0), {}), ("while a button is down", (60, 0), (60, 0), {"clicks": 1}),
        ("while the mouse moves", (60, 0), (60, 0), {"move": 50}), ("very slowly", (2, 0), (2, 0), {"steps": 60})):
    scroll, pad = mouse.two(one, other, **how)
    mouse.report()
    mouse.read(2)
    check(f"two fingers {what} are not a swipe", not pad)
    if what in ("up and down", "with one resting"):
        check("but still scroll", total(scroll, WHEEL_HI) or total(scroll, HWHEEL_HI))
setting("swipe_speed", 200)
pad = mouse.two((60, 0), (60, 0))[1]
check("swipe_speed=200 doubles it", 1.6 < travel(pad) / 720 < 2.4, travel(pad))
setting("swipe_speed", 0)
check("swipe_speed=0 turns it off", not mouse.two((60, 0), (60, 0))[1])
setting("swipe_speed", 100)
mouse.read(2)

tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "magicmouse")
viewer = subprocess.Popen([sys.executable, tool, "touches"], stdout=subprocess.PIPE, text=True)
time.sleep(1)
mouse.report((1, 123, -456, 0x30))
line = viewer.stdout.readline() if select.select([viewer.stdout], [], [], 5)[0] else ""
viewer.terminate()
check("the touches command shows the finger", all(v in line for v in ('"x": 123', '"y": -456', '"size": 80', '"angle": 0')), line.strip())
mouse.report((1, 123, -456, 0x00))

mouse.swipe(0, 60)
for i in range(6):
    mouse.report((1, 60 * i, 0, 0x40 if i else 0x30), (2, 300 + 60 * i, 0, 0x40 if i else 0x30))
    time.sleep(0.011)
mouse.send(1)  # disconnected in the middle of a swipe
time.sleep(1)
check("the mouse can disconnect during a swipe", not list(event_nodes()) and not list(event_nodes(PAD)))
mouse = Mouse()
mouse.swipe(0, 60)
mouse.send(1)  # disconnected while it still scrolls
time.sleep(1)
check("the mouse can disconnect during a flick", not list(event_nodes()))
sys.exit(failed)
