# OOT-GONDOG74 v1.0-clean

Oot-GonDog prueba74 (sthifen/gonplop, commit 03192ae) recompilado,
title aparte 0100b21d60000000, misma carpeta oot-test, oficial intacto.
Sin bridge: primero validar base en hardware, recien despues bridge.

Telltale log: `OOT-GONDOG74 v1.0-clean sin bridge`.

Antes de abrir el title, copiar a `sdmc:/switch/ounce2nx/games/oot-test/`:
- `gondog74/game-gondog74.ini`
- `gondog74/settings-gondog74.ini`

Son los ini de prueba74 con nombre propio: el title aparte los lee a
ellos y no toca game.ini/settings.ini de la instalacion oficial.
NSP e ini van juntos (el arreglo GPU follaje esta en el NSP, texheap:768
y grassden en el game-gondog74.ini).

Empaquetado: secret PROD_KEYS, Actions > workflow existente > Run
workflow. El nombre del workflow/artefacto puede seguir diciendo
v0.6-clean; el exefs lleva v1.0-clean GonDog74.

Prueba: instalar NSP, ini copiados, abrir title nuevo, cargar juego,
entrar a zona con follaje. Si crash/freeze, copiar
sdmc:/switch/ounce2nx/games/oot-test/logs/last.log antes de relanzar.
