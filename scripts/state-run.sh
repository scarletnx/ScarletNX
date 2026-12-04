#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# One save state run of a game, unattended. The procedure around the run is here and not in a skill, because it holds
# state: the player's state_slots is raised for this run only, and put back afterwards.
#
#   state-run.sh <game folder> save AT:SLOT [game args...]
#   state-run.sh <game folder> load AT:SLOT [game args...]
#   state-run.sh <game folder> check AT      [game args...]
#
# AT counts ms from the run's start. The game runs from its own folder, which carries its runtime and its driver.
# The setting is read from the game's ini and put back afterwards. The file is rewritten, not restored byte for byte.
set -eu

if [ $# -lt 3 ]; then
    echo "usage: $0 <game folder> save AT:SLOT | load AT:SLOT | check AT [game args...]" >&2
    exit 2
fi

DIR=$1
ACTION=$2
WHEN=$3
shift 3

[ -d "$DIR" ] || { echo "state-run: no folder $DIR" >&2; exit 2; }
DIR=$(cd "$DIR" && pwd)
NAME=$(basename "$DIR")
# the game's settings live in the data folder's config, beside the recompiled folder
DATA=$(dirname "$(dirname "$DIR")")
INI="$DATA/config/recompiled/$NAME/$NAME.ini"
[ -f "$INI" ] || INI=""

case "$ACTION" in
save | load)
    SLOT=${WHEN#*:}
    [ "$SLOT" != "$WHEN" ] || { echo "state-run: $ACTION wants AT:SLOT, not $WHEN" >&2; exit 2; }
    FLAG="--state_$ACTION=$WHEN"
    ;;
check)
    SLOT=0
    FLAG="--state_check=$WHEN"
    ;;
*)
    echo "state-run: unknown action $ACTION (save, load, check)" >&2
    exit 2
    ;;
esac

# the player's number, and this run's slot above it when the slot is higher. The number also goes in a sidecar beside the
# ini, so a run that a kill ends before its trap heals here rather than leaving the player's count raised
SIDE=""
HAD=""
if [ -n "$INI" ]; then
    SIDE="$INI.state-run"
    if [ -f "$SIDE" ]; then
        KEPT=$(sed -n 's/^state_slots=//p' "$SIDE" | tail -1)
        if [ -n "$KEPT" ]; then
            TMP="$INI.state-run.$$"
            sed "s/^state_slots=.*/state_slots=$KEPT/" "$INI" >"$TMP" && mv "$TMP" "$INI"
            echo "state-run: the last run did not finish, state_slots back to $KEPT"
        fi
        rm -f "$SIDE"
    fi
fi
# HAD is the number this run raised, so nothing is written back when nothing was raised
if [ -n "$SLOT" ] && [ -n "$INI" ]; then
    CUR=$(sed -n 's/^state_slots=//p' "$INI" | tail -1)
    if [ -z "$CUR" ]; then
        echo "state-run: $INI has no state_slots line, so a slot above the default may be refused" >&2
    fi
    if [ -n "$CUR" ] && [ "$SLOT" -gt "$CUR" ]; then
        HAD=$CUR
        printf 'state_slots=%s\n' "$HAD" >"$SIDE"
        TMP="$INI.state-run.$$"
        sed "s/^state_slots=.*/state_slots=$SLOT/" "$INI" >"$TMP"
        mv "$TMP" "$INI"
        echo "state-run: state_slots $HAD -> $SLOT for this run"
    fi
fi

restore() {
    if [ -n "$HAD" ] && [ -n "$INI" ]; then
        TMP="$INI.state-run.$$"
        sed "s/^state_slots=.*/state_slots=$HAD/" "$INI" >"$TMP"
        mv "$TMP" "$INI"
        [ -n "$SIDE" ] && rm -f "$SIDE"
        echo "state-run: state_slots back to $HAD"
    fi
}
trap restore EXIT INT TERM

cd "$DIR"
set -- "$@" "$FLAG"
echo "state-run: $NAME $FLAG"
# not exec: the EXIT trap must put the player's state_slots back
./"$NAME" -H "$@"
