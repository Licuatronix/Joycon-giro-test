# Sincronización con upstream Oot-GonDog

Upstream: https://github.com/sthifen/Oot-GonDog (mejoras de rendimiento constantes).
Nuestro fork añade sobre esa base: **mods romfs** (`mods/<nombre>/romfs/`, v1.2)
y **multiplayer UDP mínimo** (posición Link, v1.3). La base validada en hardware
fue prueba74; v1.4-sync actualiza la base a **prueba100** (`202297f`).

## Qué tocamos nosotros (todo el delta)

- `include/o2n/mp.h`, `src/runtime/mp.c` — nuevos (multiplayer)
- `include/o2n/romfs_io.h`, `src/runtime/romfs_io.c`, `src/runtime/romfs_boot.c` — mods romfs
- `src/game/main.c` — telltale + arranque mp
- `src/runtime/boot.c` — tick mp en el supervisor

Si upstream no toca esos 7 archivos, el merge es limpio. En prueba74→prueba100
solo `boot.c` se solapó y el parche aplicó sin conflicto.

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
