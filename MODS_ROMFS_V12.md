# Mods romfs sobre o2n-image — GonDog74 v1.2-mods (2026-12-25)

Sí viable, implementado y compilado en banco. Sin bridge/socket.

## Diseño
- Ruta: `sdmc:/switch/ounce2nx/games/oot-test/mods/<nombre>/romfs/<ruta romfs>`.
  Orden alfabético, último gana; `.nombre` desactivado; sin mods = v1.0-clean.
- Capa real: el guest lee la imagen por offsets (fsp-srv 200). No se
  reconstruye la imagen ni se toca el o2n-image: al arrancar se copian
  las tablas meta a memoria y se parchean ahí. Override: la entrada
  apunta a bytes del mod appended tras el fin virtual de la imagen
  (distinto tamaño OK). Archivo/carpeta nuevos: entrada appended a la
  tabla, enlazada en hash chain y padre. Header servido apunta a las
  tablas parcheadas. Lecturas por tramos: header/meta de memoria, bytes
  mod de SD (lazy, slots existentes, índice una vez al boot, búsqueda
  binaria), resto de la imagen con movies.pack (el mod gana: el guest
  lee el offset appended, nunca el rango original).
- Fallback: cualquier error de indexado/meta/memoria -> log `mods: ...;
  the original image is served` y arranca como clean. Logs por archivo
  aplicado, conflicto entre mods, primera lectura, resumen.
- Límites v1.2: solo o2n-image (árbol suelto/pack se ignoran con log),
  máx 16384 archivos mod / 4096 carpetas nuevas, ruta <0x300.
  Memoria: tablas meta en RAM launcher (cap previo 48 MiB de
  image_tabs_load); heap 80 MiB, a vigilar en hardware.
- Reskins: misma ruta exacta del archivo (Tex/Model/...), cualquier
  tamaño. Randomizer RomFS: mismo mecanismo si trae árbol romfs;
  miles de archivos dentro del cap. Sin prometer hasta hardware.

## Banco
- Árbol `bridge-nsp/gondog74-mods-v12/` (copia clean v1.0 + mods en
  romfs_boot.c/romfs_io.c/boot.c/main.c telltale).
- Compila limpio devkitA64: exefs/main md5
  `0ae8b543a6e8f5c7741339a6063ef6ea`, main.npdm
  `b18598803fb376e7c71d2559fc1a9117` (igual clean). Telltale
  `OOT-GONDOG74 v1.2-mods romfs sin bridge`, strings mods: en ELF.
- Test host meta sintética: override + archivo nuevo + carpeta nueva +
  intacto, lookup hash estilo guest OK. No es prueba hardware.
- Push GitHub Licuatronix/Joycon-giro-test main `89fd3ebe`
  (README + exefs b64 + script md5). NSP: Actions > workflow existente
  > Run workflow manual (App sin permiso workflows; artefacto puede
  decir v0.6-clean). Secret PROD_KEYS ya existente.
- Paquete plano: `gondog74-mods-v12-paquete/` zip md5
  `9ca2c67aaef486599431f6124ebb5074`, mods/00-plano-col6 5 archivos
  (GameBancParam 2252, Static 327 con losa, Dynamic 751, Foliage 620,
  compound plateau 2931957 NUEVO no en romfs) + .ejemplo-reskin.

## Gate hardware (primera corrida discrimina)
1. Run workflow, instalar NSP title aparte, ini gondog74 ya copiados.
2. Copiar mods/ a oot-test/, abrir, save niño Kokiri.
3. Log: telltale v1.2-mods, `mods: 1 mod(s), 5 file(s)... 4 override,
   1 new`, first read compound. Spawn losa sin caer, caminar 4 dir,
   Y/ZR, fps vs Kokiri completo, cerrar sin negro.
4. Rollback: renombrar 00-plano-col6 -> .00-plano-col6.
Caveats: plano 5 esenciales sin verificar sobre romfs completo (banco
fue overlay mínimo+dummy), losa spam Land_SageRoom, Foliage 620 mismo
tamaño posible copia sin cambios, meta RAM sin medir en hardware.
