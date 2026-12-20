#!/bin/sh
# Via local: cierra el NSP en tu PC con tus prod.keys (no las subas).
# Uso: ./pack-nsp.sh [prod.keys]
# Si no tienes hacbrewpack: ./scripts/build-hacbrewpack.sh y luego
# HACBREWPACK=external/bin/hacbrewpack ./pack-nsp.sh prod.keys
set -e
cd "$(dirname "$0")"
KEYS="${1:-prod.keys}"
HAC="${HACBREWPACK:-hacbrewpack}"
mkdir -p nsp tmp nca backup
"$HAC" -k "$KEYS" --titleid 0100b21d60000000 \
  --exefsdir exefs --controldir control --noromfs --nologo \
  --nspdir nsp --tempdir tmp --ncadir nca --backupdir backup
ls -la nsp/
