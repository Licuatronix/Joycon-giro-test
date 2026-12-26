# OOT-GONDOG v1.4-sync (base prueba100)

GonDog upstream sthifen/Oot-GonDog prueba100 (`202297f`, ver
`BASE_UPSTREAM.txt` y `SYNC_UPSTREAM.md`) + soporte mods romfs (v1.2)
+ multiplayer UDP mínimo posición Link (v1.3). Title aparte
0100b21d60000000, misma carpeta oot-test, oficial intacto, sin bridge
viejo.

**El payload CI construye esta versión**: `exefs/main.b64` es el
v1.4-sync compilado en banco desde upstream prueba100 + el delta de
`src-sync-v14/` (7 archivos), y `scripts/build-hacbrewpack.sh` lo
decodifica y verifica por md5 antes de empaquetar. Las carpetas
`src-mods-romfs/` y `src-mp-udp/` quedan como historial de fuentes;
la vigente es `src-sync-v14/`.

Telltale log: `OOT-GONDOG74 v1.4-sync base prueba100 mods romfs + multiplayer UDP`.
exefs/main md5 a00a5cdf1895c21c3aab32325ee467d9,
main.npdm md5 b18598803fb376e7c71d2559fc1a9117 (igual v1.0-clean).

Mods: copiar a `sdmc:/switch/ounce2nx/games/oot-test/mods/<nombre>/romfs/<ruta romfs>`.
Orden alfabético de carpeta, el último gana; carpeta con punto inicial
(`.nombre`) = desactivado. Archivos de distinto tamaño y archivos
nuevos sí; la imagen original no se toca. Sin carpeta mods, el juego
arranca igual que upstream prueba100. Log: líneas `mods:` con qué pisa qué.

Multiplayer: `sdmc:/switch/ounce2nx/games/oot-test/multiplayer.ini`
con `enabled/ip/port` (ejemplo en `src-mp-udp/multiplayer.ini.ejemplo`);
sin ese archivo o con `enabled=0`, no manda nada.

Ini: los mismos gondog74/game-gondog74.ini y settings-gondog74.ini de
v1.0-clean (ya copiados si probaste esa).

Empaquetado: secret PROD_KEYS, Actions > workflow existente > Run
workflow (manual; la App no tiene permiso workflows, el nombre del
workflow/artefacto puede decir v0.6-clean, el exefs lleva v1.4-sync).

Prueba gate: instalar NSP, abrir title aparte sin mods ni
multiplayer.ini = prueba100 limpio (menú de calidad con + y −);
con mod log `mods:` y efecto visible; con multiplayer.ini paquetes
UDP tras cambiar de escena y cierre sin negro. Mandar el log.
Rollback: borrar mods/ y multiplayer.ini, o reinstalar el NSP anterior.
Si crash, copiar logs/last.log antes de relanzar.
