package gmodroid.manos;

import android.Manifest;
import android.app.AlertDialog;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.widget.EditText;
import android.widget.LinearLayout;
import java.net.HttpURLConnection;
import java.net.URL;
import org.json.JSONArray;
import org.json.JSONObject;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.*;
import android.hardware.camera2.CaptureRequest;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.util.Range;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import androidx.activity.ComponentActivity;
import androidx.camera.camera2.interop.Camera2Interop;
import androidx.camera.core.CameraSelector;
import androidx.camera.core.ImageAnalysis;
import androidx.camera.core.ImageProxy;
import androidx.camera.core.Preview;
import androidx.camera.lifecycle.ProcessCameraProvider;
import androidx.camera.view.PreviewView;
import com.google.mediapipe.framework.image.BitmapImageBuilder;
import com.google.mediapipe.tasks.components.containers.NormalizedLandmark;
import com.google.mediapipe.tasks.core.BaseOptions;
import com.google.mediapipe.tasks.core.Delegate;
import com.google.mediapipe.tasks.vision.core.RunningMode;
import com.google.mediapipe.tasks.vision.handlandmarker.HandLandmarker;
import com.google.mediapipe.tasks.vision.handlandmarker.HandLandmarkerResult;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Executors;
import org.opencv.android.OpenCVLoader;
import org.opencv.android.Utils;
import com.google.mediapipe.tasks.components.containers.Landmark;
import org.opencv.calib3d.Calib3d;
import org.opencv.core.CvType;
import org.opencv.core.Mat;
import org.opencv.core.MatOfDouble;
import org.opencv.core.MatOfPoint2f;
import org.opencv.core.MatOfPoint3f;
import org.opencv.core.Point;
import org.opencv.core.Point3;
import org.opencv.imgproc.Imgproc;
import org.opencv.objdetect.ArucoDetector;
import org.opencv.objdetect.Objdetect;

// La imagen va a su ritmo; las manos se detectan en segundo plano y se suavizan
public class MainActivity extends ComponentActivity {
    private HandLandmarker detector;
    private ArucoDetector aruco;
    private volatile boolean porMarcadores;
    private PreviewView previa;
    private Capa capa;
    private long desde;
    private int detecciones;

    // Una detección: posición, distancia, velocidad por ms y hora de la imagen
    static class Muestra {
        float x, y, cm, ang;
        float[] s = {1, 0, 0}, f = {0, -1, 0};
        long t;
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        previa = new PreviewView(this);
        previa.setScaleType(PreviewView.ScaleType.FIT_CENTER);
        previa.setImplementationMode(PreviewView.ImplementationMode.COMPATIBLE);
        capa = new Capa(this);
        capa.rueda = presionado;
        capa.setOnTouchListener((v, ev) -> {
            if (capa.esperando && ev.getX() < 300 && ev.getY() > v.getHeight() - 150) finish();
            return true;
        });
        pedirDatos();
        SensorManager sm = getSystemService(SensorManager.class);
        sm.registerListener(new SensorEventListener() {
            public void onSensorChanged(SensorEvent ev) {
                float[] r = new float[9];
                SensorManager.getRotationMatrixFromVector(r, ev.values);
                // hacia dónde mira la cámara trasera
                cabeza[0] = (float) -Math.toDegrees(Math.atan2(-r[2], -r[5]));
                cabeza[1] = (float) Math.toDegrees(Math.asin(Math.max(-1, Math.min(1, -r[8]))));
            }
            public void onAccuracyChanged(Sensor x, int a) {}
        }, sm.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR), SensorManager.SENSOR_DELAY_GAME);
        FrameLayout raiz = new FrameLayout(this);
        raiz.addView(previa, new FrameLayout.LayoutParams(640, 480)); // queda tapada por la capa
        capa.previa = previa;
        raiz.addView(capa);
        setContentView(raiz);
        if (OpenCVLoader.initLocal())
            aruco = new ArucoDetector(Objdetect.getPredefinedDictionary(Objdetect.DICT_4X4_50));
        detector = HandLandmarker.createFromOptions(this, HandLandmarker.HandLandmarkerOptions.builder()
                .setBaseOptions(BaseOptions.builder()
                        .setModelAssetPath("hand_landmarker.task")
                        .setDelegate(Delegate.CPU)
                        .build())
                .setRunningMode(RunningMode.VIDEO)
                .setNumHands(2)
                .setMinHandDetectionConfidence(0.4f)
                .setMinHandPresenceConfidence(0.4f)
                .setMinTrackingConfidence(0.4f)
                .build());
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) abrirCamara();
        else requestPermissions(new String[]{Manifest.permission.CAMERA}, 1);
    }

    @Override public void onRequestPermissionsResult(int codigo, String[] permisos, int[] r) {
        super.onRequestPermissionsResult(codigo, permisos, r);
        if (r.length > 0 && r[0] == PackageManager.PERMISSION_GRANTED) abrirCamara();
    }

    private void abrirCamara() {
        var futuro = ProcessCameraProvider.getInstance(this);
        futuro.addListener(() -> {
            try {
                Preview imagen = new Preview.Builder().build();
                imagen.setSurfaceProvider(previa.getSurfaceProvider());
                ImageAnalysis.Builder b = new ImageAnalysis.Builder()
                        .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_RGBA_8888);
                new Camera2Interop.Extender<>(b).setCaptureRequestOption(
                        CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(30, 30));
                ImageAnalysis analisis = b.build();
                analisis.setAnalyzer(Executors.newSingleThreadExecutor(), this::analizar);
                futuro.get().bindToLifecycle(this, CameraSelector.DEFAULT_BACK_CAMERA, imagen, analisis);
            } catch (Exception e) {
                capa.estado = "Cámara: " + e.getMessage();
            }
        }, getMainExecutor());
    }

    private void analizar(ImageProxy img) {
        long t0 = SystemClock.uptimeMillis();
        ImageProxy.PlaneProxy plano = img.getPlanes()[0];
        Bitmap crudo = Bitmap.createBitmap(plano.getRowStride() / plano.getPixelStride(),
                img.getHeight(), Bitmap.Config.ARGB_8888);
        crudo.copyPixelsFromBuffer(plano.getBuffer());
        Matrix giro = new Matrix();
        giro.postRotate(img.getImageInfo().getRotationDegrees());
        Bitmap foto = Bitmap.createBitmap(crudo, 0, 0, img.getWidth(), img.getHeight(), giro, true);
        img.close();

        capa.ancho = foto.getWidth();
        capa.alto = foto.getHeight();
        if (porMarcadores) buscarMarcadores(foto, t0);
        else buscarManos(foto, t0);

        long ahora = SystemClock.uptimeMillis();
        detecciones++;
        if (ahora - desde >= 1000) {
            capa.estado = Math.round(detecciones * 1000f / (ahora - desde)) + " detecciones/s, " + (porMarcadores ? "marcadores, " : "manos, ")
                    + (ahora - t0) + " ms";
            detecciones = 0;
            desde = ahora;
        }
    }

    private void buscarManos(Bitmap foto, long t0) {
        HandLandmarkerResult r = detector.detectForVideo(new BitmapImageBuilder(foto).build(), t0);
        int w = foto.getWidth(), h = foto.getHeight();
        List<Muestra> nuevas = new ArrayList<>();
        for (int i = 0; i < r.landmarks().size(); i++) {
            List<NormalizedLandmark> m = r.landmarks().get(i);
            List<Landmark> g = r.worldLandmarks().get(i);
            Muestra n = new Muestra();
            n.x = m.get(0).x();
            n.y = m.get(0).y();
            n.cm = (float) (0.75 * w / Math.max(dist(m, 0, 9, w, h) / 9.0, dist(m, 5, 17, w, h) / 6.5));
            n.ang = (float) Math.toDegrees(Math.atan2((m.get(9).x() - n.x) * w, (n.y - m.get(9).y()) * h));
            n.t = t0;
            n.s = new float[]{g.get(5).x() - g.get(17).x(), g.get(5).y() - g.get(17).y(), g.get(5).z() - g.get(17).z()};
            n.f = new float[]{g.get(9).x() - g.get(0).x(), g.get(9).y() - g.get(0).y(), g.get(9).z() - g.get(0).z()};
            unitario(n.s);
            unitario(n.f);
            nuevas.add(n);
        }
        asignar(nuevas, t0);
    }

    // Pares = izquierda, impares = derecha. 0-1 dorso, 2-3 palma, 4-5 costado interior
    private void buscarMarcadores(Bitmap foto, long t) {
        Mat color = new Mat(), gris = new Mat(), ids = new Mat();
        Utils.bitmapToMat(foto, color);
        Imgproc.cvtColor(color, gris, Imgproc.COLOR_RGBA2GRAY);
        List<Mat> esquinas = new ArrayList<>();
        aruco.detectMarkers(gris, esquinas, ids);
        Muestra[] mejor = new Muestra[2];
        double[] frente = new double[2];
        for (int i = 0; i < esquinas.size(); i++) {
            int id = (int) ids.get(i, 0)[0];
            double[][] p = new double[4][];
            double cx = 0, cy = 0;
            for (int k = 0; k < 4; k++) {
                p[k] = esquinas.get(i).get(0, k);
                cx += p[k][0] / 4;
                cy += p[k][1] / 4;
            }
            esquinas.get(i).release();
            if (id < 0 || id > 5) continue;
            int mano = id % 2;
            double real = id < 4 ? 5 : 3.5; // lado impreso en cm
            double lado = 0, area = 0;
            for (int k = 0; k < 4; k++) {
                int j = (k + 1) % 4;
                lado = Math.max(lado, Math.hypot(p[j][0] - p[k][0], p[j][1] - p[k][1]));
                area += p[k][0] * p[j][1] - p[j][0] * p[k][1];
            }
            // Si se ven varios de una mano, gana el que está más de frente
            double nota = Math.abs(area) / 2 / (real * real);
            if (nota <= frente[mano]) continue;
            frente[mano] = nota;
            double pxPorCm = lado / real;
            double ang = Math.atan2(p[1][1] - p[0][1], p[1][0] - p[0][0]);
            double bajar = pxPorCm * 4.5; // hasta la muñeca
            Muestra n = new Muestra();
            n.x = (float) ((cx - Math.sin(ang) * bajar) / foto.getWidth());
            n.y = (float) ((cy + Math.cos(ang) * bajar) / foto.getHeight());
            n.cm = (float) (0.75 * foto.getWidth() / pxPorCm);
            n.ang = (float) Math.toDegrees(ang);
            n.t = t;
            orientar(n, p, id, foto.getWidth(), foto.getHeight());
            mejor[mano] = n;
        }
        for (int m = 0; m < 2; m++)
            if (mejor[m] != null) capa.muestras[m] = mejor[m];
        color.release();
        gris.release();
        ids.release();
    }

    // Rotación 3D a partir de las cuatro esquinas del marcador
    private static void orientar(Muestra n, double[][] p, int id, int w, int h) {
        MatOfPoint3f modelo = new MatOfPoint3f(new Point3(-1, 1, 0), new Point3(1, 1, 0),
                new Point3(1, -1, 0), new Point3(-1, -1, 0));
        MatOfPoint2f vistos = new MatOfPoint2f(new Point(p[0][0], p[0][1]), new Point(p[1][0], p[1][1]),
                new Point(p[2][0], p[2][1]), new Point(p[3][0], p[3][1]));
        Mat k = Mat.eye(3, 3, CvType.CV_64F), rvec = new Mat(), tvec = new Mat(), r = new Mat();
        k.put(0, 0, 0.75 * w, 0, w / 2.0, 0, 0.75 * w, h / 2.0, 0, 0, 1);
        if (Calib3d.solvePnP(modelo, vistos, k, new MatOfDouble(), rvec, tvec, false, Calib3d.SOLVEPNP_IPPE_SQUARE)) {
            Calib3d.Rodrigues(rvec, r);
            int cara = id / 2;
            // dorso: eje x del marcador; palma: invertido; interior: su normal
            int columna = cara == 2 ? 2 : 0;
            float signo = cara == 1 || (cara == 2 && id % 2 == 1) ? -1 : 1;
            for (int i = 0; i < 3; i++) {
                n.s[i] = signo * (float) r.get(i, columna)[0];
                n.f[i] = (float) r.get(i, 1)[0];
            }
        }
        modelo.release();
        vistos.release();
        k.release();
        rvec.release();
        tvec.release();
        r.release();
    }

    static void unitario(float[] v) {
        float l = (float) Math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l < 1e-6f) return;
        for (int i = 0; i < 3; i++) v[i] /= l;
    }

    // Cada mano sigue siendo la misma mientras se mueva cerca de donde estaba
    private void asignar(List<Muestra> n, long t) {
        Muestra izq = capa.muestras[0], der = capa.muestras[1];
        if (izq != null && t - izq.t > 600) izq = null;
        if (der != null && t - der.t > 600) der = null;
        if (n.size() >= 2) {
            Muestra a = n.get(0), b = n.get(1);
            boolean directo = izq == null && der == null ? a.x <= b.x
                    : lejos(a, izq) + lejos(b, der) <= lejos(b, izq) + lejos(a, der);
            capa.muestras[0] = directo ? a : b;
            capa.muestras[1] = directo ? b : a;
        } else if (n.size() == 1) {
            Muestra a = n.get(0);
            int lado;
            if (Math.min(lejos(a, izq), lejos(a, der)) < 0.25) lado = lejos(a, izq) <= lejos(a, der) ? 0 : 1;
            else if (izq != null && der == null) lado = 1;
            else if (der != null && izq == null) lado = 0;
            else lado = a.x < 0.5f ? 0 : 1; // mano nueva: según la mitad de la imagen
            capa.muestras[lado] = a;
        }
    }

    private static double lejos(Muestra a, Muestra b) {
        return b == null ? 0.3 : Math.hypot(a.x - b.x, a.y - b.y);
    }

    // ---------- Joy-Cons: mantener el stick presionado y moverlo ----------
    private final boolean[] presionado = new boolean[2], elegido = new boolean[2];
    private final float[][] stick = new float[2][2];

    private static int ladoMando(InputDevice d) {
        if (d == null || d.getVendorId() != 0x057e) return -1;
        return d.getProductId() == 0x2006 ? 0 : d.getProductId() == 0x2007 ? 1 : -1;
    }

    private int ejeMenu;

    @Override public void onWindowFocusChanged(boolean foco) {
        super.onWindowFocusChanged(foco);
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        int l = ladoMando(e.getDevice());
        if (l < 0) return super.dispatchKeyEvent(e);
        int k = e.getKeyCode(), sc = e.getScanCode();
        boolean abajo = e.getAction() == KeyEvent.ACTION_DOWN && e.getRepeatCount() == 0;
        capa.boton = KeyEvent.keyCodeToString(k) + " (" + sc + ")";
        if (e.getAction() == KeyEvent.ACTION_UP) teclas.remove(sc); else teclas.add(sc);
        if (capa.esperando) {
            if (sc == 305 && abajo && joycons()) { capa.esperando = false; teclas.clear(); recalibrar(); }
            return true;
        }
        // Botón de captura del Joy-Con izquierdo
        boolean esMenu = sc == 309 || (l == 0 && k == KeyEvent.KEYCODE_BUTTON_MODE);
        if (l == 1 && sc == 305 && abajo && capa.menu >= 0 && capa.apuntado >= 0) {
            capa.sel = capa.apuntado;
            activar();
        } else if (esMenu) {
            if (abajo) alternarMenu(l);
        } else if (k == KeyEvent.KEYCODE_BUTTON_THUMBL || k == KeyEvent.KEYCODE_BUTTON_THUMBR) {
            if (abajo && capa.menu == l) activar();
            else if (abajo) {
                presionado[l] = !presionado[l];
                elegirPose(l);
            }
        }
        return true;
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent e) {
        int l = ladoMando(e.getDevice());
        if (l < 0) return super.dispatchGenericMotionEvent(e);
        int[][] pares = {{MotionEvent.AXIS_X, MotionEvent.AXIS_Y}, {MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ},
                {MotionEvent.AXIS_RX, MotionEvent.AXIS_RY}};
        float x = 0, y = 0;
        for (int[] p : pares) {
            float px = e.getAxisValue(p[0]), py = e.getAxisValue(p[1]);
            if (Math.hypot(px, py) > Math.hypot(x, y)) { x = px; y = py; }
        }
        stick[l][0] = x;
        stick[l][1] = y;
        if (capa.menu == l) {
            int dir = y > 0.6f ? 1 : y < -0.6f ? -1 : 0;
            int n = capa.opciones.length;
            if (dir != 0 && dir != ejeMenu) capa.sel = (capa.sel + dir + n) % n;
            ejeMenu = dir;
        } else elegirPose(l);
        return true;
    }

    private void alternarMenu(int l) {
        capa.menu = capa.menu == l ? -1 : l;
        capa.sel = 0;
        ejeMenu = 0;
        presionado[l] = false;
    }

    private void activar() {
        if (capa.sel == 0) capa.vr = !capa.vr;
        else if (capa.sel == 1) capa.camara = !capa.camara;
        else if (capa.sel == 2) capa.separacion -= 15;
        else if (capa.sel == 3) capa.separacion += 15;
        else if (capa.sel == 4) {
            if (aruco == null) { capa.estado = "OpenCV no cargó"; return; }
            porMarcadores = !porMarcadores;
            capa.opciones[4] = porMarcadores ? "Rastreo: marcadores" : "Rastreo: manos";
            capa.muestras[0] = capa.muestras[1] = null;
        } else if (capa.sel == 5) {
            recalibrar();
            capa.menu = -1;
        } else capa.menu = -1;
    }

    private void elegirPose(int l) {
        float x = l == 0 ? -stick[l][0] : stick[l][0], y = stick[l][1]; // izquierda en espejo
        if (!presionado[l] || Math.hypot(x, y) < 0.6) return;
        int sector = ((int) Math.round(Math.atan2(x, -y) / (Math.PI / 4)) + 8) % 8;
        if (Capa.RUEDA[sector] >= 0) capa.pose[l] = Capa.RUEDA[sector];
    }

    private float inclinacion0;
    private int calibracion, calPrevia = -1;
    private float base;

    private void recalibrar() {
        inclinacion0 = cabeza[1];
        calibracion++;
    }

    private final java.util.Set<Integer> teclas = java.util.concurrent.ConcurrentHashMap.newKeySet();
    private final float[] cabeza = new float[2];
    private final String id = "j" + Long.toString((long) (Math.random() * 1e9), 36);

    private boolean joycons() {
        boolean[] hay = new boolean[2];
        for (int d : InputDevice.getDeviceIds()) {
            int l = ladoMando(InputDevice.getDevice(d));
            if (l >= 0) hay[l] = true;
        }
        return hay[0] && hay[1];
    }

    private void pedirDatos() {
        LinearLayout caja = new LinearLayout(this);
        caja.setOrientation(LinearLayout.VERTICAL);
        EditText ip = new EditText(this), nombre = new EditText(this);
        ip.setHint("IP de la PC, ej. 192.168.1.5");
        nombre.setHint("Tu nombre");
        caja.addView(ip);
        caja.addView(nombre);
        new AlertDialog.Builder(this).setView(caja).setCancelable(false)
                .setPositiveButton("Jugar en VR", (d, w) -> {
                    String n = nombre.getText().toString().trim();
                    conectar(ip.getText().toString().trim(), n.substring(0, Math.min(15, n.length())) + " (vr)");
                }).show();
    }

    private void conectar(String ip, String nombre) {
        new Thread(() -> {
            while (!isDestroyed()) {
                capa.listos = joycons();
                try {
                    byte[] cuerpo = datos(nombre).toString().getBytes("UTF-8");
                    HttpURLConnection c = (HttpURLConnection) new URL("http://" + ip + ":8080/control").openConnection();
                    c.setConnectTimeout(1000);
                    c.setReadTimeout(1000);
                    c.setDoOutput(true);
                    c.getOutputStream().write(cuerpo);
                    c.getInputStream().close();
                    SystemClock.sleep(50);
                } catch (Exception e) {
                    capa.estado = "Sin conexión con el servidor";
                    SystemClock.sleep(500);
                }
            }
        }).start();
    }

    // Reparto de botones. Con el stick presionado no actúan L, R, ZL, ZR ni ese stick
    private JSONObject datos(String nombre) throws Exception {
        JSONObject j = new JSONObject().put("id", id).put("nombre", nombre);
        if (capa.esperando) return j;
        float hy = cabeza[0];
        if (calPrevia != calibracion) { base = hy; calPrevia = calibracion; }
        float rel = ((hy - base) % 360 + 540) % 360 - 180;
        if (Math.abs(rel) > 90) { base = hy; rel = 0; }
        capa.frente = rel;
        j.put("vr", true).put("hy", hy).put("hp", cabeza[1] - inclinacion0).put("cal", calibracion);
        if (!presionado[0] && capa.menu < 0) j.put("x", stick[0][0]).put("y", -stick[0][1]);
        if (!presionado[1]) j.put("lx", stick[1][0]);
        j.put("next", teclas.contains(547) || teclas.contains(545));
        j.put("prev", teclas.contains(546) || teclas.contains(544));
        j.put("use", capa.menu < 0 && teclas.contains(305));
        j.put("jump", teclas.contains(304)).put("light", teclas.contains(307)).put("reload", teclas.contains(308));
        if (!presionado[0] && !presionado[1]) {
            j.put("last", teclas.contains(310)).put("crouch", teclas.contains(311));
            j.put("attack", teclas.contains(312)).put("attack2", teclas.contains(313));
        }
        for (int l = 0; l < 2; l++) {
            Muestra m = capa.muestras[l];
            if (m != null && SystemClock.uptimeMillis() - m.t < 400)
                j.put(l == 0 ? "mi" : "md", new JSONArray().put(m.x).put(m.y).put(m.cm));
        }
        return j;
    }

    private static double dist(List<NormalizedLandmark> m, int a, int b, int w, int h) {
        return Math.hypot((m.get(a).x() - m.get(b).x()) * w, (m.get(a).y() - m.get(b).y()) * h);
    }

    // Dibuja las manos cuadradas en cada refresco de pantalla
    static class Capa extends View {
        final Muestra[] muestras = new Muestra[2];
        final int[] pose = new int[2];
        volatile boolean esperando = true, listos;
        // sectores desde arriba en sentido horario (-1 = vacío)
        static final int[] RUEDA = {1, 5, 2, 6, 4, 0, 3, -1};
        boolean[] rueda;
        volatile float frente; // grados entre la mirada y el cuerpo
        final String[] opciones = {"Modo VR sí/no", "Cámara sí/no", "Juntar ojos", "Separar ojos", "Rastreo: manos", "Recalibrar cabeza", "Cerrar"};
        int menu = -1, sel;
        boolean vr = true, camara = true;
        float separacion;
        PreviewView previa;
        private Bitmap foto;
        private long ultimaFoto;
        private final float[][] ancla = {{0.35f, 0.5f, 40}, {0.65f, 0.5f, 40}};
        private final float[][] rot = {{1, 0, 0, 0, -1, 0}, {1, 0, 0, 0, -1, 0}};
        int apuntado = -1;
        String boton = "-";
        volatile String estado = "Iniciando…";
        volatile int ancho = 480, alto = 360;
        private final String[] nombres = {"abierta", "apuntar", "puño", "paz", "pulgar arriba", "rock", "pistola"};
        // pulgar, índice, medio, anular, meñique
        private final int[][] dedos = {{1, 1, 1, 1, 1}, {0, 1, 0, 0, 0}, {0, 0, 0, 0, 0}, {0, 1, 1, 0, 0}, {1, 0, 0, 0, 0}, {0, 1, 0, 0, 1}, {1, 1, 0, 0, 0}};
        private final float[][] pos = new float[2][];
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        private long antes;

        Capa(Context c) { super(c); p.setTextSize(36); }

        @Override protected void onDraw(Canvas c) {
            long ahora = SystemClock.uptimeMillis();
            float mezcla = (float) (1 - Math.exp(-(ahora - antes) / 50.0));
            antes = ahora;
            for (int l = 0; l < 2; l++) {
                Muestra m = muestras[l];
                if (m == null || ahora - m.t > 350) { pos[l] = null; continue; }
                if (pos[l] == null) pos[l] = new float[]{m.x, m.y, m.cm, m.ang};
                pos[l][0] += mezcla * (m.x - pos[l][0]);
                pos[l][1] += mezcla * (m.y - pos[l][1]);
                pos[l][2] += mezcla * (m.cm - pos[l][2]);
                pos[l][3] += mezcla * (((m.ang - pos[l][3] + 540) % 360) - 180);
                ancla[l][0] = pos[l][0];
                ancla[l][1] = pos[l][1];
                ancla[l][2] = pos[l][2];
                for (int k = 0; k < 3; k++) {
                    rot[l][k] += mezcla * (m.s[k] - rot[l][k]);
                    rot[l][3 + k] += mezcla * (m.f[k] - rot[l][3 + k]);
                }
            }
            if (camara && previa != null && ahora - ultimaFoto >= 33) {
                foto = previa.getBitmap();
                ultimaFoto = ahora;
            }
            c.drawColor(Color.BLACK);
            apuntado = -1;
            if (esperando) {
                p.setColor(Color.WHITE);
                p.setTextAlign(Paint.Align.CENTER);
                p.setTextSize(64);
                c.drawText("Iniciando modo VR...", getWidth() / 2f, getHeight() / 2f - 50, p);
                p.setTextSize(38);
                c.drawText(listos ? "Joy-Cons detectados, oprime A para continuar" : "Buscando Joy-Cons",
                        getWidth() / 2f, getHeight() / 2f + 30, p);
                c.drawText("< Atrás", 110, getHeight() - 40, p);
                postInvalidateOnAnimation();
                return;
            }
            if (vr) {
                float mitad = getWidth() / 2f;
                for (int i = 0; i < 2; i++) {
                    c.save();
                    c.clipRect(i * mitad, 0, (i + 1) * mitad, getHeight());
                    ojo(c, i * mitad + (i == 0 ? -separacion : separacion), mitad);
                    c.restore();
                }
            } else ojo(c, 0, getWidth());
            postInvalidateOnAnimation();
        }

        // Todo lo que ve un ojo
        private void ojo(Canvas c, float borde, float anchoOjo) {
            float s = Math.min(anchoOjo / ancho, getHeight() / (float) alto);
            float w = ancho * s, h = alto * s;
            float x0 = borde + (anchoOjo - w) / 2, y0 = (getHeight() - h) / 2;
            if (camara && foto != null) c.drawBitmap(foto, null, new RectF(x0, y0, x0 + w, y0 + h), null);

            for (int l = 0; l < 2; l++) {
                if (pos[l] == null) continue;
                float u = Math.max(30, Math.min(250, 0.75f * ancho * 9 / pos[l][2] * s));
                c.save();
                c.translate(x0 + pos[l][0] * w, y0 + pos[l][1] * h);
                c.rotate(pos[l][3]);
                c.scale(u, u);
                mano(c, l, dedos[pose[l]], pose[l] == 4);
                c.restore();
            }

            // Indicador inferior: qué pose hace cada mano
            float t = w / 32;
            p.setTextSize(t);
            p.setTextAlign(Paint.Align.CENTER);
            for (int l = 0; l < 2; l++) {
                float cx = x0 + w * (l == 0 ? 0.36f : 0.64f), base = y0 + h - t * 1.8f;
                p.setColor(0x99000000);
                c.drawRoundRect(cx - w * 0.12f, base - t * 4, cx + w * 0.12f, base + t * 1.5f, t, t, p);
                c.save();
                c.translate(cx, base);
                c.scale(t * 1.6f, t * 1.6f);
                mano(c, l, dedos[pose[l]], pose[l] == 4);
                c.restore();
                p.setColor(Color.WHITE);
                c.drawText(nombres[pose[l]], cx, base + t * 1.1f, p);
            }

            // Flecha: hacia dónde está el frente del bot (arriba = donde miras)
            float fy = y0 + h - t * 8;
            p.setColor(0x99000000);
            c.drawCircle(x0 + w / 2, fy, t * 1.7f, p);
            c.save();
            c.translate(x0 + w / 2, fy);
            c.rotate(frente);
            c.scale(t, t);
            android.graphics.Path flecha = new android.graphics.Path();
            flecha.moveTo(0, -1.5f);
            flecha.lineTo(1, 0);
            flecha.lineTo(0.35f, 0);
            flecha.lineTo(0.35f, 1.3f);
            flecha.lineTo(-0.35f, 1.3f);
            flecha.lineTo(-0.35f, 0);
            flecha.lineTo(-1, 0);
            flecha.close();
            p.setColor(0xff69f0ae);
            c.drawPath(flecha, p);
            c.restore();
            p.setColor(Color.WHITE);
            c.drawText("frente", x0 + w / 2, fy + t * 2.8f, p);

            if (menu >= 0) menu3d(c, menu, x0, y0, w, h, s);
            for (int l = 0; l < 2; l++)
                if (rueda[l]) rueda(c, l, x0, y0, w, h);

            p.setColor(Color.WHITE);
            c.drawText(estado + " | " + boton, x0 + w / 2, y0 + t * 1.3f, p);
        }

        // Panel en perspectiva que sigue la rotación de la mano
        private void menu3d(Canvas c, int l, float x0, float y0, float w, float h, float s) {
            // Eje horizontal (U) y vertical (V) del panel, con algo de resistencia a quedar de canto
            float[] u = {rot[l][0] * 0.75f + 0.25f, rot[l][1] * 0.75f, rot[l][2] * 0.75f};
            float[] v = {-rot[l][3] * 0.75f, -rot[l][4] * 0.75f + 0.25f, -rot[l][5] * 0.75f};
            unitario(u);
            float punto = u[0] * v[0] + u[1] * v[1] + u[2] * v[2];
            for (int i = 0; i < 3; i++) v[i] -= punto * u[i];
            unitario(v);
            // Si se vería por detrás, se voltea para que el texto no salga en espejo
            if (u[0] * v[1] - u[1] * v[0] < 0) for (int i = 0; i < 3; i++) u[i] = -u[i];

            float foco = 0.75f * ancho;
            float z = Math.max(28, Math.min(50, ancla[l][2]));
            float cx = (ancla[l][0] - 0.5f) * ancho / foco * z + (l == 0 ? 13 : -13);
            float cy = (ancla[l][1] - 0.5f) * alto / foco * z - 4;
            float medioAncho = 8, medioAlto = opciones.length * 1.3f;
            int[][] esquina = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
            float[] dst = new float[8];
            for (int i = 0; i < 4; i++) {
                float a = esquina[i][0] * medioAncho, b = esquina[i][1] * medioAlto;
                float zz = Math.max(10, z + u[2] * a + v[2] * b);
                dst[2 * i] = x0 + w / 2 + (cx + u[0] * a + v[0] * b) * foco / zz * s;
                dst[2 * i + 1] = y0 + h / 2 + (cy + u[1] * a + v[1] * b) * foco / zz * s;
            }
            // Mantener el panel dentro de la vista
            float minX = Math.min(Math.min(dst[0], dst[2]), Math.min(dst[4], dst[6]));
            float maxX = Math.max(Math.max(dst[0], dst[2]), Math.max(dst[4], dst[6]));
            float minY = Math.min(Math.min(dst[1], dst[3]), Math.min(dst[5], dst[7]));
            float maxY = Math.max(Math.max(dst[1], dst[3]), Math.max(dst[5], dst[7]));
            float dx = minX < x0 ? x0 - minX : maxX > x0 + w ? x0 + w - maxX : 0;
            float dy = minY < y0 ? y0 - minY : maxY > y0 + h ? y0 + h - maxY : 0;
            for (int i = 0; i < 8; i += 2) { dst[i] += dx; dst[i + 1] += dy; }

            float alturaFila = 170, total = alturaFila * opciones.length;
            Matrix plano = new Matrix(), inversa = new Matrix();
            if (!plano.setPolyToPoly(new float[]{0, 0, 1000, 0, 1000, total, 0, total}, 0, dst, 0, 4)) return;

            // Puntero de la mano derecha en pose "apuntar"
            float[] cursor = null, punta = null;
            if (pose[1] == 1 && pos[1] != null) {
                float um = Math.max(30, Math.min(250, 0.75f * ancho * 9 / pos[1][2] * s));
                float co = (float) Math.cos(Math.toRadians(pos[1][3])), se = (float) Math.sin(Math.toRadians(pos[1][3]));
                float lx = -0.375f, ly = -1.94f; // punta del índice derecho
                punta = new float[]{x0 + pos[1][0] * w + um * (lx * co - ly * se),
                        y0 + pos[1][1] * h + um * (lx * se + ly * co)};
                cursor = new float[]{punta[0] + se * um * 1.2f, punta[1] - co * um * 1.2f};
                if (plano.invert(inversa)) {
                    float[] q = cursor.clone();
                    inversa.mapPoints(q);
                    if (q[0] >= 0 && q[0] < 1000 && q[1] >= 0 && q[1] < total) {
                        apuntado = (int) (q[1] / alturaFila);
                        sel = apuntado;
                    }
                }
            }

            c.save();
            c.concat(plano);
            p.setColor(0xee1c2430);
            c.drawRoundRect(0, 0, 1000, total, 50, 50, p);
            p.setTextSize(85);
            for (int i = 0; i < opciones.length; i++) {
                if (i == sel) {
                    p.setColor(0xff3d6fd1);
                    c.drawRect(0, i * alturaFila, 1000, (i + 1) * alturaFila, p);
                }
                p.setColor(Color.WHITE);
                c.drawText(opciones[i], 500, i * alturaFila + 115, p);
            }
            c.restore();

            if (cursor != null) {
                p.setColor(0xffff5252);
                p.setStrokeWidth(5);
                c.drawLine(punta[0], punta[1], cursor[0], cursor[1], p);
                c.drawCircle(cursor[0], cursor[1], 12, p);
            }
            p.setTextSize(w / 32);
        }

        private void rueda(Canvas c, int l, float x0, float y0, float w, float h) {
            float radio = w * 0.17f;
            float cx = Math.max(x0 + radio, Math.min(x0 + w - radio, x0 + ancla[l][0] * w));
            float cy = Math.max(y0 + radio, Math.min(y0 + h - radio, y0 + ancla[l][1] * h));
            p.setColor(0xcc1c2430);
            c.drawCircle(cx, cy, radio, p);
            p.setTextSize(w / 42);
            for (int i = 0; i < 8; i++) {
                if (RUEDA[i] < 0) continue;
                double a = i * Math.PI / 4;
                float px = cx + (l == 0 ? -1 : 1) * (float) Math.sin(a) * radio * 0.68f;
                float py = cy - (float) Math.cos(a) * radio * 0.68f;
                p.setColor(pose[l] == RUEDA[i] ? 0xff3d6fd1 : 0xff39414f);
                c.drawCircle(px, py, radio * 0.25f, p);
                p.setColor(Color.WHITE);
                c.drawText(nombres[RUEDA[i]].replace("pulgar arriba", "pulgar"), px, py + w / 130, p);
            }
            c.drawText(l == 0 ? "Izquierda" : "Derecha", cx, cy + w / 130, p);
            p.setTextSize(w / 32);
        }

        // Mano de bloques: muñeca en (0,0), dedos hacia arriba, vista desde el dorso
        private void mano(Canvas c, int l, int[] d, boolean pulgarArriba) {
            int t = l == 0 ? 1 : -1; // lado del pulgar
            p.setColor(l == 0 ? 0xdd00bcd4 : 0xddffc107);
            c.drawRect(-0.5f, -1f, 0.5f, 0f, p);
            for (int i = 0; i < 4; i++) {
                float cx = t * (0.375f - 0.25f * i);
                float largo = d[i + 1] == 1 ? 0.9f : 0.2f;
                c.drawRect(cx - 0.11f, -1.04f - largo, cx + 0.11f, -1.04f, p);
            }
            if (pulgarArriba) bloque(c, t * 0.54f, -1.7f, t * 0.8f, -0.4f);
            else if (d[0] == 1) bloque(c, t * 0.54f, -0.65f, t * 1.15f, -0.4f);
            else bloque(c, t * 0.54f, -0.6f, t * 0.68f, -0.25f);
        }

        private void bloque(Canvas c, float x1, float y1, float x2, float y2) {
            c.drawRect(Math.min(x1, x2), y1, Math.max(x1, x2), y2, p);
        }
    }
}
