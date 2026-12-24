# OOT-BRIDGE-NSP v0.8

Ounce fork OoT EVT220 recompilado, title aparte 0100b21d60000000, misma carpeta oot-test, oficial intacto. Bridge UDP sobre la base v0.7-clean validada en hardware.

Telltale log: `OOT-BRIDGE-NSP v0.8 bridge UDP`.

Reglas del bridge (causas v0.3-v0.5): sin hilo propio, sin trabajo bloqueante en el supervisor, tick de present en GAME_THREAD_OBJS con -mgeneral-regs-only y sin FP/newlib (mailbox de bits crudos), envío UDP no bloqueante desde el supervisor a 2 Hz.

Config antes de abrir el title: `sdmc:/oot-bridge/config.txt` con una línea `IP:PUERTO` del receptor. Sin config válida el bridge queda apagado y el juego arranca igual.

Empaquetado: secret PROD_KEYS, Actions > Build OOT-BRIDGE-NSP (workflow existente) > Run workflow. El nombre del workflow/artefacto puede seguir diciendo v0.6-clean; el exefs lleva v0.8.

Prueba: instalar NSP, abrir title nuevo con config puesta, cargar juego. Esperado: arranca igual que v0.7-clean y el receptor recibe UDP JSON 2 Hz con link_valid/pos/fwd/state/hp. Si crash/freeze, log sdmc:/switch/ounce2nx/logs/last.log antes de relanzar.
