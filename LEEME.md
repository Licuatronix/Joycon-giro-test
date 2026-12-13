# Dos apps del teléfono en la 3DS
1. Sube todo a un repo de GitHub (respeta la ruta .github/workflows/build.yml). En Actions, descarga dual.3dsx y cópialo a sd:/3ds/.
2. En Termux: `pkg install python ffmpeg android-tools`
3. Activa Depuración inalámbrica y ejecuta `adb pair 127.0.0.1:PUERTO` y luego `adb connect 127.0.0.1:PUERTO`.
4. Descarga scrcpy-server-v3.3.4 (GitHub de Genymobile/scrcpy), renómbralo a `scrcpy-server` y ponlo junto a bridge.py.
5. `python bridge.py com.android.chrome com.android.settings` (la primera app va arriba). Nombres: `adb shell pm list packages`
6. Abre dual.3dsx en la 3DS y escribe la IP del teléfono. START+SELECT para salir.
Usa solo una red WiFi de confianza: la conexión no tiene contraseña.
