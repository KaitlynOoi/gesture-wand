GESTURE WAND - EE 250 Final Project (Fall 2026)
================================================

Team members: Kaitlyn Ooi, Celine Tsai

A wand you wave to control things. An ESP32-S3 with an MPU6050 motion
sensor sends each gesture over MQTT to a laptop, which recognizes it with
FFT features and a Random Forest trained on our own data, then changes
slides or music, toggles a second ESP32 "lamp", and blinks the wand's LED.
A web dashboard shows everything live and has manual lamp controls.


FOLDER CONTENTS
---------------
wand/      ESP-IDF firmware for the wand (ESP32-S3-DevKitC-1 + GY-521/MPU6050)
lamp/      ESP-IDF firmware for the lamp node (a second ESP32, onboard LED)
laptop/
  mosquitto.conf   MQTT broker config (port 1883 + WebSockets on 9001)
  record.py        records labeled gesture windows into data/
  features.py      15 Hz low-pass filter + 80 time/frequency (FFT) features
  train.py         trains the Random Forest, runs all experiments, saves model.joblib
  live.py          real-time recognition -> actions, LED feedback, CSV logs
  dashboard.html   web front-end (live status, prediction, motion trace, lamp buttons)
  check_windows.py debug tool: prints every window the wand sends
  test_media.py    checks that macOS media keys work (for live.py --mode music)
  model.joblib     trained model
  data/            480 recorded windows (2 people x 6 classes x 40)
  results/         results.txt + confusion matrices
  logs/            live-session logs (prediction, confidence, action, time)


HARDWARE
--------
Wand node:  ESP32-S3-DevKitC-1, GY-521 (MPU6050), USB power bank,
            3D-printed wand body. Header pins on the GY-521 must be soldered.
            Wiring:  GY-521 VCC -> 3V3    GND -> GND
                     GY-521 SDA -> GPIO 8 SCL -> GPIO 9
                     AD0, INT, XDA, XCL not connected (I2C address 0x68)
Lamp node:  any ESP32-S3 (onboard RGB LED, GPIO 48 or 38) or original ESP32
            (blue LED, GPIO 2). No wiring.
Server:     a Mac/laptop running Mosquitto + Python.
Network:    all devices on one 2.4 GHz WPA2-Personal network (we use an iPhone
            hotspot with "Maximize Compatibility" ON; USC Wi-Fi does not work).


SOFTWARE TO INSTALL (server laptop)
-----------------------------------
1. ESP-IDF v5.2 or newer (tested on v5.x and v6.0.2)
2. Mosquitto:        brew install mosquitto
3. Python 3 packages:
     pip install paho-mqtt numpy scipy scikit-learn joblib matplotlib pyautogui
   If Anaconda shows "(base)" in the terminal, run "conda deactivate" first.
4. macOS: System Settings -> Privacy & Security -> Accessibility ->
   allow Terminal (needed for live.py to press keys).


HOW TO RUN (in this order)
--------------------------
Step 1 - Network
  Turn on the hotspot, connect the laptop to it, and get the laptop's IP:
      ipconfig getifaddr en0          (e.g. 172.20.10.3)

Step 2 - MQTT broker (keep this terminal open)
      cd laptop
      mosquitto -c mosquitto.conf -v
  (on Apple Silicon Homebrew: $(brew --prefix)/sbin/mosquitto -c mosquitto.conf -v)

Step 3 - Flash the wand
      cd wand
      . <path to esp-idf>/export.sh
      idf.py set-target esp32s3
      idf.py menuconfig        -> "Gesture wand":
          [ ] Test mode: IMU only        (must be OFF for normal use)
          Wi-Fi SSID / password          (the hotspot)
          MQTT broker URI                mqtt://<laptop IP>:1883
          Onboard RGB LED GPIO           48 (board v1.0) or 38 (v1.1)
      ls /dev/cu.*             (find the port, e.g. /dev/cu.usbmodem...)
      idf.py -p <port> build flash monitor
  Expect: "Got IP", then "MQTT connected"; the LED blinks green.
  Test mode (IMU only ON) prints sensor readings without Wi-Fi, for debugging.

Step 4 - Flash the lamp (second ESP32)
      cd lamp
      idf.py set-target esp32s3      (or esp32 for an original ESP32)
      idf.py menuconfig        -> "Lamp node": same Wi-Fi and broker URI as the
                                  wand; RGB LED ON + GPIO 48/38 (S3) or
                                  RGB LED OFF + GPIO 2 (original ESP32)
      idf.py -p <port> build flash monitor
  Expect: "MQTT connected, waiting for commands on home/cmd/lamp".
  Test:   mosquitto_pub -t home/cmd/lamp -m toggle

Step 5 - (Optional) record data and retrain
  The included data/ and model.joblib are ready to use. Retrain once on a new
  computer so the model matches its scikit-learn version:
      cd laptop
      python train.py                  (prints results, writes results/ and model.joblib)
  To record more data (or calibrate a new user with 5 windows per gesture):
      python record.py --person <name> [--target 5]

Step 6 - Live recognition
      cd laptop
      python live.py                   arrow keys (slides) + lamp
      python live.py --mode music      next/previous track + play/pause + lamp
      Other options: --gate 0.5 (stricter confidence gate), --no-keys,
                     --virtual-lamp (simulate the lamp without a 2nd ESP32),
                     --broker <IP> (if Mosquitto runs on another computer)

  Gestures:  swipe right  -> right arrow / next track     (wand LED blue)
             swipe left   -> left arrow / previous track  (purple)
             flick up     -> up arrow / play-pause        (green)
             shake        -> toggle the lamp              (yellow)
             idle or low confidence -> no action          (dim white)

Step 7 - Dashboard
      cd laptop
      python -m http.server 8000
  Open http://localhost:8000/dashboard.html (or http://<laptop IP>:8000/...
  from another device on the hotspot).


MQTT TOPICS
-----------
wand/imu/window   wand -> laptop    1,800-byte window (150 samples x 6 axes, int16), QoS 0
wand/status       wand -> all       online / offline (Last Will), retained
wand/led          laptop -> wand    "r,g,b" LED feedback color, QoS 1
wand/gesture      laptop -> dash    JSON: gesture, confidence, probabilities, trace
home/cmd/lamp     laptop/dash -> lamp   on / off / toggle, QoS 1
home/status/lamp  lamp -> all       on / off / offline, retained


TROUBLESHOOTING
---------------
"No device at 0x68"         GY-521 pins not soldered, SDA/SCL swapped, or AD0 connected
"MQTT error" / connection reset   broker URI does not match the laptop's IP,
                            or Mosquitto was started without -c mosquitto.conf
Wand never connects to Wi-Fi  hotspot is 5 GHz -> turn on Maximize Compatibility
Flash fails ("check port")  use the exact /dev/cu.usbmodem... or usbserial name
Keys do nothing             give Terminal Accessibility permission
model.joblib fails to load  run python train.py to rebuild it


EXTERNAL LIBRARIES
------------------
Firmware: ESP-IDF (esp_wifi, esp_netif, nvs_flash, i2c_master driver, FreeRTOS),
          espressif/mqtt (ESP-MQTT), espressif/led_strip (Component Registry)
Broker:   Eclipse Mosquitto
Python:   paho-mqtt, numpy, scipy, scikit-learn, joblib, matplotlib, pyautogui
Browser:  mqtt.js (MQTT over WebSockets), Chart.js


