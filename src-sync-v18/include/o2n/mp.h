#pragma once

/*
 * Multiplayer minimo GonDog74 v1.3-mp (no es parte de Ounce2NX upstream).
 *
 * Lee la posicion de Link del heap del juego (solo lectura, sin hooks y
 * sin escribir memoria del juego) y la manda por UDP 10/s en JSON.
 * Descriptores y cadena medidos en LINK_STATE_RE.md (2026-12-18):
 * nodo[0]=descriptor en main, node+8->A+8->B+496->C actor,
 * pos vec3 en C+796, forward (C+816, C+828, C+840).
 *
 * Reglas aprendidas del bridge v1.1 y del runtime, por construccion:
 * - Sin hilo nuevo: el proceso tiene 96 hilos y el juego los usa todos
 *   (EVT47, boot.c). El trabajo corre en el tick del supervisor, que
 *   ya pasa cada ~100 ms: eso da los 10/s sin hilo propio.
 * - socketInitialize en el hilo launcher ANTES de o2n_boot: boot.c
 *   cierra sm (smExit) antes de arrancar el juego porque la sesion sm
 *   es unica y la necesita el juego. La sesion bsd:u abierta aqui
 *   sobrevive a smExit (handle independiente); si el nn::socket del
 *   juego la invalida, se reabre el fd sobre la misma sesion y, si eso
 *   tambien falla, queda el bloqueo exacto en el log (sin sm no hay
 *   forma de reinicializar BSD en este proceso).
 * - Sin config o enabled=0: no se abre socket ni se escanea nada;
 *   comportamiento v1.2 identico salvo la linea de telltale.
 * - Escaneo de heap en trozos con presupuesto de tiempo por tick del
 *   supervisor (el sleep entre trozos es la espera de la ronda), solo
 *   regiones Rw mapeadas segun svcQueryMemory, saltando modulos y
 *   rangos ocultos del runtime. Con memoria lazy solo se lee con
 *   o2n_safe_copy (un fault devuelve -1, no compromete el chunk ni
 *   crashea); si lazy esta activa y safe_reads no paso su self-test,
 *   no se escanea y el log dice el bloqueo exacto.
 */

void o2n_mp_start(const char *game_folder);
void o2n_mp_supervisor_tick(void);
void o2n_mp_stop(void);
