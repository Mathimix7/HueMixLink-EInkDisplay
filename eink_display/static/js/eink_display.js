const API_BASE = '/plugins/eink/api/displays';
const PREVIEW_API = '/plugins/eink/api/preview';

function escapeHtml(str) {
    return String(str ?? '')
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;');
}

function formatUptime(sec) {
    const s = Math.max(0, Number(sec) || 0);
    const d = Math.floor(s / 86400);
    const h = Math.floor((s % 86400) / 3600);
    const m = Math.floor((s % 3600) / 60);
    if (d > 0) return `${d}d ${String(h).padStart(2, '0')}h`;
    if (h > 0) return `${h}h ${String(m).padStart(2, '0')}m`;
    return `${m}m`;
}

function devTypeLabel(t) {
    return ['BUTTON', 'REMOTE', 'MOTION SENSOR', 'DOOR SENSOR', 'D12 DICE'][t] || 'DEVICE';
}

function scalePreview() {
    const wrap = document.getElementById('epd-preview-container');
    const canvas = document.getElementById('epd-preview-canvas');
    if (!wrap || !canvas) return;
    const scale = wrap.clientWidth / 800;
    canvas.style.transform = `scale(${scale})`;
}

function svgCalendarHeader(red, blk) {
    return `<svg width="26" height="26" viewBox="0 0 26 26" fill="none">
        <rect x="6" y="0" width="3" height="6" rx="1" fill="${blk}"/>
        <rect x="17" y="0" width="3" height="6" rx="1" fill="${blk}"/>
        <rect x="1" y="4" width="24" height="21" rx="2.5" stroke="${blk}" stroke-width="2" fill="#fff"/>
        <rect x="2" y="5" width="22" height="6" fill="${red}"/>
        <line x1="2" y1="11.5" x2="24" y2="11.5" stroke="${blk}" stroke-width="1.2"/>
        <rect x="5" y="14" width="3" height="3" fill="${blk}"/>
        <rect x="11.5" y="14" width="3" height="3" fill="${blk}"/>
        <rect x="18" y="14" width="3" height="3" fill="${blk}"/>
        <rect x="5" y="19" width="3" height="3" fill="${blk}"/>
        <rect x="11.5" y="19" width="3" height="3" fill="${blk}"/>
        <rect x="18" y="19" width="3" height="3" fill="${blk}"/>
    </svg>`;
}

function svgClockSm(color) {
    return `<svg width="18" height="18" viewBox="0 0 20 20" fill="none" stroke="${color}" stroke-width="2" stroke-linecap="round"><circle cx="10" cy="10" r="8"/><path d="M10 5v5l3.5 2"/></svg>`;
}

function svgOpenDoor(color) {
    return `<svg width="22" height="22" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M3 21h18"/><rect x="5" y="3" width="11" height="18"/><path d="M16 6h4v15"/><circle cx="13" cy="12" r="1.2" fill="${color}" stroke="none"/></svg>`;
}

function svgBatHeader(color, low) {
    const fillW = low ? 5 : 13;
    return `<svg width="27" height="14" viewBox="0 0 27 14" fill="none"><rect x="1" y="1" width="22" height="12" rx="2" stroke="${color}" stroke-width="2"/><rect x="24" y="4" width="3" height="6" rx="1" fill="${color}"/><rect x="4" y="4" width="${fillW}" height="6" fill="${color}"/></svg>`;
}

function svgDevType(devType, color) {
    switch (devType) {
        case 2: // motion
            return `<svg width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="2" stroke-linecap="round"><circle cx="12" cy="12" r="2.8" fill="${color}" stroke="none"/><path d="M7.5 7.5a6.5 6.5 0 0 0 0 9M16.5 7.5a6.5 6.5 0 0 1 0 9M4.5 4.5a10.5 10.5 0 0 0 0 15M19.5 4.5a10.5 10.5 0 0 1 0 15"/></svg>`;
        case 3: // door
            return `<svg width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="2"><rect x="4" y="2" width="16" height="20" rx="2"/><circle cx="16" cy="12" r="1.8" fill="${color}" stroke="none"/></svg>`;
        case 1: // remote
            return `<svg width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="2"><rect x="5" y="2" width="14" height="20" rx="3"/><circle cx="12" cy="8" r="1.8" fill="${color}" stroke="none"/><circle cx="12" cy="16" r="1.8" fill="${color}" stroke="none"/></svg>`;
        case 4: // d12
            return `<svg width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="2" stroke-linejoin="round"><polygon points="12,3 2,20 22,20"/></svg>`;
        default: // button
            return `<svg width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="2"><rect x="2" y="2" width="20" height="20" rx="4"/><circle cx="12" cy="12" r="4"/></svg>`;
    }
}

function svgSunset(red, blk) {
    return `<svg width="70" height="58" viewBox="0 0 70 58" fill="none">
        <path d="M15 37a20 20 0 0 1 40 0z" fill="${red}" stroke="${blk}" stroke-width="2.2"/>
        <line x1="3" y1="37" x2="67" y2="37" stroke="${blk}" stroke-width="3"/>
        <line x1="35" y1="4" x2="35" y2="13" stroke="${blk}" stroke-width="2.6" stroke-linecap="round"/>
        <line x1="12" y1="13" x2="19" y2="20" stroke="${blk}" stroke-width="2.4" stroke-linecap="round"/>
        <line x1="58" y1="13" x2="51" y2="20" stroke="${blk}" stroke-width="2.4" stroke-linecap="round"/>
        <path d="M27 45l8 7 8-7" stroke="${blk}" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>
    </svg>`;
}

function svgUpdate(color, hasUpdates) {
    if (hasUpdates) {
        return `<svg width="17" height="17" viewBox="0 0 18 18" fill="none" stroke="${color}" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"><path d="M9 2v9M4 7l5 5 5-5M2 16h14"/></svg>`;
    }
    return `<svg width="17" height="17" viewBox="0 0 18 18" fill="none" stroke="${color}" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"><path d="M2 9.5l4.5 4.5L16 4"/></svg>`;
}

function svgDevices36(color) {
    return `<svg width="36" height="36" viewBox="0 0 36 36" fill="none"><rect x="1" y="1" width="14" height="14" rx="2.5" stroke="${color}" stroke-width="2.2"/><rect x="21" y="1" width="14" height="14" rx="2.5" stroke="${color}" stroke-width="2.2"/><rect x="25.5" y="5.5" width="5" height="5" fill="${color}"/><rect x="1" y="21" width="14" height="14" rx="2.5" stroke="${color}" stroke-width="2.2"/><rect x="21" y="21" width="14" height="14" rx="2.5" stroke="${color}" stroke-width="2.2"/></svg>`;
}

function svgUptime36(color) {
    return `<svg width="36" height="36" viewBox="0 0 36 36" fill="none"><circle cx="18" cy="18" r="16" stroke="${color}" stroke-width="3"/><rect x="16.5" y="5" width="3" height="3" fill="${color}"/><rect x="16.5" y="28" width="3" height="3" fill="${color}"/><rect x="5" y="16.5" width="3" height="3" fill="${color}"/><rect x="28" y="16.5" width="3" height="3" fill="${color}"/><path d="M18 9v9h8" stroke="${color}" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"/></svg>`;
}

function svgGateway36(color) {
    return `<svg width="36" height="36" viewBox="0 0 36 36" fill="none"><path d="M8 10a14 14 0 0 1 20 0" stroke="${color}" stroke-width="3" stroke-linecap="round"/><path d="M12 14.5a8.5 8.5 0 0 1 12 0" stroke="${color}" stroke-width="3" stroke-linecap="round"/><circle cx="18" cy="18.5" r="2.8" fill="${color}"/><rect x="2" y="25" width="32" height="10" rx="3" fill="${color}"/><rect x="8" y="28.5" width="3" height="3" fill="#fff"/><rect x="14" y="28.5" width="3" height="3" fill="#fff"/></svg>`;
}

function svgBridge36(color) {
    return `<svg width="36" height="36" viewBox="0 0 36 36" fill="none"><rect x="1.5" y="1.5" width="33" height="33" rx="6.5" stroke="${color}" stroke-width="3"/><rect x="10.5" y="5.5" width="2.5" height="2" fill="${color}"/><rect x="16.75" y="5.5" width="2.5" height="2" fill="${color}"/><rect x="23" y="5.5" width="2.5" height="2" fill="${color}"/><circle cx="18" cy="18" r="6" stroke="${color}" stroke-width="2.2"/><circle cx="18" cy="18" r="2.4" fill="${color}"/></svg>`;
}

function renderPreview(d) {
    const canvas = document.getElementById('epd-preview-canvas');
    const meta = document.getElementById('preview-meta');
    if (!canvas || !d) return;

    const RED = '#C81414';
    const BLK = '#111111';
    const anyLow = (d.low_bat_total_count || 0) > 0;
    const anyUpd = Boolean(d.has_core_update || d.has_plugin_update || d.has_device_ota);
    const gwDegraded = (d.gateways_total || 0) === 0 || (d.gateways_online || 0) < (d.gateways_total || 0);

    const doorMins = Number(d.door_open_minutes) || 0;
    const doorDurText = doorMins >= 60
        ? `OPEN ${Math.floor(doorMins / 60)}h ${doorMins % 60}m`
        : `OPEN ${doorMins} MIN`;

    const doorRibbon = d.has_door_alert ? `
        <div style="height:44px;background:${RED};color:#fff;display:flex;align-items:center;justify-content:space-between;padding:0 28px;font-size:18px;font-weight:800;flex-shrink:0;">
            <span style="display:flex;align-items:center;gap:10px;">${svgOpenDoor('#fff')}<span>${escapeHtml(d.door_alert_name || 'DOOR')} LEFT OPEN</span></span>
            <span style="background:#fff;color:${RED};padding:3px 10px;border-radius:4px;font-size:14px;font-weight:900;">${doorDurText}</span>
        </div>` : '';

    const maxRows = d.has_door_alert ? 4 : 5;
    const items = (d.bat_items || []).slice(0, maxRows);
    const rowPad = items.length >= 5 ? '5px 0' : '7px 0';
    const batRows = items.length ? items.map((it, idx) => {
        const low = it.percent < (d.low_bat_threshold || 30);
        const c = low ? RED : BLK;
        const border = idx + 1 < items.length ? `border-bottom:1.5px solid ${BLK};` : '';
        return `
            <div style="display:grid;grid-template-columns:28px 1fr 72px 50px;align-items:center;gap:10px;padding:${rowPad};${border}">
                <div style="display:flex;align-items:center;justify-content:center;">${svgDevType(it.dev_type, c)}</div>
                <div style="min-width:0;">
                    <div style="font-size:18px;font-weight:800;color:${BLK};white-space:nowrap;overflow:hidden;text-overflow:ellipsis;">${escapeHtml(it.name)}</div>
                    <div style="font-size:11px;font-weight:800;color:${c};">${devTypeLabel(it.dev_type)}</div>
                </div>
                <div style="display:flex;align-items:center;">
                    <div style="width:64px;height:18px;border:2.2px solid ${c};border-radius:3px;padding:2px;display:flex;">
                        <div style="width:${Math.max(4, Math.min(100, it.percent))}%;background:${c};border-radius:1px;"></div>
                    </div>
                    <div style="width:4px;height:8px;background:${c};border-radius:0 2px 2px 0;"></div>
                </div>
                <div style="font-size:18px;font-weight:900;text-align:right;color:${c};">${it.percent}%</div>
            </div>`;
    }).join('') : `<div style="padding-top:28px;font-size:16px;font-weight:800;">No battery devices yet</div>`;

    const batFooter = (d.low_bat_total_count > items.length)
        ? `<div style="margin-top:auto;padding-top:6px;font-size:12px;font-weight:800;color:${RED};">+${d.low_bat_total_count - items.length} more low battery devices</div>`
        : (anyLow && d.healthy_bat_count > 0
            ? `<div style="margin-top:auto;padding-top:6px;font-size:12px;font-weight:800;display:flex;justify-content:space-between;"><span>${d.healthy_bat_count} healthy</span><span>${d.next_healthy_str ? 'Next: ' + escapeHtml(d.next_healthy_str) : ''}</span></div>`
            : '');

    const pill = (text, isRed) => isRed
        ? `<span style="background:${RED};color:#fff;padding:3px 9px;border-radius:4px;font-size:12px;font-weight:800;">${escapeHtml(text)}</span>`
        : `<span style="font-size:15px;font-weight:800;">${escapeHtml(text)}</span>`;

    canvas.innerHTML = `
        <div style="height:60px;display:flex;align-items:center;justify-content:space-between;padding:0 28px;border-bottom:3px solid ${BLK};">
            <div style="display:flex;align-items:center;gap:10px;font-size:28px;font-weight:900;">${svgCalendarHeader(RED, BLK)}<span>${escapeHtml(d.date_str || 'HueMix-Link')}</span></div>
            <div style="display:flex;align-items:center;gap:7px;font-size:15px;font-weight:800;">${svgClockSm(BLK)}<span>Updated ${escapeHtml(d.updated_str || '--:--')}</span></div>
        </div>
        ${doorRibbon}
        <div style="flex:1;display:grid;grid-template-columns:472px 1fr;min-height:0;overflow:hidden;">
            <div style="padding:14px 24px 10px 28px;border-right:2px solid ${BLK};display:flex;flex-direction:column;overflow:hidden;">
                <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;color:${anyLow ? RED : BLK};">
                    <span style="display:flex;align-items:center;gap:8px;font-size:14px;font-weight:900;text-transform:uppercase;">${svgBatHeader(anyLow ? RED : BLK, anyLow)}<span>${anyLow ? `Low Batteries (&lt; ${d.low_bat_threshold}%)` : 'Battery Watch'}</span></span>
                    <span style="font-size:14px;font-weight:800;">${anyLow ? `${d.low_bat_total_count} Device${d.low_bat_total_count === 1 ? '' : 's'}` : 'All healthy'}</span>
                </div>
                ${batRows}
                ${batFooter}
            </div>
            <div style="display:flex;flex-direction:column;">
                <div style="padding:16px 28px 14px 26px;">
                    <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:6px;">
                        <span style="font-size:14px;font-weight:900;text-transform:uppercase;">Sunset</span>
                        <span style="font-size:12px;font-weight:800;">HUE</span>
                    </div>
                    <div style="display:flex;align-items:center;justify-content:space-between;">
                        <div>
                            <div style="font-size:44px;font-weight:900;line-height:1;">${escapeHtml(d.has_sunset ? d.sunset_str : '--:--')}</div>
                            <div style="font-size:12px;font-weight:800;margin-top:6px;">${d.has_sunset ? "Today's sunset" : 'Location not set'}</div>
                        </div>
                        ${svgSunset(RED, BLK)}
                    </div>
                </div>
                <div style="border-top:2px solid ${BLK};padding:16px 28px 12px 26px;flex:1;">
                    <div style="display:flex;align-items:center;gap:7px;margin-bottom:14px;color:${anyUpd ? RED : BLK};">
                        ${svgUpdate(anyUpd ? RED : BLK, anyUpd)}
                        <span style="font-size:14px;font-weight:900;text-transform:uppercase;">Updates</span>
                    </div>
                    <div style="display:flex;flex-direction:column;gap:12px;font-size:15px;font-weight:800;">
                        <div style="display:flex;justify-content:space-between;align-items:center;"><span>Core</span>${pill(d.core_ver_str || '--', d.has_core_update)}</div>
                        <div style="display:flex;justify-content:space-between;align-items:center;"><span>Plugins</span>${pill(d.plugin_upd_str || 'All current', d.has_plugin_update)}</div>
                        <div style="display:flex;justify-content:space-between;align-items:center;"><span>Devices</span>${pill(d.device_ota_str || 'All current', d.has_device_ota)}</div>
                    </div>
                </div>
            </div>
        </div>
        <div style="height:96px;border-top:3px solid ${BLK};padding:0 24px;display:grid;grid-template-columns:repeat(4,1fr);align-items:center;">
            <div style="display:flex;align-items:center;gap:10px;padding-right:10px;">
                ${svgDevices36(BLK)}
                <div>
                    <div style="font-size:11px;font-weight:800;text-transform:uppercase;">Devices</div>
                    <div style="font-size:18px;font-weight:900;margin-top:2px;">${d.total_devices} Paired</div>
                </div>
            </div>
            <div style="display:flex;align-items:center;gap:10px;padding:0 10px;border-left:1.5px solid ${BLK};">
                ${svgUptime36(BLK)}
                <div>
                    <div style="font-size:11px;font-weight:800;text-transform:uppercase;">Uptime</div>
                    <div style="font-size:18px;font-weight:900;margin-top:2px;">${formatUptime(d.server_uptime_sec)}</div>
                </div>
            </div>
            <div style="display:flex;align-items:center;gap:10px;padding:0 10px;border-left:1.5px solid ${BLK};color:${gwDegraded ? RED : BLK};">
                ${svgGateway36(gwDegraded ? RED : BLK)}
                <div>
                    <div style="font-size:11px;font-weight:800;text-transform:uppercase;">Gateways</div>
                    <div style="font-size:18px;font-weight:900;margin-top:2px;">${d.gateways_online}/${d.gateways_total} Online</div>
                </div>
            </div>
            <div style="display:flex;align-items:center;gap:10px;padding-left:10px;border-left:1.5px solid ${BLK};color:${d.bridge_ok ? BLK : RED};">
                ${svgBridge36(d.bridge_ok ? BLK : RED)}
                <div>
                    <div style="font-size:11px;font-weight:800;text-transform:uppercase;">Hue Bridge</div>
                    <div style="font-size:18px;font-weight:900;margin-top:2px;">${d.bridge_ok ? 'Connected' : 'Offline'}</div>
                </div>
            </div>
        </div>`;

    if (meta) {
        meta.textContent = `Updates every ${formatInterval(d.refresh_interval_min)}`;
    }
    scalePreview();
}

let displaysList = [];
let deleteTargetMac = null;
let toastTimer = null;

function formatInterval(mins) {
    const m = Number(mins) || 60;
    if (m >= 60 && m % 60 === 0) {
        const hrs = m / 60;
        return hrs === 1 ? '1 hour' : `${hrs} hours`;
    }
    return `${m} minutes`;
}

function formatDate(value) {
    if (!value) return 'Never';
    const date = new Date(value);
    if (Number.isNaN(date.getTime())) return 'Unknown';
    return date.toLocaleString();
}

function getBatteryDisplay(device) {
    if (device.battery_percent === undefined || device.battery_percent === null) {
        return '<span class="text-sm text-gray-400 flex items-center space-x-2"><i class="fas fa-battery-empty text-gray-400"></i><span>N/A</span></span>';
    }

    let iconClass = 'fa-battery-half';
    let colorClass = 'text-yellow-600';
    if (device.battery_percent >= 60) {
        iconClass = 'fa-battery-full';
        colorClass = 'text-green-600';
    } else if (device.battery_percent < 20) {
        iconClass = 'fa-battery-quarter';
        colorClass = 'text-red-600';
    }

    const mvHint = device.battery_mv ? ` (${device.battery_mv} mV)` : '';
    return `
        <div class="flex items-center space-x-2" title="Battery${escapeHtml(mvHint)}">
            <i class="fas ${iconClass} ${colorClass}"></i>
            <span class="text-sm font-medium ${colorClass}">${device.battery_percent}%</span>
        </div>
    `;
}

function showToast(title, message, type = 'success') {
    const toast = document.getElementById('toast-notification');
    const container = document.getElementById('toast-container');
    const icon = document.getElementById('toast-icon');
    const titleEl = document.getElementById('toast-title');
    const messageEl = document.getElementById('toast-message');
    if (!toast || !container) return;

    const types = {
        success: { bg: 'bg-green-50', border: 'border-green-500', icon: 'fa-check-circle', iconColor: 'text-green-600' },
        error: { bg: 'bg-red-50', border: 'border-red-500', icon: 'fa-exclamation-circle', iconColor: 'text-red-600' },
        warning: { bg: 'bg-yellow-50', border: 'border-yellow-500', icon: 'fa-exclamation-triangle', iconColor: 'text-yellow-600' },
        info: { bg: 'bg-blue-50', border: 'border-blue-500', icon: 'fa-info-circle', iconColor: 'text-blue-600' }
    };
    const cfg = types[type] || types.success;
    container.className = `rounded-lg shadow-2xl border-l-4 ${cfg.border} p-4 flex items-start space-x-3 transform transition-all duration-300 ease-out ${cfg.bg}`;
    icon.className = `fas ${cfg.icon} text-2xl ${cfg.iconColor}`;
    titleEl.textContent = title;
    messageEl.textContent = message;

    toast.classList.remove('hidden');
    setTimeout(() => container.classList.remove('translate-x-full', 'opacity-0'), 10);
    if (toastTimer) clearTimeout(toastTimer);
    toastTimer = setTimeout(() => hideToast(), 4500);
}

function hideToast() {
    const toast = document.getElementById('toast-notification');
    const container = document.getElementById('toast-container');
    if (!toast || !container) return;
    container.classList.add('translate-x-full', 'opacity-0');
    setTimeout(() => toast.classList.add('hidden'), 300);
}

async function refreshPreview(forceRefresh = false) {
    try {
        const url = forceRefresh ? `${PREVIEW_API}?refresh=1` : PREVIEW_API;
        const res = await fetch(url);
        const data = await res.json();
        if (data.success && data.dashboard) {
            renderPreview(data.dashboard);
        }
    } catch (err) {
        console.error('Failed to load preview:', err);
    }
}

async function refreshDisplays() {
    const tbody = document.getElementById('displays-table-body');
    try {
        const res = await fetch(API_BASE);
        const data = await res.json();
        displaysList = data.displays || [];

        if (!displaysList.length) {
            tbody.innerHTML = `
                <tr>
                    <td colspan="6" class="px-6 py-12 text-center text-gray-500">
                        <p class="text-lg">No e-Ink displays found</p>
                        <p class="text-sm mt-1">Press your display's button once while Pairing mode is open to add it here.</p>
                    </td>
                </tr>`;
            return;
        }

        tbody.innerHTML = displaysList.map(d => {
            const mac = escapeHtml(d.mac);
            const name = escapeHtml(d.name || 'Unnamed e-Ink Display');
            const rmin = d.refresh_interval_min ?? 60;
            const lbat = d.low_bat_threshold ?? 30;
            const dmin = d.door_open_alert_min ?? 15;
            const lastSeen = formatDate(d.last_seen);
            return `
                <tr class="hover:bg-gray-50">
                    <td class="px-4 py-4 whitespace-nowrap">
                        <div class="flex items-center">
                            <i class="fas fa-tablet-screen-button mr-2 text-red-600 shrink-0"></i>
                            <div class="text-sm font-medium text-gray-900">${name}</div>
                        </div>
                    </td>
                    <td data-label="MAC Address" class="px-4 py-4 whitespace-nowrap text-sm text-gray-600 font-mono">${mac}</td>
                    <td data-label="Battery" class="px-4 py-4 whitespace-nowrap">${getBatteryDisplay(d)}</td>
                    <td data-label="Schedule" class="px-4 py-4 whitespace-nowrap text-sm text-gray-600">Every ${formatInterval(rmin)}</td>
                    <td data-label="Last Seen" class="px-4 py-4 whitespace-nowrap text-sm text-gray-500">${escapeHtml(lastSeen)}</td>
                    <td data-label="Actions" class="px-4 py-4 whitespace-nowrap text-sm font-medium space-x-2">
                        <button onclick='openRenameModal(${JSON.stringify(d.mac)}, ${JSON.stringify(d.name || "")})'
                                class="text-teal-600 hover:text-teal-900 inline-flex items-center" title="Rename">
                            <i class="fas fa-edit mr-1"></i> Rename
                        </button>
                        <button onclick='openSettingsModal(${JSON.stringify(d.mac)}, ${JSON.stringify(d.name || d.mac)}, ${rmin}, ${lbat}, ${dmin})'
                                class="text-green-600 hover:text-green-900 inline-flex items-center" title="Configure">
                            <i class="fas fa-cog mr-1"></i> Configure
                        </button>
                        <button onclick='openDeleteModal(${JSON.stringify(d.mac)}, ${JSON.stringify(d.name || d.mac)})'
                                class="text-red-600 hover:text-red-900 inline-flex items-center" title="Delete">
                            <i class="fas fa-trash mr-1"></i> Delete
                        </button>
                    </td>
                </tr>`;
        }).join('');
    } catch (err) {
        tbody.innerHTML = `<tr><td colspan="6" class="px-6 py-6 text-center text-sm text-red-600">Failed to load displays: ${escapeHtml(err)}</td></tr>`;
    }
}

function refreshAll(forceRefresh = false) {
    const icon = document.getElementById('refresh-icon');
    if (icon) {
        icon.style.transform = 'rotate(360deg)';
        setTimeout(() => { icon.style.transform = ''; }, 500);
    }
    refreshDisplays();
    refreshPreview(forceRefresh);
}

function openSettingsModal(mac, name, rmin, lbat, dmin) {
    document.getElementById('settings-mac').value = mac;
    document.getElementById('settings-device-name').textContent = name || mac;
    const select = document.getElementById('settings-refresh-min');
    const allowed = [15, 30, 60, 120, 180, 360, 720, 1440];
    const snapped = allowed.reduce((prev, curr) => Math.abs(curr - rmin) < Math.abs(prev - rmin) ? curr : prev, 60);
    select.value = String(snapped);
    document.getElementById('settings-low-bat').value = lbat;
    document.getElementById('settings-door-min').value = dmin;
    document.getElementById('settings-modal').classList.remove('hidden');
}

function closeSettingsModal() {
    document.getElementById('settings-modal').classList.add('hidden');
}

async function submitSettings() {
    const mac = document.getElementById('settings-mac').value;
    const refresh_interval_min = Number(document.getElementById('settings-refresh-min').value);
    const low_bat_threshold = Number(document.getElementById('settings-low-bat').value);
    const door_open_alert_min = Number(document.getElementById('settings-door-min').value);

    try {
        const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}/settings`, {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ refresh_interval_min, low_bat_threshold, door_open_alert_min }),
        });
        const data = await res.json();
        if (!data.success) {
            showToast('Error', data.error || 'Failed to save configuration', 'error');
            return;
        }
        closeSettingsModal();
        showToast('Saved', 'Configuration updated. Changes apply on next wake.', 'success');
        refreshAll();
    } catch (err) {
        showToast('Error', 'Failed to save configuration', 'error');
    }
}

function openRenameModal(mac, name) {
    document.getElementById('rename-mac').value = mac;
    document.getElementById('rename-name').value = name || '';
    document.getElementById('rename-modal').classList.remove('hidden');
    setTimeout(() => document.getElementById('rename-name')?.focus(), 50);
}

function closeRenameModal() {
    document.getElementById('rename-modal').classList.add('hidden');
}

async function submitRename() {
    const mac = document.getElementById('rename-mac').value;
    const name = document.getElementById('rename-name').value.trim();
    if (!name) {
        showToast('Validation', 'Please enter a display name', 'warning');
        return;
    }

    try {
        const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}/rename`, {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ name }),
        });
        const data = await res.json();
        if (!data.success) {
            showToast('Error', data.error || 'Failed to rename display', 'error');
            return;
        }
        closeRenameModal();
        showToast('Renamed', `Display renamed to "${name}"`, 'success');
        refreshDisplays();
    } catch (err) {
        showToast('Error', 'Failed to rename display', 'error');
    }
}

function openDeleteModal(mac, name) {
    deleteTargetMac = mac;
    document.getElementById('delete-device-name').textContent = name || mac;
    document.getElementById('delete-modal').classList.remove('hidden');
}

function closeDeleteModal() {
    deleteTargetMac = null;
    document.getElementById('delete-modal').classList.add('hidden');
}

async function confirmDeleteDisplay() {
    if (!deleteTargetMac) return;
    const mac = deleteTargetMac;
    try {
        const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}`, { method: 'DELETE' });
        const data = await res.json();
        if (!data.success) {
            showToast('Error', data.error || 'Failed to delete display', 'error');
            return;
        }
        closeDeleteModal();
        showToast('Deleted', 'e-Ink display removed', 'success');
        refreshDisplays();
    } catch (err) {
        showToast('Error', 'Failed to delete display', 'error');
    }
}

let autoRefreshTimer = null;

function startAutoRefresh() {
    if (autoRefreshTimer) clearInterval(autoRefreshTimer);
    autoRefreshTimer = setInterval(() => {
        if (document.hidden) return;
        refreshDisplays();
        refreshPreview();
    }, 10000);
}

window.addEventListener('resize', scalePreview);
document.addEventListener('visibilitychange', () => {
    if (!document.hidden) {
        refreshDisplays();
        refreshPreview();
    }
});
document.addEventListener('DOMContentLoaded', () => {
    refreshAll();
    startAutoRefresh();
});
