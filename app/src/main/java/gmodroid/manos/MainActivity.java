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
import androidx.activity.ComponentActivity;
import androidx.camera.camera2.interop.Camera2Interop;
import androidx.camera.core.CameraSelector;
import androidx.camera.core.ImageAnalysis;
import androidx.camera.core.ImageProxy;
import androidx.camera.lifecycle.ProcessCameraProvider;
import com.google.mediapipe.framework.image.BitmapImageBuilder;
import com.google.mediapipe.tasks.components.containers.NormalizedLandmark;
import com.google.mediapipe.tasks.core.BaseOptions;
import com.google.mediapipe.tasks.core.Delegate;
import com.google.mediapipe.tasks.vision.core.RunningMode;
import com.google.mediapipe.tasks.vision.handlandmarker.HandLandmarker;
import com.google.mediapipe.tasks.vision.handlandmarker.HandLandmarkerResult;
import java.util.List;
import java.util.concurrent.Executors;

// Solo se usa la posición de las muñecas
public class MainActivity extends ComponentActivity {
    private HandLandmarker detector;
    private Vista vista;
    private long desde;
    private int cuadros, fps;
    private final float[][] suave = new float[2][]; // {x, y, cm}; 0 = izquierda
    private final long[] visto = new long[2];

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        vista = new Vista(this);
        setContentView(vista);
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
                ImageAnalysis.Builder b = new ImageAnalysis.Builder()
                        .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_RGBA_8888);
                // 30 fps fijos: la primera app de manos no los pedía
                new Camera2Interop.Extender<>(b).setCaptureRequestOption(
                        CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(30, 30));
                ImageAnalysis analisis = b.build();
                analisis.setAnalyzer(Executors.newSingleThreadExecutor(), this::analizar);
                futuro.get().bindToLifecycle(this, CameraSelector.DEFAULT_BACK_CAMERA, analisis);
            } catch (Exception e) {
                vista.mostrar(null, new float[2][], "Cámara: " + e.getMessage());
            }
        }, getMainExecutor());
    }

    private void analizar(ImageProxy img) {
        ImageProxy.PlaneProxy plano = img.getPlanes()[0];
        Bitmap crudo = Bitmap.createBitmap(plano.getRowStride() / plano.getPixelStride(),
                img.getHeight(), Bitmap.Config.ARGB_8888);
        crudo.copyPixelsFromBuffer(plano.getBuffer());
        Matrix giro = new Matrix();
        giro.postRotate(img.getImageInfo().getRotationDegrees());
        Bitmap foto = Bitmap.createBitmap(crudo, 0, 0, img.getWidth(), img.getHeight(), giro, true);
        img.close();

        long t0 = SystemClock.uptimeMillis();
        HandLandmarkerResult r = detector.detectForVideo(new BitmapImageBuilder(foto).build(), t0);
        long ahora = SystemClock.uptimeMillis();
        int w = foto.getWidth(), h = foto.getHeight();

        for (int i = 0; i < r.landmarks().size(); i++) {
            List<NormalizedLandmark> m = r.landmarks().get(i);
            // Con la cámara trasera la etiqueta sale invertida
            int lado = r.handednesses().get(i).get(0).categoryName().equals("Left") ? 1 : 0;
            // Distancia aproximada según el largo y el ancho de la palma
            double pxPorCm = Math.max(dist(m, 0, 9, w, h) / 9.0, dist(m, 5, 17, w, h) / 6.5);
            float[] nuevo = {m.get(0).x(), m.get(0).y(), (float) (0.75 * w / pxPorCm)};
            if (suave[lado] == null) suave[lado] = nuevo;
            else for (int k = 0; k < 3; k++) suave[lado][k] += 0.6f * (nuevo[k] - suave[lado][k]);
            visto[lado] = ahora;
        }

        cuadros++;
        if (ahora - desde >= 1000) {
            fps = Math.round(cuadros * 1000f / (ahora - desde));
            cuadros = 0;
            desde = ahora;
        }
        float[][] manos = new float[2][];
        StringBuilder texto = new StringBuilder(fps + " fps, " + (ahora - t0) + " ms");
        for (int l = 0; l < 2; l++) {
            if (ahora - visto[l] > 250) suave[l] = null; // perdida
            if (suave[l] != null) manos[l] = suave[l].clone();
            texto.append(l == 0 ? "\nIzquierda: " : "\nDerecha: ");
            texto.append(manos[l] == null ? "no se ve"
                    : String.format("x %.2f  y %.2f  %.0f cm", manos[l][0], manos[l][1], manos[l][2]));
        }
        vista.mostrar(foto, manos, texto.toString());
    }

    private static double dist(List<NormalizedLandmark> m, int a, int b, int w, int h) {
        return Math.hypot((m.get(a).x() - m.get(b).x()) * w, (m.get(a).y() - m.get(b).y()) * h);
    }

    static class Vista extends View {
        private Bitmap foto;
        private float[][] manos = new float[2][];
        private String texto = "Iniciando…";
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);

        Vista(Context c) { super(c); p.setTextSize(40); }

        void mostrar(Bitmap f, float[][] m, String t) {
            post(() -> { foto = f; manos = m; texto = t; invalidate(); });
        }

        @Override protected void onDraw(Canvas c) {
            c.drawColor(Color.BLACK);
            if (foto != null) {
                float s = Math.min(getWidth() / (float) foto.getWidth(), getHeight() / (float) foto.getHeight());
                float w = foto.getWidth() * s, h = foto.getHeight() * s;
                float x = (getWidth() - w) / 2, y = (getHeight() - h) / 2;
                c.drawBitmap(foto, null, new RectF(x, y, x + w, y + h), null);
                for (int l = 0; l < 2; l++) {
                    if (manos[l] == null) continue;
                    p.setColor(l == 0 ? Color.CYAN : Color.YELLOW);
                    c.drawCircle(x + manos[l][0] * w, y + manos[l][1] * h, 24, p);
                }
            }
            p.setColor(Color.WHITE);
            float linea = 55;
            for (String t : texto.split("\n")) { c.drawText(t, 30, linea, p); linea += 50; }
        }
    }
}
