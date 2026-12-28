const API_BASE = '/plugins/eink/api/displays';

function escapeHtml(str) {
    return String(str ?? '')
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;');
}

async function refreshDisplays() {
    const tbody = document.getElementById('displays-table-body');
    try {
        const res = await fetch(API_BASE);
        const data = await res.json();
        const displays = data.displays || [];

        if (!displays.length) {
            tbody.innerHTML = `
                <tr>
                    <td colspan="6" class="px-4 py-8 text-center text-sm text-gray-500">
                        No paired e-Ink displays yet. Power on your ESP32 and pair it from the main Pairing page.
                    </td>
                </tr>`;
            return;
        }

        tbody.innerHTML = displays.map(d => {
            const mac = escapeHtml(d.mac);
            const name = escapeHtml(d.name);
            const ver = escapeHtml(d.version || '0.0.0');
            const rssi = d.rssi !== undefined ? `${d.rssi} dBm` : '--';
            const lastSeen = d.last_seen ? new Date(d.last_seen).toLocaleString() : '--';
            return `
                <tr>
                    <td class="px-4 py-3 text-sm font-medium text-gray-900">${name}</td>
                    <td class="px-4 py-3 text-sm font-mono text-gray-600">${mac}</td>
                    <td class="px-4 py-3 text-sm text-gray-600">v${ver}</td>
                    <td class="px-4 py-3 text-sm text-gray-600">${rssi}</td>
                    <td class="px-4 py-3 text-sm text-gray-500">${escapeHtml(lastSeen)}</td>
                    <td class="px-4 py-3 text-sm space-x-2 whitespace-nowrap">
                        <button onclick='openSendModal(${JSON.stringify(d.mac)}, ${JSON.stringify(d.last_title || "")}, ${JSON.stringify(d.last_body || "")}, ${Boolean(d.accent_red)})'
                                class="px-2.5 py-1 bg-red-600 text-white rounded hover:bg-red-700 text-xs">Send</button>
                        <button onclick='clearDisplay(${JSON.stringify(d.mac)})'
                                class="px-2.5 py-1 bg-gray-200 text-gray-800 rounded hover:bg-gray-300 text-xs">Clear</button>
                        <button onclick='openRenameModal(${JSON.stringify(d.mac)}, ${JSON.stringify(d.name || "")})'
                                class="px-2.5 py-1 bg-blue-600 text-white rounded hover:bg-blue-700 text-xs">Rename</button>
                        <button onclick='deleteDisplay(${JSON.stringify(d.mac)})'
                                class="px-2.5 py-1 bg-zinc-700 text-white rounded hover:bg-zinc-800 text-xs">Delete</button>
                    </td>
                </tr>`;
        }).join('');
    } catch (err) {
        tbody.innerHTML = `<tr><td colspan="6" class="px-4 py-6 text-center text-sm text-red-600">Failed to load displays: ${escapeHtml(err)}</td></tr>`;
    }
}

function openSendModal(mac, title, body, accentRed) {
    document.getElementById('send-mac').value = mac;
    document.getElementById('send-title').value = title || '';
    document.getElementById('send-body').value = body || '';
    document.getElementById('send-accent-red').checked = Boolean(accentRed);
    document.getElementById('send-modal').classList.remove('hidden');
}

function closeSendModal() {
    document.getElementById('send-modal').classList.add('hidden');
}

async function submitSendMessage() {
    const mac = document.getElementById('send-mac').value;
    const title = document.getElementById('send-title').value;
    const body = document.getElementById('send-body').value;
    const accent_red = document.getElementById('send-accent-red').checked;

    const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}/send`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ title, body, accent_red }),
    });
    const data = await res.json();
    if (!data.success) {
        alert(data.error || 'Failed to send message');
        return;
    }
    closeSendModal();
    refreshDisplays();
}

async function clearDisplay(mac) {
    const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}/clear`, { method: 'POST' });
    const data = await res.json();
    if (!data.success) alert(data.error || 'Failed to clear display');
}

function openRenameModal(mac, name) {
    document.getElementById('rename-mac').value = mac;
    document.getElementById('rename-name').value = name || '';
    document.getElementById('rename-modal').classList.remove('hidden');
}

function closeRenameModal() {
    document.getElementById('rename-modal').classList.add('hidden');
}

async function submitRename() {
    const mac = document.getElementById('rename-mac').value;
    const name = document.getElementById('rename-name').value.trim();
    if (!name) return;

    const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}/rename`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name }),
    });
    const data = await res.json();
    if (!data.success) {
        alert(data.error || 'Failed to rename display');
        return;
    }
    closeRenameModal();
    refreshDisplays();
}

async function deleteDisplay(mac) {
    if (!confirm(`Remove display ${mac}?`)) return;
    const res = await fetch(`${API_BASE}/${encodeURIComponent(mac)}`, { method: 'DELETE' });
    const data = await res.json();
    if (!data.success) {
        alert(data.error || 'Failed to delete display');
        return;
    }
    refreshDisplays();
}

document.addEventListener('DOMContentLoaded', refreshDisplays);
