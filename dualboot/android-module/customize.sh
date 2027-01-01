# Magisk / KernelSU installer hook.
[ -s "$MODPATH/recovery.img" ] || abort "! recovery.img missing from the module zip"
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/system/bin/boot-linux" 0 0 0755
ui_print "- Linux dual boot: use the module's Action button to restart into Linux."
