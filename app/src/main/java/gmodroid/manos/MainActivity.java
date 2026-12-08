package gmodroid.manos;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.*;
import android.hardware.camera2.CaptureRequest;
import android.os.Bundle;
import android.os.SystemClock;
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
import java.util.List;
import java.util.concurrent.Executors;

// La imagen va a su ritmo; las manos se detectan en segundo plano y se suavizan
public class MainActivity extends ComponentActivity {
    private HandLandmarker detector;
    private PreviewView previa;
    private Capa capa;
    private long desde;
    private int detecciones;

    // Una detección: posición, distancia, velocidad por ms y hora de la imagen
    static class Muestra {
        float x, y, cm, vx, vy;
        long t;
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        previa = new PreviewView(this);
        previa.setScaleType(PreviewView.ScaleType.FIT_CENTER);
        capa = new Capa(this);
        FrameLayout raiz = new FrameLayout(this);
        raiz.addView(previa);
        raiz.addView(capa);
        setContentView(raiz);
        capa.setOnClickListener(v -> capa.modo = (capa.modo + 1) % 3);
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

        HandLandmarkerResult r = detector.detectForVideo(new BitmapImageBuilder(foto).build(), t0);
        int w = foto.getWidth(), h = foto.getHeight();
        capa.ancho = w;
        capa.alto = h;

        for (int i = 0; i < r.landmarks().size(); i++) {
            List<NormalizedLandmark> m = r.landmarks().get(i);
            int lado = r.handednesses().get(i).get(0).categoryName().equals("Left") ? 1 : 0;
            Muestra n = new Muestra();
            n.x = m.get(0).x();
            n.y = m.get(0).y();
            n.cm = (float) (0.75 * w / Math.max(dist(m, 0, 9, w, h) / 9.0, dist(m, 5, 17, w, h) / 6.5));
            n.t = t0;
            Muestra a = capa.muestras[lado];
            if (a != null && t0 > a.t && t0 - a.t < 300) {
                n.vx = 0.5f * a.vx + 0.5f * (n.x - a.x) / (t0 - a.t);
                n.vy = 0.5f * a.vy + 0.5f * (n.y - a.y) / (t0 - a.t);
            }
            capa.muestras[lado] = n;
        }

        long ahora = SystemClock.uptimeMillis();
        detecciones++;
        if (ahora - desde >= 1000) {
            capa.estado = Math.round(detecciones * 1000f / (ahora - desde)) + " detecciones/s, "
                    + (ahora - t0) + " ms";
            detecciones = 0;
            desde = ahora;
        }
    }

    private static double dist(List<NormalizedLandmark> m, int a, int b, int w, int h) {
        return Math.hypot((m.get(a).x() - m.get(b).x()) * w, (m.get(a).y() - m.get(b).y()) * h);
    }

    // Dibuja las manos virtuales en cada refresco de pantalla
    static class Capa extends View {
        final Muestra[] muestras = new Muestra[2];
        volatile String estado = "Iniciando…";
        volatile int ancho = 480, alto = 360;
        int modo = 1;
        private final String[] modos = {"Directo", "Suavizado", "Suavizado + predicción"};
        private final float[][] pos = new float[2][];
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        private long antes, desde;
        private int cuadros, fps;

        Capa(Context c) { super(c); p.setTextSize(40); }

        @Override protected void onDraw(Canvas c) {
            long ahora = SystemClock.uptimeMillis();
            float mezcla = (float) (1 - Math.exp(-(ahora - antes) / 50.0));
            antes = ahora;
            float s = Math.min(getWidth() / (float) ancho, getHeight() / (float) alto);
            float w = ancho * s, h = alto * s;
            float x0 = (getWidth() - w) / 2, y0 = (getHeight() - h) / 2;

            for (int l = 0; l < 2; l++) {
                Muestra m = muestras[l];
                if (m == null || ahora - m.t > 350) { pos[l] = null; continue; }
                float adelanto = modo == 2 ? Math.min(ahora - m.t, 120) : 0;
                float[] meta = {m.x + m.vx * adelanto, m.y + m.vy * adelanto, m.cm};
                if (pos[l] == null || modo == 0) pos[l] = meta;
                else for (int k = 0; k < 3; k++) pos[l][k] += mezcla * (meta[k] - pos[l][k]);
                float radio = Math.max(20, Math.min(90, 1800 / pos[l][2]));
                float px = x0 + pos[l][0] * w, py = y0 + pos[l][1] * h;
                p.setColor(l == 0 ? 0xcc00bcd4 : 0xccffc107);
                c.drawCircle(px, py, radio, p);
                p.setColor(Color.BLACK);
                c.drawText(l == 0 ? "I" : "D", px - 10, py + 14, p);
            }

            cuadros++;
            if (ahora - desde >= 1000) {
                fps = Math.round(cuadros * 1000f / (ahora - desde));
                cuadros = 0;
                desde = ahora;
            }
            p.setColor(Color.WHITE);
            c.drawText(modos[modo] + " (toca para cambiar)", 30, 55, p);
            c.drawText(estado + " | dibujo " + fps + " fps", 30, 105, p);
            postInvalidateOnAnimation();
        }
    }
}
