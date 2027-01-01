package org.yupei.bootlinux;

import android.app.AlertDialog;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;
import android.widget.Toast;

/**
 * Quick settings tile "Arch Linux": restarts the tablet into Linux, which
 * lives in the recovery partition (dual boot, see dualboot/PLAN.md). Needs
 * root (Magisk / KernelSU) for "reboot recovery"; without root it explains
 * the key combination instead.
 */
public class LinuxTile extends TileService {
    @Override
    public void onStartListening() {
        Tile t = getQsTile();
        if (t == null) return;
        t.setState(Tile.STATE_INACTIVE);
        t.setSubtitle("Restart to");
        t.updateTile();
    }

    @Override
    public void onClick() {
        AlertDialog d = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Restart to Arch Linux?")
            .setMessage("Unsaved work in apps is lost. In Linux, quick settings has \"Restart to HyperOS\".")
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton("Restart", (dlg, w) -> reboot())
            .create();
        showDialog(d);
    }

    private void reboot() {
        try {
            Process p = Runtime.getRuntime().exec(new String[] {"su", "-c", "/system/bin/reboot recovery"});
            if (p.waitFor() == 0) return;
        } catch (Exception ignored) {
        }
        Toast.makeText(this, "Needs root (Magisk or KernelSU). Without it: switch off, then hold Power + Volume Up.",
            Toast.LENGTH_LONG).show();
    }
}
