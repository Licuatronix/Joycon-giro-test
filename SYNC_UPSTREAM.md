# Sincronización con upstream Oot-GonDog

Upstream: https://github.com/sthifen/Oot-GonDog (mejoras de rendimiento constantes).
Nuestro fork añade sobre esa base: **mods romfs** (`mods/<nombre>/romfs/`, v1.2)
y **multiplayer UDP mínimo** (posición Link, v1.3). La base validada en hardware
fue prueba74; v1.8 actualiza la base a **prueba130** (`21ca82e`, GonDog 1.2.0).

## Qué tocamos nosotros (todo el delta)

- `include/o2n/mp.h`, `src/runtime/mp.c` — nuevos (multiplayer)
- `include/o2n/romfs_io.h`, `src/runtime/romfs_io.c`, `src/runtime/romfs_boot.c` — mods romfs
- `src/game/main.c` — telltale + arranque mp
- `src/runtime/boot.c` — tick mp en el supervisor

Delta completo v1.7/v1.8 además: `include/o2n/rstb.h`, `src/common/rstb.c`,
`third_party/zstd/`, `tests/rstb_mods.c`, `tests/test_rstb_mods.py`, `app/Makefile`.
En prueba100→prueba130 upstream añadió su propio sistema de mods .pack con el
mismo nombre `o2n_romfs_mods_start`: el nuestro se renombró
`o2n_romfs_mods_folders_start`, se llama después de los packs, el cursor de
archivos carpeta va tras `g_image_virt` y las palabras de tabla de los packs
se pliegan en nuestras tablas (carpeta gana sobre pack en el mismo archivo).
También `image_find_entry` de upstream colisionaba con el nuestro: renombrado
`mods_find_entry`.

## Chequear novedades

```sh
./check-upstream.sh            # avisa si hay commits nuevos tras la base fijada
./check-upstream.sh --update   # además deja el parche nuestro listo para reaplicar
```

La base fijada vive en `BASE_UPSTREAM.txt` (commit + tag). El script compara
contra `origin/main` de sthifen/Oot-GonDog y lista los commits nuevos con su
asunto, marcando si tocan nuestros 7 archivos (riesgo de conflicto).

## Procedimiento de actualización

1. `./check-upstream.sh` — ver qué entró y si toca nuestros archivos.
2. Clonar upstream en carpeta nueva, checkout `origin/main`.
3. Copiar `include/o2n/mp.h` y `src/runtime/mp.c` desde el árbol anterior.
4. Aplicar el parche de los otros 5 archivos:
   `diff -u` árbol-viejo-base vs árbol-nuestro, `patch -p1` en el nuevo.
   Conflicto típico: `boot.c` (tick del supervisor); se resuelve a mano
   manteniendo el `SUP_STEP` nuestro junto a los de upstream.
5. Subir el telltale en `src/game/main.c` (v1.5-sync, base pruebaXXX).
6. Compilar: `DEVKITPRO=<toolchain> make -C app FRONT=game`
   → `build/o2n-game.nso` + `.npdm`. Verificar telltale en el ELF.
7. Actualizar `BASE_UPSTREAM.txt`, empaquetar zip de entrega y subir fuentes
   a `Licuatronix/Joycon-giro-test` (sin keys, sin archivos del juego,
   sin workflow nuevo; build NSP por Actions → Run workflow manual).
8. Gate hardware antes de darla por buena: sin mods/mp = upstream limpio;
   con mod log `mods:`; con mp paquetes UDP tras cambiar de escena.

## Reglas

- Nunca tocar el oficial ni la carpeta del juego; title aparte siempre.
- Sin `multiplayer.ini` y sin carpeta `mods/`, comportamiento = upstream.
- Keys solo por secret de CI, nunca por chat ni en el repo.
