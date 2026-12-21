# Sunrise Lamp

<p align="center"><img src="docs/sunrise-lamp.jpg" alt="The Sunrise Lamp running, 16 LEDs around a square frame with the ESP32 and breadboard in the middle" width="320"></p>

An ESP32 sunrise alarm lamp that runs its **own Wi-Fi hotspot** - no router, no internet, no app install. Join the hotspot on your phone, and a web UI opens with everything you need.

## Features

- **Sunrise alarm**: gradual red-to-warm-white glow ending at your wake-up time, per-day schedule, optional wake-up chime
- **Evening wind-down**: dims the light down before bed
- **Light now**: pick a colour and brightness, with separate *Turn light on* / *Turn light off* buttons and an ultra-dim night light
- **Modes**: Breathing pacer, Focus light, Candlelight, Power nap, Party
- **Breathing cues**: light colour changes per phase (blue in, purple hold, amber out) plus optional buzzer sounds (rising chirp = in, falling chirp = out, tick = hold)
- **Settings tab**: custom breathing pattern, per-mode brightness, colours, auto-off timers, buzzer on/off
- Installable as a phone web app (PWA), settings saved in flash

## Hardware

| Part | Notes |
|------|-------|
| ESP32 dev board | "ESP32 Dev Module" |
| WS2812B strips | 16 LEDs total (change `NUM_LEDS` for more) |
| 5 V supply | Size for your LED count; current is capped at 600 mA in code (`MAX_MA`) |
| 330 ohm resistor | In series with the LED data line |
| Passive buzzer (optional) | For chimes and breathing cues |

### Wiring

| Signal | ESP32 pin |
|--------|-----------|
| LED data (via 330 ohm) | GPIO 18 |
| Buzzer + (or I/O on a 3-pin module) | GPIO 25 |
| Buzzer - | GND |
| LED 5 V / GND | 5 V / GND (share GND with the ESP32) |

Leave **Buzzer connected** switched off in Settings until the buzzer is wired.

## 3D model and CAD source

**CAD source (Onshape):** [open the Onshape document](https://cad.onshape.com/documents/3800d84e81c3a8fe1893f962/w/8b37ccb97bf2ee3717ac69ff/e/2b72cf8da724df6075f3e405)

`model/` has exports of the lamp design:

| File | Use |
|------|-----|
| `sunrise_lamp_model.step` | CAD format for Fusion 360, FreeCAD, SolidWorks, Onshape |
| `sunrise_lamp_model.stl` | Mesh for 3D printing and slicers |

The main body is 100 x 100 x 50 mm. The STEP is generated from the STL by `tools/stl_to_step.py`, so curved parts are faceted. For the exact original geometry use the Onshape document.

## Build and flash

1. Install the [Arduino IDE](https://www.arduino.cc/en/software) and the **ESP32 board package**.
2. Library Manager: install **FastLED**.
3. Open `SunriseLamp/SunriseLamp.ino` (keep `icon.h` next to it).
4. Board: **ESP32 Dev Module**, then upload.

If colours look wrong (red and green swapped), change `COLOR_ORDER` to `RGB`.

## Using it

1. Join the Wi-Fi network **SunriseLamp** (open by default; set `AP_PASS` to 8+ characters to add a password).
2. A page opens automatically. If not, go to `http://192.168.4.1`.
3. Tap **Set time from phone** on the Home tab - **after every power-on**, because there is no RTC battery.
4. Set your sunrise time and days on the Sunrise tab.

## Custom icon

`python tools/make_icon.py my_logo.png` regenerates `SunriseLamp/icon.h` (needs `pip install pillow`).

## Notes

- The alarm and wind-down only run once the time has been set.
- If a mode or manual light is running when the sunrise starts, the sunrise takes over.
- Settings tab values persist across power cuts.

## License

MIT - see [LICENSE](LICENSE).
