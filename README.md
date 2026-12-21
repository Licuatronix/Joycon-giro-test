# OOT-BRIDGE-NSP v0.5 — build con GitHub Actions

v0.5: bridge SIN hilo propio (tick en present, socket no bloqueante). v0.3 llenaba el cupo 96/96 hilos y el juego crasheaba en present 128.

Fork **arthur-moebios/Ounce2NX** (commit local `4f88c72`, 2026-12-18, con perfil Zelda/oot-test; NO el Ounce base 0.1.5 que falla `sdk: 58 instruction(s) the rewriter cannot translate`) con title **nuevo** `0100b21d60000000` ("OoT Bridge") y
bridge UDP dentro del runtime. No reemplaza el title oficial
`01003b3f305ea000`, no lleva exefs/romfs del juego y usa la misma carpeta
de juego que ya tienes en la SD (`switch/ounce2nx/games/<tu carpeta>/`),
sin duplicar 17 GB.

Este repo ya trae todo listo para empaquetar. Lo único que falta es tu
`prod.keys`, y va como **secret de GitHub**, nunca como archivo del repo.

## ⚠️ Antes de empezar: seguridad de tus keys

- El repo tiene que ser **PRIVADO**. Sin excepción. Si lo haces público,
  cualquiera puede copiar el workflow, y aunque el secret no se ve en la
  web, no vale el riesgo.
- Meter `prod.keys` como secret significa que GitHub la recibe para correr
  el workflow. Es tu cuenta y tu repo privado, pero es una decisión tuya:
  si no te convence, usa la vía local (`pack-nsp.sh` en tu PC, ver abajo)
  y no subas nada.
- No agregues colaboradores. Cualquiera con acceso de escritura puede
  editar el workflow y filtrar el secret.
- El workflow corre **solo a mano** (`workflow_dispatch`), sin
  `pull_request`, no imprime la key, la borra al terminar y el artefacto
  NSP se conserva solo 1 día.
- Al terminar puedes borrar el secret y hasta el repo: el NSP ya quedó
  en tu PC.

## Pasos

1. **Crea un repo privado vacío** en GitHub (sin README, sin .gitignore).
2. **Sube el contenido de esta carpeta** (no el zip) a la raíz del repo.
   Tiene que quedar así, con `.github/` en la raíz:

   ```
   .github/workflows/build-nsp.yml
   exefs/main
   exefs/main.npdm
   control/control.nacp
   oot-bridge/config.txt
   scripts/build-hacbrewpack.sh
   pack-nsp.sh
   receptor-oot-v0.2.apk
   README.md
   ```

   Por web: "uploading an existing file" y arrastras todo (ojo: la web a
   veces ignora carpetas que empiezan con punto; si `.github` no sube,
   usa git). Por git:

   ```sh
   cd oot-bridge-nsp
   git init -b main
   git add -A
   git commit -m "OOT-BRIDGE-NSP v0.5 fork"
   git remote add origin https://github.com/<tu-usuario>/<tu-repo>.git
   git push -u origin main
   ```

3. **Crea el secret**: en el repo, `Settings` → `Secrets and variables`
   → `Actions` → `New repository secret`.
   - Name: `PROD_KEYS`
   - Secret: pega el **contenido completo** de tu `prod.keys`.
   - (Alternativa si el pegado se rompe: secret `PROD_KEYS_B64` con el
     archivo codificado en base64 en una sola línea.)
4. **Corre el workflow**: pestaña `Actions` → si pide habilitar workflows,
   habilita → `Build OOT-BRIDGE-NSP v0.5` → `Run workflow`.
5. **Descarga el artefacto**: al terminar en verde, entra a la corrida y
   baja el artefacto `OOT-BRIDGE-NSP-v0.5` (zip con
   `OOT-BRIDGE-NSP-v0.5.nsp` + su `.md5`). Dura 1 día.
6. **Borra el secret** (`Settings` → `Secrets and variables` → `Actions`
   → papelera en `PROD_KEYS`) y, si quieres, el repo entero.

Si el workflow falla con "Falta el secret", el nombre no calza exacto:
tiene que ser `PROD_KEYS` en mayúsculas. Si falla con "no parece un
prod.keys", pegaste otra cosa o el archivo quedó truncado.

## Instalación en la Switch

1. Instala `OOT-BRIDGE-NSP-v0.5.nsp` con DBI/Tinfoil. Aparece el title
   nuevo "OoT Bridge" junto al oficial; el oficial no se reemplaza.
2. Copia `oot-bridge/config.txt` a `sd:/oot-bridge/config.txt` y pon la
   IP que muestra el receptor Android (puerto 31417). La IP que trae el
   archivo es de una corrida anterior, cámbiala por la tuya.
3. Instala `receptor-oot-v0.2.apk` en el A14, misma Wi-Fi, ábrelo.
4. Abre "OoT Bridge", carga/crea partida y camina. El receptor debe
   mostrar `OOT-BRIDGE-NSP v0.5`, `link_valid=1` y la posición moviéndose.
5. Log: `sd:/oot-bridge/log.txt`.

**Save:** title distinto = save distinto. El nuevo arranca con save vacío
y tu save oficial no se toca. Para usar tu partida: tras el primer
arranque del nuevo (para que cree su save), copia el save con JKSV/DBI de
`01003b3f305ea000` a `0100b21d60000000`.

**Qué discrimina esta corrida:**

- Paquetes `link_valid=1` con posición que se mueve = ruta ganadora:
  bridge sin subsdk, sin contents, sin SaltyNX.
- Paquetes `link_valid=0` en gameplay = UDP ok, offsets/ruta de Link mal.
- No arranca con el mismo error sdk/rewriter = esta base fork tampoco
  calza con tu carpeta; pasa foto/log. Si arranca pero rinde distinto,
  es el commit del fork vs tu base modificada; el oficial queda intacto.
  Tu `game.ini`/`settings.ini` de la SD no se tocan: el runtime nuevo
  lee la misma carpeta `oot-test`.

**Rollback:** borra el title `0100b21d60000000` y `sd:/oot-bridge/`. El
oficial, su save y la carpeta de juego quedan como estaban.

## Vía local (sin GitHub, sin subir keys a ningún lado)

Con `hacbrewpack` instalado y tu `prod.keys` junto a esta carpeta:

```sh
bash pack-nsp.sh prod.keys
# NSP resultante en nsp/
```

## Verificación de archivos

| Archivo | md5 |
|---|---|
| `exefs/main` | `1e17d3de1f999ea21ef336a4481fccd9` |
| `exefs/main.npdm` | `c3e240bcd9ef75d8adf80f87b2b04d30` |
| `control/control.nacp` | `124517b4fe627ae2180993a5af5243c0` |
| `receptor-oot-v0.2.apk` | `223451610855f2ea6533d91e9c1fc14d` |

`scripts/build-hacbrewpack.sh` es el script de Ounce2NX: compila
hacBrewPack en un commit fijado contra Mbed TLS 2.16.12 con SHA-256
verificado. El repo no contiene keys, NSP ni archivos del juego.
