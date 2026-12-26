# OOT-GONDOG v1.7 (base prueba100)

GonDog upstream sthifen/Oot-GonDog prueba100 (`202297f`, ver
`BASE_UPSTREAM.txt` y `SYNC_UPSTREAM.md`) + soporte mods romfs (v1.2)
+ multiplayer UDP mínimo posición Link (v1.3) + tabla de tamaños de
recursos (rsizetable) crecida para los mods (v1.5/v1.6) + v1.7:
reserva justa por tipo e ini compartidos con el original. Title
aparte 0100b21d60000000, oficial intacto, sin bridge viejo.

**v1.7 rsizetable justa**: v1.6 escalaba el margen vanilla con el
archivo (viejo*nuevo/original y nuevo+nuevo/4) y sobre-reservaba el
pool: las tres variantes de túnica (texturas 4.7/8.5/7.1 MB sobre
entradas 0.2/3.2/0.5 MB) reservaban ~25.4 MB y la tercera nunca
entraba. Ahora estilo autor (la tabla de Razor Sword funciona con
descomprimido+280): `.bntx`/`.pack` +280, `.bfres` margen vanilla
absoluto acotado a 0x40000, resto acotado a 0x4000, sin escalar.
Suma sintética de las tres: 20.300.840 bytes (ahorro 5.074.160).
Merge al máximo de tablas de mods y logs grow old->want (con tamaño
de archivo) se mantienen.

**v1.7 ini compartidos**: ya no se leen `game-gondog74.ini` /
`settings-gondog74.ini`; se lee `game.ini`/`settings.ini` del
original, prefiriendo `games/oot/` con fallback a `games/oot-test/`.
No se escribe ningún ini (ninguna clave del original se pisa); cada
ini deja copia única `.bak` al lado antes de escribir en la carpeta
compartida, y un `.bak` que difiere no se pisa. Rutas en el log.

**El payload CI construye esta versión**: `exefs/main.b64` es el
v1.7 compilado en banco desde upstream prueba100 + los deltas de
`src-sync-v14/` y `src-rstb-v17/` (incluye el subconjunto descompresor de
zstd 1.5.7 vendorizado, BSD, en `src-rstb-v17/third_party/zstd/`), y `scripts/build-hacbrewpack.sh` lo
decodifica y verifica por md5 antes de empaquetar. Las carpetas
`src-mods-romfs/`, `src-mp-udp/`, `src-sync-v14/`, `src-rstb-v15/` y
`src-rstb-v16/` quedan como historial; la vigente es `src-rstb-v17/`
sobre `src-sync-v14/`.

Telltale log: `OOT-GONDOG74 v1.7 base prueba100 mods romfs + rsizetable justa + ini compartidos + multiplayer UDP`.
exefs/main md5 2054b82934fe04f17bff881bf69470da,
main.npdm md5 b18598803fb376e7c71d2559fc1a9117 (igual v1.0-clean).

Mods: en la carpeta elegida, `sdmc:/switch/ounce2nx/games/oot/mods/<nombre>/romfs/<ruta romfs>`
si ganó oot, o `.../games/oot-test/mods/...` si ganó oot-test; si en
la elegida no hay `mods/`, se sigue usando `games/oot-test/mods`.
Orden alfabético de carpeta, el último gana; carpeta con punto inicial
(`.nombre`) = desactivado. Sin carpeta mods, el juego arranca igual
que upstream prueba100. Log: líneas `mods:` con qué pisa qué.

Multiplayer: `multiplayer.ini` en la carpeta elegida (oot u
oot-test; si ahí no hay, se lee el de oot-test) con `enabled/ip/port`
(ejemplo en `src-mp-udp/multiplayer.ini.ejemplo`); sin ese archivo o
con `enabled=0`, no manda nada.

Ini: los `game.ini`/`settings.ini` del original (oot preferido,
oot-test fallback); los gondog74 ya no se leen ni se tocan.

Empaquetado: secret PROD_KEYS, Actions > workflow existente > Run
workflow (manual; la App no tiene permiso workflows, el nombre del
workflow/artefacto puede decir v0.6-clean, el exefs lleva v1.7).

Prueba gate: instalar NSP sin tocar ini ni mods; log telltale v1.7 +
líneas `ini compartidos:` con carpeta/rutas y `.bak`; las tres
variantes de túnica entran sin tardar (entradas `.bntx` want=file+280
en el log); Saria y Razor Sword siguen; sin mods = v1.4. Mandar el log.
Rollback: reinstalar el NSP v1.6; los mods y los ini no se tocan.
Si crash, copiar logs/last.log antes de relanzar.
