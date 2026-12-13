package org.pyrowave.usbdisplay;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Foreground MediaPlayback service that owns AudioReceiver (47101) and ControlServer (47102)
 * so lossless audio playback and kernel peripheral forwarding keep running seamlessly in the
 * background and on the lock screen (with a MediaSession + media notification).
 */
public final class AudioBridgeService extends Service {
    private static final String TAG = "UsbDisplay";
    private static final String CHANNEL_ID = "pyrowave_media_playback";
    private static final int NOTIFICATION_ID = 47101;
    private static final long IDLE_STOP_DELAY_MS = 8000L;

    static final String ACTION_START = "org.pyrowave.usbdisplay.ACTION_START";
    static final String ACTION_STOP = "org.pyrowave.usbdisplay.ACTION_STOP";
    static final String EXTRA_BACKGROUND_MODE = "background_mode";

    interface UiBridge {
        void onServiceReady(ControlServer cs);
        void onSetOrientation(int mode);
        void onSetExclusiveMode(int mode);
        void onSetColorConfig(int gamut, int gamma, int hdrMaxNits);
        void onSessionModeChanged(int sessionMode, boolean audioStreaming, boolean controlConnected);
    }

    private static final ExecutorService AUDIO_EXEC = Executors.newSingleThreadExecutor();
    private static final ExecutorService CONTROL_EXEC = Executors.newSingleThreadExecutor();
    private static final Object INSTANCE_LOCK = new Object();

    private static volatile AudioBridgeService sInstance;
    private static volatile UiBridge sUiBridge;
    private static volatile boolean sUiForeground;
    private static volatile int sRequestedAudioBufferMs = 100;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private AudioReceiver audioReceiver;
    private ControlServer controlServer;
    private MediaSession mediaSession;
    private AudioManager audioManager;
    private AudioFocusRequest audioFocusRequest;
    private boolean hasAudioFocus;
    private PowerManager.WakeLock wakeLock;
    private WifiManager.WifiLock wifiLock;

    private volatile boolean audioStreaming;
    private volatile boolean controlConnected;
    private volatile int audioSampleRate = 48000;
    private volatile int sessionMode = 0; // 0 = display, 1 = audio-only, 2 = audio + peripherals
    private volatile int exclusiveMode = 0;
    private boolean foregroundStarted;

    private final Runnable idleStopRunnable = () -> {
        if (!sUiForeground && !audioStreaming && !controlConnected) {
            Log.i(TAG, "AudioBridgeService idle in background; stopping cleanly");
            stopSelf();
        }
    };

    static void ensureStarted(Context ctx, boolean backgroundMode) {
        Intent intent = new Intent(ctx, AudioBridgeService.class);
        intent.setAction(ACTION_START);
        intent.putExtra(EXTRA_BACKGROUND_MODE, backgroundMode);
        try {
            if (Build.VERSION.SDK_INT >= 26) {
                ctx.startForegroundService(intent);
            } else {
                ctx.startService(intent);
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed to start AudioBridgeService", t);
        }
    }

    static void attachUi(UiBridge bridge) {
        sUiBridge = bridge;
        sUiForeground = true;
        AudioBridgeService svc = sInstance;
        if (svc != null) {
            svc.mainHandler.removeCallbacks(svc.idleStopRunnable);
            if (bridge != null) {
                if (svc.controlServer != null) bridge.onServiceReady(svc.controlServer);
                bridge.onSessionModeChanged(svc.sessionMode, svc.audioStreaming, svc.controlConnected);
            }
        }
    }

    static void detachUi(UiBridge bridge) {
        if (sUiBridge == bridge) {
            sUiBridge = null;
        }
        sUiForeground = false;
        AudioBridgeService svc = sInstance;
        if (svc != null) {
            svc.scheduleIdleStopIfNeeded();
        }
    }

    static ControlServer getControlServer() {
        AudioBridgeService svc = sInstance;
        return svc != null ? svc.controlServer : null;
    }

    static AudioReceiver getAudioReceiver() {
        AudioBridgeService svc = sInstance;
        return svc != null ? svc.audioReceiver : null;
    }

    static int getSessionMode() {
        AudioBridgeService svc = sInstance;
        return svc != null ? svc.sessionMode : 0;
    }

    static boolean isAudioStreaming() {
        AudioBridgeService svc = sInstance;
        return svc != null && svc.audioStreaming;
    }

    static boolean isControlConnected() {
        AudioBridgeService svc = sInstance;
        return svc != null && svc.controlConnected;
    }

    static void requestDisconnectFromUi() {
        AudioBridgeService svc = sInstance;
        if (svc != null) {
            svc.disconnectActiveClients();
        }
    }

    @Override public IBinder onBind(Intent intent) {
        return null;
    }

    @Override public void onCreate() {
        super.onCreate();
        synchronized (INSTANCE_LOCK) {
            sInstance = this;
        }
        createNotificationChannel();
        initMediaSession();
        initAudioFocus();
        initWakeLocks();
        ensureServersRunning();
        UiBridge ui = sUiBridge;
        if (ui != null && controlServer != null) {
            ui.onServiceReady(controlServer);
        }
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent != null ? intent.getAction() : ACTION_START;
        if (ACTION_STOP.equals(action)) {
            Log.i(TAG, "AudioBridgeService stop requested via media notification");
            disconnectActiveClients();
            if (!sUiForeground) {
                stopSelf();
            } else {
                updateMediaState();
            }
            return START_NOT_STICKY;
        }

        ensureForegroundNotification();
        ensureServersRunning();
        if (intent != null && intent.getBooleanExtra(EXTRA_BACKGROUND_MODE, false) && sessionMode == 0) {
            sessionMode = 1;
        }
        syncAudioKeepAlive();
        updateMediaState();
        scheduleIdleStopIfNeeded();
        return START_STICKY;
    }

    @Override public void onDestroy() {
        mainHandler.removeCallbacks(idleStopRunnable);
        updateAudioFocus(false);
        releaseWakeLocks();
        stopServers();
        if (mediaSession != null) {
            try {
                mediaSession.setActive(false);
                mediaSession.release();
            } catch (Throwable ignored) {}
            mediaSession = null;
        }
        if (foregroundStarted) {
            try {
                stopForeground(STOP_FOREGROUND_REMOVE);
            } catch (Throwable ignored) {}
            foregroundStarted = false;
        }
        synchronized (INSTANCE_LOCK) {
            if (sInstance == this) sInstance = null;
        }
        super.onDestroy();
    }

    private void createNotificationChannel() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm == null) return;
        NotificationChannel ch = new NotificationChannel(
                CHANNEL_ID,
                "音频与外设后台传输",
                NotificationManager.IMPORTANCE_LOW);
        ch.setDescription("用于在后台与锁屏时持续播放电脑无损音频及外设回传");
        ch.setShowBadge(false);
        ch.setLockscreenVisibility(Notification.VISIBILITY_PUBLIC);
        nm.createNotificationChannel(ch);
    }

    private void initMediaSession() {
        mediaSession = new MediaSession(this, "PyrowaveDisplayAudio");
        mediaSession.setCallback(new MediaSession.Callback() {
            @Override public void onStop() {
                disconnectActiveClients();
                if (!sUiForeground) stopSelf();
            }

            @Override public void onPause() {
                disconnectActiveClients();
                if (!sUiForeground) stopSelf();
            }
        });
        mediaSession.setActive(true);
    }

    private void initAudioFocus() {
        try {
            audioManager = (AudioManager) getSystemService(AUDIO_SERVICE);
            AudioAttributes attrs = new AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_UNKNOWN)
                    .build();
            audioFocusRequest = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                    .setAudioAttributes(attrs)
                    .setWillPauseWhenDucked(false)
                    .setAcceptsDelayedFocusGain(true)
                    .setOnAudioFocusChangeListener(focusChange -> {
                        // Keep PC stream alive across transient focus shifts; user disconnects via UI/notification.
                    })
                    .build();
        } catch (Throwable t) {
            Log.w(TAG, "AudioFocusRequest init failed", t);
        }
    }

    private synchronized void updateAudioFocus(boolean active) {
        if (audioManager == null || audioFocusRequest == null) return;
        try {
            if (active && !hasAudioFocus) {
                int res = audioManager.requestAudioFocus(audioFocusRequest);
                hasAudioFocus = (res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
                        || res == AudioManager.AUDIOFOCUS_REQUEST_DELAYED);
            } else if (!active && hasAudioFocus) {
                audioManager.abandonAudioFocusRequest(audioFocusRequest);
                hasAudioFocus = false;
            }
        } catch (Throwable t) {
            Log.w(TAG, "AudioFocus update failed", t);
        }
    }

    private void syncAudioKeepAlive() {
        AudioReceiver ar = audioReceiver;
        if (ar != null) {
            ar.setKeepAliveWhenSilent(sessionMode == 1 || sessionMode == 2);
        }
    }

    @SuppressWarnings("deprecation")
    private void initWakeLocks() {
        try {
            PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
            if (pm != null) {
                wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "PyrowaveDisplay::AudioBridge");
                wakeLock.setReferenceCounted(false);
            }
        } catch (Throwable t) {
            Log.w(TAG, "WakeLock init failed", t);
        }
        try {
            WifiManager wm = (WifiManager) getApplicationContext().getSystemService(WIFI_SERVICE);
            if (wm != null) {
                int mode = (Build.VERSION.SDK_INT >= 29)
                        ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                        : WifiManager.WIFI_MODE_FULL_HIGH_PERF;
                wifiLock = wm.createWifiLock(mode, "PyrowaveDisplay::WifiAudio");
                wifiLock.setReferenceCounted(false);
            }
        } catch (Throwable t) {
            Log.w(TAG, "WifiLock init failed", t);
        }
    }

    private synchronized void updateWakeLocks(boolean active) {
        try {
            if (wakeLock != null) {
                if (active && !wakeLock.isHeld()) wakeLock.acquire();
                else if (!active && wakeLock.isHeld()) wakeLock.release();
            }
        } catch (Throwable ignored) {}
        try {
            if (wifiLock != null) {
                if (active && !wifiLock.isHeld()) wifiLock.acquire();
                else if (!active && wifiLock.isHeld()) wifiLock.release();
            }
        } catch (Throwable ignored) {}
    }

    private void releaseWakeLocks() {
        updateWakeLocks(false);
    }

    private synchronized void ensureServersRunning() {
        if (controlServer == null) {
            controlServer = new ControlServer(new ControlServer.Listener() {
                @Override public void onSetOrientation(int mode) {
                    UiBridge ui = sUiBridge;
                    if (ui != null) ui.onSetOrientation(mode);
                }

                @Override public void onSetExclusiveMode(int mode) {
                    exclusiveMode = mode;
                    UiBridge ui = sUiBridge;
                    if (ui != null) ui.onSetExclusiveMode(mode);
                    mainHandler.post(() -> updateMediaState());
                }

                @Override public void onSetColorConfig(int gamut, int gamma, int hdrMaxNits) {
                    UiBridge ui = sUiBridge;
                    if (ui != null) ui.onSetColorConfig(gamut, gamma, hdrMaxNits);
                    else Decoder.setColorConfig(0, gamut, gamma, hdrMaxNits);
                }

                @Override public void onSetAudioBufferMs(int bufferMs) {
                    sRequestedAudioBufferMs = bufferMs;
                    AudioReceiver ar = audioReceiver;
                    if (ar != null) ar.setTargetBufferMs(bufferMs);
                }

                @Override public void onSetSessionMode(int mode) {
                    sessionMode = mode;
                    syncAudioKeepAlive();
                    mainHandler.post(() -> {
                        updateMediaState();
                        UiBridge ui = sUiBridge;
                        if (ui != null) ui.onSessionModeChanged(sessionMode, audioStreaming, controlConnected);
                    });
                }

                @Override public void onControlStateChanged(boolean connected) {
                    controlConnected = connected;
                    if (!connected) {
                        exclusiveMode = 0;
                        if (!audioStreaming) {
                            sessionMode = 0;
                            syncAudioKeepAlive();
                        }
                    }
                    mainHandler.post(() -> {
                        updateWakeLocks(audioStreaming || controlConnected);
                        updateMediaState();
                        UiBridge ui = sUiBridge;
                        if (ui != null) ui.onSessionModeChanged(sessionMode, audioStreaming, controlConnected);
                        scheduleIdleStopIfNeeded();
                    });
                }
            });
            CONTROL_EXEC.execute(controlServer);
        }

        if (audioReceiver == null) {
            audioReceiver = new AudioReceiver();
            audioReceiver.setTargetBufferMs(sRequestedAudioBufferMs);
            audioReceiver.setKeepAliveWhenSilent(sessionMode == 1 || sessionMode == 2);
            audioReceiver.setStateListener((streaming, rate) -> {
                audioStreaming = streaming;
                if (rate > 0) audioSampleRate = rate;
                if (!streaming && !controlConnected) {
                    sessionMode = 0;
                    syncAudioKeepAlive();
                }
                mainHandler.post(() -> {
                    updateAudioFocus(audioStreaming);
                    updateWakeLocks(audioStreaming || controlConnected);
                    updateMediaState();
                    UiBridge ui = sUiBridge;
                    if (ui != null) ui.onSessionModeChanged(sessionMode, audioStreaming, controlConnected);
                    scheduleIdleStopIfNeeded();
                });
            });
            AUDIO_EXEC.execute(audioReceiver);
        }
    }

    private synchronized void disconnectActiveClients() {
        AudioReceiver ar = audioReceiver;
        if (ar != null) ar.resetClient();
        ControlServer cs = controlServer;
        if (cs != null) cs.resetClient();
    }

    private synchronized void stopServers() {
        AudioReceiver ar = audioReceiver;
        audioReceiver = null;
        if (ar != null) ar.stop();

        ControlServer cs = controlServer;
        controlServer = null;
        if (cs != null) cs.stop();
    }

    private void scheduleIdleStopIfNeeded() {
        mainHandler.removeCallbacks(idleStopRunnable);
        if (!sUiForeground && !audioStreaming && !controlConnected) {
            mainHandler.postDelayed(idleStopRunnable, IDLE_STOP_DELAY_MS);
        }
    }

    private String buildNotificationTitle() {
        if (sessionMode == 2) {
            return exclusiveMode == 2
                    ? "PyrowaveDisplay · 音频与外设独占中"
                    : "PyrowaveDisplay · 音频与外设回传";
        }
        if (sessionMode == 1) {
            return "PyrowaveDisplay · 仅音频模式";
        }
        return "PyrowaveDisplay · 无线/USB 副屏";
    }

    private String buildNotificationSubtitle() {
        if (audioStreaming) {
            String rate = String.format(java.util.Locale.US, "%.1f kHz 16-bit 无损立体声", audioSampleRate / 1000.0);
            if (sessionMode == 2) {
                return rate + (exclusiveMode == 2 ? " · 键鼠/触控板后台独占中" : " · 后台播放与外设就绪");
            }
            return rate + " · 支持后台与锁屏播放";
        }
        if (controlConnected) {
            return sessionMode == 2 ? "外设通道已连接，等待音频流..." : "控制通道已连接";
        }
        return "等待电脑端连接...";
    }

    private Notification buildNotification() {
        String title = buildNotificationTitle();
        String sub = buildNotificationSubtitle();

        Intent openIntent = new Intent(this, MainActivity.class);
        openIntent.addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        PendingIntent contentPi = PendingIntent.getActivity(
                this, 0, openIntent, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Intent stopIntent = new Intent(this, AudioBridgeService.class);
        stopIntent.setAction(ACTION_STOP);
        PendingIntent stopPi = PendingIntent.getService(
                this, 1, stopIntent, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Notification.Builder nb = new Notification.Builder(this, CHANNEL_ID)
                .setSmallIcon(android.R.drawable.stat_sys_headset)
                .setContentTitle(title)
                .setContentText(sub)
                .setContentIntent(contentPi)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setVisibility(Notification.VISIBILITY_PUBLIC)
                .addAction(new Notification.Action.Builder(
                        android.R.drawable.ic_media_pause, "断开", stopPi).build());

        if (mediaSession != null) {
            nb.setStyle(new Notification.MediaStyle()
                    .setMediaSession(mediaSession.getSessionToken())
                    .setShowActionsInCompactView(0));
        }
        return nb.build();
    }

    private void ensureForegroundNotification() {
        Notification n = buildNotification();
        if (!foregroundStarted) {
            if (Build.VERSION.SDK_INT >= 29) {
                startForeground(NOTIFICATION_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK);
            } else {
                startForeground(NOTIFICATION_ID, n);
            }
            foregroundStarted = true;
        } else {
            NotificationManager nm = getSystemService(NotificationManager.class);
            if (nm != null) nm.notify(NOTIFICATION_ID, n);
        }
    }

    private void updateMediaState() {
        if (mediaSession != null) {
            String title = buildNotificationTitle();
            String sub = buildNotificationSubtitle();
            mediaSession.setMetadata(new MediaMetadata.Builder()
                    .putString(MediaMetadata.METADATA_KEY_TITLE, title)
                    .putString(MediaMetadata.METADATA_KEY_ARTIST, sub)
                    .build());

            int state = (audioStreaming || controlConnected)
                    ? PlaybackState.STATE_PLAYING
                    : PlaybackState.STATE_PAUSED;
            mediaSession.setPlaybackState(new PlaybackState.Builder()
                    .setActions(PlaybackState.ACTION_STOP | PlaybackState.ACTION_PAUSE)
                    .setState(state, PlaybackState.PLAYBACK_POSITION_UNKNOWN, audioStreaming ? 1.0f : 0.0f)
                    .build());
        }
        if (foregroundStarted) {
            NotificationManager nm = getSystemService(NotificationManager.class);
            if (nm != null) nm.notify(NOTIFICATION_ID, buildNotification());
        }
    }
}
