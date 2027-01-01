// Quick settings for the Xiaomi Pad 8 (yupei): flashlight, automatic
// brightness (gsd-power's ambient light sensor setting), temperatures and,
// on a dual-boot install, "Restart to HyperOS".
import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import St from 'gi://St';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Dialog from 'resource:///org/gnome/shell/ui/dialog.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as ModalDialog from 'resource:///org/gnome/shell/ui/modalDialog.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import {QuickMenuToggle, QuickToggle, SystemIndicator} from 'resource:///org/gnome/shell/ui/quickSettings.js';
import * as Led from './ledconf.js';

const LEDS = '/sys/class/leds';
// Both flashlight diodes: their currents (mA, max 400) and the switch that
// drives them together (/etc/udev/rules.d/70-yupei-flashlight.rules makes
// these writable).
const TORCH_MA = 150;
const TORCHES = ['led:torch_0', 'led:torch_1'];
const TORCH_SWITCH = 'led:switch_2';

function readText(path) {
    try {
        const [, bytes] = GLib.file_get_contents(path);
        return new TextDecoder().decode(bytes).trim();
    } catch {
        return null;
    }
}

// A plain in-place write (sysfs attributes can't be replaced or created).
function writeText(path, text) {
    try {
        const io = Gio.File.new_for_path(path).open_readwrite(null);
        io.get_output_stream().write_all(new TextEncoder().encode(text), null);
        io.close(null);
        return true;
    } catch (e) {
        logError(e, `xiaomi-pad8: writing ${path}`);
        return false;
    }
}

const FlashlightToggle = GObject.registerClass(
class FlashlightToggle extends QuickToggle {
    _init() {
        super._init({title: 'Flashlight', iconName: 'media-flash-symbolic', toggleMode: true});
        this.sync();
        this.connect('clicked', () => this._set(this.checked));
    }

    sync() {
        this.checked = readText(`${LEDS}/${TORCH_SWITCH}/brightness`) === '1';
    }

    _set(on) {
        if (on) {
            for (const t of TORCHES)
                writeText(`${LEDS}/${t}/brightness`, `${TORCH_MA}`);
            writeText(`${LEDS}/${TORCH_SWITCH}/brightness`, '1');
        } else {
            writeText(`${LEDS}/${TORCH_SWITCH}/brightness`, '0');
            for (const t of TORCHES)
                writeText(`${LEDS}/${t}/brightness`, '0');
        }
        this.sync();
    }

    destroy() {
        if (this.checked)
            this._set(false);
        super.destroy();
    }
});

const AutoBrightnessToggle = GObject.registerClass(
class AutoBrightnessToggle extends QuickToggle {
    _init() {
        super._init({title: 'Auto Brightness', iconName: 'display-brightness-symbolic', toggleMode: true});
        this._settings = new Gio.Settings({schema_id: 'org.gnome.settings-daemon.plugins.power'});
        this._settings.bind('ambient-enabled', this, 'checked', Gio.SettingsBindFlags.DEFAULT);
    }
});

// name, thermal zone type prefix (hottest match wins)
const SENSORS = [
    ['CPU', 'cpu-'],
    ['GPU', 'gpu-'],
    ['Battery', 'battery'],
    ['Charger', 'charger_therm'],
    ['Display', 'display_therm'],
    ['Case', 'quiet_therm'],
];

const TemperatureToggle = GObject.registerClass(
class TemperatureToggle extends QuickMenuToggle {
    _init(extensionPath) {
        const gicon = Gio.icon_new_for_string(`${extensionPath}/icons/thermometer-symbolic.svg`);
        super._init({title: 'Temperature', gicon, toggleMode: false});
        this.menu.setHeader(gicon, 'Temperatures');
        this._zones = this._findZones();
        this._items = SENSORS.filter(([, prefix]) => this._zones[prefix].length).map(([name, prefix]) => {
            const item = new PopupMenu.PopupMenuItem(name, {reactive: false});
            item._value = new St.Label({text: '', x_expand: true, x_align: Clutter.ActorAlign.END});
            item.add_child(item._value);
            this.menu.addMenuItem(item);
            return [item, prefix];
        });
        this.connect('clicked', () => this.menu.open());
        this.update();
    }

    _findZones() {
        const zones = Object.fromEntries(SENSORS.map(([, p]) => [p, []]));
        const dir = Gio.File.new_for_path('/sys/class/thermal');
        try {
            const e = dir.enumerate_children('standard::name', Gio.FileQueryInfoFlags.NONE, null);
            let info;
            while ((info = e.next_file(null))) {
                const n = info.get_name();
                if (!n.startsWith('thermal_zone'))
                    continue;
                const type = readText(`/sys/class/thermal/${n}/type`) ?? '';
                for (const [, prefix] of SENSORS) {
                    if (type === prefix || (prefix.endsWith('-') && type.startsWith(prefix)))
                        zones[prefix].push(`/sys/class/thermal/${n}/temp`);
                }
            }
        } catch (e) {
            logError(e, 'xiaomi-pad8: thermal zones');
        }
        return zones;
    }

    _read(prefix) {
        let best = null;
        for (const p of this._zones[prefix]) {
            const v = parseInt(readText(p) ?? '', 10);
            if (!isNaN(v) && v > -40000 && v < 150000 && (best === null || v > best))
                best = v;
        }
        return best === null ? null : best / 1000;
    }

    update() {
        const cpu = this._read('cpu-');
        this.subtitle = cpu === null ? '' : `CPU ${cpu.toFixed(0)} °C`;
        for (const [item, prefix] of this._items) {
            const t = this._read(prefix);
            item._value.text = t === null ? '–' : `${t.toFixed(1)} °C`;
        }
    }
});

// Status light (the RGB LED by the front camera): on/off for the charging
// light, its style and colour; everything else in the preferences.
const StatusLightToggle = GObject.registerClass(
class StatusLightToggle extends QuickMenuToggle {
    _init(extension) {
        super._init({title: 'Status Light', iconName: 'weather-clear-night-symbolic', toggleMode: true});
        this.menu.setHeader('weather-clear-night-symbolic', 'Status Light', 'While charging');
        this._styles = [['Breathing', 'breathe'], ['Steady', 'solid']].map(([label, v]) => {
            const item = new PopupMenu.PopupMenuItem(label);
            item.connect('activate', () => this._change({charging: v}));
            this.menu.addMenuItem(item);
            return [item, v];
        });
        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());
        this._colors = Led.COLORS.filter(([, v]) => ['battery', '#ffccb3', '#00c000', '#0000ff', '#8000ff'].includes(v))
            .map(([label, v]) => {
                const item = new PopupMenu.PopupMenuItem(label);
                item.connect('activate', () => this._change({color: v}));
                this.menu.addMenuItem(item);
                return [item, v];
            });
        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());
        this.menu.addAction('Status Light Settings', () => {
            Main.panel.closeQuickSettings();
            extension.openPreferences();
        });
        this._last = 'breathe';
        this.connect('clicked', () => this._change({charging: this.checked ? this._last : 'off'}));
        this._monitor = Gio.File.new_for_path(Led.CONF).monitor_file(Gio.FileMonitorFlags.WATCH_MOVES, null);
        this._monitor.connect('changed', () => this.sync());
        this.sync();
    }

    _change(diff) {
        const c = {...Led.load(), ...diff};
        if (c.charging !== 'off')
            this._last = c.charging;
        if (!Led.save(c))
            Main.notify('Status Light', 'Only administrators can change the status light');
        this.sync();
    }

    sync() {
        const c = Led.load();
        if (c.charging !== 'off')
            this._last = c.charging;
        this.checked = c.charging !== 'off';
        this.subtitle = this.checked ? (c.charging === 'solid' ? 'Steady' : 'Breathing') : 'Off';
        for (const [item, v] of this._styles)
            item.setOrnament(c.charging === v ? PopupMenu.Ornament.CHECK : PopupMenu.Ornament.NONE);
        for (const [item, v] of this._colors)
            item.setOrnament(c.color === v ? PopupMenu.Ornament.CHECK : PopupMenu.Ornament.NONE);
    }

    destroy() {
        this._monitor?.cancel();
        this._monitor = null;
        super.destroy();
    }
});

// Dual boot (Linux started from the recovery partition): restart into
// HyperOS through yupei-reboot-android.service (allowed for the active user
// by /etc/polkit-1/rules.d/50-yupei-reboot-android.rules). GNOME's own
// Restart comes back to Linux.
const DUALBOOT = (readText('/proc/cmdline') ?? '').split(/\s+/).includes('yupei.dualboot') ||
    GLib.file_test('/dev/.yupei-initramfs/dualboot', GLib.FileTest.EXISTS);

const RebootAndroidDialog = GObject.registerClass(
class RebootAndroidDialog extends ModalDialog.ModalDialog {
    _init() {
        super._init({styleClass: 'end-session-dialog'});
        this.contentLayout.add_child(new Dialog.MessageDialogContent({
            title: 'Restart to HyperOS?',
            description: 'Unsaved work is lost. To come back to Linux, restart HyperOS while holding Volume Up, or switch the tablet on with Power + Volume Up.',
        }));
        this.addButton({label: 'Cancel', action: () => this.close(), key: Clutter.KEY_Escape});
        this.addButton({label: 'Restart', action: () => this._reboot(), default: true});
    }

    _reboot() {
        this.close();
        try {
            Gio.Subprocess.new(['systemctl', 'start', '--no-block', 'yupei-reboot-android.service'],
                Gio.SubprocessFlags.NONE);
        } catch (e) {
            logError(e, 'xiaomi-pad8: restart to HyperOS');
        }
    }
});

const RebootAndroidToggle = GObject.registerClass(
class RebootAndroidToggle extends QuickToggle {
    _init() {
        super._init({title: 'HyperOS', subtitle: 'Restart to', iconName: 'system-reboot-symbolic', toggleMode: false});
        this.connect('clicked', () => {
            Main.panel.closeQuickSettings();
            new RebootAndroidDialog().open();
        });
    }
});

const Indicator = GObject.registerClass(
class Indicator extends SystemIndicator {
    _init(extension) {
        super._init();
        this._flash = new FlashlightToggle();
        this._temps = new TemperatureToggle(extension.path);
        this.quickSettingsItems.push(this._flash, new AutoBrightnessToggle(), this._temps,
            new StatusLightToggle(extension));
        if (DUALBOOT)
            this.quickSettingsItems.push(new RebootAndroidToggle());
    }

    // While the quick settings are open: keep the readings fresh.
    refresh(open) {
        if (this._timer) {
            GLib.source_remove(this._timer);
            this._timer = 0;
        }
        if (!open)
            return;
        this._flash.sync();
        this._temps.update();
        this._timer = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 2, () => {
            this._temps.update();
            return GLib.SOURCE_CONTINUE;
        });
    }

    destroy() {
        this.refresh(false);
        this.quickSettingsItems.forEach(i => i.destroy());
        super.destroy();
    }
});

// Animations at 0.8x their stock duration: GNOME's timings are tuned for
// mice and slower GPUs; on a 144 Hz touch screen they feel sluggish.
const ANIMATION_SPEED = 0.8;

export default class XiaomiPad8Extension extends Extension {
    enable() {
        this._slowDown = St.Settings.get().slow_down_factor;
        St.Settings.get().slow_down_factor = ANIMATION_SPEED;
        this._indicator = new Indicator(this);
        const qs = Main.panel.statusArea.quickSettings;
        qs.addExternalIndicator(this._indicator);
        this._menuId = qs.menu.connect('open-state-changed', (m, open) => this._indicator.refresh(open));
        // No idle refresh switch (idlerefresh.js): each 144<->60 Hz change is
        // a full monitor reconfiguration (monitors-changed, shell relayout),
        // so the first touch after every pause stalled and taps got lost
        // (user, 2026-12-03). Needs a seamless rate change inside mutter.
    }

    disable() {
        this._idleRefresh?.destroy();
        this._idleRefresh = null;
        St.Settings.get().slow_down_factor = this._slowDown ?? 1;
        Main.panel.statusArea.quickSettings.menu.disconnect(this._menuId);
        this._indicator.destroy();
        this._indicator = null;
    }
}
