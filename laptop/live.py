"""Live gesture recognition: wand window -> features -> model -> action.

Run (broker running, wand online, model.joblib from train.py):
    python live.py                     # keys mode: right / left / up arrow + lamp
    python live.py --mode music        # media keys instead (next/prev track, play/pause)
    python live.py --no-keys           # don't press keys (safe for testing)
    python live.py --virtual-lamp      # no lamp ESP32? simulate it here
    python live.py --gate 0.5          # stricter confidence gate

For every window the wand sends:
  1. extract 80 features (features.py) and predict class probabilities
  2. confidence gate (default 30%): if top probability < gate, or the class is idle -> "unknown",
     do nothing (stops random movements from firing actions)
  3. otherwise run the gesture's action and blink its color on the wand
  4. publish a JSON summary to wand/gesture (for the dashboard)
  5. log one row to logs/live_<timestamp>.csv (for latency/accuracy numbers)


"""
import argparse
import csv
import json
import os
import time

import joblib
import numpy as np
import paho.mqtt.client as mqtt

from features import features, to_units

# gesture -> (description, key to press or None, lamp command or None, LED "r,g,b")
# --mode music:  Mac media keys (same as F7 / F8 / F9). They control Spotify or
#                Apple Music no matter which window is in front.
# --mode keys:   arrow keys / space for the window in front (slides, 2048, ...)
MODES = {
    "music": {
        "swipe_right": ("next track",      "nexttrack", None,     "0,0,80"),     # blue   (F9)
        "swipe_left":  ("previous track",  "prevtrack", None,     "50,0,60"),    # purple (F7)
        "flick_up":    ("play / pause",    "playpause", None,     "0,80,0"),     # green  (F8)
        "shake":       ("toggle lamp",     None,        "toggle", "70,50,0"),    # yellow (on<->off)
    },
    "keys": {
        "swipe_right": ("right arrow",     "right",     None,     "0,0,80"),
        "swipe_left":  ("left arrow",      "left",      None,     "50,0,60"),
        "flick_up":    ("up arrow",        "up",        None,     "0,80,0"),
        "shake":       ("toggle lamp",     None,        "toggle", "70,50,0"),
    },
}
# (circle was dropped: least reliable gesture in live testing)
UNKNOWN_LED = "10,10,10"                                                     # dim white

ap = argparse.ArgumentParser()
ap.add_argument("--mode", choices=MODES, default="keys",
                help="keys = arrow keys (default); music = next/prev track + play/pause")
ap.add_argument("--broker", default="localhost")
ap.add_argument("--gate", type=float, default=0.30, help="min confidence to act")
ap.add_argument("--no-keys", action="store_true", help="don't press keyboard keys")
ap.add_argument("--virtual-lamp", action="store_true",
                help="simulate the lamp node here (use when there is no lamp ESP32)")
args = ap.parse_args()
ACTIONS = MODES[args.mode]

bundle = joblib.load("model.joblib")
model, classes = bundle["model"], list(bundle["model"].classes_)

pyautogui = None
if not args.no_keys:
    try:
        import pyautogui as _pg
        pyautogui = _pg
    except ImportError:
        print("pyautogui not installed -> keys disabled (pip install pyautogui)")

# Media keys (F7/F8/F9 on a Mac) are not normal key presses: they are
# "system-defined" events. pyautogui.press() can't send them, so use its
# macOS helper directly. Normal keys (arrows) go through pyautogui.press().
MEDIA_KEYS = {"nexttrack": "KEYTYPE_NEXT", "prevtrack": "KEYTYPE_PREVIOUS",
              "playpause": "KEYTYPE_PLAY"}


def press_key(key):
    if key in MEDIA_KEYS:
        from pyautogui import _pyautogui_osx as osx       # macOS only
        osx._specialKeyEvent(MEDIA_KEYS[key], "down")
        osx._specialKeyEvent(MEDIA_KEYS[key], "up")
    else:
        pyautogui.press(key)


os.makedirs("logs", exist_ok=True)
log_path = time.strftime("logs/live_%Y%m%d_%H%M%S.csv")
log_file = open(log_path, "w", newline="")
log = csv.writer(log_file)
log.writerow(["time", "predicted", "confidence", "second", "second_conf",
              "accepted", "action", "processing_ms"])

lamp_on = False          # last known lamp state (from home/status/lamp)
count = 0


def set_virtual_lamp(client, cmd):
    """Simulated lamp node: apply a command and publish the new state."""
    global lamp_on
    lamp_on = (not lamp_on) if cmd == "toggle" else (cmd == "on")
    client.publish("home/status/lamp", "on" if lamp_on else "off", qos=1, retain=True)


def on_connect(client, userdata, flags, reason_code, properties):
    print(f"Connected to broker {args.broker} ({reason_code}). Mode = {args.mode}, gate = {args.gate}")
    print(f"Logging to {log_path}. Wave the wand...\n")
    # home/status/lamp tells us whether the lamp is on, so the shake gesture
    # can send an explicit "on" or "off" (works with the real lamp node too)
    subs = [("wand/imu/window", 0), ("wand/status", 1), ("home/status/lamp", 1)]
    if args.virtual_lamp:
        subs.append(("home/cmd/lamp", 1))           # commands -> virtual lamp
        client.publish("home/status/lamp", "off", qos=1, retain=True)
    client.subscribe(subs)


def on_message(client, userdata, msg):
    global count, lamp_on
    if msg.topic == "wand/status":
        print(f"[wand {msg.payload.decode()}]")
        return
    if msg.topic == "home/status/lamp":
        lamp_on = msg.payload.decode().strip().lower() == "on"
        print(f"[lamp is {'ON' if lamp_on else 'off'}]")
        return
    if msg.topic == "home/cmd/lamp":                # only subscribed with --virtual-lamp
        set_virtual_lamp(client, msg.payload.decode().strip().lower())
        return
    if len(msg.payload) != 1800:
        print(f"!! ignored {len(msg.payload)}-byte window")
        return

    t0 = time.perf_counter()
    raw = np.frombuffer(msg.payload, dtype="<i2").reshape(150, 6)
    proba = model.predict_proba(features(raw)[None, :])[0]
    order = np.argsort(proba)[::-1]
    pred, conf = classes[order[0]], float(proba[order[0]])
    second, conf2 = classes[order[1]], float(proba[order[1]])
    accepted = pred in ACTIONS and conf >= args.gate     # idle (or unknown labels) never act
    proc_ms = (time.perf_counter() - t0) * 1000

    action = "none"
    if accepted:
        desc, key, lamp_cmd, led = ACTIONS[pred]
        action = desc
        if key and pyautogui:
            press_key(key)
        if lamp_cmd == "toggle":                    # decide from the current state
            lamp_cmd = "off" if lamp_on else "on"
            action = f"lamp {lamp_cmd}"
        if lamp_cmd:
            # the lamp (real node or --virtual-lamp) receives this and reports
            # its new state on home/status/lamp
            client.publish("home/cmd/lamp", lamp_cmd, qos=1)
        client.publish("wand/led", led, qos=1)
    else:
        client.publish("wand/led", UNKNOWN_LED, qos=1)

    # short trace for the dashboard: 50 points of |a| (g) and |w| (deg/s)
    w = to_units(raw)
    amag = np.linalg.norm(w[:, :3], axis=1)[::3]
    wmag = np.linalg.norm(w[:, 3:], axis=1)[::3]
    summary = {
        "gesture": pred if accepted else "unknown",
        "predicted": pred,
        "confidence": round(conf, 3),
        "accepted": accepted,
        "action": action,
        "probs": {c: round(float(p), 3) for c, p in zip(classes, proba)},
        "processing_ms": round(proc_ms, 1),
        "gate": args.gate,
        "time": time.time(),
        "trace": {"a": [round(float(v), 3) for v in amag],
                  "w": [round(float(v), 1) for v in wmag]},
    }
    client.publish("wand/gesture", json.dumps(summary), qos=0)

    count += 1
    mark = "->" if accepted else "  "
    print(f"#{count:3d} {mark} {pred:12s} {conf:5.0%}  (2nd: {second} {conf2:.0%})"
          f"  {action:16s} {proc_ms:5.1f} ms")
    log.writerow([f"{time.time():.3f}", pred, f"{conf:.3f}", second, f"{conf2:.3f}",
                  int(accepted), action, f"{proc_ms:.1f}"])
    log_file.flush()


client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
client.on_connect = on_connect
client.on_message = on_message
client.connect(args.broker, 1883)
try:
    client.loop_forever()
except KeyboardInterrupt:
    pass
finally:
    log_file.close()
    print(f"\nStopped. {count} windows logged to {log_path}")
