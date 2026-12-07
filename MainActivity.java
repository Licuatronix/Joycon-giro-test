package gmodroid.giro;

import android.app.Activity;
import android.hardware.*;
import android.os.*;
import android.view.*;
import android.widget.*;
import java.util.*;

public class MainActivity extends Activity {
    private TextView texto;
    private String resumen = "";
    private final Map<String, String> filas = new TreeMap<>();
    private final List<Runnable> bajas = new ArrayList<>();
    private final Handler reloj = new Handler(Looper.getMainLooper());
    private final Runnable pintar = new Runnable() {
        public void run() {
            StringBuilder s = new StringBuilder(resumen);
            for (Map.Entry<String, String> f : filas.entrySet())
                s.append("\n").append(f.getKey()).append("\n").append(f.getValue()).append("\n");
            texto.setText(s);
            reloj.postDelayed(this, 100);
        }
    };

    @Override public void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        texto = new TextView(this);
        texto.setTextSize(15);
        texto.setPadding(32, 48, 32, 48);
        texto.setOnClickListener(v -> escanear()); // tocar = volver a buscar
        ScrollView scroll = new ScrollView(this);
        scroll.addView(texto);
        setContentView(scroll);
    }

    @Override protected void onResume() { super.onResume(); escanear(); reloj.post(pintar); }

    @Override protected void onPause() { super.onPause(); soltar(); reloj.removeCallbacks(pintar); }

    // Que los botones del mando no cierren la app
    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        if (e.getDevice() != null && e.getDevice().getVendorId() == 0x057e) return true;
        return super.dispatchKeyEvent(e);
    }

    private void soltar() {
        for (Runnable r : bajas) r.run();
        bajas.clear();
    }

    private void escanear() {
        soltar();
        filas.clear();
        int mandos = 0;
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.getVendorId() != 0x057e) continue;
            mandos++;
            SensorManager sm = d.getSensorManager();
            escuchar(sm, Sensor.TYPE_GYROSCOPE, d.getName() + " #" + id + ", giro");
            escuchar(sm, Sensor.TYPE_ACCELEROMETER, d.getName() + " #" + id + ", acelerómetro");
        }
        resumen = "Android " + Build.VERSION.RELEASE + ". Entradas de Nintendo: " + mandos
                + "\nToca la pantalla para buscar de nuevo.\n";
    }

    private void escuchar(SensorManager sm, int tipo, String nombre) {
        Sensor s = sm.getDefaultSensor(tipo);
        if (s == null) { filas.put(nombre, "NO disponible"); return; }
        filas.put(nombre, "sensor encontrado, sin datos todavía");
        SensorEventListener oyente = new SensorEventListener() {
            int n = 0;
            public void onSensorChanged(SensorEvent e) {
                filas.put(nombre, String.format("x %.2f   y %.2f   z %.2f   (lecturas: %d)",
                        e.values[0], e.values[1], e.values[2], ++n));
            }
            public void onAccuracyChanged(Sensor x, int a) {}
        };
        sm.registerListener(oyente, s, SensorManager.SENSOR_DELAY_GAME);
        bajas.add(() -> sm.unregisterListener(oyente));
    }
}
