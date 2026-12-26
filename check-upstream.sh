#!/bin/sh
# Avisa si sthifen/Oot-GonDog tiene commits nuevos tras nuestra base fijada.
# Uso: ./check-upstream.sh [--update]
set -eu
cd "$(dirname "$0")"
BASE=$(sed -n '1p' BASE_UPSTREAM.txt)
OURS="include/o2n/mp.h src/runtime/mp.c include/o2n/romfs_io.h src/runtime/romfs_io.c src/runtime/romfs_boot.c src/game/main.c src/runtime/boot.c"

git fetch -q origin
NEW=$(git log --oneline "$BASE..origin/main" | wc -l)
if [ "$NEW" -eq 0 ]; then
    echo "Al dia: base $BASE = origin/main, sin commits nuevos."
    exit 0
fi
echo "$NEW commit(s) nuevos tras la base $BASE:"
git log --oneline "$BASE..origin/main"
TOUCHED=$(git diff --name-only "$BASE..origin/main" -- $OURS)
if [ -n "$TOUCHED" ]; then
    echo "OJO: upstream toca archivos nuestros (posible conflicto al reaplicar):"
    echo "$TOUCHED"
else
    echo "Sin solape con nuestros 7 archivos: el parche reaplica limpio."
fi
if [ "${1:-}" = "--update" ]; then
    echo "Siguiente paso: ver SYNC_UPSTREAM.md, procedimiento de actualizacion."
fi
