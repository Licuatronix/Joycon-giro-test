# OOT-GONDOG74 v1.1 bridge UDP cierre limpio

Oot-GonDog prueba74 (commit 03192ae) + bridge UDP v0.9, title aparte
0100b21d60000000, misma carpeta oot-test, oficial intacto.
v1.0-clean validada en hardware (carga bien).

Novedad v1.1: cierre limpio del bridge. Al parar el juego (incluido
cerrar desde HOME) se desactivan los ticks, se cierra el fd UDP y se
llama socketExit() antes del reporte final y de leave(); telltale en
log: `bridge: OOT-GONDOG74 v1.1 bridge UDP cierre limpio` y
`socket cerrado, sesion bsd liberada`. Sospechoso del negro tras usar
el bridge: la sesion bsd quedaba abierta.

Bridge: sin hilo propio, tick de present en GAME_THREAD_OBJS
(-mgeneral-regs-only, sin FP/newlib), UDP no bloqueante 2 Hz desde el
supervisor con reapertura tras error. Config antes de abrir el title:
`sdmc:/oot-bridge/config.txt` con `IP:PUERTO` del receptor (31417).
Sin config valida el bridge queda apagado y el juego arranca igual.

Ini gondog74 ya copiados de v1.0 sirven tal cual
(`gondog74/game-gondog74.ini`, `gondog74/settings-gondog74.ini` en
`sdmc:/switch/ounce2nx/games/oot-test/`).

Empaquetado: secret PROD_KEYS, Actions > workflow existente > Run
workflow. El nombre del workflow/artefacto puede seguir diciendo
v0.6-clean; el exefs lleva v1.1 GonDog74 bridge.

Prueba: instalar NSP, abrir title, paquetes llegan, cerrar la app,
abrir otra cosa. Sin negro = era la sesion bsd. Si sigue negro o los
paquetes paran al cargar, copiar last.log antes de relanzar.
