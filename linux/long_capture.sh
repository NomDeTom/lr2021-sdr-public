#!/bin/sh
# Quiet-mode long capture for a Linux SPI host.
#
# Stops cron and the maintenance timers, puts the SPI/DMA IRQ on the reader's
# core and the SD/USB IRQs off it, streams the capture with the O_DIRECT writer
# and a zero-filling drop log, and restores everything on exit. The IRQ numbers
# and timer names are host-specific; override TIMERS and IRQ_LIST as needed.
#
# Usage: long_capture.sh NAME SECONDS [SECONDS ...]
# Output: ${CAPTURE_DIR:-$HOME/captures}/NAME/NAME-S.wav, .log and .drops.jsonl.
set -u
NAME=${1:-cap}
shift || true
if [ "$#" -lt 1 ]; then
    echo "usage: $0 NAME SECONDS [SECONDS ...]" >&2
    exit 2
fi
D=${CAPTURE_DIR:-$HOME/captures}/$NAME
mkdir -p "$D" || exit 1
T=${LR2021_TOOL:-$(cd -P -- "$(dirname -- "$0")/.." && pwd)/build-linux/lr2021_spi_capture}
TIMERS=${TIMERS:-"fake-hwclock-save.timer systemd-tmpfiles-clean.timer apt-daily.timer apt-daily-upgrade.timer dpkg-db-backup.timer logrotate.timer man-db.timer e2scrub_all.timer fstrim.timer"}
IRQ_LIST=${IRQ_LIST:-"56 61 65 73"}
READER_CPU=${READER_CPU:-2}

cron_was=$(systemctl is-active cron 2>/dev/null || true)
: > "$D/timers.was"
for t in $TIMERS; do
    systemctl is-active --quiet "$t" && echo "$t" >> "$D/timers.was"
done
for i in $IRQ_LIST; do
    cat /proc/irq/$i/smp_affinity > "$D/irq$i.was" 2>/dev/null
done

cleanup() {
    for i in $IRQ_LIST; do
        [ -f "$D/irq$i.was" ] && cat "$D/irq$i.was" > /proc/irq/$i/smp_affinity 2>/dev/null
    done
    [ "$cron_was" = active ] && systemctl start cron
    while read -r t; do systemctl start "$t"; done < "$D/timers.was"
}
trap cleanup EXIT INT TERM

systemctl stop cron
while read -r t; do systemctl stop "$t"; done < "$D/timers.was"
# Reader IRQ on the reader CPU; the remaining IRQs on CPUs 0 and 1.
echo $((1 << READER_CPU)) > /proc/irq/${IRQ_LIST%% *}/smp_affinity 2>/dev/null
echo 3 > /proc/irq/${IRQ_LIST##* }/smp_affinity 2>/dev/null

sleep 5
date -u +%FT%TZ > "$D/start"
for s in "$@"; do
    n="$NAME-$s"
    sh -c "echo \$\$ > /sys/fs/cgroup/cgroup.procs; exec $T \
        --mode fixed --route source2 --bw 62500 --gain 10 --hz 16000000 --fast-hz 0 \
        --chunk 512 --seconds $s --odirect --mlock --no-flags --no-control \
        --resync-ms 200 --cpu $READER_CPU --nice -20 --fifo 50 --rfsw '5:6:2,6:4,8:6' \
        --track-drops 100 --drop-log $D/$n.drops.jsonl --save $D/$n.wav \
        > $D/$n.log 2>&1"
    echo "$n rc=$?" >> "$D/rc.txt"
done
date -u +%FT%TZ > "$D/done"
