"""e-Ink Display plugin for HueMix-Link."""
from __future__ import annotations

import binascii
import logging
import os
import struct
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from flask import Blueprint, jsonify, render_template, request

try:
    from services.battery import calculate_battery_percent
except ImportError:
    def calculate_battery_percent(voltage_mv, **_kwargs):
        return None

DISPLAYS_FILE = 'eink_displays.json'

PKT_EINK_DISPLAY = 0x5A
EINK_DISPLAY_DEVICE_TYPE = 0

# Subtypes
EINK_SUBTYPE_MESSAGE   = 0x01
EINK_SUBTYPE_CLEAR     = 0x02
EINK_SUBTYPE_REQUEST   = 0x03
EINK_SUBTYPE_DASHBOARD = 0x04
EINK_SUBTYPE_NO_CHANGE = 0x05

# Request flags (Device -> Server)
EINK_REQ_FLAG_FORCE  = 0x01
EINK_REQ_FLAG_BUTTON = 0x02

# Dashboard flags (Server -> Device)
EINK_DASH_BRIDGE_OK    = 0x01
EINK_DASH_FORCE_RENDER = 0x02
EINK_DASH_DOOR_ALERT   = 0x04
EINK_DASH_CORE_UPD     = 0x08
EINK_DASH_PLUGIN_UPD   = 0x10
EINK_DASH_DEV_OTA      = 0x20
EINK_DASH_HAS_SUNSET   = 0x40

# Battery device types
EINK_BAT_TYPE_BUTTON = 0
EINK_BAT_TYPE_REMOTE = 1
EINK_BAT_TYPE_MOTION = 2
EINK_BAT_TYPE_DOOR   = 3
EINK_BAT_TYPE_D12    = 4
EINK_BAT_TYPE_OTHER  = 5

MAX_BAT_ITEMS = 6
MAX_TITLE_LEN = 32
MAX_BODY_LEN  = 140

DEFAULT_REFRESH_MIN      = 60
ALLOWED_REFRESH_MINS     = (15, 30, 60, 120, 180, 360, 720, 1440)
DEFAULT_LOW_BAT_PCT      = 30
DEFAULT_DOOR_ALERT_MIN   = 15

UPDATE_CACHE_TTL_SEC  = 1800  # 30 minutes
GATEWAY_CACHE_TTL_SEC = 30    # 30 seconds

_PROCESS_START_MONO = time.monotonic()


def _fnv1a_32(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h or 1


def _pack_cstr(text: str, size: int) -> bytes:
    raw = (text or '').encode('ascii', errors='replace')[: max(0, size - 1)]
    return raw + b'\x00' * (size - len(raw))


def _parse_iso_dt(value: Any) -> datetime | None:
    if not value or not isinstance(value, str):
        return None
    s = value.strip()
    if not s:
        return None
    try:
        if s.endswith('Z'):
            s = s[:-1] + '+00:00'
        dt = datetime.fromisoformat(s)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=datetime.now().astimezone().tzinfo)
        return dt
    except Exception:
        return None


def _parse_version_tuple(ver: str) -> tuple[int, int, int]:
    cleaned = str(ver or '').strip().lstrip('vV')
    parts = cleaned.split('.')
    out = []
    for p in parts[:3]:
        digits = ''.join(ch for ch in p if ch.isdigit())
        out.append(int(digits) if digits else 0)
    while len(out) < 3:
        out.append(0)
    return (out[0], out[1], out[2])


def _get_server_uptime_sec() -> int:
    try:
        with open('/proc/uptime', 'r', encoding='utf-8') as f:
            first = f.read().strip().split()[0]
            return max(0, int(float(first)))
    except Exception:
        return max(0, int(time.monotonic() - _PROCESS_START_MONO))


@dataclass
class EinkDisplayPlugin:
    """Manages ESP32 7.5" 3-color e-Ink display devices."""

    options: dict[str, Any] = field(default_factory=dict)
    context: Any = None
    manifest: Any = None

    def __post_init__(self) -> None:
        self.blueprint = Blueprint(
            'eink_display',
            __name__,
            url_prefix='/plugins/eink',
            template_folder='templates',
            static_folder='static',
        )
        self.blueprint.add_url_rule('/', 'index', self.index)
        self.blueprint.add_url_rule('/status', 'status', self.status)
        self.blueprint.add_url_rule('/api/displays', 'api_displays', self.api_displays)
        self.blueprint.add_url_rule('/api/preview', 'api_preview', self.api_preview)
        self.blueprint.add_url_rule('/api/displays/<mac>/preview', 'api_display_preview', self.api_display_preview)
        self.blueprint.add_url_rule('/api/displays/<mac>/settings', 'api_update_settings', self.api_update_settings, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>/refresh', 'api_force_refresh', self.api_force_refresh, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>/rename', 'api_rename_display', self.api_rename_display, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>/send', 'api_send_message', self.api_send_message, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>/clear', 'api_clear_display', self.api_clear_display, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>', 'api_remove_display', self.api_remove_display, methods=['DELETE'])

        self._plugin_uuid: str | None = None
        self._cache_lock = threading.Lock()
        self._update_cache: dict[str, Any] | None = None
        self._update_cache_ts: float = 0.0
        self._gw_cache: tuple[int, int] | None = None
        self._gw_cache_ts: float = 0.0

    # ── Lifecycle Hooks ──────────────────────────────────────────

    def register(self, app, context=None):
        self.context = context or self.context
        self._init_from_context()
        app.register_blueprint(self.blueprint)

    def start(self, context=None):
        self.context = context or self.context
        self._init_from_context()
        if self.context and hasattr(self.context, 'subscribe'):
            try:
                self.context.subscribe('device_renamed', self.on_device_renamed)
            except Exception as e:
                self._log(f'Failed to subscribe to device_renamed: {e}')
        # Warm update cache in background so first device poll is instant
        threading.Thread(target=self._refresh_update_cache_safe, daemon=True).start()
        self._log('e-Ink Display plugin started.')

    def stop(self, context=None):
        self._log('e-Ink Display plugin stopped.')

    def _init_from_context(self) -> None:
        if self.manifest is not None:
            if isinstance(self.manifest, dict):
                self._plugin_uuid = self.manifest.get('plugin_id') or self.manifest.get('id')
            else:
                self._plugin_uuid = getattr(self.manifest, 'plugin_id', None) or getattr(self.manifest, 'id', None)
        if isinstance(self._plugin_uuid, str):
            self._plugin_uuid = self._plugin_uuid.strip()

    # ── Service Helpers ──────────────────────────────────────────

    def _get_service(self, name: str):
        if self.context and hasattr(self.context, 'require'):
            try:
                return self.context.require(name)
            except Exception:
                pass
        return None

    def _log(self, message: str) -> None:
        logger = getattr(self.context, 'logger', None) if self.context is not None else None
        if logger is None:
            logger = logging.getLogger('plugins.eink_display')
        try:
            logger.info(message)
        except Exception:
            pass

    def _read_data_list(self, filename: str) -> list[dict[str, Any]]:
        dm = self._get_service('data_manager')
        if dm is None:
            return []
        try:
            data = dm.read_json(filename, default=[])
            if isinstance(data, list):
                return [x for x in data if isinstance(x, dict)]
            if isinstance(data, dict):
                for key in ('devices', 'displays', 'items'):
                    if isinstance(data.get(key), list):
                        return [x for x in data[key] if isinstance(x, dict)]
            return []
        except Exception:
            return []

    # ── Display Persistence ──────────────────────────────────────

    def _load_displays(self) -> list[dict[str, Any]]:
        dm = self._get_service('data_manager')
        if dm is None:
            return []
        try:
            data = dm.read_json(DISPLAYS_FILE)
            displays = data.get('displays', []) if isinstance(data, dict) else (data if isinstance(data, list) else [])
            for d in displays:
                d.setdefault('refresh_interval_min', DEFAULT_REFRESH_MIN)
                d.setdefault('low_bat_threshold', DEFAULT_LOW_BAT_PCT)
                d.setdefault('door_open_alert_min', DEFAULT_DOOR_ALERT_MIN)
                d.setdefault('pending_force_refresh', False)
            return displays
        except Exception:
            return []

    def _save_displays(self, displays: list[dict[str, Any]]) -> None:
        dm = self._get_service('data_manager')
        if dm is None:
            return
        try:
            dm.write_json(DISPLAYS_FILE, {'displays': displays})
        except Exception as e:
            self._log(f'Failed to save displays config: {e}')

    def _upsert_display(self, mac: str, **kwargs) -> dict[str, Any]:
        norm_mac = mac.upper()
        displays = self._load_displays()
        now_iso = datetime.now(timezone.utc).isoformat()
        for d in displays:
            if d.get('mac', '').upper() == norm_mac:
                d.update(kwargs)
                d['last_seen'] = now_iso
                self._save_displays(displays)
                return d
        entry: dict[str, Any] = {
            'mac': norm_mac,
            'name': f'e-Ink {norm_mac[-8:]}',
            'version': '0.0.0',
            'platform': 'esp32',
            'rssi': -100,
            'battery_mv': 0,
            'battery_percent': None,
            'refresh_interval_min': DEFAULT_REFRESH_MIN,
            'low_bat_threshold': DEFAULT_LOW_BAT_PCT,
            'door_open_alert_min': DEFAULT_DOOR_ALERT_MIN,
            'pending_force_refresh': False,
            'last_hash': 0,
            'last_seen': now_iso,
        }
        entry.update(kwargs)
        displays.append(entry)
        self._save_displays(displays)
        return entry

    # ── Core Integration (OTA & Pairing) ─────────────────────────

    def get_ota_devices(self) -> list[dict[str, Any]]:
        """Expose paired e-Ink displays to the HueMix-Link OTA & Serial Flash UI."""
        result: list[dict[str, Any]] = []
        for d in self._load_displays():
            result.append({
                'mac_address': d['mac'],
                'name': d.get('name', f'e-Ink {d["mac"][-8:]}'),
                'version': d.get('version', '0.0.0'),
                'platform': d.get('platform', 'esp32'),
                'device_type': EINK_DISPLAY_DEVICE_TYPE,
                'last_gateway_mac': d.get('last_seen_gateway'),
            })
        return result

    def _find_sensor_by_id(self, device_id: str) -> dict[str, Any] | None:
        target = device_id.upper()
        for d in self._load_displays():
            if d.get('mac', '').upper() == target:
                return {'id': d['mac'], 'name': d.get('name', '')}
        return None

    # ── HueMix-Link Live Data Aggregation ────────────────────────

    def _get_core_version(self) -> str:
        candidates = [
            Path.cwd().parent / 'VERSION',
            Path.cwd() / 'VERSION',
            Path(__file__).parents[3] / 'VERSION',
            Path(__file__).resolve().parents[3] / 'VERSION',
            Path(__file__).resolve().parents[2] / 'VERSION',
        ]
        for p in candidates:
            try:
                if p.is_file():
                    ver = p.read_text(encoding='utf-8').strip()
                    if ver:
                        return ver
            except Exception:
                pass
        return '0.0.0'

    def _get_sunset_and_bridge(self) -> tuple[bool, bool, str]:
        """Returns (bridge_ok, has_sunset, sunset_hhmm)."""
        bridge_ok = False
        has_sunset = False
        sunset_str = ''
        try:
            from services.hue_service import hue_service
            bridge_ok = bool(hue_service.is_initialized())
            hue_ctrl = hue_service.get_controller() if bridge_ok else None
        except Exception:
            hue_ctrl = None

        try:
            from services.hue_state_manager import hue_state_manager
            sun_info = hue_state_manager.get_sunset_info(
                hue_controller=hue_ctrl,
                max_age_seconds=3600,
            )
            if isinstance(sun_info, dict) and sun_info.get('available'):
                st = sun_info.get('sunset_time')
                if isinstance(st, str) and len(st) >= 5:
                    sunset_str = st[:5]
                    has_sunset = True
                elif sun_info.get('sunset_minutes') is not None:
                    mins = int(sun_info['sunset_minutes']) % 1440
                    sunset_str = f'{mins // 60:02d}:{mins % 60:02d}'
                    has_sunset = True
        except Exception:
            pass

        return bridge_ok, has_sunset, sunset_str

    def _get_gateways_status(self) -> tuple[int, int]:
        """Returns (online_count, total_count) with short cache."""
        now = time.monotonic()
        with self._cache_lock:
            if self._gw_cache is not None and (now - self._gw_cache_ts) < GATEWAY_CACHE_TTL_SEC:
                return self._gw_cache

        online = 0
        total = 0
        try:
            from servers.blueprints.gateways import get_gateways_with_status
            gws = get_gateways_with_status() or []
            total = len(gws)
            online = sum(1 for g in gws if g.get('status') == 'online')
        except Exception:
            gws = self._read_data_list('gateways.json')
            total = len(gws)
            online = total  # Fallback if gateway ping helper unavailable

        with self._cache_lock:
            self._gw_cache = (online, total)
            self._gw_cache_ts = now
        return online, total

    def _collect_batteries_and_doors(
        self, low_threshold: int, door_alert_min: int
    ) -> dict[str, Any]:
        buttons = self._read_data_list('buttons.json')
        motions = self._read_data_list('motion_sensors.json')
        doors = self._read_data_list('door_sensors.json')
        d12s = self._read_data_list('d12_devices.json')
        lights = self._read_data_list('lightstrips.json')
        gateways = self._read_data_list('gateways.json')
        displays = self._load_displays()

        bat_devices: list[dict[str, Any]] = []

        def _extract_bat(dev: dict[str, Any], dev_type: int, fallback_prefix: str) -> None:
            pct = dev.get('battery_percent')
            mv = dev.get('battery_mv')
            if pct is None and mv:
                try:
                    pct = calculate_battery_percent(int(mv))
                except Exception:
                    pct = None
            if pct is None:
                return
            try:
                pct_int = max(0, min(100, int(round(float(pct)))))
            except Exception:
                return
            name = str(dev.get('name') or dev.get('id') or dev.get('mac_address') or fallback_prefix).strip()
            bat_devices.append({
                'name': name[:21],
                'percent': pct_int,
                'dev_type': dev_type,
            })

        for b in buttons:
            is_remote = (
                str(b.get('type', '')).lower() == 'remote'
                or int(b.get('button_count', 1) or 1) > 1
            )
            _extract_bat(b, EINK_BAT_TYPE_REMOTE if is_remote else EINK_BAT_TYPE_BUTTON, 'Button')
        for m in motions:
            _extract_bat(m, EINK_BAT_TYPE_MOTION, 'Motion')
        for d in doors:
            _extract_bat(d, EINK_BAT_TYPE_DOOR, 'Door')
        for dice in d12s:
            _extract_bat(dice, EINK_BAT_TYPE_D12, 'D12')

        bat_devices.sort(key=lambda x: (x['percent'], x['name'].lower()))

        low_devs = [b for b in bat_devices if b['percent'] < low_threshold]
        healthy_devs = [b for b in bat_devices if b['percent'] >= low_threshold]
        shown_devs = low_devs[:MAX_BAT_ITEMS] if low_devs else healthy_devs[:5]

        next_healthy = ''
        if healthy_devs:
            nh = healthy_devs[0]
            next_healthy = f"{nh['name'][:14]} {nh['percent']}%"

        # Door left open > door_alert_min
        now_dt = datetime.now().astimezone()
        open_alerts: list[tuple[int, str]] = []
        for d in doors:
            if str(d.get('state', '')).lower() != 'open':
                continue
            opened_dt = _parse_iso_dt(d.get('last_opened')) or _parse_iso_dt(d.get('last_action_at'))
            if opened_dt is None:
                continue
            mins_open = max(0, int((now_dt - opened_dt).total_seconds() // 60))
            if mins_open >= door_alert_min:
                open_alerts.append((mins_open, str(d.get('name') or 'Door').strip()))

        longest_open_min = 0
        longest_open_name = ''
        if open_alerts:
            open_alerts.sort(key=lambda x: x[0], reverse=True)
            longest_open_min, top_name = open_alerts[0]
            if len(open_alerts) > 1:
                suffix = f' (+{len(open_alerts) - 1})'
                longest_open_name = top_name[: max(1, 23 - len(suffix))].rstrip() + suffix
            else:
                longest_open_name = top_name[:23]

        total_devices = (
            len(buttons)
            + len(motions)
            + len(doors)
            + len(d12s)
            + len(lights)
            + len(gateways)
            + len(displays)
        )

        return {
            'total_devices': min(255, total_devices),
            'low_bat_total_count': min(255, len(low_devs)),
            'healthy_bat_count': min(255, len(healthy_devs)),
            'bat_items': shown_devs,
            'next_healthy_str': next_healthy,
            'has_door_alert': bool(longest_open_name),
            'door_alert_name': longest_open_name,
            'door_open_minutes': min(65535, longest_open_min),
        }

    def _compute_update_status(self) -> dict[str, Any]:
        core_local = self._get_core_version()
        has_core_update = False
        core_ver_str = f'v{core_local}' if core_local != '0.0.0' else '--'

        has_plugin_update = False
        plugin_update_count = 0
        plugin_upd_str = 'All current'

        has_device_ota = False
        device_ota_count = 0
        device_ota_str = 'All current'

        available_firmwares: dict[str, Any] = {}
        release_info: dict[str, Any] | None = None

        # 1. Core + Device firmware availability via HueMix-Link OTA blueprint
        try:
            from servers.blueprints.ota import collect_available_firmwares
            available_firmwares, release_info = collect_available_firmwares()
            if isinstance(release_info, dict):
                tag = str(
                    release_info.get('tag')
                    or release_info.get('tag_name')
                    or ''
                ).strip()
                if tag and tag.lower() != 'github':
                    latest_tuple = _parse_version_tuple(tag)
                    local_tuple = _parse_version_tuple(core_local)
                    if latest_tuple > local_tuple and latest_tuple != (0, 0, 0):
                        has_core_update = True
                        core_ver_str = f'{core_local}->{tag.lstrip("vV")}'
        except Exception:
            pass

        # 2. Plugin updates via plugin_install_service
        try:
            from services.plugin_install_service import plugin_install_service
            results = plugin_install_service.check_all_plugins_for_updates() or []
            upd_plugins = [r for r in results if isinstance(r, dict) and r.get('update_available')]
            plugin_update_count = len(upd_plugins)
            if plugin_update_count == 1:
                has_plugin_update = True
                plugin_upd_str = '1 plugin'
            elif plugin_update_count > 1:
                has_plugin_update = True
                plugin_upd_str = f'{plugin_update_count} plugins'
        except Exception:
            pass

        # 3. Device OTA updates (match servers.blueprints.ota.get_devices_with_versions exactly)
        try:
            checked = 0
            pending = 0

            try:
                from servers.blueprints.ota import _is_serial_gateway as _core_is_serial_gw
            except Exception:
                _core_is_serial_gw = None

            def _is_serial_gw(gw: dict[str, Any]) -> bool:
                if _core_is_serial_gw is not None:
                    try:
                        return bool(_core_is_serial_gw(gw))
                    except Exception:
                        pass
                return bool(
                    gw.get('is_serial')
                    or gw.get('is_serial_host')
                    or str(gw.get('connection_type') or '').lower() == 'serial'
                    or str(gw.get('transport') or '').lower() == 'serial'
                )

            def _find_fw(base_key: str, plat: str = 'esp32') -> dict[str, Any] | None:
                p = (plat or 'esp32').lower()
                for k in (f'{base_key}_{p}', base_key, f'{base_key}_esp32', f'{base_key}_esp8266'):
                    fw = available_firmwares.get(k)
                    if isinstance(fw, dict):
                        return fw
                return None

            def _check_dev(ver_str: str, fw: dict[str, Any] | None) -> None:
                nonlocal checked, pending
                checked += 1
                if not isinstance(fw, dict):
                    return
                avail_ver = str(fw.get('version') or '')
                if _parse_version_tuple(avail_ver) > _parse_version_tuple(ver_str):
                    pending += 1

            gws = self._read_data_list('gateways.json')
            gateway_wifi_macs = {str(gw.get('mac_address') or '').upper() for gw in gws if gw.get('mac_address')}

            for gw in gws:
                is_serial = _is_serial_gw(gw)
                if not is_serial and gw.get('version_net'):
                    _check_dev(str(gw.get('version_net')), available_firmwares.get('gateway_net'))
                if gw.get('radio_mac') or gw.get('version_radio'):
                    gw_fw = available_firmwares.get('gateway_radio_python') if is_serial else available_firmwares.get('gateway_radio')
                    _check_dev(str(gw.get('version_radio') or '0.0.0'), gw_fw or available_firmwares.get('gateway_radio'))

            for b in self._read_data_list('buttons.json'):
                b_mac = str(b.get('mac_address') or '').upper()
                if b_mac and b_mac in gateway_wifi_macs:
                    continue
                is_rem = str(b.get('type', '')).lower() == 'remote' or int(b.get('button_count', 1) or 1) > 1 or int(b.get('device_type', 0) or 0) == 2
                plat = str(b.get('platform') or 'esp32').lower()
                base = 'remote' if is_rem else 'button'
                _check_dev(str(b.get('version') or '0.0.0'), _find_fw(base, plat))

            for m in self._read_data_list('motion_sensors.json'):
                plat = str(m.get('platform') or 'esp32').lower()
                _check_dev(str(m.get('version') or '0.0.0'), _find_fw('motion_sensor', plat))
            for d in self._read_data_list('door_sensors.json'):
                plat = str(d.get('platform') or 'esp32').lower()
                _check_dev(str(d.get('version') or '0.0.0'), _find_fw('door_sensor', plat))
            for dice in self._read_data_list('d12_devices.json'):
                plat = str(dice.get('platform') or 'esp32').lower()
                _check_dev(str(dice.get('version') or '0.0.0'), _find_fw('d12_dice', plat))
            for l in self._read_data_list('lightstrips.json'):
                model = str(l.get('model_id') or l.get('model') or '1')
                fw = available_firmwares.get(f'lightstrip_model{model}') or _find_fw('lightstrip', str(l.get('platform') or 'esp32'))
                _check_dev(str(l.get('version') or '0.0.0'), fw)

            pm = self._get_service('plugin_manager')
            if pm is not None and hasattr(pm, 'collect_plugin_ota_devices'):
                for pd in (pm.collect_plugin_ota_devices() or []):
                    pid = str(pd.get('plugin_id') or '').strip()
                    dtype = pd.get('device_type', 0)
                    pkey = f'plugin_{pid}_devtype_{dtype}'
                    _check_dev(str(pd.get('version') or '0.0.0'), available_firmwares.get(pkey))
            else:
                plugin_fw_key = f'plugin_{self._plugin_uuid}_devtype_{EINK_DISPLAY_DEVICE_TYPE}' if self._plugin_uuid else ''
                for disp in self._load_displays():
                    _check_dev(str(disp.get('version') or '0.0.0'), available_firmwares.get(plugin_fw_key))

            device_ota_count = pending
            if pending == 1:
                has_device_ota = True
                device_ota_str = '1 device'
            elif pending > 1:
                has_device_ota = True
                device_ota_str = f'{pending} devices'
            else:
                device_ota_str = 'All current'
        except Exception:
            pass

        return {
            'has_core_update': has_core_update,
            'core_ver_str': core_ver_str[:19],
            'has_plugin_update': has_plugin_update,
            'plugin_update_count': min(255, plugin_update_count),
            'plugin_upd_str': plugin_upd_str[:23],
            'has_device_ota': has_device_ota,
            'device_ota_count': min(255, device_ota_count),
            'device_ota_str': device_ota_str[:23],
        }

    def _refresh_update_cache_safe(self) -> dict[str, Any]:
        res = self._compute_update_status()
        with self._cache_lock:
            self._update_cache = res
            self._update_cache_ts = time.monotonic()
        return res

    def _get_update_status(self) -> dict[str, Any]:
        now = time.monotonic()
        with self._cache_lock:
            cached = self._update_cache
            age = now - self._update_cache_ts
        if cached is not None:
            if age >= UPDATE_CACHE_TTL_SEC:
                threading.Thread(target=self._refresh_update_cache_safe, daemon=True).start()
            return cached
        return self._refresh_update_cache_safe()

    def build_dashboard_snapshot(self, disp: dict[str, Any] | None = None, force_render: bool = False) -> dict[str, Any]:
        refresh_min = int((disp or {}).get('refresh_interval_min', DEFAULT_REFRESH_MIN) or DEFAULT_REFRESH_MIN)
        refresh_min = max(5, min(1440, refresh_min))
        low_thresh = int((disp or {}).get('low_bat_threshold', DEFAULT_LOW_BAT_PCT) or DEFAULT_LOW_BAT_PCT)
        low_thresh = max(5, min(50, low_thresh))
        door_min = int((disp or {}).get('door_open_alert_min', DEFAULT_DOOR_ALERT_MIN) or DEFAULT_DOOR_ALERT_MIN)
        door_min = max(1, min(240, door_min))

        now_local = datetime.now().astimezone()
        tz_offset_sec = int(now_local.utcoffset().total_seconds()) if now_local.utcoffset() else 0
        server_local_epoch = max(0, int(now_local.timestamp()) + tz_offset_sec)
        date_str = now_local.strftime('%A, %b ') + str(now_local.day)
        updated_str = now_local.strftime('%H:%M')

        bridge_ok, has_sunset, sunset_str = self._get_sunset_and_bridge()
        gw_online, gw_total = self._get_gateways_status()
        bat_door = self._collect_batteries_and_doors(low_thresh, door_min)
        upd = self._get_update_status()
        uptime_sec = _get_server_uptime_sec()

        flags = 0
        if bridge_ok:
            flags |= EINK_DASH_BRIDGE_OK
        if force_render:
            flags |= EINK_DASH_FORCE_RENDER
        if bat_door['has_door_alert']:
            flags |= EINK_DASH_DOOR_ALERT
        if upd['has_core_update']:
            flags |= EINK_DASH_CORE_UPD
        if upd['has_plugin_update']:
            flags |= EINK_DASH_PLUGIN_UPD
        if upd['has_device_ota']:
            flags |= EINK_DASH_DEV_OTA
        if has_sunset:
            flags |= EINK_DASH_HAS_SUNSET

        # Hash only meaningful state (exclude updated_str & server_uptime_sec so
        # unchanged hourly polls return NO_CHANGE and avoid 1-minute e-Ink refreshes)
        stable_flags = flags & ~EINK_DASH_FORCE_RENDER
        hash_parts = [
            date_str,
            sunset_str,
            str(stable_flags),
            str(bat_door['total_devices']),
            str(gw_online),
            str(gw_total),
            str(low_thresh),
            str(bat_door['low_bat_total_count']),
            str(bat_door['healthy_bat_count']),
            bat_door['door_alert_name'],
            str(bat_door['door_open_minutes'] // 5) if bat_door['has_door_alert'] else '0',
            upd['core_ver_str'],
            upd['plugin_upd_str'],
            upd['device_ota_str'],
        ]
        for item in bat_door['bat_items']:
            hash_parts.append(f"{item['dev_type']}:{item['percent']}:{item['name']}")
        content_hash = _fnv1a_32('|'.join(hash_parts).encode('utf-8'))

        return {
            'content_hash': content_hash,
            'refresh_interval_min': refresh_min,
            'flags': flags,
            'bridge_ok': bridge_ok,
            'has_sunset': has_sunset,
            'sunset_str': sunset_str,
            'date_str': date_str[:19],
            'updated_str': updated_str[:7],
            'total_devices': bat_door['total_devices'],
            'gateways_online': min(255, gw_online),
            'gateways_total': min(255, gw_total),
            'low_bat_threshold': low_thresh,
            'low_bat_total_count': bat_door['low_bat_total_count'],
            'healthy_bat_count': bat_door['healthy_bat_count'],
            'bat_items': bat_door['bat_items'],
            'next_healthy_str': bat_door['next_healthy_str'],
            'has_door_alert': bat_door['has_door_alert'],
            'door_alert_name': bat_door['door_alert_name'],
            'door_open_minutes': bat_door['door_open_minutes'],
            'has_core_update': upd['has_core_update'],
            'core_ver_str': upd['core_ver_str'],
            'has_plugin_update': upd['has_plugin_update'],
            'plugin_update_count': upd['plugin_update_count'],
            'plugin_upd_str': upd['plugin_upd_str'],
            'has_device_ota': upd['has_device_ota'],
            'device_ota_count': upd['device_ota_count'],
            'device_ota_str': upd['device_ota_str'],
            'server_uptime_sec': uptime_sec,
            'server_local_epoch': server_local_epoch,
        }

    # ── Packet Encoding & Sending ────────────────────────────────

    @staticmethod
    def _encode_dashboard_payload(snap: dict[str, Any]) -> bytes:
        bat_items = snap.get('bat_items', [])[:MAX_BAT_ITEMS]
        header = struct.pack(
            '<BBIHBBBBBBBBBBHI20s8s8s24s20s24s24s28s',
            EINK_SUBTYPE_DASHBOARD,
            1,  # proto_ver
            int(snap['content_hash']) & 0xFFFFFFFF,
            int(snap['refresh_interval_min']) & 0xFFFF,
            int(snap['flags']) & 0xFF,
            int(snap['total_devices']) & 0xFF,
            int(snap['gateways_online']) & 0xFF,
            int(snap['gateways_total']) & 0xFF,
            int(snap['low_bat_threshold']) & 0xFF,
            int(snap['low_bat_total_count']) & 0xFF,
            int(snap['healthy_bat_count']) & 0xFF,
            len(bat_items) & 0xFF,
            int(snap['plugin_update_count']) & 0xFF,
            int(snap['device_ota_count']) & 0xFF,
            int(snap['door_open_minutes']) & 0xFFFF,
            int(snap['server_uptime_sec']) & 0xFFFFFFFF,
            _pack_cstr(snap.get('date_str', ''), 20),
            _pack_cstr(snap.get('updated_str', ''), 8),
            _pack_cstr(snap.get('sunset_str', ''), 8),
            _pack_cstr(snap.get('door_alert_name', ''), 24),
            _pack_cstr(snap.get('core_ver_str', ''), 20),
            _pack_cstr(snap.get('plugin_upd_str', ''), 24),
            _pack_cstr(snap.get('device_ota_str', ''), 24),
            _pack_cstr(snap.get('next_healthy_str', ''), 28),
        )
        items_bytes = bytearray()
        for i in range(MAX_BAT_ITEMS):
            if i < len(bat_items):
                it = bat_items[i]
                items_bytes += struct.pack(
                    '<BB22s',
                    int(it.get('dev_type', EINK_BAT_TYPE_OTHER)) & 0xFF,
                    max(0, min(100, int(it.get('percent', 0)))),
                    _pack_cstr(str(it.get('name', '')), 22),
                )
            else:
                items_bytes += b'\x00' * 24
        return header + bytes(items_bytes) + struct.pack('<I', int(snap.get('server_local_epoch', 0)) & 0xFFFFFFFF)

    @staticmethod
    def _encode_no_change_payload(refresh_interval_min: int, content_hash: int, server_local_epoch: int = 0) -> bytes:
        return struct.pack(
            '<BHII',
            EINK_SUBTYPE_NO_CHANGE,
            int(refresh_interval_min) & 0xFFFF,
            int(content_hash) & 0xFFFFFFFF,
            int(server_local_epoch) & 0xFFFFFFFF,
        )

    @staticmethod
    def _encode_message_payload(title: str, body: str, accent_red: bool = False) -> bytes:
        title_bytes = (title or '').encode('ascii', errors='replace')[:MAX_TITLE_LEN]
        body_bytes = (body or '').encode('ascii', errors='replace')[:MAX_BODY_LEN]
        flags = 0x01 if accent_red else 0x00

        payload = bytearray(185)
        payload[0] = EINK_SUBTYPE_MESSAGE
        payload[1] = flags
        payload[2] = len(title_bytes)
        payload[3:3 + len(title_bytes)] = title_bytes
        payload[35] = len(body_bytes)
        payload[36:36 + len(body_bytes)] = body_bytes
        return bytes(payload)

    @staticmethod
    def _encode_clear_payload() -> bytes:
        payload = bytearray(185)
        payload[0] = EINK_SUBTYPE_CLEAR
        return bytes(payload)

    def _build_v1_packet(self, ns, target_mac: str, payload: bytes, msg_id: int) -> bytes:
        src_mac = b'\x00' * 6
        tgt_mac = binascii.unhexlify(target_mac.replace(':', ''))
        signature = ns.encoder._calculate_hash(payload)
        return (
            struct.pack('<BI', PKT_EINK_DISPLAY, signature)
            + src_mac
            + tgt_mac
            + struct.pack('<B', msg_id)
            + payload
        )

    def _send_eink_packet(self, display_mac: str, payload: bytes, gateway_preference: str | None = None) -> bool:
        ns = self._get_service('network_server')
        if ns is None:
            return False

        if hasattr(ns, 'send_packet_to_device'):
            threading.Thread(
                target=ns.send_packet_to_device,
                args=(display_mac, PKT_EINK_DISPLAY, payload),
                kwargs={'wait_for_delivery': True, 'gateway_preference': gateway_preference},
                daemon=True,
            ).start()
            return True

        msg_id = ns.get_message_id()
        full_packet = self._build_v1_packet(ns, display_mac, payload[:185].ljust(185, b'\x00'), msg_id)
        threading.Thread(
            target=ns.send_raw_packet_to_device,
            args=(display_mac, full_packet),
            kwargs={'wait_for_delivery': True, 'msg_id': msg_id, 'gateway_preference': gateway_preference},
            daemon=True,
        ).start()
        return True

    # ── Event Handlers ───────────────────────────────────────────

    def on_plugin_hello(self, event_name: str, payload: dict[str, Any], host=None):
        if not self._plugin_uuid:
            return
        device_mac = payload.get('device_mac')
        plugin_uuid = payload.get('plugin_uuid', '')
        plugin_device_type = payload.get('plugin_device_type', 0)
        is_paired = payload.get('is_paired', False)

        if plugin_uuid.replace('-', '').lower() != self._plugin_uuid.replace('-', '').lower():
            return
        if plugin_device_type != EINK_DISPLAY_DEVICE_TYPE:
            return
        if not is_paired or not device_mac:
            return

        rssi = payload.get('rssi', -100)
        version = payload.get('version', '0.0.0')
        platform = payload.get('platform', 'esp32')
        gateway_radio_mac = payload.get('gateway_radio_mac')
        norm_gw = gateway_radio_mac.upper() if isinstance(gateway_radio_mac, str) else None

        self._upsert_display(
            device_mac,
            rssi=rssi,
            version=version,
            platform=platform,
            last_seen_gateway=norm_gw,
        )
        self._log(f'e-Ink display HELLO: {device_mac} v{version}')

    def on_packet_received(self, event_name: str, payload: dict[str, Any], host=None):
        if not self._plugin_uuid:
            return
        if payload.get('type') != PKT_EINK_DISPLAY:
            return

        source_mac = payload.get('source_mac')
        packet_payload = payload.get('payload') or b''
        if not source_mac or len(packet_payload) < 1:
            return

        pm = self._get_service('plugin_manager')
        if pm:
            plugin_for_mac = pm.get_plugin_for_mac(source_mac)
            if not plugin_for_mac or plugin_for_mac.replace('-', '').lower() != self._plugin_uuid.replace('-', '').lower():
                return

        subtype = packet_payload[0]
        if subtype == EINK_SUBTYPE_REQUEST:
            gateway_radio_mac = payload.get('gateway_radio_mac')
            norm_gw = gateway_radio_mac.upper() if isinstance(gateway_radio_mac, str) else None
            update_kwargs: dict[str, Any] = {'last_seen_gateway': norm_gw}

            device_last_hash = 0
            req_flags = 0
            if isinstance(packet_payload, (bytes, bytearray)):
                if len(packet_payload) >= 3:
                    battery_mv = struct.unpack('<H', packet_payload[1:3])[0]
                    if battery_mv > 0:
                        update_kwargs['battery_mv'] = battery_mv
                        update_kwargs['battery_percent'] = calculate_battery_percent(battery_mv)
                if len(packet_payload) >= 8:
                    device_last_hash = struct.unpack('<I', packet_payload[3:7])[0]
                    req_flags = packet_payload[7]

            disp = self._upsert_display(source_mac, **update_kwargs)
            force = bool(req_flags & EINK_REQ_FLAG_FORCE) or bool(disp.get('pending_force_refresh'))

            snap = self.build_dashboard_snapshot(disp, force_render=force)
            if not force and device_last_hash != 0 and device_last_hash == snap['content_hash']:
                nc_payload = self._encode_no_change_payload(
                    snap['refresh_interval_min'],
                    snap['content_hash'],
                    snap.get('server_local_epoch', 0),
                )
                self._send_eink_packet(source_mac, nc_payload, gateway_preference=norm_gw)
                self._log(f'e-Ink {source_mac}: NO_CHANGE (hash=0x{device_last_hash:08X})')
            else:
                self._upsert_display(
                    source_mac,
                    pending_force_refresh=False,
                    last_hash=snap['content_hash'],
                )
                dash_payload = self._encode_dashboard_payload(snap)
                self._send_eink_packet(source_mac, dash_payload, gateway_preference=norm_gw)
                self._log(
                    f'e-Ink {source_mac}: sent DASHBOARD ({len(dash_payload)}B, '
                    f'hash=0x{snap["content_hash"]:08X}, force={force})'
                )

    def on_device_renamed(self, event_name: str, payload: dict[str, Any], host=None):
        device_id = (payload.get('device_id') or '').upper()
        new_name = (payload.get('new_name') or '').strip()
        if not device_id or not new_name:
            return
        displays = self._load_displays()
        for d in displays:
            if d.get('mac', '').upper() == device_id:
                d['name'] = new_name
                self._save_displays(displays)
                break

    # ── Web UI & REST API Routes ─────────────────────────────────

    def index(self):
        return render_template('eink_display.html', displays=self._load_displays())

    def status(self):
        return jsonify({
            'enabled': True,
            'plugin_id': self._plugin_uuid,
            'displays_count': len(self._load_displays()),
        })

    def api_displays(self):
        return jsonify({'success': True, 'displays': self._load_displays()})

    def api_preview(self):
        if request.args.get('refresh') in ('1', 'true', 'yes'):
            self._refresh_update_cache_safe()
        displays = self._load_displays()
        disp = displays[0] if displays else None
        return jsonify({'success': True, 'dashboard': self.build_dashboard_snapshot(disp)})

    def api_display_preview(self, mac: str):
        norm_mac = mac.upper()
        disp = next((d for d in self._load_displays() if d.get('mac', '').upper() == norm_mac), None)
        return jsonify({'success': True, 'dashboard': self.build_dashboard_snapshot(disp)})

    def api_update_settings(self, mac: str):
        data = request.get_json(silent=True) or {}
        norm_mac = mac.upper()
        displays = self._load_displays()
        disp = next((d for d in displays if d.get('mac', '').upper() == norm_mac), None)
        if not disp:
            return jsonify({'success': False, 'error': 'Display not found'}), 404

        try:
            raw_refresh = int(data.get('refresh_interval_min', disp.get('refresh_interval_min', DEFAULT_REFRESH_MIN)))
            refresh_min = min(ALLOWED_REFRESH_MINS, key=lambda v: abs(v - raw_refresh))
            low_bat = max(5, min(50, int(data.get('low_bat_threshold', disp.get('low_bat_threshold', DEFAULT_LOW_BAT_PCT)))))
            door_min = max(1, min(240, int(data.get('door_open_alert_min', disp.get('door_open_alert_min', DEFAULT_DOOR_ALERT_MIN)))))
        except (TypeError, ValueError):
            return jsonify({'success': False, 'error': 'Invalid numeric setting'}), 400

        disp['refresh_interval_min'] = refresh_min
        disp['low_bat_threshold'] = low_bat
        disp['door_open_alert_min'] = door_min
        self._save_displays(displays)
        return jsonify({'success': True, 'display': disp})

    def api_force_refresh(self, mac: str):
        norm_mac = mac.upper()
        displays = self._load_displays()
        disp = next((d for d in displays if d.get('mac', '').upper() == norm_mac), None)
        if not disp:
            return jsonify({'success': False, 'error': 'Display not found'}), 404

        disp['pending_force_refresh'] = True
        self._save_displays(displays)

        snap = self.build_dashboard_snapshot(disp, force_render=True)
        payload = self._encode_dashboard_payload(snap)
        self._send_eink_packet(norm_mac, payload, gateway_preference=disp.get('last_seen_gateway'))
        return jsonify({'success': True, 'queued': True, 'dashboard': snap})

    def api_rename_display(self, mac: str):
        data = request.get_json(silent=True) or {}
        name = str(data.get('name', '')).strip()
        if not name:
            return jsonify({'success': False, 'error': 'Name is required'}), 400
        norm_mac = mac.upper()
        displays = self._load_displays()
        for d in displays:
            if d.get('mac', '').upper() == norm_mac:
                d['name'] = name
                self._save_displays(displays)
                return jsonify({'success': True})
        return jsonify({'success': False, 'error': 'Display not found'}), 404

    def api_send_message(self, mac: str):
        data = request.get_json(silent=True) or {}
        title = str(data.get('title', '')).strip()[:MAX_TITLE_LEN]
        body = str(data.get('body', '')).strip()[:MAX_BODY_LEN]
        accent_red = bool(data.get('accent_red', False))

        if not title and not body:
            return jsonify({'success': False, 'error': 'Title or body is required'}), 400

        norm_mac = mac.upper()
        displays = self._load_displays()
        disp = next((d for d in displays if d.get('mac', '').upper() == norm_mac), None)
        if not disp:
            return jsonify({'success': False, 'error': 'Display not found'}), 404

        payload = self._encode_message_payload(title, body, accent_red=accent_red)
        sent = self._send_eink_packet(norm_mac, payload, gateway_preference=disp.get('last_seen_gateway'))
        if not sent:
            return jsonify({'success': False, 'error': 'Network server unavailable'}), 503
        return jsonify({'success': True})

    def api_clear_display(self, mac: str):
        norm_mac = mac.upper()
        displays = self._load_displays()
        disp = next((d for d in displays if d.get('mac', '').upper() == norm_mac), None)
        if not disp:
            return jsonify({'success': False, 'error': 'Display not found'}), 404

        payload = self._encode_clear_payload()
        sent = self._send_eink_packet(norm_mac, payload, gateway_preference=disp.get('last_seen_gateway'))
        if not sent:
            return jsonify({'success': False, 'error': 'Network server unavailable'}), 503
        return jsonify({'success': True})

    def api_remove_display(self, mac: str):
        norm_mac = mac.upper()
        displays = self._load_displays()
        deleted = next((d for d in displays if d.get('mac', '').upper() == norm_mac), None)
        displays = [d for d in displays if d.get('mac', '').upper() != norm_mac]
        self._save_displays(displays)

        pm_pair = self._get_service('pairing_manager')
        if pm_pair is not None and hasattr(pm_pair, 'remove_paired_device'):
            try:
                pm_pair.remove_paired_device(norm_mac)
            except Exception as e:
                self._log(f'Failed to remove {norm_mac} from pairing history: {e}')

        ns = self._get_service('network_server')
        if ns is not None and hasattr(ns, 'revoke_device'):
            try:
                ns.revoke_device(
                    norm_mac,
                    keep_pin=True,
                    last_name=(deleted.get('name') if deleted else None),
                )
            except Exception as e:
                self._log(f'Failed to revoke Security v2 trust for display {norm_mac}: {e}')
        return jsonify({'success': True})


def create_plugin(options=None, context=None, manifest=None, host=None, **_kwargs):
    return EinkDisplayPlugin(
        options=options or {},
        context=context or host,
        manifest=manifest,
    )
