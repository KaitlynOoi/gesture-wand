"""Quick check that media keys work: skips to the next song in 3 s.
Run with Spotify or Apple Music playing:  python test_media.py


"""
import time
from pyautogui import _pyautogui_osx as osx
print("Next track in 3 s...")
time.sleep(3)
osx._specialKeyEvent("KEYTYPE_NEXT", "down")
osx._specialKeyEvent("KEYTYPE_NEXT", "up")
print("Sent. Did the song change?")
