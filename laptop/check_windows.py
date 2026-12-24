"""Day 1 check: prints every motion window the wand sends.

Run:  python check_windows.py            (broker on this Mac)
      python check_windows.py 172.20.10.2

Each wave of the wand should print exactly ONE line, and nothing should
appear while the wand sits still. Every window also blinks the wand's LED
cyan, which proves laptop -> wand messages work too.

"""
import sys
import numpy as np
import paho.mqtt.client as mqtt

BROKER = sys.argv[1] if len(sys.argv) > 1 else "localhost"
count = 0


def on_connect(client, userdata, flags, reason_code, properties):
    print(f"Connected to {BROKER} ({reason_code}). Wave the wand...")
    client.subscribe([("wand/imu/window", 0), ("wand/status", 1)])


def on_message(client, userdata, msg):
    global count
    if msg.topic == "wand/status":
        print("wand status:", msg.payload.decode())
        return
    if len(msg.payload) != 1800:
        print(f"!! unexpected size {len(msg.payload)} bytes (expected 1800)")
        return
    w = np.frombuffer(msg.payload, dtype="<i2").reshape(150, 6).astype(float)
    acc = w[:, :3] / 8192.0   # g
    gyr = w[:, 3:] / 65.5     # deg/s
    amag = np.linalg.norm(acc, axis=1)
    count += 1
    print(f"#{count:3d}  1800 bytes  |a| peak {amag.max():4.2f} g  "
          f"first-sample |a| {amag[0]:4.2f} g  gyro peak {np.abs(gyr).max():6.1f} dps")
    client.publish("wand/led", "0,60,60", qos=1)   # cyan blink on the wand


client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
client.on_connect = on_connect
client.on_message = on_message
client.connect(BROKER, 1883)
client.loop_forever()
