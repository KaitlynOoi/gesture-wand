"""Record labeled gesture windows from the wand.

Run (broker running, wand showing "MQTT connected"):
    python record.py --person celine
    python record.py --person partner
    python record.py --person guest --target 5      (calibration X-factor)

How it works:
  - Type a label (or its number) and press Enter to start recording it.
  - Do the gesture, pause ~1-2 s, repeat. Every window the wand sends is saved
    as data/<person>_<label>_<nnn>.npy (raw int16, shape 150 x 6) and the wand
    blinks GREEN. When the target count is reached the wand blinks YELLOW and
    recording pauses.
  - Commands while recording:
        u   undo: delete the last saved window (use after a bad/double trigger)
        p   pause (windows are ignored until you pick a label again)
        s   show counts for every label
        q   quit

"""
import argparse
import glob
import os
import re
import threading

import numpy as np
import paho.mqtt.client as mqtt

LABELS = ["swipe_right", "swipe_left", "flick_up", "shake", "idle"]   # circle dropped
HINTS = {
    "swipe_right": "quick flick of the wrist to the right",
    "swipe_left":  "quick flick of the wrist to the left",
    "flick_up":    "tip snaps upward",
    "shake":       "3-4 fast side-to-side shakes",
    "idle":        "NOT a gesture: pick up, put down, scratch head, walk, turn around",
}

ap = argparse.ArgumentParser()
ap.add_argument("--person", required=True, help="who is recording, e.g. celine")
ap.add_argument("--broker", default="localhost")
ap.add_argument("--target", type=int, default=40, help="windows per label")
ap.add_argument("--out", default="data")
args = ap.parse_args()
os.makedirs(args.out, exist_ok=True)

lock = threading.Lock()
current = None            # label being recorded, or None when paused
saved = []                # paths saved this session (for undo)


def files_for(label):
    return sorted(glob.glob(os.path.join(args.out, f"{args.person}_{label}_*.npy")))


def next_index(label):
    nums = [int(re.search(r"_(\d+)\.npy$", f).group(1)) for f in files_for(label)]
    return max(nums) + 1 if nums else 0


def show_counts():
    print("\n  counts for", args.person)
    for i, lab in enumerate(LABELS, 1):
        n = len(files_for(lab))
        bar = "#" * min(n, args.target) + "." * max(args.target - n, 0)
        print(f"  {i}. {lab:12s} {n:3d}/{args.target}  {bar}")
    print()


def on_connect(client, userdata, flags, reason_code, properties):
    print(f"Connected to broker {args.broker} ({reason_code})")
    client.subscribe([("wand/imu/window", 0), ("wand/status", 1)])


def on_message(client, userdata, msg):
    global current
    if msg.topic == "wand/status":
        print(f"  [wand status: {msg.payload.decode()}]")
        return
    if len(msg.payload) != 1800:
        print(f"  !! ignored window of {len(msg.payload)} bytes (expected 1800)")
        return
    with lock:
        if current is None:
            print("  (window ignored: paused, type a label to record)")
            return
        label = current
        w = np.frombuffer(msg.payload, dtype="<i2").reshape(150, 6).copy()
        path = os.path.join(args.out, f"{args.person}_{label}_{next_index(label):03d}.npy")
        np.save(path, w)
        saved.append(path)
        n = len(files_for(label))
        peak = np.linalg.norm(w[:, :3] / 8192.0, axis=1).max()
        print(f"  saved {os.path.basename(path)}   ({n}/{args.target})   |a| peak {peak:.2f} g")
        if n >= args.target:
            current = None
            client.publish("wand/led", "60,40,0", qos=1)     # yellow = label done
            print(f"  >>> {label} done! Type the next label.")
        else:
            client.publish("wand/led", "0,60,0", qos=1)      # green = saved


client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
client.on_connect = on_connect
client.on_message = on_message
client.connect(args.broker, 1883)
client.loop_start()

show_counts()
print("Type a label name or number to start, then u/p/s/q.\n")
try:
    while True:
        cmd = input("> ").strip().lower()
        if not cmd:
            continue
        if cmd == "q":
            break
        if cmd == "s":
            show_counts()
            continue
        if cmd == "p":
            with lock:
                current = None
            print("  paused")
            continue
        if cmd == "u":
            with lock:
                if saved:
                    p = saved.pop()
                    if os.path.exists(p):
                        os.remove(p)
                    print(f"  deleted {os.path.basename(p)}")
                else:
                    print("  nothing to undo this session")
            continue
        label = LABELS[int(cmd) - 1] if cmd.isdigit() and 1 <= int(cmd) <= len(LABELS) else cmd
        if label not in LABELS:
            print(f"  unknown label. Choose from: {', '.join(LABELS)}")
            continue
        with lock:
            current = label
        n = len(files_for(label))
        print(f"  RECORDING {label} ({n}/{args.target}): {HINTS[label]}")
        print("  do it, pause 1-2 s, repeat. Vary speed and size a little.")
except (KeyboardInterrupt, EOFError):
    pass
finally:
    client.loop_stop()
    client.disconnect()
    show_counts()
