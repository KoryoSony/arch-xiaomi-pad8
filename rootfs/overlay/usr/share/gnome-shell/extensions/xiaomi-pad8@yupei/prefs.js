// Preferences of the Xiaomi Pad 8 extension: the status LED (charging and
// boot light). Also opened by the "Status Light" app and quick settings.
import Adw from 'gi://Adw';
import Gdk from 'gi://Gdk';
import Gtk from 'gi://Gtk';

import {ExtensionPreferences} from 'resource:///org/gnome/Shell/Extensions/js/extensions/prefs.js';
import * as Led from './ledconf.js';

const STYLES = [['Breathing', 'breathe'], ['Steady', 'solid'], ['Off', 'off']];

function hex(rgba) {
    const h = v => Math.round(v * 255).toString(16).padStart(2, '0');
    return `#${h(rgba.red)}${h(rgba.green)}${h(rgba.blue)}`;
}

export default class XiaomiPad8Prefs extends ExtensionPreferences {
    fillPreferencesWindow(window) {
        const c = Led.load();
        const save = () => {
            if (!Led.save(c))
                window.add_toast(new Adw.Toast({title: 'Only administrators can change the status light'}));
        };

        const page = new Adw.PreferencesPage({title: 'Status Light', iconName: 'weather-clear-night-symbolic'});
        window.add(page);

        const charging = new Adw.PreferencesGroup({
            title: 'Charging',
            description: 'The light next to the front camera while the tablet is plugged in.',
        });
        page.add(charging);

        const style = new Adw.ComboRow({title: 'Light', model: Gtk.StringList.new(STYLES.map(s => s[0]))});
        style.selected = Math.max(0, STYLES.findIndex(s => s[1] === c.charging));
        charging.add(style);

        const preset = Led.COLORS.findIndex(x => x[1] === c.color);
        const colorNames = [...Led.COLORS.map(x => x[0]), 'Custom'];
        const color = new Adw.ComboRow({
            title: 'Colour',
            subtitle: 'Battery level: red when low, through yellow, to green when nearly full',
            model: Gtk.StringList.new(colorNames),
        });
        color.selected = preset >= 0 ? preset : colorNames.length - 1;
        charging.add(color);

        const custom = new Adw.ActionRow({title: 'Custom colour'});
        const rgba = new Gdk.RGBA();
        rgba.parse(c.color.startsWith('#') ? c.color : '#ffffff');
        const picker = new Gtk.ColorDialogButton({
            dialog: new Gtk.ColorDialog({withAlpha: false}), rgba, valign: Gtk.Align.CENTER,
        });
        custom.add_suffix(picker);
        custom.activatableWidget = picker;
        charging.add(custom);

        const speed = new Adw.SpinRow({
            title: 'Breathing speed', subtitle: 'Percent of normal',
            adjustment: new Gtk.Adjustment({lower: 25, upper: 400, stepIncrement: 25, value: c.speed}),
        });
        charging.add(speed);

        const full = new Adw.SwitchRow({title: 'Glow when fully charged', active: c.full === 'on'});
        charging.add(full);

        const general = new Adw.PreferencesGroup({title: 'Light'});
        page.add(general);
        const bright = new Adw.ActionRow({title: 'Brightness'});
        const scale = new Gtk.Scale({
            adjustment: new Gtk.Adjustment({lower: 1, upper: 100, stepIncrement: 1, value: c.brightness}),
            hexpand: true, drawValue: true, valuePos: Gtk.PositionType.RIGHT, digits: 0,
        });
        bright.add_suffix(scale);
        general.add(bright);
        const boot = new Adw.SwitchRow({
            title: 'Light while starting', subtitle: 'White breathing until the login screen; red is always shown if starting fails',
            active: c.boot === 'on',
        });
        general.add(boot);

        const sync = () => {
            const on = c.charging !== 'off';
            color.sensitive = on;
            custom.visible = color.selected === colorNames.length - 1;
            speed.sensitive = on && c.charging === 'breathe';
        };
        sync();

        style.connect('notify::selected', () => { c.charging = STYLES[style.selected][1]; sync(); save(); });
        color.connect('notify::selected', () => {
            c.color = color.selected < Led.COLORS.length ? Led.COLORS[color.selected][1] : hex(picker.rgba);
            sync();
            save();
        });
        picker.connect('notify::rgba', () => {
            if (color.selected === colorNames.length - 1) {
                c.color = hex(picker.rgba);
                save();
            }
        });
        speed.connect('notify::value', () => { c.speed = Math.round(speed.value); save(); });
        full.connect('notify::active', () => { c.full = full.active ? 'on' : 'off'; save(); });
        // Save once the slider rests, not on every step.
        let t = 0;
        scale.connect('value-changed', () => {
            c.brightness = Math.round(scale.get_value());
            if (t)
                clearTimeout(t);
            t = setTimeout(() => { t = 0; save(); }, 150);
        });
        boot.connect('notify::active', () => { c.boot = boot.active ? 'on' : 'off'; save(); });
    }
}
