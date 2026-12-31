#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Starts the control centre (gestures, on-screen keyboard) and the pen helper as soon as the desktop is there. Both are login agents, and
# launchd holds those back until loginwindow has reopened the last session's windows, about 15 s later. A start by name is not held back,
# and does nothing to an agent that runs already.
start_agents() {
    found=1
    for a in opd-touch-ui opd-pen-bridge; do
        /bin/launchctl print "gui/$1/org.unixnu.$a" >/dev/null 2>&1 || continue   # not installed, or not loaded yet
        /bin/launchctl kickstart "gui/$1/org.unixnu.$a"
        rc=$?
        echo "$(/bin/date '+%m-%d %T') $a: $rc"
        found=0
    done
    return $found
}

n=0
while [ $n -lt 240 ]; do
    u=$(/usr/bin/stat -f %u /dev/console 2>/dev/null)
    if [ -n "$u" ] && [ "$u" != 0 ] && start_agents "$u"; then
        /bin/sleep 1
        start_agents "$u"   # the other one, if it was loaded a moment later
        exit 0
    fi
    n=$((n + 1))
    /bin/sleep 0.25
done
echo "$(/bin/date '+%m-%d %T') no desktop with one of the two agents within a minute"
