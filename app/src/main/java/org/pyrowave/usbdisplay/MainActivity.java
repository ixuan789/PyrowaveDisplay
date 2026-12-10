package org.pyrowave.usbdisplay;

import android.app.Activity;
import android.content.pm.ActivityInfo;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class MainActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "UsbDisplay";
    private static final long RECONNECT_TIMEOUT_MS = 3000L;
    private static final long SURFACE_STOP_WAIT_MS = 1500L;

    // Serializes decoder teardown and a new connection even when an Activity is recreated.
    private static final ExecutorService VIDEO = Executors.newSingleThreadExecutor();
    private static final ExecutorService AUDIO = Executors.newSingleThreadExecutor();
    private static final ExecutorService CONTROL = Executors.newSingleThreadExecutor();

    private FrameLayout screen;
    private SurfaceView picture;
    private LinearLayout overlay;
    private TextView status;
    private Button reconnectButton;
    private TextView deviceInfo;
    private InputDispatcher inputDispatcher;

    private Receiver receiver;
    private AudioReceiver audioReceiver;
    private ControlServer controlServer;

    private boolean resumed;
    private boolean surfaceReady;
    private volatile boolean streaming;
    private boolean reconnecting;
    private int reconnectSeq;
    private int videoWidth;
    private int videoHeight;
    private boolean gpuPath = true;

    private boolean streamIsHdr;
    private boolean appliedWindowHdr;
    private int appliedWindowGamut;
    private int requestedGamut = 1;
    private volatile int requestedAudioBufferMs = 100;

    private boolean vulkanProbed;
    private String vulkanInfo = "Vulkan: 探测中...";

    private volatile int exclusiveMode = 0; // 0=off, 1=App Layer 1, 2=Kernel Layer 2
    private boolean layer1Capable;
    private Toast activeToast;

    @SuppressWarnings("deprecation")
    private void applyImmersive() {
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    @SuppressWarnings("deprecation")
    private Display resolveDisplay() {
        if (Build.VERSION.SDK_INT >= 30) {
            Display d = getDisplay();
            if (d != null) return d;
        }
        return getWindowManager().getDefaultDisplay();
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(lp);
        applyImmersive();

        screen = new FrameLayout(this);
        screen.setBackgroundColor(Color.BLACK);

        picture = new SurfaceView(this);
        picture.setFocusable(true);
        picture.setFocusableInTouchMode(true);
        inputDispatcher = new InputDispatcher(picture, new InputDispatcher.Host() {
            @Override public boolean isStreaming() { return streaming; }
            @Override public ControlServer getControlServer() { return controlServer; }
            @Override public int getExclusiveMode() { return exclusiveMode; }
            @Override public boolean isLayer1Capable() { return layer1Capable; }
            @Override public void onToggleLayer1Exclusive() {
                applyExclusiveMode(exclusiveMode == 1 ? 0 : 1, true);
            }
            @Override public int getVideoWidth() { return videoWidth; }
            @Override public int getVideoHeight() { return videoHeight; }
            @Override public boolean isGpuPath() { return gpuPath; }
        });
        picture.setOnTouchListener((v, event) -> inputDispatcher.onTouch(event));
        picture.setOnHoverListener((v, event) -> inputDispatcher.onHover(event));
        picture.setOnGenericMotionListener((v, event) -> inputDispatcher.onGenericMotion(event));
        picture.setOnCapturedPointerListener((v, event) -> inputDispatcher.onCapturedPointer(event));
        picture.getHolder().addCallback(this);
        screen.addView(picture, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));

        overlay = new LinearLayout(this);
        overlay.setOrientation(LinearLayout.VERTICAL);
        overlay.setGravity(Gravity.CENTER);
        overlay.setBackgroundColor(Color.BLACK);
        overlay.setPadding(48, 48, 48, 48);

        status = new TextView(this);
        status.setGravity(Gravity.CENTER);
        status.setTextColor(Color.WHITE);
        status.setTextSize(20);
        status.setPadding(24, 24, 24, 16);
        status.setText(Receiver.WAITING);
        overlay.addView(status, new LinearLayout.LayoutParams(-1, -2));

        reconnectButton = new Button(this);
        reconnectButton.setText("重新连接");
        reconnectButton.setTextColor(Color.WHITE);
        reconnectButton.setTextSize(16);
        reconnectButton.setAllCaps(false);
        reconnectButton.setPadding(64, 22, 64, 22);
        GradientDrawable btnBg = new GradientDrawable();
        btnBg.setColor(0xFF0078D4);
        btnBg.setCornerRadius(16f);
        reconnectButton.setBackground(btnBg);
        reconnectButton.setOnClickListener(v -> requestReconnect());
        LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(-2, -2);
        btnLp.topMargin = 12;
        btnLp.bottomMargin = 24;
        overlay.addView(reconnectButton, btnLp);

        deviceInfo = new TextView(this);
        deviceInfo.setGravity(Gravity.START);
        deviceInfo.setTextColor(0xFFB0BEC5);
        deviceInfo.setBackgroundColor(0xFF14181F);
        deviceInfo.setTypeface(Typeface.MONOSPACE);
        deviceInfo.setTextSize(13);
        deviceInfo.setLineSpacing(6f, 1f);
        deviceInfo.setPadding(32, 24, 32, 24);
        LinearLayout.LayoutParams infoLp = new LinearLayout.LayoutParams(-2, -2);
        infoLp.topMargin = 16;
        overlay.addView(deviceInfo, infoLp);

        screen.addView(overlay, new FrameLayout.LayoutParams(-1, -1));
        screen.addOnLayoutChangeListener((view, l, t, r, b, ol, ot, or, ob) -> {
            fitPicture();
            if (overlay.getVisibility() == View.VISIBLE) {
                refreshDeviceInfo();
            }
        });
        setContentView(screen);
        refreshDeviceInfo();
    }

    @SuppressWarnings("deprecation")
    private void refreshDeviceInfo() {
        Display display = resolveDisplay();
        StringBuilder sb = new StringBuilder();
        sb.append("设备: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(" / API ").append(Build.VERSION.SDK_INT).append(")\n");

        if (display != null) {
            Display.Mode cur = display.getMode();
            int pw = cur.getPhysicalWidth();
            int ph = cur.getPhysicalHeight();
            Set<Integer> rates = new TreeSet<>();
            for (Display.Mode m : display.getSupportedModes()) {
                if ((m.getPhysicalWidth() == pw && m.getPhysicalHeight() == ph) ||
                    (m.getPhysicalWidth() == ph && m.getPhysicalHeight() == pw)) {
                    rates.add(Math.round(m.getRefreshRate()));
                }
            }
            if (rates.isEmpty()) rates.add(Math.round(cur.getRefreshRate()));
            StringBuilder rateList = new StringBuilder();
            for (int r : rates) {
                if (rateList.length() > 0) rateList.append('/');
                rateList.append(r);
            }
            sb.append(String.format(Locale.US, "屏幕: %dx%d · 当前 %.0fHz (支持 %sHz)\n",
                    pw, ph, cur.getRefreshRate(), rateList.toString()));

            Display.HdrCapabilities hdr = display.getHdrCapabilities();
            List<String> hdrNames = new ArrayList<>();
            if (hdr != null) {
                int[] types = hdr.getSupportedHdrTypes();
                if (types != null) {
                    for (int t : types) {
                        if (t == Display.HdrCapabilities.HDR_TYPE_HDR10) hdrNames.add("HDR10");
                        else if (t == Display.HdrCapabilities.HDR_TYPE_HDR10_PLUS) hdrNames.add("HDR10+");
                        else if (t == Display.HdrCapabilities.HDR_TYPE_HLG) hdrNames.add("HLG");
                        else if (t == Display.HdrCapabilities.HDR_TYPE_DOLBY_VISION) hdrNames.add("Dolby Vision");
                    }
                }
            }
            Collections.sort(hdrNames);
            if (!hdrNames.isEmpty()) {
                float maxNits = hdr.getDesiredMaxLuminance();
                float avgNits = hdr.getDesiredMaxAverageLuminance();
                sb.append("显示 HDR: 支持 (").append(String.join(" / ", hdrNames)).append(")");
                if (maxNits > 0) {
                    sb.append(String.format(Locale.US, " · 峰值 %.0f nits", maxNits));
                    if (avgNits > 0) sb.append(String.format(Locale.US, " / 平均 %.0f nits", avgNits));
                }
                sb.append(display.isWideColorGamut() ? " · 广色域" : "").append('\n');
            } else {
                sb.append("显示 HDR: 不支持").append(display.isWideColorGamut() ? " · 广色域" : " · sRGB").append('\n');
            }
        }
        sb.append(vulkanInfo);
        sb.append("\n音频通道: 48kHz 16-bit 无损立体声 (低延迟 AudioTrack · 端口 ").append(AudioReceiver.PORT).append(")");
        sb.append("\n控制通道: PWC1 遥测/输入回传/解码压测 · 端口 ").append(ControlServer.PORT);
        deviceInfo.setText(sb.toString());
    }

    private void updateWindowColorMode(boolean hdr, int gamut) {
        if (appliedWindowHdr == hdr && appliedWindowGamut == gamut) return;
        appliedWindowHdr = hdr;
        appliedWindowGamut = gamut;
        int mode = ActivityInfo.COLOR_MODE_DEFAULT;
        if (hdr) {
            mode = (Build.VERSION.SDK_INT >= 34)
                    ? ActivityInfo.COLOR_MODE_HDR
                    : ActivityInfo.COLOR_MODE_WIDE_COLOR_GAMUT;
        } else if (gamut == 1) {
            mode = ActivityInfo.COLOR_MODE_WIDE_COLOR_GAMUT;
        }
        try {
            getWindow().setColorMode(mode);
        } catch (Throwable t) {
            Log.w(TAG, "setColorMode(" + mode + ") failed", t);
        }
    }

    private void fitPicture() {
        if (screen.getWidth() == 0 || screen.getHeight() == 0) return;
        int w = FrameLayout.LayoutParams.MATCH_PARENT;
        int h = FrameLayout.LayoutParams.MATCH_PARENT;
        if (!gpuPath && videoWidth > 0 && videoHeight > 0) {
            float scale = Math.min((float) screen.getWidth() / videoWidth, (float) screen.getHeight() / videoHeight);
            w = Math.max(1, Math.round(videoWidth * scale));
            h = Math.max(1, Math.round(videoHeight * scale));
        }
        FrameLayout.LayoutParams params = (FrameLayout.LayoutParams) picture.getLayoutParams();
        if (params.width != w || params.height != h) {
            params.width = w;
            params.height = h;
            picture.setLayoutParams(params);
        }
    }

    private void startIfReady() {
        if (!resumed || !surfaceReady) return;
        Surface surface = picture.getHolder().getSurface();
        if (surface == null || !surface.isValid()) return;

        if (controlServer == null) {
            controlServer = new ControlServer(new ControlServer.Listener() {
                @Override public void onSetOrientation(int mode) {
                    runOnUiThread(() -> applyOrientationMode(mode));
                }
                @Override public void onSetExclusiveMode(int mode) {
                    runOnUiThread(() -> {
                        if (mode == 1) layer1Capable = true;
                        else if (mode == 2) layer1Capable = false;
                        applyExclusiveMode(mode, true);
                    });
                }
                @Override public void onSetColorConfig(int gamut, int gamma, int hdrMaxNits) {
                    Receiver r = receiver;
                    if (r != null) r.setColorConfig(gamut, gamma, hdrMaxNits);
                    else Decoder.setColorConfig(0, gamut, gamma, hdrMaxNits);
                    runOnUiThread(() -> {
                        requestedGamut = gamut;
                        if (streaming) updateWindowColorMode(streamIsHdr, requestedGamut);
                    });
                }
                @Override public void onSetAudioBufferMs(int bufferMs) {
                    requestedAudioBufferMs = bufferMs;
                    AudioReceiver ar = audioReceiver;
                    if (ar != null) ar.setTargetBufferMs(bufferMs);
                }
            });
            CONTROL.execute(controlServer);
            if (receiver != null) {
                receiver.setControlServer(controlServer);
            }
        }

        if (!vulkanProbed) {
            vulkanProbed = true;
            final Surface probeSurface = surface;
            VIDEO.execute(() -> {
                String info = Decoder.queryDeviceInfo(probeSurface);
                runOnUiThread(() -> {
                    vulkanInfo = info;
                    if (overlay.getVisibility() == View.VISIBLE) {
                        refreshDeviceInfo();
                    }
                });
            });
        }

        if (receiver == null) {
            if (!reconnecting) {
                status.setText(Receiver.WAITING);
            }
            reconnectButton.setEnabled(!reconnecting);
            overlay.setVisibility(View.VISIBLE);
            streaming = false;
            streamIsHdr = false;

            receiver = new Receiver(surface, (source, text, w, h, isGpu, isHdr) -> runOnUiThread(() -> {
                if (receiver != source) return;
                videoWidth = w;
                videoHeight = h;
                gpuPath = isGpu;
                fitPicture();
                streaming = text.isEmpty();
                streamIsHdr = isHdr && streaming;
                if (streaming) {
                    reconnecting = false;
                    reconnectButton.setEnabled(true);
                }
                updateWindowColorMode(streamIsHdr, streaming ? requestedGamut : 0);
                if (!streaming) {
                    status.setText(reconnecting && Receiver.WAITING.equals(text) ? "正在请求主机重连..." : text);
                }
                overlay.setVisibility(streaming ? View.GONE : View.VISIBLE);
                if (!streaming) {
                    inputDispatcher.resetState();
                    layer1Capable = false;
                    applyExclusiveMode(0, false);
                    refreshDeviceInfo();
                } else if (exclusiveMode == 1) {
                    picture.requestFocus();
                    picture.requestPointerCapture();
                }
            }), controlServer);
            VIDEO.execute(receiver);
        }

        if (audioReceiver == null) {
            audioReceiver = new AudioReceiver();
            audioReceiver.setTargetBufferMs(requestedAudioBufferMs);
            AUDIO.execute(audioReceiver);
        }
    }

    private void requestReconnect() {
        if (!resumed || !surfaceReady) return;
        final int seq = ++reconnectSeq;
        reconnecting = true;
        status.setText("正在请求主机重连...");
        reconnectButton.setEnabled(false);
        inputDispatcher.resetState();

        // Flush stale client sockets BEFORE signaling PC to reconnect so listening ports stay bound and ready.
        AudioReceiver ar = audioReceiver;
        if (ar != null && ar.isListening()) {
            ar.resetClient();
        } else {
            audioReceiver = null;
            if (ar != null) ar.stop();
        }

        Receiver r = receiver;
        if (r != null && r.isListening()) {
            r.resetClient();
        } else {
            receiver = null;
            if (r != null) r.stop();
        }

        ControlServer cs = controlServer;
        boolean sent = (cs != null && cs.sendReconnectRequest());
        if (!sent && cs != null) {
            controlServer = null;
            cs.stop();
        }

        startIfReady();

        status.postDelayed(() -> {
            if (reconnectSeq != seq || streaming) return;
            reconnecting = false;
            reconnectButton.setEnabled(true);
            status.setText(Receiver.WAITING);
        }, RECONNECT_TIMEOUT_MS);
    }

    private void stopReceiver(boolean wait) {
        streaming = false;
        streamIsHdr = false;
        reconnecting = false;
        reconnectSeq++;
        if (inputDispatcher != null) inputDispatcher.resetState();
        layer1Capable = false;
        applyExclusiveMode(0, false);

        AudioReceiver ar = audioReceiver;
        audioReceiver = null;
        if (ar != null) ar.stop();

        ControlServer cs = controlServer;
        controlServer = null;
        if (cs != null) cs.stop();

        Receiver r = receiver;
        receiver = null;
        if (r != null) {
            r.stop();
            if (wait) r.awaitStopped(SURFACE_STOP_WAIT_MS);
        }
    }

    private void showToast(String msg) {
        if (activeToast != null) activeToast.cancel();
        activeToast = Toast.makeText(this, msg, Toast.LENGTH_SHORT);
        activeToast.show();
    }

    private void applyExclusiveMode(int mode, boolean showNotice) {
        int prev = exclusiveMode;
        if (prev == mode) {
            if (mode == 1 && streaming && !picture.hasPointerCapture()) {
                picture.requestFocus();
                picture.requestPointerCapture();
            }
            return;
        }
        exclusiveMode = mode;
        if (inputDispatcher != null) inputDispatcher.resetState();
        if (mode == 1) {
            picture.setFocusable(true);
            picture.setFocusableInTouchMode(true);
            picture.requestFocus();
            picture.requestPointerCapture();
            if (showNotice) showToast("已进入键鼠独占（按 Ctrl+Alt+Shift+Q 退出）");
        } else if (mode == 2) {
            if (picture.hasPointerCapture()) picture.releasePointerCapture();
            if (showNotice) showToast("已进入内核级键鼠独占（按 Ctrl+Alt+Shift+Q 退出）");
        } else {
            if (picture.hasPointerCapture()) picture.releasePointerCapture();
            if (showNotice && prev != 0) showToast("已退出键鼠独占（按 Ctrl+Alt+Shift+Q 重新进入）");
        }
    }

    private void applyOrientationMode(int mode) {
        int orientation;
        switch (mode) {
            case 1: orientation = ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE; break;
            case 2: orientation = ActivityInfo.SCREEN_ORIENTATION_PORTRAIT; break;
            case 3: orientation = ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE; break;
            case 4: orientation = ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT; break;
            case 0:
            default: orientation = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR; break;
        }
        setRequestedOrientation(orientation);
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (inputDispatcher != null && inputDispatcher.onDispatchGenericMotion(event)) {
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (inputDispatcher != null && inputDispatcher.onDispatchKey(event)) {
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override protected void onResume() {
        super.onResume();
        resumed = true;
        startIfReady();
    }

    @Override protected void onPause() {
        resumed = false;
        stopReceiver(false);
        super.onPause();
    }

    @Override protected void onDestroy() {
        if (activeToast != null) {
            activeToast.cancel();
            activeToast = null;
        }
        super.onDestroy();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersive();
            if (streaming && exclusiveMode == 1 && !picture.hasPointerCapture()) {
                picture.requestFocus();
                picture.requestPointerCapture();
            }
        }
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        startIfReady();
    }

    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        Receiver r = receiver;
        if (r != null) r.onSurfaceChanged();
    }

    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        stopReceiver(true);
    }
}
