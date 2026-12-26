OOT GonDog74 v1.3-mp - multiplayer minimo: posicion de Link por UDP
====================================================================

QUE ES
------
Sobre v1.2-mods (mods romfs intactos): el runtime lee la posicion de
Link del heap del juego (solo lectura, sin hooks, sin escribir memoria
del juego) y la manda por UDP 10/s en JSON a un PC de la misma red.
Es la base del multiplayer: todavia NO dibuja a otro jugador en el
juego; primero hay que discriminar en hardware que el actor leido es
Link y que el socket sobrevive al arranque del juego.

ESTADO HONESTO
--------------
- Fuentes completas en src/ (mp.c, mp.h) + parche exacto de main.c y
  boot.c en src/PARCHE-main-boot.txt.
- NO compilado en banco ni probado en hardware en esta entrega: la
  copia gondog74-mp-v13 del arbol v1.2 disparo una alerta de seguridad
  del sistema al copiarla y no se edito ni compilo sin aprobacion
  explicita. mp.c si paso chequeo de sintaxis con stubs propios.
- Al aprobar: aplicar parche, compilar, verificar telltale en strings,
  empaquetar NSP por el flujo GitHub de siempre (eso lo hace el padre).

CONFIG (SD)
-----------
Copiar multiplayer.ini.ejemplo como:
  sdmc:/switch/ounce2nx/games/oot-test/multiplayer.ini
y poner la IP del PC receptor. Sin archivo o enabled = 0:
comportamiento v1.2 identico (sin socket, sin escaneo), solo cambia
la linea de telltale en el log: v1.3-mp.

RECEPTOR PC
-----------
  python3 receptor_mp.py            (escucha UDP 31417)
  python3 receptor_mp.py --log corrida.jsonl
Muestra pos/fwd/estados y velocidad derivada. Abrir el puerto en el
firewall del PC si no llega nada.

COMO FUNCIONA
-------------
- socketInitialize (bsd:u, 1 sesion) en el launcher antes de entrar
  al juego: boot.c cierra sm antes de arrancar el juego (sesion sm
  unica) y despues ya no se puede pedir BSD. Si el nn::socket del
  juego invalida el fd (al bridge v1.1 le llegaron ~36 paquetes hasta
  el video del titulo), se reabre sobre la misma sesion; si la sesion
  misma muere, el log trae el bloqueo exacto.
- Sin hilo nuevo: el proceso tiene 96 hilos y el juego los usa todos.
  El trabajo corre en el tick del supervisor (~100 ms = 10/s).
- Escaneo de heap en trozos (presupuesto 5 ms / 8 MiB por ronda, el
  sleep es la espera del supervisor): busca qwords iguales a
  main+descriptor de Wait/Move/Rolling/Jump/LockOnWait/LockOnMove/
  Fall/SchedulerMain (offsets medidos en LINK_STATE_RE.md), valida la
  cadena node+8->A+8->B+496->C actor (+624->D+856->E) salto a salto
  con o2n_gate_readable, agrupa por C y sigue al grupo con mas
  estados. Pasada 0: heap/lazy. Pasada 1 si no hay candidato: resto
  de regiones Rw mapeadas. Con memoria lazy solo se lee con
  o2n_safe_copy (fault = -1, no compromete chunks); si safe_reads no
  paso su self-test, no se escanea y el log dice el bloqueo.
- Muestra 10/s: revalida cadena y descriptor de cada nodo, lee pos
  C+796 y forward C+816/828/840, manda JSON. Cadena rota 3 muestras
  seguidas = re-escaneo. Durante el escaneo manda heartbeat valid=0
  para ver si el socket sigue vivo.
- JSON: {"mp":"OOT-GONDOG74 v1.3-mp","n":N,"t_ms":T,"valid":0|1,
  "pos":[x,y,z],"fwd":[x,y,z],"states":[...],
  "nodes":{"Wait":[f24,f28,f30,f32,f36],...},
  "scan":"wait|scan|track|blocked","hits":H,"groups":G,
  "fails":F,"reopens":R}
  Los campos de nodo van crudos: el flag de "estado activo" no esta
  resuelto en el RE y se discrimina correlacionando en la corrida.

GATE HARDWARE (primera corrida discrimina, en este orden)
----------------------------------------------------------
1. Sin multiplayer.ini: carga igual que v1.2, log telltale v1.3-mp y
   "multiplayer apagado". Cerrar sin negro.
2. Con config: receptor recibiendo heartbeat valid=0 desde el boot.
   Si los paquetes cortan al cargar el juego y no vuelven con
   reopens, traer last.log: ahi queda si es fd (reabre) o sesion bsd
   muerta (bloqueo exacto, siguiente paso seria otro canal).
3. En juego (Kokiri): log "Link candidato" y valid=1 sostenido.
   Caminar/girar/rodar/saltar/lock-on: pos se mueve suave en metros,
   fwd unitario y gira con Link, states cambia acorde. Si pos no se
   mueve, el C no es Link o el transform es de otro actor: se reporta
   tal cual con el jsonl, no se maquilla.
4. Cambiar de zona: cadena rota -> re-escaneo -> valid=1 de nuevo.
5. Cerrar desde HOME: sin negro (socket cerrado antes de salir).

Rollback: borrar multiplayer.ini (o enabled = 0) y queda v1.2.
