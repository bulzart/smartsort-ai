# SmartSort AI

An enclosed bin that sorts waste by itself. You put an item on the tray and press the button.
The ESP32 lights the chamber, takes a photo and sends it to a laptop. The laptop asks Gemini
what the item is, and the tray tips it to the correct side. A dashboard shows every scan live.

```
Button -> ESP32-S3 camera -> Wi-Fi -> laptop server (port 5000) -> Gemini
                ^                              |
                +------- verdict: tilt --------+----> dashboard in the browser
```

| File | What it is |
|---|---|
| `smartsort_gemini_bridge.py` | The server. Receives photos, asks Gemini, saves everything, serves the dashboard |
| `dashboard.html` | The dashboard. Must stay in the same folder as the server |
| `start_server.bat` | Double-click to start the server on Windows |
| `esp32/smartsort_esp32/smartsort_esp32.ino` | The program for the ESP32 |

**Do the steps in order.** The ESP32 waits for the hotspot when it starts, so the laptop comes first.

## What you need

- A Windows 10 or 11 laptop with internet access
- [Python 3.11 or newer](https://www.python.org/downloads/windows/). In the installer, keep the `py` launcher ticked
- [Arduino IDE 2](https://www.arduino.cc/en/software)
- A free Gemini API key from [Google AI Studio](https://aistudio.google.com/apikey)
- The bin and a USB **data** cable (a charge-only cable will not show a port)

Get the project: on GitHub, **Code > Download ZIP**, then unzip it. Or:

```
git clone https://github.com/bulzart/smartsort-ai.git
```

## Step 1. Save the Gemini key

Open PowerShell and run this with your own key:

```powershell
setx GEMINI_API_KEY "paste-your-key-here"
```

Close that window. The key only reaches windows opened afterwards.

This repository is public. Never write the key into a file here.

## Step 2. Start the server

Double-click `start_server.bat`. The first run installs what it needs and takes a minute or two.

If Windows Firewall asks, allow Python on **both private and public** networks. Without this the
ESP32 cannot reach the laptop.

Open <http://127.0.0.1:5000>. The badge at the top should say **LIVE**.

<details>
<summary>Starting it by hand instead (also for macOS and Linux)</summary>

```powershell
py -3 -m venv .venv
.venv\Scripts\python -m pip install -r requirements.txt
.venv\Scripts\python smartsort_gemini_bridge.py
```

On macOS or Linux, use `python3` and `.venv/bin/python`, and set the key with
`export GEMINI_API_KEY="..."`. The laptop's hotspot address will differ, so change `LAPTOP_IP` in step 4.

</details>

### Test it without the ESP32

Take any JPEG photo of a can or a wrapper, and in PowerShell run:

```powershell
curl.exe -X POST -H "Content-Type: image/jpeg" --data-binary "@C:\path\to\photo.jpg" http://127.0.0.1:5000/classify
```

It should print `recyclable`, `non_recyclable`, `not_sure` or `empty`, and the photo should appear on
the dashboard. If it prints `not_sure` and the dashboard shows "API error", the key or the internet
connection is the problem. The server window shows the exact reason.

## Step 3. Turn on the laptop hotspot

Windows **Settings > Network & internet > Mobile hotspot**:

1. Set a network name and password. Use plain letters and numbers.
2. Set the band to **2.4 GHz**. The ESP32-S3 cannot see 5 GHz networks.
3. Turn off **Power saving**, or Windows switches the hotspot off when nothing is connected.
4. Turn the hotspot on.

The laptop still needs its own internet connection, because Gemini runs online.

Check the address: with the hotspot on, run `ipconfig`. One adapter should show `192.168.137.1`.
If it shows another address, use that one in step 4.

## Step 4. Program the ESP32

**Install board support (once).** In Arduino IDE, open **File > Preferences** and paste this into
*Additional boards manager URLs*:

```
https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

Then open **Tools > Board > Boards Manager**, search for `esp32` and install **esp32 by Espressif Systems**.
The program was compiled with version **4.0.0**, so pick that one if a newer version gives errors.
No other libraries are needed.

**Open the program:** `esp32/smartsort_esp32/smartsort_esp32.ino`. Fill in the hotspot from step 3:

```cpp
const char* WIFI_SSID   = "your-hotspot-name";
const char* WIFI_PASS   = "your-hotspot-password";
const char* LAPTOP_IP   = "192.168.137.1";
```

Do not commit these two values to GitHub.

**Board settings**, all in the **Tools** menu:

| Setting | Value |
|---|---|
| Board | ESP32S3 Dev Module |
| PSRAM | **OPI PSRAM** (for modules marked N8R8 or N16R8) |
| Flash Size | 16MB for N16R8, 8MB for N8R8. The marking is on the metal can of the module |
| Partition Scheme | Huge APP (3MB No OTA/1MB SPIFFS) |
| USB CDC On Boot | Disabled on the port marked UART or COM, Enabled on the port marked USB |
| Port | The COM port that appears when you plug the board in |

Click **Upload**. If it stays on "Connecting...", hold **BOOT**, tap **RESET**, then release **BOOT**.

**First start.** Close the lid first, because the ESP32 measures the light inside when it boots.
Open **Tools > Serial Monitor** at **115200** baud and press RESET. You should see:

```
[CAM] Ready (VGA 640x480 PSRAM)
[BOOT 5/5] Connecting to Wi-Fi (...)
[READY] ESP32 IP: 192.168.137.x
```

The bin then beeps twice.

## Step 5. First scan

1. Put an item on the tray, close the lid and press the button.
2. Within a few seconds the tray tips, and the photo and verdict appear on the dashboard.

| Verdict | Tray | LEDs |
|---|---|---|
| Recyclable | Tips to 175° | Green |
| Non-recyclable | Tips to 5° | Red |
| Empty | Stays flat | Both |
| Not sure (under 70% confidence, or an error) | **Stays flat, remove the item by hand** | Both |

If items fall to the wrong side, swap the values of `ANGLE_RECYCLABLE` and `ANGLE_NON_REC`. Once the
directions are right, set `FAILSAFE_TILT_ON_NOT_SURE` to `true` to send uncertain items to the
non-recyclable side. The dashboard already counts them there.

## Wiring

These are the pins the program uses:

| Part | GPIO |
|---|---|
| Light sensor (GL5528 LDR divider) | 1 |
| Button, other leg to GND | 2 |
| Green LED | 38 |
| Red LED | 39 |
| Passive buzzer | 40 |
| SG90 servo signal | 41 |
| Light panel MOSFET gate (IRFZ44N) | 42 |

The camera uses its own built-in pins (4 to 13 and 15 to 18), so leave those free.

Before you power it:

- Join the grounds of the ESP32, the servo supply and the light panel supply.
- Power the LDR divider from **3.3 V**, never 5 V. 5 V can damage the ESP32 pin.
- Give the servo its own 5 V supply if the board resets when the tray moves.

## Every time you use it

1. Turn on the hotspot.
2. Double-click `start_server.bat`.
3. Power the bin with the lid closed and wait for the two beeps.
4. Open <http://127.0.0.1:5000>, press F11 for full screen, and press **Reset Session** to start from zero.
   Counts from last time come back otherwise.

Anyone on the hotspot can open the dashboard at `http://192.168.137.1:5000`, and can also reset it.
Share the hotspot password with care.

**If something fails during a demo**, switch on **Mock Mode** at the top. It replays real saved scans.
Scan each demo item once beforehand so there is something to replay.

## Where things are saved

Every photo goes into `gemini_autosave`, next to the server. **Reset Session** clears the counts
but keeps the photos. The folder is not uploaded to GitHub.

## Problems

| What you see | What to do |
|---|---|
| `GEMINI_API_KEY is not set` | Do step 1, then open a **new** window |
| Dashboard says **OFFLINE** | The server is not running. Start `start_server.bat` |
| Dashboard says **MOCK MODE** right away | The file was opened directly. Use <http://127.0.0.1:5000> |
| Every scan is "API error" | Read the reason in the server window: usually a wrong key, no internet or a used-up quota |
| Serial Monitor prints dots forever | Wrong hotspot name or password, hotspot off, or band not set to 2.4 GHz |
| `[HTTP] Error code: -1` | The laptop is not reachable. Check that the server runs, `LAPTOP_IP` is right, and the firewall allows it (below) |
| `Ready (QVGA 320x240 DRAM)` | PSRAM is off. Set **PSRAM** to **OPI PSRAM** and upload again |
| `Camera init failed` | Power off and reseat the camera ribbon cable. Check the PSRAM setting |
| Serial Monitor stays empty | Set it to 115200 baud, or change **USB CDC On Boot** and upload again |
| Tray moves the wrong way | Swap the two angles, see step 5 |
| Servo buzzes at the end of its travel | Use 170 and 10 in place of 175 and 5 |
| Photos are too dark or too bright | Close the lid and press RESET, so the light is measured again |

To test the connection from a phone on the hotspot, open `http://192.168.137.1:5000/ping`. It should
say `pong`. If it does not, open PowerShell **as administrator** and allow the port:

```powershell
New-NetFirewallRule -DisplayName "SmartSort" -Direction Inbound -Protocol TCP -LocalPort 5000 -Action Allow -RemoteAddress LocalSubnet
```
