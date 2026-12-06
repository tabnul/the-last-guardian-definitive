#!/bin/bash
# Total memory of the game, one sample per second (issue 45, Steam Deck check). No game data: reads only /proc and /sys.
# Usage: memsample.sh OUT [PID]   OUT gets one line per sample; ends when PID (for example the shot.py that starts the game)
# has ended, or, without PID, when the game process is gone. Game process name: $TLG_PROC (default tlg-probe).
# Columns (MiB): rss, shared, anonymous, rss less anonymous, the card's GTT and VRAM use (card totals: anything else on the
# card counts too), and the RAM behind the game's memory file (its allocated blocks). The card is the first one with GTT
# counters (amdgpu); $TLG_CARD (for example card1) picks another.
OUT=$1; PARENT=$2; NAME=${TLG_PROC:-tlg-probe}
CARD=${TLG_CARD:+/sys/class/drm/$TLG_CARD/device}
[ -z "$CARD" ] && for c in /sys/class/drm/card*/device; do [ -r $c/mem_info_gtt_used ] && { CARD=$c; break; }; done
[ -r "$CARD/mem_info_gtt_used" ] || { echo "memsample: no card with GTT counters (amdgpu) found; set TLG_CARD" >&2; exit 1; }
echo "time rss_mib shared_mib anon_mib nonanon_mib gtt_mib vram_mib guest_memfd_backed_mib" > $OUT
seen=0
while :; do
  if [ -n "$PARENT" ]; then kill -0 $PARENT 2>/dev/null || break; fi
  P=""
  for c in $(pgrep -x "$NAME"); do # with PID: the game started under it (a leftover game process is not sampled)
    [ -z "$PARENT" ] && { P=$c; break; }
    a=$c; while [ -n "$a" ] && [ "$a" -gt 1 ]; do [ "$a" = "$PARENT" ] && { P=$c; break 2; }; a=$(awk '{print $4}' /proc/$a/stat 2>/dev/null); done
  done
  if [ -z "$P" ] && [ -z "$PARENT" ] && [ $seen = 1 ]; then break; fi
  if [ -n "$P" ] && [ -r /proc/$P/smaps_rollup ]; then
    seen=1
    M=0; for f in /proc/$P/fd/*; do case "$(readlink $f)" in *memfd:tlg-guest-memory*) B=$(stat -L -c %b $f 2>/dev/null) && M=$(( B * 512 / 1048576 ));; esac; done
    awk -v m=$M -v t=$(date +%s) -v g=$(cat $CARD/mem_info_gtt_used) -v v=$(cat $CARD/mem_info_vram_used) \
      '/^Rss:/{r=$2}/^Shared_Clean:|^Shared_Dirty:/{s+=$2}/^Anonymous:/{a=$2} END{printf "%s %d %d %d %d %d %d %d\n",t,r/1024,s/1024,a/1024,(r-a)/1024,g/1048576,v/1048576,m}' /proc/$P/smaps_rollup >> $OUT 2>/dev/null
  fi
  sleep 1
done
