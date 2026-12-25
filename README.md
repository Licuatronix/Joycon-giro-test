# OOT-GONDOG74 v1.2-mods

GonDog74 prueba74 clean (title aparte 0100b21d60000000, misma carpeta
oot-test, oficial intacto, sin bridge) + soporte mods romfs general
sobre romfs.o2n-image, estilo LayeredFS.

Telltale log: `OOT-GONDOG74 v1.2-mods romfs sin bridge`.
exefs/main md5 0ae8b543a6e8f5c7741339a6063ef6ea,
main.npdm md5 b18598803fb376e7c71d2559fc1a9117 (igual v1.0-clean).

Mods: copiar a `sdmc:/switch/ounce2nx/games/oot-test/mods/<nombre>/romfs/<ruta romfs>`.
Orden alfabético de carpeta, el último gana; carpeta con punto inicial
(`.nombre`) = desactivado. Archivos de distinto tamaño y archivos
nuevos sí; la imagen original no se toca. Sin carpeta mods, el juego
arranca igual que v1.0-clean. Log: líneas `mods:` con qué pisa qué.

Ini: los mismos gondog74/game-gondog74.ini y settings-gondog74.ini de
v1.0-clean (ya copiados si probaste esa).

Empaquetado: secret PROD_KEYS, Actions > workflow existente > Run
workflow (manual; la App no tiene permiso workflows, el nombre del
workflow/artefacto puede decir v0.6-clean, el exefs lleva v1.2-mods).

Prueba gate: instalar NSP, copiar mods/00-plano-col6, abrir title
aparte, cargar save niño Kokiri: spawn sobre losa sin caer, caminar
4 direcciones, Y/ZR, fps vs Kokiri completo, cerrar sin negro.
Rollback: renombrar mods/00-plano-col6 a .00-plano-col6 o borrar mods/.
Si crash, copiar logs/last.log antes de relanzar.
