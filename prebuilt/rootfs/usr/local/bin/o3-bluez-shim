#!/opt/o3-bt-venv/bin/python
"""
o3-bluez-shim.py — Production userspace org.bluez D-Bus daemon backed by Google Bumble
over TCP H4 (`o3_aidl_bt_bridge` on 127.0.0.1:4716) for Xiaomi Pad 9 Pro Max (XRING O3).

Features (v2):
  - Persistent pairing/bonding keys (`JsonKeyStore` in `/var/lib/o3-bluez/keys.json`)
  - Automatic SSP / BLE JustWorks & Numeric Comparison `PairingDelegate`
  - MediaTek BT 6.0 HCI serialization: stops LE scan/Classic inquiry before connect to
    eliminate `HCI_LE_EXTENDED_CREATE_CONNECTION_COMMAND failed (0xC)`, uses hardware
    duplicate filtering + RSSI D-Bus throttling (<0.5% idle CPU)
  - Smart dual-mode transport selection (Audio/Classic HID -> BR/EDR, BLE -> LE, fallback)
  - Real Bluetooth Input via Linux `/dev/uhid`:
      * BLE HID-over-GATT (HOGP 0x1812) for BLE mice, keyboards, and gamepads
      * Classic BR/EDR HID (L2CAP PSM 0x0011/0x0013 + SDP descriptor) for Classic HID
  - Real Bluetooth Audio via Bumble AVDTP/A2DP Source + PipeWire virtual sink + ffmpeg SBC:
      * Auto-creates PipeWire sink (`Bluetooth · <Name>`), streams 44.1/48kHz Joint Stereo SBC
      * Auto-tears down sink on disconnect and restores tablet speakers
  - Exposes `org.bluez.Battery1` (Percentage) from BLE Battery Service (0x180F)
"""

import asyncio
import json
import os
import signal
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

from bumble import a2dp, avdtp, core, gatt, gatt_client, hci, hid, keys, pairing, sdp
from bumble.device import Device, DeviceConfiguration, Peer
from bumble.transport import open_transport

H4_TARGET = os.environ.get("O3_BT_H4", "tcp-client:127.0.0.1:4716")
ADAPTER_PATH = "/org/bluez/hci0"
STATE_DIR = Path("/var/lib/o3-bluez")
STATE_FILE = STATE_DIR / "devices.json"
KEYS_FILE = STATE_DIR / "keys.json"
DEFAULT_ALIAS = os.environ.get("O3_BT_NAME", "Xiaomi Pad 9 Pro Max")

BLUEZ_SERVICE = "org.bluez"
IFACE_OBJMGR = "org.freedesktop.DBus.ObjectManager"
IFACE_PROPS = "org.freedesktop.DBus.Properties"
IFACE_ADAPTER = "org.bluez.Adapter1"
IFACE_DEVICE = "org.bluez.Device1"
IFACE_BATTERY = "org.bluez.Battery1"
IFACE_AGENTMGR = "org.bluez.AgentManager1"

# Standard Bluetooth UUIDs
UUID_HID_SERVICE = core.UUID.from_16_bits(0x1812)
UUID_HID_REPORT_MAP = core.UUID.from_16_bits(0x2A4B)
UUID_HID_REPORT = core.UUID.from_16_bits(0x2A4D)
UUID_HID_PROTOCOL_MODE = core.UUID.from_16_bits(0x2A4E)
UUID_HID_CONTROL_POINT = core.UUID.from_16_bits(0x2A4C)
UUID_REPORT_REFERENCE = core.UUID.from_16_bits(0x2908)
UUID_BATTERY_SERVICE = core.UUID.from_16_bits(0x180F)
UUID_BATTERY_LEVEL = core.UUID.from_16_bits(0x2A19)

UUID_A2DP_SINK_STR = "0000110b-0000-1000-8000-00805f9b34fb"
UUID_HFP_HF_STR = "0000111e-0000-1000-8000-00805f9b34fb"
UUID_HSP_STR = "00001108-0000-1000-8000-00805f9b34fb"
UUID_HID_CLASSIC_STR = "00001124-0000-1000-8000-00805f9b34fb"
UUID_HOGP_STR = "00001812-0000-1000-8000-00805f9b34fb"

# Linux kernel /dev/uhid ABI (verified on kernel 6.18 ARM64: sizeof(uhid_event) == 4380)
UHID_EVENT_SIZE = 4380
UHID_DESTROY = 1
UHID_CREATE2 = 11
UHID_INPUT2 = 12
BUS_BLUETOOTH = 0x05

RSSI_EMIT_INTERVAL = 2.5
RSSI_EMIT_DELTA = 6


def clean_str(val) -> str:
    if isinstance(val, (bytes, bytearray)):
        val = val.decode("utf-8", errors="ignore")
    return "".join(ch for ch in str(val) if ch >= " " and ch != "\x7f").strip()


def dev_path(addr: str) -> str:
    return f"{ADAPTER_PATH}/dev_{addr.upper().replace(':', '_')}"


def icon_from_cod(cod: int) -> str:
    major = (cod >> 8) & 0x1F
    if major == 0x04:
        return "audio-headset"
    if major == 0x05:
        minor = (cod >> 2) & 0x3F
        if minor & 0x10:
            return "input-keyboard"
        if minor & 0x20:
            return "input-mouse"
        return "input-gaming"
    if major == 0x02:
        return "phone"
    if major == 0x01:
        return "computer"
    return ""


def icon_from_appearance(app: int) -> str:
    cat = app >> 6
    if cat == 15:
        sub = app & 0x3F
        if sub == 1:
            return "input-keyboard"
        if sub == 2:
            return "input-mouse"
        return "input-gaming"
    if cat in (16, 17, 33, 34, 35, 36):
        return "audio-headset"
    if cat == 1:
        return "phone"
    if cat == 2:
        return "computer"
    if cat == 3:
        return "watch"
    return ""


def uuid_to_str(u) -> str:
    s = str(u).lower()
    if len(s) == 4:
        return f"0000{s}-0000-1000-8000-00805f9b34fb"
    if s.startswith("uuid-16:"):
        code = s.split(":", 1)[1].strip().split()[0]
        return f"0000{code.zfill(4)}-0000-1000-8000-00805f9b34fb"
    return s


def report_map_has_report_ids(rd: bytes) -> bool:
    """Scan a HID Report Descriptor for Global Report ID item (tag 0x85)."""
    i = 0
    n = len(rd)
    while i < n:
        b = rd[i]
        if b == 0xFE:  # Long item
            if i + 1 >= n:
                break
            i += 3 + rd[i + 1]
            continue
        size = b & 0x03
        if size == 3:
            size = 4
        if (b & 0xFC) == 0x84:  # Global item, tag 8 = Report ID (0x85)
            return True
        i += 1 + size
    return False


# =============================================================================
# 1. Linux /dev/uhid Virtual HID Device Bridge (BLE HOGP + Classic HID)
# =============================================================================
class UhidBridge:
    def __init__(self, name: str, uniq: str, report_desc: bytes, vendor: int = 0, product: int = 0):
        self.name = (clean_str(name) or "Bluetooth HID")[:127]
        self.uniq = clean_str(uniq)[:63]
        self.report_desc = bytes(report_desc[:4096])
        self.uses_report_ids = report_map_has_report_ids(self.report_desc)
        self.fd = -1

        fd = os.open("/dev/uhid", os.O_RDWR | os.O_NONBLOCK)
        try:
            payload = struct.pack(
                "<I128s64s64sHHIIII4096s",
                UHID_CREATE2,
                self.name.encode("utf-8")[:127],
                b"o3-bluez-shim",
                self.uniq.encode("utf-8")[:63],
                len(self.report_desc),
                BUS_BLUETOOTH,
                vendor & 0xFFFFFFFF,
                product & 0xFFFFFFFF,
                0,
                0,
                self.report_desc,
            )
            if len(payload) < UHID_EVENT_SIZE:
                payload += b"\x00" * (UHID_EVENT_SIZE - len(payload))
            os.write(fd, payload[:UHID_EVENT_SIZE])
            self.fd = fd
            print(
                f"[o3-bluez] UHID created: '{self.name}' ({self.uniq}) rd_len={len(self.report_desc)} report_ids={self.uses_report_ids}",
                flush=True,
            )
        except Exception:
            os.close(fd)
            raise

    def send_input(self, data: bytes, report_id: int = 0) -> None:
        if self.fd < 0 or not data:
            return
        if self.uses_report_ids and report_id > 0:
            buf = bytes([report_id & 0xFF]) + bytes(data)
        else:
            buf = bytes(data)
        buf = buf[:4096]
        pkt = struct.pack("<IH4096s", UHID_INPUT2, len(buf), buf)
        if len(pkt) < UHID_EVENT_SIZE:
            pkt += b"\x00" * (UHID_EVENT_SIZE - len(pkt))
        try:
            os.write(self.fd, pkt[:UHID_EVENT_SIZE])
        except OSError:
            pass

    def close(self) -> None:
        if self.fd < 0:
            return
        fd = self.fd
        self.fd = -1
        try:
            pkt = struct.pack("<I", UHID_DESTROY) + b"\x00" * (UHID_EVENT_SIZE - 4)
            os.write(fd, pkt)
        except OSError:
            pass
        try:
            os.close(fd)
        except OSError:
            pass
        print(f"[o3-bluez] UHID destroyed: '{self.name}' ({self.uniq})", flush=True)


# =============================================================================
# 2. A2DP Audio Source Bridge (PipeWire null-sink -> parec -> ffmpeg SBC -> AVDTP)
# =============================================================================
def _run_pactl(*args) -> str:
    cmd = ["sudo", "-u", "droid", "env", "XDG_RUNTIME_DIR=/run/user/1000", "pactl", *args]
    try:
        return subprocess.check_output(cmd, stderr=subprocess.DEVNULL, text=True, timeout=3.0).strip()
    except Exception:
        return ""


class A2dpAudioSession:
    SINK_NAME = "o3_bt_a2dp"

    def __init__(self, device_name: str, addr: str):
        self.device_name = clean_str(device_name) or addr
        self.addr = addr
        self.protocol = None
        self.stream = None
        self.module_id = ""
        self.prev_default_sink = ""
        self.parec_proc = None
        self.ffmpeg_proc = None
        self.closed = False

    async def start(self, connection) -> bool:
        print(f"[o3-bluez] A2DP: connecting AVDTP to {self.device_name} ({self.addr})...", flush=True)
        self.protocol = await avdtp.Protocol.connect(connection)
        endpoints = await self.protocol.discover_remote_endpoints()
        remote_sink = self.protocol.find_remote_sink_by_codec(a2dp.A2DP_SBC_CODEC_TYPE)
        if not remote_sink:
            print(f"[o3-bluez] A2DP: no SBC sink found among {len(endpoints)} endpoints", flush=True)
            return False

        # Inspect remote SBC capabilities and choose 44.1kHz or 48kHz Joint Stereo
        remote_sbc = None
        for cap in remote_sink.capabilities:
            if cap.service_category == avdtp.AVDTP_MEDIA_CODEC_SERVICE_CATEGORY:
                if getattr(cap, "media_codec_type", None) == a2dp.A2DP_SBC_CODEC_TYPE:
                    remote_sbc = cap.media_codec_information
                    break

        sample_rate = 44100
        sr_flag = a2dp.SBC_44100_SAMPLING_FREQUENCY
        min_bp, max_bp = 2, 53
        if remote_sbc is not None:
            if remote_sbc.sampling_frequency & a2dp.SBC_48000_SAMPLING_FREQUENCY:
                sample_rate = 48000
                sr_flag = a2dp.SBC_48000_SAMPLING_FREQUENCY
            elif remote_sbc.sampling_frequency & a2dp.SBC_44100_SAMPLING_FREQUENCY:
                sample_rate = 44100
                sr_flag = a2dp.SBC_44100_SAMPLING_FREQUENCY
            min_bp = max(2, int(getattr(remote_sbc, "minimum_bitpool_value", 2)))
            max_bp = min(53, int(getattr(remote_sbc, "maximum_bitpool_value", 53)))
            if max_bp < min_bp:
                max_bp = min_bp

        sbc_codec_info = a2dp.SbcMediaCodecInformation(
            sampling_frequency=sr_flag,
            channel_mode=a2dp.SBC_JOINT_STEREO_CHANNEL_MODE,
            block_length=a2dp.SBC_16_BLOCK_LENGTH,
            subbands=a2dp.SBC_8_SUBBANDS,
            allocation_method=a2dp.SBC_LOUDNESS_ALLOCATION_METHOD,
            minimum_bitpool_value=min_bp,
            maximum_bitpool_value=max_bp,
        )

        # Create PipeWire virtual sink and capture pipeline
        self._create_pipewire_sink(sample_rate)

        async def read_sbc(size: int) -> bytes:
            if self.closed or not self.ffmpeg_proc or not self.ffmpeg_proc.stdout:
                return b""
            try:
                data = await self.ffmpeg_proc.stdout.read(size)
                return data
            except Exception:
                return b""

        source = self.protocol.add_source(
            a2dp.A2DP_SBC_CODEC_TYPE,
            a2dp.SbcMediaCodecInformation(
                sampling_frequency=(
                    a2dp.SBC_44100_SAMPLING_FREQUENCY | a2dp.SBC_48000_SAMPLING_FREQUENCY
                ),
                channel_mode=(
                    a2dp.SBC_JOINT_STEREO_CHANNEL_MODE | a2dp.SBC_STEREO_CHANNEL_MODE
                ),
                block_length=a2dp.SBC_16_BLOCK_LENGTH,
                subbands=a2dp.SBC_8_SUBBANDS,
                allocation_method=a2dp.SBC_LOUDNESS_ALLOCATION_METHOD,
                minimum_bitpool_value=2,
                maximum_bitpool_value=53,
            ),
            a2dp.SbcPacketSource(read_sbc, 672).packet_generator(),
        )

        config = [
            avdtp.ServiceCapabilities(avdtp.AVDTP_MEDIA_TRANSPORT_SERVICE_CATEGORY),
            avdtp.MediaCodecCapabilities(
                media_type=avdtp.AVDTP_AUDIO_MEDIA_TYPE,
                media_codec_type=a2dp.A2DP_SBC_CODEC_TYPE,
                media_codec_information=sbc_codec_info,
            ),
        ]

        await self._start_encoder_pipeline(sample_rate)
        self.stream = await self.protocol.create_stream(source, remote_sink)
        await self.stream.configure(config)
        await self.stream.open()
        await self.stream.start()
        print(
            f"[o3-bluez] A2DP STREAMING ACTIVE -> '{self.device_name}' ({sample_rate}Hz SBC bitpool={max_bp})",
            flush=True,
        )
        return True

    def _create_pipewire_sink(self, sample_rate: int) -> None:
        self.prev_default_sink = _run_pactl("get-default-sink")
        # Remove any stale module-null-sink named o3_bt_a2dp
        mods = _run_pactl("list", "short", "modules")
        for line in mods.splitlines():
            if self.SINK_NAME in line:
                mid = line.split("\t", 1)[0].strip()
                if mid.isdigit():
                    _run_pactl("unload-module", mid)

        safe_desc = self.device_name.replace(" ", "_").replace("'", "").replace('"', "")
        self.module_id = _run_pactl(
            "load-module",
            "module-null-sink",
            f"sink_name={self.SINK_NAME}",
            f"sink_properties=device.description=Bluetooth_{safe_desc}",
            f"rate={sample_rate}",
            "channels=2",
        )
        if self.module_id:
            _run_pactl("set-default-sink", self.SINK_NAME)
            # Move active playback streams to the BT sink
            inputs = _run_pactl("list", "short", "sink-inputs")
            for line in inputs.splitlines():
                iid = line.split("\t", 1)[0].strip()
                if iid.isdigit():
                    _run_pactl("move-sink-input", iid, self.SINK_NAME)

    async def _start_encoder_pipeline(self, sample_rate: int) -> None:
        # parec captures PipeWire virtual sink monitor -> ffmpeg encodes raw SBC frames
        r_fd, w_fd = os.pipe()
        try:
            self.parec_proc = await asyncio.create_subprocess_exec(
                "sudo", "-u", "droid", "env", "XDG_RUNTIME_DIR=/run/user/1000",
                "parec",
                "-d", f"{self.SINK_NAME}.monitor",
                f"--rate={sample_rate}",
                "--channels=2",
                "--format=s16le",
                "--latency-msec=40",
                stdout=w_fd,
                stderr=asyncio.subprocess.DEVNULL,
            )
            self.ffmpeg_proc = await asyncio.create_subprocess_exec(
                "ffmpeg",
                "-hide_banner", "-loglevel", "error",
                "-f", "s16le", "-ar", str(sample_rate), "-ac", "2", "-i", "pipe:0",
                "-c:a", "sbc", "-b:a", "328k", "-f", "sbc", "pipe:1",
                stdin=r_fd,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.DEVNULL,
            )
        finally:
            os.close(r_fd)
            os.close(w_fd)

    async def close(self) -> None:
        if self.closed:
            return
        self.closed = True
        try:
            if self.stream:
                await asyncio.wait_for(self.stream.close(), timeout=2.0)
        except Exception:
            pass
        self.stream = None
        for proc in (self.parec_proc, self.ffmpeg_proc):
            if proc and proc.returncode is None:
                try:
                    proc.terminate()
                    await asyncio.wait_for(proc.wait(), timeout=1.5)
                except Exception:
                    try:
                        proc.kill()
                    except Exception:
                        pass
        self.parec_proc = None
        self.ffmpeg_proc = None
        if self.module_id:
            _run_pactl("unload-module", self.module_id)
            self.module_id = ""
        if self.prev_default_sink and self.prev_default_sink != self.SINK_NAME:
            _run_pactl("set-default-sink", self.prev_default_sink)
        else:
            _run_pactl("set-default-sink", "o3_aaudio_speakers")
        print(f"[o3-bluez] A2DP closed for '{self.device_name}' (speakers restored)", flush=True)


# =============================================================================
# 3. Pairing Delegate (SSP JustWorks / Numeric Comparison / BLE Bonding)
# =============================================================================
class O3PairingDelegate(pairing.PairingDelegate):
    def __init__(self):
        super().__init__(
            io_capability=pairing.PairingDelegate.IoCapability.DISPLAY_OUTPUT_AND_YES_NO_INPUT,
        )

    async def accept(self) -> bool:
        return True

    async def compare_numbers(self, number: int, digits: int = 6) -> bool:
        print(f"[o3-bluez] pairing auto-confirm numeric comparison: {number:0{digits}d}", flush=True)
        return True

    async def display_number(self, number: int, digits: int = 6) -> None:
        print(f"[o3-bluez] pairing passkey: {number:0{digits}d}", flush=True)

    async def get_number(self) -> int:
        return 0

    async def get_string(self, max_length: int) -> str:
        return "0000"


# =============================================================================
# 4. Device Record & BlueZ State
# =============================================================================
class DeviceRecord:
    def __init__(self, addr: str, addr_type: str = "public"):
        self.address = addr.upper()
        self.address_type = addr_type  # "public" or "random"
        self.name = ""
        self.alias = self.address
        self.cod = 0
        self.icon = ""
        self.paired = False
        self.bonded = False
        self.trusted = False
        self.blocked = False
        self.connected = False
        self.rssi = None
        self.battery = None  # int 0..100 if BLE Battery Service available
        self.uuids = set()
        self.is_le = False
        self.is_classic = False
        self.last_seen = time.time()
        self.last_rssi_emit = 0.0
        self.last_emitted_rssi = None
        self.dbus_obj = None
        self.connection = None
        self.uhid: UhidBridge | None = None
        self.hid_host = None
        self.a2dp_session: A2dpAudioSession | None = None

    def prefer_classic(self) -> bool:
        major = (self.cod >> 8) & 0x1F
        if major == 0x04:  # Audio/Video (headphones, speakers)
            return True
        if UUID_A2DP_SINK_STR in self.uuids or UUID_HFP_HF_STR in self.uuids or UUID_HSP_STR in self.uuids:
            return True
        if UUID_HOGP_STR in self.uuids:
            return False
        if self.is_classic and (major == 0x05 or UUID_HID_CLASSIC_STR in self.uuids or not self.is_le):
            return True
        return False

    def to_props(self):
        p = {
            "Address": dbus.String(clean_str(self.address)),
            "AddressType": dbus.String(clean_str(self.address_type)),
            "Alias": dbus.String(clean_str(self.alias or self.name or self.address)),
            "Class": dbus.UInt32(self.cod),
            "Paired": dbus.Boolean(self.paired),
            "Bonded": dbus.Boolean(self.bonded),
            "Trusted": dbus.Boolean(self.trusted),
            "Blocked": dbus.Boolean(self.blocked),
            "LegacyPairing": dbus.Boolean(False),
            "Connected": dbus.Boolean(self.connected),
            "ServicesResolved": dbus.Boolean(self.connected),
            "UUIDs": dbus.Array([dbus.String(clean_str(u)) for u in sorted(self.uuids)], signature="s"),
            "Adapter": dbus.ObjectPath(ADAPTER_PATH),
        }
        cname = clean_str(self.name)
        if cname:
            p["Name"] = dbus.String(cname)
        if self.icon:
            p["Icon"] = dbus.String(clean_str(self.icon))
        if self.rssi is not None:
            p["RSSI"] = dbus.Int16(max(-128, min(127, int(self.rssi))))
        return p

    def to_saved(self):
        return {
            "address": self.address,
            "address_type": self.address_type,
            "name": self.name,
            "alias": self.alias,
            "cod": self.cod,
            "icon": self.icon,
            "paired": self.paired,
            "bonded": self.bonded,
            "trusted": self.trusted,
            "uuids": sorted(self.uuids),
            "is_le": self.is_le,
            "is_classic": self.is_classic,
        }


def _extract_hid_descriptor_from_sdp(records) -> bytes:
    """Walk SDP HIDDescriptorList (attr 0x0206) data elements and return raw HID report descriptor."""
    for rec in records or []:
        for attr in rec:
            if getattr(attr, "id", None) == 0x0206:
                val = attr.value
                # Typically Sequence([Sequence([UInt8(0x22), Bytes(descriptor)])])
                stack = [val]
                while stack:
                    cur = stack.pop()
                    v = getattr(cur, "value", cur)
                    if isinstance(v, (bytes, bytearray)) and len(v) >= 8:
                        return bytes(v)
                    if isinstance(v, (list, tuple)):
                        stack.extend(reversed(v))
    return b""


class BluezState:
    def __init__(self):
        self.bus = None
        self.objmgr = None
        self.adapter = None
        self.loop = None
        self.bt_device = None
        self.transport = None
        self.bt_address = "00:00:00:00:00:00"
        self.powered = False
        self.discovering = False
        self.discoverable = False
        self.pairable = True
        self.alias = DEFAULT_ALIAS
        self.devices: dict[str, DeviceRecord] = {}
        self.agent_path = None
        self._hci_lock: asyncio.Lock | None = None
        self._le_scanning = False
        self._classic_discovering = False
        self._scan_timer_task: asyncio.Task | None = None
        self.load_saved()

    def load_saved(self):
        try:
            if STATE_FILE.exists():
                data = json.loads(STATE_FILE.read_text())
                for addr, d in data.items():
                    rec = DeviceRecord(addr, d.get("address_type", "public"))
                    rec.name = d.get("name", "")
                    rec.alias = d.get("alias", rec.name or rec.address)
                    rec.cod = int(d.get("cod", 0))
                    rec.icon = d.get("icon", "")
                    rec.paired = bool(d.get("paired", False))
                    rec.bonded = bool(d.get("bonded", False))
                    rec.trusted = bool(d.get("trusted", False))
                    rec.uuids = set(d.get("uuids", []))
                    rec.is_le = bool(d.get("is_le", False))
                    rec.is_classic = bool(d.get("is_classic", False))
                    if rec.paired or rec.trusted:
                        self.devices[rec.address] = rec
        except Exception as e:
            print(f"[o3-bluez] load_saved warn: {e}", file=sys.stderr, flush=True)

    def save_devices(self):
        try:
            STATE_DIR.mkdir(parents=True, exist_ok=True)
            saved = {a: r.to_saved() for a, r in self.devices.items() if r.paired or r.trusted}
            tmp = STATE_FILE.with_suffix(".json.tmp")
            tmp.write_text(json.dumps(saved, indent=2))
            os.replace(tmp, STATE_FILE)
        except Exception as e:
            print(f"[o3-bluez] save_devices warn: {e}", file=sys.stderr, flush=True)

    def submit(self, coro, timeout=25.0):
        if not self.loop:
            raise RuntimeError("BT worker loop not ready")
        fut = asyncio.run_coroutine_threadsafe(coro, self.loop)
        return fut.result(timeout=timeout)

    def emit_device_added_or_changed(self, rec: DeviceRecord, changed: dict, iface: str = IFACE_DEVICE):
        def _do():
            path = dev_path(rec.address)
            if rec.dbus_obj is None:
                rec.dbus_obj = BluezDevice(self, path, rec)
                if self.objmgr:
                    ifaces = {IFACE_DEVICE: dbus.Dictionary(rec.to_props(), signature="sv")}
                    if rec.battery is not None:
                        ifaces[IFACE_BATTERY] = dbus.Dictionary(
                            {"Percentage": dbus.Byte(rec.battery)}, signature="sv"
                        )
                    self.objmgr.InterfacesAdded(
                        dbus.ObjectPath(path),
                        dbus.Dictionary(ifaces, signature="sa{sv}"),
                    )
            elif changed:
                rec.dbus_obj.PropertiesChanged(
                    iface,
                    dbus.Dictionary(changed, signature="sv"),
                    dbus.Array([], signature="s"),
                )
            return False

        GLib.idle_add(_do)

    def emit_adapter_props(self, changed: dict):
        def _do():
            if self.adapter:
                self.adapter.PropertiesChanged(
                    IFACE_ADAPTER,
                    dbus.Dictionary(changed, signature="sv"),
                    dbus.Array([], signature="s"),
                )
            return False

        GLib.idle_add(_do)

    def remove_device_obj(self, addr: str):
        addr = addr.upper()
        rec = self.devices.pop(addr, None)
        if not rec:
            return
        self.save_devices()
        if self.bt_device and getattr(self.bt_device, "keystore", None) and self.loop:
            async def _del_key():
                try:
                    await self.bt_device.keystore.delete(addr)
                except Exception:
                    pass
                try:
                    await self.bt_device.keystore.delete(addr + "/P")
                except Exception:
                    pass
            asyncio.run_coroutine_threadsafe(_del_key(), self.loop)

        def _do():
            if rec.dbus_obj is not None:
                path = dev_path(rec.address)
                if self.objmgr:
                    self.objmgr.InterfacesRemoved(
                        dbus.ObjectPath(path),
                        dbus.Array([IFACE_DEVICE, IFACE_BATTERY], signature="s"),
                    )
                rec.dbus_obj.remove_from_connection()
                rec.dbus_obj = None
            return False

        GLib.idle_add(_do)

    # ---- Bumble async lifecycle ----
    async def bt_init(self):
        self._hci_lock = asyncio.Lock()
        STATE_DIR.mkdir(parents=True, exist_ok=True)
        print(f"[o3-bluez] connecting H4 transport: {H4_TARGET}", flush=True)
        self.transport = await open_transport(H4_TARGET)
        cfg = DeviceConfiguration(
            name=self.alias,
            class_of_device=0x001C010C,  # Computer / Handheld/Laptop
            classic_enabled=True,
            le_enabled=True,
            classic_sc_enabled=True,
            classic_ssp_enabled=True,
            classic_smp_enabled=True,
            classic_accept_any=True,
            connectable=True,
            discoverable=False,
            io_capability=pairing.PairingDelegate.IoCapability.DISPLAY_OUTPUT_AND_YES_NO_INPUT,
        )
        self.bt_device = Device.from_config_with_hci(cfg, self.transport.source, self.transport.sink)
        self.bt_device.pairing_config_factory = lambda _conn: pairing.PairingConfig(
            sc=True,
            mitm=False,
            bonding=True,
            delegate=O3PairingDelegate(),
        )
        self.bt_device.on("advertisement", self.on_le_adv)
        self.bt_device.on("inquiry_result", self.on_inquiry_result)
        self.bt_device.on("connection", self.on_connection)

        await self.bt_device.power_on()
        self.bt_address = str(self.bt_device.public_address).split("/")[0].upper()
        # Attach persistent JsonKeyStore bound to controller BD_ADDR
        try:
            self.bt_device.keystore = keys.JsonKeyStore(
                namespace=self.bt_address,
                filename=str(KEYS_FILE),
            )
            print(f"[o3-bluez] persistent keystore ready: {KEYS_FILE}", flush=True)
        except Exception as e:
            print(f"[o3-bluez] keystore init warn: {e}", file=sys.stderr, flush=True)

        self.powered = True
        print(f"[o3-bluez] controller ONLINE BD_ADDR={self.bt_address} name='{self.alias}'", flush=True)
        self.emit_adapter_props({
            "Address": dbus.String(self.bt_address),
            "Powered": dbus.Boolean(True),
        })

    def on_le_adv(self, adv):
        addr = str(adv.address).split("/")[0].upper()
        addr_type = "random" if adv.address.address_type != hci.Address.PUBLIC_DEVICE_ADDRESS else "public"
        now = time.time()
        changed = {}
        rec = self.devices.get(addr)
        is_new = rec is None
        if is_new:
            rec = DeviceRecord(addr, addr_type)
            self.devices[addr] = rec
        rec.is_le = True
        rec.last_seen = now

        ad = adv.data
        name = ad.get(core.AdvertisingData.COMPLETE_LOCAL_NAME) or ad.get(core.AdvertisingData.SHORTENED_LOCAL_NAME)
        if name:
            name = clean_str(name)
            if name and name != rec.name:
                rec.name = name
                if rec.alias == rec.address or not rec.alias:
                    rec.alias = name
                    changed["Alias"] = dbus.String(rec.alias)
                changed["Name"] = dbus.String(rec.name)

        app = ad.get(core.AdvertisingData.APPEARANCE)
        if app is not None and not rec.icon:
            ic = icon_from_appearance(int(app))
            if ic:
                rec.icon = ic
                changed["Icon"] = dbus.String(ic)

        for ukey in (
            core.AdvertisingData.COMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS,
            core.AdvertisingData.INCOMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS,
            core.AdvertisingData.COMPLETE_LIST_OF_128_BIT_SERVICE_CLASS_UUIDS,
        ):
            vals = ad.get(ukey)
            if vals:
                before = len(rec.uuids)
                for u in vals:
                    rec.uuids.add(uuid_to_str(u))
                if len(rec.uuids) != before:
                    changed["UUIDs"] = dbus.Array([dbus.String(x) for x in sorted(rec.uuids)], signature="s")

        # Throttle RSSI-only emissions to prevent D-Bus/CPU storm
        if adv.rssi is not None:
            rec.rssi = adv.rssi
            rssi_changed = (
                rec.last_emitted_rssi is None
                or abs(int(adv.rssi) - int(rec.last_emitted_rssi)) >= RSSI_EMIT_DELTA
                or (now - rec.last_rssi_emit) >= RSSI_EMIT_INTERVAL
            )
            if is_new or changed or rssi_changed:
                rec.last_emitted_rssi = adv.rssi
                rec.last_rssi_emit = now
                changed["RSSI"] = dbus.Int16(max(-128, min(127, int(adv.rssi))))

        if is_new or changed:
            self.emit_device_added_or_changed(rec, changed)

    def on_inquiry_result(self, address, class_of_device, data, rssi):
        addr = str(address).split("/")[0].upper()
        now = time.time()
        changed = {}
        rec = self.devices.get(addr)
        is_new = rec is None
        if is_new:
            rec = DeviceRecord(addr, "public")
            self.devices[addr] = rec
        rec.is_classic = True
        rec.last_seen = now
        if class_of_device and rec.cod != int(class_of_device):
            rec.cod = int(class_of_device)
            changed["Class"] = dbus.UInt32(rec.cod)
            ic = icon_from_cod(rec.cod)
            if ic and ic != rec.icon:
                rec.icon = ic
                changed["Icon"] = dbus.String(ic)
        if data:
            name = data.get(core.AdvertisingData.COMPLETE_LOCAL_NAME) or data.get(core.AdvertisingData.SHORTENED_LOCAL_NAME)
            if name:
                name = clean_str(name)
                if name and name != rec.name:
                    rec.name = name
                    if rec.alias == rec.address or not rec.alias:
                        rec.alias = name
                        changed["Alias"] = dbus.String(rec.alias)
                    changed["Name"] = dbus.String(rec.name)
        if rssi is not None:
            rec.rssi = rssi
            if is_new or changed or (now - rec.last_rssi_emit) >= RSSI_EMIT_INTERVAL:
                rec.last_rssi_emit = now
                rec.last_emitted_rssi = rssi
                changed["RSSI"] = dbus.Int16(max(-128, min(127, int(rssi))))
        if is_new or changed:
            self.emit_device_added_or_changed(rec, changed)

    def on_connection(self, connection):
        addr = str(connection.peer_address).split("/")[0].upper()
        rec = self.devices.get(addr)
        if not rec:
            rec = DeviceRecord(addr, "public")
            self.devices[addr] = rec
        rec.connection = connection
        rec.connected = True
        self.emit_device_added_or_changed(rec, {
            "Connected": dbus.Boolean(True),
            "ServicesResolved": dbus.Boolean(True),
        })

        def _on_disc(reason):
            print(f"[o3-bluez] disconnected {rec.alias} ({rec.address}) reason={reason}", flush=True)
            rec.connection = None
            rec.connected = False
            asyncio.create_task(self._teardown_profiles(rec))
            self.emit_device_added_or_changed(rec, {
                "Connected": dbus.Boolean(False),
                "ServicesResolved": dbus.Boolean(False),
            })

        connection.on("disconnection", _on_disc)

    async def _teardown_profiles(self, rec: DeviceRecord):
        if rec.uhid is not None:
            rec.uhid.close()
            rec.uhid = None
        if rec.hid_host is not None:
            try:
                await rec.hid_host.disconnect_interrupt_channel()
            except Exception:
                pass
            try:
                await rec.hid_host.disconnect_control_channel()
            except Exception:
                pass
            rec.hid_host = None
        if rec.a2dp_session is not None:
            try:
                await rec.a2dp_session.close()
            except Exception:
                pass
            rec.a2dp_session = None

    async def _attach_le_profiles(self, rec: DeviceRecord, conn):
        try:
            # Encrypt automatically if bonded keys exist
            try:
                if self.bt_device.keystore:
                    stored = await self.bt_device.keystore.get(str(conn.peer_address))
                    if stored is None:
                        stored = await self.bt_device.keystore.get(rec.address)
                    if stored is not None:
                        await conn.encrypt()
            except Exception as e:
                print(f"[o3-bluez] LE encrypt note ({rec.address}): {e}", flush=True)

            async with Peer(conn) as peer:
                await peer.discover_services()
                uuids_before = len(rec.uuids)
                for svc in peer.services:
                    rec.uuids.add(uuid_to_str(svc.uuid))
                if len(rec.uuids) != uuids_before:
                    self.emit_device_added_or_changed(rec, {
                        "UUIDs": dbus.Array([dbus.String(x) for x in sorted(rec.uuids)], signature="s"),
                    })

                # 1. Battery Service (0x180F)
                batt_svcs = peer.get_services_by_uuid(UUID_BATTERY_SERVICE)
                if batt_svcs:
                    await peer.discover_characteristics(service=batt_svcs[0])
                    batt_chars = peer.get_characteristics_by_uuid(UUID_BATTERY_LEVEL, service=batt_svcs[0])
                    if batt_chars:
                        try:
                            val = await peer.read_value(batt_chars[0])
                            if val:
                                rec.battery = int(val[0])
                                self.emit_device_added_or_changed(
                                    rec, {"Percentage": dbus.Byte(rec.battery)}, iface=IFACE_BATTERY
                                )
                                print(f"[o3-bluez] Battery({rec.alias}): {rec.battery}%", flush=True)
                        except Exception:
                            pass
                        try:
                            def _on_batt(v):
                                if v:
                                    rec.battery = int(v[0])
                                    self.emit_device_added_or_changed(
                                        rec, {"Percentage": dbus.Byte(rec.battery)}, iface=IFACE_BATTERY
                                    )
                            await peer.subscribe(batt_chars[0], _on_batt)
                        except Exception:
                            pass

                # 2. HID-over-GATT (HOGP 0x1812) -> /dev/uhid
                hid_svcs = peer.get_services_by_uuid(UUID_HID_SERVICE)
                if hid_svcs:
                    hid_svc = hid_svcs[0]
                    await peer.discover_characteristics(service=hid_svc)
                    # Try reading Report Map; if insufficient auth, pair first and retry
                    rm_chars = peer.get_characteristics_by_uuid(UUID_HID_REPORT_MAP, service=hid_svc)
                    report_map = b""
                    if rm_chars:
                        try:
                            report_map = bytes(await peer.read_value(rm_chars[0]))
                        except Exception:
                            try:
                                await conn.pair()
                                rec.paired = True
                                rec.bonded = True
                                self.save_devices()
                                self.emit_device_added_or_changed(rec, {
                                    "Paired": dbus.Boolean(True),
                                    "Bonded": dbus.Boolean(True),
                                })
                                report_map = bytes(await peer.read_value(rm_chars[0]))
                            except Exception as e:
                                print(f"[o3-bluez] HOGP read Report Map err: {e}", file=sys.stderr, flush=True)

                    if report_map:
                        # Switch to Report Protocol Mode (1) if supported
                        pm_chars = peer.get_characteristics_by_uuid(UUID_HID_PROTOCOL_MODE, service=hid_svc)
                        if pm_chars:
                            try:
                                await peer.write_value(pm_chars[0], b"\x01", with_response=False)
                            except Exception:
                                pass

                        rec.uhid = UhidBridge(rec.alias or rec.name or rec.address, rec.address, report_map)
                        rep_chars = peer.get_characteristics_by_uuid(UUID_HID_REPORT, service=hid_svc)
                        sub_count = 0
                        for ch in rep_chars:
                            rep_id = 0
                            rep_type = 1  # Input
                            try:
                                await peer.discover_descriptors(ch)
                                ref_desc = ch.get_descriptor(UUID_REPORT_REFERENCE)
                                if ref_desc:
                                    rv = bytes(await peer.read_value(ref_desc))
                                    if len(rv) >= 2:
                                        rep_id, rep_type = rv[0], rv[1]
                            except Exception:
                                pass
                            if rep_type != 1:
                                continue  # Only subscribe to Input reports
                            try:
                                def _make_cb(rid: int):
                                    def _cb(v):
                                        if rec.uhid and v:
                                            rec.uhid.send_input(bytes(v), rid)
                                    return _cb
                                await peer.subscribe(ch, _make_cb(rep_id))
                                sub_count += 1
                            except Exception as e:
                                print(f"[o3-bluez] HOGP subscribe report {rep_id} warn: {e}", flush=True)

                        print(
                            f"[o3-bluez] HOGP ACTIVE for '{rec.alias}' ({rec.address}): subscribed {sub_count} input reports",
                            flush=True,
                        )
        except Exception as e:
            print(f"[o3-bluez] _attach_le_profiles warn ({rec.address}): {e}", file=sys.stderr, flush=True)

    async def _attach_classic_profiles(self, rec: DeviceRecord, conn):
        try:
            # Authenticate / encrypt Classic link if needed
            try:
                await conn.authenticate()
                await conn.encrypt()
            except Exception as e:
                print(f"[o3-bluez] Classic auth/encrypt note ({rec.address}): {e}", flush=True)

            # Query SDP for Audio Sink (0x110B) and HID (0x1124)
            has_a2dp = ((rec.cod >> 8) & 0x1F) == 0x04 or (UUID_A2DP_SINK_STR in rec.uuids)
            has_hid = ((rec.cod >> 8) & 0x1F) == 0x05 or (UUID_HID_CLASSIC_STR in rec.uuids)
            hid_desc = b""

            try:
                sdp_client = sdp.Client(conn)
                await sdp_client.connect()
                try:
                    a2dp_recs = await sdp_client.search_attributes(
                        [core.BT_AUDIO_SINK_SERVICE],
                        [sdp.SDP_SERVICE_CLASS_ID_LIST_ATTRIBUTE_ID],
                    )
                    if a2dp_recs:
                        has_a2dp = True
                        rec.uuids.add(UUID_A2DP_SINK_STR)
                except Exception:
                    pass
                try:
                    hid_recs = await sdp_client.search_attributes(
                        [core.UUID.from_16_bits(0x1124)],
                        [sdp.SDP_SERVICE_CLASS_ID_LIST_ATTRIBUTE_ID, 0x0206],
                    )
                    if hid_recs:
                        has_hid = True
                        rec.uuids.add(UUID_HID_CLASSIC_STR)
                        hid_desc = _extract_hid_descriptor_from_sdp(hid_recs)
                except Exception:
                    pass
                await sdp_client.disconnect()
            except Exception as e:
                print(f"[o3-bluez] SDP query warn ({rec.address}): {e}", flush=True)

            # 1. Attach Classic A2DP Audio Source
            if has_a2dp:
                try:
                    sess = A2dpAudioSession(rec.alias or rec.name or rec.address, rec.address)
                    if await sess.start(conn):
                        rec.a2dp_session = sess
                    else:
                        await sess.close()
                except Exception as e:
                    print(f"[o3-bluez] A2DP attach err ({rec.address}): {e}", file=sys.stderr, flush=True)

            # 2. Attach Classic HID Host -> /dev/uhid
            if has_hid and hid_desc:
                try:
                    host = hid.Host(self.bt_device)
                    host.on_device_connection(conn)
                    await host.connect_control_channel()
                    await host.connect_interrupt_channel()
                    rec.uhid = UhidBridge(rec.alias or rec.name or rec.address, rec.address, hid_desc)
                    rec.hid_host = host

                    def _on_intr(pdu: bytes):
                        if not rec.uhid or len(pdu) < 2:
                            return
                        # Classic HID interrupt DATA|INPUT header byte is 0xA1
                        payload = pdu[1:] if pdu[0] == 0xA1 else pdu
                        rec.uhid.send_input(payload, 0)

                    host.on(host.EVENT_INTERRUPT_DATA, _on_intr)
                    print(f"[o3-bluez] Classic HID ACTIVE for '{rec.alias}' ({rec.address})", flush=True)
                except Exception as e:
                    print(f"[o3-bluez] Classic HID attach err ({rec.address}): {e}", file=sys.stderr, flush=True)
        except Exception as e:
            print(f"[o3-bluez] _attach_classic_profiles warn ({rec.address}): {e}", file=sys.stderr, flush=True)

    async def set_powered(self, val: bool):
        if not self.bt_device:
            return
        if val == self.powered:
            return
        if val:
            await self.bt_device.power_on()
            self.bt_address = str(self.bt_device.public_address).split("/")[0].upper()
            self.powered = True
        else:
            await self.stop_discovery()
            for rec in list(self.devices.values()):
                if rec.connected:
                    try:
                        await self.disconnect_device(rec)
                    except Exception:
                        pass
            await self.bt_device.power_off()
            self.powered = False
        self.emit_adapter_props({
            "Powered": dbus.Boolean(self.powered),
            "Discovering": dbus.Boolean(self.discovering),
        })

    async def set_discoverable(self, val: bool):
        self.discoverable = bool(val)
        if self.bt_device and self.powered:
            try:
                await self.bt_device.set_discoverable(self.discoverable)
            except Exception as e:
                print(f"[o3-bluez] set_discoverable warn: {e}", flush=True)
        self.emit_adapter_props({"Discoverable": dbus.Boolean(self.discoverable)})

    async def _stop_scans_unlocked(self):
        if self._scan_timer_task and not self._scan_timer_task.done():
            self._scan_timer_task.cancel()
        self._scan_timer_task = None
        if self._le_scanning:
            try:
                await self.bt_device.stop_scanning()
            except Exception:
                pass
            self._le_scanning = False
        if self._classic_discovering:
            try:
                await self.bt_device.stop_discovery()
            except Exception:
                pass
            self._classic_discovering = False

    async def start_discovery(self):
        if not self.bt_device or not self.powered:
            raise RuntimeError("Adapter not powered")
        async with self._hci_lock:
            if self.discovering:
                return
            self.discovering = True
            self.emit_adapter_props({"Discovering": dbus.Boolean(True)})
            stale = [
                a for a, r in self.devices.items()
                if not r.paired and not r.connected and not r.trusted and (time.time() - r.last_seen > 120)
            ]
            for a in stale:
                self.remove_device_obj(a)
            # MediaTek BT 6.0: use native Extended Scan with hardware duplicate filtering
            # to avoid 0xC COMMAND_DISALLOWED and eliminate idle CPU storms.
            try:
                await self.bt_device.start_scanning(
                    legacy=False,
                    active=True,
                    filter_duplicates=True,
                    own_address_type=hci.OwnAddressType.PUBLIC,
                )
                self._le_scanning = True
            except Exception as e1:
                try:
                    await self.bt_device.start_scanning(
                        legacy=True,
                        active=True,
                        filter_duplicates=True,
                        own_address_type=hci.OwnAddressType.PUBLIC,
                    )
                    self._le_scanning = True
                except Exception as e2:
                    print(f"[o3-bluez] start_scanning warn: ext={e1} leg={e2}", file=sys.stderr, flush=True)
            try:
                await self.bt_device.start_discovery(auto_restart=True)
                self._classic_discovering = True
            except Exception as e:
                print(f"[o3-bluez] start_discovery warn: {e}", file=sys.stderr, flush=True)

            # Auto-stop discovery after 45s if client exits without calling StopDiscovery
            async def _auto_stop():
                try:
                    await asyncio.sleep(45.0)
                    await self.stop_discovery()
                except asyncio.CancelledError:
                    pass

            if self._scan_timer_task and not self._scan_timer_task.done():
                self._scan_timer_task.cancel()
            self._scan_timer_task = asyncio.create_task(_auto_stop())

    async def stop_discovery(self):
        if not self.bt_device:
            return
        async with self._hci_lock:
            was = self.discovering
            self.discovering = False
            await self._stop_scans_unlocked()
            if was:
                self.emit_adapter_props({"Discovering": dbus.Boolean(False)})

    async def connect_device(self, rec: DeviceRecord):
        if not self.bt_device or not self.powered:
            raise RuntimeError("Adapter not powered")
        if rec.connected and rec.connection:
            return

        # CRITICAL for MediaTek BT 6.0: stop active LE scan & Classic inquiry before connecting,
        # otherwise controller returns HCI_LE_EXTENDED_CREATE_CONNECTION_COMMAND 0xC!
        async with self._hci_lock:
            if self.discovering or self._le_scanning or self._classic_discovering:
                self.discovering = False
                await self._stop_scans_unlocked()
                self.emit_adapter_props({"Discovering": dbus.Boolean(False)})
                await asyncio.sleep(0.15)

            primary = core.PhysicalTransport.BR_EDR if rec.prefer_classic() else core.PhysicalTransport.LE
            order = [primary]
            if rec.is_classic and rec.is_le:
                order.append(
                    core.PhysicalTransport.LE
                    if primary == core.PhysicalTransport.BR_EDR
                    else core.PhysicalTransport.BR_EDR
                )

            conn = None
            last_err = None
            for tr in order:
                try:
                    if tr == core.PhysicalTransport.BR_EDR:
                        peer = hci.Address(rec.address + "/P")
                    else:
                        suffix = "/P" if rec.address_type == "public" else ""
                        peer = hci.Address(rec.address + suffix)
                    print(f"[o3-bluez] connecting {rec.alias} ({peer}) via {tr.name}...", flush=True)
                    conn = await self.bt_device.connect(
                        peer,
                        transport=tr,
                        own_address_type=hci.OwnAddressType.PUBLIC,
                        timeout=14.0,
                    )
                    break
                except Exception as e:
                    last_err = e
                    print(f"[o3-bluez] connect {rec.address} via {tr.name} failed: {e}", flush=True)

            if conn is None:
                raise RuntimeError(f"Connection failed: {last_err}")

            rec.connection = conn
            rec.connected = True
            self.emit_device_added_or_changed(rec, {
                "Connected": dbus.Boolean(True),
                "ServicesResolved": dbus.Boolean(True),
            })

        # Attach HID / A2DP / Battery profiles asynchronously after ACL comes up
        if conn.transport == core.PhysicalTransport.LE:
            asyncio.create_task(self._attach_le_profiles(rec, conn))
        else:
            asyncio.create_task(self._attach_classic_profiles(rec, conn))

    async def pair_device(self, rec: DeviceRecord):
        if not rec.connected or not rec.connection:
            await self.connect_device(rec)
        if rec.connection:
            if rec.connection.transport == core.PhysicalTransport.BR_EDR:
                await rec.connection.authenticate()
                await rec.connection.encrypt()
            else:
                await rec.connection.pair()
            rec.paired = True
            rec.bonded = True
            rec.trusted = True
            self.save_devices()
            self.emit_device_added_or_changed(rec, {
                "Paired": dbus.Boolean(True),
                "Bonded": dbus.Boolean(True),
                "Trusted": dbus.Boolean(True),
            })

    async def disconnect_device(self, rec: DeviceRecord):
        await self._teardown_profiles(rec)
        if rec.connection:
            try:
                await rec.connection.disconnect()
            except Exception:
                pass
        rec.connection = None
        rec.connected = False
        self.emit_device_added_or_changed(rec, {
            "Connected": dbus.Boolean(False),
            "ServicesResolved": dbus.Boolean(False),
        })


# =============================================================================
# 5. org.bluez D-Bus Objects
# =============================================================================
class BluezObjectManager(dbus.service.Object):
    def __init__(self, state: BluezState):
        super().__init__(state.bus, "/")
        self.state = state

    @dbus.service.method(IFACE_OBJMGR, in_signature="", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        objs = {
            dbus.ObjectPath("/org/bluez"): {
                IFACE_AGENTMGR: dbus.Dictionary({}, signature="sv"),
            },
            dbus.ObjectPath(ADAPTER_PATH): {
                IFACE_ADAPTER: dbus.Dictionary(self.state.adapter.adapter_props(), signature="sv"),
            },
        }
        for rec in list(self.state.devices.values()):
            ifaces = {IFACE_DEVICE: dbus.Dictionary(rec.to_props(), signature="sv")}
            if rec.battery is not None:
                ifaces[IFACE_BATTERY] = dbus.Dictionary(
                    {"Percentage": dbus.Byte(rec.battery)}, signature="sv"
                )
            objs[dbus.ObjectPath(dev_path(rec.address))] = ifaces
        return objs

    @dbus.service.signal(IFACE_OBJMGR, signature="oa{sa{sv}}")
    def InterfacesAdded(self, object_path, interfaces_and_properties):
        pass

    @dbus.service.signal(IFACE_OBJMGR, signature="oas")
    def InterfacesRemoved(self, object_path, interfaces):
        pass


class BluezAgentManager(dbus.service.Object):
    def __init__(self, state: BluezState):
        super().__init__(state.bus, "/org/bluez")
        self.state = state

    @dbus.service.method(IFACE_AGENTMGR, in_signature="os", out_signature="")
    def RegisterAgent(self, agent, capability):
        self.state.agent_path = str(agent)

    @dbus.service.method(IFACE_AGENTMGR, in_signature="o", out_signature="")
    def UnregisterAgent(self, agent):
        if self.state.agent_path == str(agent):
            self.state.agent_path = None

    @dbus.service.method(IFACE_AGENTMGR, in_signature="o", out_signature="")
    def RequestDefaultAgent(self, agent):
        self.state.agent_path = str(agent)


class BluezAdapter(dbus.service.Object):
    def __init__(self, state: BluezState):
        super().__init__(state.bus, ADAPTER_PATH)
        self.state = state

    def adapter_props(self):
        return {
            "Address": dbus.String(self.state.bt_address),
            "AddressType": dbus.String("public"),
            "Name": dbus.String(self.state.alias),
            "Alias": dbus.String(self.state.alias),
            "Class": dbus.UInt32(0x001C010C),
            "Powered": dbus.Boolean(self.state.powered),
            "Discoverable": dbus.Boolean(self.state.discoverable),
            "DiscoverableTimeout": dbus.UInt32(180),
            "Pairable": dbus.Boolean(self.state.pairable),
            "PairableTimeout": dbus.UInt32(0),
            "Discovering": dbus.Boolean(self.state.discovering),
            "UUIDs": dbus.Array([
                dbus.String("00001800-0000-1000-8000-00805f9b34fb"),
                dbus.String("00001801-0000-1000-8000-00805f9b34fb"),
                dbus.String("0000110a-0000-1000-8000-00805f9b34fb"),  # A2DP AudioSource
                dbus.String("00001124-0000-1000-8000-00805f9b34fb"),  # HID
            ], signature="s"),
            "Modalias": dbus.String("usb:v1D6Bp0246d0558"),
            "Roles": dbus.Array([dbus.String("central"), dbus.String("peripheral")], signature="s"),
        }

    @dbus.service.method(IFACE_PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        if iface != IFACE_ADAPTER:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"no iface {iface}")
        props = self.adapter_props()
        if prop not in props:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"no prop {prop}")
        return props[prop]

    @dbus.service.method(IFACE_PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface != IFACE_ADAPTER:
            return {}
        return self.adapter_props()

    @dbus.service.method(IFACE_PROPS, in_signature="ssv", out_signature="")
    def Set(self, iface, prop, val):
        if iface != IFACE_ADAPTER:
            return
        if prop == "Powered":
            self.state.submit(self.state.set_powered(bool(val)))
        elif prop == "Alias":
            self.state.alias = str(val)
            self.PropertiesChanged(IFACE_ADAPTER, {"Alias": dbus.String(self.state.alias)}, [])
        elif prop == "Discoverable":
            self.state.submit(self.state.set_discoverable(bool(val)))
        elif prop == "Pairable":
            self.state.pairable = bool(val)
            self.PropertiesChanged(IFACE_ADAPTER, {"Pairable": dbus.Boolean(self.state.pairable)}, [])

    @dbus.service.signal(IFACE_PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed_properties, invalidated_properties):
        pass

    @dbus.service.method(IFACE_ADAPTER, in_signature="", out_signature="")
    def StartDiscovery(self):
        self.state.submit(self.state.start_discovery())

    @dbus.service.method(IFACE_ADAPTER, in_signature="", out_signature="")
    def StopDiscovery(self):
        self.state.submit(self.state.stop_discovery())

    @dbus.service.method(IFACE_ADAPTER, in_signature="a{sv}", out_signature="")
    def SetDiscoveryFilter(self, properties):
        pass

    @dbus.service.method(IFACE_ADAPTER, in_signature="", out_signature="as")
    def GetDiscoveryFilters(self):
        return ["UUIDs", "RSSI", "Pathloss", "Transport", "DuplicateData", "Discoverable", "Pattern"]

    @dbus.service.method(IFACE_ADAPTER, in_signature="o", out_signature="")
    def RemoveDevice(self, device):
        p = str(device)
        prefix = f"{ADAPTER_PATH}/dev_"
        if p.startswith(prefix):
            addr = p[len(prefix):].replace("_", ":")
            self.state.remove_device_obj(addr)


class BluezDevice(dbus.service.Object):
    def __init__(self, state: BluezState, path: str, rec: DeviceRecord):
        super().__init__(state.bus, path)
        self.state = state
        self.rec = rec

    @dbus.service.method(IFACE_PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        if iface == IFACE_BATTERY and prop == "Percentage" and self.rec.battery is not None:
            return dbus.Byte(self.rec.battery)
        if iface != IFACE_DEVICE:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"no iface {iface}")
        props = self.rec.to_props()
        if prop not in props:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"no prop {prop}")
        return props[prop]

    @dbus.service.method(IFACE_PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == IFACE_BATTERY:
            return {"Percentage": dbus.Byte(self.rec.battery)} if self.rec.battery is not None else {}
        if iface != IFACE_DEVICE:
            return {}
        return self.rec.to_props()

    @dbus.service.method(IFACE_PROPS, in_signature="ssv", out_signature="")
    def Set(self, iface, prop, val):
        if iface != IFACE_DEVICE:
            return
        if prop == "Trusted":
            self.rec.trusted = bool(val)
            self.state.save_devices()
            self.PropertiesChanged(IFACE_DEVICE, {"Trusted": dbus.Boolean(self.rec.trusted)}, [])
        elif prop == "Blocked":
            self.rec.blocked = bool(val)
            self.PropertiesChanged(IFACE_DEVICE, {"Blocked": dbus.Boolean(self.rec.blocked)}, [])
        elif prop == "Alias":
            self.rec.alias = str(val)
            self.state.save_devices()
            self.PropertiesChanged(IFACE_DEVICE, {"Alias": dbus.String(self.rec.alias)}, [])

    @dbus.service.signal(IFACE_PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed_properties, invalidated_properties):
        pass

    @dbus.service.method(IFACE_DEVICE, in_signature="", out_signature="")
    def Connect(self):
        self.state.submit(self.state.connect_device(self.rec), timeout=25.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="s", out_signature="")
    def ConnectProfile(self, uuid):
        self.state.submit(self.state.connect_device(self.rec), timeout=25.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="", out_signature="")
    def Disconnect(self):
        self.state.submit(self.state.disconnect_device(self.rec), timeout=10.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="s", out_signature="")
    def DisconnectProfile(self, uuid):
        self.state.submit(self.state.disconnect_device(self.rec), timeout=10.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="", out_signature="")
    def Pair(self):
        self.state.submit(self.state.pair_device(self.rec), timeout=35.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="", out_signature="")
    def CancelPairing(self):
        pass


def bt_worker(state: BluezState, ready_ev: threading.Event):
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    state.loop = loop
    try:
        loop.run_until_complete(state.bt_init())
    except Exception as e:
        print(f"[o3-bluez] FATAL bt_init: {e}", file=sys.stderr, flush=True)
        ready_ev.set()
        return
    ready_ev.set()
    loop.run_forever()


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    state = BluezState()
    state.bus = dbus.SystemBus()
    name = dbus.service.BusName(BLUEZ_SERVICE, state.bus)
    state._bus_name = name
    state.objmgr = BluezObjectManager(state)
    state.agentmgr = BluezAgentManager(state)
    state.adapter = BluezAdapter(state)

    for rec in list(state.devices.values()):
        rec.dbus_obj = BluezDevice(state, dev_path(rec.address), rec)

    ready_ev = threading.Event()
    t = threading.Thread(target=bt_worker, args=(state, ready_ev), daemon=True)
    t.start()
    ready_ev.wait(timeout=12.0)

    mainloop = GLib.MainLoop()

    def _quit(*_):
        try:
            if state.bt_device and state.powered:
                state.submit(state.set_powered(False), timeout=4.0)
        except Exception:
            pass
        mainloop.quit()

    signal.signal(signal.SIGTERM, _quit)
    signal.signal(signal.SIGINT, _quit)
    print("[o3-bluez] org.bluez v2 D-Bus service ready (HID/UHID + A2DP/PipeWire + JsonKeyStore)", flush=True)
    mainloop.run()


if __name__ == "__main__":
    sys.exit(main())
