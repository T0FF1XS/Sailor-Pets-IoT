# Sailor's Pet Supplies: Stockroom Monitor (IoT)

An ESP32-based monitor for the Sailor's Pet Supplies stockroom. It reads temperature, humidity, smoke/gas, and motion, shows everything on a 3.5" screen, and sounds a buzzer when something is wrong.

## Features

- Live **temperature** and **humidity** (DHT11)
- **Smoke/gas** detection with GOOD, WARNING, and DANGER levels (MQ-2)
- **Motion detection** with short beeps (PIR AM312)
- **Buzzer alarm** for high temperature, high humidity, or gas danger
- **Button** to turn the motion beeps on or off
- **Blinking red alert bar** on the screen when gas is detected
- Screen rotates between the dashboard and the shop logo

## Hardware

| Part | Purpose |
|---|---|
| ESP32 DevKit (or ESP32-S3 DevKitC-1) | Main board |
| 3.5" ILI9488 TFT (320x480) | Dashboard display |
| DHT11 | Temperature and humidity |
| MQ-2 | Smoke and gas |
| PIR AM312 | Motion |
| Active buzzer + NPN transistor | Alarm sound |
| Push button | Toggle motion beeps |
| DS18B20 (optional) | Test temperature sensor, logged to Serial only |

## Wiring

**Screen (SPI)**

| Screen pin | ESP32 DevKit | ESP32-S3 |
|---|---|---|
| SCK | GPIO 18 | GPIO 12 |
| MOSI | GPIO 23 | GPIO 11 |
| CS | GPIO 5 | GPIO 10 |
| DC | GPIO 27 | GPIO 14 |
| RESET | 3V3 | 3V3 |
| LED | 3V3 | 3V3 |
| VCC | 5V | 5V |
| GND | GND | GND |

Touch pins and MISO are not used.

**Sensors and parts (classic ESP32 DevKit)**

| Part | Pin |
|---|---|
| DHT11 data | GPIO 4 |
| MQ-2 analog out (AO) | GPIO 34 |
| PIR AM312 OUT | GPIO 26 (power from 3V3) |
| Buzzer (via NPN transistor) | GPIO 25 |
| Button | GPIO 32 to GND |
| DS18B20 data | GPIO 13, with a 4.7 kΩ pull-up to 3V3 |

## How it works

The code runs in a loop. Each cycle it:

1. Checks for motion.
2. Reads the MQ-2 and compares it to a "clean air" baseline.
3. Reads temperature and humidity every 2 seconds.
4. Updates the screen.
5. Checks the button.
6. Turns the buzzer on or off.

The code uses `millis()` instead of `delay()`, so the screen, sensors, and buzzer all keep working at the same time.

## Alarm rules

| Condition | Result |
|---|---|
| Temperature above 35 °C | Continuous buzzer |
| Humidity above 85% | Continuous buzzer |
| Gas rise of 250 or more (DANGER) | Continuous buzzer + red alert bar |
| Gas rise of 100 or more (WARNING) | Status shown on screen only |
| Motion detected (motion sensor ON) | Short beeps |

Environmental alarms (temperature, humidity, gas) always win over motion beeps.

## MQ-2 gas sensor

- **Warm-up:** the sensor waits 20 seconds after power-on before judging air quality.
- **Baseline:** the "normal air" level adjusts slowly over time, so small changes in the surroundings do not cause false alarms.
- **Rise:** the number on the gauge is how far the reading is above the baseline.

## Screens

- **Dashboard (5 minutes):** temperature card, humidity card, and an air quality gauge.
- **Logo screen (30 seconds):** shop logo with small temperature, humidity, and gas status chips.

A gas DANGER always forces the dashboard and shows the alert bar.

## Setup

1. Install [VS Code](https://code.visualstudio.com/) and the **PlatformIO** extension.
2. Clone this repo and open the repo folder in VS Code.
3. Wire the parts as shown above.
4. Connect the ESP32 by USB.
5. Click **Upload** in PlatformIO.
6. Open the **Serial Monitor** at `115200` baud to see logs.

Libraries are installed automatically from `platformio.ini`:

- LovyanGFX
- DHT sensor library
- Adafruit Unified Sensor
- OneWire
- DallasTemperature

## Project structure

```
├── platformio.ini     # Board, settings, and libraries
└── src/
    ├── main.cpp       # Main program
    └── logo.h         # Shop logo as image data
```

## Settings you can change

All of these are at the top of `src/main.cpp`:

| Setting | What it does |
|---|---|
| `TEMP_ALARM_C` / `HUM_ALARM_PCT` | Temperature and humidity alarm limits |
| `GAS_WARN_RISE` / `GAS_DANGER_RISE` | Gas warning and danger levels |
| `DASH_MS` / `LOGO_MS` | How long each screen is shown |
| `TEMP_OFFSET` / `HUM_OFFSET` | Calibration for the DHT11 |
| `BUZZER_ACTIVE` / `BUZZER_ACTIVE_LOW` | Buzzer type and polarity |

## Troubleshooting

- **Screen is upside down:** change `tft.setRotation(1)` to `3`.
- **Red and blue colors are swapped:** set `cfg.rgb_order = true`.
- **Screen shows "NO DHT":** check the DHT11 wiring.
- **DS18B20 not found:** check power, the data wire, and the 4.7 kΩ pull-up. The Serial Monitor shows a pin scan on startup.
- **Gas reads high right after power-on:** wait for the 20-second warm-up.

## Notes

- This project is **standalone**. It does not use WiFi and does not send data to the website or database yet.
- The DS18B20 is only for testing. The screen uses the DHT11 values.
