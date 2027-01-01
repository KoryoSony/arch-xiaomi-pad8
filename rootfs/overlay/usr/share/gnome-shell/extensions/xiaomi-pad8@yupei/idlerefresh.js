// Idle refresh rate for the built-in panel, like phones do. The panel draws
// ~1.1 W more at 144 Hz than at 60 Hz even when nothing on screen changes
// (measured 2026-12-03). After IDLE_MS without input it switches to the
// panel's 60 Hz mode; the first touch, key or pointer event switches back to
// the rate the user picked. The panel changes rate seamlessly (DSI dynamic
// fps by vertical porch), so neither switch is visible.
// The switch is a temporary monitor configuration: monitors.xml and the
// Settings choice are never changed. If the rate was changed meanwhile (in
// Settings or a new monitor configuration), this keeps out of the way.
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const IDLE_MS = 3000;
const IDLE_HZ = 60;
const BUILTIN = /^DSI-/;
const IFACE = 'org.gnome.Mutter.DisplayConfig';
const PATH = '/org/gnome/Mutter/DisplayConfig';
const METHOD_TEMPORARY = 1;

export class IdleRefresh {
    constructor() {
        this._monitor = global.backend.get_core_idle_monitor();
        this._idleId = this._monitor.add_idle_watch(IDLE_MS, () => this._onIdle());
        this._activeId = 0;
        this._high = null;      // mode id to go back to
        this._low = null;       // mode id we switched to
        this._busy = false;
        this._cancel = new Gio.Cancellable();
        // Locking counts as activity for us: back to full rate at once.
        Main.sessionMode.connectObject('updated', () => {
            if (Main.sessionMode.isLocked)
                this._restore().catch(() => {});
        }, this);
    }

    _call(method, params, type) {
        return new Promise((resolve, reject) => {
            Gio.DBus.session.call(IFACE, PATH, IFACE, method, params,
                type ? new GLib.VariantType(type) : null, Gio.DBusCallFlags.NONE, 2000,
                this._cancel, (conn, res) => {
                    try {
                        resolve(conn.call_finish(res));
                    } catch (e) {
                        reject(e);
                    }
                });
        });
    }

    // Current state: the built-in monitor's current mode, the modes it has
    // and everything needed to re-apply the same layout with another mode.
    async _state() {
        const reply = await this._call('GetCurrentState', null,
            '(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})');
        const [serial, monitors, logical, props] = reply.deepUnpack();
        const current = new Map();
        let builtin = null;
        for (const [spec, modes] of monitors) {
            const cur = modes.find(m => m[6]['is-current']?.deepUnpack());
            if (cur)
                current.set(spec[0], cur[0]);
            if (BUILTIN.test(spec[0]) && cur)
                builtin = {connector: spec[0], modes, cur};
        }
        return {serial, logical, props, current, builtin};
    }

    async _apply(state, connector, modeId) {
        const lms = state.logical.map(([x, y, scale, transform, primary, mons]) =>
            [x, y, scale, transform, primary,
                mons.map(([conn]) => [conn, conn === connector ? modeId : state.current.get(conn), {}])]);
        const props = {};
        const layout = state.props['layout-mode'];
        if (layout)
            props['layout-mode'] = layout;
        await this._call('ApplyMonitorsConfig', new GLib.Variant('(uua(iiduba(ssa{sv}))a{sv})',
            [state.serial, METHOD_TEMPORARY, lms, props]), null);
    }

    async _onIdle() {
        // Not on the lock screen: the unlock swipe must start at full rate.
        if (this._busy || this._high || Main.sessionMode.isLocked)
            return;
        this._busy = true;
        try {
            const s = await this._state();
            const b = s.builtin;
            if (b && b.cur[3] > IDLE_HZ + 1) {
                const low = b.modes.find(m => m[1] === b.cur[1] && m[2] === b.cur[2] &&
                    Math.abs(m[3] - IDLE_HZ) < 1);
                if (low) {
                    await this._apply(s, b.connector, low[0]);
                    this._high = b.cur[0];
                    this._low = low[0];
                }
            }
        } catch (e) {
            if (!e.matches?.(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                console.log(`xiaomi-pad8: idle refresh: ${e.message}`);
        } finally {
            this._busy = false;
        }
        if (this._high && !this._activeId)
            this._activeId = this._monitor.add_user_active_watch(() => this._onActive());
    }

    async _onActive() {
        this._activeId = 0;
        await this._restore();
    }

    // Back to the user's rate. On failure (e.g. a lock or screen blank in
    // the middle) the switch is kept on record and retried on the next
    // activity: forgetting it left the panel stuck at 60 Hz (2026-12-03).
    async _restore() {
        const high = this._high;
        if (!high)
            return;
        try {
            const s = await this._state();
            const b = s.builtin;
            // Only undo our own switch.
            if (b && b.cur[0] === this._low && b.modes.some(m => m[0] === high))
                await this._apply(s, b.connector, high);
            this._high = null;
        } catch (e) {
            if (e.matches?.(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                return;
            console.log(`xiaomi-pad8: idle refresh: ${e.message}, retrying on next input`);
            if (!this._activeId && this._idleId)
                this._activeId = this._monitor.add_user_active_watch(() => this._onActive());
        }
    }

    // Disabled (e.g. while the screen is locked): go back to the user's
    // rate first, or the next enable() would not know it.
    destroy() {
        Main.sessionMode.disconnectObject(this);
        if (this._idleId)
            this._monitor.remove_watch(this._idleId);
        if (this._activeId)
            this._monitor.remove_watch(this._activeId);
        this._idleId = this._activeId = 0;
        this._restore().finally(() => this._cancel.cancel());
    }
}
