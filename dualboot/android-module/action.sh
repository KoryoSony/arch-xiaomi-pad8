#!/system/bin/sh
# "Action" button in Magisk / KernelSU: restart into Linux (it lives in the
# recovery partition).
echo "Restarting into Linux..."
sleep 1
/system/bin/reboot recovery
