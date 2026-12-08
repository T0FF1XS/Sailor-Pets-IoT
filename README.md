# Sailor Pets Stockroom Monitor

An IoT monitor for the Sailor's Pet Supplies stockroom. An ESP32 reads environmental and motion sensors, displays readings locally, and reports them to a web dashboard. The dashboard stores readings in Neon Postgres and lets staff review history, configure alerts, and control selected device behavior.

## How the system works

1. The ESP32 reads temperature and humidity from a DHT11, gas levels from an MQ-2, and motion from an AM312 PIR sensor. A DS18B20 is included for serial testing; the screen and cloud readings use the DHT11.
2. The ESP32 updates its local ILI9488 display and drives a buzzer for configured local alarms. A button can toggle motion beeps.
3. A background Wi-Fi task sends a reading to the dashboard every 30 seconds, and sends immediately when gas first reaches `DANGER`. Failed posts are retried on a later interval.
4. The Netlify `/api/record` function checks the sensor key and room ID, saves the reading to Neon, and responds with the room's PIR-enable and buzzer-mute states. The ESP32 uses those values for remote PIR and buzzer control.
5. Staff sign in to the dashboard to see room status, recent readings, and history charts; download CSV data; manage rooms; set warning limits and PIR schedules; mute buzzers; and configure alert channels.
6. A Netlify scheduled function checks for rooms that have stopped reporting and sends offline alerts. It runs every five minutes on production deploys.

## Main parts and wiring

| Component | Connection |
|---|---|
| ESP32 DevKit | Main controller |
| 3.5-inch ILI9488 TFT | SPI display (320 x 480) |
| DHT11 | Data to GPIO 4 |
| MQ-2 | Analog output to GPIO 34 |
| AM312 PIR | Output to GPIO 26; power from 3.3 V |
| Active buzzer | GPIO 25 through an NPN transistor |
| Push button | GPIO 32 to GND |
| Optional DS18B20 | Data to GPIO 13 with a 4.7 kOhm pull-up to 3.3 V |

Display pins:

| Signal | ESP32 DevKit | ESP32-S3 DevKitC-1 |
|---|---:|---:|
| SCK | GPIO 18 | GPIO 12 |
| MOSI | GPIO 23 | GPIO 11 |
| CS | GPIO 5 | GPIO 10 |
| DC | GPIO 27 | GPIO 14 |
| RESET / LED | 3.3 V | 3.3 V |
| VCC / GND | 5 V / GND | 5 V / GND |

Touch and MISO are unused. Check the sensor module's analog output voltage before connecting it to the ESP32: GPIO 34 must not receive more than 3.3 V.

## Firmware behavior

- The screen alternates between the sensor dashboard and logo screen; a gas danger condition keeps the dashboard visible.
- The MQ-2 warms up for 20 seconds. Its status is `WARNING` at a rise of 100 or more above the learned baseline and `DANGER` at a rise of 250 or more, or an absolute smoothed reading of 3000 or more.
- Local continuous alarms are used for temperature above 35 C, humidity above 85%, and gas danger. Motion causes short beeps. Environmental alarms take priority.
- Dashboard warning limits and firmware buzzer thresholds are separate settings.

The firmware uses `main.cpp`, `cloud.h`, and `logo.h`. `main.cpp` expects `logo.h` beside it. The PlatformIO configuration is `cloud/esp32-firmware/platformio.ini`; make sure the required source files are in the PlatformIO project's `src` directory when building there.

## Dashboard and backend

The dashboard app is in [`sailor-pets-monitor/`](sailor-pets-monitor/). It contains:

- `public/` — dashboard interface and static assets.
- `netlify/functions/api.mjs` — login, sensor ingestion, room controls, settings, history, and CSV endpoints.
- `netlify/functions/check-rooms.mjs` — scheduled offline-room checks.
- `netlify/lib/` — Neon database and alert helpers.
- `schema.sql` — optional SQL schema reference. The API also creates/updates tables on its first request.

The API accepts JSON or form submissions at `POST /api/record`. It expects a sensor key, room ID, temperature, humidity, gas readings/status, and motion value. The firmware sends JSON automatically.

## Configure and deploy

### 1. Configure the ESP32

Install VS Code with PlatformIO, open the firmware project, connect the board, and upload the firmware. Set these values in the `cloud.h` that is compiled with `main.cpp`:

- `WIFI_SSID` and `WIFI_PASS` — your Wi-Fi credentials.
- `CLOUD_URL` — the deployed site's `/api/record` URL.
- `SENSOR_KEY` — the same secret configured in Netlify.
- `ROOM_ID` — the room's ID in the dashboard.

The checked-in headers use placeholders. Set real values locally and do not commit them.

### 2. Deploy the dashboard

Create a Neon Postgres database, then deploy the contents of `sailor-pets-monitor/` to Netlify using Git integration or the Netlify CLI. If deploying from this combined repository, configure that folder as the Netlify base directory, or move its app files to the repository root and keep the Netlify configuration alongside them. Netlify's publish directory is `public`.

Set these Netlify environment variables:

| Variable | Required | Purpose |
|---|---|---|
| `DATABASE_URL` or `NETLIFY_DATABASE_URL` | Yes | Neon connection string |
| `SESSION_SECRET` | Yes | Long, random secret for staff sessions |
| `OWNER_EMAIL` | Yes | Staff login |
| `OWNER_PASSWORD` | Yes | Staff login |
| `SENSOR_KEY` | Yes | Shared secret for ESP32 readings |
| `TEMP_MAX`, `HUMIDITY_MAX` | No | Initial warning limits; dashboard settings can change them |
| `TELEGRAM_BOT_TOKEN`, `TELEGRAM_CHAT_ID` | No | Telegram alerts |
| `RESEND_API_KEY`, `ALERT_EMAIL` | No | Email alerts; comma-separate multiple recipients |
| `ALERT_FROM` | No | Email sender; defaults to a Resend test sender |

Create a room in the dashboard if needed. The first database setup creates a default room. Make sure the firmware's `ROOM_ID` matches the room. Use the dashboard's test-alert button to check configured notification channels. Scheduled offline alerts run only on the published production deployment.

## Push to GitHub

The destination repository already exists and has a `main` branch. Clone it rather than running `git init` in this folder or force-pushing:

```powershell
git clone https://github.com/T0FF1XS/Sailor-Pets-IoT.git
Set-Location Sailor-Pets-IoT
```

Copy the intended updates, including this `README.md` and `.gitignore`, into the cloned repository. For the dashboard, copy the contents of `sailor-pets-monitor/` into the location Netlify will deploy from; for firmware, keep `main.cpp`, `cloud.h`, `logo.h`, and the PlatformIO configuration together in the layout you use. The repository currently has older files, so review before replacing them.

Then inspect and stage only the intended project files:

```powershell
git status --short
git add README.md .gitignore main.cpp cloud.h netlify.toml package.json package-lock.json schema.sql netlify public
git diff --cached --stat
git commit -m "Update Sailor Pets IoT monitor"
git push origin main
```

Adjust the `git add` paths if you chose a different dashboard or firmware layout. If Git says a path does not exist, stage the files that you actually copied instead. Do not stage `.pio`, `node_modules`, `.netlify`, or `cloud.zip`.

## Credentials and repository hygiene

Wi-Fi credentials and a sensor key had been stored directly in local firmware-header copies; those copies now contain placeholders. Rotate the previously used Wi-Fi password and sensor key before deploying or pushing, then set the replacement sensor key in both the ESP32 configuration and Netlify. Never commit database URLs, login passwords, session secrets, API tokens, or real Wi-Fi credentials. The firmware currently uses `WiFiClientSecure::setInsecure()`, which skips TLS certificate validation; use certificate validation for a security-hardened deployment.
