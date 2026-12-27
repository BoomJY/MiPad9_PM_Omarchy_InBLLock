#!/opt/o3-bt-venv/bin/python
"""
o3-bluez-shim.py — Userspace org.bluez D-Bus daemon backed by Google Bumble over TCP H4.

Connects to `o3_aidl_bt_bridge` (127.0.0.1:4716) which bridges Android 17
`android.hardware.bluetooth.IBluetoothHci/default` directly to raw HCI H4, allowing
Omarchy's Quickshell.Bluetooth panel, `bluetoothctl`, and `omarchy bluetooth` CLI
to see the real MediaTek Bluetooth 6.0 adapter, toggle power, scan BLE + Classic
devices, and pair/connect — without requiring CONFIG_BT_HCIVHCI in the locked-BL kernel.
"""

import asyncio
import json
import os
import signal
import sys
import threading
import time
from pathlib import Path

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

from bumble import core, hci
from bumble.device import Device, DeviceConfiguration
from bumble.transport import open_transport

H4_TARGET = os.environ.get("O3_BT_H4", "tcp-client:127.0.0.1:4716")
ADAPTER_PATH = "/org/bluez/hci0"
STATE_FILE = Path("/var/lib/o3-bluez/devices.json")
DEFAULT_ALIAS = os.environ.get("O3_BT_NAME", "Xiaomi Pad 9 Pro Max")

BLUEZ_SERVICE = "org.bluez"
IFACE_OBJMGR = "org.freedesktop.DBus.ObjectManager"
IFACE_PROPS = "org.freedesktop.DBus.Properties"
IFACE_ADAPTER = "org.bluez.Adapter1"
IFACE_DEVICE = "org.bluez.Device1"
IFACE_AGENTMGR = "org.bluez.AgentManager1"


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
        self.uuids = set()
        self.is_le = False
        self.is_classic = False
        self.last_seen = time.time()
        self.dbus_obj = None
        self.connection = None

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


class BluezState:
    def __init__(self):
        self.bus = None
        self.objmgr = None
        self.adapter = None
        self.loop = None  # asyncio loop in worker thread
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
            STATE_FILE.parent.mkdir(parents=True, exist_ok=True)
            saved = {a: r.to_saved() for a, r in self.devices.items() if r.paired or r.trusted}
            STATE_FILE.write_text(json.dumps(saved, indent=2))
        except Exception as e:
            print(f"[o3-bluez] save_devices warn: {e}", file=sys.stderr, flush=True)

    def submit(self, coro, timeout=20.0):
        if not self.loop:
            raise RuntimeError("BT worker loop not ready")
        fut = asyncio.run_coroutine_threadsafe(coro, self.loop)
        return fut.result(timeout=timeout)

    def emit_device_added_or_changed(self, rec: DeviceRecord, changed: dict):
        def _do():
            path = dev_path(rec.address)
            if rec.dbus_obj is None:
                rec.dbus_obj = BluezDevice(self, path, rec)
                if self.objmgr:
                    self.objmgr.InterfacesAdded(
                        dbus.ObjectPath(path),
                        dbus.Dictionary({IFACE_DEVICE: dbus.Dictionary(rec.to_props(), signature="sv")}, signature="sa{sv}"),
                    )
            elif changed:
                rec.dbus_obj.PropertiesChanged(
                    IFACE_DEVICE,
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
        rec = self.devices.pop(addr.upper(), None)
        if not rec:
            return
        self.save_devices()

        def _do():
            if rec.dbus_obj is not None:
                path = dev_path(rec.address)
                if self.objmgr:
                    self.objmgr.InterfacesRemoved(
                        dbus.ObjectPath(path),
                        dbus.Array([IFACE_DEVICE], signature="s"),
                    )
                rec.dbus_obj.remove_from_connection()
                rec.dbus_obj = None
            return False

        GLib.idle_add(_do)

    # ---- Bumble async lifecycle ----
    async def bt_init(self):
        print(f"[o3-bluez] connecting H4 transport: {H4_TARGET}", flush=True)
        self.transport = await open_transport(H4_TARGET)
        cfg = DeviceConfiguration(
            name=self.alias,
            class_of_device=0x001C010C,  # Computer / Handheld/Laptop
            classic_enabled=True,
            le_enabled=True,
            classic_sc_enabled=True,
        )
        self.bt_device = Device.from_config_with_hci(cfg, self.transport.source, self.transport.sink)
        self.bt_device.on("advertisement", self.on_le_adv)
        self.bt_device.on("inquiry_result", self.on_inquiry_result)
        self.bt_device.on("connection", self.on_connection)

        await self.bt_device.power_on()
        self.bt_address = str(self.bt_device.public_address).split("/")[0].upper()
        self.powered = True
        print(f"[o3-bluez] controller ONLINE BD_ADDR={self.bt_address} name='{self.alias}'", flush=True)
        self.emit_adapter_props({
            "Address": dbus.String(self.bt_address),
            "Powered": dbus.Boolean(True),
        })

    def on_le_adv(self, adv):
        addr = str(adv.address).split("/")[0].upper()
        addr_type = "random" if adv.address.address_type != hci.Address.PUBLIC_DEVICE_ADDRESS else "public"
        changed = {}
        rec = self.devices.get(addr)
        is_new = rec is None
        if is_new:
            rec = DeviceRecord(addr, addr_type)
            self.devices[addr] = rec
        rec.is_le = True
        rec.last_seen = time.time()
        if adv.rssi is not None and rec.rssi != adv.rssi:
            rec.rssi = adv.rssi
            changed["RSSI"] = dbus.Int16(max(-128, min(127, int(adv.rssi))))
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
        if is_new or changed:
            self.emit_device_added_or_changed(rec, changed)

    def on_inquiry_result(self, address, class_of_device, data, rssi):
        addr = str(address).split("/")[0].upper()
        changed = {}
        rec = self.devices.get(addr)
        is_new = rec is None
        if is_new:
            rec = DeviceRecord(addr, "public")
            self.devices[addr] = rec
        rec.is_classic = True
        rec.last_seen = time.time()
        if class_of_device and rec.cod != int(class_of_device):
            rec.cod = int(class_of_device)
            changed["Class"] = dbus.UInt32(rec.cod)
            ic = icon_from_cod(rec.cod)
            if ic and ic != rec.icon:
                rec.icon = ic
                changed["Icon"] = dbus.String(ic)
        if rssi is not None and rec.rssi != rssi:
            rec.rssi = rssi
            changed["RSSI"] = dbus.Int16(max(-128, min(127, int(rssi))))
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
            rec.connection = None
            rec.connected = False
            self.emit_device_added_or_changed(rec, {
                "Connected": dbus.Boolean(False),
                "ServicesResolved": dbus.Boolean(False),
            })

        connection.on("disconnection", _on_disc)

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
            await self.bt_device.power_off()
            self.powered = False
        self.emit_adapter_props({
            "Powered": dbus.Boolean(self.powered),
            "Discovering": dbus.Boolean(self.discovering),
        })

    async def start_discovery(self):
        if not self.bt_device or not self.powered:
            raise RuntimeError("Adapter not powered")
        if self.discovering:
            return
        self.discovering = True
        self.emit_adapter_props({"Discovering": dbus.Boolean(True)})
        # Prune stale unpaired/unconnected entries before fresh scan
        stale = [a for a, r in self.devices.items() if not r.paired and not r.connected and not r.trusted and (time.time() - r.last_seen > 120)]
        for a in stale:
            self.remove_device_obj(a)
        try:
            await self.bt_device.start_scanning(
                legacy=True,
                active=True,
                filter_duplicates=False,
                own_address_type=hci.OwnAddressType.PUBLIC,
            )
        except Exception as e:
            print(f"[o3-bluez] start_scanning warn: {e}", file=sys.stderr, flush=True)
        try:
            await self.bt_device.start_discovery(auto_restart=True)
        except Exception as e:
            print(f"[o3-bluez] start_discovery warn: {e}", file=sys.stderr, flush=True)

    async def stop_discovery(self):
        if not self.bt_device or not self.discovering:
            return
        self.discovering = False
        try:
            await self.bt_device.stop_scanning()
        except Exception:
            pass
        try:
            await self.bt_device.stop_discovery()
        except Exception:
            pass
        self.emit_adapter_props({"Discovering": dbus.Boolean(False)})

    async def connect_device(self, rec: DeviceRecord):
        if not self.bt_device or not self.powered:
            raise RuntimeError("Adapter not powered")
        if rec.connected:
            return
        transport = core.PhysicalTransport.BR_EDR if (rec.is_classic and not rec.is_le) else core.PhysicalTransport.LE
        addr_suffix = "/P" if rec.address_type == "public" else ""
        peer = hci.Address(rec.address + addr_suffix)
        conn = await self.bt_device.connect(
            peer,
            transport=transport,
            own_address_type=hci.OwnAddressType.PUBLIC,
            timeout=15.0,
        )
        rec.connection = conn
        rec.connected = True
        self.emit_device_added_or_changed(rec, {
            "Connected": dbus.Boolean(True),
            "ServicesResolved": dbus.Boolean(True),
        })

    async def pair_device(self, rec: DeviceRecord):
        if not rec.connected:
            await self.connect_device(rec)
        if rec.connection:
            await rec.connection.pair()
            rec.paired = True
            rec.bonded = True
            self.save_devices()
            self.emit_device_added_or_changed(rec, {
                "Paired": dbus.Boolean(True),
                "Bonded": dbus.Boolean(True),
            })

    async def disconnect_device(self, rec: DeviceRecord):
        if rec.connection:
            await rec.connection.disconnect()
        rec.connection = None
        rec.connected = False
        self.emit_device_added_or_changed(rec, {
            "Connected": dbus.Boolean(False),
            "ServicesResolved": dbus.Boolean(False),
        })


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
            objs[dbus.ObjectPath(dev_path(rec.address))] = {
                IFACE_DEVICE: dbus.Dictionary(rec.to_props(), signature="sv"),
            }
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
            self.state.discoverable = bool(val)
            self.PropertiesChanged(IFACE_ADAPTER, {"Discoverable": dbus.Boolean(self.state.discoverable)}, [])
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
        if iface != IFACE_DEVICE:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"no iface {iface}")
        props = self.rec.to_props()
        if prop not in props:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"no prop {prop}")
        return props[prop]

    @dbus.service.method(IFACE_PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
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
        self.state.submit(self.state.connect_device(self.rec), timeout=20.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="", out_signature="")
    def Disconnect(self):
        self.state.submit(self.state.disconnect_device(self.rec), timeout=10.0)

    @dbus.service.method(IFACE_DEVICE, in_signature="", out_signature="")
    def Pair(self):
        self.state.submit(self.state.pair_device(self.rec), timeout=30.0)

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
                state.submit(state.set_powered(False), timeout=3.0)
        except Exception:
            pass
        mainloop.quit()

    signal.signal(signal.SIGTERM, _quit)
    signal.signal(signal.SIGINT, _quit)
    print("[o3-bluez] org.bluez D-Bus service ready on system bus", flush=True)
    mainloop.run()


if __name__ == "__main__":
    main()
