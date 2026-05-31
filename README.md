# Remote Media Player

Control Windows media players (Spotify, YouTube, VLC, etc.) from your Flipper Zero over Bluetooth LE.  
The Flipper screen shows the **track title**, **artist**, and **48×48 album art**.  
Buttons on the Flipper send play/pause, next/prev, and volume commands back to the PC.

---

## Project structure

```
remote_media_player/          ← Flipper app (copy into Momentum firmware)
  application.fam
  remote_media_player.c
  helpers/
    ble_serial.h
    ble_serial.c

pc_companion/                 ← Python script that runs on the PC
  media_bridge.py
  requirements.txt
```

---

## Requirements

### Flipper Zero
- **Momentum Firmware** (the app uses its BLE serial profile helpers)
- A working BLE radio (all official Flipper Zero units)

### PC
- Windows 10/11 (SMTC media API is Windows-only)
- Python 3.10+
- Packages: `bleak winsdk Pillow pycaw comtypes`

---

## Building & flashing the Flipper app

1. Copy the `remote_media_player/` folder into:
   ```
   F:\fz\Momentum-Firmware\applications_user\remote_media_player\
   ```
   (it should already be there if you cloned this repo alongside the firmware)

2. Build with `ufbt` (recommended) or a full firmware build:
   ```powershell
   cd F:\fz\Momentum-Firmware
   ./fbt fap_remote_media_player
   ```
   The compiled `.fap` will appear under `dist/`.

3. Copy the `.fap` to `SD:/apps/Bluetooth/` on your Flipper via **qFlipper** or direct SD access.

---

## Setting up the PC companion

```powershell
cd pc_companion
pip install -r requirements.txt
```

### Run

```powershell
# Auto-scan for Flipper and connect
python media_bridge.py

# If you know the Flipper's BLE address (faster start)
python media_bridge.py --address AA:BB:CC:DD:EE:FF

# Just list nearby BLE devices (useful for finding your Flipper's address)
python media_bridge.py --scan
```

---

## Usage

1. On the Flipper, open **Apps → Bluetooth → Remote Media**.  
   The screen shows *"Waiting BT…"* in the status bar.

2. On the PC, run `python media_bridge.py`.  
   The script scans for a BLE device named `FMedia*` and connects.

3. Start playing anything on the PC (Spotify, browser, VLC…).  
   Title, artist, and album art appear on the Flipper within ~2 seconds.

### Flipper controls

| Button | Action |
|--------|--------|
| OK | Play / Pause |
| Right | Next track |
| Left | Previous track |
| Up | Volume up (+5 %) |
| Down | Volume down (−5 %) |
| Back | Exit app |

---

## Protocol reference

### PC → Flipper (BLE serial, newline-terminated)

| Message | Meaning |
|---------|---------|
| `T:<title>\n` | Track title |
| `R:<artist>\n` | Artist name |
| `S:1\n` / `S:0\n` | Playing / Paused |
| `IA:<288 hex chars>\n` | Album art XBM – rows 0–23 |
| `IB:<288 hex chars>\n` | Album art XBM – rows 24–47 |

### Flipper → PC

| Message | Meaning |
|---------|---------|
| `C:PP\n` | Toggle play/pause |
| `C:NX\n` | Next track |
| `C:PV\n` | Previous track |
| `C:VU\n` | Volume up |
| `C:VD\n` | Volume down |

Art format: 48×48 px, XBM (1 bit/pixel, LSB-first per byte, 1 = black).  
Sent in two halves to stay within the BLE serial MTU (~512 bytes).

---

## Troubleshooting

| Problem | Fix |
|---------|-----|
| `Flipper not found` | Make sure the Remote Media app is **open** on the Flipper before running the script. BLE advertising only runs while the app is active. |
| Album art not showing | Some players (e.g. browser tabs) don't expose a thumbnail via SMTC. The Flipper shows a music-note placeholder instead. |
| `pycaw not available` | Volume up/down is disabled but everything else works. Run `pip install pycaw comtypes` to enable it. |
| BLE connection drops | Re-run `media_bridge.py`. The Flipper will automatically show *"Waiting BT…"* and re-connect when the script restarts. |
