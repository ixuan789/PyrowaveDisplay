package org.pyrowave.usbdisplay;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import java.io.BufferedInputStream;
import java.io.Closeable;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;

/**
 * Low-latency PCM audio receiver (PWA1) on TCP 127.0.0.1:47101.
 * Runs independently of the video stream so audio never stalls when the desktop is static.
 */
final class AudioReceiver implements Runnable {
    static final int PORT = Wire.PORT + 1;
    private static final String TAG = "UsbDisplay";
    private static final int MAGIC_PWA1 = 0x50574131; // "PWA1"
    private static final int MAX_CHUNK = 65536;
    private static final int SOCKET_RX_BUF_BYTES = 131072;
    private static final int STREAM_BUF_BYTES = 65536;
    private static final int HANDSHAKE_TIMEOUT_MS = 15000;
    private static final int STREAM_TIMEOUT_MS = 5000;
    private static final int DEFAULT_TARGET_BUF_MS = 100;
    private static final long SILENCE_PAUSE_MS = 1500L;
    private static final long DROP_LOG_INTERVAL_NS = 2_000_000_000L;

    private volatile boolean stopped;
    private volatile boolean listening;
    private volatile int requestedTargetBufMs = DEFAULT_TARGET_BUF_MS;
    private ServerSocket server;
    private Socket client;
    private AudioTrack activeTrack;

    boolean isListening() {
        return listening && !stopped;
    }

    void setTargetBufferMs(int ms) {
        int clamped = Math.max(15, Math.min(200, ms));
        requestedTargetBufMs = clamped;
    }

    /** Closes only the active client socket & interrupts AudioTrack.write() while keeping port 47101 bound. */
    synchronized void resetClient() {
        interruptTrack(activeTrack);
        closeQuietly(client);
    }

    synchronized void stop() {
        stopped = true;
        listening = false;
        interruptTrack(activeTrack);
        closeQuietly(client);
        closeQuietly(server);
    }

    private static void interruptTrack(AudioTrack track) {
        if (track != null) {
            try {
                track.pause();
                track.flush();
                track.stop();
            } catch (IllegalStateException ignored) {
            }
        }
    }

    private static void closeQuietly(Closeable c) {
        if (c != null) {
            try { c.close(); } catch (IOException ignored) {}
        }
    }

    @Override public void run() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        try (ServerSocket socket = new ServerSocket()) {
            synchronized (this) {
                if (stopped) return;
                socket.setReuseAddress(true);
                socket.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT), 1);
                server = socket;
                listening = true;
            }
            Log.i(TAG, "AudioReceiver listening on 127.0.0.1:" + PORT);
            while (!stopped) {
                try (Socket peer = socket.accept()) {
                    synchronized (this) {
                        if (stopped) return;
                        client = peer;
                    }
                    try {
                        stream(peer);
                    } catch (Throwable e) {
                        if (!stopped && !(e instanceof EOFException)) {
                            Log.w(TAG, "音频连接结束: " + e.getClass().getSimpleName() + ": " + e.getMessage(), e);
                        }
                    } finally {
                        synchronized (this) { client = null; }
                    }
                }
            }
        } catch (Throwable e) {
            if (!stopped) Log.w(TAG, "无法监听音频端口 " + PORT, e);
        } finally {
            listening = false;
        }
    }

    private void stream(Socket peer) throws IOException {
        peer.setTcpNoDelay(true);
        peer.setReceiveBufferSize(SOCKET_RX_BUF_BYTES);
        peer.setSoTimeout(HANDSHAKE_TIMEOUT_MS);
        DataInputStream in = new DataInputStream(new BufferedInputStream(peer.getInputStream(), STREAM_BUF_BYTES));

        if (in.readInt() != MAGIC_PWA1) throw new IOException("音频头应为 PWA1");
        int sampleRate = in.readInt();
        int channels = in.readUnsignedByte();
        int bits = in.readUnsignedByte();
        int reserved = in.readUnsignedShort();
        if (sampleRate < 8000 || sampleRate > 192000 || (channels != 1 && channels != 2) || bits != 16 || reserved != 0) {
            throw new IOException("不支持的音频格式: " + sampleRate + "Hz/" + channels + "ch/" + bits + "bit");
        }

        int channelMask = (channels == 1) ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
        int minBuf = AudioTrack.getMinBufferSize(sampleRate, channelMask, AudioFormat.ENCODING_PCM_16BIT);
        if (minBuf <= 0) {
            throw new IOException("AudioTrack.getMinBufferSize 失败: " + minBuf);
        }
        int frameBytes = channels * 2;
        int appliedTargetMs = requestedTargetBufMs;
        AudioTrack track = createTrack(sampleRate, channelMask, minBuf, frameBytes, appliedTargetMs);
        int maxBacklogBytes = computeMaxBacklogBytes(sampleRate, frameBytes, appliedTargetMs);
        int targetBacklogBytes = computeTargetBacklogBytes(sampleRate, frameBytes, appliedTargetMs);
        long lastDropLogNs = 0;

        byte[] buf = new byte[8192];
        boolean playing = false;
        long lastPcmMs = SystemClock.elapsedRealtime();

        synchronized (this) {
            if (stopped) {
                track.release();
                return;
            }
            activeTrack = track;
        }
        try {
            track.play();
            playing = true;
            peer.setSoTimeout(STREAM_TIMEOUT_MS);
            while (!stopped) {
                int wantMs = requestedTargetBufMs;
                if (wantMs != appliedTargetMs) {
                    AudioTrack newTrack = null;
                    try {
                        newTrack = createTrack(sampleRate, channelMask, minBuf, frameBytes, wantMs);
                    } catch (IOException ex) {
                        Log.w(TAG, "Failed to reconfigure AudioTrack to " + wantMs + "ms: " + ex.getMessage());
                    }
                    if (newTrack != null) {
                        AudioTrack oldTrack = track;
                        synchronized (this) {
                            if (stopped) {
                                newTrack.release();
                                break;
                            }
                            activeTrack = newTrack;
                        }
                        interruptTrack(oldTrack);
                        oldTrack.release();
                        track = newTrack;
                        appliedTargetMs = wantMs;
                        maxBacklogBytes = computeMaxBacklogBytes(sampleRate, frameBytes, appliedTargetMs);
                        targetBacklogBytes = computeTargetBacklogBytes(sampleRate, frameBytes, appliedTargetMs);
                        track.play();
                        playing = true;
                    } else {
                        appliedTargetMs = wantMs;
                    }
                }

                int len = in.readInt();
                if (len == 0) {
                    if (playing && SystemClock.elapsedRealtime() - lastPcmMs > SILENCE_PAUSE_MS) {
                        try { track.pause(); track.flush(); } catch (IllegalStateException ignored) {}
                        playing = false;
                    }
                    continue; // keepalive
                }
                if (len < 0 || len > MAX_CHUNK) throw new IOException("音频包长度无效: " + len);
                if (buf.length < len) buf = new byte[len];
                in.readFully(buf, 0, len);

                // Drain-to-latest: discard stale queued PCM packets only when backlog exceeds configured threshold.
                if (in.available() > maxBacklogBytes) {
                    int droppedPackets = 0;
                    int droppedBytes = 0;
                    while (!stopped && in.available() > targetBacklogBytes) {
                        int nextLen = in.readInt();
                        if (nextLen == 0) continue;
                        if (nextLen < 0 || nextLen > MAX_CHUNK) throw new IOException("音频包长度无效: " + nextLen);
                        if (buf.length < nextLen) buf = new byte[nextLen];
                        in.readFully(buf, 0, nextLen);
                        droppedPackets++;
                        droppedBytes += len;
                        len = nextLen;
                    }
                    if (droppedPackets > 0) {
                        long nowNs = System.nanoTime();
                        if (nowNs - lastDropLogNs >= DROP_LOG_INTERVAL_NS) {
                            lastDropLogNs = nowNs;
                            Log.d(TAG, "AudioReceiver drained backlog: dropped " + droppedPackets
                                    + " packets (" + droppedBytes + "B), remaining=" + in.available() + "B");
                        }
                    }
                }

                if (!playing) {
                    track.play();
                    playing = true;
                }
                lastPcmMs = SystemClock.elapsedRealtime();
                int off = 0;
                while (off < len && !stopped) {
                    int written = track.write(buf, off, len - off, AudioTrack.WRITE_BLOCKING);
                    if (written <= 0) throw new IOException("AudioTrack.write failed: " + written);
                    off += written;
                }
            }
        } finally {
            synchronized (this) {
                if (activeTrack == track) activeTrack = null;
            }
            interruptTrack(track);
            track.release();
        }
    }

    private static int computeMaxBacklogBytes(int sampleRate, int frameBytes, int targetMs) {
        int maxMs = Math.max(targetMs + 30, (targetMs * 9) / 5);
        return (int) (((long) sampleRate * frameBytes * maxMs) / 1000L);
    }

    private static int computeTargetBacklogBytes(int sampleRate, int frameBytes, int targetMs) {
        int tgtMs = Math.max(10, (targetMs * 3) / 5);
        return (int) (((long) sampleRate * frameBytes * tgtMs) / 1000L);
    }

    private static AudioTrack createTrack(int sampleRate, int channelMask, int minBuf, int frameBytes, int targetMs) throws IOException {
        int targetBuf = (int) (((long) sampleRate * frameBytes * targetMs) / 1000L);
        int bufSize = Math.max(Math.max(minBuf, frameBytes * 256), targetBuf);
        bufSize = ((bufSize + frameBytes - 1) / frameBytes) * frameBytes;

        AudioAttributes attrs = new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_UNKNOWN)
                .build();
        AudioFormat fmt = new AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(sampleRate)
                .setChannelMask(channelMask)
                .build();

        int perfMode = targetMs <= 65
                ? AudioTrack.PERFORMANCE_MODE_LOW_LATENCY
                : AudioTrack.PERFORMANCE_MODE_NONE;

        AudioTrack track = new AudioTrack.Builder()
                .setAudioAttributes(attrs)
                .setAudioFormat(fmt)
                .setBufferSizeInBytes(bufSize)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(perfMode)
                .build();
        if (track.getState() != AudioTrack.STATE_INITIALIZED) {
            track.release();
            throw new IOException("AudioTrack 初始化失败 (state=" + track.getState() + ")");
        }
        Log.i(TAG, "Opened AudioTrack: " + sampleRate + "Hz 16-bit PCM (target=" + targetMs
                + "ms, buf=" + bufSize + "B, lowLatency=" + (perfMode == AudioTrack.PERFORMANCE_MODE_LOW_LATENCY) + ")");
        return track;
    }
}
