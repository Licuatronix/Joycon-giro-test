# OOT-GONDOG v1.8 (base prueba130)

GonDog upstream sthifen/Oot-GonDog prueba130 (`21ca82e`, GonDog 1.2.0;
ver `BASE_UPSTREAM.txt` y `SYNC_UPSTREAM.md`) + mods romfs por carpeta
(v1.2) + multiplayer UDP mínimo posición Link (v1.3) + rsizetable
justa (v1.5-v1.7) + ini compartidos con el original (v1.7). Title
aparte, oficial intacto.

**Prueba130**: menú pergamino, modo dock, shaders rápidos con un
comando. OJO: sube relojes sola (CPU 1785, GPU 614 mano / 921 dock;
quitar borrando `cpu_mhz`/`gpu_mhz`/`gpu_mhz_docked` de `game.ini`)
y los shaders hay que regenerarlos aunque vinieran de la 100.
Upstream trae además mods `.pack` propios: conviven con los de
carpeta, y si un archivo está en ambos gana la carpeta
(`o2n_romfs_mods_folders_start`, tras los packs).

**El payload CI construye esta versión**: `exefs/main.b64` es el
v1.8 compilado en banco desde prueba130 + delta de `src-sync-v18/`,
y `scripts/build-hacbrewpack.sh` lo decodifica y verifica por md5.
Carpetas `src-*` anteriores quedan como historial; vigente
`src-sync-v18/`.

Telltale: `OOT-GONDOG74 v1.8 base prueba130 mods romfs + rsizetable justa + ini compartidos + multiplayer UDP`.
exefs/main md5 3b5246b1009765feac6d860ef861c644,
main.npdm md5 b18598803fb376e7c71d2559fc1a9117.

Mods carpeta: `games/oot/mods/<nombre>/romfs/<ruta>` o
`games/oot-test/mods/...` según ini compartidos, último gana,
punto inicial desactiva. Multiplayer: `multiplayer.ini`
enabled/ip/port. Ini: los del original, sin escribirlos.

Empaquetado: secret PROD_KEYS, Actions > Run workflow manual.
Gate: regenerar shaders, log telltale v1.8 + `ini compartidos:` +
`mods:`, Saria/túnicas, dock/mano FPS y calor, bridge receptor
Android. Rollback: NSP v1.7.
