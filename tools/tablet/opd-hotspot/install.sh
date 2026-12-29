#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# install.sh install <path of the built opd-hotspot> | remove | status      run on the tablet as root
# opd-hotspot is the hotspot of the control centre. After "install" it is off, with a name and a passphrase of its own making. "remove": hotspot off,
# program and settings (name, passphrase) gone. The driver needs kern.opd2515.hotspot; without it the switch says that the system is too old.
L=org.unixnu.opd-hotspot; P=/Library/LaunchDaemons/$L.plist; B=/usr/local/libexec/opd-hotspot; D=/var/db/opd-hotspot; S=/var/run/$L.sock
[ "$(id -u)" = 0 ] || { echo "needs root"; exit 1; }
end() {   # it takes the hotspot down first; launchctl does not always wait for that
    launchctl bootout system/$L 2> /dev/null
    n=0; while launchctl print system/$L > /dev/null 2>&1; do n=$((n + 1)); [ $n -le 25 ] || { echo "it does not end"; exit 1; }; sleep 1; done
}
case "$1" in
install)
    [ -x "$2" ] || { echo "no program at $2"; exit 1; }
    end
    mkdir -p /usr/local/libexec && install -m 755 -o root -g wheel "$2" $B || exit 1
    install -m 644 -o root -g wheel "$(dirname "$0")/$L.plist" $P && plutil -lint $P || exit 1
    launchctl enable system/$L; launchctl bootstrap system $P && sleep 1 && $B status;;
remove) end; rm -f $P $B $S; rm -rf $D; echo "removed";;
status) $B status; launchctl print system/$L 2> /dev/null | grep -E 'state =|pid =' | head -2; tail -12 /var/log/opd-hotspot.log 2> /dev/null;;
*) sed -n 3,5p "$0"; exit 2;;
esac
