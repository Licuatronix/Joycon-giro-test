package gmodroid.manos;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.*;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.View;
import android.view.WindowManager;
import androidx.activity.ComponentActivity;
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
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class MainActivity extends ComponentActivity {
    // Un solo hilo: la GPU exige crear y usar el detector en el mismo
    private final ExecutorService hilo = Executors.newSingleThreadExecutor();
    private HandLandmarker detector;
    private boolean gpu = true;
    private Vista vista;
    private long desde;
    private int cuadros, fps;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        vista = new Vista(this);
        setContentView(vista);
        // Tocar la pantalla cambia entre GPU y CPU
        vista.setOnClickListener(v -> hilo.execute(() -> { gpu = !gpu; crearDetector(); }));
        hilo.execute(this::crearDetector);
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) abrirCamara();
        else requestPermissions(new String[]{Manifest.permission.CAMERA}, 1);
    }

    @Override public void onRequestPermissionsResult(int codigo, String[] permisos, int[] r) {
        super.onRequestPermissionsResult(codigo, permisos, r);
        if (r.length > 0 && r[0] == PackageManager.PERMISSION_GRANTED) abrirCamara();
        else vista.mostrar(null, new ArrayList<>(), "Falta el permiso de cámara");
    }

    private void crearDetector() {
        if (detector != null) detector.close();
        detector = null;
        try {
            detector = HandLandmarker.createFromOptions(this, HandLandmarker.HandLandmarkerOptions.builder()
                    .setBaseOptions(BaseOptions.builder()
                            .setModelAssetPath("hand_landmarker.task")
                            .setDelegate(gpu ? Delegate.GPU : Delegate.CPU)
                            .build())
                    .setRunningMode(RunningMode.VIDEO)
                    .setNumHands(2)
                    .build());
        } catch (Exception e) {
            if (gpu) { gpu = false; crearDetector(); }
            else vista.mostrar(null, new ArrayList<>(), "Error: " + e.getMessage());
        }
    }

    private void abrirCamara() {
        var futuro = ProcessCameraProvider.getInstance(this);
        futuro.addListener(() -> {
            try {
                ImageAnalysis analisis = new ImageAnalysis.Builder()
                        .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_RGBA_8888)
                        .build();
                analisis.setAnalyzer(hilo, this::analizar);
                futuro.get().bindToLifecycle(this, CameraSelector.DEFAULT_BACK_CAMERA, analisis);
            } catch (Exception e) {
                vista.mostrar(null, new ArrayList<>(), "Cámara: " + e.getMessage());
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
        if (detector == null) return;

        long t0 = SystemClock.uptimeMillis();
        HandLandmarkerResult r = detector.detectForVideo(new BitmapImageBuilder(foto).build(), t0);
        long ahora = SystemClock.uptimeMillis();
        cuadros++;
        if (ahora - desde >= 1000) {
            fps = Math.round(cuadros * 1000f / (ahora - desde));
            cuadros = 0;
            desde = ahora;
        }
        String texto = fps + " fps, " + (ahora - t0) + " ms, " + (gpu ? "GPU" : "CPU")
                + ", manos: " + r.landmarks().size();
        for (List<NormalizedLandmark> m : r.landmarks()) {
            double junta = Math.hypot((m.get(4).x() - m.get(8).x()) * foto.getWidth(),
                    (m.get(4).y() - m.get(8).y()) * foto.getHeight());
            double palma = Math.hypot((m.get(0).x() - m.get(9).x()) * foto.getWidth(),
                    (m.get(0).y() - m.get(9).y()) * foto.getHeight());
            if (junta < palma * 0.3) texto += "  PELLIZCO";
        }
        vista.mostrar(foto, r.landmarks(), texto);
    }

    static class Vista extends View {
        private Bitmap foto;
        private List<List<NormalizedLandmark>> manos = new ArrayList<>();
        private String texto = "Iniciando…";
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);

        Vista(Context c) { super(c); p.setTextSize(44); }

        void mostrar(Bitmap f, List<List<NormalizedLandmark>> m, String t) {
            post(() -> { foto = f; manos = m; texto = t; invalidate(); });
        }

        @Override protected void onDraw(Canvas c) {
            c.drawColor(Color.BLACK);
            if (foto != null) {
                float s = Math.min(getWidth() / (float) foto.getWidth(), getHeight() / (float) foto.getHeight());
                float w = foto.getWidth() * s, h = foto.getHeight() * s;
                float x = (getWidth() - w) / 2, y = (getHeight() - h) / 2;
                c.drawBitmap(foto, null, new RectF(x, y, x + w, y + h), null);
                p.setColor(0xff5b8def);
                for (List<NormalizedLandmark> m : manos)
                    for (NormalizedLandmark q : m) c.drawCircle(x + q.x() * w, y + q.y() * h, 10, p);
            }
            p.setColor(Color.WHITE);
            c.drawText(texto, 30, 60, p);
        }
    }
}
