// The pen snap-on popup: a port of ~/pensnap (SnapService.java, the HyperOS
// module) with the same layout, timing and curves. A blurred white wave runs
// out from the top edge and a frosted squircle capsule springs in with the
// pen picture, battery and level. /usr/lib/yupei/focus-pen (system bus,
// org.yupei.FocusPen) reports the snap.
//
// Test: gdbus call --session -d org.gnome.Shell -o /org/yupei/FocusPenPopup \
//         -m org.yupei.FocusPenPopup.Show 80
import Clutter from 'gi://Clutter';
import Cogl from 'gi://Cogl';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Shell from 'gi://Shell';
import St from 'gi://St';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const BUS = 'org.yupei.FocusPen';
const PATH = '/org/yupei/FocusPen';
const TEST_XML = `<node><interface name="org.yupei.FocusPenPopup">
<method name="Show"><arg type="i" direction="in" name="level"/></method>
</interface></node>`;
const HOLD = 4000;
const STEPS = [5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 95, 100];
// res/interpolator/spring.xml, one value every 1/40 of the duration
const SPRING = [0, .1230, .2403, .3501, .4512, .5429, .6251, .6977, .7611, .8158, .8623,
    .9014, .9338, .9602, .9813, .9979, 1.0106, 1.0199, 1.0264, 1.0306, 1.0330, 1.0339,
    1.0337, 1.0326, 1.0309, 1.0288, 1.0263, 1.0238, 1.0212, 1.0187, 1.0162, 1.0139,
    1.0118, 1.0099, 1.0081, 1.0066, 1.0052, 1.0041, 1.0031, 1.0022, 1];

const clamp = v => Math.max(0, Math.min(1, v));
const smooth = t => .5 - Math.cos(Math.PI * clamp(t)) / 2;       // Android's default curve
const decelerate = t => 1 - Math.pow(1 - t, 2.6);                // DecelerateInterpolator(1.3)
const overshoot = t => (t - 1) * (t - 1) * (2 * (t - 1) + 1) + 1; // OvershootInterpolator(1)

function spring(t) {
    const at = clamp(t) * 40, i = Math.min(39, Math.floor(at));
    return SPRING[i] + (SPRING[i + 1] - SPRING[i]) * (at - i);
}

// PathInterpolator(0, 0, x2, 1)
function bezier(x2, t) {
    let lo = 0, hi = 1;
    for (let i = 0; i < 20; i++) {
        const u = (lo + hi) / 2;
        if (3 * (1 - u) * u * u * x2 + u * u * u < t)
            lo = u;
        else
            hi = u;
    }
    return 3 * (1 - lo) * lo * lo + lo * lo * lo;
}

// Signed distance to a box whose corners are superellipses (exponent 3.6):
// curvature eases in, no hard arc.
const SQUIRCLE = `
uniform vec2 size;
uniform vec2 box;
uniform vec2 centre;
uniform float radius;
uniform float sigma;
uniform float strength;
uniform vec4 tint;
float squircle(vec2 p) {
    vec2 q = max(abs(p) - (box * 0.5 - radius), 0.0) / radius;
    return (pow(pow(q.x, 3.6) + pow(q.y, 3.6), 1.0 / 3.6) - 1.0) * radius;
}
`;
const SHADERS = {
    // The blurred background, tinted and cut to the capsule.
    glass: `
        float a = clamp(0.5 - squircle(at - centre), 0.0, 1.0);
        cogl_color_out = vec4(mix(cogl_color_out.rgb, tint.rgb, tint.a) * a, a);`,
    // The capsule's shadow, with the inside left see-through.
    shadow: `
        float d = squircle(at - centre - vec2(0.0, strength));
        float a = 0.2 / (1.0 + exp(1.7 * d / sigma));
        a *= clamp(0.5 + squircle(at - centre), 0.0, 1.0);
        cogl_color_out = vec4(0.0, 0.0, 0.0, a);`,
    // The 45 px white ring blurred by about 20 px, computed per pixel.
    wave: `
        vec2 p = at - centre;
        float k0 = length(p / box);
        float k1 = length(p / (box * box));
        float d = k0 * (k0 - 1.0) / max(k1, 0.000001);
        cogl_color_out = vec4(strength * 0.74 * exp(-d * d / (2.0 * sigma * sigma)));`,
};

function shader(name) {
    const effect = Clutter.ShaderEffect.new_with_snippet(Cogl.Snippet.new(Cogl.SnippetHook.FRAGMENT,
        SQUIRCLE, `vec2 at = cogl_tex_coord_in[0].xy * size; ${SHADERS[name]}`));
    effect.set = values => {
        for (const [key, v] of Object.entries(values)) {
            const list = Array.isArray(v) ? v : [v];
            effect.set_uniform_float(key, list.length, list);
        }
        effect.queue_repaint();
    };
    return effect;
}

class Popup {
    constructor(dir, level, onClosed) {
        this._onClosed = onClosed;
        this._timelines = new Set();
        const mon = Main.layoutManager.primaryMonitor;
        const s = this._s = Math.max(mon.width, mon.height) / 2560;
        const cw = this._cw = Math.round(.2 * 1.1 * 2560 * s);
        const ch = this._ch = Math.round(cw * 154 / 574);
        const top = Math.round(45 * 2 * s);
        const left = Math.round((mon.width - cw) / 2);
        const dark = St.Settings.get().color_scheme === St.SystemColorScheme.PREFER_DARK;

        // Full-width strip under the capsule: the wave and the shadow.
        this._backdrop = new Clutter.Actor({
            x: mon.x, y: mon.y, width: mon.width, height: Math.round(520 * s),
            clip_to_allocation: true,
        });
        const strip = [mon.width, Math.round(520 * s)];
        this._wave = this._painted(strip, shader('wave'));
        this._backdrop.add_child(this._wave);

        const pad = Math.round(110 * s), sw = cw + 2 * pad, sh = ch + 2 * pad;
        this._shadow = this._painted([sw, sh], shader('shadow'));
        this._shadow.set_position(left - pad, top - pad);
        this._shadow.opacity = 0;
        this._shadow.shader.set({
            size: [sw, sh], box: [cw, ch], centre: [sw / 2, sh / 2], radius: cw * 72 / 574,
            sigma: 66 * s * .577 + .5, strength: 10 * s,
        });
        this._backdrop.add_child(this._shadow);

        // The capsule takes touches (to be swiped away); nothing around it does.
        this._home = [mon.x + left, mon.y + top];
        this._capsule = new Clutter.Actor({
            x: this._home[0], y: this._home[1], width: cw, height: ch,
            reactive: true, opacity: 0,
        });
        this._capsule.set_pivot_point(.5, .5);
        this._capsule.add_child(this._glass(dark));
        this._content(dir, level, dark);

        Main.layoutManager.addTopChrome(this._backdrop);
        Main.layoutManager.addTopChrome(this._capsule);
        this._capsule.connect('event', (_a, e) => this._onEvent(e));

        this._animate(1000, t => {
            const p = Math.max(bezier(.2, t), .01);
            this._wave.shader.set({
                size: strip, centre: [mon.width / 2, 0], box: [p * 578 * s, p * 338 * s],
                sigma: 24 * s, strength: 1 - bezier(.67, t),
            });
        }, () => this._wave.hide());
        // res/anim/snap_in.xml
        this._animate(500, t => {
            const v = spring(t);
            this._capsule.opacity = 255 * smooth(t * 500 / 150);
            this._capsule.set_scale(.8 + .2 * v, .8 + .2 * v);
            this._capsule.translation_y = -.4 * ch * (1 - v);
            this._shadow.opacity = 255 * smooth((t * 500 - 150) / 250);
        });
        this._closeAfter(HOLD);
    }

    // An actor whose pixels all come from the shader.
    _painted([width, height], effect) {
        const actor = new Clutter.Actor({width, height});
        actor.set_background_color(new Cogl.Color({red: 0, green: 0, blue: 0, alpha: 255}));
        actor.shader = effect;
        actor.add_effect(effect);
        return actor;
    }

    // What is behind the capsule, live and blurred by 60 px.
    _glass(dark) {
        const [x, y] = this._home;
        const size = {width: this._cw, height: this._ch};
        const behind = new Clutter.Actor({...size, clip_to_allocation: true});
        const {overviewGroup, screenShieldGroup, panelBox} = Main.layoutManager;
        const layers = Main.sessionMode.isLocked ? [screenShieldGroup]
            : [Main.overview.visible ? overviewGroup : global.window_group, panelBox];
        for (const source of layers) {
            const [sx, sy] = source.get_transformed_position();
            behind.add_child(new Clutter.Clone({source, x: sx - x, y: sy - y}));
        }
        behind.add_effect(new Shell.BlurEffect({
            mode: Shell.BlurMode.ACTOR, radius: Math.round(60 * this._s), brightness: 1,
        }));
        const glass = new Clutter.Actor({...size, clip_to_allocation: true});
        glass.add_child(behind);
        const effect = shader('glass');
        effect.set({
            size: [this._cw, this._ch], box: [this._cw, this._ch],
            centre: [this._cw / 2, this._ch / 2], radius: this._cw * 72 / 574,
            tint: dark ? [30 / 255, 31 / 255, 35 / 255, 165 / 255]
                : [242 / 255, 243 / 255, 246 / 255, 180 / 255],
        });
        glass.add_effect(effect);
        return glass;
    }

    // Pen picture, battery icon and level, laid out on a 574 x 154 grid.
    _content(dir, level, dark) {
        this._dir = dir;
        this._dark = dark;
        const k = this._k = this._cw / 574;
        const pw = 574 * .92, ph = pw * 70 / 1287;
        const slot = 574 * .95 * 200 / 1368, rowH = 45 * 563 / 512 * 574 / 563;
        const top = (154 - slot - rowH) / 2;
        this._capsule.add_child(this._picture('pen.png', (574 - pw) / 2, top + (slot - ph) / 2, pw, ph,
            `-st-background-image-shadow: 0 ${4 * k}px ${5 * k}px rgba(0,0,0,0.25);`));
        this._rowY = top + slot + rowH / 2;
        this._label = new St.Label({
            style: `font-family: "HarmonyOS Sans", sans-serif; font-weight: 500;
                font-size: ${30 * 574 / 512 * k}px; color: ${dark ? 'rgba(255,255,255,0.86)' : '#182431'};`,
        });
        this._capsule.add_child(this._label);
        this.setLevel(level);
    }

    _picture(file, x, y, w, h, style = '') {
        const k = this._k;
        return new St.Widget({
            x: x * k, y: y * k, width: w * k, height: h * k,
            style: `background-image: url("file://${this._dir}/assets/${file}");
                background-size: ${w * k}px ${h * k}px; ${style}`,
        });
    }

    setLevel(level) {
        level = Math.max(0, Math.min(100, level));
        const step = STEPS.filter(v => level >= v).pop() ?? STEPS[0];
        const iw = 574 * 63 / 512 * .85, ih = iw * 45 / 63, gap = 574 * 9 / 512;
        this._label.text = `${level}%`;
        const [, tw] = this._label.get_preferred_width(-1);
        const [, th] = this._label.get_preferred_height(-1);
        const x = (574 - iw - gap - tw / this._k) / 2;
        this._battery?.destroy();
        this._battery = this._picture(`bat${step}${this._dark ? 'd' : 'l'}.png`, x, this._rowY - ih / 2, iw, ih);
        this._capsule.add_child(this._battery);
        this._label.set_position((x + iw + gap) * this._k, this._rowY * this._k - th / 2);
    }

    // Own timelines: the module's timing must not follow the shell's speed-up.
    _animate(duration, frame, done) {
        const t = new Clutter.Timeline({actor: this._capsule, duration});
        t.connect('new-frame', () => frame(t.get_progress()));
        t.connect('stopped', (_t, finished) => {
            this._timelines.delete(t);
            if (finished) {
                frame(1);
                done?.();
            }
        });
        this._timelines.add(t);
        frame(0);
        t.start();
        return t;
    }

    _closeAfter(ms) {
        this._cancelClose();
        this._timer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, ms, () => {
            this._timer = 0;
            this.close();
            return GLib.SOURCE_REMOVE;
        });
    }

    _cancelClose() {
        if (this._timer)
            GLib.source_remove(this._timer);
        this._timer = 0;
    }

    _stopAnimations() {
        for (const t of [...this._timelines])
            t.stop();
        this._wave.hide();
    }

    // res/anim/snap_out.xml
    close() {
        this._cancelClose();
        this._stopAnimations();
        this._capsule.reactive = false;
        const {opacity, scale_x: scale, translation_y: ty} = this._capsule;
        const shadow = this._shadow.opacity;
        this._animate(300, t => {
            const v = smooth(t);
            this._capsule.opacity = opacity * (1 - v);
            this._capsule.set_scale(scale + (.8 - scale) * v, scale + (.8 - scale) * v);
            this._capsule.translation_y = ty - .4 * this._ch * v;
            this._shadow.opacity = shadow * (1 - v);
        }, () => this.destroy());
    }

    _move(x, y) {
        this._drag = [x, y];
        this._capsule.translation_x = this._shadow.translation_x = x;
        this._capsule.translation_y = this._shadow.translation_y = y;
    }

    // Follows the finger; a swipe or flick up, left or right throws it on.
    _onEvent(event) {
        const type = event.type();
        const begin = type === Clutter.EventType.TOUCH_BEGIN || type === Clutter.EventType.BUTTON_PRESS;
        const move = type === Clutter.EventType.TOUCH_UPDATE || type === Clutter.EventType.MOTION;
        const end = type === Clutter.EventType.TOUCH_END || type === Clutter.EventType.TOUCH_CANCEL ||
            type === Clutter.EventType.BUTTON_RELEASE;
        if (!begin && !(this._from && (move || end)))
            return Clutter.EVENT_PROPAGATE;
        const [px, py] = event.get_coords();
        const time = event.get_time();
        if (begin) {
            this._cancelClose();                         // stays while held
            this._stopAnimations();
            this._capsule.opacity = this._shadow.opacity = 255;
            this._capsule.set_scale(1, 1);
            const [x, y] = this._drag ?? [0, 0];
            this._from = [px - x, py - y];               // catch it where it is
            this._trace = [];
        }
        const dx = px - this._from[0], dy = py - this._from[1];
        this._trace.push([time, px, py]);
        this._trace = this._trace.filter(p => time - p[0] <= 100);
        if (move)
            this._move(dx, dy > 0 ? dy * .25 : dy);      // resists being pulled down
        if (end)
            this._release();
        return Clutter.EVENT_STOP;
    }

    _release() {
        const [t0, x0, y0] = this._trace[0], [t1, x1, y1] = this._trace.at(-1);
        const dt = Math.max(t1 - t0, 1) / 1000;
        const vx = (x1 - x0) / dt, vy = (y1 - y0) / dt;
        this._from = null;
        const [x, y] = this._drag ?? [0, 0];
        const flick = 500 * this._s, far = 80 * this._s;
        const sideways = Math.abs(x) > Math.abs(y);
        const away = sideways ? Math.abs(x) > far || Math.abs(vx) > flick && vx * x > 0
            : y < 0 && (-y > far / 2 || vy < -flick);
        const toX = away && sideways ? x + Math.sign(x) * this._cw * .8 : 0;
        const toY = away && !sideways ? y - this._ch * 1.3 : 0;
        const speed = Math.abs(sideways ? vx : vy);
        const distance = Math.abs(sideways ? toX - x : toY - y);
        const ms = away ? Math.max(130, Math.min(260, 2000 * distance / Math.max(speed, 1))) : 320;
        this._animate(Math.round(ms), t => {
            const f = (away ? decelerate : overshoot)(t);
            this._move(x + (toX - x) * f, y + (toY - y) * f);
            if (away)
                this._capsule.opacity = this._shadow.opacity = 255 * (1 - t);
        }, () => away ? this.destroy() : this._closeAfter(2000));
    }

    destroy() {
        if (!this._capsule)
            return;
        this._cancelClose();
        this._stopAnimations();
        this._capsule.destroy();
        this._backdrop.destroy();
        this._capsule = null;
        this._onClosed();
    }
}

export default class FocusPenExtension extends Extension {
    enable() {
        this._subs = [
            Gio.DBus.system.signal_subscribe(BUS, BUS, 'Snapped', PATH, null, Gio.DBusSignalFlags.NONE,
                (_c, _s, _p, _i, _n, args) => this._show(args.deepUnpack()[0])),
            Gio.DBus.system.signal_subscribe(BUS, 'org.freedesktop.DBus.Properties', 'PropertiesChanged',
                PATH, null, Gio.DBusSignalFlags.NONE, (_c, _s, _p, _i, _n, args) => {
                    const {Battery: level, AirMouse: air} = args.recursiveUnpack()[1];
                    if (air !== undefined)
                        this._setAirMouse(air);
                    if (level !== undefined)
                        this._popup?.setLevel(level);        // already up: just correct it
                }),
        ];
        // In drawing apps the pen tip draws; elsewhere yupei-touchd makes it a finger.
        this._focusId = global.display.connect('notify::focus-window', () => this._penMode());
        this._penMode();
        this._test = Gio.DBusExportedObject.wrapJSObject(TEST_XML, {Show: level => this._show(level)});
        this._test.export(Gio.DBus.session, '/org/yupei/FocusPenPopup');
    }

    _show(level) {
        this._popup?.destroy();                              // every snap replays it
        const popup = new Popup(this.path, level, () => {
            if (this._popup === popup)
                this._popup = null;
        });
        this._popup = popup;
    }

    // Waving the pointer into the hot corner opened the overview, and with a
    // finger on the glass that aborts mutter 51.1 (clutter_sprite_notify_grab).
    _setAirMouse(on) {
        this._air = on;
        if (on)
            Main.layoutManager.hotCorners.forEach(corner => corner?.setBarrierSize(0));
        else
            Main.layoutManager._updateHotCorners();
    }

    _penMode() {
        const app = global.display.focus_window?.get_wm_class() ?? '';
        const mode = /rnote|xournal|krita|gimp|inkscape|mypaint/i.test(app) ? 'draw' : 'finger';
        GLib.file_set_contents(`${GLib.get_user_runtime_dir()}/yupei-pen-mode`, mode);
    }

    disable() {
        global.display.disconnect(this._focusId);
        if (this._air)
            this._setAirMouse(false);
        // Also runs on the lock screen only when the extension is turned off:
        // "unlock-dialog" keeps it on there, so a snap shows while locked too.
        this._subs.forEach(id => Gio.DBus.system.signal_unsubscribe(id));
        this._subs = null;
        this._test.unexport();
        this._test = null;
        this._popup?.destroy();
        this._popup = null;
    }
}
