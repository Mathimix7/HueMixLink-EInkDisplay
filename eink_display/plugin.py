"""e-Ink Display plugin for HueMix-Link."""
from __future__ import annotations

import binascii
import logging
import struct
import threading
from dataclasses import dataclass, field
from datetime import datetime, timezone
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

EINK_SUBTYPE_MESSAGE = 0x01
EINK_SUBTYPE_CLEAR   = 0x02
EINK_SUBTYPE_REQUEST = 0x03

MAX_TITLE_LEN = 32
MAX_BODY_LEN  = 140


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
        self.blueprint.add_url_rule('/api/displays/<mac>/rename', 'api_rename_display', self.api_rename_display, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>/send', 'api_send_message', self.api_send_message, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>/clear', 'api_clear_display', self.api_clear_display, methods=['POST'])
        self.blueprint.add_url_rule('/api/displays/<mac>', 'api_remove_display', self.api_remove_display, methods=['DELETE'])

        self._plugin_uuid: str | None = None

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

    # ── Display Persistence ──────────────────────────────────────

    def _load_displays(self) -> list[dict[str, Any]]:
        dm = self._get_service('data_manager')
        if dm is None:
            return []
        try:
            data = dm.read_json(DISPLAYS_FILE)
            if isinstance(data, dict):
                return data.get('displays', [])
            return data if isinstance(data, list) else []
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
            'last_title': 'HueMix-Link Ready',
            'last_body': 'Connected and waiting for updates.',
            'accent_red': False,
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
        """Called by the pairing API to resolve a device MAC -> {id, name}."""
        target = device_id.upper()
        for d in self._load_displays():
            if d.get('mac', '').upper() == target:
                return {'id': d['mac'], 'name': d.get('name', '')}
        return None

    # ── Packet Encoding & Sending ────────────────────────────────

    @staticmethod
    def _encode_message_payload(title: str, body: str, accent_red: bool = False) -> bytes:
        """
        Payload format for PKT_EINK_DISPLAY (0x5A), subtype 0x01 (<= 185 bytes):
          [0]     subtype = 0x01
          [1]     flags   = bit 0: accent_red (0=black, 1=red)
          [2]     title_len (0..32)
          [3..34] title bytes (ASCII, zero-padded to 32 bytes)
          [35]    body_len (0..140)
          [36..175] body bytes (ASCII, zero-padded to 140 bytes)
          [176..184] reserved (zero-padded)
        """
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
        full_packet = self._build_v1_packet(ns, display_mac, payload, msg_id)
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
        self._log(f'e-Ink display HELLO: {device_mac} v{version} rssi={rssi}')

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

            if isinstance(packet_payload, (bytes, bytearray)) and len(packet_payload) >= 3:
                battery_mv = struct.unpack('<H', packet_payload[1:3])[0]
                if battery_mv > 0:
                    update_kwargs['battery_mv'] = battery_mv
                    update_kwargs['battery_percent'] = calculate_battery_percent(battery_mv)

            disp = self._upsert_display(source_mac, **update_kwargs)
            msg_payload = self._encode_message_payload(
                disp.get('last_title', 'HueMix-Link Ready'),
                disp.get('last_body', 'Connected and waiting for updates.'),
                bool(disp.get('accent_red', False)),
            )
            self._send_eink_packet(source_mac, msg_payload, gateway_preference=norm_gw)
            self._log(f'Responded to display request from {source_mac}')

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

        disp['last_title'] = title
        disp['last_body'] = body
        disp['accent_red'] = accent_red
        self._save_displays(displays)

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
