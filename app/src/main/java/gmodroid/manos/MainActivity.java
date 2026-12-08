package gmodroid.manos;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.*;
import android.hardware.camera2.CaptureRequest;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Range;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import androidx.activity.ComponentActivity;
import androidx.camera.camera2.interop.Camera2Interop;
import androidx.camera.core.CameraSelector;
import androidx.camera.core.ImageAnalysis;
import androidx.camera.core.ImageProxy;
import androidx.camera.lifecycle.ProcessCameraProvider;
import java.util.concurrent.Executors;

// Seguimiento por color: toca el color de la mano izquierda y luego el de la derecha
public class MainActivity extends ComponentActivity {
    private static final int PASO = 4; // analiza 1 de cada 4 píxeles
    private final float[][] color = new float[2][];
    private int siguiente = 0;
    private Vista vista;
    private long desde;
    private int cuadros, fps;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        vista = new Vista(this);
        setContentView(vista);
        vista.setOnTouchListener((v, e) -> {
            if (e.getAction() == MotionEvent.ACTION_DOWN) calibrar(e.getX(), e.getY());
            return true;
        });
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
                // Pedir 30 fps fijos a la cámara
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

    private void calibrar(float tx, float ty) {
        Bitmap f = vista.foto;
        RectF a = vista.area;
        if (f == null || !a.contains(tx, ty)) return;
        int x = (int) ((tx - a.left) / a.width() * f.getWidth());
        int y = (int) ((ty - a.top) / a.height() * f.getHeight());
        int r = 0, g = 0, az = 0, n = 0;
        for (int i = Math.max(0, x - 3); i <= Math.min(f.getWidth() - 1, x + 3); i++)
            for (int j = Math.max(0, y - 3); j <= Math.min(f.getHeight() - 1, y + 3); j++) {
                int c = f.getPixel(i, j);
                r += Color.red(c); g += Color.green(c); az += Color.blue(c); n++;
            }
        float[] hsv = new float[3];
        Color.RGBToHSV(r / n, g / n, az / n, hsv);
        color[siguiente] = hsv;
        siguiente = 1 - siguiente;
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
        int w = foto.getWidth(), h = foto.getHeight();
        int[] px = new int[w * h];
        foto.getPixels(px, 0, w, 0, 0, w, h);
        float[][] manos = new float[2][];
        StringBuilder detalle = new StringBuilder();
        for (int m = 0; m < 2; m++) {
            float[] c = color[m];
            String nombre = m == 0 ? "Izquierda: " : "Derecha: ";
            if (c == null) { detalle.append('\n').append(nombre).append("toca su color"); continue; }
            manos[m] = buscar(px, w, w / PASO, h / PASO, c);
            detalle.append('\n').append(nombre).append(manos[m] == null ? "no se ve"
                    : String.format("x %.2f  y %.2f  tamaño %.1f%%", manos[m][0], manos[m][1], manos[m][2] * 100));
            if (c[1] < 0.4f) detalle.append(" (color poco vivo)");
        }
        long ahora = SystemClock.uptimeMillis();
        cuadros++;
        if (ahora - desde >= 1000) {
            fps = Math.round(cuadros * 1000f / (ahora - desde));
            cuadros = 0;
            desde = ahora;
        }
        vista.mostrar(foto, manos, fps + " fps, " + (ahora - t0) + " ms" + detalle);
    }

    // Devuelve {x, y, tamaño} de la mancha más grande de ese color
    private float[] buscar(int[] px, int w, int aw, int ah, float[] c) {
        boolean[] libre = new boolean[aw * ah];
        float[] hsv = new float[3];
        for (int i = 0; i < libre.length; i++) {
            Color.colorToHSV(px[(i / aw) * PASO * w + (i % aw) * PASO], hsv);
            float d = Math.abs(hsv[0] - c[0]);
            libre[i] = Math.min(d, 360 - d) < 14 && hsv[1] > c[1] * 0.6f && hsv[2] > c[2] * 0.4f;
        }
        int[] pila = new int[aw * ah];
        int mejor = 11; // ignora manchas diminutas
        float[] res = null;
        for (int s = 0; s < libre.length; s++) {
            if (!libre[s]) continue;
            libre[s] = false;
            pila[0] = s;
            int n = 1, total = 0;
            long sx = 0, sy = 0;
            while (n > 0) {
                int i = pila[--n], x = i % aw, y = i / aw;
                total++; sx += x; sy += y;
                int[] vecinos = {x > 0 ? i - 1 : -1, x < aw - 1 ? i + 1 : -1,
                        y > 0 ? i - aw : -1, y < ah - 1 ? i + aw : -1};
                for (int j : vecinos)
                    if (j >= 0 && libre[j]) { libre[j] = false; pila[n++] = j; }
            }
            if (total > mejor) {
                mejor = total;
                res = new float[]{sx / (float) total / aw, sy / (float) total / ah, total / (float) (aw * ah)};
            }
        }
        return res;
    }

    static class Vista extends View {
        Bitmap foto;
        final RectF area = new RectF();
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
                area.set((getWidth() - w) / 2, (getHeight() - h) / 2, (getWidth() + w) / 2, (getHeight() + h) / 2);
                c.drawBitmap(foto, null, area, null);
                for (int m = 0; m < 2; m++) {
                    if (manos[m] == null) continue;
                    p.setStyle(Paint.Style.STROKE);
                    p.setStrokeWidth(8);
                    p.setColor(m == 0 ? Color.CYAN : Color.YELLOW);
                    c.drawCircle(area.left + manos[m][0] * w, area.top + manos[m][1] * h, 40, p);
                }
            }
            p.setStyle(Paint.Style.FILL);
            p.setColor(Color.WHITE);
            float y = 55;
            for (String linea : texto.split("\n")) { c.drawText(linea, 30, y, p); y += 50; }
        }
    }
}
