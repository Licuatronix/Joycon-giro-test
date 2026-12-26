# OOT-GONDOG v1.6-rstb2 (base prueba100)

GonDog upstream sthifen/Oot-GonDog prueba100 (`202297f`, ver
`BASE_UPSTREAM.txt` y `SYNC_UPSTREAM.md`) + soporte mods romfs (v1.2)
+ multiplayer UDP mínimo posición Link (v1.3) + tabla de tamaños de
recursos (rsizetable) crecida para los mods (v1.5): al indexar, cada
archivo de mod que descomprime más grande que el de la imagen (incluidos
los archivos dentro de un .pack.zs) sube su entrada en
`System/Resource/ResourceSizeTable.*.rsizetable.zs`, y la tabla crecida se
sirve desde RAM. Sin esto, un mod sin tabla propia (p. ej. Adult Saria)
no cargaba aunque sus bytes se sirvieran bien; uno con tabla propia
(Razor Sword, "RSTB configured") sí. Title aparte
0100b21d60000000, misma carpeta oot-test, oficial intacto, sin bridge
viejo.

**El payload CI construye esta versión**: `exefs/main.b64` es el
v1.6-rstb2 compilado en banco desde upstream prueba100 + los deltas de
`src-sync-v14/` y `src-rstb-v16/` (incluye el subconjunto descompresor de
zstd 1.5.7 vendorizado, BSD, en `src-rstb-v16/third_party/zstd/`), y `scripts/build-hacbrewpack.sh` lo
decodifica y verifica por md5 antes de empaquetar. Las carpetas
`src-mods-romfs/`, `src-mp-udp/` y `src-sync-v14/` quedan como historial;
la vigente es `src-rstb-v16/` sobre `src-sync-v14/`.

Telltale log: `OOT-GONDOG74 v1.6-rstb2 base prueba100 mods romfs + rsizetable + multiplayer UDP`.
exefs/main md5 0943c9f7e83d251e7a102bcf38f71610,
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
workflow/artefacto puede decir v0.6-clean, el exefs lleva v1.6-rstb2).

Prueba gate: instalar NSP; solo Adult Saria (antes no funcionaba): log
telltale v1.6-rstb2 + líneas `mods: rsizetable:` con entradas subidas y
Saria en vez de Link; Razor Sword sigue; sin mods = v1.4. Mandar el log.
Rollback: reinstalar el NSP v1.4; los mods no se tocan.
Si crash, copiar logs/last.log antes de relanzar.
