# Pip Desktop Buddy

Pip is a little ESP32-C3 desk robot that wakes when you approach, reacts to touch, and shows Brisbane time and weather. The Android companion can sync the clock and set an alarm.

<img src="docs/images/pip-render.png" alt="Pip with its OLED face, green base, and gold antenna" width="540">

<p>
  <img src="docs/images/pip-cad.png" alt="Pip CAD model" height="155">
  <img src="docs/images/pip-night.png" alt="Pip in low light with its face and indicator LEDs glowing" height="155">
</p>

## Setup

1. Wire Pip using the [schematic](docs/wiring.pdf).
2. Open [Pip.ino](firmware/Pip/Pip.ino) in Arduino IDE. Select **ESP32C3 Dev Module**, enable **USB CDC On Boot**, and choose **DIO**, **40 MHz**, and **Huge APP**. Serial runs at **115200 baud**.
3. Set `ANDROID_HOME` and run `./android/build-apk.sh` with JDK 17+, Android SDK Platform 35, Build Tools 35.0.1, and zip. Install `android/build/Pip.apk` on Android 12 or later.
4. Hold both touch pads for two seconds, then open the app and tap **Sync time and weather** or **Set alarm**.
