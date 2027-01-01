// Status LED settings: /var/lib/yupei/led/led.conf, read by yupei-led
// (tools/yupei-led.c), which reloads it as soon as it changes.
import GLib from 'gi://GLib';

export const CONF = '/var/lib/yupei/led/led.conf';

export const DEFAULTS = {
    charging: 'breathe',   // breathe | solid | off
    color: 'battery',      // battery | #rrggbb
    brightness: 78,        // 1..100 %
    speed: 100,            // 25..400 %
    full: 'on',
    boot: 'on',
};

export const COLORS = [
    ['Battery level', 'battery'],
    ['White', '#ffccb3'],
    ['Red', '#ff0000'],
    ['Orange', '#ff4000'],
    ['Yellow', '#ffa000'],
    ['Green', '#00c000'],
    ['Cyan', '#00c0c0'],
    ['Blue', '#0000ff'],
    ['Purple', '#8000ff'],
    ['Pink', '#ff0060'],
];

export function load() {
    const c = {...DEFAULTS};
    try {
        const [, bytes] = GLib.file_get_contents(CONF);
        for (const line of new TextDecoder().decode(bytes).split('\n')) {
            const m = line.match(/^\s*(\w+)\s*=\s*(\S+)/);
            if (m && m[1] in c)
                c[m[1]] = typeof DEFAULTS[m[1]] === 'number' ? parseInt(m[2], 10) || DEFAULTS[m[1]] : m[2];
        }
    } catch {}
    return c;
}

export function save(c) {
    const text = Object.keys(DEFAULTS).map(k => `${k}=${c[k]}`).join('\n') + '\n';
    try {
        GLib.file_set_contents(CONF, text);
        return true;
    } catch (e) {
        logError(e, `xiaomi-pad8: writing ${CONF}`);
        return false;
    }
}
