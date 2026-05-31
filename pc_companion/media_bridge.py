"""
media_bridge.py  –  Remote Media Player PC companion
=====================================================
Connects to the Flipper Zero over Bluetooth LE (BLE serial profile),
reads the currently playing media via Windows SMTC and sends:
  T:<title>            – track title
  R:<artist>           – artist
  S:1 / S:0            – playing / paused
  IA:<288 hex chars>   – album art XBM rows 0-23
  IB:<288 hex chars>   – album art XBM rows 24-47

Receives control commands from Flipper:
  C:PP  – toggle play/pause
  C:NX  – next track
  C:PV  – previous track
  C:VU  – volume up
  C:VD  – volume down

Requirements:
  pip install bleak winsdk Pillow pycaw comtypes

Usage:
  python media_bridge.py [--scan]   # --scan just lists nearby BLE devices
"""

import asyncio
import sys
import io
import struct
import logging
import argparse
import threading
import ctypes
from typing import Optional

from PIL import Image
from bleak import BleakClient, BleakScanner

# Windows media session (SMTC)
try:
    import winrt.windows.media.control as wmc
    import winrt.windows.storage.streams as wss
except ImportError:
    print("ERROR: winrt packages are required.  Run: pip install winrt-windows-media-control winrt-windows-storage-streams")
    sys.exit(1)

# Volume control via pycaw
try:
    from ctypes import cast, POINTER
    from comtypes import CLSCTX_ALL
    from pycaw.pycaw import AudioUtilities, IAudioEndpointVolume

    def _get_volume_control():
        devices = AudioUtilities.GetSpeakers()
        interface = devices.Activate(IAudioEndpointVolume._iid_, CLSCTX_ALL, None)
        return cast(interface, POINTER(IAudioEndpointVolume))

    _vol_ctrl = _get_volume_control()

    def volume_up(step: float = 0.05) -> None:
        current = _vol_ctrl.GetMasterVolumeLevelScalar()
        _vol_ctrl.SetMasterVolumeLevelScalar(min(1.0, current + step), None)

    def volume_down(step: float = 0.05) -> None:
        current = _vol_ctrl.GetMasterVolumeLevelScalar()
        _vol_ctrl.SetMasterVolumeLevelScalar(max(0.0, current - step), None)

except Exception:
    logging.warning("pycaw not available – volume control disabled.")

    def volume_up(_step: float = 0.05) -> None:
        pass

    def volume_down(_step: float = 0.05) -> None:
        pass


# ── BLE UUIDs (Flipper serial profile) ──────────────────────────────────────
FLIPPER_SERVICE_UUID  = "8fe5b3d5-2e7f-4a98-2a48-7acc60fe0000"
# TX char  = Flipper transmits → PC reads (subscribe to notifications)
FLIPPER_TX_CHAR_UUID  = "19ed82ae-ed21-4c9d-4145-228e61fe0000"
# RX char  = Flipper receives  ← PC writes
FLIPPER_RX_CHAR_UUID  = "19ed82ae-ed21-4c9d-4145-228e62fe0000"

DEVICE_NAME_PREFIX = "FMedia"

# ── Image constants ──────────────────────────────────────────────────────────
ART_W, ART_H    = 48, 48
ART_BYTES       = ART_W * ART_H // 8          # 288
ART_HALF_BYTES  = ART_BYTES // 2              # 144
BLE_CHUNK_SIZE  = 128                         # safe write chunk for BLE

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
log = logging.getLogger("media_bridge")


# ─────────────────────────────────────────────────────────────────────────────
# Image helpers
# ─────────────────────────────────────────────────────────────────────────────

def pil_image_to_xbm_bytes(img: Image.Image) -> bytes:
    """
    Resize img to ART_W×ART_H and convert to XBM byte format
    expected by Flipper's canvas_draw_xbm():
      – 1 bit per pixel, packed LSB-first per byte
      – bit=1 means draw black, bit=0 means transparent (white bg)
    """
    img = img.resize((ART_W, ART_H), Image.LANCZOS).convert("L")
    # Dithered 1-bit: threshold or Floyd-Steinberg
    img = img.convert("1", dither=Image.FLOYDSTEINBERG)

    result = bytearray()
    pixels = img.load()
    for row in range(ART_H):
        for col_start in range(0, ART_W, 8):
            byte_val = 0
            for bit in range(8):
                col = col_start + bit
                if col < ART_W:
                    # PIL '1': 0=black, 255=white
                    # XBM: 1=draw black on Flipper
                    if pixels[col, row] == 0:
                        byte_val |= (1 << bit)   # LSB first
            result.append(byte_val)
    return bytes(result)


async def thumbnail_to_xbm(thumbnail_ref) -> Optional[bytes]:
    """Read a WinRT thumbnail stream and convert to XBM bytes."""
    try:
        stream = await thumbnail_ref.open_read_async()
        size = stream.size
        if size == 0:
            return None
        buf = wss.Buffer(size)
        result_buf = await stream.read_async(buf, size, wss.InputStreamOptions.READ_AHEAD)
        # winrt 3.x: IBuffer supports the buffer protocol directly
        raw = bytes(memoryview(result_buf))
        img = Image.open(io.BytesIO(raw))
        return pil_image_to_xbm_bytes(img)
    except Exception as exc:
        log.warning("Thumbnail conversion failed: %s", exc)
        return None


# ─────────────────────────────────────────────────────────────────────────────
# BLE helpers
# ─────────────────────────────────────────────────────────────────────────────

async def find_flipper() -> Optional[str]:
    """Scan for a BLE device whose name starts with DEVICE_NAME_PREFIX."""
    log.info("Scanning for '%s*' …", DEVICE_NAME_PREFIX)
    scan_result = await BleakScanner.discover(timeout=8.0, return_adv=True)
    # bleak 3.x returns dict[addr, (BLEDevice, AdvertisementData)]
    for addr, (device, adv) in scan_result.items():
        name = device.name or ""
        if name.startswith(DEVICE_NAME_PREFIX):
            log.info("Found: %s  (%s)", name, addr)
            return addr
    return None


async def ble_write(client: BleakClient, data: bytes) -> None:
    """Write data to the Flipper RX characteristic in safe-sized chunks."""
    for offset in range(0, len(data), BLE_CHUNK_SIZE):
        chunk = data[offset : offset + BLE_CHUNK_SIZE]
        await client.write_gatt_char(FLIPPER_RX_CHAR_UUID, chunk, response=False)
        await asyncio.sleep(0.01)


async def ble_write_line(client: BleakClient, line: str) -> None:
    await ble_write(client, line.encode())


# ─────────────────────────────────────────────────────────────────────────────
# Media session helpers
# ─────────────────────────────────────────────────────────────────────────────

async def get_active_session(manager):
    """Return the current media session or None."""
    try:
        return manager.get_current_session()
    except Exception:
        return None


async def send_media_info(
    client: BleakClient,
    session,
    prev_title: str = "",
    prev_artist: str = "",
    prev_playing: Optional[bool] = None,
) -> tuple[str, str, Optional[bool]]:
    """
    Read current media metadata and push changed fields to Flipper.
    Returns (new_title, new_artist, new_playing).
    """
    if session is None:
        return prev_title, prev_artist, prev_playing

    try:
        props = await session.try_get_media_properties_async()
        pb    = session.get_playback_info()

        title  = props.title  or ""
        artist = props.artist or ""
        is_playing = (
            pb.playback_status ==
            wmc.GlobalSystemMediaTransportControlsSessionPlaybackStatus.PLAYING
        )

        # ── Title
        if title != prev_title:
            await ble_write_line(client, f"T:{title}\n")
            log.info("Title: %s", title)

        # ── Artist
        if artist != prev_artist:
            await ble_write_line(client, f"R:{artist}\n")
            log.info("Artist: %s", artist)

        # ── Playing state
        if is_playing != prev_playing:
            await ble_write_line(client, f"S:{'1' if is_playing else '0'}\n")
            log.info("Playing: %s", is_playing)

        # ── Album art (send whenever title changes)
        if title != prev_title and props.thumbnail is not None:
            xbm = await thumbnail_to_xbm(props.thumbnail)
            if xbm is not None:
                half_a = xbm[:ART_HALF_BYTES]
                half_b = xbm[ART_HALF_BYTES:]
                await ble_write_line(client, "IA:" + half_a.hex() + "\n")
                await asyncio.sleep(0.05)
                await ble_write_line(client, "IB:" + half_b.hex() + "\n")
                log.info("Album art sent (%d bytes)", ART_BYTES)

        return title, artist, is_playing

    except Exception as exc:
        log.warning("Media info read failed: %s", exc)
        return prev_title, prev_artist, prev_playing


# ─────────────────────────────────────────────────────────────────────────────
# Command handler (Flipper → PC)
# ─────────────────────────────────────────────────────────────────────────────

# We store the current session in a module-level variable so the BLE notification
# handler (which is a sync callback) can look it up.
_current_session = None
_rx_buffer = bytearray()


def make_notification_handler(loop: asyncio.AbstractEventLoop):
    """Return a bleak notification handler that processes Flipper commands."""

    def handler(_char, data: bytearray) -> None:
        global _rx_buffer
        _rx_buffer.extend(data)
        while b"\n" in _rx_buffer:
            idx = _rx_buffer.index(b"\n")
            line = _rx_buffer[:idx].decode(errors="ignore").strip()
            _rx_buffer = _rx_buffer[idx + 1 :]
            if line:
                asyncio.run_coroutine_threadsafe(_handle_cmd(line), loop)

    return handler


async def _handle_cmd(line: str) -> None:
    global _current_session
    if not line.startswith("C:"):
        return
    cmd = line[2:]
    log.info("Command from Flipper: %s", cmd)

    if _current_session is None:
        return

    try:
        if cmd == "PP":
            await _current_session.try_toggle_play_pause_async()
        elif cmd == "NX":
            await _current_session.try_skip_next_async()
        elif cmd == "PV":
            await _current_session.try_skip_previous_async()
        elif cmd == "VU":
            volume_up()
        elif cmd == "VD":
            volume_down()
    except Exception as exc:
        log.warning("Command %s failed: %s", cmd, exc)


# ─────────────────────────────────────────────────────────────────────────────
# Main loop
# ─────────────────────────────────────────────────────────────────────────────

async def run(device_address: Optional[str] = None) -> None:
    global _current_session

    if device_address is None:
        device_address = await find_flipper()
    if device_address is None:
        log.error("Flipper not found. Make sure 'Remote Media' app is running on Flipper.")
        return

    # Get Windows media manager once (outside reconnect loop)
    manager = await wmc.GlobalSystemMediaTransportControlsSessionManager.request_async()
    loop = asyncio.get_event_loop()

    while True:
        log.info("Connecting to %s …", device_address)
        try:
            async with BleakClient(device_address, timeout=15.0) as client:
                log.info("Connected!")

                # Flipper's serial service requires pairing/authentication.
                # On Windows, pair() may briefly drop the BLE link while the
                # security handshake completes; we wait up to 8 s for the OS
                # to re-establish the connection automatically.
                try:
                    await client.pair()
                    log.info("Paired.")
                except Exception as pair_exc:
                    log.debug("pair(): %s", pair_exc)

                if not client.is_connected:
                    log.info("Waiting for OS reconnect after pairing (up to 8 s) …")
                    for _ in range(16):
                        await asyncio.sleep(0.5)
                        if client.is_connected:
                            log.info("Reconnected after pairing.")
                            break

                if not client.is_connected:
                    log.warning("Reconnect timed out – will retry in 5 s.")
                else:
                    # Subscribe to Flipper TX indications (button commands).
                    # Optional – fails gracefully if device is not yet paired.
                    notify_ok = False
                    try:
                        await client.start_notify(FLIPPER_TX_CHAR_UUID, make_notification_handler(loop))
                        notify_ok = True
                    except Exception as notify_exc:
                        log.warning("TX subscribe failed (%s) – button controls disabled.", notify_exc)

                    prev_title: str = ""
                    prev_artist: str = ""
                    prev_playing: Optional[bool] = None

                    log.info("Monitoring media – press Ctrl+C to stop.")

                    while client.is_connected:
                        try:
                            session = await get_active_session(manager)
                            _current_session = session

                            if session is None:
                                if prev_title:
                                    await ble_write_line(client, "T:Not playing\n")
                                    await ble_write_line(client, "R:\n")
                                    await ble_write_line(client, "S:0\n")
                                    prev_title   = ""
                                    prev_artist  = ""
                                    prev_playing = False
                            else:
                                prev_title, prev_artist, prev_playing = await send_media_info(
                                    client, session, prev_title, prev_artist, prev_playing
                                )
                        except asyncio.CancelledError:
                            raise
                        except Exception as exc:
                            log.warning("Loop error: %s", exc)

                        await asyncio.sleep(1.0)

                    if notify_ok:
                        try:
                            await client.stop_notify(FLIPPER_TX_CHAR_UUID)
                        except Exception:
                            pass
                    log.info("Disconnected. Retrying in 5 s …")

        except asyncio.CancelledError:
            return
        except Exception as conn_exc:
            log.warning("Connection failed: %s", conn_exc)

        await asyncio.sleep(5.0)


async def scan_only() -> None:
    log.info("Scanning for all BLE devices (10 s) …")
    scan_result = await BleakScanner.discover(timeout=10.0, return_adv=True)
    # bleak 3.x: dict[addr, (BLEDevice, AdvertisementData)]
    items = [(dev, adv) for dev, adv in scan_result.values()]
    items.sort(key=lambda x: -(x[1].rssi or -999))
    for device, adv in items:
        rssi = adv.rssi if adv.rssi is not None else -999
        print(f"  {device.address}  RSSI={rssi:4d}  {device.name or '(no name)'}")


# ─────────────────────────────────────────────────────────────────────────────
# Entry point
# ─────────────────────────────────────────────────────────────────────────────

if __name__ == "__main__":
    def _run(coro):
        """
        Run *coro* in a dedicated thread whose COM apartment is MTA.
        bleak 3.x requires MTA; the main console thread is STA by default.
        Ctrl+C in the main thread cancels the coroutine cleanly.
        """
        exc_holder: list = []
        loop_holder: list = []
        task_holder: list = []

        def _thread():
            ctypes.windll.ole32.CoInitializeEx(None, 0)  # COINIT_MULTITHREADED
            try:
                loop = asyncio.new_event_loop()
                asyncio.set_event_loop(loop)
                loop_holder.append(loop)
                task = loop.create_task(coro)
                task_holder.append(task)
                try:
                    loop.run_until_complete(task)
                except asyncio.CancelledError:
                    pass
                finally:
                    loop.close()
            except Exception as exc:
                exc_holder.append(exc)
            finally:
                ctypes.windll.ole32.CoUninitialize()

        t = threading.Thread(target=_thread, daemon=True)
        t.start()
        try:
            t.join()
        except KeyboardInterrupt:
            # Cancel the async task cleanly (raises CancelledError at the
            # current await point; avoids "no running event loop" on cleanup).
            if loop_holder and task_holder:
                loop_holder[0].call_soon_threadsafe(task_holder[0].cancel)
            t.join(timeout=3)
            print("\nStopped.")
            sys.exit(0)
        if exc_holder:
            raise exc_holder[0]

    parser = argparse.ArgumentParser(description="Remote Media Player – PC companion")
    parser.add_argument("--scan",    action="store_true", help="Scan and list BLE devices")
    parser.add_argument("--address", metavar="ADDR",      help="BLE address of Flipper (skip scan)")
    args = parser.parse_args()

    if args.scan:
        _run(scan_only())
    else:
        _run(run(args.address))
